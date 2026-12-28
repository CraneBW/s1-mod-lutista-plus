/* Host metrology, independent full-grid Gaussian oracle and PB3 cases.
 * No oracle arrays exist in the embedded module. */
#include "fixture.h"
#include "film_internal.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define PIXELS (6000*4000)
static uint8_t y[PIXELS] ALIGNED, uv[PIXELS] ALIGNED;
static uint8_t work[MAX_WORK] ALIGNED;

static unsigned clip_index(int x, unsigned n)
{
    return x < 0 ? 0 : (unsigned)x >= n ? n-1 : (unsigned)x;
}

static unsigned energy(const FoLabHalo *h, unsigned code)
{
    int v = (int)h->settings.pack->image->common.linear[code] - (int)h->threshold, k = (int)h->knee;
    if (v < -k) return 0;
    if (v >= k) return (unsigned)v;
    return (unsigned)((v+k)*(v+k) + 2*k)/(4*(unsigned)k);
}

/* Full-plane source reconstruction: clamped apron, no ring and no strip
 * schedule. Vertical then horizontal to match integer rounding locations. */
static void oracle(unsigned w, unsigned height, unsigned compact, unsigned level)
{
    FoFrame f = frame(y, uv, w, height, w, FO_NV16);
    pattern(&f);
    fill(uv, 0, f.uv.bytes);
    FoLabDiffusion d = fo_lab_diffusion_preset(test_pack(), (FoRadius)level);
    d.compact = compact;
    FoLabHalo h;
    REQUIRE(fo_lab_halo_init(&h, &f, d, 3, work, sizeof work) == FO_OK);
    unsigned cols = h.width, rows = h.height, step = 1u << h.shift;
    unsigned n = cols*rows;
    uint16_t *full = calloc(5*n, sizeof *full);
    REQUIRE(full);
    uint16_t *tmp = full+n;
    for (unsigned j = 0; j < rows; ++j) {
        for (unsigned i = 0; i < cols; ++i) {
            unsigned sum = 0;
            for (unsigned t = 0; t < step; ++t)
                for (unsigned x = 0; x < step; ++x) {
                    unsigned row = clip_index((int)(j*step+t), height);
                    unsigned col = clip_index((int)(i*step+x), w);
                    sum += energy(&h, y[row*w+col]);
                }
            full[j*cols+i] = (uint16_t)((sum + step*step/2)/(step*step));
        }
    }
    for (unsigned k = 0; k < 3; ++k) {
        int r = h.radius[k];
        unsigned total = 0;
        for (int i = -r; i <= r; ++i) total += h.weight[k][abs(i)];
        REQUIRE(total == 16384);
        for (unsigned i = 0; i < n; ++i) {
            unsigned s = 0;
            for (int a = -r; a <= r; ++a)
                s += full[clip_index((int)(i/cols)+a, rows)*cols+i%cols]*h.weight[k][abs(a)];
            tmp[i] = (uint16_t)((s + 8192)/16384);
        }
        for (unsigned i = 0; i < n; ++i) {
            unsigned s = 0;
            for (int a = -r; a <= r; ++a)
                s += tmp[i/cols*cols + clip_index((int)(i%cols)+a, cols)]*h.weight[k][abs(a)];
            full[(k+2)*n+i] = (uint16_t)((s + 8192)/16384);
        }
    }
    FoResult rc;
    do {
        unsigned before = h.filtered;
        rc = fo_lab_halo_step(&h, reverse_strips);
        if (h.filtered != before) {
            REQUIRE(h.filtered == before+1);
            for (unsigned k = 0; k < 3; ++k) {
                uint16_t *line = h.psf + (k*h.psf_rows + before%h.psf_rows)*cols;
                REQUIRE(same(line, full+(k+2)*n+before*cols, cols*2));
            }
        }
    } while (rc == FO_MORE);
    REQUIRE(rc == FO_OK && h.filtered == rows && h.progress == 100);
    free(full);
}

/* Line-spread measurement before the direct-component subtraction. Each
 * source row is identical, so any retained y is the same convolution. */
static double profile[6000];

static void run(FoFrame *f, unsigned lab, unsigned bloom_only)
{
    FoResult rc;
    if (lab) {
        FoLabDiffusion d = fo_lab_diffusion_preset(test_pack(), FO_MEDIUM);
        FoLabHalo h;
        if (bloom_only) d.halation = 0;
        REQUIRE(fo_lab_halo_init(&h, f, d, 3, work, sizeof work) == FO_OK);
        do { rc = fo_lab_halo_step(&h, NULL); } while (rc == FO_MORE);
        for (unsigned x = 0; x < f->width; ++x) {
            int pos = (int)(((x*64+32) >> h.shift) + 32);
            double response = 0;
            for (unsigned k = 0; k < 2; ++k) {
                const uint16_t *a = h.psf + (k*h.psf_rows+(h.height-1)%h.psf_rows)*h.width;
                for (int i = 0; i < 4; ++i) {
                    unsigned col = clip_index(pos/64 - 2 + i, h.width);
                    response += (k ? 86. : 170.) * a[col] * h.settings.pack->image->common.cubic[pos%64][i];
                }
            }
            profile[x] = response;
        }
    } else {
        FoClassicDiffusion d = fo_classic_diffusion_preset(test_pack(), FO_MEDIUM);
        FoClassicHalo h;
        if (bloom_only) d.halation = 0;
        REQUIRE(fo_classic_halo_init(&h, f, d, 3, work, sizeof work) == FO_OK);
        do { rc = fo_classic_halo_step(&h, NULL); } while (rc == FO_MORE);
        for (unsigned x = 0; x < f->width; ++x)
            profile[x] = h.ring[((f->height-1)%h.ring_rows)*f->width+x];
    }
    REQUIRE(rc == FO_OK);
}

static double red_blue(const uint8_t *p)
{
    return 1.402*fo_signed(p[1]) - 1.772*fo_signed(p[0]);
}

typedef struct {
    double half_width, edge_radius, jump, fwhm;
} Spread;

static Spread measure(unsigned w, unsigned height, unsigned lab)
{
    FoFrame f = frame(y, uv, w, height, w, FO_NV16);
    /* A neutral vertical slit at 0.2% of the short dimension and a separate
     * broad white step. Sample on the axis at full output resolution. */
    unsigned slit = (w/3)&~15u, line = ((height + 500) / 1000)*2;
    unsigned edge = (3*w/4)&~15u;
    for (unsigned r = 0; r < height; ++r) {
        uint8_t *p = y + r*w;
        fill(p, 18, w);
        fill(p, 0, w/12);
        fill(p+slit, 249, line);
        fill(p+edge, 249, w-edge);
    }
    fill(uv, 0, f.uv.bytes);
    run(&f, lab, 0);
    const uint8_t *c = uv + height/2*w, *l = y + height/2*w;
    REQUIRE(l[0] == 0 && !c[0] && !c[1] && l[slit/2] == 18 && l[w-1] == 249);
    double peak = 0, rb = red_blue(c+edge-2);
    for (unsigned i = slit/2; i < slit*3/2; i += 2)
        if (red_blue(c+i) > peak) peak = red_blue(c+i);
    REQUIRE(peak > 1 && rb > 10);
    unsigned left = slit, right = slit, radius = 0, jump = 0, changes = 0;
    for (unsigned i = slit/2; i < slit*3/2; i += 2) {
        if (red_blue(c+i) < peak*.5) continue;
        if (i < left) left = i;
        if (i > right) right = i;
    }
    /* Dark-side edge spread. Exclude the actual 18->249 discontinuity. */
    for (unsigned i = edge-w/8; i < edge; ++i) {
        if (red_blue(c+(i&~1u)) >= 3 && !radius) radius = edge-i;
        unsigned diff = (unsigned)abs((int)l[i] - l[i-1]);
        if (diff > jump) jump = diff;
        if (diff) ++changes;
        REQUIRE(l[i]+1 >= l[i-1]);
    }
    unsigned envelope = right-left+2;
    REQUIRE(radius && envelope >= line);
    unsigned p = slit, q = slit;
    for (unsigned i = slit/2; i < slit*3/2; ++i) if (profile[i] > profile[p]) p = i;
    double half = profile[p]*.5;
    q = p;
    while (p && profile[p] >= half) --p;
    while (q < w-1 && profile[q] >= half) ++q;
    REQUIRE(p && q < w-1);
    double fwhm = (q-p) - (half-profile[p])/(profile[p+1]-profile[p]) -
                  (half-profile[q])/(profile[q-1]-profile[q]);
    printf("spread %ux%u %s slit=%u FWHM=%.2f (%.3f%%) W50=%u (%.3f%%)"
           " RB_edge=%.3f RB3_radius=%u (%.3f%%) max_dY=%u levels=%u black=%u\n",
           w, height, lab ? "Lab" : "Classic", line, fwhm, 100.*fwhm/height,
           envelope, 100.0*envelope/height, rb, radius, 100.0*radius/height, jump, changes+1, l[0]);
    return (Spread){(double)envelope/height, (double)radius/height, jump, fwhm/height};
}

static void neutral(void)
{
    FoFrame f = frame(y, uv, 1280, 854, 1280, FO_NV16);
    for (unsigned r = 0; r < f.height; ++r) {
        fill(y+r*f.width, 0, 640);
        fill(y+r*f.width+640, 246, 640);
    }
    fill(uv, 0, f.uv.bytes);
    run(&f, 1, 1);
    for (unsigned i = 0; i < f.uv.bytes; ++i) REQUIRE(!uv[i]);
    REQUIRE(y[0] == 0 && y[639] > 0 && y[640] < 246 && y[1279] == 246);
    unsigned spread = 0;
    for (unsigned i = 0; i < 640; ++i) spread += y[i] > 0;
    printf("neutral Lab bloom width=%u dark=%u core_edge=%u flat_white=%u UV=0\n",
           spread, y[0], y[640], y[1279]);
    FoLabDiffusion d = fo_lab_diffusion_preset(test_pack(), FO_MEDIUM);
    FoLabHalo h;
    REQUIRE(fo_lab_halo_init(&h, &f, d, 1, work, sizeof work) == FO_OK);
    unsigned e = energy(&h, d.threshold);
    REQUIRE(e && energy(&h, d.threshold-1) < e && energy(&h, d.threshold+1) > e);
    REQUIRE(!energy(&h, 0));
}

static void fallback(void)
{
    FoFrame f = frame(y, uv, 6000, 4000, 6000, FO_NV16);
    FoJob job = {0};
    FoOptions o;
    REQUIRE(fo_options_default(&o, test_pack()) == FO_OK);
    fo_ui_enable(&o, 1, 1);
    o.lab = fo_lab_diffusion_preset(test_pack(), FO_STRONG);
    reset_heap(ROUND64(FO_LUT_BYTES(33)), ROUND64(FO_LUT_BYTES(33)));
    REQUIRE(fo_develop_begin(&job, &o, FO_DARKROOM_DEVELOP, &f, &services) == FO_FALLBACK_33);
    REQUIRE(job.options.lab.compact && job.bytes == ROUND64(FO_LUT_BYTES(33)));
    REQUIRE(fo_ui_back(&job) && fo_develop_step(&job) == FO_CANCELLED && !heap.in_use);
}

int main(void)
{
    oracle(2, 1, 0, FO_MEDIUM);
    oracle(122, 97, 0, FO_SUBTLE);
    oracle(126, 101, 1, FO_MEDIUM);
    oracle(1282, 853, 0, FO_STRONG);
    /* Large grid pitch exercises partially accumulated input cells. */
    oracle(1350, 1345, 1, FO_STRONG);
    puts("PASS full-grid vs rolling 3-scale PSF: 0 LSB");
    Spread quick = measure(1280, 854, 0), preview = measure(1280, 854, 1);
    Spread compact = measure(6000, 3368, 1), full = measure(6000, 4000, 1);
    Spread small = measure(6000, 4000, 0);
    REQUIRE(preview.edge_radius > quick.edge_radius && full.edge_radius > 5*small.edge_radius);
    REQUIRE(full.half_width > 3*small.half_width && preview.jump < quick.jump);
    REQUIRE(fabs(full.edge_radius-preview.edge_radius) < .003);
    REQUIRE(fabs(full.edge_radius-compact.edge_radius) < .003);
    REQUIRE(fabs(full.half_width-preview.half_width) < .004);
    REQUIRE(fabs(full.fwhm-preview.fwhm) < .002 && fabs(full.fwhm-compact.fwhm) < .002);
    neutral();
    fallback();
    puts("PASS resolution-scaled linear PSF, neutral bloom, compact PB3 fallback");
    return 0;
}
