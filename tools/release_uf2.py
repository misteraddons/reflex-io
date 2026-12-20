"""Read the programmed flash bytes in a retail Adapt RP2040 UF2."""
import struct


class ReleaseImageError(ValueError):
    pass


def uf2_image(data: bytes) -> bytes:
    if not data or len(data) % 512:
        raise ReleaseImageError("not a UF2 file: size is not a multiple of 512")
    count = len(data) // 512
    blocks = {}
    numbers = set()
    for offset in range(0, len(data), 512):
        start0, start1, flags, address, size, index, total, family = struct.unpack_from("<8I", data, offset)
        if (start0, start1, family) != (0x0A324655, 0x9E5D5157, 0xE48BFF56):
            raise ReleaseImageError(f"not an RP2040 UF2 block at offset {offset}")
        if (flags != 0x2000 or size != 256 or address % 256 or address in blocks
                or index >= count or index in numbers or total != count
                or not 0x10000000 <= address < 0x10200000
                or struct.unpack_from("<I", data, offset + 508)[0] != 0x0AB16F30):
            raise ReleaseImageError(f"invalid Adapt UF2 flash block at offset {offset}")
        blocks[address] = data[offset + 32:offset + 32 + size]
        numbers.add(index)
    if min(blocks) != 0x10000000:
        raise ReleaseImageError("UF2 has no RP2040 boot block")
    # Modern recovery records and the SDL table occupy disjoint flash ranges.
    image = bytearray(b"\xff" * (max(blocks) + 256 - 0x10000000))
    for address, payload in blocks.items():
        start = address - 0x10000000
        image[start:start + len(payload)] = payload
    return bytes(image)
