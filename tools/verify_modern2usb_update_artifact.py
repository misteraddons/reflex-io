#!/usr/bin/env python3
"""Verify that a built MODERN2USB BIN is safe for the staged RP2040 updater."""

from __future__ import annotations

import argparse
import hashlib
import pathlib
import re
import struct
import sys

import modern2usb_sdl_table as sdl_table
from modern2usb_recovery_uf2 import (
    Uf2Error,
    has_recovery_tail,
    parse_blocks,
    primary_image,
)


ROOT = pathlib.Path(__file__).resolve().parents[1]
DEFAULT_BUILD_DIR = ROOT / ".pio" / "build" / "modern2usb"

XIP_BASE = 0x10000000
PHYSICAL_FLASH_END = 0x200000
PRIMARY_SLOT_END = 0x0A0000
APPLICATION_END = PRIMARY_SLOT_END
ROLLBACK_SLOT_START = 0x0A0000
ROLLBACK_SLOT_END = 0x140000
ROLLBACK_META_A_START = 0x140000
ROLLBACK_META_A_END = 0x141000
ROLLBACK_META_B_START = 0x141000
ROLLBACK_META_B_END = 0x142000
RECOVERY_META_A_START = 0x142000
RECOVERY_META_A_END = 0x143000
RECOVERY_META_B_START = 0x143000
RECOVERY_META_B_END = 0x144000
SETTINGS_JOURNAL_START = 0x144000
SETTINGS_JOURNAL_END = 0x146000
SDL_TABLE_START = 0x146000
SDL_TABLE_END = 0x14E000
FILESYSTEM_START = 0x154000
FILESYSTEM_END = 0x1FC000
EEPROM_START = 0x1FC000
EEPROM_END = 0x1FD000
RAW_STORE_START = 0x1FD000
RAW_STORE_END = 0x200000
FLASH_SECTOR_SIZE = 0x1000

STAGE3_SIZE = 12 * 1024
MAX_IMAGE_SIZE = 640 * 1024
MIN_PRODUCTION_HEADROOM = 2 * 1024
FILESYSTEM_SIZE = 672 * 1024
PARTITION_WORD_OFFSET = 0x2FF0

MANIFEST = struct.Struct("<II8BII")
MANIFEST_MAGIC = 0x32465752
PRODUCT_MAGIC = 0x53553255
MANIFEST_SCHEMA = 1
PRODUCT_MODERN2USB = 1
MCU_RP2040 = 1
BOOT_LAYOUT_STAGE3_V2 = 2
STAGE3_REGION_HASH_PATH = (
    ROOT / "firmware/targets/modern2usb/rp2040/stage3" / "stage3_region.sha256"
)


class VerificationError(RuntimeError):
    """Raised when an updater artifact violates its production contract."""


def parse_integer(value: str) -> int:
    return int(value.strip(), 0)


def linker_value(linker: str, symbol: str) -> int:
    match = re.search(
        rf"PROVIDE\s*\(\s*{re.escape(symbol)}\s*=\s*([0-9A-Fa-fx]+)\s*\)",
        linker,
    )
    if match is None:
        raise VerificationError(f"{symbol} is missing from the linker script")
    return parse_integer(match.group(1))


def verify_linker(linker_path: pathlib.Path) -> dict[str, int]:
    if not linker_path.is_file():
        raise VerificationError(
            f"linker script not found: {linker_path}; run pio run -e modern2usb"
        )
    linker = linker_path.read_text(encoding="utf-8")
    flash = re.search(
        r"FLASH\(rx\)\s*:\s*ORIGIN\s*=\s*([0-9A-Fa-fx]+)\s*,"
        r"\s*LENGTH\s*=\s*([0-9A-Fa-fx]+)",
        linker,
    )
    if flash is None:
        raise VerificationError("FLASH region is missing from the linker script")
    flash_origin = parse_integer(flash.group(1))
    flash_length = parse_integer(flash.group(2))
    fs_start = linker_value(linker, "_FS_start")
    fs_end = linker_value(linker, "_FS_end")
    eeprom_start = linker_value(linker, "_EEPROM_start")

    expected = {
        "flash_origin": XIP_BASE,
        "flash_length": APPLICATION_END,
        "fs_start": XIP_BASE + FILESYSTEM_START,
        "fs_end": XIP_BASE + FILESYSTEM_END,
        "eeprom_start": XIP_BASE + EEPROM_START,
    }
    actual = {
        "flash_origin": flash_origin,
        "flash_length": flash_length,
        "fs_start": fs_start,
        "fs_end": fs_end,
        "eeprom_start": eeprom_start,
    }
    for name, wanted in expected.items():
        if actual[name] != wanted:
            raise VerificationError(
                f"{name} is 0x{actual[name]:08X}, expected 0x{wanted:08X}"
            )
    if fs_end - fs_start != FILESYSTEM_SIZE:
        raise VerificationError(
            f"LittleFS is {fs_end - fs_start} bytes, expected {FILESYSTEM_SIZE}"
        )

    layout_source = (
        ROOT / "firmware" / "core" / "reserved_flash_layout.h"
    ).read_text(encoding="utf-8")
    required_layout_tokens = (
        "XIP_BASE + (2u * 1024u * 1024u)",
        "REFLEX_RP2040_PHYSICAL_FLASH_END - FLASH_SECTOR_SIZE",
        "REFLEX_RP2040_PHYSICAL_FLASH_END - (2u * FLASH_SECTOR_SIZE)",
        "REFLEX_RP2040_PHYSICAL_FLASH_END - (3u * FLASH_SECTOR_SIZE)",
    )
    for token in required_layout_tokens:
        if token not in layout_source:
            raise VerificationError(
                f"reserved raw-flash layout is missing: {token}"
            )

    rollback_layout = (
        ROOT / "firmware" / "core" /
        "rp2040_update_rollback_layout.h"
    ).read_text(encoding="utf-8")
    rollback_format = (
        ROOT / "firmware" / "core" /
        "rp2040_update_rollback_format.h"
    ).read_text(encoding="utf-8")
    rollback_contract = rollback_format + "\n" + rollback_layout
    required_rollback_tokens = (
        "MODERN2USB_RP2040_PRIMARY_SLOT_SIZE (640u * 1024u)",
        "MODERN2USB_RP2040_BACKUP_SLOT_OFFSET 0x0A0000u",
        "MODERN2USB_RP2040_ROLLBACK_META_A_OFFSET 0x140000u",
        "MODERN2USB_RP2040_ROLLBACK_META_B_OFFSET 0x141000u",
        "MODERN2USB_RP2040_RECOVERY_META_A_OFFSET 0x142000u",
        "MODERN2USB_RP2040_RECOVERY_META_B_OFFSET 0x143000u",
        "MODERN2USB_RP2040_SETTINGS_JOURNAL_DATA_OFFSET 0x144000u",
        "MODERN2USB_RP2040_SETTINGS_JOURNAL_CONTROL_OFFSET 0x145000u",
        "MODERN2USB_RP2040_SDL_TABLE_OFFSET 0x146000u",
        "MODERN2USB_RP2040_SDL_TABLE_SIZE (32u * 1024u)",
        "MODERN2USB_RP2040_FILESYSTEM_OFFSET 0x154000u",
    )
    for token in required_rollback_tokens:
        if token not in rollback_contract:
            raise VerificationError(
                f"RP2040 rollback layout is missing: {token}"
            )
    platformio = (ROOT / "platformio.ini").read_text(encoding="utf-8")
    modern2usb_match = re.search(
        r"^\[env:modern2usb\]\s*(.*?)(?=^\[env:|\Z)",
        platformio,
        re.MULTILINE | re.DOTALL,
    )
    if modern2usb_match is None:
        raise VerificationError("MODERN2USB PlatformIO environment is missing")
    modern2usb_environment = modern2usb_match.group(1)
    for token in (
        "build_unflags =\n  -DPICO_FLASH_SIZE_BYTES=2084864",
        "-DPICO_FLASH_SIZE_BYTES=2097152",
    ):
        if token not in modern2usb_environment:
            raise VerificationError(
                "MODERN2USB does not force flash erase/program bounds to the "
                "physical 2 MiB device"
            )

    regions = (
        ("primary application", 0, PRIMARY_SLOT_END),
        ("rollback image", ROLLBACK_SLOT_START, ROLLBACK_SLOT_END),
        ("rollback metadata A", ROLLBACK_META_A_START, ROLLBACK_META_A_END),
        ("rollback metadata B", ROLLBACK_META_B_START, ROLLBACK_META_B_END),
        ("recovery metadata A", RECOVERY_META_A_START, RECOVERY_META_A_END),
        ("recovery metadata B", RECOVERY_META_B_START, RECOVERY_META_B_END),
        ("settings journal", SETTINGS_JOURNAL_START, SETTINGS_JOURNAL_END),
        ("SDL controller table", SDL_TABLE_START, SDL_TABLE_END),
        ("LittleFS", FILESYSTEM_START, FILESYSTEM_END),
        ("EEPROM", EEPROM_START, EEPROM_END),
        ("raw stores", RAW_STORE_START, RAW_STORE_END),
    )
    for (left_name, left_start, left_end), (
        right_name,
        right_start,
        right_end,
    ) in zip(regions, regions[1:]):
        if left_start >= left_end or right_start >= right_end:
            raise VerificationError("a flash region is empty or reversed")
        if left_end > right_start:
            raise VerificationError(
                f"{left_name} overlaps {right_name}: "
                f"0x{left_end:X} > 0x{right_start:X}"
            )
    if regions[-1][2] != PHYSICAL_FLASH_END:
        raise VerificationError("reserved raw stores do not end at 2 MiB")
    if RAW_STORE_END - RAW_STORE_START != 3 * FLASH_SECTOR_SIZE:
        raise VerificationError("reserved raw stores are not exactly three sectors")
    if ROLLBACK_META_B_END > FILESYSTEM_START:
        raise VerificationError("rollback metadata extends into LittleFS")
    return actual


def manifest_offsets(image: bytes) -> list[int]:
    magic = struct.pack("<I", MANIFEST_MAGIC)
    offsets: list[int] = []
    start = 0
    while True:
        offset = image.find(magic, start)
        if offset < 0:
            return offsets
        if offset + MANIFEST.size <= len(image):
            offsets.append(offset)
        start = offset + 1


def verify_firmware_image(image: bytes) -> dict[str, object]:
    if not STAGE3_SIZE < len(image) <= MAX_IMAGE_SIZE:
        raise VerificationError(
            f"firmware size {len(image)} is outside "
            f"{STAGE3_SIZE + 1}..{MAX_IMAGE_SIZE} bytes"
        )
    if len(image) > PRIMARY_SLOT_END:
        raise VerificationError("firmware extends into the rollback image slot")

    expected_stage3_hash = STAGE3_REGION_HASH_PATH.read_text(
        encoding="ascii"
    ).strip().lower()
    if not re.fullmatch(r"[0-9a-f]{64}", expected_stage3_hash):
        raise VerificationError(
            f"invalid stage3 region hash contract: {STAGE3_REGION_HASH_PATH}"
        )
    actual_stage3_hash = hashlib.sha256(image[:STAGE3_SIZE]).hexdigest()
    if actual_stage3_hash != expected_stage3_hash:
        raise VerificationError(
            "firmware stage3 region does not match the reviewed MODERN2USB "
            f"stage3-v2 identity: {actual_stage3_hash} != "
            f"{expected_stage3_hash}"
        )

    offsets = manifest_offsets(image)
    structural_offsets: list[int] = []
    for offset in offsets:
        candidate = MANIFEST.unpack_from(image, offset)
        if (
            candidate[0] == MANIFEST_MAGIC
            and candidate[1] == PRODUCT_MAGIC
            and candidate[2] == MANIFEST_SCHEMA
            and candidate[3] != 0
            and candidate[4] != 0
            and candidate[5] != 0
            and candidate[9] == 0
            and candidate[10] != 0
            and candidate[10] % FLASH_SECTOR_SIZE == 0
            and STAGE3_SIZE < candidate[11] <= PHYSICAL_FLASH_END
        ):
            structural_offsets.append(offset)
    if len(structural_offsets) != 1:
        raise VerificationError(
            "expected exactly one structurally valid Reflex firmware "
            f"manifest, found {len(structural_offsets)} "
            f"({len(offsets)} magic hits)"
        )
    values = MANIFEST.unpack_from(image, structural_offsets[0])
    (
        magic,
        product_magic,
        schema,
        product,
        mcu,
        boot_layout,
        version_major,
        version_minor,
        version_patch,
        reserved,
        filesystem_size,
        maximum_image_size,
    ) = values
    expected = (
        MANIFEST_MAGIC,
        PRODUCT_MAGIC,
        MANIFEST_SCHEMA,
        PRODUCT_MODERN2USB,
        MCU_RP2040,
        BOOT_LAYOUT_STAGE3_V2,
        0,
        FILESYSTEM_SIZE,
        MAX_IMAGE_SIZE,
    )
    actual = (
        magic,
        product_magic,
        schema,
        product,
        mcu,
        boot_layout,
        reserved,
        filesystem_size,
        maximum_image_size,
    )
    if actual != expected:
        raise VerificationError(
            "firmware manifest fields do not match the MODERN2USB updater contract"
        )

    partition_words = struct.unpack_from("<4I", image, PARTITION_WORD_OFFSET)
    expected_words = (
        XIP_BASE + FILESYSTEM_START,
        XIP_BASE + FILESYSTEM_END,
        XIP_BASE + EEPROM_START,
        APPLICATION_END,
    )
    if partition_words != expected_words:
        formatted = ", ".join(f"0x{word:08X}" for word in partition_words)
        raise VerificationError(
            f"PicoOTA partition words are [{formatted}], expected "
            "the 672 KiB MODERN2USB update layout"
        )

    return {
        "size": len(image),
        "manifest_offset": structural_offsets[0],
        "version": f"{version_major}.{version_minor}.{version_patch}",
        "md5": hashlib.md5(image).hexdigest(),
        "stage3_sha256": actual_stage3_hash,
    }


def verify_production_headroom(firmware: dict[str, object]) -> int:
    headroom = MAX_IMAGE_SIZE - int(firmware["size"])
    if headroom < MIN_PRODUCTION_HEADROOM:
        raise VerificationError(
            f"production firmware leaves only {headroom} bytes of rollback-slot "
            f"headroom; require at least {MIN_PRODUCTION_HEADROOM} bytes"
        )
    return headroom


def verify_firmware(firmware_path: pathlib.Path) -> dict[str, object]:
    if not firmware_path.is_file():
        raise VerificationError(
            f"firmware BIN not found: {firmware_path}; run pio run -e modern2usb"
        )
    firmware = verify_firmware_image(firmware_path.read_bytes())
    firmware["headroom"] = verify_production_headroom(firmware)
    return firmware


def verify_recovery_uf2(
    uf2_path: pathlib.Path, firmware_image: bytes
) -> dict[str, int]:
    if not uf2_path.is_file():
        raise VerificationError(
            f"BOOTSEL recovery UF2 not found: {uf2_path}"
        )
    try:
        blocks = parse_blocks(uf2_path.read_bytes())
        if not has_recovery_tail(blocks):
            raise VerificationError(
                "MODERN2USB UF2 lacks its validated dual-copy recovery override"
            )
        primary_blocks, _tail, table_blocks = sdl_table.split_bootsel_blocks(
            blocks
        )
        uf2_primary = primary_image(primary_blocks)
        if uf2_primary[: len(firmware_image)] != firmware_image:
            raise VerificationError(
                "MODERN2USB UF2 primary image does not match firmware.bin"
            )
        expected_padded_size = (
            (len(firmware_image) + 255) // 256
        ) * 256
        if len(uf2_primary) != expected_padded_size or any(
            uf2_primary[len(firmware_image) :]
        ):
            raise VerificationError(
                "MODERN2USB UF2 has unexpected primary-image padding"
            )
        # Every block after the tail must form one valid SDL controller table
        # in its own region; a UF2 without it gives the image no SDL rows.
        table = sdl_table.table_from_blocks(table_blocks)
    except (Uf2Error, sdl_table.TableError) as error:
        raise VerificationError(str(error)) from error
    return {"blocks": len(blocks), "sdl_table_bytes": len(table)}


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--firmware",
        type=pathlib.Path,
        default=DEFAULT_BUILD_DIR / "firmware.bin",
    )
    parser.add_argument(
        "--linker",
        type=pathlib.Path,
        default=DEFAULT_BUILD_DIR / "memmap_default.ld",
    )
    parser.add_argument(
        "--uf2",
        type=pathlib.Path,
        default=DEFAULT_BUILD_DIR / "firmware.uf2",
    )
    parser.add_argument(
        "--skip-uf2",
        action="store_true",
        help=argparse.SUPPRESS,
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    try:
        linker = verify_linker(args.linker.resolve())
        firmware = verify_firmware(args.firmware.resolve())
        uf2 = None if args.skip_uf2 else verify_recovery_uf2(
            args.uf2.resolve(), args.firmware.resolve().read_bytes()
        )
    except (OSError, struct.error, VerificationError) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        return 1
    print(
        "PASS: MODERN2USB updater artifact "
        f"size={firmware['size']} headroom={firmware['headroom']} "
        f"version={firmware['version']} "
        f"manifest=0x{firmware['manifest_offset']:X} "
        f"app_end=0x{linker['flash_length']:X} "
        f"md5={firmware['md5']} "
        f"stage3_sha256={firmware['stage3_sha256']}"
        + (
            f" recovery_uf2_blocks={uf2['blocks']}"
            f" sdl_table_bytes={uf2['sdl_table_bytes']}"
            if uf2 is not None else ""
        )
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
