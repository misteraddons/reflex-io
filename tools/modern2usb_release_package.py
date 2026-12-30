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
LICENSE_PDF = "Adapt-Modern-Licenses.pdf"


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


def license_pdf(directory: Path) -> bytes:
    """Render the notices and attach each original file, preserving its exact bytes.

    Both shipped update clients skip PDFs, and a single file keeps the bundle
    within their entry limit. Use built-in Courier and fixed object order so
    packaging and verification need neither installed fonts nor a PDF tool.
    """
    objects = [b"", b"", b"<< /Type /Font /Subtype /Type1 /BaseFont /Courier /Encoding /WinAnsiEncoding >>"]
    pages = []
    attachments = []

    def stream(data: bytes, fields: bytes = b"") -> int:
        objects.append(b"<< /Length %d " % len(data) + fields + b" >>\nstream\n" + data + b"\nendstream")
        return len(objects)

    for index, rel in enumerate(NOTICE_PATHS, 1):
        original = (directory / rel).read_bytes()
        name = f"{index:02d}-{Path(rel).name}".encode("ascii")
        attachment = stream(original, b"/Type /EmbeddedFile")
        attachments.append(b"(%s) << /Type /Filespec /F (%s) /Desc (%s) /EF << /F %d 0 R >> >>"
                           % (name, name, rel.encode("ascii"), attachment))
        lines = []
        for line in original.decode("utf-8").splitlines():
            line = line.expandtabs().encode("cp1252")
            if not line:
                lines.append(b"")
            for i in range(0, len(line), 100):
                lines.append(line[i:i + 100])
        for start in range(0, len(lines), 64):
            text = [rel.encode("ascii"), b"", *lines[start:start + 64]]
            content = bytearray(b"BT /F 9 Tf 11 TL 36 756 Td\n")
            for line in text:
                escaped = line.replace(b"\\", b"\\\\").replace(b"(", b"\\(").replace(b")", b"\\)")
                content.extend(b"(" + escaped + b") Tj T*\n")
            content.extend(b"ET")
            page_stream = stream(bytes(content))
            objects.append(b"<< /Type /Page /Parent 2 0 R /Contents %d 0 R >>" % page_stream)
            pages.append(b"%d 0 R" % len(objects))

    objects[0] = (b"<< /Type /Catalog /Pages 2 0 R /Names << /EmbeddedFiles << /Names ["
                  + b" ".join(attachments) + b"] >> >> >>")
    objects[1] = (b"<< /Type /Pages /MediaBox [0 0 612 792] /Resources << /Font << /F 3 0 R >> >> "
                  b"/Count %d /Kids [" % len(pages) + b" ".join(pages) + b"] >>")
    pdf = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
    offsets = []
    for number, obj in enumerate(objects, 1):
        offsets.append(len(pdf))
        pdf.extend(b"%d 0 obj\n" % number + obj + b"\nendobj\n")
    xref = len(pdf)
    pdf.extend(b"xref\n0 %d\n0000000000 65535 f \n" % (len(objects) + 1))
    for offset in offsets:
        pdf.extend(b"%010d 00000 n \n" % offset)
    pdf.extend(b"trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (len(objects) + 1, xref))
    return bytes(pdf)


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
                 manual_pdf: Path | None = None,
                 esp32_rom_dir: Path | None = None) -> list[dict]:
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
        licenses = license_pdf(ROOT)
        (stage / LICENSE_PDF).write_bytes(licenses)
        # Single-file product bundle for Adapt.html & Adapt Manager; fixed timestamps keep hashes deterministic.
        zip_path = stage / zip_name
        uf2_member_name = f"Adapt-Modern-FWv{version}.uf2" if version else uf2.name
        zip_members: list[tuple[str, bytes]] = [
            (pair_name, pair_bytes),
            (esp_name, esp_bytes),
            (rp_name, rp_bytes),
            (uf2_member_name, uf2.read_bytes()),
            (LICENSE_PDF, licenses),
        ]
        if manual_pdf is not None:
            manual_path = Path(manual_pdf)
            zip_members.append((manual_path.name, manual_path.read_bytes()))
        if esp32_rom_dir is not None:
            rom_root = Path(esp32_rom_dir)
            for src_name, dst_name in (
                ("bootloader.bin", "esp32-bootloader.bin"),
                ("partitions.bin", "esp32-partitions.bin"),
                ("ota_data_initial.bin", "esp32-ota_data_initial.bin"),
            ):
                rom_file = rom_root / src_name
                if not rom_file.is_file() or not rom_file.stat().st_size:
                    raise VerificationError(f"missing ESP32 ROM recovery image: {rom_file}")
                zip_members.append((dst_name, rom_file.read_bytes()))
        if len(licenses) > 4 * 1024 * 1024:
            raise VerificationError("license PDF exceeds the 4 MiB update client limit")
        if len({name.casefold() for name, _ in zip_members}) != len(zip_members):
            raise VerificationError("duplicate Modern bundle file")
        with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
            for member_name, payload in zip_members:
                info = zipfile.ZipInfo(member_name, date_time=(2026, 1, 1, 0, 0, 0))
                info.compress_type = zipfile.ZIP_DEFLATED
                archive.writestr(info, payload)
        if zip_path.stat().st_size > 8 * 1024 * 1024:
            raise VerificationError("Modern bundle exceeds the 8 MiB download limit")
        staged = [(stage / rp_name, rp_name, _source(rp2040_package)),
                  (stage / esp_name, esp_name, _source(esp32_package)),
                  (stage / pair_name, pair_name, "generated:modern2usb_pair_manifest"),
                  (stage / LICENSE_PDF, LICENSE_PDF, "generated:modern2usb_licenses"),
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
