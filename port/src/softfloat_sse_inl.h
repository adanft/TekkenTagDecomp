/*
 * The EE float model of softfloat_ps2_inl.h on the host's SSE2 double-precision unit: the fast paths of
 * softfloat_ps2.c (toolchain.SIMD_FILES; every x86-64 CPU has SSE2, the 32-bit variants build this file with -msse2)
 * for the FPU's add / subtract (and madd / msub), divide and square root and the vector unit's square root. Each gives
 * the integer routine's result for every input; TTT_SELFTEST=float (plat_floattest.c "sse fast paths") compares them
 * on millions of random and edge-class operands.
 *
 * Why it is exact, whatever the MXCSR holds (no MXCSR is read or written; only its exception masks must be set, as
 * they are on every host thread):
 *   - operands are mapped first as the model reads them (exponent 255: +/-FLT_MAX, exponent 0: +/-0, sign kept), so
 *     the host only sees normal numbers and zeros; widening one to a double is exact, and no double result below
 *     comes near the double's denormals, infinity or NaN (float operands give results within 2^+/-260);
 *   - the FPU's add: after the model's alignment step (sf_fpu_align: the smaller operand keeps no bit more than one
 *     place below the larger's last place) the exact sum spans at most 26 bits, so the double sum is exact (no
 *     rounding, whatever the rounding mode); cutting it to 24 bits toward zero in integer arithmetic (sse_cut) is the
 *     model's cut, overflow +/-FLT_MAX, an exponent below 1 +/-0. An exact zero sum is +/-0 by the operands' signs
 *     (x - x: +0), as in sf_add_core;
 *   - divide and square root: the double quotient / root is within one unit of its last place of the exact value in
 *     any rounding mode. Rounded to nearest at 24 bits (the FPU) it gives the exact value's rounding unless it lies
 *     exactly on a midpoint between two floats (bits 0-28 of its mantissa 0x10000000); cut toward zero (vsqrt) it
 *     gives the exact value's cut unless it lies on a float or one unit below one (bits 0-28 0 or 0x1FFFFFFF: a
 *     perfect square, say). In those cases the exact value may lie on either side and the integer routine decides.
 *     Rounding up may carry into the exponent; packing is sf_pack's, as in sf_div_core / sf_sqrt_core.
 * Left on the integer routines, being faster there (measured on the fight's game thread): multiply (sf_vmul: one
 * integer multiply and no branch on the common path; the trip to the SSE unit and back takes longer, though a double
 * product is exact) and the vector unit's add (sf_vadd; a double add is exact for exponent differences up to 28, but
 * was slower, as was a branch-free integer add: half of the game's vector-unit adds have a zero operand). The vector
 * unit's divide stays too: an exact quotient (common) lies on a cut boundary, which the double quotient cannot tell
 * from a value just below it.
 */
#ifndef PORT_SOFTFLOAT_SSE_INL_H
#define PORT_SOFTFLOAT_SSE_INL_H
#include <emmintrin.h>
#include <stdint.h>
#include "softfloat_ps2_inl.h"

#define SSE_INL static inline __attribute__((always_inline))

/* sf_in, and exponent 0 as +/-0 */
SSE_INL uint32_t sse_op(uint32_t a) {
    uint32_t e = SF_EXP(a);

    a = e == 255 ? (a & SF_SIGN) | SF_FMAX : a;
    return e == 0 ? a & SF_SIGN : a;
}

/* a normal float or +/-0, as a double (exact) */
SSE_INL __m128d sse_wide(uint32_t a) {
    return _mm_cvtss_sd(_mm_setzero_pd(), _mm_castsi128_ps(_mm_cvtsi32_si128((int)a)));
}

SSE_INL uint64_t sse_bits(__m128d d) {
#if defined(__x86_64__)
    return (uint64_t)_mm_cvtsi128_si64(_mm_castpd_si128(d));
#else
    __m128i v = _mm_castpd_si128(d);
    return (uint64_t)(uint32_t)_mm_cvtsi128_si32(v) |
           (uint64_t)(uint32_t)_mm_cvtsi128_si32(_mm_srli_epi64(v, 32)) << 32;
#endif
}

/* An exact double result cut toward zero to 24 bits; exponent above 254 +/-FLT_MAX, below 1 +/-0, an exact zero
   gives `zero`. */
SSE_INL uint32_t sse_cut(uint64_t u, uint32_t zero) {
    uint32_t hi = (uint32_t)(u >> 32), sign = hi & SF_SIGN;
    uint32_t e = ((hi >> 20) & 0x7FF) - (1023 - 127);

    if (e - 1 >= 254) {
        if ((int32_t)e >= 255) {
            return sign | SF_FMAX;
        }
        return (u << 1) == 0 ? zero : sign;
    }
    return sign | (e << 23) | ((uint32_t)(u >> 29) & 0x7FFFFF);
}

/* A double within one unit of its last place of a non-zero exact value, rounded at 24 bits to nearest (nearest = 1)
   or toward zero (0); SSE_UNDECIDED (exponent 255: never a model result) when the exact value may lie on either side
   of the decision. */
#define SSE_UNDECIDED 0xFFFFFFFFu
SSE_INL uint32_t sse_round(uint64_t u, uint32_t sign, int nearest) {
    uint32_t low = (uint32_t)u & 0x1FFFFFFF;
    uint64_t w;

    if (nearest ? low == 0x10000000 : ((low + 1) & 0x1FFFFFFF) <= 1) {
        return SSE_UNDECIDED;
    }
    w = ((u << 1) >> 30) + (nearest && low > 0x10000000); /* exponent << 23 | 23 mantissa bits; a carry goes on */
    return sf_pack(sign, (int32_t)(w >> 23) - (1023 - 127), (uint32_t)w);
}

/* sf_fpu_add(a, b) */
SSE_INL uint32_t sse_fpu_add(uint32_t a, uint32_t b) {
    uint32_t x, y;

    sf_fpu_align(&a, &b);
    x = sse_op(a);
    y = sse_op(b);
    return sse_cut(sse_bits(_mm_add_sd(sse_wide(x), sse_wide(y))), x & y & SF_SIGN);
}

/* sf_div_core(a, b, 1) */
SSE_INL uint32_t sse_div(uint32_t a, uint32_t b) {
    uint32_t sign = (a ^ b) & SF_SIGN, x = sf_in(a), y = sf_in(b), r;

    if (SF_EXP(y) == 0) {
        return sign | SF_FMAX;
    }
    if (SF_EXP(x) == 0) {
        return sign;
    }
    r = sse_round(sse_bits(_mm_div_sd(sse_wide(x), sse_wide(y))), sign, 1);
    return r != SSE_UNDECIDED ? r : sf_div_core(a, b, 1);
}

/* sf_sqrt_core(a, nearest) */
SSE_INL uint32_t sse_sqrt(uint32_t a, int nearest) {
    uint32_t x = sf_in(a) & ~SF_SIGN, r;
    __m128d v;

    if (SF_EXP(x) == 0) {
        return 0;
    }
    v = sse_wide(x);
    r = sse_round(sse_bits(_mm_sqrt_sd(v, v)), 0, nearest);
    return r != SSE_UNDECIDED ? r : sf_sqrt_core(a, nearest);
}

#endif
