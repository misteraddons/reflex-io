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


def read_sections(image: bytes) -> dict[str, bytes]:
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
    for header in headers:
        name_end = names.index(b"\x00", header[0])
        name = names[header[0]:name_end].decode("ascii", "replace")
        if header[1] == 8:  # SHT_NOBITS has no file contents.
            continue
        sections[name] = image[header[4]:header[4] + header[5]]
    return sections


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


def float_format_strings(data: bytes) -> list[bytes]:
    padded = b"\x00" + data + b"\x00"
    return [
        match.group()
        for match in C_STRING.finditer(padded)
        if is_text(match.group()) and has_float_conversion(match.group())
    ]


def check(image: bytes) -> list[str]:
    sections = read_sections(image)
    problems: list[str] = []
    for name in SCANNED_SECTIONS:
        for text in float_format_strings(sections.get(name, b"")):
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
