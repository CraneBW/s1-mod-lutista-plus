/* Adapted from features/film_sim/film_sim_color.c. Keep the original
 * strength mix, binary32 evaluation order and stock numbering for the
 * classic 17^3 fallback and the even sub-lattice of the classic 33^3. */
#include "film_internal.h"

static float unit(float x)
{
    return x < 0 ? 0 : x > 1 ? 1 : x;
}

/* Binary32, positive normal inputs only. Reduce log to 2 atanh(t), |t| <= 1/3.
 * These bounded functions keep the configuration task independent of libm. */
typedef union { float f; uint32_t u; } FloatBits;

static float log_stops(float x)
{
    FloatBits v = {x};
    int exponent = (int)(v.u >> 23) - 127;
    v.u = (v.u & 0x7fffffu) | 0x3f800000u;
    float t = (v.f - 1) / (v.f + 1), z = t * t;
    float p = 1 + z * (1/3.f + z * (1/5.f + z * (1/7.f + z *
              (1/9.f + z * (1/11.f + z / 13.f)))));
    return exponent + 2.88539008f * t * p;
}

static float gain(float ev)
{
    int whole = (int)(ev + (ev < 0 ? -0.5f : 0.5f));
    FloatBits scale = {.u = (uint32_t)(whole + 127) << 23};
    float t = (ev - whole) * 0.69314718f;
    float p = 1 + t * (1 + t * (0.5f + t * (1/6.f + t * (1/24.f +
              t * (1/120.f + t * (1/720.f + t / 5040.f))))));
    return scale.f * p;
}

static float linear(float v)
{
    return v <= 0.04045f ? v / 12.92f : gain(2.4f * log_stops((v + 0.055f) / 1.055f));
}

static float encoded(float v)
{
    return v <= 0.0031308f ? 12.92f * v : 1.055f * gain(log_stops(v) / 2.4f) - 0.055f;
}

/* Integral of a continuous slope: rising toe, constant gamma, falling shoulder.
 * The log-exposure axis and integrated area are both in Q12 stops. */
static float layer_density(const FoCurve *c, float light, float area)
{
    if (light <= 0) return 0;
    float x = 4096 * log_stops(light);
    if (x <= c->toe) return 0;
    if (x >= c->limit) return 1;
    if (x < c->knee) {
        float t = x - c->toe;
        return t * t / (2 * (c->knee - c->toe) * area);
    }
    if (x > c->shoulder) {
        float t = c->limit - x;
        return 1 - t * t / (2 * (c->limit - c->shoulder) * area);
    }
    return (x - 0.5f * (c->toe + c->knee)) / area;
}

static int16_t q7(float normalized)
{
    float x = normalized * (255 * 128);
    return (int16_t)(x + (x < 0 ? -0.5f : 0.5f));
}

static void bake_node(int16_t dst[4], const FoProfile *p, float r, float g, float b)
{
    float d[3], white[3], rgb[3];
    for (unsigned i = 0; i < 3; ++i) {
        const FoCurve *c = &p->curve[i];
        const int16_t *s = p->sensitivity[i];
        float area = (c->limit + c->shoulder - c->knee - c->toe) * 0.5f;
        float light = (r * s[0] + g * s[1] + b * s[2]) / 4096;
        d[i] = layer_density(c, light, area);
        white[i] = area * c->gamma / (4096.f * 4096);
    }
    float level = (871 * d[0] + 2929 * d[1] + 296 * d[2]) / 4096;
    float activity = 4 * level * (1 - level);
    for (unsigned i = 0; i < 3; ++i) {
        float dir = p->inhibition[i][0] * (d[i] - d[(i+1)%3])
                  + p->inhibition[i][1] * (d[i] - d[(i+2)%3]);
        float bias = p->shadows[i] * unit(1 - 2 * level)
                   + p->highlights[i] * unit(2 * level - 0.5f);
        float density = unit(d[i] + activity * (dir + bias) / 4096);
        rgb[i] = encoded((gain(white[i] * density) - 1) / (gain(white[i]) - 1));
    }

    /* BT.601 is linear in encoded RGB: fuse it into the cube, before rounding. */
    float y = 0.299f * rgb[0] + 0.587f * rgb[1] + 0.114f * rgb[2];
    dst[0] = q7(y);
    dst[1] = q7((rgb[2] - y) / 1.772f);
    dst[2] = q7((rgb[0] - y) / 1.402f);
    dst[3] = q7(activity * activity * p->grain / 4096);
}

static unsigned blend(int input, float developed, int strength)
{
    int out = (int)(developed + 0.5f);
    out = out < 0 ? 0 : out > 255 ? 255 : out;
    return (unsigned)(input * (100 - strength) + out * strength + 50) / 100;
}

void fo_prepare_classic(FoBaker *b)
{
    const FoProfile *p = &fo_film(&b->look)->profile;
    int mired = 1000000 / (int)b->look.kelvin - 1000000 / p->kelvin;
    float ev = b->look.ev10 * 0.1f;
    b->gain[0] = gain(ev + mired * (15.f / 4096));
    b->gain[1] = gain(ev);
    b->gain[2] = gain(ev - mired * (30.f / 4096));
}

uint32_t fo_classic(const FoBaker *state, int y, int u, int v)
{
    const FoLook *l = &state->look;
    const FoProfile *p = &fo_film(l)->profile;
    float red = state->gain[0], green = state->gain[1], blue = state->gain[2];
    int cb = u - 128, cr = v - 128;
    int16_t q[4];
    bake_node(q, p, red * linear(unit((y + 1.402f * cr) / 255)),
              green * linear(unit((y - .344136f * cb - .714136f * cr) / 255)),
              blue * linear(unit((y + 1.772f * cb) / 255)));
    float light = (q[0] / 128.f - 128) * (1 + l->contrast * .12f) + 128;
    float shoulder = unit((light - 160) / 95);
    light += l->lift * 6 * unit(1 - light / 128) - l->roll * 15 * shoulder * shoulder;
    float sat = (1 + l->saturation * .2f) / 128;
    float b = 128 + q[1] * sat - 4 * l->warmth + 2 * l->tint;
    float r = 128 + q[2] * sat + 4 * l->warmth + 2 * l->tint;
    return blend(y, light, l->strength) |
        (blend(cb + 128, b, l->strength) << 8) |
        (blend(cr + 128, r, l->strength) << 16);
}
