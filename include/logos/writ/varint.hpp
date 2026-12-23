// Logos project — https://github.com/victor-smirnov/logos

#pragma once

#include <bit>
#include <cstdint>
#include <cstddef>
#include <utility>

#include <logos/verification/assert.hpp>

namespace logos::writ {

// Variable-length unsigned integer encoding (up to 56 bits).
//
// Encoding scheme:
//   value < 249        → 1 byte:  [value]
//   value >= 249       → 1 + N bytes: [248 + N] [value in N bytes, little-endian]
//                        where N = minimum bytes to represent the value (1..7)
//
// Maximum encodable value: 0x00FFFFFFFFFFFFFF (56 bits): the prefix byte 248 + N reaches 255 at
// N = 7, so a wider value has no form. Encoding one is a contract violation (WRIT-VARINT-001);
// a caller holding data that may be wider (binary_codec's schema code) checks VARINT_MAX first.

inline constexpr uint64_t VARINT_MAX = (uint64_t(1) << 56) - 1;
inline constexpr size_t VARINT_MAX_BYTES = 8;   // 1 prefix + 7

struct VarIntResult {
    uint64_t value;
    size_t bytes_read;
};

// Encode value (<= VARINT_MAX) into buf. Returns the number of bytes written (1 to 8).
// Caller must ensure buf has at least VARINT_MAX_BYTES of space.
inline size_t varint_encode(uint64_t value, uint8_t* buf) noexcept {
    if (value < 249) {
        buf[0] = static_cast<uint8_t>(value);
        return 1;
    }
    LOGOS_ASSERT(value <= VARINT_MAX, "WRIT-VARINT-001",
                 "varint_encode: {:#x} is past 2^56, which the encoding has no form for", value);

    // Bytes needed for the value: 1..7 (the assert above bounds it for the optimizer too).
    const uint8_t n = static_cast<uint8_t>((std::bit_width(value) + 7) / 8);
    [[assume(n >= 1 && n <= 7)]];

    buf[0] = static_cast<uint8_t>(248 + n);
    for (uint8_t i = 0; i < n; ++i) {
        buf[1 + i] = static_cast<uint8_t>(value >> (i * 8));
    }
    return 1 + n;
}

// Decode a varint from buf. Returns the value and number of bytes consumed.
inline VarIntResult varint_decode(const uint8_t* buf) noexcept {
    uint8_t first = buf[0];
    if (first < 249) {
        return {first, 1};
    }

    uint8_t n = first - 248;
    uint64_t value = 0;
    for (uint8_t i = 0; i < n; ++i) {
        value |= static_cast<uint64_t>(buf[1 + i]) << (i * 8);
    }
    return {value, static_cast<size_t>(1 + n)};
}

} // namespace logos::writ
