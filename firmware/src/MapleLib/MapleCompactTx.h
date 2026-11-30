#pragma once

#include <cstddef>
#include <cstdint>

namespace maple_compact_tx {

constexpr unsigned A = 1;
constexpr unsigned B = 2;
constexpr unsigned Both = A | B;
constexpr size_t MaxWireWords = 255; // Header, payload and padded CRC.
constexpr size_t MaxBits = 32 * (MaxWireWords - 1) + 8;
constexpr size_t MaxSamples = 44 + 4 + 6 * (MaxBits - 1) + 1 + 23;
constexpr size_t MaxSampleWords = (MaxSamples + 15) / 16;

constexpr uint32_t repeat(unsigned state, unsigned count) {
    uint32_t result = 0;
    for (unsigned i = 0; i < count; ++i) {
        result |= state << (2 * i);
    }
    return result;
}

// The two data phases occupy six ticks each. Precompute all four pairs,
// including the phase before the falling clock edge.
constexpr uint32_t dataPair(unsigned pair) {
    const bool aPhaseBit = (pair & 2) != 0;
    const bool bPhaseBit = (pair & 1) != 0;
    return repeat(A, 2) |
           (repeat(aPhaseBit ? Both : A, 2) << 4) |
           (repeat(aPhaseBit ? B : 0, 2) << 8) |
           (repeat(B, 2) << 12) |
           (repeat(bPhaseBit ? Both : B, 2) << 16) |
           (repeat(bPhaseBit ? A : 0, 2) << 20);
}

constexpr uint32_t Pairs[] = {dataPair(0), dataPair(1), dataPair(2), dataPair(3)};

struct Stream {
    uint32_t* words;
    size_t samples = 0;

    // Values occupy at most 24 bits. Write only the samples the packet uses.
    void append(uint32_t value, unsigned count) {
        const unsigned offset = (samples % 16) * 2;
        const size_t index = samples / 16;
        if (offset == 0) {
            words[index] = value;
        } else {
            words[index] |= value << offset;
            if (offset + 2 * count > 32) {
                words[index + 1] = value >> (32 - offset);
            }
        }
        samples += count;
    }

    void hold(unsigned state, unsigned count) {
        append(repeat(state, count), count);
    }
};

// Wire words are the exact payload the old PIO consumes after its bit count.
// They are already byte-swapped, with the CRC in the last word's high byte.
// Returns a sample count, or zero if the input or output capacity is invalid.
inline size_t encode(const uint32_t* wire, size_t words, uint32_t* output, size_t capacity) {
    if (words < 2 || words > MaxWireWords) {
        return 0;
    }
    const size_t bits = 32 * (words - 1) + 8;
    const bool firstBit = wire[0] >> 31;
    const bool lastBit = (wire[words - 1] >> 24) & 1;
    const size_t samples = 44 + (firstBit ? 3 : 4) + 6 * (bits - 1) + lastBit + 23;
    if ((samples + 15) / 16 > capacity) {
        return 0;
    }

    Stream stream{output};
    stream.hold(Both, 5);
    stream.hold(B, 4);
    for (unsigned toggle = 0; toggle < 4; ++toggle) {
        stream.hold(0, 4);
        stream.hold(B, 4);
    }
    stream.hold(Both, 3);
    if (firstBit) {
        stream.hold(Both, 1);
        stream.hold(B, 2);
    } else {
        stream.hold(A, 2);
        stream.hold(0, 2);
    }
    const bool secondBit = (wire[0] >> 30) & 1;
    stream.append(Pairs[secondBit] >> 12, 6);
    for (size_t index = 0; index < words; ++index) {
        const int highBit = index == 0 ? 28 : 30;
        const int lowBit = index + 1 == words ? 24 : 0;
        for (int shift = highBit; shift >= lowBit; shift -= 2) {
            stream.append(Pairs[(wire[index] >> shift) & 3], 12);
        }
    }

    // The one-valued last B-clock bit takes an extra branch in the original
    // PIO. Drive the same final A-high/B-low tick before releasing the lines.
    stream.hold(A, lastBit ? 3 : 2);
    stream.hold(Both, 4);
    stream.hold(A, 4);
    stream.hold(0, 4);
    stream.hold(A, 4);
    stream.hold(0, 4);
    stream.hold(A, 1);
    return stream.samples;
}

} // namespace maple_compact_tx
