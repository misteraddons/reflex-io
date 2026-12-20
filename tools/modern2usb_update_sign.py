#!/usr/bin/env python3
"""Create and verify signed MODERN2USB RP2040 and ESP32 updater packages."""

from __future__ import annotations

import argparse
import getpass
import hashlib
import os
import pathlib
import re
import struct
import sys

try:
    from cryptography.exceptions import InvalidSignature
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import padding, rsa
except ImportError as error:  # pragma: no cover - exercised by release hosts
    raise SystemExit(
        "cryptography is required: python -m pip install cryptography"
    ) from error

from verify_modern2usb_update_artifact import (
    MAX_IMAGE_SIZE,
    STAGE3_SIZE,
    VerificationError,
    verify_firmware,
    verify_firmware_image,
    verify_linker,
)


RSA_BITS = 2048
SIGNATURE_SIZE = RSA_BITS // 8
LENGTH_TRAILER = struct.Struct("<I")
TRUST_HEADER_GUARD = "REFLEX_MODERN2USB_UPDATE_TRUST_H"
ESP32_IMAGE_MAGIC = 0xE9
ESP32_APP_DESC_OFFSET = 0x20
ESP32_APP_DESC_MAGIC = 0xABCD5432
ESP32_APP_VERSION_OFFSET = ESP32_APP_DESC_OFFSET + 16
ESP32_APP_PROJECT_OFFSET = ESP32_APP_DESC_OFFSET + 48
ESP32_APP_TEXT_LENGTH = 32
ESP32_APP_DESC_SIZE = 256
ESP32_OTA_SLOT_SIZE = 0x180000
ESP32_PROJECT_NAME = "ReflexMODERN2USB"

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
RELEASE_KEYS_DIR = REPO_ROOT / "tools" / "release_keys"
# Release images trust the release key (firmware/core/
# modern2usb_update_trust_release.h); dev-key builds trust the dev key, so
# test packages never install on a release image (#50).
RELEASE_PUBLIC_KEY = RELEASE_KEYS_DIR / "modern2usb_update_current_public.pem"
DEV_PUBLIC_KEY = RELEASE_KEYS_DIR / "modern2usb_update_dev_public.pem"
MIN_PASSPHRASE_LENGTH = 12


def read_hidden_line(prompt: str) -> str:
    """Read one line from the terminal without echoing it.

    On Windows this turns console echo off and reads in line mode, so typing
    and pasting both work. getpass reads key by key, and on the owner's
    terminals it received only the first character (2026-11-11).
    """
    if os.name != "nt":
        return getpass.getpass(prompt)
    import ctypes
    from ctypes import wintypes

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.GetStdHandle.restype = wintypes.HANDLE
    kernel32.GetStdHandle.argtypes = [wintypes.DWORD]
    kernel32.GetConsoleMode.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
    kernel32.SetConsoleMode.argtypes = [wintypes.HANDLE, wintypes.DWORD]
    handle = kernel32.GetStdHandle(wintypes.DWORD(-10 & 0xFFFFFFFF))
    mode = wintypes.DWORD()
    if not kernel32.GetConsoleMode(handle, ctypes.byref(mode)):
        return getpass.getpass(prompt)
    enable_echo_input = 0x0004
    sys.stderr.write(prompt)
    sys.stderr.flush()
    kernel32.SetConsoleMode(handle, mode.value & ~enable_echo_input)
    try:
        line = sys.stdin.readline()
    finally:
        kernel32.SetConsoleMode(handle, mode.value)
        sys.stderr.write("\n")
        sys.stderr.flush()
    return line.rstrip("\r\n")


def read_passphrase(prompt: str, confirm: bool = False) -> bytes:
    """Ask on the terminal; a passphrase never comes from an argument or file."""
    if not sys.stdin.isatty():
        raise VerificationError(
            "this key needs a passphrase: run the command from a terminal"
        )
    first = read_hidden_line(prompt)
    if confirm:
        if len(first) < MIN_PASSPHRASE_LENGTH:
            raise VerificationError(
                f"use a passphrase of at least {MIN_PASSPHRASE_LENGTH} characters"
            )
        if read_hidden_line("Repeat the passphrase: ") != first:
            raise VerificationError("the passphrases differ")
    return first.encode("utf-8")


def load_private_key(
    path: pathlib.Path,
    passphrase_reader=read_passphrase,
) -> rsa.RSAPrivateKey:
    data = path.read_bytes()
    try:
        key = serialization.load_pem_private_key(data, password=None)
    except TypeError:
        # An encrypted (release) key; a wrong passphrase raises ValueError.
        key = serialization.load_pem_private_key(
            data, password=passphrase_reader(f"Passphrase for {path}: ")
        )
    if not isinstance(key, rsa.RSAPrivateKey) or key.key_size != RSA_BITS:
        raise VerificationError("the update signing key must be RSA-2048")
    return key


def refuse_private_key_in_repository(path: pathlib.Path) -> None:
    resolved = path.expanduser().resolve()
    try:
        resolved.relative_to(REPO_ROOT)
    except ValueError:
        return
    raise VerificationError(
        f"keep private keys outside the repository: {resolved}"
    )


def key_role(key: rsa.RSAPrivateKey) -> str:
    """Name the trust anchor a signing key matches, for the signing log."""
    signing = fingerprint(public_pem(key.public_key()))
    roles = []
    for role, path in (("release", RELEASE_PUBLIC_KEY), ("dev", DEV_PUBLIC_KEY)):
        if path.is_file() and fingerprint(path.read_bytes()) == signing:
            roles.append(role)
    if not roles:
        return f"a key the repository does not list ({signing[:16]})"
    if len(roles) == 2:
        return (
            f"the dev key ({signing[:16]}), which release images still "
            "trust until the release key is generated (#50)"
        )
    return f"the {roles[0]} key ({signing[:16]})"


def load_public_key(path: pathlib.Path) -> rsa.RSAPublicKey:
    key = serialization.load_pem_public_key(path.read_bytes())
    if not isinstance(key, rsa.RSAPublicKey) or key.key_size != RSA_BITS:
        raise VerificationError("the update trust key must be RSA-2048")
    return key


def public_pem(key: rsa.RSAPublicKey) -> bytes:
    return key.public_bytes(
        serialization.Encoding.PEM,
        serialization.PublicFormat.SubjectPublicKeyInfo,
    )


def fingerprint(pem: bytes) -> str:
    key = serialization.load_pem_public_key(pem)
    der = key.public_bytes(
        serialization.Encoding.DER,
        serialization.PublicFormat.SubjectPublicKeyInfo,
    )
    return hashlib.sha256(der).hexdigest()


def render_trust_header(current_pem: bytes, next_pem: bytes = b"") -> str:
    current_text = current_pem.decode("ascii").rstrip() + "\n"
    next_text = next_pem.decode("ascii").rstrip() + "\n" if next_pem else ""
    next_literal = (
        f'R"REFLEX_KEY({next_text})REFLEX_KEY"'
        if next_text
        else '""'
    )
    return f"""#pragma once

// Generated by tools/modern2usb_update_sign.py. Public keys are not secret.
// Keep the current key while introducing a next key so transition firmware
// can authenticate packages signed by either release key.
namespace reflex_update_trust {{

constexpr char kCurrentPublicKeyPem[] =
    R"REFLEX_KEY({current_text})REFLEX_KEY";
constexpr char kNextPublicKeyPem[] = {next_literal};
constexpr char kCurrentPublicKeySha256[] =
    "{fingerprint(current_pem)}";
constexpr char kNextPublicKeySha256[] =
    "{fingerprint(next_pem) if next_pem else ""}";

}}  // namespace reflex_update_trust
"""


def refuse_overwrite(paths: list[pathlib.Path], force: bool) -> None:
    existing = [str(path) for path in paths if path.exists()]
    if existing and not force:
        raise VerificationError(
            "refusing to overwrite existing key material: " + ", ".join(existing)
        )


def generate_key(args: argparse.Namespace, passphrase_reader=read_passphrase) -> None:
    outputs = [args.private_key, args.public_key, args.trust_header]
    refuse_private_key_in_repository(args.private_key)
    refuse_overwrite(outputs, args.force)
    # A release key is always passphrase-protected; a dev key signs test
    # packages that only dev-key builds accept, so it may stay unencrypted.
    encryption = (
        serialization.BestAvailableEncryption(
            passphrase_reader("New release key passphrase: ", True)
        )
        if args.role == "release"
        else serialization.NoEncryption()
    )
    key = rsa.generate_private_key(public_exponent=65537, key_size=RSA_BITS)
    private_bytes = key.private_bytes(
        serialization.Encoding.PEM,
        serialization.PrivateFormat.PKCS8,
        encryption,
    )
    current_pem = public_pem(key.public_key())
    next_pem = args.next_public_key.read_bytes() if args.next_public_key else b""
    if next_pem:
        load_public_key(args.next_public_key)

    for path in outputs:
        path.parent.mkdir(parents=True, exist_ok=True)
    args.private_key.write_bytes(private_bytes)
    try:
        os.chmod(args.private_key, 0o600)
    except OSError:
        pass
    args.public_key.write_bytes(current_pem)
    args.trust_header.write_text(
        render_trust_header(current_pem, next_pem), encoding="utf-8", newline="\n"
    )
    print(f"Private key: {args.private_key} ({args.role})")
    print(f"Public key:  {args.public_key}")
    print(f"Trust header: {args.trust_header}")
    print(f"SHA-256:     {fingerprint(current_pem)}")
    if args.role == "release":
        print("Back up the private key in two places only you control.")


def write_trust_header(args: argparse.Namespace) -> None:
    current_key = load_public_key(args.current_public_key)
    current_pem = public_pem(current_key)
    next_pem = b""
    if args.next_public_key:
        next_pem = public_pem(load_public_key(args.next_public_key))
    refuse_overwrite([args.output], args.force)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(
        render_trust_header(current_pem, next_pem),
        encoding="utf-8",
        newline="\n",
    )
    print(f"Trust header: {args.output}")
    print(f"Current SHA-256: {fingerprint(current_pem)}")
    if next_pem:
        print(f"Next SHA-256:    {fingerprint(next_pem)}")


def split_signed_package(
    package: bytes, minimum_payload_size: int, maximum_payload_size: int
) -> tuple[bytes, bytes]:
    if (
        len(package)
        <= minimum_payload_size + SIGNATURE_SIZE + LENGTH_TRAILER.size
    ):
        raise VerificationError("signed package is too short")
    signature_length = LENGTH_TRAILER.unpack_from(
        package, len(package) - LENGTH_TRAILER.size
    )[0]
    if signature_length != SIGNATURE_SIZE:
        raise VerificationError(
            f"signature trailer is {signature_length} bytes, expected "
            f"{SIGNATURE_SIZE}"
        )
    payload_end = len(package) - SIGNATURE_SIZE - LENGTH_TRAILER.size
    payload = package[:payload_end]
    signature = package[payload_end : payload_end + SIGNATURE_SIZE]
    if len(payload) > maximum_payload_size:
        raise VerificationError(
            f"firmware payload is {len(payload)} bytes, maximum is "
            f"{maximum_payload_size}"
        )
    return payload, signature


def split_package(package: bytes) -> tuple[bytes, bytes]:
    return split_signed_package(package, STAGE3_SIZE, MAX_IMAGE_SIZE)


def read_c_string(
    data: bytes, offset: int, length: int, field_name: str
) -> str:
    field = data[offset : offset + length]
    if len(field) != length or b"\0" not in field:
        raise VerificationError(
            f"ESP32 {field_name} is not NUL-terminated"
        )
    raw = field.split(b"\0", 1)[0]
    try:
        return raw.decode("ascii")
    except UnicodeDecodeError as error:
        raise VerificationError(
            f"ESP32 {field_name} is not ASCII"
        ) from error


def verify_esp32_firmware_image(payload: bytes) -> tuple[str, str]:
    minimum_size = ESP32_APP_DESC_OFFSET + ESP32_APP_DESC_SIZE + 32
    if len(payload) <= minimum_size:
        raise VerificationError("ESP32 firmware image is too short")
    if len(payload) > ESP32_OTA_SLOT_SIZE:
        raise VerificationError(
            f"ESP32 firmware payload is {len(payload)} bytes, OTA slot is "
            f"{ESP32_OTA_SLOT_SIZE} bytes"
        )
    if payload[0] != ESP32_IMAGE_MAGIC:
        raise VerificationError("ESP32 firmware image magic is invalid")
    app_magic = struct.unpack_from("<I", payload, ESP32_APP_DESC_OFFSET)[0]
    if app_magic != ESP32_APP_DESC_MAGIC:
        raise VerificationError("ESP32 application descriptor is invalid")
    version = read_c_string(
        payload, ESP32_APP_VERSION_OFFSET, ESP32_APP_TEXT_LENGTH,
        "application version",
    )
    project = read_c_string(
        payload, ESP32_APP_PROJECT_OFFSET, ESP32_APP_TEXT_LENGTH,
        "project name",
    )
    if not version:
        raise VerificationError("ESP32 application version is empty")
    if re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._+-]{0,30}", version) is None:
        raise VerificationError(
            "ESP32 application version contains unsafe characters"
        )
    if project != ESP32_PROJECT_NAME:
        raise VerificationError(
            f"ESP32 project is {project!r}, expected {ESP32_PROJECT_NAME!r}"
        )
    expected_hash = payload[-32:]
    measured_hash = hashlib.sha256(payload[:-32]).digest()
    if measured_hash != expected_hash:
        raise VerificationError("ESP32 image validation hash is invalid")
    return project, version


def sign_bytes(key: rsa.RSAPrivateKey, payload: bytes) -> bytes:
    signature = key.sign(payload, padding.PKCS1v15(), hashes.SHA256())
    if len(signature) != SIGNATURE_SIZE:
        raise VerificationError("unexpected RSA signature length")
    return payload + signature + LENGTH_TRAILER.pack(len(signature))


def verify_signature(
    key: rsa.RSAPublicKey, payload: bytes, signature: bytes
) -> None:
    try:
        key.verify(signature, payload, padding.PKCS1v15(), hashes.SHA256())
    except InvalidSignature as error:
        raise VerificationError("firmware package signature is invalid") from error


def sign_package(args: argparse.Namespace) -> None:
    key = load_private_key(args.private_key)
    firmware = args.firmware.resolve()
    verify_firmware(firmware)
    if args.linker:
        verify_linker(args.linker.resolve())
    payload = firmware.read_bytes()
    package = sign_bytes(key, payload)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(package)
    print(
        f"PASS: signed {len(payload)}-byte MODERN2USB image as "
        f"{len(package)}-byte package: {args.output}"
    )
    print(f"Signed with {key_role(key)}")


def verify_package(args: argparse.Namespace) -> None:
    key = load_public_key(args.public_key)
    package = args.package.read_bytes()
    payload, signature = split_package(package)
    verify_signature(key, payload, signature)

    verify_firmware_image(payload)
    if args.linker:
        verify_linker(args.linker.resolve())
    print(
        "PASS: signed MODERN2USB updater package "
        f"payload={len(payload)} package={len(package)} "
        f"sha256={hashlib.sha256(payload).hexdigest()}"
    )


def sign_esp32_package(args: argparse.Namespace) -> None:
    key = load_private_key(args.private_key)
    payload = args.firmware.resolve().read_bytes()
    project, version = verify_esp32_firmware_image(payload)
    package = sign_bytes(key, payload)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(package)
    print(
        f"PASS: signed {len(payload)}-byte {project} {version} ESP32 image as "
        f"{len(package)}-byte package: {args.output}"
    )
    print(f"Signed with {key_role(key)}")


def verify_esp32_package(args: argparse.Namespace) -> None:
    key = load_public_key(args.public_key)
    package = args.package.read_bytes()
    payload, signature = split_signed_package(
        package,
        ESP32_APP_DESC_OFFSET + ESP32_APP_DESC_SIZE,
        ESP32_OTA_SLOT_SIZE,
    )
    verify_signature(key, payload, signature)
    project, version = verify_esp32_firmware_image(payload)
    print(
        f"PASS: signed {project} {version} ESP32 updater package "
        f"payload={len(payload)} package={len(package)} "
        f"sha256={hashlib.sha256(payload).hexdigest()}"
    )


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)

    keygen = commands.add_parser("keygen", help="generate an RSA-2048 trust key")
    keygen.add_argument(
        "--role",
        choices=("dev", "release"),
        default="dev",
        help="release keys are passphrase-protected (asked on the terminal)",
    )
    keygen.add_argument("--private-key", type=pathlib.Path, required=True)
    keygen.add_argument("--public-key", type=pathlib.Path, required=True)
    keygen.add_argument("--trust-header", type=pathlib.Path, required=True)
    keygen.add_argument("--next-public-key", type=pathlib.Path)
    keygen.add_argument("--force", action="store_true")
    keygen.set_defaults(handler=generate_key)

    trust_header = commands.add_parser(
        "trust-header",
        help="generate the firmware trust header from current/next public keys",
    )
    trust_header.add_argument(
        "--current-public-key", type=pathlib.Path, required=True
    )
    trust_header.add_argument("--next-public-key", type=pathlib.Path)
    trust_header.add_argument("--output", type=pathlib.Path, required=True)
    trust_header.add_argument("--force", action="store_true")
    trust_header.set_defaults(handler=write_trust_header)

    sign = commands.add_parser("sign", help="sign a verified raw RP2040 BIN")
    sign.add_argument("--private-key", type=pathlib.Path, required=True)
    sign.add_argument("--firmware", type=pathlib.Path, required=True)
    sign.add_argument("--output", type=pathlib.Path, required=True)
    sign.add_argument("--linker", type=pathlib.Path)
    sign.set_defaults(handler=sign_package)

    verify = commands.add_parser("verify", help="verify a signed update package")
    verify.add_argument("--public-key", type=pathlib.Path, required=True)
    verify.add_argument("--package", type=pathlib.Path, required=True)
    verify.add_argument("--linker", type=pathlib.Path)
    verify.set_defaults(handler=verify_package)

    sign_esp32 = commands.add_parser(
        "sign-esp32", help="sign a verified production MODERN2USB ESP32 BIN"
    )
    sign_esp32.add_argument("--private-key", type=pathlib.Path, required=True)
    sign_esp32.add_argument("--firmware", type=pathlib.Path, required=True)
    sign_esp32.add_argument("--output", type=pathlib.Path, required=True)
    sign_esp32.set_defaults(handler=sign_esp32_package)

    verify_esp32 = commands.add_parser(
        "verify-esp32", help="verify a signed MODERN2USB ESP32 update package"
    )
    verify_esp32.add_argument("--public-key", type=pathlib.Path, required=True)
    verify_esp32.add_argument("--package", type=pathlib.Path, required=True)
    verify_esp32.set_defaults(handler=verify_esp32_package)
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
