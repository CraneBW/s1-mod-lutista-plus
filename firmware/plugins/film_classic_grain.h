#ifndef S1_FILM_CLASSIC_GRAIN_H
#define S1_FILM_CLASSIC_GRAIN_H

#include <stdint.h>
#if defined(__ARM_NEON) && (!defined(S1_HOST_TEST) || defined(S1_QEMU_NEON))
#include <arm_neon.h>

static inline uint8x8_t film_grain_add(uint8x8_t y, int8x8_t delta)
{
    uint8x8_t sign = vdup_n_u8(128);
    int8x8_t centered = vreinterpret_s8_u8(veor_u8(y, sign));
    return veor_u8(vreinterpret_u8_s8(vqadd_s8(centered, delta)), sign);
}

static inline int8x8_t film_grain_delta(uint32x4_t s, uint32x4_t t, int8x8_t scale)
{
#if defined(__ARMEL__)
    /* Deinterleave the upper halfwords, then their high bytes. The
     * resulting lanes are draw 1..8, including both ends of each q word. */
    uint16x8x2_t words = vuzpq_u16(vreinterpretq_u16_u32(s), vreinterpretq_u16_u32(t));
    uint8x16_t top = vreinterpretq_u8_u16(words.val[1]);
    uint8x8x2_t bytes = vuzp_u8(vget_low_u8(top), vget_high_u8(top));
    uint8x8_t draw = bytes.val[1];
#else
    uint16x8_t top = vcombine_u16(vshrn_n_u32(s, 16), vshrn_n_u32(t, 16));
    uint8x8_t draw = vshrn_n_u16(top, 8);
#endif
    int8x8_t noise = vreinterpret_s8_u8(veor_u8(draw, vdup_n_u8(128)));
    return vrshrn_n_s16(vmull_s8(noise, scale), 7);
}

static inline uint8x16_t film_grain_add16(uint8x16_t y, int8x16_t delta)
{
    uint8x16_t sign = vdupq_n_u8(128);
    int8x16_t centered = vreinterpretq_s8_u8(veorq_u8(y, sign));
    return veorq_u8(vreinterpretq_u8_s8(vqaddq_s8(centered, delta)), sign);
}
#endif

static inline uint8_t clip_grain(int v)
{
#if defined(__arm__)
    unsigned out;
    __asm__("usat %0, #8, %1" : "=r"(out) : "r"(v));
    return out;
#else
    return v < 0 ? 0 : v > 255 ? 255 : v;
#endif
}

static inline uint32_t film_grain_step(uint32_t s)
{
    return s * 1664525u + 1013904223u;
}

#if defined(__ARM_NEON) && (!defined(S1_HOST_TEST) || defined(S1_QEMU_NEON))

/* Expand to separate Fine and Coarse loops: the active path never tests
 * grain size while walking the pixels. */
static __attribute__((always_inline)) inline unsigned film_grain_vec(uint8_t *y, unsigned end,
                                                                    unsigned coarse, int scale,
                                                                    uint32_t *state)
{
    const unsigned block = 8u << coarse;
    if (end < block) return 0;
    /* f^4(s) = 0x0979e791*s + 0xaaf95334 (mod 2^32). Lanes are
     * consecutive original draws, not independent random streams. */
    uint32x4_t jump = vdupq_n_u32(0x0979e791u), plus = vdupq_n_u32(0xaaf95334u);
    uint32_t s1 = film_grain_step(*state), s2 = film_grain_step(s1);
    uint32_t s3 = film_grain_step(s2), s4 = film_grain_step(s3);
    uint32x4_t s = {s1, s2, s3, s4}, t = s;
    int8x8_t gain = vdup_n_s8((int8_t)scale);
    uint8_t *pos = y;
    uint8_t *stop = y + (end & ~(2*block-1));
    while (pos != stop) {
        uint32x4_t b = vmlaq_u32(plus, s, jump), c = vmlaq_u32(plus, b, jump);
        t = vmlaq_u32(plus, c, jump);
        int8x16_t d = vcombine_s8(film_grain_delta(s, b, gain), film_grain_delta(c, t, gain));
        if (coarse) {
            uint8x16x2_t p = vld2q_u8(pos);
            p.val[0] = film_grain_add16(p.val[0], d);
            p.val[1] = film_grain_add16(p.val[1], d);
            vst2q_u8(pos, p);
        } else {
            vst1q_u8(pos, film_grain_add16(vld1q_u8(pos), d));
        }
        s = vmlaq_u32(plus, t, jump);
        pos += 2*block;
    }
    if (end & block) {
        t = vmlaq_u32(plus, s, jump);
        int8x8_t d = film_grain_delta(s, t, gain);
        if (coarse) {
            uint8x8x2_t p = vld2_u8(pos);
            p.val[0] = film_grain_add(p.val[0], d);
            p.val[1] = film_grain_add(p.val[1], d);
            vst2_u8(pos, p);
        } else {
            vst1_u8(pos, film_grain_add(vld1_u8(pos), d));
        }
        pos += block;
    }
    *state = vgetq_lane_u32(t, 3);
    return (unsigned)(pos-y);
}
#endif

/* Classic (not Optical Lab). Width is the active span; row is the physical
 * row, and x its tile origin, not the strip-local position. */
static inline void film_classic_grain(uint8_t *y, uint32_t width, uint32_t row, uint32_t x,
                                      unsigned coarse, int scale)
{
    if (!scale) return;
    uint32_t seed = 418u ^ ((row >> coarse) * 0x85ebca77u);
    const unsigned size = 1u << coarse;
    for (unsigned tile = 0; tile < width; tile += 1024) {
        uint32_t state = seed ^ ((x + tile) * 0x9e3779b1u);
        unsigned i = tile, end = width < tile + 1024 ? width : tile + 1024;
#if defined(__ARM_NEON) && (!defined(S1_HOST_TEST) || defined(S1_QEMU_NEON))
        if (coarse) i += film_grain_vec(y+i, end-i, 1, scale, &state);
        else i += film_grain_vec(y+i, end-i, 0, scale, &state);
#endif
        for (; i < end; i += size) {
            state = film_grain_step(state);
            int delta = (((int)(state >> 24) - 128) * scale + 64) >> 7;
            y[i] = clip_grain(y[i] + delta);
            if (coarse && i + 1 < end) y[i + 1] = clip_grain(y[i + 1] + delta);
        }
    }
}

#endif
