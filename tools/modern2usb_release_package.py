"""Build the Modern2USB two-processor portion of a private release package.

No publishing or hardware action occurs here. Matching versions and a valid
manifest are software checks, not proof that the pair passed hardware gates.
"""
from __future__ import annotations

import hashlib
import json
import shutil
import tempfile
import zipfile
from pathlib import Path

import modern2usb_pair_manifest as pair
import modern2usb_update_policy as policy
import modern2usb_update_sign as signing
from verify_esp32_blueretro_artifact import MAX_FIRMWARE_IMAGE, MIN_FIRMWARE_IMAGE
from verify_modern2usb_update_artifact import (
    VerificationError, verify_firmware_image, verify_production_headroom,
    verify_recovery_uf2,
)

ROOT = Path(__file__).resolve().parents[1]
RP_NAME = "Adapt-Modern-RP2040.bin"
ESP_NAME = "Adapt-Modern-ESP32.bin"
PAIR_NAME = "Adapt-Modern-Pair.json"
ZIP_NAME = "Adapt-Modern-Firmware.zip"


def pair_filenames(version: str | None = None) -> tuple[str, str, str]:
    if version:
        tag = f"Adapt-Modern-FWv{version}"
        return f"{tag}-RP2040.bin", f"{tag}-ESP32.bin", f"{tag}-Pair.json"
    return RP_NAME, ESP_NAME, PAIR_NAME


def pair_zip_filename(version: str | None = None) -> str:
    if version:
        return f"Adapt-Modern-FWv{version}.zip"
    return ZIP_NAME

# Explicit inventory: disappearance of a license is an error, not a silently
# smaller package. Paths match the source locations named by NOTICE.md.
LICENSE_NAMES = (
    "BlueRetro-LICENSE", "BlueRetro-third-party-notices.md",
    "arduino-pico-LICENSE", "BearSSL-LICENSE.txt", "bootsector-PS3PadMicro-LICENSE.txt",
    "bucanero-dreamcast-saves-GPL-3.0-LICENSE", "Cadence-Xtensa-MIT-LICENSE",
    "Doridian-Joybus-PIO-LICENSE", "DreamcastControllerUsbPico-LICENSE.md", "ESP-IDF-LICENSE",
    "FreeRTOS-Kernel-LICENSE.md", "GCC-COPYING.RUNTIME", "GIMX-firmwares-GPL-3.0-LICENSE",
    "GP2040-CE-LICENSE", "http_parser-LICENSE.txt", "JaguarLib-LICENSE",
    "jfedor2-hid-remapper-LICENSE", "liblfds-license-statement.md", "lwIP-LICENSE",
    "mbedTLS-LICENSE", "newlib-COPYING.NEWLIB", "niemasd-GameDB-GPL-3.0-LICENSE",
    "NintendoExtensionCtrl-LICENSE", "PceLib-LICENSE", "PsxNewLib-LICENSE", "README.md",
    "Reflex-Switch2-Pro-Research-LICENSE", "Santroller-LICENSE", "SaturnLib-LICENSE",
    "SDL_GameControllerDB-LICENSE.txt", "SnesLib-LICENSE", "SPIFFS-LICENSE",
    "SSD1306Ascii-LICENSE.md", "ThreedoLib-LICENSE", "TLSF-BSD-3-Clause-LICENSE",
    "toyoshim-jvsio-BSD-3-Clause-LICENSE", "Windows-Switch2-Pro-Controller-LICENSE",
    "wpa_supplicant-COPYING", "wpa_supplicant-README",
)
NOTICE_PATHS = (
    "NOTICE.md", "LICENSE", "third_party/Adafruit_TinyUSB_Arduino/LICENSE",
    "third_party/Pico_PIO_USB/LICENSE", "firmware/src/U8g2/LICENSE",
    "firmware/src/libxsm3/LICENSE.txt",
    *(f"third_party/licenses/{name}" for name in LICENSE_NAMES),
)


def _entry(path: Path, source: str, out_dir: Path) -> dict:
    data = path.read_bytes()
    return {"path": path.relative_to(out_dir).as_posix(), "source": source,
            "bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()}


def _source(path: Path) -> str:
    try:
        return path.resolve().relative_to(ROOT.resolve()).as_posix()
    except ValueError:
        return path.name


def package_pair(uf2: Path, rp2040_package: Path, esp32_package: Path,
                 out_dir: Path, version: str, *, pair_manifest: Path | None = None,
                 public_key: Path | None = None,
                 manual_pdf: Path | None = None) -> list[dict]:
    """Validate a pair and emit its binaries, manifest and license inventory.

    When supplied, pair_manifest must name exactly the two supplied files and
    match their contents. For fresh builds a new manifest is derived. The
    caller owns the UF2, manual, HTML and any release descriptor.
    """
    uf2, rp2040_package, esp32_package, out_dir = map(
        Path, (uf2, rp2040_package, esp32_package, out_dir))
    recorded = None
    if pair_manifest is not None:
        pair_manifest = Path(pair_manifest)
        recorded, paths = pair.load_verified_directory(pair_manifest, public_key)
        for proc, path in (("rp2040", rp2040_package), ("esp32", esp32_package)):
            if path.resolve() != paths[proc].resolve():
                raise VerificationError(f"{proc} is not the file beside the pair manifest")

    rp_bytes = rp2040_package.read_bytes()
    esp_bytes = esp32_package.read_bytes()
    if recorded is not None:
        for proc, payload in (("rp2040", rp_bytes), ("esp32", esp_bytes)):
            if hashlib.sha256(payload).hexdigest() != recorded[proc]["package_sha256"]:
                raise VerificationError(f"{proc} changed after pair verification")
    if policy.signatures_required():
        if public_key is None:
            raise VerificationError("update signatures are on: pass --public-key")
        rp_payload, _ = signing.split_package(rp_bytes)
        esp_payload, _ = signing.split_signed_package(
            esp_bytes, signing.ESP32_APP_DESC_OFFSET + signing.ESP32_APP_DESC_SIZE,
            signing.ESP32_OTA_SLOT_SIZE)
    else:
        rp_payload, esp_payload = rp_bytes, esp_bytes
    verify_production_headroom(verify_firmware_image(rp_payload))
    if not MIN_FIRMWARE_IMAGE <= len(esp_payload) <= MAX_FIRMWARE_IMAGE:
        raise VerificationError("ESP32 image fails production size/headroom limits")
    verify_recovery_uf2(uf2, rp_payload)
    for rel in NOTICE_PATHS:
        path = ROOT / rel
        if not path.is_file() or not path.stat().st_size:
            raise VerificationError(f"required notice or license is missing: {rel}")
    if (ROOT / "NOTICE.md").read_bytes() != (ROOT / "docs/NOTICE.md").read_bytes():
        raise VerificationError("packaged and source notices differ")

    rp_name, esp_name, pair_name = pair_filenames(version)
    zip_name = pair_zip_filename(version)
    out_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="modern-pair-", dir=out_dir) as temp:
        stage = Path(temp)
        (stage / rp_name).write_bytes(rp_bytes)
        (stage / esp_name).write_bytes(esp_bytes)
        manifest = pair.build_manifest(stage / rp_name, stage / esp_name, public_key)
        if manifest["pair_version"] != pair.describe(pair.parse_version(version)):
            raise VerificationError("pair version differs from requested release version")
        pair_bytes = (json.dumps(manifest, indent=2) + "\n").encode("utf-8")
        (stage / pair_name).write_bytes(pair_bytes)
        # Single-file product bundle for Adapt.html & Adapt Manager; fixed timestamps keep hashes deterministic.
        zip_path = stage / zip_name
        uf2_member_name = f"Adapt-Modern-FWv{version}.uf2" if version else uf2.name
        zip_members: list[tuple[str, bytes]] = [
            (pair_name, pair_bytes),
            (esp_name, esp_bytes),
            (rp_name, rp_bytes),
            (uf2_member_name, uf2.read_bytes()),
        ]
        if manual_pdf is not None:
            manual_path = Path(manual_pdf)
            zip_members.append((manual_path.name, manual_path.read_bytes()))
        with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
            for member_name, payload in zip_members:
                info = zipfile.ZipInfo(member_name, date_time=(2026, 1, 1, 0, 0, 0))
                info.compress_type = zipfile.ZIP_DEFLATED
                archive.writestr(info, payload)
        staged = [(stage / rp_name, rp_name, _source(rp2040_package)),
                  (stage / esp_name, esp_name, _source(esp32_package)),
                  (stage / pair_name, pair_name, "generated:modern2usb_pair_manifest"),
                  (zip_path, zip_name, "generated:modern2usb_pair_zip")]
        for rel in NOTICE_PATHS:
            staged.append((ROOT / rel, rel, rel))
        entries = []
        for source, rel, provenance in staged:
            destination = out_dir / rel
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, destination)
            entries.append(_entry(destination, provenance, out_dir))
    return entries
