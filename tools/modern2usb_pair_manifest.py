#!/usr/bin/env python3
"""Write or check the manifest of a Modern2USB RP2040 + ESP32 package pair.

One version names the pair (#84): both packages must carry it, both
must verify against the given public key while update signatures are on, and
neither may be below the
update floor in firmware/core/modern2usb_update_policy.h. The manifest
records both package hashes and the install order.

Install the ESP32 package first. The RP2040 refuses an install while the
ESP32 is in its own health trial or its link is down, so it goes second. If
the ESP32 step fails, the ESP32 rolls itself back and the old pair is
untouched. If the RP2040 step fails, the unit runs the new ESP32 with the old
RP2040, which the negotiated bridge (version 4, every addition negotiated)
keeps working, and the RP2040 install can be retried.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import re
import sys

import modern2usb_update_policy as update_policy
import modern2usb_update_sign as signing
from verify_modern2usb_update_artifact import VerificationError, verify_firmware_image

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
POLICY_HEADER = REPO_ROOT / "firmware" / "core" / "modern2usb_update_policy.h"
SCHEMA = 1
INSTALL_ORDER = ["esp32", "rp2040"]
VERSION = re.compile(r"^v?(\d{1,3})\.(\d{1,3})\.(\d{1,3})(?:$|[+-])")


def update_floor(header: pathlib.Path = POLICY_HEADER) -> tuple[int, int, int]:
    text = header.read_text(encoding="utf-8")
    parts = []
    for name in ("Major", "Minor", "Patch"):
        match = re.search(rf"kVersionFloor{name} = (\d+);", text)
        if match is None:
            raise VerificationError(f"update floor {name} not found in {header}")
        parts.append(int(match[1]))
    return tuple(parts)  # type: ignore[return-value]


def parse_version(text: str) -> tuple[int, int, int]:
    match = VERSION.match(text)
    if match is None or any(int(part) > 255 for part in match.groups()):
        raise VerificationError(f"version {text!r} does not start with major.minor.patch")
    return tuple(int(part) for part in match.groups())  # type: ignore[return-value]


def describe(version: tuple[int, int, int]) -> str:
    return ".".join(str(part) for part in version)


def package_entry(path: pathlib.Path, package: bytes, payload: bytes,
                  version: str) -> dict[str, str]:
    return {
        "package": path.name,
        "package_sha256": hashlib.sha256(package).hexdigest(),
        "payload_sha256": hashlib.sha256(payload).hexdigest(),
        "version": version,
    }


def build_manifest(rp2040_path: pathlib.Path, esp32_path: pathlib.Path,
                   public_key_path: pathlib.Path | None,
                   floor: tuple[int, int, int] | None = None,
                   signatures: bool | None = None) -> dict[str, object]:
    if rp2040_path.name.casefold() == esp32_path.name.casefold():
        raise VerificationError("pair packages must have distinct filenames")
    floor = floor or update_floor()
    if signatures is None:
        signatures = update_policy.signatures_required()
    rp_package = rp2040_path.read_bytes()
    esp_package = esp32_path.read_bytes()
    if signatures:
        if public_key_path is None:
            raise VerificationError("update signatures are on: pass --public-key")
        key = signing.load_public_key(public_key_path)
        rp_payload, rp_signature = signing.split_package(rp_package)
        signing.verify_signature(key, rp_payload, rp_signature)
        esp_payload, esp_signature = signing.split_signed_package(
            esp_package,
            signing.ESP32_APP_DESC_OFFSET + signing.ESP32_APP_DESC_SIZE,
            signing.ESP32_OTA_SLOT_SIZE,
        )
        signing.verify_signature(key, esp_payload, esp_signature)
    else:
        # Signatures off (modern2usb_update_policy.h): the packages are the
        # plain updater files; a signed one is refused, not cut.
        try:
            rp_payload = update_policy.payload(rp_package, False)
            esp_payload = update_policy.payload(esp_package, False)
        except ValueError as error:
            raise VerificationError(str(error)) from error
    rp_version = str(verify_firmware_image(rp_payload)["version"])
    _project, esp_version = signing.verify_esp32_firmware_image(esp_payload)

    rp_numbers = parse_version(rp_version)
    esp_numbers = parse_version(esp_version)
    if rp_numbers != esp_numbers:
        raise VerificationError(
            f"not one pair: RP2040 {rp_version} and ESP32 {esp_version}"
        )
    if rp_numbers < floor:
        raise VerificationError(
            f"pair {describe(rp_numbers)} is below the update floor {describe(floor)}"
        )
    return {
        "schema": SCHEMA,
        "product": "MODERN2USB",
        "pair_version": describe(rp_numbers),
        "update_floor": describe(floor),
        "update_signatures": "on" if signatures else "off",
        "trust_key_sha256": (
            signing.fingerprint(public_key_path.read_bytes())
            if signatures and public_key_path is not None
            else None
        ),
        "install_order": INSTALL_ORDER,
        "esp32": package_entry(esp32_path, esp_package, esp_payload, esp_version),
        "rp2040": package_entry(rp2040_path, rp_package, rp_payload, rp_version),
    }


def write(args: argparse.Namespace) -> None:
    manifest = build_manifest(args.rp2040_package, args.esp32_package, args.public_key)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(
        f"PASS: Modern2USB pair {manifest['pair_version']} manifest: {args.output}"
    )


def check(args: argparse.Namespace) -> None:
    recorded = json.loads(args.manifest.read_text(encoding="utf-8"))
    actual = build_manifest(args.rp2040_package, args.esp32_package, args.public_key)
    if recorded != actual:
        differing = sorted(
            key for key in set(recorded) | set(actual)
            if recorded.get(key) != actual.get(key)
        )
        raise VerificationError(
            "packages do not match the manifest: " + ", ".join(differing)
        )
    print(f"PASS: packages match the Modern2USB pair {actual['pair_version']} manifest")


def load_verified_directory(manifest_path: pathlib.Path, public_key: pathlib.Path | None = None
                            ) -> tuple[dict[str, object], dict[str, pathlib.Path]]:
    """Verify and return a manifest and the two files next to it.

    Every filename must be a simple name and resolve to that directory, even
    through symlinks. The files, signatures when required, and recorded hashes
    are checked before returning. Callers must recheck after any later copy.
    """
    manifest_path = pathlib.Path(manifest_path)
    recorded = json.loads(manifest_path.read_text(encoding="utf-8"))
    if not isinstance(recorded, dict):
        raise VerificationError("pair manifest must be an object")
    paths: dict[str, pathlib.Path] = {}
    directory = manifest_path.parent.resolve()
    for processor in INSTALL_ORDER:
        entry = recorded.get(processor)
        name = entry.get("package") if isinstance(entry, dict) else None
        if (not isinstance(name, str) or not name or name in (".", "..")
                or "/" in name or "\\" in name or ":" in name):
            raise VerificationError(f"invalid {processor} package filename")
        path = manifest_path.parent / name
        if path.resolve().parent != directory:
            raise VerificationError(f"{processor} package resolves outside manifest directory")
        paths[processor] = path
    actual = build_manifest(paths["rp2040"], paths["esp32"], public_key)
    if recorded != actual:
        raise VerificationError("packages do not match the manifest")
    return recorded, paths


def verify_directory(args: argparse.Namespace) -> None:
    """Verify a distributed pair using only filenames in its manifest."""
    recorded, _ = load_verified_directory(args.manifest, args.public_key)
    print(f"PASS: packages match the Modern2USB pair {recorded['pair_version']} manifest")


def parse_args(argv: list[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    commands = parser.add_subparsers(dest="command", required=True)
    for name, handler in (("write", write), ("check", check)):
        command = commands.add_parser(name)
        command.add_argument("--rp2040-package", type=pathlib.Path, required=True)
        command.add_argument("--esp32-package", type=pathlib.Path, required=True)
        command.add_argument("--public-key", type=pathlib.Path,
                             help="needed only while update signatures are on")
        if name == "write":
            command.add_argument("--output", type=pathlib.Path, required=True)
        else:
            command.add_argument("--manifest", type=pathlib.Path, required=True)
        command.set_defaults(handler=handler)
    verify = commands.add_parser("verify-directory", help="verify the packages beside a manifest")
    verify.add_argument("--manifest", type=pathlib.Path, required=True)
    verify.add_argument("--public-key", type=pathlib.Path,
                        help="needed only while update signatures are on")
    verify.set_defaults(handler=verify_directory)
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    try:
        args.handler(args)
    except (OSError, ValueError, VerificationError) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
