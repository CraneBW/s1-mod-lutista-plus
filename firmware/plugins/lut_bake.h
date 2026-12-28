/* Lutista+ (DC-S1 V2.40) High-Speed Direct-YCbCr 17^3 & 33^3 JPEG Photo Baker.
 *
 * Features:
 *   - Supports NV16 (4:2:2) & NV12 (4:2:0) in-place baking across 17^3 and 33^3 LUTs
 *   - Exact L1-hot Monochrome fast path (0-LSB identical when all nodes Cb==Cr==128)
 *   - Exact Zero-DC-Bias Symmetric 4x4 Ordered Bayer Dithering:
 *       * OFF    : constant +4 (33^3) / +8 (17^3), 100% 0-LSB exact identity
 *       * STD    : [-1..+8] (33^3, mean 3.5) / [-2..+17] (17^3, mean 7.5), +/-0.625 LSB
 *       * STRONG : [-8..+15] (33^3, 5:6:5) / [-16..+31] (17^3, 5:6:5), auto-selected on V-Log
 *       * Independent 2D chroma grid (c_phase, (x>>1)&3) eliminates horizontal chroma banding
 *   - ARMv7-A NEON 16-pixel SIMD (2-pixel interleaved tetrahedral gather + vqshrun_n_s16)
 *     verified 0-LSB bit-exact against portable scalar kernel!
 *   - Strip-batched 64-byte Cortex-A7 CP15 DCCIMVAC / DCCMVAC (auto no-op on Uncached banks)
 */
#ifndef S1_LUT_BAKE_H
#define S1_LUT_BAKE_H

#include <stdint.h>
#include "s1_photo_abi.h"
#include "lut_smp_pool.h"

/* User-mode QEMU runs the same pixel kernels with host cache maintenance. */
#if defined(__ARM_NEON) && (!defined(S1_HOST_TEST) || defined(S1_QEMU_NEON))
#define S1_BAKE_NEON
#include <arm_neon.h>
#endif

enum {
    S1_LUT_DITHER_OFF    = 0,
    S1_LUT_DITHER_STD    = 1,
    S1_LUT_DITHER_STRONG = 2,
};

/* Exact Zero-DC-Bias Symmetric 4x4 Ordered Bayer Tables:
 *   33^3 (>>3): complementary pairs sum to 7  -> exact mean 3.5
 *   17^3 (>>4): complementary pairs sum to 15 -> exact mean 7.5 */
static const int16_t S1_BAYER4_33_OFF[4][4] = {
    {  4,  4,  4,  4 }, {  4,  4,  4,  4 },
    {  4,  4,  4,  4 }, {  4,  4,  4,  4 },
};
static const int16_t S1_BAYER4_33_STD[4][4] = {
    { -1,  4,  0,  5 }, {  6,  1,  7,  2 },
    {  1,  6,  0,  5 }, {  8,  3,  7,  2 },
};
static const int16_t S1_BAYER4_33_STRONG[4][4] = {
    { -8,  4, -5,  7 }, { 10, -2, 13,  1 },
    { -3,  9, -6,  6 }, { 15,  3, 12,  0 },
};

static const int16_t S1_BAYER4_17_OFF[4][4] = {
    {  8,  8,  8,  8 }, {  8,  8,  8,  8 },
    {  8,  8,  8,  8 }, {  8,  8,  8,  8 },
};
static const int16_t S1_BAYER4_17_STD[4][4] = {
    { -2,  9,  0, 11 }, { 13,  2, 15,  4 },
    {  2, 13,  0, 11 }, { 17,  6, 15,  4 },
};
static const int16_t S1_BAYER4_17_STRONG[4][4] = {
    { -16,  9, -10, 15 }, { 21, -4, 27,  2 },
    {  -6, 19, -12, 13 }, { 31,  6, 25,  0 },
};

static inline uint8_t s1_bake_shr_clamp_u8(int32_t v, uint32_t sh) {
    int32_t r = v >> sh;
    if (r < 0) return 0u;
    if (r > 255) return 255u;
    return (uint8_t)r;
}

#include "strip_cache.h"

/* ============================================================================
 * Portable Scalar Bit-Exact Tetrahedral Pair Evaluators (17^3 & 33^3)
 * Used directly on host tests and as the <16 px tail on ARMv7 NEON.
 * ============================================================================ */

static __attribute__((noinline)) void s1_bake_pair_17(const uint32_t *p_uv, uint8_t y0, uint8_t y1,
                                   uint32_t cb_w, uint32_t cr_w, int cb_ge_cr,
                                   int32_t dy0, int32_t dy1, int32_t dc,
                                   uint8_t *yp, int8_t *cp) {
    const uint32_t scb = 17u, scr = 289u, s_diag = 307u;

    /* Even pixel: full Y/Cb/Cr */
    const uint32_t *p0 = p_uv + (y0 >> 4);
    uint32_t yw0 = (y0 & 15u) + (y0 >= 248u ? 1u : 0u);
    uint32_t c0 = p0[0], c3 = p0[s_diag], c1, c2;
    uint32_t w1, w2, w3;
    if (cb_ge_cr) {
        if (yw0 >= cb_w)      { c1 = p0[1];   c2 = p0[scb + 1u]; w1 = yw0;  w2 = cb_w; w3 = cr_w; }
        else if (yw0 >= cr_w) { c1 = p0[scb]; c2 = p0[scb + 1u]; w1 = cb_w; w2 = yw0;  w3 = cr_w; }
        else                  { c1 = p0[scb]; c2 = p0[scr + scb];w1 = cb_w; w2 = cr_w; w3 = yw0;  }
    } else {
        if (yw0 >= cr_w)      { c1 = p0[1];   c2 = p0[scr + 1u]; w1 = yw0;  w2 = cr_w; w3 = cb_w; }
        else if (yw0 >= cb_w) { c1 = p0[scr]; c2 = p0[scr + 1u]; w1 = cr_w; w2 = yw0;  w3 = cb_w; }
        else                  { c1 = p0[scr]; c2 = p0[scr + scb];w1 = cr_w; w2 = cb_w; w3 = yw0;  }
    }
    uint32_t k0 = 16u - w1, k1 = w1 - w2, k2 = w2 - w3, k3 = w3;
    int32_t oy0 = (int32_t)((c0 & 0xFFu)*k0 + (c1 & 0xFFu)*k1 + (c2 & 0xFFu)*k2 + (c3 & 0xFFu)*k3) + dy0;
    int32_t ocb = (int32_t)(((c0>>8)&0xFFu)*k0 + ((c1>>8)&0xFFu)*k1 + ((c2>>8)&0xFFu)*k2 + ((c3>>8)&0xFFu)*k3) + dc;
    int32_t ocr = (int32_t)(((c0>>16)&0xFFu)*k0 + ((c1>>16)&0xFFu)*k1 + ((c2>>16)&0xFFu)*k2 + ((c3>>16)&0xFFu)*k3) + dc;
    yp[0] = s1_bake_shr_clamp_u8(oy0, 4u);
    cp[0] = (int8_t)((int32_t)s1_bake_shr_clamp_u8(ocb, 4u) - 128);
    cp[1] = (int8_t)((int32_t)s1_bake_shr_clamp_u8(ocr, 4u) - 128);

    /* Odd pixel: Y only */
    const uint8_t *p1b = (const uint8_t *)(p_uv + (y1 >> 4));
    uint32_t yw1 = (y1 & 15u) + (y1 >= 248u ? 1u : 0u);
    uint32_t q0 = p1b[0], q3 = p1b[s_diag << 2], q1, q2;
    uint32_t u1, u2, u3;
    if (cb_ge_cr) {
        if (yw1 >= cb_w)      { q1 = p1b[4];        q2 = p1b[(scb + 1u) << 2]; u1 = yw1;  u2 = cb_w; u3 = cr_w; }
        else if (yw1 >= cr_w) { q1 = p1b[scb << 2]; q2 = p1b[(scb + 1u) << 2]; u1 = cb_w; u2 = yw1;  u3 = cr_w; }
        else                  { q1 = p1b[scb << 2]; q2 = p1b[(scr + scb) << 2];u1 = cb_w; u2 = cr_w; u3 = yw1;  }
    } else {
        if (yw1 >= cr_w)      { q1 = p1b[4];        q2 = p1b[(scr + 1u) << 2]; u1 = yw1;  u2 = cr_w; u3 = cb_w; }
        else if (yw1 >= cb_w) { q1 = p1b[scr << 2]; q2 = p1b[(scr + 1u) << 2]; u1 = cr_w; u2 = yw1;  u3 = cb_w; }
        else                  { q1 = p1b[scr << 2]; q2 = p1b[(scr + scb) << 2];u1 = cr_w; u2 = cb_w; u3 = yw1;  }
    }
    int32_t oy1 = (int32_t)(q0*(16u - u1) + q1*(u1 - u2) + q2*(u2 - u3) + q3*u3) + dy1;
    yp[1] = s1_bake_shr_clamp_u8(oy1, 4u);
}

static __attribute__((noinline)) void s1_bake_pair_33(const uint32_t *p_uv, uint8_t y0, uint8_t y1,
                                   uint32_t cb_w, uint32_t cr_w, int cb_ge_cr,
                                   int32_t dy0, int32_t dy1, int32_t dc,
                                   uint8_t *yp, int8_t *cp) {
    const uint32_t scb = 33u, scr = 1089u, s_diag = 1123u;

    const uint32_t *p0 = p_uv + (y0 >> 3);
    uint32_t yw0 = (y0 & 7u) + (y0 >= 252u ? 1u : 0u);
    uint32_t c0 = p0[0], c3 = p0[s_diag], c1, c2;
    uint32_t w1, w2, w3;
    if (cb_ge_cr) {
        if (yw0 >= cb_w)      { c1 = p0[1];   c2 = p0[scb + 1u]; w1 = yw0;  w2 = cb_w; w3 = cr_w; }
        else if (yw0 >= cr_w) { c1 = p0[scb]; c2 = p0[scb + 1u]; w1 = cb_w; w2 = yw0;  w3 = cr_w; }
        else                  { c1 = p0[scb]; c2 = p0[scr + scb];w1 = cb_w; w2 = cr_w; w3 = yw0;  }
    } else {
        if (yw0 >= cr_w)      { c1 = p0[1];   c2 = p0[scr + 1u]; w1 = yw0;  w2 = cr_w; w3 = cb_w; }
        else if (yw0 >= cb_w) { c1 = p0[scr]; c2 = p0[scr + 1u]; w1 = cr_w; w2 = yw0;  w3 = cb_w; }
        else                  { c1 = p0[scr]; c2 = p0[scr + scb];w1 = cr_w; w2 = cb_w; w3 = yw0;  }
    }
    uint32_t k0 = 8u - w1, k1 = w1 - w2, k2 = w2 - w3, k3 = w3;
    int32_t oy0 = (int32_t)((c0 & 0xFFu)*k0 + (c1 & 0xFFu)*k1 + (c2 & 0xFFu)*k2 + (c3 & 0xFFu)*k3) + dy0;
    int32_t ocb = (int32_t)(((c0>>8)&0xFFu)*k0 + ((c1>>8)&0xFFu)*k1 + ((c2>>8)&0xFFu)*k2 + ((c3>>8)&0xFFu)*k3) + dc;
    int32_t ocr = (int32_t)(((c0>>16)&0xFFu)*k0 + ((c1>>16)&0xFFu)*k1 + ((c2>>16)&0xFFu)*k2 + ((c3>>16)&0xFFu)*k3) + dc;
    yp[0] = s1_bake_shr_clamp_u8(oy0, 3u);
    cp[0] = (int8_t)((int32_t)s1_bake_shr_clamp_u8(ocb, 3u) - 128);
    cp[1] = (int8_t)((int32_t)s1_bake_shr_clamp_u8(ocr, 3u) - 128);

    const uint8_t *p1b = (const uint8_t *)(p_uv + (y1 >> 3));
    uint32_t yw1 = (y1 & 7u) + (y1 >= 252u ? 1u : 0u);
    uint32_t q0 = p1b[0], q3 = p1b[s_diag << 2], q1, q2;
    uint32_t u1, u2, u3;
    if (cb_ge_cr) {
        if (yw1 >= cb_w)      { q1 = p1b[4];        q2 = p1b[(scb + 1u) << 2]; u1 = yw1;  u2 = cb_w; u3 = cr_w; }
        else if (yw1 >= cr_w) { q1 = p1b[scb << 2]; q2 = p1b[(scb + 1u) << 2]; u1 = cb_w; u2 = yw1;  u3 = cr_w; }
        else                  { q1 = p1b[scb << 2]; q2 = p1b[(scr + scb) << 2];u1 = cb_w; u2 = cr_w; u3 = yw1;  }
    } else {
        if (yw1 >= cr_w)      { q1 = p1b[4];        q2 = p1b[(scr + 1u) << 2]; u1 = yw1;  u2 = cr_w; u3 = cb_w; }
        else if (yw1 >= cb_w) { q1 = p1b[scr << 2]; q2 = p1b[(scr + 1u) << 2]; u1 = cr_w; u2 = yw1;  u3 = cb_w; }
        else                  { q1 = p1b[scr << 2]; q2 = p1b[(scr + scb) << 2];u1 = cr_w; u2 = cb_w; u3 = yw1;  }
    }
    int32_t oy1 = (int32_t)(q0*(8u - u1) + q1*(u1 - u2) + q2*(u2 - u3) + q3*u3) + dy1;
    yp[1] = s1_bake_shr_clamp_u8(oy1, 3u);
}

/* ============================================================================
 * ARMv7-A NEON 16-Pixel Interleaved Row & Pair Bakers (0-LSB Bit-Exact!)
 * ============================================================================ */
#if defined(S1_BAKE_NEON)

static const uint32_t S1_TET17_OFF1[8] __attribute__((aligned(8))) = {
    (306u << 16) | 289u, (306u << 16) | 289u,
    (306u << 16) |  17u, ( 18u << 16) |  17u,
    (290u << 16) | 289u, (290u << 16) |   1u,
    ( 18u << 16) |   1u, ( 18u << 16) |   1u,
};
static const uint32_t S1_TET17_OFF4[8] __attribute__((aligned(8))) = {
    ((306u * 4u) << 16) | (289u * 4u), ((306u * 4u) << 16) | (289u * 4u),
    ((306u * 4u) << 16) | ( 17u * 4u), (( 18u * 4u) << 16) | ( 17u * 4u),
    ((290u * 4u) << 16) | (289u * 4u), ((290u * 4u) << 16) | (  1u * 4u),
    (( 18u * 4u) << 16) | (  1u * 4u), (( 18u * 4u) << 16) | (  1u * 4u),
};
static const uint32_t S1_TET33_OFF4[8] __attribute__((aligned(8))) = {
    ((1122u * 4u) << 16) | (1089u * 4u), ((1122u * 4u) << 16) | (1089u * 4u),
    ((1122u * 4u) << 16) | (  33u * 4u), ((  34u * 4u) << 16) | (  33u * 4u),
    ((1090u * 4u) << 16) | (1089u * 4u), ((1090u * 4u) << 16) | (   1u * 4u),
    ((  34u * 4u) << 16) | (   1u * 4u), ((  34u * 4u) << 16) | (   1u * 4u),
};

typedef struct {
    uint16_t idx[8];
    uint8_t  cd[8];
} S1GatherBuf;

__attribute__((optimize("O3"), always_inline))
static inline int16x8_t s1_pack_vd_y(int16_t d0, int16_t d1) {
    uint32_t word = (uint16_t)d0 | ((uint32_t)(uint16_t)d1 << 16);
    return vreinterpretq_s16_u32(vdupq_n_u32(word));
}

__attribute__((optimize("O3"), always_inline))
static inline int16x8_t s1_pack_vd_c(int16_t dy0, int16_t dc0, int16_t dy1, int16_t dc1) {
    int16_t tmp[8] = { dy0, dc0, dc0, 0, dy1, dc1, dc1, 0 };
    return vld1q_s16(tmp);
}

/* The base-node lane load steps directly to the diagonal. Keep the
 * two independent interior-node addresses live only for one pixel. The
 * byte kernel fills all eight lanes in one asm block: no zero-vector
 * initialization or accumulator dependencies across gather calls. */
#define S1_GATHER_NODE(I, LANE, LOAD, ALIGN, SHIFT) \
    "ldrh %[p], [%[gb], #" #I "*2]\n\t" \
    "ldrb %[o], [%[gb], #16+" #I "]\n\t" \
    "add %[p], %[lut], %[p]" SHIFT "\n\t" \
    "ldr %[o], [%[tet], %[o], lsl #2]\n\t" \
    "uxtah %[t], %[p], %[o]\n\t" \
    "add %[o], %[p], %[o], lsr #16\n\t" \
    "vld1." LOAD " {%P[q0][" #LANE "]}, [%[p]" ALIGN "], %[diag]\n\t" \
    "vld1." LOAD " {%P[q1][" #LANE "]}, [%[t]" ALIGN "]\n\t" \
    "vld1." LOAD " {%P[q2][" #LANE "]}, [%[o]" ALIGN "]\n\t" \
    "vld1." LOAD " {%P[q3][" #LANE "]}, [%[p]" ALIGN "]\n\t"

#define S1_GATHER(LUT, TET, GB, DIAG, BODY, Q0, Q1, Q2, Q3) do { \
    uint32_t p, o, t; \
    __asm__(BODY \
        : [p]"=&r"(p), [o]"=&r"(o), [t]"=&r"(t), [q0]"=&w"(Q0), [q1]"=&w"(Q1), [q2]"=&w"(Q2), [q3]"=&w"(Q3) \
        : [lut]"r"(LUT), [tet]"r"(TET), [gb]"r"(&(GB)), [diag]"r"(DIAG), "m"(GB)); \
} while (0)

#define S1_GATHER_Y_NODE(I, SHIFT) S1_GATHER_NODE(I, I, "8", "", SHIFT)
#define S1_GATHER_Y(LUT, TET, GB, DIAG, SHIFT, Q0, Q1, Q2, Q3) \
    S1_GATHER(LUT, TET, GB, DIAG, S1_GATHER_Y_NODE(0, SHIFT) S1_GATHER_Y_NODE(1, SHIFT) \
                                  S1_GATHER_Y_NODE(2, SHIFT) S1_GATHER_Y_NODE(3, SHIFT) \
                                  S1_GATHER_Y_NODE(4, SHIFT) S1_GATHER_Y_NODE(5, SHIFT) \
                                  S1_GATHER_Y_NODE(6, SHIFT) S1_GATHER_Y_NODE(7, SHIFT), Q0, Q1, Q2, Q3)
#define S1_GATHER_C_PAIR(LUT, TET, GB, DIAG, I0, I1, Q0, Q1, Q2, Q3) \
    S1_GATHER(LUT, TET, GB, DIAG, S1_GATHER_NODE(I0, 0, "32", ":32", ", lsl #2") \
                                  S1_GATHER_NODE(I1, 1, "32", ":32", ", lsl #2"), Q0, Q1, Q2, Q3)
#define S1_EVEN2_INTERP(DIAG, LUT4B, TET4, GB, I0, I1, EK0, EK1, EK2, EK3, TBL, VD, D0, D1, D2, D3, SH, RD, OUT_D) do { \
    S1_GATHER_C_PAIR(LUT4B, TET4, GB, DIAG, I0, I1, D0, D1, D2, D3); \
    uint16x8_t _s = vmull_u8(vreinterpret_u8_u32(D0), vtbl1_u8(EK0, TBL)); \
    _s = vmlal_u8(_s, vreinterpret_u8_u32(D1), vtbl1_u8(EK1, TBL)); \
    _s = vmlal_u8(_s, vreinterpret_u8_u32(D2), vtbl1_u8(EK2, TBL)); \
    _s = vmlal_u8(_s, vreinterpret_u8_u32(D3), vtbl1_u8(EK3, TBL)); \
    (OUT_D) = (RD) ? vrshrn_n_u16(_s, SH) : vqshrun_n_s16(vaddq_s16(vreinterpretq_s16_u16(_s), VD), SH); \
} while (0)

__attribute__((optimize("O3"), always_inline))
static inline uint8x8_t s1_neon_y8_17(const uint8_t *y17, const uint32_t *tet1,
                                      uint8x8_t vy, uint8x8_t cbw, uint8x8_t crw,
                                      uint8x8_t m_cb_cr, uint16x8_t uv_base, int16x8_t vd, int round_only) {
    S1GatherBuf gb;
    vst1q_u16(gb.idx, vaddw_u8(uv_base, vshr_n_u8(vy, 4)));
    uint8x8_t yw = vsub_u8(vand_u8(vy, vdup_n_u8(15u)), vcge_u8(vy, vdup_n_u8(248u)));
    vst1_u8(gb.cd, vorr_u8(vorr_u8(vand_u8(vcge_u8(yw, cbw), vdup_n_u8(4u)), m_cb_cr),
                           vand_u8(vcge_u8(yw, crw), vdup_n_u8(1u))));
    uint8x8_t hi = vmax_u8(cbw, crw), lo = vmin_u8(cbw, crw);
    uint8x8_t w1 = vmax_u8(yw, hi), w2 = vmin_u8(vmax_u8(yw, lo), hi), w3 = vmin_u8(yw, lo);
    uint8x8_t k0 = vsub_u8(vdup_n_u8(16u), w1), k1 = vsub_u8(w1, w2), k2 = vsub_u8(w2, w3);
    uint8x8_t q0, q1, q2, q3;
    S1_GATHER_Y(y17, tet1, gb, 307u, "", q0, q1, q2, q3);
    uint16x8_t acc = vmull_u8(q0, k0);
    acc = vmlal_u8(acc, q1, k1);
    acc = vmlal_u8(acc, q2, k2);
    acc = vmlal_u8(acc, q3, w3);
    return round_only ? vrshrn_n_u16(acc, 4) : vqshrun_n_s16(vaddq_s16(vreinterpretq_s16_u16(acc), vd), 4);
}

__attribute__((optimize("O3"), always_inline))
static inline uint8x8_t s1_neon_y8_33(const uint8_t *lut4_b, const uint32_t *tet4,
                                      uint8x8_t vy, uint8x8_t cbw, uint8x8_t crw,
                                      uint8x8_t m_cb_cr, uint16x8_t uv_base, int16x8_t vd, int round_only) {
    S1GatherBuf gb;
    vst1q_u16(gb.idx, vaddw_u8(uv_base, vshr_n_u8(vy, 3)));
    uint8x8_t yw = vsub_u8(vand_u8(vy, vdup_n_u8(7u)), vcge_u8(vy, vdup_n_u8(252u)));
    vst1_u8(gb.cd, vorr_u8(vorr_u8(vand_u8(vcge_u8(yw, cbw), vdup_n_u8(4u)), m_cb_cr),
                           vand_u8(vcge_u8(yw, crw), vdup_n_u8(1u))));
    uint8x8_t hi = vmax_u8(cbw, crw), lo = vmin_u8(cbw, crw);
    uint8x8_t w1 = vmax_u8(yw, hi), w2 = vmin_u8(vmax_u8(yw, lo), hi), w3 = vmin_u8(yw, lo);
    uint8x8_t k0 = vsub_u8(vdup_n_u8(8u), w1), k1 = vsub_u8(w1, w2), k2 = vsub_u8(w2, w3);
    uint8x8_t q0, q1, q2, q3;
    S1_GATHER_Y(lut4_b, tet4, gb, 4492u, ", lsl #2", q0, q1, q2, q3);
    uint16x8_t acc = vmull_u8(q0, k0);
    acc = vmlal_u8(acc, q1, k1);
    acc = vmlal_u8(acc, q2, k2);
    acc = vmlal_u8(acc, q3, w3);
    return round_only ? vrshrn_n_u16(acc, 3) : vqshrun_n_s16(vaddq_s16(vreinterpretq_s16_u16(acc), vd), 3);
}

__attribute__((optimize("O3"), always_inline))
static inline void s1_neon_ycbcr8_17(const uint8_t *lut4_b, const uint32_t *tet4,
                                     uint8x8_t vy, uint8x8_t cbw, uint8x8_t crw,
                                     uint8x8_t m_cb_cr, uint16x8_t uv_base,
                                     int16x8_t vd01, int16x8_t vd23,
                                     uint8x8_t *oy, uint8x8_t *ocb, uint8x8_t *ocr, int round_only) {
    static const uint8_t BCAST_01[8] __attribute__((aligned(8))) = { 0,0,0,0, 1,1,1,1 };
    S1GatherBuf gb;
    vst1q_u16(gb.idx, vaddw_u8(uv_base, vshr_n_u8(vy, 4)));
    uint8x8_t yw = vsub_u8(vand_u8(vy, vdup_n_u8(15u)), vcge_u8(vy, vdup_n_u8(248u)));
    vst1_u8(gb.cd, vorr_u8(vorr_u8(vand_u8(vcge_u8(yw, cbw), vdup_n_u8(4u)), m_cb_cr),
                           vand_u8(vcge_u8(yw, crw), vdup_n_u8(1u))));
    uint8x8_t hi = vmax_u8(cbw, crw), lo = vmin_u8(cbw, crw);
    uint8x8_t w1 = vmax_u8(yw, hi), w2 = vmin_u8(vmax_u8(yw, lo), hi), w3 = vmin_u8(yw, lo);
    uint8x8_t ek0 = vsub_u8(vdup_n_u8(16u), w1), ek1 = vsub_u8(w1, w2), ek2 = vsub_u8(w2, w3);
    uint8x8_t tbl = vld1_u8(BCAST_01), v2 = vdup_n_u8(2u);
    uint32x2_t td0, td1, td2, td3;
    uint8x8_t r01, r23, r45, r67;
    S1_EVEN2_INTERP(1228u, lut4_b, tet4, gb, 0, 1, ek0, ek1, ek2, w3, tbl, vd01, td0, td1, td2, td3, 4, round_only, r01);
    tbl = vadd_u8(tbl, v2);
    S1_EVEN2_INTERP(1228u, lut4_b, tet4, gb, 2, 3, ek0, ek1, ek2, w3, tbl, vd23, td0, td1, td2, td3, 4, round_only, r23);
    tbl = vadd_u8(tbl, v2);
    S1_EVEN2_INTERP(1228u, lut4_b, tet4, gb, 4, 5, ek0, ek1, ek2, w3, tbl, vd01, td0, td1, td2, td3, 4, round_only, r45);
    tbl = vadd_u8(tbl, v2);
    S1_EVEN2_INTERP(1228u, lut4_b, tet4, gb, 6, 7, ek0, ek1, ek2, w3, tbl, vd23, td0, td1, td2, td3, 4, round_only, r67);
    uint8x16x2_t u0  = vuzpq_u8(vcombine_u8(r01, r23), vcombine_u8(r45, r67));
    uint8x8x2_t  ycr = vuzp_u8(vget_low_u8(u0.val[0]), vget_high_u8(u0.val[0]));
    uint8x8x2_t  cbz = vuzp_u8(vget_low_u8(u0.val[1]), vget_high_u8(u0.val[1]));
    *oy = ycr.val[0]; *ocb = cbz.val[0]; *ocr = ycr.val[1];
}

__attribute__((optimize("O3"), always_inline))
static inline void s1_neon_ycbcr8_33(const uint8_t *lut4_b, const uint32_t *tet4,
                                     uint8x8_t vy, uint8x8_t cbw, uint8x8_t crw,
                                     uint8x8_t m_cb_cr, uint16x8_t uv_base,
                                     int16x8_t vd01, int16x8_t vd23,
                                     uint8x8_t *oy, uint8x8_t *ocb, uint8x8_t *ocr, int round_only) {
    static const uint8_t BCAST_01[8] __attribute__((aligned(8))) = { 0,0,0,0, 1,1,1,1 };
    S1GatherBuf gb;
    vst1q_u16(gb.idx, vaddw_u8(uv_base, vshr_n_u8(vy, 3)));
    uint8x8_t yw = vsub_u8(vand_u8(vy, vdup_n_u8(7u)), vcge_u8(vy, vdup_n_u8(252u)));
    vst1_u8(gb.cd, vorr_u8(vorr_u8(vand_u8(vcge_u8(yw, cbw), vdup_n_u8(4u)), m_cb_cr),
                           vand_u8(vcge_u8(yw, crw), vdup_n_u8(1u))));
    uint8x8_t hi = vmax_u8(cbw, crw), lo = vmin_u8(cbw, crw);
    uint8x8_t w1 = vmax_u8(yw, hi), w2 = vmin_u8(vmax_u8(yw, lo), hi), w3 = vmin_u8(yw, lo);
    uint8x8_t ek0 = vsub_u8(vdup_n_u8(8u), w1), ek1 = vsub_u8(w1, w2), ek2 = vsub_u8(w2, w3);
    uint8x8_t tbl = vld1_u8(BCAST_01), v2 = vdup_n_u8(2u);
    uint32x2_t td0, td1, td2, td3;
    uint8x8_t r01, r23, r45, r67;
    S1_EVEN2_INTERP(4492u, lut4_b, tet4, gb, 0, 1, ek0, ek1, ek2, w3, tbl, vd01, td0, td1, td2, td3, 3, round_only, r01);
    tbl = vadd_u8(tbl, v2);
    S1_EVEN2_INTERP(4492u, lut4_b, tet4, gb, 2, 3, ek0, ek1, ek2, w3, tbl, vd23, td0, td1, td2, td3, 3, round_only, r23);
    tbl = vadd_u8(tbl, v2);
    S1_EVEN2_INTERP(4492u, lut4_b, tet4, gb, 4, 5, ek0, ek1, ek2, w3, tbl, vd01, td0, td1, td2, td3, 3, round_only, r45);
    tbl = vadd_u8(tbl, v2);
    S1_EVEN2_INTERP(4492u, lut4_b, tet4, gb, 6, 7, ek0, ek1, ek2, w3, tbl, vd23, td0, td1, td2, td3, 3, round_only, r67);
    uint8x16x2_t u0  = vuzpq_u8(vcombine_u8(r01, r23), vcombine_u8(r45, r67));
    uint8x8x2_t  ycr = vuzp_u8(vget_low_u8(u0.val[0]), vget_high_u8(u0.val[0]));
    uint8x8x2_t  cbz = vuzp_u8(vget_low_u8(u0.val[1]), vget_high_u8(u0.val[1]));
    *oy = ycr.val[0]; *ocb = cbz.val[0]; *ocr = ycr.val[1];
}

#endif /* S1_BAKE_NEON */

/* ============================================================================
 * Per-Core L1-Hot 1024-px Tile Bounce Buffers & 64B NEON AXI Burst Copy
 *
 * On DC-S1 (MC892), 24MP photo pools (Pool 0x2C / 0x22) are Normal Non-Cacheable
 * (0x00011C02): PLD is a hardware NOP and alternating 16B vld2/vst2 stalls DDR.
 * Tiling through a 1 KiB/plane (2 KiB NV16 / 3 KiB NV12) Cached L1 buffer:
 *   1. Limits the 17^3 LUT and a bounce tile to about 27 KiB of data.
 *   2. Turns alternating 16B R/W into unidirectional 64B NEON bursts (vld1.8/vst1.8),
 *      alignment-safe even on 2B-aligned optical crop_x rows!
 *   3. Tile width 1024 is a multiple of 16 (and 4/8), preserving 0-LSB bit-exact
 *      4x4 Bayer luma & chroma phases across every tile boundary!
 * ============================================================================ */
#define S1_BAKE_BOUNCE_TILE_W  1024u
#define S1_BAKE_STRIP_ROWS     8u   /* 8 luma rows/strip -> ~4-6ms yield granularity & fine 3C balance */

typedef struct S1BakeBounce {
    uint8_t y0[S1_BAKE_BOUNCE_TILE_W] __attribute__((aligned(64)));
    uint8_t y1[S1_BAKE_BOUNCE_TILE_W] __attribute__((aligned(64)));
    int8_t  c[S1_BAKE_BOUNCE_TILE_W]  __attribute__((aligned(64)));
} S1BakeBounce;

#ifdef S1_HOST_TEST
static uintptr_t s_s1_bake_host_hi = 0u;
static inline uintptr_t s1_bake_va(uint32_t lo) {
    return s_s1_bake_host_hi | (uintptr_t)lo;
}
#else
static inline uintptr_t s1_bake_va(uint32_t lo) {
    return (uintptr_t)lo;
}
#endif

#if defined(S1_BAKE_NEON)
__attribute__((optimize("O3", "no-tree-loop-distribute-patterns", "no-tree-vectorize"), noinline))
#endif
static void s1_burst_copy(uint8_t *dst, const uint8_t *src, uint32_t n) {
    uint32_t i = 0u;
#if defined(S1_BAKE_NEON)
    if (n >= 64u) {
        const uint8_t *sp = src;
        uint8_t       *dp = dst;
        uint32_t      cnt = n >> 6;
        __asm__ volatile(
            "1:\n\t"
            "vld1.8 {d0-d3}, [%0]!\n\t"
            "vld1.8 {d4-d7}, [%0]!\n\t"
            "vst1.8 {d0-d3}, [%1]!\n\t"
            "vst1.8 {d4-d7}, [%1]!\n\t"
            "subs %2, %2, #1\n\t"
            "bne 1b\n\t"
            : "+r"(sp), "+r"(dp), "+r"(cnt)
            :
            : "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "cc", "memory");
        i = n & ~63u;
    }
    for (; i + 16u <= n; i += 16u)
        vst1q_u8(dst + i, vld1q_u8(src + i));
#endif
    for (; i < n; ++i)
        dst[i] = src[i];
}

#if defined(S1_BAKE_NEON)
__attribute__((optimize("O3", "no-tree-loop-distribute-patterns", "no-tree-vectorize"), noinline))
#endif
static void s1_burst_zero(uint8_t *dst, uint32_t n) {
    uint32_t i = 0u;
#if defined(S1_BAKE_NEON)
    if (n >= 64u) {
        uint8_t *dp  = dst;
        uint32_t cnt = n >> 6;
        __asm__ volatile(
            "veor q0, q0, q0\n\t"
            "veor q1, q1, q1\n\t"
            "veor q2, q2, q2\n\t"
            "veor q3, q3, q3\n\t"
            "1:\n\t"
            "vst1.8 {d0-d3}, [%0]!\n\t"
            "vst1.8 {d4-d7}, [%0]!\n\t"
            "subs %1, %1, #1\n\t"
            "bne 1b\n\t"
            : "+r"(dp), "+r"(cnt)
            :
            : "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "cc", "memory");
        i = n & ~63u;
    }
    for (; i + 16u <= n; i += 16u)
        vst1q_u8(dst + i, vdupq_n_u8(0u));
#endif
    for (; i < n; ++i)
        dst[i] = 0u;
}

/* ============================================================================
 * Row spans and bounded two-row NV12 chroma staging
 * ============================================================================ */

#if defined(S1_BAKE_NEON)

/* In the round-only span all weights are nonnegative and sum to
 * 1 << shift, so rounding 0..(255 << shift) cannot overflow u8.
 * The other span retains signed offsets and saturating narrowing. */
typedef struct {
    int16x8_t odd, even01, even23;
} S1BakePhase;

static __attribute__((always_inline)) inline S1BakePhase
s1_bake_phase(const int16_t *dy, const int16_t *dc)
{
    return (S1BakePhase){s1_pack_vd_y(dy[1], dy[3]),
        s1_pack_vd_c(dy[0], dc[0], dy[2], dc[1]), s1_pack_vd_c(dy[0], dc[2], dy[2], dc[3])};
}

__attribute__((optimize("O3", "no-tree-loop-distribute-patterns"), always_inline))
static inline void s1_bake_row_nv16_17_span(uint8_t *y_row, const int8_t *c_row, int8_t *out, uint32_t w,
                                     const uint8_t *y17, const uint32_t *lut4, const S1BakePhase *d, int round_only) {
    const uint8_t *lut4_b = (const uint8_t *)(const void *)lut4;
    for (; w; w -= 16, y_row += 16, c_row += 16, out += 16) {
        uint8x8x2_t vy = vld2_u8(y_row);
        uint8x8x2_t vc = vld2_u8((const uint8_t *)c_row);
        uint8x8_t vcb = veor_u8(vc.val[0], vdup_n_u8(0x80u));
        uint8x8_t vcr = veor_u8(vc.val[1], vdup_n_u8(0x80u));
        uint8x8_t cbw = vsub_u8(vand_u8(vcb, vdup_n_u8(15u)), vcge_u8(vcb, vdup_n_u8(248u)));
        uint8x8_t crw = vsub_u8(vand_u8(vcr, vdup_n_u8(15u)), vcge_u8(vcr, vdup_n_u8(248u)));
        uint8x8_t mc  = vand_u8(vcge_u8(cbw, crw), vdup_n_u8(2u));
        uint8x8_t cri = vshr_n_u8(vcr, 4);
        uint16x8_t uvb = vmlal_u8(vmlal_u8(vshll_n_u8(cri, 8), cri, vdup_n_u8(33u)),
                                  vshr_n_u8(vcb, 4), vdup_n_u8(17u));
        uint8x8_t oy1 = s1_neon_y8_17(y17, S1_TET17_OFF1, vy.val[1], cbw, crw, mc, uvb,
                                         round_only ? vdupq_n_s16(0) : d->odd, round_only);
        uint8x8_t oy0, ocb, ocr;
        s1_neon_ycbcr8_17(lut4_b, S1_TET17_OFF4, vy.val[0], cbw, crw, mc, uvb,
                          round_only ? vdupq_n_s16(0) : d->even01,
                          round_only ? vdupq_n_s16(0) : d->even23, &oy0, &ocb, &ocr, round_only);
        uint8x8x2_t yo = {{ oy0, oy1 }};
        uint8x8x2_t co = {{ veor_u8(ocb, vdup_n_u8(0x80u)), veor_u8(ocr, vdup_n_u8(0x80u)) }};
        vst2_u8(y_row, yo);
        vst2_u8((uint8_t *)out, co);
    }
}

__attribute__((optimize("O3", "no-tree-loop-distribute-patterns"), hot, noinline))
static void s1_bake_row_nv16_17_neon(uint8_t *y_row, const int8_t *c_row, int8_t *out, uint32_t w,
                                     const uint8_t *y17, const uint32_t *lut4, const S1BakePhase *d) {
    if (!d)
        s1_bake_row_nv16_17_span(y_row, c_row, out, w, y17, lut4, 0, 1);
    else
        s1_bake_row_nv16_17_span(y_row, c_row, out, w, y17, lut4, d, 0);
}

static void s1_bake_row_nv16_17(uint8_t *y_row, int8_t *c_row, uint32_t w,
                                const uint8_t *y17, const uint32_t *lut4,
                                const int16_t *dy, const int16_t *dc, int round_only)
{
    S1BakePhase d;
    if (!round_only) d = s1_bake_phase(dy, dc);
    uint32_t x = w & ~15u;
    s1_bake_row_nv16_17_neon(y_row, c_row, c_row, x, y17, lut4, round_only ? 0 : &d);
    for (; x + 1u < w; x += 2u) {
        uint32_t cb_u = (uint32_t)((int32_t)c_row[x] + 128);
        uint32_t cr_u = (uint32_t)((int32_t)c_row[x + 1u] + 128);
        const uint32_t *p_uv = lut4 + (cr_u >> 4) * 289u + (cb_u >> 4) * 17u;
        uint32_t cb_w = (cb_u & 15u) + (cb_u >= 248u ? 1u : 0u);
        uint32_t cr_w = (cr_u & 15u) + (cr_u >= 248u ? 1u : 0u);
        s1_bake_pair_17(p_uv, y_row[x], y_row[x + 1u], cb_w, cr_w, cb_w >= cr_w,
                        (int32_t)dy[x & 3u], (int32_t)dy[(x + 1u) & 3u],
                        (int32_t)dc[(x >> 1) & 3u], y_row + x, c_row + x);
    }
}

__attribute__((optimize("O3", "no-tree-loop-distribute-patterns"), hot, noinline))
static void s1_bake_row_nv16_17_mono_neon(uint8_t *y_row, const int8_t *c_row, uint32_t w,
                                          const uint8_t *y17, const uint32_t *lut4,
                                          const int16_t *dy) {
    const int16x8_t vde    = s1_pack_vd_y(dy[0], dy[2]);
    const int16x8_t vdo    = s1_pack_vd_y(dy[1], dy[3]);
    uint32_t x = 0u;
    for (; x + 16u <= w; x += 16u) {
        uint8x8x2_t vy = vld2_u8(y_row + x);
        uint8x8x2_t vc = vld2_u8((const uint8_t *)(c_row + x));
        uint8x8_t vcb = veor_u8(vc.val[0], vdup_n_u8(0x80u));
        uint8x8_t vcr = veor_u8(vc.val[1], vdup_n_u8(0x80u));
        uint8x8_t cbw = vsub_u8(vand_u8(vcb, vdup_n_u8(15u)), vcge_u8(vcb, vdup_n_u8(248u)));
        uint8x8_t crw = vsub_u8(vand_u8(vcr, vdup_n_u8(15u)), vcge_u8(vcr, vdup_n_u8(248u)));
        uint8x8_t mc  = vand_u8(vcge_u8(cbw, crw), vdup_n_u8(2u));
        uint8x8_t cri = vshr_n_u8(vcr, 4);
        uint16x8_t uvb = vmlal_u8(vmlal_u8(vshll_n_u8(cri, 8), cri, vdup_n_u8(33u)),
                                  vshr_n_u8(vcb, 4), vdup_n_u8(17u));
        uint8x8_t oy0 = s1_neon_y8_17(y17, S1_TET17_OFF1, vy.val[0], cbw, crw, mc, uvb, vde, 0);
        uint8x8_t oy1 = s1_neon_y8_17(y17, S1_TET17_OFF1, vy.val[1], cbw, crw, mc, uvb, vdo, 0);
        uint8x8x2_t yo = {{ oy0, oy1 }};
        vst2_u8(y_row + x, yo);
    }
    for (; x + 1u < w; x += 2u) {
        uint32_t cb_u = (uint32_t)((int32_t)c_row[x] + 128);
        uint32_t cr_u = (uint32_t)((int32_t)c_row[x + 1u] + 128);
        const uint32_t *p_uv = lut4 + (cr_u >> 4) * 289u + (cb_u >> 4) * 17u;
        uint32_t cb_w = (cb_u & 15u) + (cb_u >= 248u ? 1u : 0u);
        uint32_t cr_w = (cr_u & 15u) + (cr_u >= 248u ? 1u : 0u);
        int8_t ctmp[2];
        s1_bake_pair_17(p_uv, y_row[x], y_row[x + 1u], cb_w, cr_w, cb_w >= cr_w,
                        (int32_t)dy[x & 3u], (int32_t)dy[(x + 1u) & 3u], 8, y_row + x, ctmp);
    }
}

__attribute__((optimize("O3", "no-tree-loop-distribute-patterns"), always_inline))
static inline void s1_bake_row_nv16_33_span(uint8_t *y_row, const int8_t *c_row, int8_t *out, uint32_t w,
                                     const uint32_t *lut4, const S1BakePhase *d, int round_only) {
    const uint8_t *lut4_b = (const uint8_t *)(const void *)lut4;
    for (; w; w -= 16, y_row += 16, c_row += 16, out += 16) {
        uint8x8x2_t vy = vld2_u8(y_row);
        uint8x8x2_t vc = vld2_u8((const uint8_t *)c_row);
        uint8x8_t vcb = veor_u8(vc.val[0], vdup_n_u8(0x80u));
        uint8x8_t vcr = veor_u8(vc.val[1], vdup_n_u8(0x80u));
        uint8x8_t cbw = vsub_u8(vand_u8(vcb, vdup_n_u8(7u)), vcge_u8(vcb, vdup_n_u8(252u)));
        uint8x8_t crw = vsub_u8(vand_u8(vcr, vdup_n_u8(7u)), vcge_u8(vcr, vdup_n_u8(252u)));
        uint8x8_t mc  = vand_u8(vcge_u8(cbw, crw), vdup_n_u8(2u));
        uint8x8_t cri = vshr_n_u8(vcr, 3), cbi = vshr_n_u8(vcb, 3);
        uint16x8_t uvb = vmlal_u8(vmlal_u8(vshlq_n_u16(vmovl_u8(cri), 10), cri, vdup_n_u8(65u)),
                                  cbi, vdup_n_u8(33u));
        uint8x8_t oy0, ocb, ocr;
        s1_neon_ycbcr8_33(lut4_b, S1_TET33_OFF4, vy.val[0], cbw, crw, mc, uvb,
                          round_only ? vdupq_n_s16(0) : d->even01,
                          round_only ? vdupq_n_s16(0) : d->even23, &oy0, &ocb, &ocr, round_only);
        uint8x8x2_t co = {{ veor_u8(ocb, vdup_n_u8(0x80u)), veor_u8(ocr, vdup_n_u8(0x80u)) }};
        vst2_u8((uint8_t *)out, co);
        uint8x8_t oy1 = s1_neon_y8_33(lut4_b, S1_TET33_OFF4, vy.val[1], cbw, crw, mc, uvb,
                                         round_only ? vdupq_n_s16(0) : d->odd, round_only);
        uint8x8x2_t yo = {{ oy0, oy1 }};
        vst2_u8(y_row, yo);
    }
}

__attribute__((optimize("O3", "no-tree-loop-distribute-patterns"), hot, noinline))
static void s1_bake_row_nv16_33_neon(uint8_t *y_row, const int8_t *c_row, int8_t *out, uint32_t w,
                                     const uint32_t *lut4, const S1BakePhase *d) {
    if (!d)
        s1_bake_row_nv16_33_span(y_row, c_row, out, w, lut4, 0, 1);
    else
        s1_bake_row_nv16_33_span(y_row, c_row, out, w, lut4, d, 0);
}

static void s1_bake_row_nv16_33(uint8_t *y_row, int8_t *c_row, uint32_t w,
                                const uint32_t *lut4,
                                const int16_t *dy, const int16_t *dc, int round_only)
{
    S1BakePhase d;
    if (!round_only) d = s1_bake_phase(dy, dc);
    uint32_t x = w & ~15u;
    s1_bake_row_nv16_33_neon(y_row, c_row, c_row, x, lut4, round_only ? 0 : &d);
    for (; x + 1u < w; x += 2u) {
        uint32_t cb_u = (uint32_t)((int32_t)c_row[x] + 128);
        uint32_t cr_u = (uint32_t)((int32_t)c_row[x + 1u] + 128);
        const uint32_t *p_uv = lut4 + (cr_u >> 3) * 1089u + (cb_u >> 3) * 33u;
        uint32_t cb_w = (cb_u & 7u) + (cb_u >= 252u ? 1u : 0u);
        uint32_t cr_w = (cr_u & 7u) + (cr_u >= 252u ? 1u : 0u);
        s1_bake_pair_33(p_uv, y_row[x], y_row[x + 1u], cb_w, cr_w, cb_w >= cr_w,
                        (int32_t)dy[x & 3u], (int32_t)dy[(x + 1u) & 3u],
                        (int32_t)dc[(x >> 1) & 3u], y_row + x, c_row + x);
    }
}

__attribute__((optimize("O3", "no-tree-loop-distribute-patterns"), hot, noinline))
static void s1_bake_row_nv16_33_mono_neon(uint8_t *y_row, const int8_t *c_row, uint32_t w,
                                          const uint32_t *lut4,
                                          const int16_t *dy) {
    const uint8_t *lut4_b  = (const uint8_t *)(const void *)lut4;
    const int16x8_t vde    = s1_pack_vd_y(dy[0], dy[2]);
    const int16x8_t vdo    = s1_pack_vd_y(dy[1], dy[3]);
    uint32_t x = 0u;
    for (; x + 16u <= w; x += 16u) {
        uint8x8x2_t vy = vld2_u8(y_row + x);
        uint8x8x2_t vc = vld2_u8((const uint8_t *)(c_row + x));
        uint8x8_t vcb = veor_u8(vc.val[0], vdup_n_u8(0x80u));
        uint8x8_t vcr = veor_u8(vc.val[1], vdup_n_u8(0x80u));
        uint8x8_t cbw = vsub_u8(vand_u8(vcb, vdup_n_u8(7u)), vcge_u8(vcb, vdup_n_u8(252u)));
        uint8x8_t crw = vsub_u8(vand_u8(vcr, vdup_n_u8(7u)), vcge_u8(vcr, vdup_n_u8(252u)));
        uint8x8_t mc  = vand_u8(vcge_u8(cbw, crw), vdup_n_u8(2u));
        uint8x8_t cri = vshr_n_u8(vcr, 3), cbi = vshr_n_u8(vcb, 3);
        uint16x8_t uvb = vmlal_u8(vmlal_u8(vshlq_n_u16(vmovl_u8(cri), 10), cri, vdup_n_u8(65u)),
                                  cbi, vdup_n_u8(33u));
        uint8x8_t oy0 = s1_neon_y8_33(lut4_b, S1_TET33_OFF4, vy.val[0], cbw, crw, mc, uvb, vde, 0);
        uint8x8_t oy1 = s1_neon_y8_33(lut4_b, S1_TET33_OFF4, vy.val[1], cbw, crw, mc, uvb, vdo, 0);
        uint8x8x2_t yo = {{ oy0, oy1 }};
        vst2_u8(y_row + x, yo);
    }
    for (; x + 1u < w; x += 2u) {
        uint32_t cb_u = (uint32_t)((int32_t)c_row[x] + 128);
        uint32_t cr_u = (uint32_t)((int32_t)c_row[x + 1u] + 128);
        const uint32_t *p_uv = lut4 + (cr_u >> 3) * 1089u + (cb_u >> 3) * 33u;
        uint32_t cb_w = (cb_u & 7u) + (cb_u >= 252u ? 1u : 0u);
        uint32_t cr_w = (cr_u & 7u) + (cr_u >= 252u ? 1u : 0u);
        int8_t ctmp[2];
        s1_bake_pair_33(p_uv, y_row[x], y_row[x + 1u], cb_w, cr_w, cb_w >= cr_w,
                        (int32_t)dy[x & 3u], (int32_t)dy[(x + 1u) & 3u], 4, y_row + x, ctmp);
    }
}

/* Separate round-only spans keep the NV16/Bayer loops intact. Reuse one
 * input CbCr load and geometry for both rows of each 2x2 cell. Keep the
 * original per-row tetrahedral evaluation and rounding; averaging the
 * two unsigned C bytes and then centering equals the old signed VHADD. */
__attribute__((optimize("O3", "no-tree-loop-distribute-patterns"), hot, noinline, section(".text.s1_bake_nv12_round")))
static void s1_bake_nv12_17_round(uint8_t *y0, uint8_t *y1, int8_t *c_row, uint32_t w,
                                     const uint8_t *y17, const uint32_t *lut4)
{
    const uint8_t *lut4_b = (const uint8_t *)lut4;
    const int16x8_t zero = vdupq_n_s16(0);
    for (; w; w -= 16, y0 += 16, y1 += 16, c_row += 16) {
        uint8x8x2_t vc = vld2_u8((const uint8_t *)c_row);
        uint8x8_t vcb = veor_u8(vc.val[0], vdup_n_u8(0x80u));
        uint8x8_t vcr = veor_u8(vc.val[1], vdup_n_u8(0x80u));
        uint8x8_t cbw = vsub_u8(vand_u8(vcb, vdup_n_u8(15u)), vcge_u8(vcb, vdup_n_u8(248u)));
        uint8x8_t crw = vsub_u8(vand_u8(vcr, vdup_n_u8(15u)), vcge_u8(vcr, vdup_n_u8(248u)));
        uint8x8_t mc  = vand_u8(vcge_u8(cbw, crw), vdup_n_u8(2u));
        uint8x8_t cri = vshr_n_u8(vcr, 4);
        uint16x8_t uvb = vmlal_u8(vmlal_u8(vshll_n_u8(cri, 8), cri, vdup_n_u8(33u)),
                                  vshr_n_u8(vcb, 4), vdup_n_u8(17u));
        uint8x8_t cb0, cr0;
        uint8_t *y = y0;
        for (unsigned row = 0;; ++row) {
            uint8x8x2_t vy = vld2_u8(y);
            uint8x8_t even, cb, cr;
            uint8x8_t odd = s1_neon_y8_17(y17, S1_TET17_OFF1, vy.val[1], cbw, crw, mc, uvb, zero, 1);
            s1_neon_ycbcr8_17(lut4_b, S1_TET17_OFF4, vy.val[0], cbw, crw, mc, uvb,
                              zero, zero, &even, &cb, &cr, 1);
            vst2_u8(y, (uint8x8x2_t){{even, odd}});
            if (row) {
                cb = veor_u8(vhadd_u8(cb0, cb), vdup_n_u8(128));
                cr = veor_u8(vhadd_u8(cr0, cr), vdup_n_u8(128));
                vst2_u8((uint8_t *)c_row, (uint8x8x2_t){{cb, cr}});
                break;
            }
            cb0 = cb;
            cr0 = cr;
            y = y1;
        }
    }
}

__attribute__((optimize("O3", "no-tree-loop-distribute-patterns"), hot, noinline, section(".text.s1_bake_nv12_round")))
static void s1_bake_nv12_33_round(uint8_t *y0, uint8_t *y1, int8_t *c_row, uint32_t w,
                                     const uint32_t *lut4)
{
    const uint8_t *lut4_b = (const uint8_t *)lut4;
    const int16x8_t zero = vdupq_n_s16(0);
    for (; w; w -= 16, y0 += 16, y1 += 16, c_row += 16) {
        uint8x8x2_t vc = vld2_u8((const uint8_t *)c_row);
        uint8x8_t vcb = veor_u8(vc.val[0], vdup_n_u8(0x80u));
        uint8x8_t vcr = veor_u8(vc.val[1], vdup_n_u8(0x80u));
        uint8x8_t cbw = vsub_u8(vand_u8(vcb, vdup_n_u8(7u)), vcge_u8(vcb, vdup_n_u8(252u)));
        uint8x8_t crw = vsub_u8(vand_u8(vcr, vdup_n_u8(7u)), vcge_u8(vcr, vdup_n_u8(252u)));
        uint8x8_t mc  = vand_u8(vcge_u8(cbw, crw), vdup_n_u8(2u));
        uint8x8_t cri = vshr_n_u8(vcr, 3), cbi = vshr_n_u8(vcb, 3);
        uint16x8_t uvb = vmlal_u8(vmlal_u8(vshlq_n_u16(vmovl_u8(cri), 10), cri, vdup_n_u8(65u)),
                                  cbi, vdup_n_u8(33u));
        uint8x8_t cb0, cr0;
        uint8_t *y = y0;
        for (unsigned row = 0;; ++row) {
            uint8x8x2_t vy = vld2_u8(y);
            uint8x8_t even, cb, cr;
            uint8x8_t odd = s1_neon_y8_33(lut4_b, S1_TET33_OFF4, vy.val[1], cbw, crw, mc, uvb, zero, 1);
            s1_neon_ycbcr8_33(lut4_b, S1_TET33_OFF4, vy.val[0], cbw, crw, mc, uvb,
                              zero, zero, &even, &cb, &cr, 1);
            vst2_u8(y, (uint8x8x2_t){{even, odd}});
            if (row) {
                cb = veor_u8(vhadd_u8(cb0, cb), vdup_n_u8(128));
                cr = veor_u8(vhadd_u8(cr0, cr), vdup_n_u8(128));
                vst2_u8((uint8_t *)c_row, (uint8x8x2_t){{cb, cr}});
                break;
            }
            cb0 = cb;
            cr0 = cr;
            y = y1;
        }
    }
}

__attribute__((optimize("O3", "no-tree-loop-distribute-patterns"), hot, noinline))
static void s1_bake_pair_nv12_17_neon(uint8_t *y0_row, uint8_t *y1_row, int8_t *c_row, uint32_t w,
                                      const uint8_t *y17, const uint32_t *lut4,
                                      const int16_t *dy0, const int16_t *dy1, const int16_t *dc,
                                      int round_only) {
    /* Both rows use the original CbCr. A bounded stack block keeps one
     * transformed chroma row while the shared NV16 kernel runs on row 1.
     * Signed halving add gives floor((C0 + C1) / 2) in centered units;
     * each row has already been individually rounded and clamped. */
    int8_t tmp[256] __attribute__((aligned(16)));
    S1BakePhase d0, d1;
    if (!round_only) {
        d0 = s1_bake_phase(dy0, dc);
        d1 = s1_bake_phase(dy1, dc);
    }
    uint32_t x = 0;
    uint32_t end = w & ~15u;
    for (; x < end;) {
        uint32_t n = end - x < sizeof tmp ? end - x : sizeof tmp;
        s1_bake_row_nv16_17_neon(y0_row + x, c_row + x, tmp, n, y17, lut4, round_only ? 0 : &d0);
        s1_bake_row_nv16_17_neon(y1_row + x, c_row + x, c_row + x, n, y17, lut4, round_only ? 0 : &d1);
        for (uint32_t k = 0; k < n; k += 16) {
            int8x16_t c0 = vld1q_s8(tmp + k), c1 = vld1q_s8(c_row + x + k);
            vst1q_s8(c_row + x + k, vhaddq_s8(c0, c1));
        }
        x += n;
    }
    for (; x + 1u < w; x += 2u) {
        uint32_t cb_u = (uint32_t)((int32_t)c_row[x] + 128);
        uint32_t cr_u = (uint32_t)((int32_t)c_row[x + 1u] + 128);
        int8_t c0[2], c1[2];
        const uint32_t *p_uv = lut4 + (cr_u >> 4) * 289u + (cb_u >> 4) * 17u;
        uint32_t cb_w = (cb_u & 15u) + (cb_u >= 248u ? 1u : 0u);
        uint32_t cr_w = (cr_u & 15u) + (cr_u >= 248u ? 1u : 0u);
        s1_bake_pair_17(p_uv, y0_row[x], y0_row[x + 1u], cb_w, cr_w, cb_w >= cr_w,
                        (int32_t)dy0[x & 3u], (int32_t)dy0[(x + 1u) & 3u], (int32_t)dc[(x >> 1) & 3u],
                        y0_row + x, c0);
        s1_bake_pair_17(p_uv, y1_row[x], y1_row[x + 1u], cb_w, cr_w, cb_w >= cr_w,
                        (int32_t)dy1[x & 3u], (int32_t)dy1[(x + 1u) & 3u], (int32_t)dc[(x >> 1) & 3u],
                        y1_row + x, c1);
        int32_t a0 = (int32_t)c0[0] + 128, b0 = (int32_t)c1[0] + 128;
        int32_t a1 = (int32_t)c0[1] + 128, b1 = (int32_t)c1[1] + 128;
        c_row[x]      = (int8_t)(((a0 + b0) >> 1) - 128);
        c_row[x + 1u] = (int8_t)(((a1 + b1) >> 1) - 128);
    }
}

__attribute__((optimize("O3", "no-tree-loop-distribute-patterns"), hot, noinline))
static void s1_bake_pair_nv12_33_neon(uint8_t *y0_row, uint8_t *y1_row, int8_t *c_row, uint32_t w,
                                      const uint32_t *lut4,
                                      const int16_t *dy0, const int16_t *dy1, const int16_t *dc,
                                      int round_only) {
    /* Both rows use the original CbCr. A bounded stack block keeps one
     * transformed chroma row while the shared NV16 kernel runs on row 1.
     * Signed halving add gives floor((C0 + C1) / 2) in centered units;
     * each row has already been individually rounded and clamped. */
    int8_t tmp[256] __attribute__((aligned(16)));
    S1BakePhase d0, d1;
    if (!round_only) {
        d0 = s1_bake_phase(dy0, dc);
        d1 = s1_bake_phase(dy1, dc);
    }
    uint32_t x = 0;
    uint32_t end = w & ~15u;
    for (; x < end;) {
        uint32_t n = end - x < sizeof tmp ? end - x : sizeof tmp;
        s1_bake_row_nv16_33_neon(y0_row + x, c_row + x, tmp, n, lut4, round_only ? 0 : &d0);
        s1_bake_row_nv16_33_neon(y1_row + x, c_row + x, c_row + x, n, lut4, round_only ? 0 : &d1);
        for (uint32_t k = 0; k < n; k += 16) {
            int8x16_t c0 = vld1q_s8(tmp + k), c1 = vld1q_s8(c_row + x + k);
            vst1q_s8(c_row + x + k, vhaddq_s8(c0, c1));
        }
        x += n;
    }
    for (; x + 1u < w; x += 2u) {
        uint32_t cb_u = (uint32_t)((int32_t)c_row[x] + 128);
        uint32_t cr_u = (uint32_t)((int32_t)c_row[x + 1u] + 128);
        int8_t c0[2], c1[2];
        const uint32_t *p_uv = lut4 + (cr_u >> 3) * 1089u + (cb_u >> 3) * 33u;
        uint32_t cb_w = (cb_u & 7u) + (cb_u >= 252u ? 1u : 0u);
        uint32_t cr_w = (cr_u & 7u) + (cr_u >= 252u ? 1u : 0u);
        s1_bake_pair_33(p_uv, y0_row[x], y0_row[x + 1u], cb_w, cr_w, cb_w >= cr_w,
                        (int32_t)dy0[x & 3u], (int32_t)dy0[(x + 1u) & 3u], (int32_t)dc[(x >> 1) & 3u],
                        y0_row + x, c0);
        s1_bake_pair_33(p_uv, y1_row[x], y1_row[x + 1u], cb_w, cr_w, cb_w >= cr_w,
                        (int32_t)dy1[x & 3u], (int32_t)dy1[(x + 1u) & 3u], (int32_t)dc[(x >> 1) & 3u],
                        y1_row + x, c1);
        int32_t a0 = (int32_t)c0[0] + 128, b0 = (int32_t)c1[0] + 128;
        int32_t a1 = (int32_t)c0[1] + 128, b1 = (int32_t)c1[1] + 128;
        c_row[x]      = (int8_t)(((a0 + b0) >> 1) - 128);
        c_row[x + 1u] = (int8_t)(((a1 + b1) >> 1) - 128);
    }
}

#endif /* S1_BAKE_NEON */

static inline void s1_bake_row_nv16(uint8_t *y_row, int8_t *c_row, uint32_t w,
                                    uint8_t grid, uint8_t is_mono,
                                    const uint8_t *y17, const uint32_t *lut4,
                                    const int16_t *dy, const int16_t *dc, int zero_c, int round_only) {
#if defined(S1_BAKE_NEON)
    if (grid == 17u && y17) {
        if (is_mono) {
            s1_bake_row_nv16_17_mono_neon(y_row, c_row, w, y17, lut4, dy);
            if (zero_c) s1_burst_zero((uint8_t *)c_row, w);
        } else {
            s1_bake_row_nv16_17(y_row, c_row, w, y17, lut4, dy, dc, round_only);
        }
    } else {
        if (is_mono) {
            s1_bake_row_nv16_33_mono_neon(y_row, c_row, w, lut4, dy);
            if (zero_c) s1_burst_zero((uint8_t *)c_row, w);
        } else {
            s1_bake_row_nv16_33(y_row, c_row, w, lut4, dy, dc, round_only);
        }
    }
#else
    (void)y17;
    (void)round_only;
    for (uint32_t x = 0u; x + 1u < w; x += 2u) {
        uint32_t cb_u = (uint32_t)((int32_t)c_row[x] + 128);
        uint32_t cr_u = (uint32_t)((int32_t)c_row[x + 1u] + 128);
        int8_t ctmp[2];
        if (grid == 17u) {
            const uint32_t *p_uv = lut4 + (cr_u >> 4) * 289u + (cb_u >> 4) * 17u;
            uint32_t cb_w = (cb_u & 15u) + (cb_u >= 248u ? 1u : 0u);
            uint32_t cr_w = (cr_u & 15u) + (cr_u >= 248u ? 1u : 0u);
            s1_bake_pair_17(p_uv, y_row[x], y_row[x + 1u], cb_w, cr_w, cb_w >= cr_w,
                            (int32_t)dy[x & 3u], (int32_t)dy[(x + 1u) & 3u],
                            is_mono ? 8 : (int32_t)dc[(x >> 1) & 3u],
                            y_row + x, is_mono ? ctmp : (c_row + x));
        } else {
            const uint32_t *p_uv = lut4 + (cr_u >> 3) * 1089u + (cb_u >> 3) * 33u;
            uint32_t cb_w = (cb_u & 7u) + (cb_u >= 252u ? 1u : 0u);
            uint32_t cr_w = (cr_u & 7u) + (cr_u >= 252u ? 1u : 0u);
            s1_bake_pair_33(p_uv, y_row[x], y_row[x + 1u], cb_w, cr_w, cb_w >= cr_w,
                            (int32_t)dy[x & 3u], (int32_t)dy[(x + 1u) & 3u],
                            is_mono ? 4 : (int32_t)dc[(x >> 1) & 3u],
                            y_row + x, is_mono ? ctmp : (c_row + x));
        }
        if (is_mono && zero_c) {
            c_row[x]      = 0;
            c_row[x + 1u] = 0;
        }
    }
#endif
}

static inline void s1_bake_pair_nv12(uint8_t *y0_row, uint8_t *y1_row, int8_t *c_row, uint32_t w,
                                     uint8_t grid, uint8_t is_mono,
                                     const uint8_t *y17, const uint32_t *lut4,
                                     const int16_t *dy0, const int16_t *dy1, const int16_t *dc,
                                     int zero_c, int round_only) {
#if defined(S1_BAKE_NEON)
    if (round_only) {
        uint32_t end = w & ~15u;
        if (grid == 17u && y17)
            s1_bake_nv12_17_round(y0_row, y1_row, c_row, end, y17, lut4);
        else
            s1_bake_nv12_33_round(y0_row, y1_row, c_row, end, lut4);
        if (is_mono && zero_c) s1_burst_zero((uint8_t *)c_row, end);
        /* The 16-wide prefix preserves the Y and C dither phases in the tail. */
        w -= end;
        y0_row += end;
        y1_row += end;
        c_row += end;
    }
    if (grid == 17u && y17)
        s1_bake_pair_nv12_17_neon(y0_row, y1_row, c_row, w, y17, lut4, dy0, dy1, dc, round_only);
    else
        s1_bake_pair_nv12_33_neon(y0_row, y1_row, c_row, w, lut4, dy0, dy1, dc, round_only);
    if (is_mono && zero_c)
        s1_burst_zero((uint8_t *)c_row, w);
#else
    (void)y17;
    (void)round_only;
    for (uint32_t x = 0u; x + 1u < w; x += 2u) {
        uint32_t cb_u = (uint32_t)((int32_t)c_row[x] + 128);
        uint32_t cr_u = (uint32_t)((int32_t)c_row[x + 1u] + 128);
        int8_t c0[2], c1[2];
        if (grid == 17u) {
            const uint32_t *p_uv = lut4 + (cr_u >> 4) * 289u + (cb_u >> 4) * 17u;
            uint32_t cb_w = (cb_u & 15u) + (cb_u >= 248u ? 1u : 0u);
            uint32_t cr_w = (cr_u & 15u) + (cr_u >= 248u ? 1u : 0u);
            s1_bake_pair_17(p_uv, y0_row[x], y0_row[x + 1u], cb_w, cr_w, cb_w >= cr_w,
                            (int32_t)dy0[x & 3u], (int32_t)dy0[(x + 1u) & 3u], (int32_t)dc[(x >> 1) & 3u],
                            y0_row + x, c0);
            s1_bake_pair_17(p_uv, y1_row[x], y1_row[x + 1u], cb_w, cr_w, cb_w >= cr_w,
                            (int32_t)dy1[x & 3u], (int32_t)dy1[(x + 1u) & 3u], (int32_t)dc[(x >> 1) & 3u],
                            y1_row + x, c1);
        } else {
            const uint32_t *p_uv = lut4 + (cr_u >> 3) * 1089u + (cb_u >> 3) * 33u;
            uint32_t cb_w = (cb_u & 7u) + (cb_u >= 252u ? 1u : 0u);
            uint32_t cr_w = (cr_u & 7u) + (cr_u >= 252u ? 1u : 0u);
            s1_bake_pair_33(p_uv, y0_row[x], y0_row[x + 1u], cb_w, cr_w, cb_w >= cr_w,
                            (int32_t)dy0[x & 3u], (int32_t)dy0[(x + 1u) & 3u], (int32_t)dc[(x >> 1) & 3u],
                            y0_row + x, c0);
            s1_bake_pair_33(p_uv, y1_row[x], y1_row[x + 1u], cb_w, cr_w, cb_w >= cr_w,
                            (int32_t)dy1[x & 3u], (int32_t)dy1[(x + 1u) & 3u], (int32_t)dc[(x >> 1) & 3u],
                            y1_row + x, c1);
        }
        if (is_mono) {
            if (zero_c) { c_row[x] = 0; c_row[x + 1u] = 0; }
        } else {
            int32_t a0 = (int32_t)c0[0] + 128, b0 = (int32_t)c1[0] + 128;
            int32_t a1 = (int32_t)c0[1] + 128, b1 = (int32_t)c1[1] + 128;
            c_row[x]      = (int8_t)(((a0 + b0) >> 1) - 128);
            c_row[x + 1u] = (int8_t)(((a1 + b1) >> 1) - 128);
        }
    }
#endif
}

/* ============================================================================
 * Unified Multi-Slice SMP Job Dispatcher (8-row strips, 1 launch/join per pass!)
 * ============================================================================ */

typedef struct S1LutBakeJob S1LutBakeJob;
/* Select the row/pair operation once per job. The strip walker handles
 * cache ownership and bounce copies only; kernels and grain see exactly
 * the same coordinates for cached and uncached inputs. */
typedef void (*S1BakeTileFn)(const S1LutBakeJob *job, uint8_t *y0, uint8_t *y1, int8_t *c,
                             unsigned w, unsigned row, unsigned x, unsigned worker);

struct S1LutBakeJob {
    const S1PhotoSlice *slices;
    uint32_t            slice_count;
    uint32_t            strip_end[S1_PHOTO_MAX_SLICES];
    uint32_t            w;
    uint32_t            row_span;
    int                 y_cached;
    int                 c_cached;
    uint8_t             is_nv16;
    uint8_t             grid;
    uint8_t             is_mono;
    uint8_t             dither_mode;
    const uint8_t      *y17;
    const uint32_t     *lut4;
    S1PhotoGrainFn      grain;
    const int16_t      (*bt)[4];
    S1BakeTileFn        tile;
    S1DiagPhoto        *observation;
    S1BakeBounce       *bounce; /* Optional array of 3 per-core Cached L1 bounce tiles */
};

static void bake_nv16(const S1LutBakeJob *j, uint8_t *y, uint8_t *unused, int8_t *c, unsigned w, unsigned row,
                      unsigned x, unsigned worker)
{
    (void)worker;
    (void)unused;
    const int16_t *d = j->bt[row & 3];
    s1_bake_row_nv16(y, c, w, j->grid, j->is_mono, j->y17, j->lut4, d, d,
                     !j->bounce || j->c_cached, j->dither_mode == S1_LUT_DITHER_OFF);
    if (j->grain) j->grain(y, w, row, x);
}

static void bake_nv12(const S1LutBakeJob *j, uint8_t *y0, uint8_t *y1, int8_t *c, unsigned w, unsigned row,
                      unsigned x, unsigned worker)
{
    (void)worker;
    s1_bake_pair_nv12(y0, y1, c, w, j->grid, j->is_mono, j->y17, j->lut4, j->bt[row & 3],
                      j->bt[(row + 1) & 3], j->bt[(row >> 1) & 3],
                      !j->bounce || j->c_cached, j->dither_mode == S1_LUT_DITHER_OFF);
    if (j->grain) {
        j->grain(y0, w, row, x);
        j->grain(y1, w, row + 1, x);
    }
}

static void s1_bake_strip_worker(void *vctx, uint32_t u0, uint32_t u1, uint32_t worker_idx) {
    const S1LutBakeJob *job = (const S1LutBakeJob *)vctx;
    uint32_t wi = (worker_idx < 3u) ? worker_idx : 0u;
    S1BakeBounce *bb = job->bounce ? &job->bounce[wi] : 0;
    int bounce_y = (bb && !job->y_cached);
    int bounce_c = (bb && !job->c_cached);

    for (uint32_t s = u0; s < u1; ++s) {
        uint32_t si = 0u;
        while (si + 1u < job->slice_count && s >= job->strip_end[si])
            si++;
        const S1PhotoSlice *sl = &job->slices[si];
        uint32_t base_s = (si > 0u) ? job->strip_end[si - 1u] : 0u;

        if (job->is_nv16) {
            uint32_t r0 = (s - base_s) * S1_BAKE_STRIP_ROWS;
            if (r0 >= sl->h) continue;
            uint32_t r1 = r0 + S1_BAKE_STRIP_ROWS;
            if (r1 > sl->h) r1 = sl->h;

            if (job->y_cached || job->c_cached) {
                for (uint32_t r = r0; r < r1; ++r) {
                    if (job->y_cached) s1_bake_dcache_clean_inv_nodsb(sl->y_va + r * sl->ys, job->row_span);
                    if (job->c_cached) s1_bake_dcache_clean_inv_nodsb(sl->c_va + r * sl->cs, job->row_span);
                }
                s1_bake_dsb();
            }

            if (bounce_y || bounce_c) {
                for (uint32_t r = r0; r < r1; ++r) {
                    uint32_t pr = sl->phys_row0 + r * sl->phys_step;
                    uint8_t *yr = (uint8_t *)s1_bake_va(sl->y_va + r * sl->ys);
                    int8_t  *cr = (int8_t  *)s1_bake_va(sl->c_va + r * sl->cs);
                    for (uint32_t tx = 0u; tx < job->w; tx += S1_BAKE_BOUNCE_TILE_W) {
                        uint32_t tw = job->w - tx;
                        if (tw > S1_BAKE_BOUNCE_TILE_W) tw = S1_BAKE_BOUNCE_TILE_W;
                        uint8_t *py = yr + tx;
                        int8_t  *pc = cr + tx;
                        if (bounce_y) { s1_burst_copy(bb->y0, py, tw); py = bb->y0; }
                        if (bounce_c) { s1_burst_copy((uint8_t *)bb->c, (const uint8_t *)pc, tw); pc = bb->c; }
                        job->tile(job,py,0,pc,tw,pr,tx,wi);
                        if (bounce_y) s1_burst_copy(yr + tx, bb->y0, tw);
                        if (bounce_c) {
                            if (job->is_mono) s1_burst_zero((uint8_t *)(cr + tx), tw);
                            else              s1_burst_copy((uint8_t *)(cr + tx), (const uint8_t *)bb->c, tw);
                        }
                    }
                }
            } else {
                for (uint32_t r = r0; r < r1; ++r) {
                    uint32_t pr = sl->phys_row0 + r * sl->phys_step;
                    uint8_t *yr = (uint8_t *)s1_bake_va(sl->y_va + r * sl->ys);
                    int8_t  *cr = (int8_t  *)s1_bake_va(sl->c_va + r * sl->cs);
                    job->tile(job,yr,0,cr,job->w,pr,0,wi);
                }
            }

            if (job->y_cached || job->c_cached) {
                for (uint32_t r = r0; r < r1; ++r) {
                    if (job->y_cached) s1_bake_dcache_clean_nodsb(sl->y_va + r * sl->ys, job->row_span);
                    if (job->c_cached) s1_bake_dcache_clean_nodsb(sl->c_va + r * sl->cs, job->row_span);
                }
                s1_bake_dsb();
            }
        } else {
            /* NV12: 4 chroma pairs (8 luma rows) per strip */
            uint32_t pairs = sl->h >> 1;
            uint32_t p0 = (s - base_s) * (S1_BAKE_STRIP_ROWS >> 1);
            if (p0 >= pairs) continue;
            uint32_t p1 = p0 + (S1_BAKE_STRIP_ROWS >> 1);
            if (p1 > pairs) p1 = pairs;

            if (job->y_cached || job->c_cached) {
                for (uint32_t p = p0; p < p1; ++p) {
                    uint32_t r = p << 1;
                    if (job->y_cached) {
                        s1_bake_dcache_clean_inv_nodsb(sl->y_va + r * sl->ys, job->row_span);
                        s1_bake_dcache_clean_inv_nodsb(sl->y_va + (r + 1u) * sl->ys, job->row_span);
                    }
                    if (job->c_cached)
                        s1_bake_dcache_clean_inv_nodsb(sl->c_va + p * sl->cs, job->row_span);
                }
                s1_bake_dsb();
            }

            if (bounce_y || bounce_c) {
                for (uint32_t p = p0; p < p1; ++p) {
                    uint32_t r    = p << 1;
                    uint32_t pr   = sl->phys_row0 + r * sl->phys_step;
                    uint8_t *y0 = (uint8_t *)s1_bake_va(sl->y_va + r * sl->ys);
                    uint8_t *y1 = (uint8_t *)s1_bake_va(sl->y_va + (r + 1u) * sl->ys);
                    int8_t  *cr = (int8_t  *)s1_bake_va(sl->c_va + p * sl->cs);
                    for (uint32_t tx = 0u; tx < job->w; tx += S1_BAKE_BOUNCE_TILE_W) {
                        uint32_t tw = job->w - tx;
                        if (tw > S1_BAKE_BOUNCE_TILE_W) tw = S1_BAKE_BOUNCE_TILE_W;
                        uint8_t *py0 = y0 + tx, *py1 = y1 + tx;
                        int8_t  *pc  = cr + tx;
                        if (bounce_y) {
                            s1_burst_copy(bb->y0, py0, tw); py0 = bb->y0;
                            s1_burst_copy(bb->y1, py1, tw); py1 = bb->y1;
                        }
                        if (bounce_c) {
                            s1_burst_copy((uint8_t *)bb->c, (const uint8_t *)pc, tw); pc = bb->c;
                        }
                        job->tile(job,py0,py1,pc,tw,pr,tx,wi);
                        if (bounce_y) {
                            s1_burst_copy(y0 + tx, bb->y0, tw);
                            s1_burst_copy(y1 + tx, bb->y1, tw);
                        }
                        if (bounce_c) {
                            if (job->is_mono) s1_burst_zero((uint8_t *)(cr + tx), tw);
                            else              s1_burst_copy((uint8_t *)(cr + tx), (const uint8_t *)bb->c, tw);
                        }
                    }
                }
            } else {
                for (uint32_t p = p0; p < p1; ++p) {
                    uint32_t r    = p << 1;
                    uint32_t pr   = sl->phys_row0 + r * sl->phys_step;
                    uint8_t *y0 = (uint8_t *)s1_bake_va(sl->y_va + r * sl->ys);
                    uint8_t *y1 = (uint8_t *)s1_bake_va(sl->y_va + (r + 1u) * sl->ys);
                    int8_t  *cr = (int8_t  *)s1_bake_va(sl->c_va + p * sl->cs);
                    job->tile(job,y0,y1,cr,job->w,pr,0,wi);
                }
            }

            if (job->y_cached || job->c_cached) {
                for (uint32_t p = p0; p < p1; ++p) {
                    uint32_t r = p << 1;
                    if (job->y_cached) {
                        s1_bake_dcache_clean_nodsb(sl->y_va + r * sl->ys, job->row_span);
                        s1_bake_dcache_clean_nodsb(sl->y_va + (r + 1u) * sl->ys, job->row_span);
                    }
                    if (job->c_cached)
                        s1_bake_dcache_clean_nodsb(sl->c_va + p * sl->cs, job->row_span);
                }
                s1_bake_dsb();
            }
        }
    }
}

/* The optional reduction runs only while the worker owns the tile.
 * Its input and post-grain sums each fit in int32 even at 12000 x 2;
 * only the worker-private running total needs 64 bits. */
static int tile_sum(const uint8_t *y, unsigned w)
{
    unsigned i = 0, sum = 0;
#ifdef S1_BAKE_NEON
    uint32x4_t q = vdupq_n_u32(0);
    for (; i + 16 <= w; i += 16) q = vpadalq_u16(q, vpaddlq_u8(vld1q_u8(y + i)));
    uint32x2_t t = vadd_u32(vget_low_u32(q), vget_high_u32(q));
    sum = vget_lane_u32(vpadd_u32(t, t), 0);
#endif
    while (i < w) sum += y[i++];
    return sum;
}

static void measured_tile(const S1LutBakeJob *j, uint8_t *y0, uint8_t *y1, int8_t *c, unsigned w,
                          unsigned row, unsigned x, unsigned worker)
{
    int before = tile_sum(y0, w) + (y1 ? tile_sum(y1, w) : 0);
    (y1 ? bake_nv12 : bake_nv16)(j, y0, y1, c, w, row, x, worker);
    int after = tile_sum(y0, w) + (y1 ? tile_sum(y1, w) : 0);
    j->observation->parts[worker].delta += after - before;
}

/* The uninstrumented worker above has no diagnostic condition, even
 * between strips. Join before consuming any worker-private counters. */
static void measured_bake(void *ctx, uint32_t first, uint32_t end, uint32_t worker)
{
    S1LutBakeJob *j = ctx;
    s1_bake_strip_worker(ctx, first, end, worker);
    j->observation->parts[worker].strips += end - first;
}

static const S1DiagV1 *s_bake_diag;
static inline S1PhotoStripFn bake_worker(S1LutBakeJob *j, const S1PhotoPass *p)
{
    S1DiagPhoto *o = s1_diag_photo(s_bake_diag, p);
    if (!o) return s1_bake_strip_worker;
    o->have_strips = o->have_delta = 1;
    j->tile = measured_tile;
    j->observation = o;
    return measured_bake;
}

/* Static job descriptors serialized under Core s_lane_main.lock & s_lane_tiny.lock so
 * workers can never dereference a popped stack frame and Lane 0 / Lane 1 never contend. */
static S1LutBakeJob s_lut_bake_job;
static S1LutBakeJob s_lut_tiny_job;

static inline uint32_t s1_lut_bake_init_job(S1LutBakeJob *job, const S1PhotoPass *pass,
                                            uint8_t grid, uint8_t is_mono, uint8_t dither_mode,
                                            const uint8_t *y17, const uint32_t *lut4,
                                            S1BakeBounce *bounce) {
    job->slices      = pass->slices;
    job->slice_count = (pass->slice_count <= S1_PHOTO_MAX_SLICES) ? pass->slice_count : S1_PHOTO_MAX_SLICES;
    job->w           = pass->w;
    job->row_span    = pass->row_span;
    job->y_cached    = pass->y_cached;
    job->c_cached    = pass->c_cached;
    job->is_nv16     = pass->is_nv16;
    job->grid        = grid;
    job->is_mono     = is_mono;
    job->dither_mode = dither_mode;
    job->y17         = y17;
    job->lut4        = lut4;
    job->bounce      = bounce;
    job->grain       = 0;
    job->tile        = job->is_nv16 ? bake_nv16 : bake_nv12;
    job->bt =
        (job->grid == 17u)
            ? ((job->dither_mode == S1_LUT_DITHER_STRONG) ? S1_BAYER4_17_STRONG
               : (job->dither_mode == S1_LUT_DITHER_STD)  ? S1_BAYER4_17_STD
                                                          : S1_BAYER4_17_OFF)
            : ((job->dither_mode == S1_LUT_DITHER_STRONG) ? S1_BAYER4_33_STRONG
               : (job->dither_mode == S1_LUT_DITHER_STD)  ? S1_BAYER4_33_STD
                                                          : S1_BAYER4_33_OFF);

    uint32_t total_strips = 0u;
    for (uint32_t si = 0u; si < job->slice_count; ++si) {
        if (pass->is_nv16) {
            total_strips += (pass->slices[si].h + (S1_BAKE_STRIP_ROWS - 1u)) / S1_BAKE_STRIP_ROWS;
        } else {
            uint32_t pairs = pass->slices[si].h >> 1;
            uint32_t p_per = S1_BAKE_STRIP_ROWS >> 1;
            total_strips += (pairs + (p_per - 1u)) / p_per;
        }
        job->strip_end[si] = total_strips;
    }
    return total_strips;
}

static inline void s1_lut_bake_pass(S1SmpPool *smp, const S1SdkApi *api,
                                    S1PhotoPass *pass, uint8_t grid, uint8_t is_mono,
                                    uint8_t dither_mode,
                                    const uint8_t *y17, const uint32_t *lut4,
                                    S1BakeBounce bounce_3x[3]) {
    if (!pass || !lut4 || (grid != 17u && grid != 33u) || pass->slice_count == 0u)
        return;

    uint32_t total_strips = s1_lut_bake_init_job(&s_lut_bake_job, pass, grid, is_mono,
                                                 dither_mode, y17, lut4, bounce_3x);
    if (total_strips > 0u) {
        /* ONE single SMP launch & dormancy join across ALL slices (0 mid-frame barriers!) */
        s1_smp_pool_run(smp, api, total_strips, 1u, 4u, bake_worker(&s_lut_bake_job,pass), &s_lut_bake_job);
    }
    pass->modified        = 1u;
    pass->touched_partial = 0u;
}

/* Single-core lock-free-vs-CH0 thumbnail baker (Core s_lane_tiny): runs directly on CH1's
 * core with its own 1x bounce tile (zero s_smp, zero s_lut_bake_job, zero CH0 lock wait!). */
static inline void s1_lut_bake_pass_single(S1PhotoPass *pass, uint8_t grid, uint8_t is_mono,
                                           uint8_t dither_mode,
                                           const uint8_t *y17, const uint32_t *lut4,
                                           S1BakeBounce *bounce_1x) {
    if (!pass || !lut4 || (grid != 17u && grid != 33u) || pass->slice_count == 0u)
        return;

    uint32_t total_strips = s1_lut_bake_init_job(&s_lut_tiny_job, pass, grid, is_mono,
                                                 dither_mode, y17, lut4, bounce_1x);
    if (total_strips > 0u)
        bake_worker(&s_lut_tiny_job,pass)(&s_lut_tiny_job, 0u, total_strips, 0u);
    pass->modified        = 1u;
    pass->touched_partial = 0u;
}

#ifdef S1_HOST_TEST
static inline void s1_lut_bake_host_slice(uint8_t *y_base, int8_t *c_base,
                                          uint32_t w, uint32_t h,
                                          uint32_t ys, uint32_t cs,
                                          uint32_t phys_row0, uint32_t phys_step,
                                          uint8_t is_nv16, uint8_t grid, uint8_t is_mono,
                                          uint8_t dither_mode,
                                          const uint8_t *y17, const uint32_t *lut4) {
    const int16_t (*bt)[4] =
        (grid == 17u)
            ? ((dither_mode == S1_LUT_DITHER_STRONG) ? S1_BAYER4_17_STRONG
               : (dither_mode == S1_LUT_DITHER_STD)  ? S1_BAYER4_17_STD
                                                     : S1_BAYER4_17_OFF)
            : ((dither_mode == S1_LUT_DITHER_STRONG) ? S1_BAYER4_33_STRONG
               : (dither_mode == S1_LUT_DITHER_STD)  ? S1_BAYER4_33_STD
                                                     : S1_BAYER4_33_OFF);
    if (is_nv16) {
        for (uint32_t r = 0u; r < h; ++r) {
            uint32_t ph = (phys_row0 + r * phys_step) & 3u;
            s1_bake_row_nv16(y_base + r * ys, c_base + r * cs, w, grid, is_mono,
                             y17, lut4, bt[ph], bt[ph], 1, dither_mode == S1_LUT_DITHER_OFF);
        }
    } else {
        uint32_t pairs = h >> 1;
        for (uint32_t p = 0u; p < pairs; ++p) {
            uint32_t r = p << 1;
            uint32_t pr = phys_row0 + r * phys_step;
            uint32_t c_ph = (pr >> 1) & 3u;
            s1_bake_pair_nv12(y_base + r * ys, y_base + (r + 1u) * ys,
                              c_base + p * cs, w, grid, is_mono,
                              y17, lut4, bt[pr & 3u], bt[(pr + 1u) & 3u], bt[c_ph], 1,
                              dither_mode == S1_LUT_DITHER_OFF);
        }
    }
}
#endif

#endif /* S1_LUT_BAKE_H */
