#!/usr/bin/env python3
"""Fail an ADAPT_COMPACT_STDIO image that would print a float wrongly.

Those images route snprintf, vsnprintf, sprintf and vsprintf to newlib's
integer-only engine (firmware/platform/compact_stdio.cpp), which prints nothing
for %f, %e, %g or %a. This reads the linked ELF and fails when:

- a C string in .rodata or .data holds a floating-point conversion, or
- newlib's float-capable engine (_svfprintf_r) is linked again, so some path
  bypasses the wraps.
"""

from __future__ import annotations

import argparse
import pathlib
import re
import struct
import sys

FLOAT_CONVERSION = re.compile(
    rb"%(?:[0-9]+\$)?[-+ #0]*(?:\*(?:[0-9]+\$)?|[0-9]+)?"
    rb"(?:\.(?:\*(?:[0-9]+\$)?|[0-9]+))?(?:hh|h|ll|l|L|q|j|z|t)?[aAeEfFgG]"
)
# A C string: text with a NUL on both sides. Non-ASCII bytes count only when
# the whole run is valid UTF-8, as a string literal's would be; without these
# limits, code that .data copies to RAM reads as strings.
C_STRING = re.compile(rb"(?<=\x00)[\x20-\x7e\t\r\n\x80-\xff]{2,}(?=\x00)")


def is_text(run: bytes) -> bool:
    try:
        run.decode("utf-8")
    except UnicodeDecodeError:
        return False
    return True
SCANNED_SECTIONS = (".rodata", ".data")
FLOAT_ENGINE = b"_svfprintf_r"


class ElfError(RuntimeError):
    """Raised for an ELF this checker cannot read."""


def menu_pointer_offsets(sections: dict[str, bytes], indices: dict[str, int],
                         headers: list[tuple[int, ...]]) -> set[int]:
    # A menu descriptor contains pointers, not inline text. On JVS the
    # address of menu_rumble_level (0x20006525) looked like "%e\0".
    # Require both the table and a matching .data object in the linked ELF.
    if not {".rodata", ".data", ".symtab", ".strtab"} <= sections.keys():
        return set()
    symtab = headers[indices[".symtab"]]
    symbol = struct.Struct("<IIIBBH")  # Elf32_Sym
    if symtab[1] != 2 or symtab[6] != indices[".strtab"] or symtab[9] != symbol.size:
        return set()
    rodata = sections[".rodata"]
    ro_base = headers[indices[".rodata"]][3]
    data_base = headers[indices[".data"]][3]
    targets = set()
    words = range(0)
    for name, value, size, info, _, index in symbol.iter_unpack(sections[".symtab"]):
        if info & 0xf != 1 or not size or not name:  # STT_OBJECT
            continue
        if index == indices[".rodata"] and sections[".strtab"].startswith(b"menu_descriptors\0", name):
            start = value - ro_base
            if value % 4 == 0 and start >= 0 and start + size <= len(rodata):
                words = range(start, start + size - 3, 4)
        elif index == indices[".data"] and data_base <= value and \
                value + size <= data_base + len(sections[".data"]):
            targets.add(value)
    return {offset for offset in words if struct.unpack_from("<I", rodata, offset)[0] in targets}


def read_sections(image: bytes) -> tuple[dict[str, bytes], set[int]]:
    if image[:4] != b"\x7fELF" or image[4] != 1 or image[5] != 1:
        raise ElfError("not a 32-bit little-endian ELF")
    shoff = struct.unpack_from("<I", image, 0x20)[0]
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", image, 0x2E)
    headers = [
        struct.unpack_from("<10I", image, shoff + index * shentsize)
        for index in range(shnum)
    ]
    names_header = headers[shstrndx]
    names = image[names_header[4]:names_header[4] + names_header[5]]
    sections: dict[str, bytes] = {}
    indices = {}
    for index, header in enumerate(headers):
        name_end = names.index(b"\x00", header[0])
        name = names[header[0]:name_end].decode("ascii", "replace")
        if header[1] == 8:  # SHT_NOBITS has no file contents.
            continue
        sections[name] = image[header[4]:header[4] + header[5]]
        indices[name] = index
    return sections, menu_pointer_offsets(sections, indices, headers)


def has_float_conversion(text: bytes) -> bool:
    for match in FLOAT_CONVERSION.finditer(text):
        start = match.start()
        # " % " is the modulo operator in assert text such as LittleFS's
        # "block_size % lfs->cfg->cache_size == 0", which reaches printf only as
        # a %s argument. The cost: a space-flag float such as "x % f" is missed.
        if start > 0 and text[start - 1:start] == b" " and \
                text[start + 1:start + 2] == b" ":
            continue
        return True
    return False


def float_format_strings(data: bytes, pointer_offsets: set[int] | None = None) -> list[bytes]:
    padded = b"\x00" + data + b"\x00"
    return [
        match.group()
        for match in C_STRING.finditer(padded)
        if is_text(match.group()) and has_float_conversion(match.group())
        # The entire candidate and terminator must fit in the pointer word.
        and not (pointer_offsets and match.start() - 1 in pointer_offsets and len(match[0]) < 4)
    ]


def check(image: bytes) -> list[str]:
    sections, pointer_offsets = read_sections(image)
    problems: list[str] = []
    for name in SCANNED_SECTIONS:
        pointers = pointer_offsets if name == ".rodata" else None
        for text in float_format_strings(sections.get(name, b""), pointers):
            problems.append(
                f"{name} holds a float conversion the integer-only printf "
                f"cannot print: {text[:80]!r}"
            )
    strings = sections.get(".strtab", b"")
    if b"\x00" + FLOAT_ENGINE + b"\x00" in b"\x00" + strings + b"\x00":
        problems.append(
            "_svfprintf_r is linked: a formatter bypasses the integer-only wraps"
        )
    return problems


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=pathlib.Path)
    args = parser.parse_args(argv)
    try:
        problems = check(args.elf.read_bytes())
    except (OSError, ElfError, struct.error, ValueError) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        return 1
    for problem in problems:
        print(f"FAIL: {problem}", file=sys.stderr)
    if problems:
        return 1
    print(f"PASS: integer-only printf: {args.elf}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
