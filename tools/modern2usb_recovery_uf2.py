#!/usr/bin/env python3
"""Append a power-loss-safe direct-recovery override to a MODERN2USB UF2."""

from __future__ import annotations

import argparse
import binascii
import pathlib
import struct
import sys


UF2_BLOCK_SIZE = 512
UF2_PAYLOAD_SIZE = 256
UF2_MAGIC_START0 = 0x0A324655
UF2_MAGIC_START1 = 0x9E5D5157
UF2_MAGIC_END = 0x0AB16F30
UF2_FLAG_NOT_MAIN_FLASH = 0x00000001
UF2_FLAG_FAMILY_ID = 0x00002000
RP2040_FAMILY_ID = 0xE48BFF56
XIP_BASE = 0x10000000
PRIMARY_SLOT_END = 0x0A0000
META_OFFSETS = (0x142000, 0x143000)
OVERRIDE_MAGIC = 0x56524352
OVERRIDE_SCHEMA = 1
OVERRIDE_MARKER = 0xA5
PRODUCT_MODERN2USB = 1
MCU_RP2040 = 1
BOOT_LAYOUT_STAGE3_V2 = 2
HEADER = struct.Struct("<8I")
OVERRIDE_PREFIX = struct.Struct("<IBBBBB3xII")


class Uf2Error(RuntimeError):
    """Raised when the direct-recovery UF2 contract is violated."""


def recovery_payload(primary: bytes) -> bytes:
    prefix = OVERRIDE_PREFIX.pack(
        OVERRIDE_MAGIC,
        OVERRIDE_SCHEMA,
        OVERRIDE_MARKER,
        PRODUCT_MODERN2USB,
        MCU_RP2040,
        BOOT_LAYOUT_STAGE3_V2,
        len(primary),
        binascii.crc32(primary) & 0xFFFFFFFF,
    )
    crc = binascii.crc32(prefix) & 0xFFFFFFFF
    return prefix + struct.pack("<I", crc) + bytes(
        [0xFF] * (UF2_PAYLOAD_SIZE - len(prefix) - 4)
    )


def parse_blocks(data: bytes) -> list[bytearray]:
    if not data or len(data) % UF2_BLOCK_SIZE:
        raise Uf2Error("UF2 length is not a nonzero multiple of 512 bytes")
    blocks = [
        bytearray(data[offset : offset + UF2_BLOCK_SIZE])
        for offset in range(0, len(data), UF2_BLOCK_SIZE)
    ]
    for index, block in enumerate(blocks):
        fields = HEADER.unpack_from(block)
        if fields[0] != UF2_MAGIC_START0 or fields[1] != UF2_MAGIC_START1:
            raise Uf2Error(f"block {index} has invalid start magic")
        if struct.unpack_from("<I", block, 508)[0] != UF2_MAGIC_END:
            raise Uf2Error(f"block {index} has invalid end magic")
        if fields[4] != UF2_PAYLOAD_SIZE:
            raise Uf2Error(f"block {index} is not a 256-byte RP2040 block")
        if fields[2] & UF2_FLAG_NOT_MAIN_FLASH:
            raise Uf2Error(f"block {index} will not program main flash")
        if not fields[2] & UF2_FLAG_FAMILY_ID or fields[7] != RP2040_FAMILY_ID:
            raise Uf2Error(f"block {index} is not tagged for RP2040")
        if fields[5] != index or fields[6] != len(blocks):
            raise Uf2Error(f"block {index} has inconsistent numbering")
    return blocks


def primary_image(blocks: list[bytearray]) -> bytes:
    by_offset: dict[int, bytes] = {}
    for index, block in enumerate(blocks):
        target = HEADER.unpack_from(block)[3]
        if target < XIP_BASE or target + UF2_PAYLOAD_SIZE > XIP_BASE + PRIMARY_SLOT_END:
            raise Uf2Error(
                f"source block {index} writes outside the primary slot"
            )
        offset = target - XIP_BASE
        if offset in by_offset:
            raise Uf2Error(f"source block {index} duplicates offset 0x{offset:X}")
        by_offset[offset] = bytes(block[32:288])
    if not by_offset:
        raise Uf2Error("UF2 has no primary image blocks")
    end = max(by_offset) + UF2_PAYLOAD_SIZE
    expected = set(range(0, end, UF2_PAYLOAD_SIZE))
    if set(by_offset) != expected:
        raise Uf2Error("UF2 primary image is not contiguous from flash offset zero")
    return b"".join(by_offset[offset] for offset in sorted(by_offset))


def primary_block_count(blocks: list[bytearray]) -> int:
    """How many leading blocks write the primary slot."""
    count = 0
    for block in blocks:
        target = HEADER.unpack_from(block)[3]
        if target < XIP_BASE or target + UF2_PAYLOAD_SIZE > XIP_BASE + PRIMARY_SLOT_END:
            break
        count += 1
    return count


def has_recovery_tail(blocks: list[bytearray]) -> bool:
    # The tail follows the primary image directly. Blocks after it, such as the
    # SDL controller table (tools/modern2usb_sdl_table.py), are outside this
    # contract and are checked by whoever accepts them.
    count = primary_block_count(blocks)
    if count == 0 or len(blocks) < count + len(META_OFFSETS):
        return False
    primary = primary_image(blocks[:count])
    payload = recovery_payload(primary)
    tail = blocks[count:count + len(META_OFFSETS)]
    for block, offset in zip(tail, META_OFFSETS):
        fields = HEADER.unpack_from(block)
        if fields[3] != XIP_BASE + offset or block[32:288] != payload:
            return False
    return True


def append_recovery_override(data: bytes) -> bytes:
    blocks = parse_blocks(data)
    if has_recovery_tail(blocks):
        return data
    primary = primary_image(blocks)

    total = len(blocks) + len(META_OFFSETS)
    for block in blocks:
        struct.pack_into("<I", block, 24, total)
    payload = recovery_payload(primary)
    for offset in META_OFFSETS:
        block = bytearray([0] * UF2_BLOCK_SIZE)
        HEADER.pack_into(
            block,
            0,
            UF2_MAGIC_START0,
            UF2_MAGIC_START1,
            UF2_FLAG_FAMILY_ID,
            XIP_BASE + offset,
            UF2_PAYLOAD_SIZE,
            len(blocks),
            total,
            RP2040_FAMILY_ID,
        )
        block[32:288] = payload
        struct.pack_into("<I", block, 508, UF2_MAGIC_END)
        blocks.append(block)
    return b"".join(blocks)


def patch_file(path: pathlib.Path) -> None:
    original = path.read_bytes()
    patched = append_recovery_override(original)
    if patched != original:
        path.write_bytes(patched)
    persisted = parse_blocks(path.read_bytes())
    if not has_recovery_tail(persisted):
        raise Uf2Error("persisted UF2 recovery tail failed read-back validation")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("uf2", type=pathlib.Path)
    args = parser.parse_args(argv)
    try:
        patch_file(args.uf2)
    except (OSError, Uf2Error) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        return 1
    print(f"PASS: MODERN2USB BOOTSEL recovery override: {args.uf2}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
