/* Classic low-overhead mode only. See film_lab_diffusion.c for the
 * independent linear-light PSF. A wave snapshots only horizontal energy,
 * never image rows. Join between waves; preserve the last 2R lines for
 * the next strip's overlapping halo. */
#include "film_internal.h"
#if defined(__ARM_NEON) && !defined(FO_SCALAR)
#include <arm_neon.h>
#define FO_NEON 1
#endif

FO_SMALL FoClassicDiffusion fo_classic_diffusion_preset(const FoPack *pack, FoRadius level)
{
    FoClassicDiffusion out = {0};
    if (!fo_pack_count(pack) || (unsigned)level > FO_STRONG) return out;
    const uint8_t *v = pack->image->common.classic[level];
    return (FoClassicDiffusion){level, v[0], v[1], v[2], pack};
}

FO_SMALL int fo_classic_diffusion_valid(FoClassicDiffusion d)
{
    return (unsigned)d.radius <= FO_STRONG && d.threshold <= 255 &&
           d.halation <= 255 && d.bloom <= 255;
}

static unsigned radius(FoRadius level)
{
    return (2u << level) - 1; /* 3,7,15; N = R+1 */
}

FO_SMALL size_t fo_classic_halo_bytes(unsigned width, FoRadius level, unsigned lanes)
{
    if (!width || width > FO_MAX_DIM || (width & 1) || !lanes || lanes > FO_WORKERS ||
        level == FO_OFF || (unsigned)level > FO_STRONG) return 0;
    return width * (FO_STRIP_ROWS * lanes + 2 * radius(level));
}

FO_SMALL FoResult fo_classic_halo_init(FoClassicHalo *h, const FoFrame *f, FoClassicDiffusion d,
                      unsigned lanes, void *ring, size_t bytes)
{
    if (!fo_pack_count(d.pack)) return FO_PACK_MISSING;
    if (!h || !fo_frame_valid(f) || !fo_classic_diffusion_valid(d) || !lanes || lanes > FO_WORKERS ||
        fo_frame_overlaps(f, h, sizeof *h)) return FO_INVALID;
    size_t need = fo_classic_halo_bytes(f->width, d.radius, lanes);
    if (need && (f->row_step != 1 || !ring || bytes < need ||
        (uintptr_t)ring > UINTPTR_MAX - need || fo_frame_overlaps(f, ring, need) ||
        fo_overlap(ring, need, d.pack->image, FO_PACK_BYTES(d.pack->count)) ||
        fo_frame_overlaps(f, d.pack->image, FO_PACK_BYTES(d.pack->count)) ||
        fo_overlap(h, sizeof *h, ring, need))) return FO_INVALID;
    h->frame = f;
    h->settings = d;
    h->radius = need ? radius(d.radius) : 0;
    h->ring = ring;
    h->ring_rows = FO_STRIP_ROWS * lanes + 2 * h->radius;
    h->next = need ? 0 : f->height;
    h->captured = 0;
    h->lanes = lanes;
    return FO_OK;
}

static inline int energy(int y, int threshold)
{
    return y > threshold ? y - threshold : 0;
}

#ifdef FO_NEON
static inline int empty16(uint8x16_t x)
{
    return !vget_lane_u64(vreinterpret_u64_u8(vorr_u8(vget_low_u8(x), vget_high_u8(x))), 0);
}

static inline uint16x8_t prefix8(uint16x8_t x)
{
    uint16x8_t z = vdupq_n_u16(0);
    x = vaddq_u16(x, vextq_u16(z, x, 7));
    x = vaddq_u16(x, vextq_u16(z, x, 6));
    return vaddq_u16(x, vextq_u16(z, x, 4));
}
#endif

static inline int quiet16(const uint8_t *p, unsigned threshold)
{
#ifdef FO_NEON
    return empty16(vqsubq_u8(vld1q_u8(p), vdupq_n_u8(threshold)));
#else
#if !defined(__arm__)
    if (!threshold) {
        uint64_t v[2];
        __builtin_memcpy(v, p, sizeof v);
        return !(v[0] | v[1]);
    }
#endif
    for (unsigned i = 0; i < 16; ++i)
        if (p[i] > threshold) return 0;
    return 1;
#endif
}

/* Tent T(x) = N-|x| for |x|<N. Its second difference has only three
 * nonzero taps, so the horizontal cost does not scale with radius. */
static void horizontal(const FoClassicHalo *h, const uint8_t *y, uint8_t *out)
{
    unsigned w = h->frame->width, n = h->radius + 1;
    unsigned shift = 2 * (1 + h->settings.radius);
    int t = (int)h->settings.threshold;
    int first = energy(y[0], t), sum = first * (int)n, slope = 0;
    for (unsigned j = 1; j < n; ++j) {
        int right = energy(y[fo_min(j, w-1)], t);
        sum += (int)(n-j) * (first + right);
        slope += right - first;
    }
    for (unsigned x = 0; x < w;) {
        /* A zero unrounded sum implies zero energy on the whole tent.
         * The first outgoing tap cancels any old slope; only an
         * incoming sample can make the sum nonzero again. */
        if (!sum && x+n+16 <= w && quiet16(y+x+n, t)) {
#ifdef FO_NEON
            vst1q_u8(out+x, vdupq_n_u8(0));
#else
            fo_zero(out+x, 16);
#endif
            x += 16;
            slope = 0;
            continue;
        }
#ifdef FO_NEON
        if (x >= n && x+n+8 <= w) {
            uint8x8_t threshold = vdup_n_u8(t);
            uint16x8_t mid = vmovl_u8(vqsub_u8(vld1_u8(y+x), threshold));
            uint16x8_t d = vaddl_u8(vqsub_u8(vld1_u8(y+x-n), threshold),
                                   vqsub_u8(vld1_u8(y+x+n), threshold));
            /* Prefix of second differences -> slopes -> tent sums.
             * The arithmetic is exact modulo 65536; real sums are at
             * most 255*16*16, so unsigned rounding is unambiguous. */
            d = vaddq_u16(vdupq_n_u16(slope), prefix8(vsubq_u16(d, vshlq_n_u16(mid, 1))));
            uint16x8_t next = vaddq_u16(vdupq_n_u16(sum), prefix8(d));
            uint16x8_t current = vsubq_u16(next, d);
            vst1_u8(out+x, vmovn_u16(vrshlq_u16(current, vdupq_n_s16(-(int)shift))));
            slope = vgetq_lane_s16(vreinterpretq_s16_u16(d), 7);
            sum = vgetq_lane_u16(next, 7);
            x += 8;
            continue;
        }
#endif
        unsigned end = fo_min(x+16, w);
        for (; x < end; ++x) {
            out[x] = (uint8_t)((sum + (1 << (shift-1))) >> shift);
            int l = energy(y[x >= n ? x-n : 0], t);
            int r = energy(y[fo_min(x+n, w-1)], t);
            slope += l + r - 2 * energy(y[x], t);
            sum += slope;
        }
    }
}

#ifdef FO_NEON
static unsigned vertical(const FoClassicHalo *h, unsigned row, unsigned x)
{
    unsigned r = h->radius, shift = 2 * (1 + h->settings.radius);
    const uint8_t *k = h->settings.pack->image->common.kernel[h->settings.radius-1];
    const uint8_t *const *a = h->lines + row + r;
    unsigned z = a[0][x] * k[0];
    for (int i = 1; i <= (int)r; ++i)
        z += (a[-i][x] + a[i][x]) * k[i];
    return (z + (1u << (shift-1))) >> shift;
}
#else
static void vertical_pair(const FoClassicHalo *h, unsigned row, unsigned x, unsigned b[2])
{
    unsigned r = h->radius, shift = 2 * (1 + h->settings.radius);
    const uint8_t *k = h->settings.pack->image->common.kernel[h->settings.radius-1];
    const uint8_t *const *a = h->lines + row + r;
    unsigned z0 = a[0][x] * k[0], z1 = a[0][x+1] * k[0];
    for (int i = 1; i <= (int)r; ++i) {
        const uint8_t *l = a[-i]+x, *p = a[i]+x;
        z0 += (l[0] + p[0]) * k[i];
        z1 += (l[1] + p[1]) * k[i];
    }
    b[0] = (z0 + (1u << (shift-1))) >> shift;
    b[1] = (z1 + (1u << (shift-1))) >> shift;
}
#endif

/* The external pack specifies a warm BT.601 increment. Only positive edge
 * residuals scatter. The neutral component screens into luma headroom. */
static __attribute__((noinline)) void merge_pair(const FoClassicHalo *h, unsigned row, unsigned x, unsigned rows,
                       uint8_t *y, uint8_t *c)
{
    const FoClassicDiffusion *d = &h->settings;
    const uint8_t *tint = d->pack->image->common.classic_yuv;
    unsigned sum = 0;
    for (unsigned j = 0; j < rows; ++j) {
        uint8_t *line = y + j * h->frame->y.stride;
#ifndef FO_NEON
        unsigned blurred_pair[2];
        vertical_pair(h, row+j, x, blurred_pair);
#endif
        for (unsigned i = 0; i < 2; ++i) {
#ifdef FO_NEON
            unsigned blurred = vertical(h, row+j, x+i);
#else
            unsigned blurred = blurred_pair[i];
#endif
            int local = energy(line[i], d->threshold);
            unsigned edge = energy((int)blurred, local);
            unsigned red = fo_min((edge * d->halation + 32) >> 6, 255);
            unsigned veil = fo_min((blurred * d->bloom + 64) >> 7, 255);
            unsigned lift = (veil * (255-line[i]) + 128) >> 8;
            line[i] = fo_u8(line[i] + lift + ((red*tint[0] + 128) >> 8));
            sum += red;
        }
    }
    int mean = (int)((sum + rows) >> rows);
    c[0] = fo_u8((c[0] ^ 128) - ((mean*tint[1] + 128) >> 8)) ^ 128;
    c[1] = fo_u8((c[1] ^ 128) + ((mean*tint[2] + 128) >> 8)) ^ 128;
}

#ifdef FO_NEON
typedef struct { uint16x8_t lo, hi, dlo, dhi; } Tent16;

static inline int quiet_column(const uint8_t *const *lines, unsigned first, unsigned end, unsigned x)
{
    /* The dense case normally exits on the first line. In shadow columns
     * OR four complete vectors before crossing back to scalar control. */
    if (!empty16(vld1q_u8(lines[first++] + x))) return 0;
    for (; first+4 <= end; first += 4) {
        uint8x16_t a = vorrq_u8(vld1q_u8(lines[first]+x), vld1q_u8(lines[first+1]+x));
        uint8x16_t b = vorrq_u8(vld1q_u8(lines[first+2]+x), vld1q_u8(lines[first+3]+x));
        if (!empty16(vorrq_u8(a, b))) return 0;
    }
    for (; first < end; ++first)
        if (!empty16(vld1q_u8(lines[first]+x))) return 0;
    return 1;
}

static inline void tent_begin(Tent16 *t, const FoClassicHalo *h, unsigned row, unsigned x)
{
    unsigned r = h->radius;
    const uint8_t *k = h->settings.pack->image->common.kernel[h->settings.radius-1];
    const uint8_t *const *a = h->lines + row + r;
    uint8x16_t b = vld1q_u8(a[0] + x);
    uint8x8_t c = vdup_n_u8(k[0]);
    uint16x8_t lo = vmull_u8(vget_low_u8(b), c), hi = vmull_u8(vget_high_u8(b), c);
    /* Initial delta is the right box minus the left box, except for
     * the entering row (+r+1), which is added only if advancing. */
    uint16x8_t dlo = vsubq_u16(vdupq_n_u16(0), vmovl_u8(vget_low_u8(b)));
    uint16x8_t dhi = vsubq_u16(vdupq_n_u16(0), vmovl_u8(vget_high_u8(b)));
    for (int i = 1; i <= (int)r; ++i) {
        b = vld1q_u8(a[-i] + x);
        uint8x16_t d = vld1q_u8(a[i] + x);
        uint16x8_t l = vaddl_u8(vget_low_u8(b), vget_low_u8(d));
        uint16x8_t u = vaddl_u8(vget_high_u8(b), vget_high_u8(d));
        lo = vmlaq_n_u16(lo, l, k[i]);
        hi = vmlaq_n_u16(hi, u, k[i]);
        dlo = vaddw_u8(vsubw_u8(dlo, vget_low_u8(b)), vget_low_u8(d));
        dhi = vaddw_u8(vsubw_u8(dhi, vget_high_u8(b)), vget_high_u8(d));
    }
    *t = (Tent16){lo, hi, dlo, dhi};
}

static inline void tent_next(Tent16 *t, const uint8_t *const *a, unsigned x, unsigned r, int first)
{
    uint8x16_t enter = vld1q_u8(a[r+1] + x);
    t->dlo = vaddw_u8(t->dlo, vget_low_u8(enter));
    t->dhi = vaddw_u8(t->dhi, vget_high_u8(enter));
    if (!first) {
        uint8x16_t behind = vld1q_u8(a[-(int)r-1] + x);
        uint8x16_t center = vld1q_u8(a[0] + x);
        t->dlo = vsubq_u16(vaddw_u8(t->dlo, vget_low_u8(behind)), vshll_n_u8(vget_low_u8(center), 1));
        t->dhi = vsubq_u16(vaddw_u8(t->dhi, vget_high_u8(behind)), vshll_n_u8(vget_high_u8(center), 1));
    }
    t->lo = vaddq_u16(t->lo, t->dlo);
    t->hi = vaddq_u16(t->hi, t->dhi);
}

#define SCALE16(a,b,sh) vcombine_u8( \
    vqrshrn_n_u16(vmull_u8(vget_low_u8(a), vget_low_u8(b)), sh), \
    vqrshrn_n_u16(vmull_u8(vget_high_u8(a), vget_high_u8(b)), sh))

static __attribute__((noinline)) void merge16(const FoClassicHalo *h, unsigned start, unsigned x,
                                               unsigned first, unsigned count)
{
    const FoFrame *f = h->frame;
    unsigned rows = fo_rows(f), radius = h->radius, halation = h->settings.halation;
    unsigned ys = f->y.stride, cs = f->uv.stride;
    uint8_t *y0 = fo_row(&f->y, first) + x;
    int8_t *c0 = (int8_t *)fo_row(&f->uv, first >> (rows-1)) + x;
    const uint8_t *tint = h->settings.pack->image->common.classic_yuv;
    uint8x16_t ht = vdupq_n_u8(h->settings.threshold);
    uint8x16_t hs = vdupq_n_u8(halation), bs = vdupq_n_u8(h->settings.bloom);
    int16x8_t sh = vdupq_n_s16(-2 * (1 + (int)h->settings.radius));
    Tent16 t;
    tent_begin(&t, h, start, x);
    uint16x8_t sum = vdupq_n_u16(0);
    for (unsigned j = 0; j < count; ++j) {
        uint8_t *line = y0 + j*ys;
        uint8x16_t blurred = vcombine_u8(vmovn_u16(vrshlq_u16(t.lo, sh)), vmovn_u16(vrshlq_u16(t.hi, sh)));
        uint8x16_t luma = vld1q_u8(line);
        uint8x16_t edge = vqsubq_u8(blurred, vqsubq_u8(luma, ht));
        uint8x16_t red = SCALE16(edge, hs, 6);
        uint8x16_t veil = SCALE16(blurred, bs, 7);
        uint8x16_t lift = SCALE16(veil, vmvnq_u8(luma), 8);
        uint8x16_t warm = SCALE16(red, vdupq_n_u8(tint[0]), 8);
        vst1q_u8(line, vqaddq_u8(vqaddq_u8(luma, lift), warm));
        sum = vpadalq_u8(sum, red);
        if (j + 1 < count) tent_next(&t, h->lines + start + j + radius, x, radius, !j);
        if ((j & (rows-1)) == rows-1 && halation) {
            int8_t *c = c0 + (j >> (rows-1))*cs;
            uint8x8_t mean = rows == 1 ? vrshrn_n_u16(sum, 1) : vrshrn_n_u16(sum, 2);
            uint8x8_t u = vrshrn_n_u16(vmull_u8(mean, vdup_n_u8(tint[1])), 8);
            uint8x8_t v = vrshrn_n_u16(vmull_u8(mean, vdup_n_u8(tint[2])), 8);
            int8x8x2_t uv = vld2_s8(c);
            uv.val[0] = vqsub_s8(uv.val[0], vreinterpret_s8_u8(u));
            uv.val[1] = vqadd_s8(uv.val[1], vreinterpret_s8_u8(v));
            vst2_s8(c, uv);
            sum = vdupq_n_u16(0);
        }
    }
}
#endif

static void diffuse_worker(void *job, uint32_t first, uint32_t end, uint32_t worker)
{
    const FoClassicHalo *h = job;
    const FoFrame *f = h->frame;
    unsigned rows = fo_rows(f);
    (void)worker;
    for (unsigned s = first; s < end; ++s) {
        unsigned a = h->next + s * FO_STRIP_ROWS;
        unsigned b = fo_min(a + FO_STRIP_ROWS, f->height);
        unsigned start = a-h->next, count = b-a;
        fo_maintain(f, a, count, FO_CLEAN_INV, 0);
        for (unsigned x = 0; x < f->width; x += 16) {
            unsigned limit = fo_min(f->width - x, 16);
            /* The captured ring includes both halos and clamped rows.
             * When every contributing byte is zero, merge is identity. */
            if (limit == 16) {
                unsigned stop = start+count+2*h->radius;
#ifdef FO_NEON
                if (quiet_column(h->lines, start, stop, x)) continue;
#else
                unsigned j = start;
                while (j < stop && quiet16(h->lines[j]+x, 0)) ++j;
                if (j == stop) continue;
#endif
            }
 #ifdef FO_NEON
            if (limit == 16) {
                merge16(h, start, x, a, count);
                continue;
            }
 #endif
            for (unsigned j = 0; j < count; j += rows) {
                uint8_t *y = fo_row(&f->y, a+j) + x;
                uint8_t *uv = fo_row(&f->uv, (a+j) >> (rows-1)) + x;
                for (unsigned i = 0; i < limit; i += 2)
                    merge_pair(h, start+j, x+i, rows, y+i, uv+i);
            }
        }
        fo_maintain(f, a, count, FO_CLEAN, 0);
    }
}

FoResult fo_classic_halo_step(FoClassicHalo *h, FoStrips dispatch)
{
    if (!h || !h->frame || !h->lanes) return FO_INVALID;
    const FoFrame *f = h->frame;
    if (h->next == f->height) return FO_OK;
    unsigned end = fo_min(h->next + h->lanes * FO_STRIP_ROWS, f->height);
    unsigned capture = fo_min(end + h->radius, f->height);
    if (capture > h->captured)
        fo_maintain(f, h->captured, capture - h->captured, FO_CLEAN_INV, 1);
    for (unsigned y = h->captured; y < capture; ++y)
        horizontal(h, fo_row(&f->y, y), h->ring + (y % h->ring_rows) * f->width);
    h->captured = capture;
    for (unsigned i = 0; i < end - h->next + 2*h->radius; ++i) {
        int y = fo_clip((int)(h->next + i) - (int)h->radius, f->height-1);
        h->lines[i] = h->ring + ((unsigned)y % h->ring_rows) * f->width;
    }
    h->count = (end - h->next + FO_STRIP_ROWS-1) / FO_STRIP_ROWS;
    fo_dispatch(dispatch, h->count, diffuse_worker, h);
    h->next = end;
    return end == f->height ? FO_OK : FO_MORE;
}
