// SPDX-License-Identifier: GPL-2.0-or-later
// Bit helpers shared by the GNM resource code (C++17: no <bit>).
#ifndef PS4_GNM_BITS_H
#define PS4_GNM_BITS_H

#include <stdint.h>
#include <string.h>

namespace ps4gnm {

static inline uint32_t BitWidth(uint32_t v) {
    return v == 0 ? 0u : 32u - (uint32_t)__builtin_clz(v);
}
static inline uint32_t BitCeil(uint32_t v) {
    return v <= 1 ? 1u : 1u << BitWidth(v - 1);
}
static inline bool HasSingleBit(uint32_t v) {
    return v != 0 && (v & (v - 1)) == 0;
}
static inline uint32_t Bits(uint32_t v, uint32_t lo, uint32_t n) {
    return (v >> lo) & (n >= 32 ? 0xFFFFFFFFu : ((1u << n) - 1u));
}
static inline uint64_t Bits64(uint64_t v, uint32_t lo, uint32_t n) {
    return (v >> lo) & (n >= 64 ? ~0ull : ((1ull << n) - 1ull));
}
static inline float AsFloat(uint32_t v) {
    float f;
    memcpy(&f, &v, 4);
    return f;
}

} // namespace ps4gnm

#endif // PS4_GNM_BITS_H
