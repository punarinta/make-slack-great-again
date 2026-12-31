// The span loops of blend.cpp four pixels at a time, for WebAssembly SIMD
// (-msimd128). Each does the whole groups of four, returns how many pixels
// that was, and gives exactly the scalar loops' result.
#pragma once
#ifdef __wasm_simd128__

#include "gfx/internal.h"

#include <cstring>
#include <wasm_simd128.h>

namespace gfx::simd {

// mulPx: every channel times its byte of `a`, / 255 rounded.
inline v128_t mul(v128_t p, v128_t a) {
    const v128_t half = wasm_i16x8_splat(128);
    v128_t       lo   = wasm_i16x8_add(wasm_u16x8_extmul_low_u8x16(p, a), half);
    v128_t       hi   = wasm_i16x8_add(wasm_u16x8_extmul_high_u8x16(p, a), half);
    lo                = wasm_u16x8_shr(wasm_i16x8_add(lo, wasm_u16x8_shr(lo, 8)), 8);
    hi                = wasm_u16x8_shr(wasm_i16x8_add(hi, wasm_u16x8_shr(hi, 8)), 8);
    return wasm_u8x16_narrow_i16x8(lo, hi);
}

inline v128_t over(v128_t s, v128_t d) {
    const v128_t a =
        wasm_i8x16_shuffle(s, s, 3, 3, 3, 3, 7, 7, 7, 7, 11, 11, 11, 11, 15, 15, 15, 15);
    return wasm_i8x16_add(s, mul(d, wasm_v128_not(a)));
}

// Four coverage bytes, each over its pixel's channels.
inline v128_t spread(uint32_t cov) {
    const v128_t c = wasm_i32x4_splat(int32_t(cov));
    return wasm_i8x16_shuffle(c, c, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3);
}

// One colour, with coverage (`m`) or without.
inline int span(uint32_t *d, const uint8_t *m, int n, uint32_t pm) {
    const v128_t c      = wasm_i32x4_splat(int32_t(pm));
    const bool   opaque = (pm >> 24) == 255;
    int          i      = 0;
    for (; i + 4 <= n; i += 4) {
        uint32_t cov = ~0u;
        if (m)
            std::memcpy(&cov, m + i, 4);
        if (!cov)
            continue;
        if (cov == ~0u)
            wasm_v128_store(d + i, opaque ? c : over(c, wasm_v128_load(d + i)));
        else
            wasm_v128_store(d + i, over(mul(c, spread(cov)), wasm_v128_load(d + i)));
    }
    return i;
}

// A row of pixels, with coverage (`m`) or without, times `alpha`.
inline int spanPx(uint32_t *d, const uint8_t *m, int n, const uint32_t *src, uint32_t alpha) {
    const v128_t al = wasm_i8x16_splat(int8_t(alpha));
    int          i  = 0;
    for (; i + 4 <= n; i += 4) {
        uint32_t cov = ~0u;
        if (m)
            std::memcpy(&cov, m + i, 4);
        if (!cov)
            continue;
        v128_t s = wasm_v128_load(src + i);
        if (cov != ~0u || alpha != 255)
            s = mul(s, alpha == 255 ? spread(cov) : mul(spread(cov), al));
        wasm_v128_store(d + i, over(s, wasm_v128_load(d + i)));
    }
    return i;
}

} // namespace gfx::simd
#endif
