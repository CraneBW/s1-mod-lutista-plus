/* Internal S1MB v4 decoder. The card loader has checked the header,
 * dimensions, payload length and CRC before publishing this allocation. */
#ifndef S1_UI_DETAIL_H
#define S1_UI_DETAIL_H
#include "s1_menu_photo_abi.h"

static const uint8_t detail_bytes[] = {3,10,12,16};

/* Pre-index in the scheduled media job. Scan 64 tag bytes per strip.
 * The index is computed here and never read from the external file. */
static int detail_index(S1DetailSource *s, unsigned bytes) {
    if (bytes < S1_DETAIL_MIN || bytes > S1_DETAIL_MAX) return 0;
    unsigned off = 0;
    for (unsigned r=0; r<S1_DETAIL_GROUPS; ++r) {
        if (bytes-off < S1_DETAIL_ROW_MIN) return 0;
        s->offset[r] = off;
        unsigned n = 64;
        for (unsigned j=0; j<64; ++j) {
            unsigned tag = s->data[off+j];
            n += detail_bytes[tag & 3] + detail_bytes[(tag>>2)&3] +
                 detail_bytes[(tag>>4)&3] + detail_bytes[tag>>6];
        }
        if (n > S1_DETAIL_ROW_MAX || n > bytes-off) return 0;
        off += n;
    }
    s->offset[S1_DETAIL_GROUPS] = off;
    return off == bytes;
}

/* Quantize the small palette once, not every selected pixel. Rounded
 * 5:6:5 endpoints keep smooth skies close to the requested luminance. */
static uint16_t detail_pack(unsigned r, unsigned g, unsigned b) {
    return (uint16_t)((((r*31u+127u)/255u)<<11) |
                      (((g*63u+127u)/255u)<<5) | ((b*31u+127u)/255u));
}
static uint16_t detail_rgb(const uint8_t *p) {
    return detail_pack(p[0],p[1],p[2]);
}

static uint32_t detail_expand(unsigned px) {
    unsigned r=px>>11, g=(px>>5)&63u, b=px&31u;
    return ((r<<3 | r>>2)<<24) | ((g<<2 | g>>4)<<16) |
           ((b<<3 | b>>2)<<8) | 255u;
}

static uint32_t detail_mix(unsigned a, unsigned b, unsigned j, unsigned m) {
    unsigned value = (m-j)*a + j*b + (m>>1);
    return m == 3 ? value/3u : value/7u;
}

/* Each row of indices is consumed from its least significant bit. No
 * unaligned loads or reads across the last selector of the last tile. */
static void detail_block(uint16_t *out, const uint8_t *p, unsigned kind, unsigned pitch) {
    uint16_t colors[8];
    colors[0] = detail_rgb(p);
    if (!kind) {
        for (unsigned j=0; j<4; ++j) {
            out[0] = out[1] = out[2] = out[3] = colors[0];
            out += pitch;
        }
        return;
    }
    unsigned bits = kind == 2 ? 3 : 2, mask = (1u<<bits)-1u;
    if (kind == 3) {
        colors[1] = detail_rgb(p+3);
        colors[2] = detail_rgb(p+6);
        colors[3] = detail_rgb(p+9);
        p += 12;
    } else {
        colors[mask] = detail_rgb(p+3);
        for (unsigned i=1; i<mask; ++i)
            colors[i] = detail_pack(detail_mix(p[0], p[3], i, mask),
                                    detail_mix(p[1], p[4], i, mask),
                                    detail_mix(p[2], p[5], i, mask));
        p += 6;
    }
    for (unsigned pair=0; pair<2; ++pair) {
        unsigned idx = p[0] | ((unsigned)p[1]<<8);
        if (bits == 3) idx |= (unsigned)p[2]<<16;
        p += bits;
        for (unsigned row=0; row<2; ++row) {
            for (unsigned k=0; k<4; ++k, idx>>=bits) out[k] = colors[idx & mask];
            out += pitch;
        }
    }
}

/* Decode one band into reusable storage. Never expand the whole frame. */
static int detail_band(S1DetailSource *s, uint32_t bytes, unsigned y, unsigned height) {
    if (!height || height>16 || (y&3) || y+height>S1_DETAIL_H) return 0;
    for (unsigned t=0; t<height; t+=4) {
        unsigned r = (y+t)>>2;
        unsigned pos = s->offset[r], end = s->offset[r+1];
        if (end>bytes || pos>end || end-pos<S1_DETAIL_ROW_MIN || end-pos>S1_DETAIL_ROW_MAX)
            return 0;
        const uint8_t *tags = s->data + pos;
        pos += 64;
        for (unsigned i=0; i<256; ++i) {
            unsigned kind = (tags[i>>2] >> (2*(i&3))) & 3;
            unsigned size = detail_bytes[kind];
            if (end-pos<size) return 0;
            detail_block(s->band + t*S1_DETAIL_W + i*4, s->data+pos, kind, S1_DETAIL_W);
            pos += size;
        }
        if (pos!=end) return 0;
    }
    return 1;
}
/* A vertical strip keeps the exact 682 / 512 filter on every column.
 * Walk each compressed row forward once using the unused legacy tile
 * workspace for cursors. The RGB565 band and column have the same size. */
enum { DETAIL_COLUMN_W=32, DETAIL_COLUMNS=S1_DETAIL_W/DETAIL_COLUMN_W };
_Static_assert(DETAIL_COLUMN_W*S1_DETAIL_H==S1_DETAIL_W*S1_MENU_PHOTO_BAND,
               "shared column workspace");

static int detail_column(S1DetailSource *s, unsigned bytes, unsigned col, uint32_t *next) {
    for (unsigned r=0;r<S1_DETAIL_GROUPS;++r) {
        unsigned start=s->offset[r], end=s->offset[r+1];
        if (end>bytes || start>end || end-start<S1_DETAIL_ROW_MIN) return 0;
        unsigned pos=col ? next[r] : start+64;
        if (pos<start+64 || pos>end) return 0;
        const uint8_t *tags=s->data + start + 2*col;
        unsigned kinds=tags[0] | ((unsigned)tags[1]<<8);
        for (unsigned x=0; x<DETAIL_COLUMN_W; x+=4, kinds>>=2) {
            unsigned kind=kinds&3, size=detail_bytes[kind];
            if (end-pos<size) return 0;
            detail_block(s->band+r*4*DETAIL_COLUMN_W+x,s->data+pos,kind,DETAIL_COLUMN_W);
            pos+=size;
        }
        if (col+1==DETAIL_COLUMNS && pos!=end) return 0;
        next[r]=pos;
    }
    return 1;
}
#endif
