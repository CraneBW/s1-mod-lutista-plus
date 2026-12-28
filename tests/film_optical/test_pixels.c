#include "fixture.h"

#define MAX_PITCH 576u
#define HEIGHT 96u
static uint8_t y[MAX_PITCH * HEIGHT] ALIGNED, uv[sizeof y] ALIGNED;
static uint8_t ref_y[sizeof y] ALIGNED, ref_uv[sizeof y] ALIGNED;
static uint8_t ring[MAX_PITCH*54+2] ALIGNED;
static uint32_t subset[FO_NODE_COUNT(17)];

static unsigned clipped(int v, int hi)
{
    return (unsigned)(v < 0 ? 0 : v > hi ? hi : v);
}

/* Independent scalar reference: index each axis by its actual interval
 * length; repeatedly remove the greatest weight. No packed-lane arithmetic. */
static void point(unsigned n, unsigned y0, unsigned u, unsigned v, unsigned out[3])
{
    unsigned step = 256 / (n-1), in[3] = {y0, u, v}, w[3], stride[3] = {1,n,n*n};
    unsigned idx = 0;
    for (unsigned i = 0; i < 3; ++i) {
        unsigned cell = in[i] / step, length = cell+2 == n ? step-1 : step;
        idx += cell * stride[i];
        w[i] = (256*(in[i] % step) + length/2) / length;
        out[i] = 0;
    }
    unsigned left = 256;
    for (unsigned j = 0; j < 4; ++j) {
        unsigned k = w[1] > w[0] ? 1 : 0;
        if (w[2] > w[k]) k = 2;
        uint32_t word = nodes[idx], rem = word >> 24;
        unsigned q[3] = {(word & 255)*4 + (rem&3),
                         (word>>8 & 255)*8 + (rem>>2 & 7),
                         (word>>16 & 255)*8 + (rem>>5)};
        for (unsigned i = 0; i < 3; ++i) out[i] += q[i] * (left-w[k]);
        left = w[k];
        w[k] = 0;
        if (!left) break;
        idx += stride[k];
    }
    out[0] /= 4;
    out[1] /= 8;
    out[2] /= 8;
}

static void reference_lut(const FoFrame *f, unsigned n)
{
    unsigned rows = f->format == FO_NV12 ? 2 : 1;
    for (unsigned r = 0; r < f->height; r += rows) {
        unsigned cr = (r/rows)*f->uv.stride;
        for (unsigned x = 0; x < f->width; x += 2) {
            unsigned cb = 0, red = 0, output[3];
            for (unsigned j = 0; j < rows; ++j) {
                for (unsigned i = 0; i < 2; ++i) {
                    unsigned a = (r+j)*f->y.stride + x+i;
                    point(n, y[a], uv[cr+x] ^ 128, uv[cr+x+1] ^ 128, output);
                    ref_y[a] = (uint8_t)((output[0] + 128)/256);
                    cb += output[1];
                    red += output[2];
                }
            }
            ref_uv[cr+x] = (uint8_t)((cb + rows*256)/(512*rows)) ^ 128;
            ref_uv[cr+x+1] = (uint8_t)((red + rows*256)/(512*rows)) ^ 128;
        }
    }
}

static void clone_frame(const FoFrame *f)
{
    copy(ref_y, y, f->y.bytes);
    copy(ref_uv, uv, f->uv.bytes);
}

static void compare(const FoFrame *f)
{
    REQUIRE(same(y, ref_y, f->y.bytes));
    REQUIRE(same(uv, ref_uv, f->uv.bytes));
}

static void lut_test(void)
{
    FoPass p;
    FoLook l;
    FoBaker b;
    for (unsigned n = 17; n <= 65; n = n*2-1) {
        unsigned hash = 0;
        for (unsigned i = 0; i < FO_NODE_COUNT(n); ++i) {
            uint32_t hash32 = i*2654435761u ^ i*57373u;
            nodes[i] = hash32 & (n == 65 ? 0xfffefefeu : 0xffffffu);
        }
        for (unsigned fmt = 0; fmt < 2; ++fmt) {
            for (unsigned tail = 0; tail < 16; tail += 2) {
                FoFrame f = frame(y, uv, 512+tail, fmt ? 38 : 37, MAX_PITCH, (FoFormat)fmt);
                pattern(&f);
                for (unsigned i = 0; i < 512; ++i) {
                    y[i] = (uint8_t)i;
                    uv[i] = (uint8_t)((255 - i/2) ^ 128);
                }
                clone_frame(&f);
                reference_lut(&f, n);
                REQUIRE(fo_lut_plan(&p, &f, nodes, n, FO_LUT_BYTES(n)) == FO_OK);
                reverse_strips(p.count, fo_strip_worker, &p);
                compare(&f);
                hash = hash*31 + frame_hash(&f);
            }
        }
        signature(n == 17 ? "tetra17" : n == 33 ? "tetra33" : "tetra65", hash);
        fo_look_default(&l, test_pack(), FO_PORTRA_400, 1);
        l.strength = 0;
        bake(&b, &l, n);
        for (unsigned i = 0; i < 256; ++i) {
            unsigned z = (i << 16) | ((255-i) << 8) | i;
            REQUIRE(fo_sample(nodes, n, i, 255-i, i) == z);
        }
        REQUIRE(fo_extract17(nodes, n, subset) == FO_OK);
        REQUIRE(subset[FO_NODE_COUNT(17)-1] == 0xffffff);
        REQUIRE(fo_extract17(nodes, n, nodes) == FO_INVALID);
    }
}

typedef struct { unsigned before, after, barriers, state; } Trace;
static void trace(void *ctx, FoCacheEvent op, uintptr_t addr, uint32_t n)
{
    Trace *t = ctx;
    if (op == FO_DSB) {
        REQUIRE(!addr && !n);
        ++t->barriers;
        t->state = !t->state;
    } else {
        REQUIRE(addr && !(addr & 63) && n == 64);
        if (op == FO_CLEAN_INV) { REQUIRE(!t->state); ++t->before; }
        else { REQUIRE(t->state); ++t->after; }
    }
}

static void geometry_test(void)
{
    FoPass p;
    FoFrame f = frame(y, uv, 62, 18, 64, FO_NV12);
    f.y.cached = f.uv.cached = 1;
    Trace t = {0};
    f.trace = trace;
    f.trace_ctx = &t;
    REQUIRE(fo_lut_plan(&p, &f, nodes, 33, FO_LUT_BYTES(33)) == FO_OK);
    fo_strip_worker(&p, 0, p.count, 0);
    REQUIRE(t.before == 27 && t.after == 27 && t.barriers == 6 && !t.state);
    REQUIRE(fo_lut_plan(&p, &f, nodes, 33, FO_LUT_BYTES(33)-1) == FO_INVALID);
    REQUIRE(fo_lut_plan(&p, &f, nodes, 32, sizeof nodes) == FO_INVALID);
    REQUIRE(fo_lut_plan(&p, &f, (uint32_t *)y, 17, sizeof y) == FO_INVALID);
    f.y.data = y+1; REQUIRE(!fo_frame_valid(&f));
    f.y.data = y; --f.y.bytes; REQUIRE(!fo_frame_valid(&f));
    ++f.y.bytes; --f.height; REQUIRE(!fo_frame_valid(&f));
    ++f.height; --f.width; REQUIRE(!fo_frame_valid(&f));
    ++f.width; f.row_step = 2; REQUIRE(!fo_frame_valid(&f));
    f.row_step = 1; f.uv.data = y; REQUIRE(!fo_frame_valid(&f));
    f.y.stride = f.uv.stride = 128;
    f.uv.data = y+64; f.y.bytes = f.uv.bytes = sizeof y;
    REQUIRE(fo_frame_valid(&f));
    f.row0 = UINT32_MAX; REQUIRE(!fo_frame_valid(&f));
    f.row0 = 0; f.y.stride = UINT32_MAX; REQUIRE(!fo_frame_valid(&f));
    signature("cache-lines", t.barriers);
}

/* Independent slow convolution with replicated borders. */
static int energy(int c, int t) { return c > t ? c-t : 0; }
static void reference_halo(const FoFrame *f, FoClassicDiffusion d)
{
    if (!d.radius) return;
    int n = 2 << d.radius, r = n-1, den = n*n;
    unsigned rows = f->format == FO_NV12 ? 2 : 1;
    for (unsigned row = 0; row < f->height; row += rows) {
        for (unsigned x = 0; x < f->width; x += 2) {
            int total = 0;
            for (unsigned j = 0; j < rows; ++j) {
                for (unsigned i = 0; i < 2; ++i) {
                    int blur = 0;
                    for (int b = -r; b <= r; ++b) {
                        int sum = 0;
                        unsigned yy = clipped((int)(row+j)+b, (int)f->height-1);
                        for (int a = -r; a <= r; ++a) {
                            unsigned xx = clipped((int)(x+i)+a, (int)f->width-1);
                            int e = energy(y[yy*f->y.stride+xx], (int)d.threshold);
                            sum += e * (n - (a < 0 ? -a : a));
                        }
                        blur += ((sum + den/2) / den) * (n - (b < 0 ? -b : b));
                    }
                    blur = (blur + den/2) / den;
                    unsigned k = (row+j)*f->y.stride + x+i;
                    int edge = energy(blur, energy(y[k], (int)d.threshold));
                    int red = (int)clipped((edge*(int)d.halation+32)/64, 255);
                    int veil = (int)clipped((blur*(int)d.bloom+64)/128, 255);
                    ref_y[k] = (uint8_t)clipped(y[k] + (veil*(255-y[k])+128)/256 +
                                              (red*115+128)/256, 255);
                    total += red;
                }
            }
            unsigned k = (row/rows)*f->uv.stride + x;
            int m = (total + (int)rows) / (int)(2*rows);
            ref_uv[k] = (uint8_t)clipped((uv[k]^128)-(m*53+128)/256, 255) ^ 128;
            ref_uv[k+1] = (uint8_t)clipped((uv[k+1]^128)+(m*100+128)/256, 255) ^ 128;
        }
    }
}

static void halo_pass(const FoFrame *f, FoClassicDiffusion d, unsigned lanes)
{
    FoClassicHalo h;
    size_t need = fo_classic_halo_bytes(f->width, d.radius, lanes);
    REQUIRE(need <= sizeof ring - 2);
    ring[0] = 91; ring[need+1] = 92;
    if (need) REQUIRE(fo_classic_halo_init(&h, f, d, lanes, ring+1, need-1) == FO_INVALID);
    REQUIRE(fo_classic_halo_init(&h, f, d, lanes, ring+1, need) == FO_OK);
    FoResult rc;
    do { rc = fo_classic_halo_step(&h, reverse_strips); } while (rc == FO_MORE);
    REQUIRE(rc == FO_OK && ring[0] == 91 && ring[need+1] == 92);
}

static void halo_test(void)
{
    uint32_t hash = 0;
    for (unsigned radius = 0; radius <= 3; ++radius) {
        FoClassicDiffusion d = fo_classic_diffusion_preset(test_pack(), (FoRadius)radius);
        for (unsigned fmt = 0; fmt < 2; ++fmt) {
            for (unsigned w = 2; w <= 50; w += 24) {
                FoFrame f = frame(y, uv, w, w == 2 ? fmt+1 : 51+fmt, 64, (FoFormat)fmt);
                for (unsigned lanes = 1; lanes <= 3; ++lanes) {
                    pattern(&f);
                    clone_frame(&f);
                    reference_halo(&f, d);
                    halo_pass(&f, d, lanes);
                    compare(&f);
                    hash = hash*31 + frame_hash(&f);
                }
            }
            d.threshold = 0;
            d.bloom = d.halation = 255;
        }
    }
    FoFrame f = frame(y, uv, 96, 32, 96, FO_NV16);
    FoClassicDiffusion d = fo_classic_diffusion_preset(test_pack(), FO_STRONG);
    fill(y, d.threshold, f.y.bytes);
    fill(uv, 0, f.uv.bytes);
    clone_frame(&f);
    halo_pass(&f, d, 3);
    compare(&f);
    fill(y, 0, f.y.bytes);
    for (unsigned r = 0; r < f.height; ++r) fill(y+r*96 + 48, 255, 48);
    clone_frame(&f);
    d.bloom = 0;
    halo_pass(&f, d, 3);
    REQUIRE(y[0] == 0 && y[47] > 0 && y[48] == 255);
    REQUIRE(uv[46] > 128 && uv[47] > 0 && uv[47] < 128);
    copy(y, ref_y, f.y.bytes); copy(uv, ref_uv, f.uv.bytes);
    d.halation = 0; d.bloom = 190;
    halo_pass(&f, d, 1);
    REQUIRE(y[0] == 0 && y[47] > 0 && y[48] == 255 && same(uv, ref_uv, f.uv.bytes));
    signature("diffusion-oracle", hash);
}

static void grain_test(void)
{
    FoFrame f = frame(y, uv, 256, 96, 256, FO_NV16);
    FoPass p;
    FoGrain g = {13, 100, 110, 100};
    uint32_t sum[3] = {0}, hashes[3];
    for (unsigned stock = 0; stock < FO_STOCKS; ++stock) {
        unsigned peak = 0;
        for (unsigned i = 0; i < 256; ++i) {
            if (fo_grain_envelope(test_pack(), stock, i) > fo_grain_envelope(test_pack(), stock, peak)) peak = i;
            if (i && i < 119)
                REQUIRE(fo_grain_envelope(test_pack(), stock, i) >= fo_grain_envelope(test_pack(), stock, i-1));
            if (i > 145)
                REQUIRE(fo_grain_envelope(test_pack(), stock, i) <= fo_grain_envelope(test_pack(), stock, i-1));
        }
        REQUIRE(peak >= 119 && peak <= 140 && fo_grain_envelope(test_pack(), stock, peak) >= 254);
        REQUIRE(!fo_grain_envelope(test_pack(), stock, 0) && !fo_grain_envelope(test_pack(), stock, 255));
    }
    REQUIRE(fo_grain_envelope(test_pack(), FO_HP5_400, 64) != fo_grain_envelope(test_pack(), FO_PORTRA_400, 64));
    for (unsigned k = 0; k < 3; ++k) {
        int code = k == 0 ? 24 : k == 1 ? 128 : 231;
        fill(y, code, f.y.bytes); fill(uv, 0, f.uv.bytes);
        REQUIRE(fo_grain_plan(&p, &f, test_pack(), FO_CINESTILL_800T, g) == FO_OK);
        fo_strip_worker(&p, 0, p.count, 0);
        int cov1 = 0, cov12 = 0;
        for (unsigned i = 12; i < f.y.bytes; ++i) {
            int delta = y[i] - code;
            sum[k] += (unsigned)(delta * delta);
            cov1 += delta * (y[i-1]-code);
            cov12 += delta * (y[i-12]-code);
        }
        if (k == 1) {
            REQUIRE(cov1 > cov12 && cov1 > 0);
            fill(ref_uv, 0, f.uv.bytes);
            REQUIRE(!same(uv, ref_uv, f.uv.bytes));
        }
        hashes[k] = frame_hash(&f);
        clone_frame(&f);
        fill(y, code, f.y.bytes); fill(uv, 0, f.uv.bytes);
        reverse_strips(p.count, fo_strip_worker, &p);
        compare(&f);
    }
    REQUIRE(sum[1] > 6*sum[0] && sum[1] > 6*sum[2]);
    signature("grain-variance", fo_crc32(sum, sizeof sum));
    signature("dye-clouds", fo_crc32(hashes, sizeof hashes));
    for (unsigned stock = FO_HP5_400; stock <= FO_TRI_X_400; stock += 2) {
        fill(y, 128, f.y.bytes); fill(uv, 0, f.uv.bytes); clone_frame(&f);
        REQUIRE(fo_grain_plan(&p, &f, test_pack(), stock, g) == FO_OK);
        reverse_strips(p.count, fo_strip_worker, &p);
        REQUIRE(!same(y, ref_y, f.y.bytes) && same(uv, ref_uv, f.uv.bytes));
    }
    /* A decimated NV16 slice uses physical rows, not strip or worker IDs. */
    fill(y, 128, f.y.bytes); fill(uv, 0, f.uv.bytes);
    REQUIRE(fo_grain_plan(&p, &f, test_pack(), FO_EKTAR_100, g) == FO_OK);
    fo_strip_worker(&p, 0, p.count, 0);
    clone_frame(&f);
    fill(y, 128, f.y.bytes); fill(uv, 0, f.uv.bytes);
    for (unsigned k = 0; k < 3; ++k) {
        FoFrame part = frame(y + k*256, uv + k*256, 256, 32, 768, FO_NV16);
        part.row0 = k; part.row_step = 3;
        part.y.bytes = part.uv.bytes = (31*768)+256;
        REQUIRE(fo_grain_plan(&p, &part, test_pack(), FO_EKTAR_100, g) == FO_OK);
        reverse_strips(p.count, fo_strip_worker, &p);
    }
    compare(&f);
}

/* Compare byte/halfword/word NV16 paths on the same physical pixels,
 * with each uncached plane's declared span ending at its last pixel. */
static void grain_edges(void)
{
    enum { H = 17, CAP = 512, GUARD = 16 };
    static uint8_t plane[2][2][CAP] ALIGNED;
    static const uint8_t levels[] = {0, 1, 2, 127, 128, 129, 253, 254, 255, 82, 196};
    static const unsigned widths[] = {2, 4, 6, 8, 10, 14, 16, 18};
    uint32_t hash = 0;
    for (unsigned k = 0; k < ARRAY_LEN(widths); ++k)
        for (unsigned off = 0; off < 16; ++off)
            for (unsigned mode = 0; mode < 4; ++mode) {
                unsigned w = widths[k], h = mode == 0 ? 1 : H;
                unsigned pitch = (w+3) & ~3u;
                unsigned ys = w+mode, cs = w+3*mode;
                FoFrame a = frame(plane[0][0]+GUARD, plane[0][1]+GUARD, w, h, pitch, FO_NV16);
                FoFrame b = {{plane[1][0]+GUARD+(off&3), ys, 0, 0},
                             {plane[1][1]+GUARD+(off>>2), cs, 0, 0},
                             w, h, off, 1+mode, FO_NV16, NULL, NULL};
                a.row0 = b.row0;
                a.row_step = b.row_step;
                FoGrain g = {0xfedcba98u + k*123456789u + off, 100,
                             mode == 1 ? 0 : 200, mode == 2 ? 0 : 200};
                FoPass p;
                FoPlane *ref[] = {&a.y, &a.uv}, *out[] = {&b.y, &b.uv};
                fill(plane, 0xe3, sizeof plane);
                for (unsigned c = 0; c < 2; ++c) {
                    ref[c]->bytes = (h-1)*pitch+w;
                    out[c]->bytes = (h-1)*out[c]->stride+w;
                    REQUIRE(out[c]->data+out[c]->bytes <= plane[1][c]+CAP-GUARD);
                    for (unsigned r = 0; r < h; ++r)
                        for (unsigned x = 0; x < w; ++x)
                            ref[c]->data[r*pitch+x] = out[c]->data[r*out[c]->stride+x] =
                                levels[(r*7+x*3+c*5+k) % ARRAY_LEN(levels)];
                }
                unsigned stock = (k+mode) % FO_STOCKS;
                REQUIRE(fo_grain_plan(&p, &a, test_pack(), stock, g) == FO_OK);
                fo_strip_worker(&p, 0, p.count, 0);
                REQUIRE(fo_grain_plan(&p, &b, test_pack(), stock, g) == FO_OK);
                reverse_strips(p.count, fo_strip_worker, &p);
                for (unsigned c = 0; c < 2; ++c)
                    for (const uint8_t *q = plane[1][c]; q < plane[1][c]+CAP; ++q) {
                        const FoPlane *s = out[c];
                        if (q < s->data || q >= s->data+s->bytes) REQUIRE(*q == 0xe3);
                        else {
                            unsigned o = (unsigned)(q-s->data), x = o % s->stride;
                            REQUIRE(*q == (x < w ? ref[c]->data[(o/s->stride)*pitch+x] : 0xe3));
                        }
                    }
                hash = hash*31 + frame_hash(&b);
            }
    signature("grain-NV16-edges", hash);
}

void test_pixels(void)
{
    lut_test();
    geometry_test();
    halo_test();
    grain_test();
    grain_edges();
}
