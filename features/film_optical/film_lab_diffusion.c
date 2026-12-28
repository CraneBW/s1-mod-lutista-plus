/* Optical Lab only. Three separable, linear-light Gaussian PSFs. Store
 * reduced highlight energy, not an RGB frame. Never read a composited row
 * as a source: capture the complete forward apron before dispatch. */
#include "film_internal.h"
#if defined(__ARM_NEON) && !defined(FO_SCALAR)
#include <arm_neon.h>
#if defined(__ARM_FEATURE_DSP)
#include <arm_acle.h>
#define LAB_PACKED_CUBIC 1
#endif
#endif

FO_SMALL FoLabDiffusion fo_lab_diffusion_preset(const FoPack *pack, FoRadius level)
{
    if (!fo_pack_count(pack) || (unsigned)level > FO_STRONG) {
        /* The standalone, freestanding ARM object must not depend on libc. */
        FoLabDiffusion empty;
        fo_zero(&empty, sizeof empty);
        return empty;
    }
    const uint8_t *v = pack->image->common.lab[level];
    return (FoLabDiffusion){level, v[0], v[1], v[2], v[3], 0, pack};
}

FO_SMALL int fo_lab_diffusion_valid(FoLabDiffusion d)
{
    return fo_pack_count(d.pack) && (unsigned)d.radius <= FO_STRONG && d.threshold <= 255 && d.halation <= 255 &&
           d.bloom <= 255 && d.knee <= 3 && d.compact <= 1;
}

static unsigned ceil_shift(unsigned n, unsigned shift)
{
    return (n + (1u << shift) - 1) >> shift;
}

static unsigned grid_shift(unsigned short_side, unsigned compact)
{
    unsigned shift = 0;
    while (short_side > (640u << shift)) ++shift;
    return shift + compact;
}

FO_SMALL static unsigned sigma_q8(unsigned short_side, FoLabDiffusion d, unsigned k, unsigned shift)
{
    unsigned s = (short_side * d.pack->image->common.sigma[d.radius-1][k] * 256 + (5000u << shift)) / (10000u << shift);
    unsigned floor = 192 + k*128; /* keep small test images numerically resolved */
    return s < floor ? floor : s;
}

static unsigned span(unsigned sd)
{
    return (3*sd + 255) >> 8; /* ceil(3 sigma), at most 62 */
}

FO_SMALL size_t fo_lab_halo_bytes(const FoFrame *f, FoLabDiffusion d, unsigned lanes)
{
    if (!fo_frame_valid(f) || f->row_step != 1 || !fo_lab_diffusion_valid(d) ||
        !lanes || lanes > FO_WORKERS || !d.radius || (!d.halation && !d.bloom)) return 0;
    unsigned side = fo_min(f->width, f->height);
    unsigned sh = grid_shift(side, d.compact);
    unsigned w = ceil_shift(f->width, sh);
    unsigned r = span(sigma_q8(side, d, 2, sh));
    unsigned out = ceil_shift(FO_STRIP_ROWS*lanes, sh) + 4;
    /* 32-bit accumulator, 16-bit energy, three 16-bit PSF planes, independent
     * worker rows with a two-cell replicated border for cubic interpolation. */
    return 4*w + 2*w*(2*r+1 + 3*out) + 2*(w+4)*3*fo_rows(f)*lanes;
}

FO_SMALL static void kernel(FoLabHalo *h, unsigned k, unsigned sd)
{
    uint16_t *a = h->weight[k];
    unsigned r = span(sd), total = 16384;
    h->radius[k] = (uint16_t)r;
    for (unsigned i = 1; i <= r; ++i) {
        unsigned index = fo_min((i*16384 + sd/2) / sd, 192);
        a[i] = h->settings.pack->image->common.gaussian[index];
        total += 2*a[i];
    }
    unsigned sides = 0;
    for (unsigned i = 1; i <= r; ++i) {
        a[i] = (uint16_t)((a[i]*16384u + total/2) / total);
        sides += 2*a[i];
    }
    a[0] = (uint16_t)(16384 - sides); /* exactly unit DC */
}

FO_SMALL FoResult fo_lab_halo_init(FoLabHalo *h, const FoFrame *f, FoLabDiffusion d,
                          unsigned lanes, void *work, size_t bytes)
{
    if (!fo_pack_count(d.pack)) return FO_PACK_MISSING;
    if (!h || !fo_frame_valid(f) || !fo_lab_diffusion_valid(d) || f->row_step != 1 ||
        !lanes || lanes > FO_WORKERS || fo_frame_overlaps(f, h, sizeof *h)) return FO_INVALID;
    size_t need = fo_lab_halo_bytes(f, d, lanes);
    size_t extent = fo_lab_preferred(f, need);
    if (extent > bytes) extent = need;
    if (need && (!work || ((uintptr_t)work & 3) || extent > bytes ||
        (uintptr_t)work > UINTPTR_MAX - extent || fo_frame_overlaps(f, work, extent) ||
        fo_overlap(work, extent, d.pack->image, FO_PACK_BYTES(d.pack->count)) ||
        fo_frame_overlaps(f, d.pack->image, FO_PACK_BYTES(d.pack->count)) ||
        fo_overlap(work, extent, h, sizeof *h))) return FO_INVALID;
    fo_zero(h, sizeof *h);
    h->frame = f;
    h->settings = d;
    h->lanes = lanes;
    if (!need) {
        h->next = f->height;
        h->progress = 100;
        return FO_OK;
    }
    unsigned side = fo_min(f->width, f->height);
    h->shift = grid_shift(side, d.compact);
    h->width = ceil_shift(f->width, h->shift);
    h->height = ceil_shift(f->height, h->shift);
    h->psf_rows = ceil_shift(FO_STRIP_ROWS*lanes, h->shift) + 4;
    for (unsigned i = 0; i < 3; ++i)
        kernel(h, i, sigma_q8(side, d, i, h->shift));
    h->apron = h->radius[2];
    h->sum = work;
    h->energy = (uint16_t *)(h->sum + h->width);
    h->psf = h->energy + (2*h->apron+1)*h->width;
    h->scratch = h->psf + 3*h->psf_rows*h->width;
    if (extent > need) h->curve_space = (uint16_t *)((uint8_t *)work + need);
    h->threshold = d.pack->image->common.linear[d.threshold];
    unsigned log_k = d.knee + 9;
    unsigned limit = fo_min(h->threshold, 32768-h->threshold);
    while (log_k && (1u << log_k) > limit) --log_k;
    h->knee = limit ? 1u << log_k : 0;
    h->knee_shift = log_k + 2;
    return FO_OK;
}

static inline unsigned linear(const uint16_t *lut, int code, unsigned rem)
{
    if ((unsigned)code >= 255) return code < 0 ? 0 : 32768;
    unsigned a = lut[code];
    return a + (((lut[code+1]-a)*rem + 128) >> 8);
}

static inline int encode(const uint16_t *lut, unsigned light)
{
    /* The input is bounded by subtraction of the available neutral light
     * and screening into the available headroom. */
    if (light == 32768) return 65280;
    unsigned i = light >> 6, rem = light & 63;
    unsigned a = lut[i];
    return (int)(((a << 6) + (lut[i+1]-a)*rem + 32) >> 6);
}

typedef struct { int r, g, b; } Offsets;

static inline Offsets offsets(int u, int v)
{
    return (Offsets){359*v, -88*u - 183*v, 454*u};
}

static inline int highlight(const FoLabHalo *h, unsigned luma)
{
    int x = (int)luma - (int)h->threshold;
    int k = (int)h->knee;
    /* C1 quadratic knee: no hard discontinuity of the derivative at T. */
    if (x <= -k) return 0;
    if (x >= k) return x;
    return ((x+k)*(x+k) + 2*k) >> h->knee_shift;
}

static inline __attribute__((always_inline)) int decode(const FoLabHalo *h, const uint16_t *table,
                                                         unsigned y, const Offsets *o, int rgb[3])
{
    /* Chroma supplies the fixed fraction for both pixels (four on NV12).
     * The original code clamps outside [0,255] before interpolation. */
    int r = (int)linear(table, (int)y + (o->r >> 8), (unsigned)o->r & 255);
    int g = (int)linear(table, (int)y + (o->g >> 8), (unsigned)o->g & 255);
    int b = (int)linear(table, (int)y + (o->b >> 8), (unsigned)o->b & 255);
    rgb[0] = r; rgb[1] = g; rgb[2] = b;
    return highlight(h, (54*r + 183*g + 19*b + 128) >> 8);
}

static inline unsigned decode_packed(const uint32_t *table, int y, int chroma)
{
#ifdef LAB_PACKED_CUBIC
    unsigned code = __usat(y*256 + chroma, 16);
#else
    unsigned code = (unsigned)fo_clip(y*256 + chroma, 65535);
#endif
    unsigned packed = table[code >> 8];
#ifdef LAB_PACKED_CUBIC
    return (packed & 65535) + (__smlabt(code & 255, packed, 128) >> 8);
#else
    return (packed & 65535) + (((packed >> 16)*(code & 255) + 128) >> 8);
#endif
}

FO_SMALL static const uint32_t *pack_linear(const FoLabHalo *h, uint32_t *to)
{
    const uint16_t *t = h->settings.pack->image->common.linear;
    for (unsigned i = 0; i < 255; ++i) {
        unsigned d = t[i+1]-t[i];
#ifdef LAB_PACKED_CUBIC
        /* A valid custom table can jump all the way from black to white in
         * one interval. Keep that case on the unsigned reference path. */
        if (d == 32768) return NULL;
#endif
        to[i] = t[i] | (d << 16);
    }
    to[255] = t[255]; /* full white extends with zero slope */
    return to;
}

static inline int packed_rgb(const uint32_t *table, int y, const Offsets *o, int rgb[3])
{
    rgb[0] = (int)decode_packed(table, y, o->r);
    rgb[1] = (int)decode_packed(table, y, o->g);
    rgb[2] = (int)decode_packed(table, y, o->b);
    return (54*rgb[0] + 183*rgb[1] + 19*rgb[2] + 128) >> 8;
}

/* Return both exact Q15 energies in one word. The two pixels share chroma
 * offsets, not luma or transfer-function interpolation. */
static __attribute__((noinline)) unsigned energy_pair(const FoLabHalo *h, const uint8_t *y, const uint8_t *uv,
                                                      const uint32_t *packed)
{
    const int8_t *chroma = (const int8_t *)uv;
    Offsets o = offsets(chroma[0], chroma[1]);
    int rgb[3];
    if (packed) {
        unsigned a = (unsigned)highlight(h, (unsigned)packed_rgb(packed, y[0], &o, rgb));
        unsigned b = (unsigned)highlight(h, (unsigned)packed_rgb(packed, y[1], &o, rgb));
        return a | (b << 16);
    }
    const uint16_t *table = h->settings.pack->image->common.linear;
    unsigned pair = 0;
    for (unsigned i = 0; i < 2; ++i)
        pair |= (unsigned)decode(h, table, y[i], &o, rgb) << (16*i);
    return pair;
}

/* A sufficient bound on ORIGINAL pixel energy, independent of anything
 * rounded into the reduced grid. Every RGB Q8 code is <= 256*Y+454*|C|max.
 * The validated linear table is monotone; the luma weights sum to 256. */
static unsigned dark_limit(const FoLabHalo *h)
{
    const uint16_t *a = h->settings.pack->image->common.linear;
    unsigned cut = 0, bound = h->threshold - h->knee;
    for (unsigned bit = 128; bit; bit >>= 1)
        if (a[cut+bit] <= bound) cut += bit;
    return cut*256;
}

/* A complete aligned block is loaded once from each participating plane.
 * The short or unaligned path never touches row padding. */
static inline void load_block(uint8_t *to, const uint8_t *from, unsigned n)
{
#if defined(__ARM_NEON) && !defined(FO_SCALAR)
    if (n == 16) {
        vst1q_u8(to, vld1q_u8(from));
        return;
    }
#endif
    (void)n;
    to[0] = from[0];
    to[1] = from[1];
}

#if defined(__ARM_NEON) && !defined(FO_SCALAR)
static inline int dark16(uint8x16_t l, uint8x16_t uv, unsigned limit)
{
    /* Non-saturating abs(-128) has bit pattern 128. */
    uint8x16_t c = vreinterpretq_u8_s8(vabsq_s8(vreinterpretq_s8_u8(uv)));
    uint8x8_t m = vpmax_u8(vmax_u8(vget_low_u8(l), vget_high_u8(l)),
                          vmax_u8(vget_low_u8(c), vget_high_u8(c)));
    m = vpmax_u8(m, m);
    m = vpmax_u8(m, m);
    return 256u*vget_lane_u8(m, 0) + 454u*vget_lane_u8(m, 1) <= limit;
}

static inline unsigned aligned_block(uintptr_t addr, unsigned remaining)
{
    return !(addr & 7) && remaining >= 16 ? 16 : 2;
}
#else
static inline unsigned aligned_block(uintptr_t addr, unsigned remaining)
{
    (void)addr;
    (void)remaining;
    return 2;
}
#endif

/* Prove a zero-diffuse strip can skip composition, without staging it. */
FO_SMALL static __attribute__((noinline)) unsigned dark_prefix(const uint8_t *y, const uint8_t *y1,
                                                                  const uint8_t *uv, unsigned n,
                                                                  unsigned limit)
{
    unsigned x = 0;
#if defined(__ARM_NEON) && !defined(FO_SCALAR)
    for (; x+16 <= n; x += 16) {
        uint8x16_t l = vld1q_u8(y+x);
        if (y1 != y) l = vmaxq_u8(l, vld1q_u8(y1+x));
        if (!dark16(l, vld1q_u8(uv+x), limit)) return x;
    }
#else
    for (; x < n; x += 2) {
        int u = fo_signed(uv[x]), v = fo_signed(uv[x+1]);
        unsigned max = (unsigned)(u < 0 ? -u : u), c = (unsigned)(v < 0 ? -v : v);
        if (c > max) max = c;
        unsigned cmax = 454*max;
        if (256u*y[x]+cmax > limit || 256u*y[x+1]+cmax > limit ||
            256u*y1[x]+cmax > limit || 256u*y1[x+1]+cmax > limit) break;
    }
#endif
    return x;
}

#if defined(__ARM_NEON) && !defined(FO_SCALAR)
FO_SMALL static __attribute__((noinline)) void capture16(const FoLabHalo *h, const uint8_t *y,
       const uint8_t *uv, const uint32_t *packed, unsigned width, unsigned cutoff)
{
    for (unsigned x = 0; x < width; x += 16) {
        uint8x16_t l16 = vld1q_u8(y+x), c16 = vld1q_u8(uv+x);
        if (256u*vgetq_lane_u8(l16, 0) <= cutoff && dark16(l16, c16, cutoff)) continue;
        uint8_t l[16], c[16];
        vst1q_u8(l, l16);
        vst1q_u8(c, c16);
        for (unsigned k = 0; k < 16; k += 8) {
            unsigned sum = 0;
            for (unsigned i = k; i < k+8; i += 2) {
                unsigned pair = energy_pair(h, l+i, c+i, packed);
                sum += (pair & 65535) + (pair >> 16);
            }
            h->sum[(x+k)>>3] += sum;
        }
    }
}
#endif

/* One reduced row, or eight physical lines if that is smaller. Only the
 * incomplete cell at the right/bottom edge uses replicated samples. */
FO_SMALL static __attribute__((noinline)) void capture(FoLabHalo *h)
{
    const FoFrame *f = h->frame;
    unsigned sh = h->shift, w = h->width, rows = fo_rows(f);
    unsigned grid = h->captured >> sh, stop = (grid+1) << sh;
    unsigned end = fo_min(fo_min(stop, f->height), h->captured + FO_STRIP_ROWS);
    if (h->captured == (grid << sh)) fo_zero(h->sum, 4*w);
    unsigned start_uv = h->captured & ~(rows-1);
    fo_maintain(f, start_uv, ((end+rows-1) & ~(rows-1)) - start_uv, FO_CLEAN_INV, 0);
    unsigned cutoff = dark_limit(h);
    const uint32_t *packed = NULL;
    if (w >= 256) {
        /* Capture owns the dead filter/worker scratch until it returns. */
        uint32_t *t = (uint32_t *)(((uintptr_t)h->scratch+3u) & ~(uintptr_t)3u);
        packed = pack_linear(h, t);
    }
    for (unsigned r = h->captured; r < end; ++r) {
        const uint8_t *y = fo_row(&f->y, r);
        const uint8_t *c = fo_row(&f->uv, r / rows);
        unsigned mul = r+1 == f->height ? stop-r : 1;
        unsigned width = f->width, cell = 1u << sh;
        uint32_t *sum = h->sum;
        unsigned x = 0;
#if defined(__ARM_NEON) && !defined(FO_SCALAR)
        if (sh == 3 && mul == 1 && !(((uintptr_t)y | (uintptr_t)c) & 7)) {
            x = width & ~15u;
            capture16(h, y, c, packed, x, cutoff);
        } else if (sh > 4 || (((uintptr_t)y | (uintptr_t)c) & 7))
#endif
        {
            x = dark_prefix(y, y, c, width, cutoff);
            if (x == width) continue;
            x &= ~(cell-1);
        }
        while (x < width) {
            unsigned n = 0;
            uint8_t l[16], uv[16];
            const uint8_t *yy = y+x, *cc = c+x;
#if defined(__ARM_NEON) && !defined(FO_SCALAR)
            if (sh <= 4 && aligned_block((uintptr_t)yy | (uintptr_t)cc, width-x) == 16 &&
                !(x & (cell-1))) {
                uint8x16_t l16 = vld1q_u8(yy), c16 = vld1q_u8(cc);
                if (256u*vgetq_lane_u8(l16, 0) <= cutoff && dark16(l16, c16, cutoff)) {
                    x += 16;
                    continue;
                }
                vst1q_u8(l, l16);
                vst1q_u8(uv, c16);
                yy = l;
                cc = uv;
                n = 16;
            }
#else
            (void)l;
            (void)uv;
#endif
            unsigned span = x + (n ? n : sh ? cell : 2);
            unsigned limit = fo_min(span, width), i = 0;
            if (!sh) {
                for (; x < limit; x += 2, i += 2) {
                    unsigned pair = energy_pair(h, yy+i, cc+i, packed);
                    sum[x] += pair & 65535;
                    sum[x+1] += pair >> 16;
                }
            } else {
                /* A staged block is an integer number of cells. Only the
                 * last physical cell can need right-edge replication. */
                do {
                    unsigned len = fo_min(cell, limit-x), pair, energy = 0;
                    const uint8_t *last = yy + len;
                    do {
                        pair = energy_pair(h, yy, cc, packed);
                        energy += (pair & 65535) + (pair >> 16);
                        yy += 2;
                        cc += 2;
                    } while (yy != last);
                    sum[x >> sh] += (energy + (cell-len)*(pair >> 16))*mul;
                    x += cell;
                } while (x < limit);
            }
        }
    }
    h->captured = end;
    if (end == stop || end == f->height) {
        uint16_t *to = h->energy + (grid % (2*h->apron+1))*w;
        unsigned bias = (1u << (2*sh)) >> 1;
        for (unsigned i = 0; i < w; ++i) to[i] = (uint16_t)((h->sum[i]+bias) >> (2*sh));
    }
}

static uint16_t *psf_row(const FoLabHalo *h, unsigned k, int row)
{
    unsigned i = (unsigned)fo_clip(row, (int)h->height-1);
    return h->psf + (k*h->psf_rows + i%h->psf_rows)*h->width;
}

/* Vertical first: a single energy history serves all three physical scales.
 * Both convolutions round Q14 once. No per-strip edge normalization. */
FO_SMALL static __attribute__((noinline)) void filter(FoLabHalo *h)
{
    unsigned w = h->width;
    for (unsigned k = 0; k < 3; ++k) {
        int radius = h->radius[k];
        const uint16_t *weights = h->weight[k];
        fo_zero(h->sum, w*4);
        for (int j = -radius; j <= radius; ++j) {
            unsigned i = (unsigned)fo_clip((int)h->filtered + j, (int)h->height-1);
            const uint16_t *a = h->energy + (i % (2*h->apron+1))*w;
            uint16_t weight = weights[j < 0 ? -j : j];
            unsigned x = 0;
#if defined(__ARM_NEON) && !defined(FO_SCALAR)
            for (; x+8 <= w; x += 8) {
                uint16x8_t samples = vld1q_u16(a+x);
                vst1q_u32(h->sum+x, vmlal_n_u16(vld1q_u32(h->sum+x), vget_low_u16(samples), weight));
                vst1q_u32(h->sum+x+4, vmlal_n_u16(vld1q_u32(h->sum+x+4), vget_high_u16(samples), weight));
            }
#endif
            for (; x < w; ++x) h->sum[x] += a[x]*weight;
        }
        uint16_t *tmp = h->scratch;
        uint16_t *dst = psf_row(h, k, (int)h->filtered);
        unsigned col = 0;
#if defined(__ARM_NEON) && !defined(FO_SCALAR)
        for (; col+8 <= w; col += 8)
            vst1q_u16(tmp+col, vcombine_u16(vrshrn_n_u32(vld1q_u32(h->sum+col), 14),
                                           vrshrn_n_u32(vld1q_u32(h->sum+col+4), 14)));
#endif
        for (; col < w; ++col) tmp[col] = (uint16_t)((h->sum[col]+8192) >> 14);
        for (int x = 0; x < (int)w;) {
#if defined(__ARM_NEON) && !defined(FO_SCALAR)
            if (x >= radius && x+8+radius <= (int)w) {
                /* Gain is Q14. Widen before combining two Q15 endpoints:
                 * a pair of full-scale values would wrap a u16 sum. */
                uint16x8_t mid = vld1q_u16(tmp+x);
                uint32x4_t lo = vmull_n_u16(vget_low_u16(mid), weights[0]);
                uint32x4_t hi = vmull_n_u16(vget_high_u16(mid), weights[0]);
                for (int j = 1; j <= radius; ++j) {
                    uint16x8_t a = vld1q_u16(tmp+x-j), b = vld1q_u16(tmp+x+j);
                    lo = vmlal_n_u16(lo, vget_low_u16(a), weights[j]);
                    hi = vmlal_n_u16(hi, vget_high_u16(a), weights[j]);
                    lo = vmlal_n_u16(lo, vget_low_u16(b), weights[j]);
                    hi = vmlal_n_u16(hi, vget_high_u16(b), weights[j]);
                }
                vst1q_u16(dst+x, vcombine_u16(vrshrn_n_u32(lo, 14), vrshrn_n_u32(hi, 14)));
                x += 8;
                continue;
            }
#endif
            unsigned sum = tmp[x] * weights[0];
            for (int j = 1; j <= radius; ++j) {
                int left = x < j ? 0 : x-j;
                int right = x+j >= (int)w ? (int)w-1 : x+j;
                sum += (tmp[left]+tmp[right]) * weights[j];
            }
            dst[x] = (uint16_t)((sum+8192) >> 14);
            ++x;
        }
    }
    ++h->filtered;
}

/* Q6 center-to-center map biased by +1 grid cell. Four nonnegative cubic
 * B-spline taps avoid block steps and negative ringing at a bright edge. */
static unsigned coord(unsigned pixel, unsigned shift)
{
    return ((pixel*64+32) >> shift) + 32;
}

#ifdef LAB_PACKED_CUBIC
#define LAB_SAMPLE_BIAS 32768u
#else
#define LAB_SAMPLE_BIAS 0u
#endif

static __attribute__((noinline)) void reconstruct(const FoLabHalo *h, uint16_t *dest, unsigned row)
{
    unsigned pos = coord(row, h->shift), w = h->width;
    const uint16_t *a = h->settings.pack->image->common.cubic[pos & 63];
    int i = (int)(pos >> 6)-2;
    unsigned offsets[4], slots = h->psf_rows, stride = slots*w;
    for (int j = 0; j < 4; ++j)
        offsets[j] = ((unsigned)fo_clip(i+j, (int)h->height-1) % slots)*w;
    const uint16_t *plane = h->psf;
    for (unsigned k = 0; k < 3; ++k, dest += w+4, plane += stride) {
        const uint16_t *s0 = plane + offsets[0], *s1 = plane + offsets[1];
        const uint16_t *s2 = plane + offsets[2], *s3 = plane + offsets[3];
        unsigned x = 0;
#if defined(__ARM_NEON) && !defined(FO_SCALAR)
        for (; x+4 <= w; x += 4) {
            uint32x4_t z = vmull_n_u16(vld1_u16(s0+x), a[0]);
            z = vmlal_n_u16(z, vld1_u16(s1+x), a[1]);
            z = vmlal_n_u16(z, vld1_u16(s2+x), a[2]);
            z = vmlal_n_u16(z, vld1_u16(s3+x), a[3]);
            vst1_u16(dest+x+2, veor_u16(vrshrn_n_u32(z, 14), vdup_n_u16(LAB_SAMPLE_BIAS)));
        }
#endif
        for (; x < w; ++x) {
            unsigned sum = s0[x]*a[0] + s1[x]*a[1] + s2[x]*a[2] + s3[x]*a[3];
            dest[x+2] = (uint16_t)(((sum + 8192) >> 14) ^ LAB_SAMPLE_BIAS);
        }
        dest[0] = dest[1] = dest[2];
        dest[w+2] = dest[w+3] = dest[w+1];
    }
}

#ifdef LAB_PACKED_CUBIC
typedef uint32x2_t CubicWeights;

static inline CubicWeights cubic_weights(const uint16_t *a)
{
    return vreinterpret_u32_u16(vld1_u16(a));
}

static inline int cubic(const uint16_t *s, CubicWeights a)
{
    /* Q15 includes 32768. Bias the completed vertical samples so they fit
     * signed halfwords without changing the scratch layout. The validated
     * taps sum to 16384: add back that bias along with the Q14 round. */
    uint32x2_t taps = vreinterpret_u32_u16(vld1_u16(s));
    int sum = __smlad(vget_lane_u32(taps, 0), vget_lane_u32(a, 0),
                     32768*16384 + 8192);
    return __smlad(vget_lane_u32(taps, 1), vget_lane_u32(a, 1), sum) >> 14;
}
#elif defined(__ARM_NEON) && !defined(FO_SCALAR)
typedef uint16x4_t CubicWeights;

static inline CubicWeights cubic_weights(const uint16_t *a)
{
    return vld1_u16(a);
}

static inline int cubic(const uint16_t *s, CubicWeights a)
{
    uint32x4_t taps = vmull_u16(vld1_u16(s), a);
    uint32x2_t sum = vadd_u32(vget_low_u32(taps), vget_high_u32(taps));
    return (int)((vget_lane_u32(vpadd_u32(sum, sum), 0) + 8192) >> 14);
}
#else
typedef const uint16_t *CubicWeights;

static inline CubicWeights cubic_weights(const uint16_t *a) { return a; }

static inline int cubic(const uint16_t *s, CubicWeights a)
{
    return (s[0]*a[0] + s[1]*a[1] + s[2]*a[2] + s[3]*a[3] + 8192) >> 14;
}
#endif

/* Keep the low-memory calculation shared. The normal path handles
 * all three channels without a loop or a helper call for each pixel. */
FO_SMALL static __attribute__((noinline)) int code_delta(const uint16_t *table, int old, int increment)
{
    unsigned a = (unsigned)old, b = (unsigned)(old + increment);
    /* At 32768 use the last segment with remainder 64. Its exact
     * interpolation gives the validated white endpoint without a branch. */
    unsigned i = (a - (a >> 15)) >> 6, j = (b - (b >> 15)) >> 6;
    unsigned u = table[i], du = table[i+1] - u;
    unsigned va = (du * (a - i*64) + 32) >> 6;
    if (i == j) return (int)((du * (b - i*64) + 32) >> 6) - (int)va;
    unsigned v = table[j], dv = table[j+1] - v;
    return (int)(v + ((dv * (b - j*64) + 32) >> 6)) - (int)(u + va);
}

static inline int channel(int old, int increment)
{
    /* Screen only the added linear light into the available headroom.
     * The caller returns a code delta, not an encode/decode round trip. */
    if (increment > 0) increment = (increment * (32768-old) + 16384) >> 15;
    return increment;
}

static inline int symmetric(int x, unsigned sh)
{
    /* Arithmetic right shift rounds down; subtract one for the negative
     * half-way case so ties still round away from zero. */
    return (x + (1 << (sh-1)) - (x < 0)) >> sh;
}

typedef struct {
    const FoLabHalo *h;
    const FoCommon *optics;
    const uint32_t *linear_pairs;
    unsigned pitch;
    uint16_t back[3][2];
} ScatterSetup;

/* The two return words carry blue/green and red/green differences.
 * Ten low bits in the red word hold luma, with room for four byte sums
 * without a carry into the signed difference. */
static __attribute__((noinline)) uint64_t scatter(const ScatterSetup *s, const uint16_t *line,
                                               unsigned sample, const Offsets *o)
{
    unsigned pos = sample >> 8;
    uint8_t y = (uint8_t)sample;
    const FoLabHalo *h = s->h;
    const FoCommon *optics = s->optics;
    unsigned pitch = s->pitch;
    const uint16_t *p = line + (pos >> 6);
    CubicWeights a = cubic_weights(optics->cubic[pos&63]);
    int inner = cubic(p, a), tail = cubic(p+pitch, a), wide = cubic(p+2*pitch, a);
    int rgb[3];
    int energy;
    if (s->linear_pairs)
        energy = highlight(h, (unsigned)packed_rgb(s->linear_pairs, y, o, rgb));
    else energy = decode(h, optics->linear, y, o, rgb);
    if (!(inner | tail | wide | energy)) return y;
    /* A convex, normalized three-scale veil minus its direct component.
     * Limit subtraction to the available neutral component (no hue clipping). */
    const uint8_t *w = optics->bloom_mix;
    int mix = (w[0]*inner + w[1]*tail + w[2]*wide + 4) >> 3;
    int veil = symmetric((mix - energy)*(int)h->settings.bloom, 11);
    int minimum = (int)fo_min(fo_min(rgb[0], rgb[1]), rgb[2]);
    if (veil < -minimum) veil = -minimum;
    /* Two backing returns: the longer path is redder. Positive residuals
     * outside the image of the light source do not defocus its core. */
#ifdef LAB_PACKED_CUBIC
    /* Both PSF and source energies are in [0,32768]. */
    int a1 = __usat(inner-energy, 16);
    int a2 = __usat(tail-energy, 16);
#else
    int a1 = inner > energy ? inner-energy : 0;
    int a2 = tail > energy ? tail-energy : 0;
#endif
    if (!(veil | a1 | a2)) return y;
    const uint16_t *table = optics->encode;
    const uint16_t (*m)[2] = s->back;
    int dr = channel(rgb[0], veil + ((m[0][0]*a1+m[0][1]*a2 + 131072) >> 18));
    int dg = channel(rgb[1], veil + ((m[1][0]*a1+m[1][1]*a2 + 131072) >> 18));
    int db = channel(rgb[2], veil + ((m[2][0]*a1+m[2][1]*a2 + 131072) >> 18));
    if (!(dr | dg | db)) return y;
    const uint16_t *expanded = h->expanded;
    if (expanded) {
        dr = (int)expanded[rgb[0]+dr] - expanded[rgb[0]];
        dg = (int)expanded[rgb[1]+dg] - expanded[rgb[1]];
        db = (int)expanded[rgb[2]+db] - expanded[rgb[2]];
    } else {
        if (dr) dr = code_delta(table, rgb[0], dr);
        if (dg) dg = code_delta(table, rgb[1], dg);
        if (db) db = code_delta(table, rgb[2], db);
    }
    /* Chroma rows sum to zero; the luma row sums to 256. Subtracting
     * green from the two other deltas saves products, not precision. */
    dr -= dg;
    db -= dg;
    unsigned luma = fo_u8(y + symmetric(77*dr+256*dg+29*db, 16));
    return ((uint64_t)(uint32_t)db << 32) | (((uint32_t)dr << 10) | luma);
}

/* Each of 16 consecutive outputs uses four taps. If their union is zero,
 * the whole group can bypass cubic sampling, provided its original
 * energies are separately proven zero. The bounds include edge padding. */
static inline int silent(const uint16_t *p, unsigned pitch, unsigned last)
{
    for (int k = 2; k >= 0; --k) {
        const uint16_t *line = p + (unsigned)k*pitch;
#if defined(__ARM_NEON) && !defined(FO_SCALAR)
        uint16x4_t z = vorr_u16(vld1_u16(line), vld1_u16(line+last-3));
        z = veor_u16(z, vdup_n_u16(LAB_SAMPLE_BIAS));
        if (vget_lane_u64(vreinterpret_u64_u16(z), 0)) return 0;
#else
        for (unsigned j = 0; j <= last; ++j)
            if (line[j] != LAB_SAMPLE_BIAS) return 0;
#endif
    }
    return 1;
}

#if defined(__ARM_NEON) && !defined(FO_SCALAR) && defined(__ARMEL__)
/* Full, aligned NV16 blocks have one luma row, constant group size and
 * one chroma reduction. The caller handles any remainder in the pair path. */
static inline __attribute__((always_inline)) void compose16(const ScatterSetup *s, const uint16_t *tmp,
                                               uint8_t *y, uint8_t *uv, unsigned width,
                                               unsigned pos, unsigned step, unsigned cutoff)
{
    for (unsigned x = 0; x < width; x += 16) {
        uint8x16_t l16 = vld1q_u8(y+x), c16 = vld1q_u8(uv+x);
        unsigned i0 = pos >> 14, taps = ((pos+15*step) >> 14)-i0+3;
        if (silent(tmp+i0, s->pitch, taps) && dark16(l16, c16, cutoff)) {
            pos += 16*step;
            continue;
        }
        uint16_t l[8], c[8];
        vst1q_u16(l, vreinterpretq_u16_u8(l16));
        vst1q_u16(c, vreinterpretq_u16_u8(c16));
        for (unsigned i = 0; i < 8; ++i, pos += 2*step) {
            unsigned raw = c[i], yy = l[i];
            Offsets o = offsets(fo_signed((uint8_t)raw), fo_signed(raw >> 8));
            uint64_t a = scatter(s, tmp, pos | (uint8_t)yy, &o);
            uint64_t b = scatter(s, tmp, (pos+step) | (yy >> 8), &o);
            l[i] = (uint8_t)a | ((uint8_t)b << 8);
            int dr = (int32_t)((uint32_t)a + (uint32_t)b) >> 10;
            int db = (int32_t)(a >> 32) + (int32_t)(b >> 32);
            unsigned cb = fo_u8((int)((uint8_t)raw ^ 128) + symmetric(-43*dr+128*db, 17)) ^ 128;
            unsigned cr = fo_u8((int)((raw >> 8) ^ 128) + symmetric(128*dr-21*db, 17)) ^ 128;
            c[i] = (uint16_t)(cb | (cr << 8));
        }
        vst1q_u8(y+x, vreinterpretq_u8_u16(vld1q_u16(l)));
        uint16x8_t now = vld1q_u16(c);
        uint64x2_t bits = vreinterpretq_u64_u16(veorq_u16(vreinterpretq_u16_u8(c16), now));
        if (vgetq_lane_u64(bits, 0) | vgetq_lane_u64(bits, 1))
            vst1q_u8(uv+x, vreinterpretq_u8_u16(now));
    }
}
#endif

typedef struct { const FoLabHalo *h; const uint32_t *packed; int zero; } LabWave;

FO_SMALL static void lab_worker(void *job, uint32_t begin, uint32_t end, uint32_t worker)
{
    const LabWave *wave = job;
    const FoLabHalo *h = wave->h;
    const FoFrame *f = h->frame;
    /* Keep the Q6 position above the original luma byte: scatter then
     * needs only one argument for both and never reloads the main plane. */
    unsigned step = (64u << 8) >> h->shift;
    unsigned rows = fo_rows(f), pitch = 3*(h->width+4);
    unsigned cutoff = dark_limit(h);
    /* Backing products are constant over the strip. Move the common gain
     * before the residual-weight dot without changing its single rounding. */
    ScatterSetup s = {h, &h->settings.pack->image->common, wave->packed,
                      h->width+4, {{0}}};
    for (unsigned k = 0; k < 3; ++k)
        for (unsigned i = 0; i < 2; ++i)
            s.back[k][i] = (uint16_t)(h->settings.halation*s.optics->backing_rgb[k][i]);
    (void)worker;
    for (unsigned unit = begin; unit < end; ++unit) {
        unsigned first = h->next + unit*FO_STRIP_ROWS;
        unsigned last = fo_min(first + FO_STRIP_ROWS, f->height);
        uint16_t *tmp = h->scratch + unit*rows*pitch;
        fo_maintain(f, first, last-first, FO_CLEAN_INV, 0);
        if (wave->zero) {
            unsigned r;
            for (r = first; r < last; r += rows) {
                const uint8_t *y = fo_row(&f->y, r);
                if (dark_prefix(y, y + (rows-1)*f->y.stride, fo_row(&f->uv, r/rows),
                                f->width, cutoff) != f->width) break;
            }
            /* A failed proof falls through without another invalidate. */
            if (r == last) {
                fo_maintain(f, first, last-first, FO_CLEAN, 0);
                continue;
            }
        }
        for (unsigned r = first; r < last; r += rows) {
            uint8_t *uv = fo_row(&f->uv, r/rows);
            /* One chroma row owns one or two luma rows. Reuse the row
             * addresses; the second row is sampled only for NV12. */
            uint8_t *y = fo_row(&f->y, r);
            uint8_t *y1 = y + (rows-1)*f->y.stride;
            reconstruct(h, tmp, r);
            if (rows == 2) reconstruct(h, tmp+pitch, r+1);
            unsigned pos = coord(0, h->shift) << 8;
            /* Stage only the current group in normal CPU memory. The
             * original planes are neither aliased nor inherited by a
             * different worker; Y and UV are committed before advancing. */
            unsigned x = 0;
#if defined(__ARM_NEON) && !defined(FO_SCALAR) && defined(__ARMEL__)
            if (rows == 1 && h->shift >= 3 && !(((uintptr_t)y | (uintptr_t)uv) & 7)) {
                x = f->width & ~15u;
                compose16(&s, tmp, y, uv, x, pos, step, cutoff);
                pos += x*step;
            }
#endif
            for (; x < f->width;) {
                unsigned n = aligned_block((uintptr_t)(y+x) | (uintptr_t)(y1+x) |
                                           (uintptr_t)(uv+x), f->width-x);
                uint8_t l[16], l1[16], c[16];
                load_block(l, y+x, n);
                if (rows == 2) load_block(l1, y1+x, n);
#if defined(__ARM_NEON) && !defined(FO_SCALAR)
                uint8x16_t orig_c = vdupq_n_u8(0);
                if (n == 16) {
                    orig_c = vld1q_u8(uv+x);
                    vst1q_u8(c, orig_c);
                } else
#endif
                    load_block(c, uv+x, n);
                if (h->shift >= 3 && n == 16) {
                    unsigned i = pos >> 14, taps = ((pos+15*step) >> 14)-i+3;
                    if (silent(tmp+i, s.pitch, taps) &&
                        (rows == 1 || silent(tmp+pitch+i, s.pitch, taps)) &&
                        dark_prefix(l, rows == 1 ? l : l1, c, 16, cutoff) == 16) {
                        x += n;
                        pos += n*step;
                        continue;
                    }
                }
                for (unsigned i = 0; i < n; i += 2, pos += 2*step) {
                    int cb = fo_signed(c[i]), cr = fo_signed(c[i+1]);
                    Offsets o = offsets(cb, cr);
                    uint64_t a = scatter(&s, tmp, pos | l[i], &o);
                    uint64_t b = scatter(&s, tmp, (pos+step) | l[i+1], &o);
                    l[i] = (uint8_t)a;
                    l[i+1] = (uint8_t)b;
                    uint32_t red = (uint32_t)a + (uint32_t)b;
                    int blue = (int32_t)(a >> 32) + (int32_t)(b >> 32);
                    if (rows == 2) {
                        a = scatter(&s, tmp+pitch, pos | l1[i], &o);
                        b = scatter(&s, tmp+pitch, (pos+step) | l1[i+1], &o);
                        l1[i] = (uint8_t)a;
                        l1[i+1] = (uint8_t)b;
                        red += (uint32_t)a + (uint32_t)b;
                        blue += (int32_t)(a >> 32) + (int32_t)(b >> 32);
                    }
                    int dr = (int32_t)red >> 10;
                    c[i] = fo_u8(cb+128 + symmetric(-43*dr+128*blue, 16+rows)) ^ 128;
                    c[i+1] = fo_u8(cr+128 + symmetric(128*dr-21*blue, 16+rows)) ^ 128;
                }
                load_block(y+x, l, n);
                if (rows == 2) load_block(y1+x, l1, n);
#if defined(__ARM_NEON) && !defined(FO_SCALAR)
                if (n == 16) {
                    uint8x16_t c16 = vld1q_u8(c);
                    uint64x2_t bits = vreinterpretq_u64_u8(veorq_u8(orig_c, c16));
                    if (vgetq_lane_u64(bits, 0) | vgetq_lane_u64(bits, 1)) vst1q_u8(uv+x, c16);
                } else
#endif
                    load_block(uv+x, c, n);
                x += n;
            }
        }
        fo_maintain(f, first, last-first, FO_CLEAN, 0);
    }
}

/* This uses the same four vertically clamped taps as reconstruct(), but
 * only to prove an entire output strip has no diffuse contribution. */
FO_SMALL static int diffuse_zero(const FoLabHalo *h, unsigned first, unsigned last)
{
    int lo = (int)(coord(first, h->shift) >> 6)-2;
    int hi = (int)(coord(last-1, h->shift) >> 6)+1;
    lo = fo_clip(lo, (int)h->height-1);
    hi = fo_clip(hi, (int)h->height-1);
    for (unsigned k = 0; k < 3; ++k)
        for (int r = lo; r <= hi; ++r) {
            const uint16_t *p = psf_row(h, k, r);
            for (unsigned x = 0; x < h->width; ++x)
                if (p[x]) return 0;
        }
    return 1;
}

FO_SMALL FoResult fo_lab_halo_step(FoLabHalo *h, FoStrips dispatch)
{
    if (!h || !h->frame || !h->lanes) return FO_INVALID;
    const FoFrame *f = h->frame;
    if (h->next == f->height) return FO_OK;
    unsigned end = fo_min(h->next + h->lanes*FO_STRIP_ROWS, f->height);
    unsigned needed = fo_min((coord(end-1, h->shift) >> 6)+2, h->height);
    if (h->filtered < needed) {
        unsigned ahead = fo_min(f->height, (h->filtered+h->apron+1) << h->shift);
        if (h->captured < ahead) capture(h);
        else filter(h);
    } else {
        unsigned count = (end-h->next+FO_STRIP_ROWS-1)/FO_STRIP_ROWS;
        int zero = diffuse_zero(h, h->next, end);
        if (!zero && h->curve_space) {
            /* Once per print, on the coordinator before dispatch. A wholly
             * dark image avoids the expansion. Use only the external pack. */
            const uint16_t *table = h->settings.pack->image->common.encode;
            for (unsigned i = 0; i <= 32768; ++i)
                h->curve_space[i] = (uint16_t)encode(table, i);
            h->expanded = h->curve_space;
            h->curve_space = NULL;
        }
        LabWave wave = {h, NULL, zero};
        if (h->width >= 256) {
            /* No incomplete capture can reach dispatch. The joined worker
             * wave may read the now-dead accumulators until the next step.
             * Extend both endpoint samples with a zero forward difference. */
            wave.packed = pack_linear(h, h->sum);
        }
        fo_dispatch(dispatch, count, lab_worker, &wave);
        h->next = end;
    }
    h->progress = 25*h->captured/f->height + 35*h->filtered/h->height + 40*h->next/f->height;
    return h->next == f->height ? FO_OK : FO_MORE;
}
