#!/usr/bin/env python3
"""Build the MODERN2USB SDL controller table and put it in the BOOTSEL UF2.

USB2DB15 compiles the Linux SDL GameControllerDB rows in
(firmware/input/usb_host/input_usb/sdl_gamecontrollerdb_generated.inc).
MODERN2USB's rollback-sized image cannot carry them, so this packs the same
rows into the flash image that sdl_gamecontrollerdb_table_format.h describes,
and appends it to the UF2 after the recovery tail
(tools/modern2usb_recovery_uf2.py). The image lands in unused flash at
MODERN2USB_RP2040_SDL_TABLE_OFFSET (core/rp2040_update_rollback_format.h).

Placing it after the tail means a copy cut short while writing the table still
leaves a complete primary image and a valid recovery record; the firmware then
finds a bad CRC and reads no table.
"""

from __future__ import annotations

import argparse
import binascii
import pathlib
import re
import struct
import sys

TOOLS = pathlib.Path(__file__).resolve().parent
ROOT = TOOLS.parent
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import modern2usb_recovery_uf2 as recovery  # noqa: E402

DEFAULT_INC = (
    ROOT / "firmware" / "input" / "usb_host" / "input_usb"
    / "sdl_gamecontrollerdb_generated.inc"
)
FORMAT_HEADER = (
    ROOT / "firmware" / "input" / "usb_host" / "input_usb"
    / "sdl_gamecontrollerdb_table_format.h"
)

TABLE_OFFSET = 0x146000
TABLE_SIZE = 32 * 1024
TABLE_END = TABLE_OFFSET + TABLE_SIZE

MAGIC = 0x54445352  # "RSDT"
SCHEMA = 1
SHA256_TEXT = 65
SELECTOR_COUNT = 29
MAPPING_SIZE = SELECTOR_COUNT + 1
IDENTITY_SIZE = 6
NAME_IDENTITY_SIZE = 7
HEADER = struct.Struct("<IBBBBB3xI10H5I65s65s2x")
CRC_SIZE = 4

STAT_NAMES = {
    "kSdlGameControllerDbSourceRecords": "source_records",
    "kSdlGameControllerDbCompatibleRecords": "compatible_records",
    "kSdlGameControllerDbIdentityCount": "identity_count",
    "kSdlGameControllerDbVersionCount": "version_count",
    "kSdlGameControllerDbMappingCount": "mapping_count",
    "kSdlGameControllerDbBlockedIdentityCount": "blocked_identities",
    "kSdlGameControllerDbDeduplicatedPayloadCount": "deduplicated_payloads",
    "kSdlGameControllerDbNamedIdentityCount": "name_identity_count",
    "kSdlGameControllerDbUniqueNameCount": "unique_name_count",
    "kSdlGameControllerDbNameBlobSize": "name_blob_size",
}


class TableError(RuntimeError):
    """Raised when the table, or the UF2 carrying it, breaks the contract."""


def _array_body(text: str, name: str) -> str:
    match = re.search(
        r"constexpr [A-Za-z0-9_]+ " + name + r"\[\] = \{\n(.*?)\n\};",
        text,
        re.DOTALL,
    )
    if match is None:
        raise TableError(f"{name} is missing from the generated table")
    return match.group(1)


def _rows(body: str) -> list[list[int]]:
    rows = []
    for line in body.splitlines():
        values = [int(value, 16) for value in re.findall(r"0x[0-9A-Fa-f]+", line)]
        if values:
            rows.append(values)
    return rows


def parse_generated(path: pathlib.Path = DEFAULT_INC) -> dict[str, object]:
    """Read the rows USB2DB15 compiles in, as plain values."""
    text = path.read_text(encoding="utf-8")
    stats = {}
    for name, key in STAT_NAMES.items():
        match = re.search(rf"constexpr uint16_t {name} = (\d+);", text)
        if match is None:
            raise TableError(f"{name} is missing from the generated table")
        stats[key] = int(match.group(1))
    sha = re.search(
        r'constexpr char kSdlGameControllerDbSourceSha256\[\] = "([0-9a-f]{64})";',
        text,
    )
    if sha is None:
        raise TableError("the source SHA-256 is missing from the generated table")
    # The rows are the upstream snapshot merged with the Reflex overlay; the
    # generator records the overlay's LF-folded hash, and the table keeps it.
    overlay = re.search(r"^// Overlay SHA256 \(LF\): ([0-9a-f]{64}|none)$", text,
                        re.MULTILINE)
    if overlay is None:
        raise TableError("the overlay SHA-256 is missing from the generated table")

    mappings = _rows(_array_body(text, "kSdlGameControllerDbMappings"))
    versions = [value for row in _rows(_array_body(text, "kSdlGameControllerDbVersions"))
                for value in row]
    identities = _rows(_array_body(text, "kSdlGameControllerDbIdentities"))
    name_blob = bytes(
        value for row in _rows(_array_body(text, "kSdlGameControllerDbNameBlob"))
        for value in row
    )
    name_identities = _rows(_array_body(text, "kSdlGameControllerDbNameIdentities"))

    checks = (
        ("mapping_count", len(mappings)),
        ("version_count", len(versions)),
        ("identity_count", len(identities)),
        ("name_identity_count", len(name_identities)),
        ("name_blob_size", len(name_blob)),
    )
    for key, actual in checks:
        if stats[key] != actual:
            raise TableError(f"{key} says {stats[key]} but the table holds {actual}")
    if any(len(row) != MAPPING_SIZE for row in mappings):
        raise TableError("a mapping row is not 29 selectors and a flag")
    if any(len(row) != 4 for row in identities + name_identities):
        raise TableError("an identity row does not have four fields")
    return {
        "stats": stats,
        "sha256": sha.group(1),
        "overlay_sha256": overlay.group(1),
        "mappings": mappings,
        "versions": versions,
        "identities": identities,
        "name_blob": name_blob,
        "name_identities": name_identities,
    }


def _align(data: bytearray) -> None:
    while len(data) % 4:
        data.append(0)


def build_image(rows: dict[str, object]) -> bytes:
    """Pack parsed rows into the flash image the firmware reads."""
    stats = rows["stats"]
    body = bytearray(HEADER.size)
    offsets = {}

    offsets["mappings"] = len(body)
    for row in rows["mappings"]:
        body += bytes(row)
    _align(body)
    offsets["identities"] = len(body)
    for vid, pid, version_index, mapping_index in rows["identities"]:
        body += struct.pack("<HHBB", vid, pid, version_index, mapping_index)
    _align(body)
    offsets["versions"] = len(body)
    for version in rows["versions"]:
        body += struct.pack("<H", version)
    _align(body)
    offsets["name_identities"] = len(body)
    for vid, pid, version_index, name_offset in rows["name_identities"]:
        body += struct.pack("<HHBH", vid, pid, version_index, name_offset)
    _align(body)
    offsets["name_blob"] = len(body)
    body += rows["name_blob"]
    _align(body)

    total_size = len(body) + CRC_SIZE
    if total_size > TABLE_SIZE:
        raise TableError(f"the table needs {total_size} bytes; the region holds {TABLE_SIZE}")
    HEADER.pack_into(
        body, 0,
        MAGIC, SCHEMA, SELECTOR_COUNT, MAPPING_SIZE, IDENTITY_SIZE,
        NAME_IDENTITY_SIZE, total_size,
        stats["mapping_count"], stats["identity_count"], stats["version_count"],
        stats["name_identity_count"], stats["name_blob_size"],
        stats["unique_name_count"], stats["source_records"],
        stats["compatible_records"], stats["blocked_identities"],
        stats["deduplicated_payloads"],
        offsets["mappings"], offsets["identities"], offsets["versions"],
        offsets["name_identities"], offsets["name_blob"],
        rows["sha256"].encode("ascii") + b"\0",
        rows["overlay_sha256"].encode("ascii") + b"\0",
    )
    body += struct.pack("<I", binascii.crc32(bytes(body)) & 0xFFFFFFFF)
    return bytes(body)


def validate_image(image: bytes) -> dict[str, object]:
    """Apply the firmware's acceptance rules (parseTableImage) to an image."""
    if len(image) < HEADER.size + CRC_SIZE:
        raise TableError("the table is shorter than its header")
    fields = HEADER.unpack_from(image)
    (magic, schema, selectors, mapping_size, identity_size, name_identity_size,
     total_size, mapping_count, identity_count, version_count,
     name_identity_count, name_blob_size, _unique, _source, _compatible,
     _blocked, _dedup, mappings_offset, identities_offset, versions_offset,
     name_identities_offset, name_blob_offset, sha, overlay_sha) = fields
    if magic != MAGIC or schema != SCHEMA:
        raise TableError("the table magic or schema is wrong")
    if (selectors, mapping_size, identity_size, name_identity_size) != (
            SELECTOR_COUNT, MAPPING_SIZE, IDENTITY_SIZE, NAME_IDENTITY_SIZE):
        raise TableError("the table record layout does not match the firmware")
    if not HEADER.size + CRC_SIZE <= total_size <= min(len(image), TABLE_SIZE):
        raise TableError("the table size is outside its region")
    if mapping_count >= 0xFF or version_count > 0x100 or name_blob_size == 0:
        raise TableError("the table counts break the firmware's compact indices")
    if sha[-1] != 0 or overlay_sha[-1] != 0:
        raise TableError("a SHA-256 text field is not terminated")
    payload_end = total_size - CRC_SIZE
    for name, offset, length in (
        ("mappings", mappings_offset, mapping_count * MAPPING_SIZE),
        ("identities", identities_offset, identity_count * IDENTITY_SIZE),
        ("versions", versions_offset, version_count * 2),
        ("name identities", name_identities_offset,
         name_identity_count * NAME_IDENTITY_SIZE),
        ("names", name_blob_offset, name_blob_size),
    ):
        if offset < HEADER.size or offset % 4 or offset + length > payload_end:
            raise TableError(f"the {name} section is outside the table")
    if image[name_blob_offset + name_blob_size - 1] != 0:
        raise TableError("the last name is not terminated")
    stored = struct.unpack_from("<I", image, payload_end)[0]
    if binascii.crc32(image[:payload_end]) & 0xFFFFFFFF != stored:
        raise TableError("the table CRC does not match")
    return {"total_size": total_size, "identities": identity_count,
            "mappings": mapping_count, "names": name_identity_count,
            "source_sha256": sha.rstrip(b"\0").decode("ascii"),
            "overlay_sha256": overlay_sha.rstrip(b"\0").decode("ascii")}


def _table_block(index: int, total: int, address: int, payload: bytes) -> bytearray:
    block = bytearray(recovery.UF2_BLOCK_SIZE)
    recovery.HEADER.pack_into(
        block, 0,
        recovery.UF2_MAGIC_START0, recovery.UF2_MAGIC_START1,
        recovery.UF2_FLAG_FAMILY_ID, address, recovery.UF2_PAYLOAD_SIZE,
        index, total, recovery.RP2040_FAMILY_ID,
    )
    block[32:32 + recovery.UF2_PAYLOAD_SIZE] = payload
    struct.pack_into("<I", block, 508, recovery.UF2_MAGIC_END)
    return block


def table_from_blocks(blocks: list[bytearray]) -> bytes:
    """The table image held by the blocks after the recovery tail."""
    if not blocks:
        raise TableError("the UF2 holds no SDL table")
    image = bytearray()
    for position, block in enumerate(blocks):
        address = recovery.HEADER.unpack_from(block)[3]
        expected = recovery.XIP_BASE + TABLE_OFFSET + position * recovery.UF2_PAYLOAD_SIZE
        if address != expected or address + recovery.UF2_PAYLOAD_SIZE > \
                recovery.XIP_BASE + TABLE_END:
            raise TableError(
                f"SDL table block {position} targets 0x{address:08X}, not 0x{expected:08X}"
            )
        image += block[32:32 + recovery.UF2_PAYLOAD_SIZE]
    total_size = validate_image(bytes(image))["total_size"]
    if any(byte != 0xFF for byte in image[total_size:]):
        raise TableError("the SDL table padding is not erased flash (0xFF)")
    if len(image) - total_size >= recovery.UF2_PAYLOAD_SIZE:
        raise TableError("the UF2 carries a whole SDL table block past the table")
    return bytes(image[:total_size])


def split_bootsel_blocks(
    blocks: list[bytearray],
) -> tuple[list[bytearray], list[bytearray], list[bytearray]]:
    """Primary image blocks, the two recovery-tail blocks, then the rest."""
    count = recovery.primary_block_count(blocks)
    tail_end = count + len(recovery.META_OFFSETS)
    return blocks[:count], blocks[count:tail_end], blocks[tail_end:]


def append_table(data: bytes, image: bytes) -> bytes:
    """Append the table after a UF2's valid recovery tail (idempotent)."""
    validate_image(image)
    blocks = recovery.parse_blocks(data)
    if not recovery.has_recovery_tail(blocks):
        raise TableError("append the recovery tail before the SDL table")
    _primary, _tail, rest = split_bootsel_blocks(blocks)
    if rest:
        if table_from_blocks(rest) == image:
            return data
        raise TableError("the UF2 already carries a different SDL table")
    padded = image + b"\xFF" * (-len(image) % recovery.UF2_PAYLOAD_SIZE)
    chunks = [
        padded[offset:offset + recovery.UF2_PAYLOAD_SIZE]
        for offset in range(0, len(padded), recovery.UF2_PAYLOAD_SIZE)
    ]
    total = len(blocks) + len(chunks)
    for block in blocks:
        struct.pack_into("<I", block, 24, total)
    for position, chunk in enumerate(chunks):
        blocks.append(_table_block(
            len(blocks), total,
            recovery.XIP_BASE + TABLE_OFFSET + position * recovery.UF2_PAYLOAD_SIZE,
            chunk,
        ))
    return b"".join(blocks)


def patch_file(uf2: pathlib.Path, inc: pathlib.Path = DEFAULT_INC) -> dict[str, object]:
    image = build_image(parse_generated(inc))
    original = uf2.read_bytes()
    patched = append_table(original, image)
    if patched != original:
        uf2.write_bytes(patched)
    persisted = recovery.parse_blocks(uf2.read_bytes())
    if not recovery.has_recovery_tail(persisted):
        raise TableError("the persisted UF2 lost its recovery tail")
    if table_from_blocks(split_bootsel_blocks(persisted)[2]) != image:
        raise TableError("the persisted UF2 SDL table failed read-back")
    return validate_image(image)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    append = commands.add_parser("append", help="append the table to a UF2")
    append.add_argument("uf2", type=pathlib.Path)
    build = commands.add_parser("build", help="write the table image to a file")
    build.add_argument("output", type=pathlib.Path)
    for command in (append, build):
        command.add_argument("--generated", type=pathlib.Path, default=DEFAULT_INC)
    args = parser.parse_args(argv)
    try:
        if args.command == "append":
            summary = patch_file(args.uf2, args.generated)
            print(
                "PASS: MODERN2USB SDL table "
                f"bytes={summary['total_size']} identities={summary['identities']} "
                f"mappings={summary['mappings']} names={summary['names']} "
                f"overlay={summary['overlay_sha256'][:12]}: {args.uf2}"
            )
        else:
            image = build_image(parse_generated(args.generated))
            args.output.write_bytes(image)
            print(f"wrote {len(image)} bytes to {args.output}")
    except (OSError, TableError, recovery.Uf2Error) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
