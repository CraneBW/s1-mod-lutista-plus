#include "film_internal.h"

FoResult fo_look_default(FoLook *l, const FoPack *pack, unsigned stock, unsigned spectral)
{
    if (!l) return FO_INVALID;
    fo_zero(l, sizeof *l);
    const FoFilm *f = fo_pack_film(pack, stock);
    if (!f) return fo_pack_count(pack) ? FO_INVALID : FO_PACK_MISSING;
    l->pack = pack;
    l->preset = (int32_t)stock;
    l->spectral = spectral;
    l->strength = f->recipe[0];
    l->ev10 = f->recipe[1];
    l->contrast = f->recipe[2];
    l->saturation = f->recipe[3];
    l->warmth = f->recipe[4];
    l->tint = f->recipe[5];
    l->roll = f->recipe[6];
    l->lift = f->recipe[7];
    l->kelvin = f->kelvin;
    l->shutter_us = f->shutter_us;
    l->dir = f->dir;
    return fo_look_valid(l) ? FO_OK : FO_INVALID;
}

int fo_look_valid(const FoLook *l)
{
    return l && (unsigned)l->preset < fo_pack_count(l->pack) && (unsigned)l->strength <= 100 &&
        l->ev10 >= -20 && l->ev10 <= 20 && !(l->ev10 % 5) &&
        l->contrast >= -3 && l->contrast <= 3 && l->saturation >= -3 && l->saturation <= 3 &&
        l->warmth >= -3 && l->warmth <= 3 && l->tint >= -3 && l->tint <= 3 &&
        (unsigned)l->roll <= 2 && (unsigned)l->lift <= 3 && l->spectral <= 1 &&
        l->kelvin >= 2500 && l->kelvin <= 10000 && l->shutter_us && l->shutter_us <= 240000000 &&
        l->dir <= 200 &&
        (l->spectral || (l->kelvin == fo_film(l)->kelvin && l->shutter_us == fo_film(l)->shutter_us &&
                         l->dir == fo_film(l)->dir));
}

FoResult fo_band(const FoPack *pack, unsigned stock, unsigned band, uint16_t basis[3],
                 uint16_t sensitivity[3], uint16_t dye[3])
{
    if (!fo_pack_count(pack)) return FO_PACK_MISSING;
    if (stock >= pack->count || band >= FO_BANDS || !basis || !sensitivity || !dye)
        return FO_INVALID;
    for (unsigned i = 0; i < 3; ++i) {
        basis[i] = pack->image->common.basis[band][i];
        sensitivity[i] = pack->image->films[stock].sense[i][band];
        dye[i] = pack->image->common.dyes[i][band];
    }
    return FO_OK;
}

static unsigned lerp(unsigned a, unsigned b, unsigned t) /* Q12 */
{
    return (a * (4096 - t) + b * t + 2048) >> 12;
}

FoResult fo_reciprocity(const FoPack *pack, unsigned stock, uint32_t shutter_us, uint32_t out_q16[3])
{
    if (!fo_pack_count(pack)) return FO_PACK_MISSING;
    if (!out_q16 || stock >= pack->count) return FO_INVALID;
    const uint32_t *times = pack->image->common.times_ms;
    const FoFilm *film = &pack->image->films[stock];
    unsigned ms = fo_min(shutter_us / 1000, 240000);
    if (ms < 250) ms = 250;
    unsigned i = 0;
    while (ms > times[i+1]) ++i;
    unsigned t = ((ms - times[i]) << 12) / (times[i+1] - times[i]);
    for (unsigned k = 0; k < 3; ++k)
        out_q16[k] = lerp(film->reciprocity[i][k],
                         film->reciprocity[i+1][k], t);
    return FO_OK;
}

/* Factor the 31-band integral once per CCT anchor (cli/make_rom.py), then mix
 * the two illuminants. No per-node spectrum, exp/log call or float path. */
static void prepare_spectral(FoBaker *b)
{
    unsigned k = b->look.kelvin, a = 0;
    const uint16_t *temperatures = b->look.pack->image->common.temperatures;
    const FoFilm *film = fo_film(&b->look);
    while (k > temperatures[a+1]) ++a;
    unsigned t = ((k - temperatures[a]) << 12) /
                 (temperatures[a+1] - temperatures[a]);
    for (unsigned i = 0; i < 3; ++i)
        for (unsigned j = 0; j < 3; ++j)
            b->response[i][j] = (uint16_t)lerp(film->folded[a][i][j],
                                              film->folded[a+1][i][j], t);
    fo_reciprocity(b->look.pack, b->look.preset, b->look.shutter_us, b->reciprocity);
}

FoResult fo_baker_init(FoBaker *b, const FoLook *l, uint32_t edge,
                       uint32_t *nodes, size_t capacity)
{
    if (l && !fo_pack_count(l->pack)) return FO_PACK_MISSING;
    if (!b || !fo_look_valid(l) || !fo_edge(edge) || !nodes || ((uintptr_t)nodes & 3u) ||
        capacity < FO_LUT_BYTES(edge) || (uintptr_t)nodes > UINTPTR_MAX - FO_LUT_BYTES(edge) ||
        fo_overlap(nodes, FO_LUT_BYTES(edge), b, sizeof *b) ||
        fo_overlap(nodes, FO_LUT_BYTES(edge), l->pack->image, FO_PACK_BYTES(l->pack->count))) return FO_INVALID;
    b->look = *l;
    b->nodes = nodes;
    b->edge = edge;
    b->index = 0;
    if (l->spectral) prepare_spectral(b);
    else fo_prepare_classic(b);
    return FO_OK;
}

/* Q8 code -> Q15 linear scene RGB. */
static unsigned scene(const uint16_t *table, int x)
{
    unsigned code = (unsigned)fo_clip(x, 255 << 8);
    unsigned i = code >> 8;
    if (i == 255) return 32768;
    return lerp(table[i], table[i+1], (code & 255) << 4);
}

/* D-logE: log2 of Q15 light by normalization + 8-bit mantissa table,
 * then interpolate the integrated toe, line and shoulder in 1/8 stops. */
static int density(const uint16_t *logarithm, unsigned light, const uint16_t *curve, int ev10)
{
    if (!light) return 0;
    unsigned shift = (unsigned)__builtin_clz(light);
    unsigned frac = ((light << shift) >> 15) - 65536u;
    unsigned i = frac >> 8;
    int log_e = (16 - (int)shift) * 4096 + ev10 * 4096 / 10 +
                (int)lerp(logarithm[i], logarithm[i+1], (frac & 255) << 4);
    if (log_e <= -7 * 4096) return 0;
    if (log_e >= 4096) return 4096;
    unsigned x = (unsigned)(log_e + 7 * 4096);
    return (int)lerp(curve[x >> 9], curve[(x >> 9)+1], (x & 511) << 3);
}

static int print_code(const uint16_t *lut, int d)
{
    if (d <= 0) return 0;
    if (d >= 4096) return 255 << 8;
    return (int)lerp(lut[d >> 5], lut[(d >> 5)+1], (d & 31) << 7);
}

/* Q8 mix before quantization. Keep two fractional bits in Y and three
 * each in U,V at 65³. Direct references remain unquantized to the last
 * rounding to display codes, independent of the baker's selected edge. */
static unsigned mix(int original, int code_q8, int strength, unsigned fraction)
{
    int target = fo_clip(code_q8, 255 << 8);
    unsigned q8 = (unsigned)(original*256*(100-strength) + target*strength + 50) / 100;
    return (q8 + (128u >> fraction)) >> (8-fraction);
}

static uint32_t finish(const FoLook *l, int y, int cb, int cr, const int rgb[3], int fine)
{
    int lum = (4899 * rgb[0] + 9617 * rgb[1] + 1868 * rgb[2] + 8192) >> 14;
    int light = (lum - 32768) * (100 + l->contrast * 12) / 100 + 32768;
    int shoulder = fo_clip((light - 160 * 256) / 95, 256);
    int shadow = fo_clip((32768 - light) / 128, 256);
    light += l->lift * 6 * shadow - (l->roll * 15 * shoulder * shoulder + 128) / 256;
    int u = 32768, v = 32768;
    if (!fo_mono(fo_film(l))) {
        u += (rgb[2] - lum) * (5 + l->saturation) * 200 / 1772;
        v += (rgb[0] - lum) * (5 + l->saturation) * 200 / 1402;
        u += (2 * l->tint - 4 * l->warmth) * 256;
        v += (2 * l->tint + 4 * l->warmth) * 256;
    }
    if (fine) {
        unsigned a = mix(y, light, l->strength, 2);
        unsigned b = mix(cb, u, l->strength, 3);
        unsigned c = mix(cr, v, l->strength, 3);
        unsigned sub = (a & 3) | ((b & 7) << 2) | ((c & 7) << 5);
        return (a >> 2) | ((b >> 3) << 8) | ((c >> 3) << 16) | (sub << 24);
    }
    return mix(y, light, l->strength, 0) | (mix(cb, u, l->strength, 0) << 8) |
           (mix(cr, v, l->strength, 0) << 16);
}

static uint32_t point(const FoBaker *b, uint8_t y, uint8_t cb, uint8_t cr, int fine)
{
    if (!b) return 0;
    const FoLook *l = &b->look;
    if (!l->spectral) return fo_classic(b, y, cb, cr);
    const FoFilm *film = fo_film(l);
    const FoCommon *common = &l->pack->image->common;
    int u = cb - 128, v = cr - 128, d[3], rgb[3];
    unsigned red = scene(common->linear, 256*y + 359*v);
    unsigned green = scene(common->linear, 256*y - 88*u - 183*v);
    unsigned blue = scene(common->linear, 256*y + 454*u);
    for (unsigned i = 0; i < 3; ++i) {
        const uint16_t *w = b->response[i];
        unsigned linear = (w[0]*red + w[1]*green + w[2]*blue + 4096) >> 13;
        unsigned light = (unsigned)(((uint64_t)linear * b->reciprocity[i] + 32768) >> 16);
        d[i] = density(common->log2_q12, light, film->dlog[i], l->ev10);
    }
    int level = (871*d[0] + 2929*d[1] + 296*d[2] + 2048) >> 12;
    int activity = (level * (4096 - level) + 512) >> 10;
    for (unsigned i = 0; i < 3; ++i) {
        const int16_t *m = film->coupling[i];
        int residual = m[0]*d[0] + m[1]*d[1] + m[2]*d[2];
        int dir = residual * (int)l->dir / 409600;
        int bias = (film->profile.shadows[i] * fo_clip(4096 - 2*level, 4096) +
                    film->profile.highlights[i] * fo_clip(2*level - 2048, 4096)) / 4096;
        rgb[i] = print_code(film->print[i], d[i] + activity * (dir + bias) / 4096);
    }
    return finish(l, y, cb, cr, rgb, fine);
}

uint32_t fo_color_point(const FoBaker *b, uint8_t y, uint8_t cb, uint8_t cr)
{
    if (!b || !fo_pack_film(b->look.pack, b->look.preset)) return 0;
    return point(b, y, cb, cr, 0);
}

FoResult fo_baker_step(FoBaker *b)
{
    if (!b || !b->nodes || !fo_edge(b->edge)) return FO_INVALID;
    if (!fo_pack_count(b->look.pack)) return FO_PACK_MISSING;
    unsigned n = b->edge, sh = fo_shift(n), total = FO_NODE_COUNT(n);
    if (b->index > total) return FO_INVALID;
    unsigned end = fo_min(b->index + FO_BAKE_CHUNK, total);
    unsigned y = b->index % n, u = b->index / n % n, v = b->index / (n*n);
    while (b->index < end) {
        b->nodes[b->index++] = point(b, fo_min(y << sh, 255), fo_min(u << sh, 255),
                                    fo_min(v << sh, 255), n == 65);
        if (++y == n) {
            y = 0;
            if (++u == n) { u = 0; ++v; }
        }
    }
    return end == total ? FO_OK : FO_MORE;
}

FoResult fo_extract17(const uint32_t *src, unsigned n, uint32_t *out)
{
    if (!src || !out || !fo_edge(n) ||
        fo_overlap(src, FO_LUT_BYTES(n), out, FO_LUT_BYTES(17))) return FO_INVALID;
    unsigned step = (n-1) >> 4;
    for (unsigned v = 0; v < n; v += step)
        for (unsigned u = 0; u < n; u += step)
            for (unsigned y = 0; y < n; y += step) {
                uint32_t z = src[(v*n + u)*n + y];
                unsigned sub = z >> 24;
                *out++ = (z & 0xffffff) + ((sub >> 1) & 1) +
                         ((sub & 16) << 4) + ((sub & 128) << 9);
            }
    return FO_OK;
}
