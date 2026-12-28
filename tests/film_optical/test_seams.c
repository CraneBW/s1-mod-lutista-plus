#include "fixture.h"
#ifndef FO_QEMU
#include <pthread.h>

/* Exercise actual parallel read-only ring access on the host. The QEMU
 * executable reverses ownership inside the same dependency waves. */
typedef struct { FoWorker fn; void *job; unsigned first; } Thread;
static void *strip(void *p)
{
    Thread *t = p;
    t->fn(t->job, t->first, t->first+1, t->first);
    return NULL;
}

static void dispatch(uint32_t count, FoWorker fn, void *job)
{
    pthread_t pool[2];
    Thread args[2];
    REQUIRE(count && count <= 3);
    for (unsigned i = 1; i < count; ++i) {
        args[i-1] = (Thread){fn, job, i};
        REQUIRE(!pthread_create(pool+i-1, NULL, strip, args+i-1));
    }
    fn(job, 0, 1, 0);
    for (unsigned i = 1; i < count; ++i) REQUIRE(!pthread_join(pool[i-1], NULL));
}
#else
#define dispatch reverse_strips
#endif

static uint8_t original_y[6000*4000], original_uv[sizeof original_y];
static uint8_t split_y[sizeof original_y], split_uv[sizeof original_y];
static uint8_t ring[6000*54] ALIGNED;

static void lab(FoFrame *f, unsigned k)
{
    FoLabHalo h;
    FoLabDiffusion d = fo_lab_diffusion_preset(test_pack(), FO_STRONG);
    size_t bytes = fo_lab_halo_bytes(f, d, k);
    size_t minimum = bytes;
    int expanded = k == 3 && f->height >= 1024;
    if (expanded) bytes += 32769u * sizeof(uint16_t);
    REQUIRE(bytes+16 <= sizeof nodes && !(bytes & 1));
    fill((uint8_t *)nodes+bytes, 0xdc, 16);
    REQUIRE(fo_lab_halo_init(&h, f, d, k, nodes, minimum-1) == FO_INVALID);
    if (expanded) {
        REQUIRE(fo_lab_halo_init(&h, f, d, k, nodes, bytes-1) == FO_OK);
        REQUIRE(!h.curve_space && !h.expanded);
    }
    REQUIRE(fo_lab_halo_init(&h, f, d, k, nodes, bytes) == FO_OK);
    REQUIRE(!!h.curve_space == expanded && !h.expanded);
    FoResult rc;
    do {
        unsigned sampled = h.captured, pct = h.progress;
        rc = fo_lab_halo_step(&h, dispatch);
        REQUIRE(h.captured - sampled <= FO_STRIP_ROWS && h.progress >= pct && h.progress <= 100);
    } while (rc == FO_MORE);
    REQUIRE(rc == FO_OK && h.captured == f->height && h.progress == 100);
    REQUIRE(!!h.expanded == expanded);
    if (expanded) {
        const uint16_t *ref = d.pack->image->common.encode;
        for (unsigned v = 0; v < 32768; ++v) {
            unsigned i = v >> 6, t = v & 63;
            REQUIRE(h.expanded[v] == (ref[i]*(64-t) + ref[i+1]*t + 32)/64);
        }
        REQUIRE(h.expanded[32768] == 65280);
    }
    for (unsigned i = 0; i < 16; ++i) REQUIRE(((uint8_t *)nodes)[bytes+i] == 0xdc);
}

static void run(FoFrame *f, unsigned k, int with_lut)
{
    FoClassicHalo h;
    FoPass p;
    if (with_lut) {
        REQUIRE(fo_lut_plan(&p, f, nodes, 33, sizeof nodes) == FO_OK);
        while (p.first < p.count) {
            unsigned batch = p.count-p.first < k ? p.count-p.first : k;
            dispatch(batch, fo_strip_worker, &p);
            p.first += batch;
        }
    }
    REQUIRE(fo_classic_halo_init(&h, f, fo_classic_diffusion_preset(test_pack(), FO_STRONG), k, ring, sizeof ring) == FO_OK);
    FoResult rc;
    do { rc = fo_classic_halo_step(&h, dispatch); } while (rc == FO_MORE);
    REQUIRE(rc == FO_OK && h.captured == f->height);
    if (with_lut) {
        REQUIRE(fo_grain_plan(&p, f, test_pack(), FO_CINESTILL_800T, (FoGrain){418, 90, 135, 130}) == FO_OK);
        while (p.first < p.count) {
            unsigned batch = p.count-p.first < k ? p.count-p.first : k;
            dispatch(batch, fo_strip_worker, &p);
            p.first += batch;
        }
    }
}

static void scene(unsigned w, unsigned h, FoFormat fmt)
{
    FoFrame a = frame(original_y, original_uv, w, h, w, fmt);
    FoFrame b = frame(split_y, split_uv, w, h, w, fmt);
    pattern(&a);
    /* Every eight-row boundary crosses a bright/dark edge. Sparse impulses
     * at the last row/column exercise replicated-border ring wrapping. */
    for (unsigned r = 0; r < h; ++r)
        for (unsigned x = 0; x < w; ++x) {
            unsigned i = r*w+x;
            if (((r + (x >> 4)) & 15) < 8) original_y[i] >>= 3;
            else original_y[i] |= 240;
            if (x == w-1 || r == h-1) original_y[i] = (uint8_t)(x+r);
        }
    copy(split_y, original_y, a.y.bytes); copy(split_uv, original_uv, a.uv.bytes);
    uint32_t before = frame_hash(&a);
    run(&a, 1, fmt == FO_NV12);
    run(&b, 3, fmt == FO_NV12);
    REQUIRE(same(original_y, split_y, a.y.bytes) && same(original_uv, split_uv, a.uv.bytes));
    REQUIRE(before != frame_hash(&b));
    signature(fmt == FO_NV12 ? "1280x854-NV12-color-halo-grain" : "6000x4000-NV16-halo",
              frame_hash(&a));
    /* Keep the high-contrast pattern, including the chroma tails. */
    pattern(&a);
    copy(split_y, original_y, a.y.bytes); copy(split_uv, original_uv, a.uv.bytes);
    before = frame_hash(&a);
    lab(&a, 1);
    lab(&b, 3);
    REQUIRE(same(original_y, split_y, a.y.bytes) && same(original_uv, split_uv, a.uv.bytes));
    REQUIRE(before != frame_hash(&b));
    signature(fmt == FO_NV12 ? "1280x854-NV12-lab-psf" : "6000x4000-NV16-lab-psf",
              frame_hash(&a));
}

int main(void)
{
    FoLook l;
    FoBaker b;
    fo_look_default(&l, test_pack(), FO_CINESTILL_800T, 1);
    bake(&b, &l, 33);
    scene(1280, 854, FO_NV12);
    scene(6000, 4000, FO_NV16);
    print("PASS k=1 vs k=3 all Y and CbCr bytes identical\n");
    return 0;
}
