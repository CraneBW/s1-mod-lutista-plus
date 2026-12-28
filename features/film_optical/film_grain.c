#include "film_internal.h"

static inline uint8_t amplitude(const uint8_t *table, unsigned y)
{
    unsigned i = y >> 2, f = y & 3;
    return (uint8_t)((table[i]*(4-f) + table[i+1]*f + 2) >> 2);
}

uint8_t fo_grain_envelope(const FoPack *pack, unsigned stock, uint8_t y)
{
    return stock < fo_pack_count(pack) ? amplitude(pack->image->films[stock].envelope, y) : 0;
}

FoResult fo_grain_plan(FoPass *p, const FoFrame *f, const FoPack *pack,
                       unsigned stock, FoGrain g)
{
    if (!fo_pack_count(pack)) return FO_PACK_MISSING;
    if (!p || !fo_frame_valid(f) || stock >= pack->count || g.strength > 100 ||
        g.clump > 200 || g.chroma > 200 || fo_frame_overlaps(f, p, sizeof *p) ||
        fo_frame_overlaps(f, pack->image, FO_PACK_BYTES(pack->count)))
        return FO_INVALID;
    p->frame = f;
    p->nodes = NULL;
    p->first = 0;
    p->count = (f->height + FO_STRIP_ROWS-1) / FO_STRIP_ROWS;
    p->grain = g;
    p->film = fo_pack_film(pack, stock);
    return FO_OK;
}

/* Triangular variates from two bytes. Coordinates, not a per-worker RNG,
 * are the state. Endpoints and all integer products stay in range. */
static inline int grain_noise(uint32_t a)
{
    a = (a ^ (a >> 16)) * 0x7feb352du;
    a = (a ^ (a >> 15)) * 0x846ca68bu;
    return (int)(a >> 24) + (int)((a >> 16) & 255) - 255;
}

#define GRAIN_X 0x9e3779b1u
#define GRAIN_Y 0x85ebca77u

/* For each of these divisions, the numerator stays in the signed range
 * that makes the top `sh` bits either all zero or all one. Extract those
 * bits as the correction from floor to truncation. */
static inline int trunc_pow2(int x, unsigned sh)
{
#if (-1 >> 1) == -1
    return (x + (int)((uint32_t)x >> (32-sh))) >> sh;
#else
    return x / (1 << sh);
#endif
}

static inline uint8_t apply_delta(unsigned sample, int noise, int envelope, int gain)
{
    int z = noise * envelope * gain;
#if (-1 >> 1) == -1
    int out = (int)sample + ((z + (1 << 23) - (int)((uint32_t)z >> 31)) >> 24);
#else
    int mag = ((z < 0 ? -z : z) + (1 << 23)) >> 24;
    int out = (int)sample + (z < 0 ? -mag : mag);
#endif
#if defined(__arm__)
    unsigned clipped;
    __asm__("usat %0, #8, %1" : "=r"(clipped) : "r"(out));
    return (uint8_t)clipped;
#else
    return fo_u8(out);
#endif
}

typedef struct {
    const uint8_t *envelope;
    uint32_t seed;
    int share, scale, dye, correlation;
} Grain;

typedef struct {
    int cloud, envelope;
} GrainPair;

static inline GrainPair grain_luma(const Grain *g, unsigned *y0, unsigned *y1,
                                   uint32_t key, uint32_t x, int a, int b, int phase)
{
    int dx = b-a, start = 4*a + phase*dx;
    int n0 = grain_noise(key ^ x), n1 = grain_noise(key ^ (x+GRAIN_X));
    if (g->share) {
        int fine = 256-g->share;
        n0 = trunc_pow2(n0*fine + trunc_pow2(start, 4)*g->share, 8);
        n1 = trunc_pow2(n1*fine + trunc_pow2(start+dx, 4)*g->share, 8);
    }
    int e0 = g->envelope[*y0], e1 = g->envelope[*y1];
    *y0 = apply_delta(*y0, n0, e0, g->scale);
    *y1 = apply_delta(*y1, n1, e1, g->scale);
    return (GrainPair){n0+n1, e0+e1};
}

static inline GrainPair grain_pair(const Grain *g, uint8_t *dst, uint32_t key,
                                   uint32_t x, int a, int b, int phase)
{
    unsigned y0 = dst[0], y1 = dst[1];
    GrainPair q = grain_luma(g, &y0, &y1, key, x, a, b, phase);
    dst[0] = (uint8_t)y0;
    dst[1] = (uint8_t)y1;
    return q;
}

static inline void grain_chroma(const Grain *g, GrainPair q, unsigned rows,
                                uint32_t salt, unsigned *u, unsigned *v)
{
    int env = q.envelope >> rows;
    int bias = g->correlation * trunc_pow2(q.cloud, rows);
    int n0 = trunc_pow2((4-g->correlation)*grain_noise(salt ^ 0xfc37aa5bu) + bias, 2);
    int n1 = trunc_pow2((4-g->correlation)*grain_noise(salt ^ 0x9cb2e791u) + bias, 2);
    *u = apply_delta(*u ^ 128u, n0, env, g->dye) ^ 128u;
    *v = apply_delta(*v ^ 128u, n1, env, g->dye) ^ 128u;
}

static inline void anchor_pair(int *a, int *b, uint32_t top, uint32_t bottom,
                               unsigned fy, unsigned rows)
{
    int t = grain_noise(top), diff = grain_noise(bottom)-t;
    *a = 4*t + (int)fy*diff;
    if (rows == 2) *b = *a + diff;
}

/* The row count is constant in each caller. For NV12, the even physical
 * origin means both rows use the same anchor hashes, with adjacent y phases. */
static __attribute__((always_inline)) inline void grain_scan(const Grain *g, unsigned width,
                                                 uint8_t *y0, uint8_t *y1, uint8_t *uv,
                                                 unsigned row, unsigned rows)
{
    uint32_t tint = g->seed ^ (row*GRAIN_Y);
    uint32_t fine0 = tint ^ 0xb913bf21u;
    uint32_t fine1 = g->seed ^ ((row+1)*GRAIN_Y) ^ 0xb913bf21u;
    uint32_t top = g->seed ^ ((row >> 2)*GRAIN_Y), bottom = g->seed ^ (((row >> 2)+1)*GRAIN_Y);
    uint32_t x = 0, coarse = GRAIN_X;
    int a0 = 0, a1 = 0, b0 = 0, b1 = 0;
    if (g->share) anchor_pair(&b0, &b1, top, bottom, row & 3, rows);
    for (unsigned i = 0; i < width; i += 2, x += 2*GRAIN_X) {
        unsigned phase = i & 2;
        if (g->share && !phase) {
            a0 = b0; a1 = b1;
            anchor_pair(&b0, &b1, top ^ coarse, bottom ^ coarse, row & 3, rows);
            coarse += GRAIN_X;
        }
        GrainPair q = grain_pair(g, y0+i, fine0, x, a0, b0, (int)phase);
        if (rows == 2) {
            GrainPair r = grain_pair(g, y1+i, fine1, x, a1, b1, (int)phase);
            q.envelope += r.envelope;
            q.cloud += r.cloud;
        }
        if (g->dye) {
            unsigned u = uv[i], v = uv[i+1];
            grain_chroma(g, q, rows, tint ^ x, &u, &v);
            uv[i] = (uint8_t)u;
            uv[i+1] = (uint8_t)v;
        }
    }
}

static __attribute__((noinline)) void grain_nv12(const Grain *g, const FoFrame *f,
                                                 unsigned first, unsigned last)
{
    for (unsigned r = first; r < last; r += 2) {
        uint8_t *line = fo_row(&f->y, r);
        grain_scan(g, f->width, line, line+f->y.stride, fo_row(&f->uv, r/2), f->row0+r, 2);
    }
}

/* Frame bytes have no wider effective type. Fixed-size copies plus the
 * per-row alignment check permit LDR/STR or LDRH/STRH without reading
 * outside an active pair. The byte representation is always low lane first. */
static inline unsigned load_pair(const uint8_t *p, unsigned aligned)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if (aligned >= 2) {
        uint16_t v;
        __builtin_memcpy(&v, __builtin_assume_aligned(p, 2), sizeof v);
        return v;
    }
#else
    (void)aligned;
#endif
    return p[0] | ((unsigned)p[1] << 8);
}

static inline void store_pair(uint8_t *p, unsigned aligned, unsigned word)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if (aligned >= 2) {
        uint16_t v = (uint16_t)word;
        __builtin_memcpy(__builtin_assume_aligned(p, 2), &v, sizeof v);
        return;
    }
#else
    (void)aligned;
#endif
    p[0] = (uint8_t)word;
    p[1] = (uint8_t)(word >> 8);
}

static inline uint32_t read_cell(const uint8_t *p, unsigned aligned, unsigned full)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if (full && aligned == 4) {
        uint32_t word;
        __builtin_memcpy(&word, __builtin_assume_aligned(p, 4), 4);
        return word;
    }
#endif
    unsigned lo = load_pair(p, aligned);
    return full ? lo | (load_pair(p+2, aligned) << 16) : lo;
}

static inline void write_cell(uint8_t *p, unsigned aligned, unsigned full, uint32_t word)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if (full && aligned == 4) {
        __builtin_memcpy(__builtin_assume_aligned(p, 4), &word, 4);
        return;
    }
#endif
    store_pair(p, aligned, word);
    if (full) store_pair(p+2, aligned, word >> 16);
}

/* Between the luma and UV work on a cell, keep only the original-luma
 * footprint amplitude and the signed shared-noise contribution. */
typedef struct {
    uint32_t y;
    int env, bias;
} CellLuma;

static inline __attribute__((always_inline)) CellLuma hot_luma(const Grain *g,
                       uint32_t yy, uint32_t x, uint32_t key, int point, int dx)
{
    /* Unlike the pair-at-a-time path, always evaluate the blend here.
     * With share zero the signed division of 256*n returns exactly n. */
    int share = g->share, fine = 256-share;
    int n0 = trunc_pow2(fine*grain_noise(key ^ x) + share*trunc_pow2(point, 4), 8);
    int n1 = trunc_pow2(fine*grain_noise(key ^ (x+GRAIN_X)) + share*trunc_pow2(point+dx, 4), 8);
    unsigned y0 = yy & 255, y1 = (yy >> 8) & 255;
    int e0 = g->envelope[y0], e1 = g->envelope[y1];
    y0 = apply_delta(y0, n0, e0, g->scale);
    y1 = apply_delta(y1, n1, e1, g->scale);
    return (CellLuma){ y0 | (y1 << 8), (e0+e1) >> 1, g->correlation*trunc_pow2(n0+n1, 1) };
}

static inline __attribute__((always_inline)) uint32_t hot_chroma(const Grain *g, CellLuma q,
                        uint32_t cc, uint32_t x, uint32_t uk, uint32_t vk)
{
    int own = 4-g->correlation;
    int u = trunc_pow2(own*grain_noise(uk ^ x) + q.bias, 2);
    int v = trunc_pow2(own*grain_noise(vk ^ x) + q.bias, 2);
    unsigned c0 = apply_delta(cc & 255, u, q.env, g->dye);
    unsigned c1 = apply_delta((cc >> 8) & 255, v, q.env, g->dye);
    return c0 | (c1 << 8);
}

static __attribute__((always_inline)) inline void grain_nv16_scan(const Grain *restrict g, const FoFrame *f,
                                                 unsigned first, unsigned last)
{
    for (unsigned r = first; r < last; ++r) {
        uint8_t *y = fo_row(&f->y, r), *uv = fo_row(&f->uv, r);
        unsigned row = f->row0+r*f->row_step, width = f->width;
        unsigned misalignment = ((uintptr_t)y | (uintptr_t)uv) & 3;
        unsigned aligned = misalignment & 1 ? 1 : misalignment ? 2 : 4;
        uint32_t tint = g->seed ^ (row*GRAIN_Y), fine = tint ^ 0xb913bf21u;
        uint32_t uk = tint ^ 0xfc37aa5bu, vk = tint ^ 0x9cb2e791u;
        uint32_t top = g->seed ^ ((row >> 2)*GRAIN_Y), bottom = g->seed ^ (((row >> 2)+1)*GRAIN_Y);
        uint32_t x = 0, coarse = GRAIN_X;
        int b = 0;
        if (g->share) anchor_pair(&b, NULL, top, bottom, row & 3, 1);
        for (unsigned i = 0; i < width; i += 4, x += 4*GRAIN_X) {
            int a = b;
            unsigned full = i < (width & ~3u);
            if (g->share) {
                anchor_pair(&b, NULL, top ^ coarse, bottom ^ coarse, row & 3, 1);
                coarse += GRAIN_X;
            }
            int dx = b-a;
            uint32_t yy = read_cell(y+i, aligned, full);
            /* The second pair stays speculative only in registers for a
             * two-byte tail. Its input is zero, no frame bytes are loaded
             * for it, and write_cell discards the upper half in that case.
             * Keep the two phases constant in the four-pixel body. */
            CellLuma lo = hot_luma(g, yy, x, fine, 4*a, dx);
            CellLuma hi = hot_luma(g, yy>>16, x+2*GRAIN_X, fine, 2*(a+b), dx);
            write_cell(y+i, aligned, full, lo.y | (hi.y << 16));
            if (g->dye) {
                uint32_t cc = read_cell(uv+i, aligned, full) ^ 0x80808080u;
                unsigned u0 = hot_chroma(g, lo, cc, x, uk, vk);
                unsigned u1 = hot_chroma(g, hi, cc >> 16, x+2*GRAIN_X, uk, vk);
                write_cell(uv+i, aligned, full, (u0 | (u1 << 16)) ^ 0x80808080u);
            }
        }
    }
}

static inline Grain grain_expand(const FoPass *p, uint8_t *envelope, int scale)
{
    const FoGrain *g = &p->grain;
    /* One exact expansion per strip, local to this invocation/worker.
     * Read the input luma once before the store and use the same amplitude
     * for the luma delta and the co-sited UV footprint. */
    const uint8_t *knots = p->film->envelope;
    for (unsigned i = 0; i < 64; ++i) {
        unsigned a = knots[i], b = knots[i+1];
        envelope[4*i] = (uint8_t)a;
        envelope[4*i+1] = (uint8_t)((3*a+b+2) >> 2);
        envelope[4*i+2] = (uint8_t)((a+b+1) >> 1);
        envelope[4*i+3] = (uint8_t)((a+3*b+2) >> 2);
    }
    return (Grain){envelope, g->seed, (int)(g->clump * p->film->clump_q8 + 50) / 100,
                 scale, fo_mono(p->film) ? 0 : (scale * (int)g->chroma + 150) / 300,
                 p->film->shared_quarters};
}

/* Keep the two formats' stack frames separate: the NV12 path need not
 * reserve the register spills of the inlined four-pixel NV16 scan. */
static __attribute__((noinline)) void grain_nv16(const FoPass *p, unsigned first,
                                                 unsigned last, int scale)
{
    uint8_t envelope[256];
    Grain g = grain_expand(p, envelope, scale);
    grain_nv16_scan(&g, p->frame, first, last);
}

static __attribute__((noinline)) void grain_apply_nv12(const FoPass *p, unsigned first,
                                                      unsigned last, int scale)
{
    uint8_t envelope[256];
    Grain g = grain_expand(p, envelope, scale);
    grain_nv12(&g, p->frame, first, last);
}

void fo_grain_rows(const FoPass *p, unsigned first, unsigned last)
{
    const FoGrain *g = &p->grain;
    int denom = 100*p->film->grain_divisor;
    int scale = ((int)(p->film->profile.grain * g->strength * 256) + denom/2) / denom;
    if (!scale) return;
    if (p->frame->format == FO_NV12) grain_apply_nv12(p, first, last, scale);
    else grain_nv16(p, first, last, scale);
}
