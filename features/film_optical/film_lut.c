/* Direct-YCbCr tetrahedra. Nodes are packed Y | U<<8 | V<<16; UV samples
 * are signed in camera RAM and biased in the cube. Rounding happens only
 * after chroma has been accumulated over a full 2x1 / 2x2 footprint.
 * At 65³, byte 3 adds Q2 Y, Q3 U and Q3 V subcode remainders. */
#include "film_internal.h"
#if defined(__ARM_NEON) && !defined(FO_SCALAR)
#include <arm_neon.h>
#define FO_NEON 1
#endif

typedef struct { unsigned weight, stride; } Axis;
typedef struct { unsigned y, u, v; } Color;

static unsigned reciprocal(unsigned sh)
{
    /* round(256 * remainder / shortened_span), exactly for all remainders */
    return sh == 4 ? 4369 : sh == 3 ? 9362 : 21845;
}

static Axis axis(unsigned x, unsigned sh, unsigned stride)
{
    unsigned mask = (1u << sh) - 1, r = x & mask;
    unsigned w = x >= 255 - mask ? (r * reciprocal(sh) + 128) >> 8 : r << (8-sh);
    return (Axis){w, stride};
}

static void order(Axis *x, Axis *y)
{
    if (x->weight < y->weight) {
        Axis t = *x;
        *x = *y;
        *y = t;
    }
}

static Color tetra(const uint32_t *lut, unsigned n, unsigned y, unsigned u, unsigned v)
{
    unsigned sh = fo_shift(n);
    Axis a = axis(y, sh, 1), b = axis(u, sh, n), c = axis(v, sh, n*n);
    unsigned base = (y >> sh) + n*((u >> sh) + n*(v >> sh));
    order(&a, &b);
    order(&b, &c);
    order(&a, &b);
    uint32_t p = lut[base], q = lut[base + a.stride];
    uint32_t r = lut[base + a.stride + b.stride], s = lut[base + 1 + n + n*n];
    unsigned w = 256 - a.weight, x = a.weight - b.weight;
    unsigned z = b.weight - c.weight, t = c.weight;
    /* Y and V occupy separate 16-bit lanes: 255*256 fits without carry. */
    const uint32_t mask = 0x00ff00ffu;
    uint32_t yv = (p & mask)*w + (q & mask)*x + (r & mask)*z + (s & mask)*t;
    unsigned cb = ((p >> 8) & 255)*w + ((q >> 8) & 255)*x +
                  ((r >> 8) & 255)*z + ((s >> 8) & 255)*t;
    Color result = {yv & 65535, cb, yv >> 16};
    if (n == 65) {
        unsigned fy = (p>>24 & 3)*w + (q>>24 & 3)*x + (r>>24 & 3)*z + (s>>24 & 3)*t;
        unsigned fu = (p>>26 & 7)*w + (q>>26 & 7)*x + (r>>26 & 7)*z + (s>>26 & 7)*t;
        unsigned fv = (p>>29)*w + (q>>29)*x + (r>>29)*z + (s>>29)*t;
        result.y += fy >> 2;
        result.u += fu >> 3;
        result.v += fv >> 3;
    }
    return result;
}

uint32_t fo_sample(const uint32_t *nodes, unsigned edge, uint8_t y, uint8_t cb, uint8_t cr)
{
    if (!nodes || !fo_edge(edge)) return 0;
    Color c = tetra(nodes, edge, y, cb, cr);
    return ((c.y + 128) >> 8) | (((c.u + 128) >> 8) << 8) | (((c.v + 128) >> 8) << 16);
}

static __attribute__((noinline)) void scalar_pair(const FoPass *p, uint8_t *y,
                                                  uint8_t *uv, unsigned rows)
{
    unsigned u = uv[0] ^ 128, v = uv[1] ^ 128;
    unsigned cb = 0, cr = 0;
    for (unsigned r = 0; r < rows; ++r) {
        uint8_t *line = y + p->frame->y.stride * r;
        for (unsigned i = 0; i < 2; ++i) {
            Color q = tetra(p->nodes, p->edge, line[i], u, v);
            line[i] = (uint8_t)((q.y + 128) >> 8);
            cb += q.u;
            cr += q.v;
        }
    }
    uv[0] = (uint8_t)(((cb + 256*rows) >> (8+rows)) ^ 128);
    uv[1] = (uint8_t)(((cr + 256*rows) >> (8+rows)) ^ 128);
}

#ifdef FO_NEON
typedef struct { uint16x8_t weight, stride; } Axis8;

static inline Axis8 axis8(uint16x8_t x, unsigned sh, unsigned stride)
{
    unsigned mask = (1u << sh) - 1;
    uint16x8_t r = vandq_u16(x, vdupq_n_u16(mask));
    uint16x8_t last = vcgeq_u16(x, vdupq_n_u16(255-mask));
    uint16x8_t upper = vrshrq_n_u16(vmulq_n_u16(r, reciprocal(sh)), 8);
    uint16x8_t w = vbslq_u16(last, upper, vshlq_u16(r, vdupq_n_s16(8-sh)));
    return (Axis8){w, vdupq_n_u16(stride)};
}

static inline void order8(Axis8 *a, Axis8 *b)
{
    uint16x8_t swap = vcltq_u16(a->weight, b->weight);
    uint16x8_t first = vbslq_u16(swap, b->stride, a->stride);
    b->stride = vbslq_u16(swap, a->stride, b->stride);
    a->stride = first;
    uint16x8_t larger = vmaxq_u16(a->weight, b->weight);
    b->weight = vminq_u16(a->weight, b->weight);
    a->weight = larger;
}

/* ARMv7 has no vector gather. Transfer indices in pairs, issue four
 * independent word loads and split their channels together. Indices
 * stay 32-bit through the 65-cube path. Only the local array is written. */
static inline __attribute__((always_inline)) uint8x8x4_t gather8(const uint32_t *nodes, uint32x4_t lo,
                                                                 uint32x4_t hi)
{
    uint32_t samples[8] __attribute__((aligned(8)));
#if defined(__thumb2__) && defined(__ARMEL__)
#pragma GCC unroll 2
    for (unsigned i = 0; i < 2; ++i) {
        uint32x4_t cell = i ? hi : lo;
        unsigned a, b, c, d;
        __asm__ volatile("vmov %0,%1,%e4\n\t"
                         "vmov %2,%3,%f4\n\t"
                         "ldr %0,[%5,%0,lsl #2]\n\t"
                         "ldr %1,[%5,%1,lsl #2]\n\t"
                         "ldr %2,[%5,%2,lsl #2]\n\t"
                         "ldr %3,[%5,%3,lsl #2]\n\t"
                         "strd %0,%1,[%6]\n\t"
                         "strd %2,%3,[%6,#8]"
                         : "=&r"(a), "=&r"(b), "=&r"(c), "=&r"(d)
                         : "w"(cell), "r"(nodes), "r"(samples + 4 * i)
                         : "memory");
    }
#else
    vst1q_u32(samples, lo);
    vst1q_u32(samples + 4, hi);
    for (unsigned i = 0; i < 8; ++i)
        samples[i] = nodes[samples[i]];
#endif
    return vld4_u8((const uint8_t *)samples);
}

static inline __attribute__((always_inline)) void accumulate(
    uint16x8x3_t *out, uint16x8x3_t *extra, uint16x8_t w, const uint32_t *nodes, int subcodes,
    uint32x4_t lo, uint32x4_t hi)
{
    uint8x8x4_t z = gather8(nodes, lo, hi);
    out->val[0] = vmlaq_u16(out->val[0], vmovl_u8(z.val[0]), w);
    out->val[1] = vmlaq_u16(out->val[1], vmovl_u8(z.val[1]), w);
    out->val[2] = vmlaq_u16(out->val[2], vmovl_u8(z.val[2]), w);
    if (subcodes) {
        uint8x8_t low = vand_u8(z.val[3], vdup_n_u8(3));
        uint8x8_t mid = vand_u8(vshr_n_u8(z.val[3], 2), vdup_n_u8(7));
        extra->val[0] = vmlaq_u16(extra->val[0], vmovl_u8(low), w);
        extra->val[1] = vmlaq_u16(extra->val[1], vmovl_u8(mid), w);
        extra->val[2] = vmlaq_u16(extra->val[2], vmovl_u8(vshr_n_u8(z.val[3], 5)), w);
    }
}

/* Reuse the regular path's gather even for the short endpoint interval.
 * Only strides and weights fit in 16 bits. Keep all four 65^3 node
 * addresses wide and avoid spilling separate index and offset arrays. */
static inline __attribute__((always_inline)) uint16x8x3_t interpolate8(
    const uint32_t *nodes, int subcodes, uint8x8_t yy, Axis8 b, Axis8 c, unsigned sh, unsigned diag,
    uint32x4_t uv_lo, uint32x4_t uv_hi)
{
    uint16x8_t y = vmovl_u8(yy);
    uint16x8_t cells = vshlq_u16(y, vdupq_n_s16(-(int)sh));
    Axis8 a = axis8(y, sh, 1);
    order8(&a, &b);
    order8(&b, &c);
    order8(&a, &b);
    uint32x4_t lo = vaddw_u16(uv_lo, vget_low_u16(cells));
    uint32x4_t hi = vaddw_u16(uv_hi, vget_high_u16(cells));
    uint16x8_t second = vaddq_u16(a.stride, b.stride);
    uint16x8x3_t out = {{vdupq_n_u16(0), vdupq_n_u16(0), vdupq_n_u16(0)}};
    uint16x8x3_t extra = out;
    accumulate(&out, &extra, vsubq_u16(vdupq_n_u16(256), a.weight), nodes, subcodes, lo, hi);
    accumulate(&out, &extra, vsubq_u16(a.weight, b.weight), nodes, subcodes,
               vaddw_u16(lo, vget_low_u16(a.stride)), vaddw_u16(hi, vget_high_u16(a.stride)));
    accumulate(&out, &extra, vsubq_u16(b.weight, c.weight), nodes, subcodes,
               vaddw_u16(lo, vget_low_u16(second)), vaddw_u16(hi, vget_high_u16(second)));
    accumulate(&out, &extra, c.weight, nodes, subcodes,
               vaddq_u32(lo, vdupq_n_u32(diag)), vaddq_u32(hi, vdupq_n_u32(diag)));
    if (subcodes) {
        out.val[0] = vsraq_n_u16(out.val[0], extra.val[0], 2);
        out.val[1] = vsraq_n_u16(out.val[1], extra.val[1], 3);
        out.val[2] = vsraq_n_u16(out.val[2], extra.val[2], 3);
    }
    return out;
}

static inline uint8x8_t chroma8(uint32x4_t lo, uint32x4_t hi, int32x4_t shift)
{
    /* A shared -9/-10 shift rounds the original wide chroma sum once. */
    uint16x8_t code = vcombine_u16(vmovn_u32(vrshlq_u32(lo, shift)), vmovn_u32(vrshlq_u32(hi, shift)));
    return veor_u8(vmovn_u16(code), vdup_n_u8(128));
}

#if defined(__thumb2__) && defined(__ARMEL__)
#define FO_REGULAR_NEON 1
/* Private fallback ABI: keep the three input vectors in NEON registers
 * across the tail call. The plugin and public entry points use softfp. */
#define FO_TILE_ABI __attribute__((pcs("aapcs-vfp")))
static FO_TILE_ABI __attribute__((noinline)) void neon16(
    const FoPass *p, uint8_t *y, uint8_t *uv, uint8_t *line1,
    uint8x16_t raw, uint8x16_t y0, uint8x16_t y1)
{
    unsigned rows = 1 + (line1 != y);
#else
static __attribute__((noinline)) void neon16(const FoPass *p, uint8_t *y, uint8_t *uv,
                                             unsigned rows)
{
    uint8x8x2_t input = vld2_u8(uv);
#endif
    unsigned n = p->edge, sh = fo_shift(n), square = n*n;
    int subcodes = n == 65;
    const uint32_t *nodes = p->nodes;
    unsigned diag = 1 + n + square;
#ifdef FO_REGULAR_NEON
    uint16x8_t u = vmovl_u8(vget_low_u8(raw)), v = vmovl_u8(vget_high_u8(raw));
#else
    uint8x8_t bias = vdup_n_u8(128);
    uint16x8_t u = vmovl_u8(veor_u8(input.val[0], bias));
    uint16x8_t v = vmovl_u8(veor_u8(input.val[1], bias));
#endif
    /* Both Y parities and both NV12 rows share these chroma coordinates.
     * Keep the original per-luma axis ordering and 32-bit node origins. */
    int16x8_t shift = vdupq_n_s16(-(int)sh);
    uint16x8_t ui = vmulq_n_u16(vshlq_u16(u, shift), n);
    uint16x8_t vi = vshlq_u16(v, shift);
    uint32x4_t uv_lo = vmlal_n_u16(vmovl_u16(vget_low_u16(ui)), vget_low_u16(vi), square);
    uint32x4_t uv_hi = vmlal_n_u16(vmovl_u16(vget_high_u16(ui)), vget_high_u16(vi), square);
    Axis8 b = axis8(u, sh, n), c = axis8(v, sh, square);
    uint32x4_t ul = vdupq_n_u32(0), uh = ul, vl = ul, vh = ul;
#ifdef FO_REGULAR_NEON
    uint8_t *line = y;
    for (;;) {
        uint8x8x2_t luma = {{vget_low_u8(y0), vget_high_u8(y0)}};
#else
    for (unsigned r = 0; r < rows; ++r) {
        uint8_t *line = y + p->frame->y.stride * r;
        uint8x8x2_t luma = vld2_u8(line);
#endif
        for (unsigned i = 0; i < 2; ++i) {
            uint16x8x3_t z = interpolate8(nodes, subcodes, luma.val[i], b, c, sh, diag, uv_lo, uv_hi);
            luma.val[i] = vrshrn_n_u16(z.val[0], 8);
            ul = vaddw_u16(ul, vget_low_u16(z.val[1]));
            uh = vaddw_u16(uh, vget_high_u16(z.val[1]));
            vl = vaddw_u16(vl, vget_low_u16(z.val[2]));
            vh = vaddw_u16(vh, vget_high_u16(z.val[2]));
        }
        vst2_u8(line, luma);
#ifdef FO_REGULAR_NEON
        if (line == line1) break;
        y0 = y1;
        line = line1;
#endif
    }
    int32x4_t back = vdupq_n_s32(-8-(int)rows);
    uint8x8x2_t result = {{chroma8(ul, uh, back), chroma8(vl, vh, back)}};
    vst2_u8(uv, result);
}

#ifdef FO_REGULAR_NEON
/* For a regular 65-cube interval the fractional weights are quarters.
 * For k=0..3, each axis samples floor((code+k)/4). The four corners
 * visited this way occur with exactly the tetrahedral multiplicities,
 * including ties. The endpoint 255 represents grid point 64. Codes
 * 253 and 254 retain the general Q8 calculation for the short interval. */
static inline uint16x8_t grid65_code(uint8x8_t x)
{
    uint16x8_t y = vmovl_u8(x);
    return vsubq_u16(y, vceqq_u16(y, vdupq_n_u16(255)));
}

static inline uint8x8x4_t gather65(const uint32_t *nodes, uint16x8_t uv, uint16x8_t y)
{
    uint32x4_t lo = vmlal_u16(vmovl_u16(vget_low_u16(y)), vget_low_u16(uv), vdup_n_u16(65));
    uint32x4_t hi = vmlal_u16(vmovl_u16(vget_high_u16(y)), vget_high_u16(uv), vdup_n_u16(65));
    return gather8(nodes, lo, hi);
}

static inline __attribute__((always_inline)) uint16x8x3_t quarter8(const uint32_t *nodes,
                                                                   const uint16x8_t *uv, uint8x8_t luma)
{
    uint16x8_t y = grid65_code(luma);
    uint16x8x3_t sum = {{vdupq_n_u16(0), vdupq_n_u16(0), vdupq_n_u16(0)}};
    uint8x8x3_t sub = {{vdup_n_u8(0), vdup_n_u8(0), vdup_n_u8(0)}};
    for (unsigned i = 0; i < 4; ++i) {
        uint8x8x4_t z = gather65(nodes, uv[i], vshrq_n_u16(y, 2));
        sum.val[0] = vaddw_u8(sum.val[0], z.val[0]);
        sum.val[1] = vaddw_u8(sum.val[1], z.val[1]);
        sum.val[2] = vaddw_u8(sum.val[2], z.val[2]);
        sub.val[0] = vadd_u8(sub.val[0], vand_u8(z.val[3], vdup_n_u8(3)));
        sub.val[1] = vadd_u8(sub.val[1], vand_u8(vshr_n_u8(z.val[3], 2), vdup_n_u8(7)));
        sub.val[2] = vadd_u8(sub.val[2], vshr_n_u8(z.val[3], 5));
        y = vaddq_u16(y, vdupq_n_u16(1));
    }
    /* Four samples plus the original low bits: Y in Q4 and UV in Q5.
     * Even four chroma footprints fit in 16 bits (4*4*255*8). */
    sum.val[0] = vaddw_u8(vshlq_n_u16(sum.val[0], 2), sub.val[0]);
    sum.val[1] = vaddw_u8(vshlq_n_u16(sum.val[1], 3), sub.val[1]);
    sum.val[2] = vaddw_u8(vshlq_n_u16(sum.val[2], 3), sub.val[2]);
    return sum;
}

/* Deinterleave the already-loaded bytes in place: even/odd luma
 * (or U/V) become the low/high halves of one Q register. */
static inline uint8x16_t split16(uint8x16_t x)
{
    __asm__("vuzp.8 %e0,%f0" : "+w"(x));
    return x;
}

/* The last interval is one code shorter. Only its *interior*
 * codes wrap below mask-1 on adding mask to an unsigned byte. */
static inline unsigned has_short(uint8x16_t lo, unsigned mask)
{
    uint8x8_t min_code = vmin_u8(vget_low_u8(lo), vget_high_u8(lo));
    uint8x8_t match = vclt_u8(min_code, vdup_n_u8(mask - 1));
    /* Transfer the comparison without a vector store/load via the stack. */
    unsigned a, b;
    __asm__("vmov %0,%1,%P2" : "=r"(a), "=r"(b) : "w"(match));
    return a | b;
}

/* delta is the NV12 second-row offset, or zero for NV16. Test each
 * input vector before splitting it, then use the same data on either
 * interpolation path. UV codes have already been biased by 128. */
static __attribute__((noinline)) void quarter16(const FoPass *p, uint8_t *y, uint8_t *uv, unsigned delta)
{
    uint8x16_t raw = veorq_u8(vld1q_u8(uv), vdupq_n_u8(128));
    uint8x16_t y0 = vld1q_u8(y), y1 = vdupq_n_u8(0);
    uint8_t *line1 = y + delta;
    uint8x16_t add = vdupq_n_u8(3);
    uint8x16_t lo = vminq_u8(vaddq_u8(raw, add), vaddq_u8(y0, add));
    if (delta) {
        uint8x16_t next = vld1q_u8(line1);
        lo = vminq_u8(lo, vaddq_u8(next, add));
        y1 = split16(next);
    }
    raw = split16(raw);
    y0 = split16(y0);
    if (has_short(lo, 3)) {
        neon16(p, y, uv, line1, raw, y0, y1);
        return;
    }
    uint16x8_t uv4[4], cu = grid65_code(vget_low_u8(raw)), cv = grid65_code(vget_high_u8(raw));
#pragma GCC unroll 4
    for (unsigned i = 0; i < 4; ++i) {
        uv4[i] = vmlaq_u16(vshrq_n_u16(cu, 2), vshrq_n_u16(cv, 2), vdupq_n_u16(65));
        cu = vaddq_u16(cu, vdupq_n_u16(1));
        cv = vaddq_u16(cv, vdupq_n_u16(1));
    }
    uint16x8_t u = vdupq_n_u16(0), v = u;
    uint8_t *line = y;
    for (;;) {
        uint8x8x2_t luma = {{vget_low_u8(y0), vget_high_u8(y0)}};
        for (unsigned i = 0; i < 2; ++i) {
            uint16x8x3_t z = quarter8(p->nodes, uv4, luma.val[i]);
            luma.val[i] = vrshrn_n_u16(z.val[0], 4);
            u = vaddq_u16(u, z.val[1]);
            v = vaddq_u16(v, z.val[2]);
        }
        vst2_u8(line, luma);
        if (line == line1) break;
        line = line1;
        y0 = y1;
    }
    int16x8_t shift = vdupq_n_s16(-6 - (delta != 0));
    uint8x8x2_t result = {{veor_u8(vmovn_u16(vrshlq_u16(u, shift)), vdup_n_u8(128)),
                           veor_u8(vmovn_u16(vrshlq_u16(v, shift)), vdup_n_u8(128))}};
    vst2_u8(uv, result);
}

/* For 17/33, ordinary weights sum to 16/8. Use the unscaled
 * differences directly with widening byte products. At code 255 keep
 * the origin one cell below the endpoint and give it full weight. */
static inline uint16x8_t weight_regular(uint16x8_t x, uint16x8_t mask)
{
    return vsubq_u16(vandq_u16(x, mask), vceqq_u16(x, vdupq_n_u16(255)));
}

static inline uint8x8x4_t gather_small(const uint32_t *nodes, uint16x8_t indices)
{
    return gather8(nodes, vmovl_u16(vget_low_u16(indices)), vmovl_u16(vget_high_u16(indices)));
}

static inline void blend_regular(uint16x8x3_t *sum, uint16x8_t w, uint8x8x4_t z)
{
    uint8x8_t w8 = vmovn_u16(w);
    sum->val[0] = vmlal_u8(sum->val[0], z.val[0], w8);
    sum->val[1] = vmlal_u8(sum->val[1], z.val[1], w8);
    sum->val[2] = vmlal_u8(sum->val[2], z.val[2], w8);
}

static __attribute__((noinline)) void small16(const FoPass *p, uint8_t *y, uint8_t *uv, unsigned delta)
{
    unsigned n = p->edge;
    unsigned sh = n == 17 ? 4 : 3, square = n * n;
    uint8x16_t raw = veorq_u8(vld1q_u8(uv), vdupq_n_u8(128));
    uint8x16_t y0 = vld1q_u8(y), y1 = vdupq_n_u8(0);
    uint8_t *line1 = y + delta;
    unsigned last_mask = (1u << sh) - 1;
    uint8x16_t add = vdupq_n_u8(last_mask);
    uint8x16_t lo = vminq_u8(vaddq_u8(raw, add), vaddq_u8(y0, add));
    if (delta) {
        uint8x16_t next = vld1q_u8(line1);
        lo = vminq_u8(lo, vaddq_u8(next, add));
        y1 = split16(next);
    }
    raw = split16(raw);
    y0 = split16(y0);
    if (has_short(lo, last_mask)) {
        neon16(p, y, uv, line1, raw, y0, y1);
        return;
    }
    uint16x8_t u = vmovl_u8(vget_low_u8(raw)), v = vmovl_u8(vget_high_u8(raw));
    uint16x8_t mask = vdupq_n_u16((1u << sh) - 1);
    int16x8_t shr = vdupq_n_s16(-(int)sh);
    uint16x8_t off =
        vmlaq_u16(vmulq_u16(vshlq_u16(u, shr), vdupq_n_u16(n)), vshlq_u16(v, shr), vdupq_n_u16(square));
    Axis8 high = {weight_regular(u, mask), vdupq_n_u16(n)},
          low = {weight_regular(v, mask), vdupq_n_u16(square)};
    order8(&high, &low);
    uint16x8_t cb = vdupq_n_u16(0), cr = cb;
    const uint32_t *nodes = p->nodes;
    uint8_t *line = y;
    for (;;) {
        uint8x8x2_t luma = {{vget_low_u8(y0), vget_high_u8(y0)}};
        for (unsigned i = 0; i < 2; ++i) {
            uint16x8_t yy = vmovl_u8(luma.val[i]);
            Axis8 a = {weight_regular(yy, mask), vdupq_n_u16(1)}, b = high, c = low;
            order8(&a, &b);
            order8(&b, &c);
            uint16x8_t origin = vaddq_u16(off, vshlq_u16(yy, shr));
            uint16x8x3_t sum = {{vdupq_n_u16(0), vdupq_n_u16(0), vdupq_n_u16(0)}};
            blend_regular(&sum, vsubq_u16(vdupq_n_u16(1u << sh), a.weight), gather_small(nodes, origin));
            uint16x8_t q = vaddq_u16(origin, a.stride);
            blend_regular(&sum, vsubq_u16(a.weight, b.weight), gather_small(nodes, q));
            blend_regular(&sum, vsubq_u16(b.weight, c.weight), gather_small(nodes, vaddq_u16(q, b.stride)));
            blend_regular(&sum, c.weight,
                          gather_small(nodes, vaddq_u16(origin, vdupq_n_u16(1 + n + square))));
            luma.val[i] = vmovn_u16(vrshlq_u16(sum.val[0], shr));
            cb = vaddq_u16(cb, sum.val[1]);
            cr = vaddq_u16(cr, sum.val[2]);
        }
        vst2_u8(line, luma);
        if (line == line1) break;
        line = line1;
        y0 = y1;
    }
    shr = vdupq_n_s16(-(int)(sh + 1 + (delta != 0)));
    uint8x8x2_t out = {{veor_u8(vmovn_u16(vrshlq_u16(cb, shr)), vdup_n_u8(128)),
                        veor_u8(vmovn_u16(vrshlq_u16(cr, shr)), vdup_n_u8(128))}};
    vst2_u8(uv, out);
}
#endif
#endif

void fo_maintain(const FoFrame *f, unsigned start, unsigned rows, FoCacheEvent op,
                 unsigned y_only)
{
    if (!f->y.cached && (y_only || !f->uv.cached)) return;
    for (unsigned i = 0; i < (y_only ? 1u : 2u); ++i) {
        const FoPlane *p = i ? &f->uv : &f->y;
        if (!p->cached) continue;
        unsigned div = i ? fo_rows(f) : 1;
        unsigned first = start / div, end = (start + rows) / div;
        for (unsigned r = first; r < end; ++r) {
            uintptr_t addr = (uintptr_t)fo_row(p, r);
#if defined(__arm__) && !defined(FO_USER_MODE)
            for (unsigned x = 0; x < f->width; x += FO_LINE) {
                uintptr_t line = addr + x;
                if (op == FO_CLEAN_INV)
                    __asm__ volatile("mcr p15, 0, %0, c7, c14, 1" :: "r"(line) : "memory");
                else
                    __asm__ volatile("mcr p15, 0, %0, c7, c10, 1" :: "r"(line) : "memory");
            }
#endif
            if (f->trace) f->trace(f->trace_ctx, op, addr, fo_align(f->width));
        }
    }
#if defined(__arm__)
    __asm__ volatile("dsb sy" ::: "memory");
#endif
    if (f->trace) f->trace(f->trace_ctx, FO_DSB, 0, 0);
}

FO_SMALL static size_t extent(const FoPlane *p, unsigned rows, unsigned width)
{
    if (!p->data || p->cached > 1) return 0;
    if (p->cached) {
        if (((uintptr_t)p->data | p->stride) & (FO_LINE-1)) return 0;
        width = fo_align(width);
    }
    uint64_t bytes = (uint64_t)(rows-1)*p->stride + width;
    if (p->stride < width || bytes > p->bytes || bytes > UINTPTR_MAX - (uintptr_t)p->data)
        return 0;
    return (size_t)bytes;
}

FO_SMALL int fo_frame_valid(const FoFrame *f)
{
    if (!f || !f->width || f->width > FO_MAX_DIM || (f->width & 1) ||
        !f->height || f->height > FO_MAX_DIM || !f->row_step ||
        (uint64_t)(f->height-1)*f->row_step + f->row0 >= FO_MAX_DIM ||
        (unsigned)f->format > FO_NV12 ||
        (f->format == FO_NV12 && (((f->row0 | f->height) & 1) || f->row_step != 1)))
        return 0;
    size_t yn = extent(&f->y, f->height, f->width);
    size_t cn = extent(&f->uv, f->height / fo_rows(f), f->width);
    if (!yn || !cn || fo_overlap(f, sizeof *f, f->y.data, yn) ||
        fo_overlap(f, sizeof *f, f->uv.data, cn)) return 0;
    if (!fo_overlap(f->y.data, yn, f->uv.data, cn)) return 1;
    /* Equal-stride interleaving is safe iff active rows do not overlap,
     * including a phase wrapping across the pitch boundary. */
    if (f->y.stride != f->uv.stride || f->y.cached != f->uv.cached) return 0;
    uintptr_t y = (uintptr_t)f->y.data, c = (uintptr_t)f->uv.data;
    unsigned phase = (unsigned)((y > c ? y-c : c-y) % f->y.stride);
    unsigned w = f->y.cached ? fo_align(f->width) : f->width;
    return phase >= w && phase <= f->y.stride - w;
}

FO_SMALL int fo_frame_overlaps(const FoFrame *f, const void *p, size_t n)
{
    return fo_overlap(p, n, f, sizeof *f) ||
           fo_overlap(p, n, f->y.data, extent(&f->y, f->height, f->width)) ||
           fo_overlap(p, n, f->uv.data, extent(&f->uv, f->height / fo_rows(f), f->width));
}

FO_SMALL FoResult fo_lut_plan(FoPass *p, const FoFrame *f, const uint32_t *nodes,
                     unsigned edge, size_t bytes)
{
    if (!p || !nodes || ((uintptr_t)nodes & 3) || !fo_edge(edge) || !fo_frame_valid(f) ||
        bytes < FO_LUT_BYTES(edge) || (uintptr_t)nodes > UINTPTR_MAX - FO_LUT_BYTES(edge) ||
        fo_frame_overlaps(f, p, sizeof *p) || fo_frame_overlaps(f, nodes, FO_LUT_BYTES(edge)) ||
        fo_overlap(p, sizeof *p, nodes, FO_LUT_BYTES(edge))) return FO_INVALID;
    p->frame = f;
    p->nodes = nodes;
    p->edge = edge;
    p->first = 0;
    p->count = (f->height + FO_STRIP_ROWS-1) / FO_STRIP_ROWS;
    return FO_OK;
}

static void lut_rows(const FoPass *p, unsigned first, unsigned last)
{
    const FoFrame *f = p->frame;
    unsigned rows = fo_rows(f);
#ifdef FO_NEON
    unsigned full = f->width & ~15u;
#endif
#ifdef FO_REGULAR_NEON
    unsigned delta = rows == 2 ? f->y.stride : 0;
#endif
    for (unsigned r = first; r < last; r += rows) {
        uint8_t *y = fo_row(&f->y, r), *uv = fo_row(&f->uv, r / rows);
        unsigned x = 0;
#ifdef FO_REGULAR_NEON
        if (p->edge == 65) {
            for (; x < full; x += 16) quarter16(p, y+x, uv+x, delta);
        } else {
            for (; x < full; x += 16) small16(p, y+x, uv+x, delta);
        }
#elif defined(FO_NEON)
        for (; x < full; x += 16) neon16(p, y+x, uv+x, rows);
#endif
        for (; x < f->width; x += 2) scalar_pair(p, y+x, uv+x, rows);
    }
}

void fo_lut_band(const FoPass *p, unsigned first, unsigned last)
{
    if (!p || !p->nodes || !p->frame || first >= last || last > p->frame->height ||
        ((first | last) & (fo_rows(p->frame)-1))) return;
    fo_maintain(p->frame, first, last-first, FO_CLEAN_INV, 0);
    lut_rows(p, first, last);
    fo_maintain(p->frame, first, last-first, FO_CLEAN, 0);
}

void fo_strip_worker(void *job, uint32_t begin, uint32_t end, uint32_t worker)
{
    const FoPass *p = job;
    (void)worker;
    if (!p || p->first > p->count || end > p->count - p->first) return;
    const FoFrame *f = p->frame;
    for (unsigned i = begin; i < end; ++i) {
        unsigned first = (p->first + i)*FO_STRIP_ROWS;
        unsigned last = fo_min(first + FO_STRIP_ROWS, f->height);
        fo_maintain(f, first, last-first, FO_CLEAN_INV, 0);
        if (p->nodes) lut_rows(p, first, last);
        else fo_grain_rows(p, first, last);
        fo_maintain(f, first, last-first, FO_CLEAN, 0);
    }
}
