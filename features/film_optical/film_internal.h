#ifndef FILM_OPTICAL_INTERNAL_H
#define FILM_OPTICAL_INTERNAL_H

#include "film_optical.h"

#define FO_MAX_DIM 16384u

/* Keep validation, setup and small grid passes compact on Cortex-A7.
 * Full-resolution loops keep their speed flags. */
#if defined(__arm__) && defined(__GNUC__) && !defined(__clang__)
#define FO_SMALL __attribute__((optimize("Os")))
#else
#define FO_SMALL
#endif

static inline uint32_t fo_min(uint32_t a, uint32_t b) { return a < b ? a : b; }
static inline int fo_clip(int x, int high) { return x < 0 ? 0 : x > high ? high : x; }
static inline uint8_t fo_u8(int x) { return (uint8_t)fo_clip(x, 255); }
static inline int fo_signed(uint8_t v) { return (v ^ 128) - 128; }
static inline uint32_t fo_align(uint32_t n) { return (n + FO_LINE-1u) & ~(FO_LINE-1u); }
/* The optical job can reuse the old LUT storage after the color pass.
 * The exact Q15 curve is optional. Never enlarge the minimum workspace. */
static inline size_t fo_lab_preferred(const FoFrame *f, size_t ring)
{
    return ring && f->width >= 1024 && f->height >= 1024
           ? ring + 32769u * sizeof(uint16_t) : ring;
}
static inline int fo_edge(unsigned n) { return n == 17 || n == 33 || n == 65; }
static inline unsigned fo_shift(unsigned n) { return n == 17 ? 4 : n == 33 ? 3 : 2; }
static inline const FoFilm *fo_film(const FoLook *look)
{
    return &look->pack->image->films[look->preset];
}
static inline int fo_mono(const FoFilm *film) { return (film->flags & FO_FILM_MONO) != 0; }
static inline int fo_cancelled(const uint32_t *p)
{
    return __atomic_load_n(p, __ATOMIC_ACQUIRE) != 0;
}
static inline void fo_cancel(uint32_t *p)
{
    __atomic_store_n(p, 1u, __ATOMIC_RELEASE);
}
static inline void fo_zero(void *dst, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    while (n--) *p++ = 0;
}
static inline int fo_overlap(const void *x, size_t nx, const void *y, size_t ny)
{
    uintptr_t a = (uintptr_t)x, b = (uintptr_t)y;
    return a <= b ? b - a < nx : a - b < ny;
}
static inline unsigned fo_rows(const FoFrame *f) { return f->format == FO_NV12 ? 2 : 1; }
static inline uint8_t *fo_row(const FoPlane *p, unsigned y)
{
    return p->data + (size_t)y * p->stride;
}
static inline void fo_dispatch(FoStrips run, uint32_t n, FoWorker worker, void *job)
{
    if (run) run(n, worker, job);
    else worker(job, 0, n, 0);
}

uint32_t fo_crc_update(uint32_t state, const uint8_t *p, size_t n);
void fo_prepare_classic(FoBaker *b);
uint32_t fo_classic(const FoBaker *b, int y, int u, int v);
int fo_frame_overlaps(const FoFrame *f, const void *p, size_t n);
void fo_maintain(const FoFrame *f, unsigned start, unsigned rows, FoCacheEvent op,
                 unsigned y_only);
void fo_grain_rows(const FoPass *p, unsigned first, unsigned last);
int fo_classic_diffusion_valid(FoClassicDiffusion d);
int fo_lab_diffusion_valid(FoLabDiffusion d);

#endif
