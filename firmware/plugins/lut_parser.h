/* F3 streaming LUT codec. The ARM plugin compiles only the small SDK
 * client. S1_DK.BIN and standalone codec fixtures compile the decoder.
 * There is no full text file allocation or media access in photo lanes. */
#ifndef S1_LUT_PARSER_H
#define S1_LUT_PARSER_H

#include <stdint.h>
#include "s1_imaging_abi.h"
#include "lut_math.h"
#include "lut_smp_pool.h"

#define S1_LUT_IO_CHUNK   4096u
#define S1_LUT_BATCH_IO   16384u /* bounded uncached I/O page */
#define LUT_ERR_NO_CACHE  (-6)
#define LUT_ERR_CACHE_WR  (-7)

typedef void (*s1_lut_prog_cb_fn)(uint32_t phase_pct, void *ctx);

enum {
    S1_LUT_FMT_S1L  = 0u,
    S1_LUT_FMT_VLT  = 1u,
    S1_LUT_FMT_CUBE = 2u,
};

typedef struct S1LutCatalogEntry {
    char    fname[64];  /* Filename inside <DRV>:\LUT\ (FAT32 8.3 or exFAT long <=63 chars) */
    uint8_t drv;        /* 0='A', 1='B' */
    uint8_t fmt;        /* S1_LUT_FMT_* */
    uint8_t style;      /* S1StyleId parsed from header / #LUMIXPHOTOSTYLE */
    uint8_t needs_rebuild;
    char    title[32];  /* Display title (UTF-8, up to ~10 CJK chars) */
} S1LutCatalogEntry;

static inline char lut_to_upper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static inline int lut_str_ieq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (lut_to_upper(*a) != lut_to_upper(*b)) return 0;
        a++; b++;
    }
    return (*a == '\0' && *b == '\0');
}

static inline void lut_str_copy(char *dst, uint32_t cap, const char *src) {
    if (!dst || cap == 0u) return;
    if (!src) { dst[0] = '\0'; return; }
    uint32_t i = 0u;
    while (src[i] && i + 1u < cap) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

static inline int lut_detect_fmt(const char *fname) {
    if (!fname) return -1;
    const char *dot = 0;
    for (const char *p = fname; *p; ++p)
        if (*p == '.') dot = p;
    if (!dot || dot == fname) return -1;
    if (lut_str_ieq(dot, ".S1L") || lut_str_ieq(dot, ".S5L")) return (int)S1_LUT_FMT_S1L;
    if (lut_str_ieq(dot, ".VLT")) return (int)S1_LUT_FMT_VLT;
    if (lut_str_ieq(dot, ".CUB") || lut_str_ieq(dot, ".CUBE")) return (int)S1_LUT_FMT_CUBE;
    return -1;
}

static inline uint32_t lut_crc32_update(uint32_t crc, const uint8_t *buf, uint32_t len) {
    static const uint32_t tab[16] = {
        0x00000000u, 0x1db71064u, 0x3b6e20c8u, 0x26d930acu,
        0x76dc4190u, 0x6b6b51f4u, 0x4db26158u, 0x5005713cu,
        0xedb88320u, 0xf00f9344u, 0xd6d6a3e8u, 0xcb61b38cu,
        0x9b64c2b0u, 0x86d3d2d4u, 0xa00ae278u, 0xbdbdf21cu
    };
    for (uint32_t i = 0u; i < len; ++i) {
        crc ^= buf[i];
        crc = (crc >> 4) ^ tab[crc & 15u];
        crc = (crc >> 4) ^ tab[crc & 15u];
    }
    return crc;
}

static inline uint32_t lut_crc32_buf(const uint8_t *buf, uint32_t len) {
    return ~lut_crc32_update(0xFFFFFFFFu, buf, len);
}

static inline void lut_build_path(char *out, uint32_t cap, uint8_t drv,
                                  const char *subdir, const char *fname) {
    uint32_t p = 0u;
    if (cap < 10u) return;
    out[p++] = (drv == 1u) ? 'B' : ((drv == 2u) ? 'C' : 'A');
    out[p++] = ':';
    out[p++] = '\\';
    out[p++] = 'L'; out[p++] = 'U'; out[p++] = 'T'; out[p++] = '\\';
    if (subdir && subdir[0]) {
        for (const char *s = subdir; *s && p + 2u < cap; ++s) out[p++] = *s;
        out[p++] = '\\';
    }
    if (fname) {
        for (const char *s = fname; *s && p + 1u < cap; ++s) out[p++] = *s;
    }
    out[p] = '\0';
}

/* Deterministic FAT32 8.3 cache filename: 4 alnum chars + 4-hex hash + .S1L */
static inline void lut_make_cache_name(const char *src_fname, uint8_t fmt, char out[16]) {
    static const char k_hex[] = "0123456789ABCDEF";
    uint32_t h = 2166136261u;
    uint32_t p = 0u;
    for (const char *s = src_fname; *s; ++s) {
        char u = lut_to_upper(*s);
        h ^= (uint8_t)u;
        h *= 16777619u;
        if (p < 3u && ((u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9')))
            out[p++] = u;
    }
    while (p < 3u) out[p++] = 'L';
    out[p++] = (fmt == S1_LUT_FMT_VLT) ? 'V' : 'C';
    out[p++] = k_hex[(h >> 12) & 0xFu];
    out[p++] = k_hex[(h >> 8)  & 0xFu];
    out[p++] = k_hex[(h >> 4)  & 0xFu];
    out[p++] = k_hex[h & 0xFu];
    out[p++] = '.';
    out[p++] = 'S'; out[p++] = '1'; out[p++] = 'L';
    out[p] = '\0';
}

static inline int lut_ptr_is_cached(const void *p) {
#ifdef S1_HOST_TEST
    (void)p;
    return 0;
#else
    /* Entry [1] of 0x00D18358: Cached CPU VA is 0x00000000..0x160FFFFF.
     * Uncached DRAM VA is 0x16100000..0x6FFFFFFF and 0x80000000..0xFFFFFFFF. */
    return ((uintptr_t)p < 0x16100000u) ? 1 : 0;
#endif
}

static inline void lut_dsb_sy(void) {
#ifndef S1_HOST_TEST
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

static inline int32_t lut_vfs_read_dma(const S1SdkApi *api, void *hnd, uint8_t *io, uint32_t len) {
    int cached = lut_ptr_is_cached(io);
    if (cached && api->dcache_clean_inv) api->dcache_clean_inv((uint32_t)(uintptr_t)io, len);
    else lut_dsb_sy();
    int32_t n = api->vfs_read64(hnd, io, len);
    if (cached && api->dcache_clean_inv) api->dcache_clean_inv((uint32_t)(uintptr_t)io, len);
    else lut_dsb_sy();
    return n;
}

static inline int32_t lut_vfs_write_dma(const S1SdkApi *api, void *hnd, const uint8_t *io, uint32_t len) {
    if (lut_ptr_is_cached(io)) {
        if (api->dcache_clean) api->dcache_clean((uint32_t)(uintptr_t)io, len);
    } else {
        lut_dsb_sy();
    }
    return api->vfs_write64(hnd, io, len);
}

/* Offset 56 is the only field zeroed for the header CRC, including
 * on a standalone file. Byte 63 (style) is always in the checksum. */
static inline uint32_t lut_header_crc(const S1LHeader *h)
{
    S1LHeader copy = *h;
    for (unsigned i = 0; i < 4; ++i) copy.reserved[S1L_HDR_CRC_IDX+i] = 0;
    return lut_crc32_buf((const uint8_t *)&copy, sizeof copy);
}

static inline void lut_seal_header(S1LHeader *h)
{
    uint32_t crc = lut_header_crc(h);
    for (unsigned i = 0; i < 4; ++i)
        h->reserved[S1L_HDR_CRC_IDX+i] = (uint8_t)(crc >> (8*i));
}

static inline int lut_valid_grid(unsigned fmt, unsigned n)
{
    if (n < 2 || n > 65) return 0;
    if (fmt == S1_LUT_FMT_VLT) return n == 2 || n == 9 || n == 17 || n == 33 || n == 65;
    return fmt == S1_LUT_FMT_CUBE;
}

typedef struct {
    uint16_t *rgb;
    unsigned size, got, total, length;
    int32_t low[3], high[3];
    uint8_t domains, started, vlt, cr;
    char line[128];
} LutStream;

enum LutMode { LUT_LIVE, LUT_MANUAL, LUT_WARM, LUT_DIRECT, LUT_SAVE };
enum LutStage {
    L_BEGIN, L_HASH, L_CHECK, L_VERIFY, L_PARSE, L_PLANE,
    L_PACK, L_COMMIT, L_WRITE, L_READBACK
};

/* Request and continuation state are private to a single owner. The
 * cooperative rescan owns a different instance from live/manual reads. */
typedef struct S1LutTask {
    const S1LutCatalogEntry *entry;
    uint32_t *nodes;
    uint16_t *beef;
    unsigned mode, stage, offset, length, crc, grid;
    unsigned open, partial, prepared, native;
    uint32_t handle[8] __attribute__((aligned(8)));
    char path[96], dst[96];
    S1LHeader hdr, candidate;
    S1LCacheMeta meta;
    LutStream stream;
    int32_t last_cache_rc;
} S1LutTask;

/* The parser bounds low to [-65536,131072]. The largest positive
 * difference is 98304: Q15 multiplication fits unsigned, not signed. */
static inline int32_t lut_domain(int32_t code, int32_t low, int32_t span)
{
    int32_t delta = (code * 32768 + 127) / 255 - low;
    if (delta <= 0) return 0;
    if (delta >= span) return 32768;
    return ((uint32_t)delta << 15) / (uint32_t)span;
}

#ifndef S1_LUT_CLIENT
/* Parse a decimal float token (e.g. "0.123456", "-0.01", "1.0", "1e-3") into Q15 (1.0 == 32768). */
static inline const char *lut_parse_q15(const char *p, int32_t *out_q15, int *ok) {
    *ok = 0;
    while (*p == ' ' || *p == '\t') p++;
    int neg = 0;
    if (*p == '-') { neg = 1; p++; }
    else if (*p == '+') { p++; }

    int has_digit = 0;
    uint32_t ipart = 0u;
    while (*p >= '0' && *p <= '9') {
        has_digit = 1;
        if (ipart < 10000u) ipart = ipart * 10u + (uint32_t)(*p - '0');
        p++;
    }
    uint32_t fpart = 0u;
    uint32_t fscale = 1u;
    if (*p == '.') {
        p++;
        while (*p >= '0' && *p <= '9') {
            has_digit = 1;
            /* 5 decimal digits -> fpart * 32768 <= 3.27e9 < 2^32 (pure 32-bit hardware UDIV!) */
            if (fscale < 100000u) {
                fpart = fpart * 10u + (uint32_t)(*p - '0');
                fscale *= 10u;
            }
            p++;
        }
    }
    if (!has_digit) return p;

    int32_t exp10 = 0;
    if (*p == 'e' || *p == 'E') {
        p++;
        int eneg = 0;
        if (*p == '-') { eneg = 1; p++; }
        else if (*p == '+') { p++; }
        if (*p < '0' || *p > '9') return p;
        while (*p >= '0' && *p <= '9') {
            if (exp10 < 20) exp10 = exp10 * 10 + (*p - '0');
            p++;
        }
        if (eneg) exp10 = -exp10;
    }

    uint32_t val = ipart * 32768u + ((fpart * 32768u + (fscale >> 1)) / fscale);
    while (exp10 > 0 && val < 20000000u) { val *= 10u; exp10--; }
    while (exp10 < 0 && val != 0u)       { val /= 10u; exp10++; }
    int32_t sval = (val > 131072u) ? 131072 : (int32_t)val;
    if (neg) sval = -sval;
    if (sval < -65536) sval = -65536;
    *out_q15 = sval;
    *ok = 1;
    return p;
}

#include "lut_s1l.h"

/* Probe header of a .S1L / .CUBE / .VLT file for title + #LUMIXPHOTOSTYLE style tag.
 * Preserves any pre-populated custom title (e.g. from LIST.TXT "file|Title").
 * Returns 1 if the file exists and was readable, 0 if open/read failed. */
static int lut_probe(const S1SdkApi *api, S1LutCatalogEntry *ent,
                     uint8_t io_buf[S1_LUT_IO_CHUNK]) {
    int has_custom_title = (ent->title[0] != '\0');
    if (!has_custom_title) {
        /* Default title = filename stem */
        uint32_t stem = 0u;
        while (ent->fname[stem] && ent->fname[stem] != '.' && stem + 1u < sizeof(ent->title)) {
            ent->title[stem] = ent->fname[stem];
            stem++;
        }
        ent->title[stem] = '\0';
    }
    ent->style = S1_STYLE_UNSET;

    char path[96];
    uint32_t handle[8] __attribute__((aligned(8)));
    lut_build_path(path, sizeof(path), ent->drv, 0, ent->fname);
    if (api->vfs_open64(handle, path, S1_VFS_DISP_OPEN_EXISTING, S1_VFS_MODE_READ_ONLY) != 0)
        return 0;

    int32_t got = lut_vfs_read_dma(api, handle, io_buf, (ent->fmt == S1_LUT_FMT_S1L) ? S1L_HEADER_SIZE : 1024u);
    int native = ent->fmt == S1_LUT_FMT_S1L;
    int64_t len = native && api->vfs_size64 ? api->vfs_size64(handle) : 0;
    if (api->vfs_close64(handle) || got <= 0) return 0;
    if (native) {
        S1LHeader hdr;
        if (got != S1L_HEADER_SIZE) return 0;
        lut_copy(&hdr, io_buf, sizeof hdr);
        if (!lut_header_grid(&hdr, len, 0)) return 0;
        if (!has_custom_title && hdr.title[0])
            lut_str_copy(ent->title, sizeof(ent->title), hdr.title);
        ent->style = hdr.reserved[S1L_HDR_STYLE_IDX];
        return 1;
    }

    /* Scan first <=1024 B of text .CUBE / .VLT for TITLE and #LUMIXPHOTOSTYLE */
    uint32_t n = (uint32_t)got;
    if (n >= S1_LUT_IO_CHUNK) n = S1_LUT_IO_CHUNK - 1u;
    io_buf[n] = '\0';
    const char *p = (const char *)io_buf;
    while (*p) {
        const char *line = p;
        while (*p && *p != '\n') p++;
        uint32_t ll = (uint32_t)(p - line);
        if (*p == '\n') p++;
        while (ll > 0u && (line[ll - 1u] == '\r' || line[ll - 1u] == ' ' || line[ll - 1u] == '\t')) ll--;
        while (ll > 0u && (*line == ' ' || *line == '\t')) { line++; ll--; }
        if (ll == 0u) continue;

        /* #LUMIXPHOTOSTYLE <TAG> */
        if (ll > 17u && line[0] == '#') {
            static const char k_ps[] = "#LUMIXPHOTOSTYLE";
            int match = 1;
            for (uint32_t k = 0u; k < 16u; ++k)
                if (lut_to_upper(line[k]) != k_ps[k]) { match = 0; break; }
            if (match && api->style_parse_tag && (line[16] == ' ' || line[16] == '\t')) {
                char tb[20];
                uint32_t tl = ll - 17u;
                if (tl >= sizeof(tb)) tl = sizeof(tb) - 1u;
                for (uint32_t k = 0u; k < tl; ++k) tb[k] = line[17u + k];
                tb[tl] = '\0';
                uint8_t st = api->style_parse_tag(tb);
                if (st != S1_STYLE_UNSET) ent->style = st;
            }
        }
        /* TITLE "..." (do not overwrite explicit LIST.TXT custom title) */
        if (!has_custom_title && ll > 6u && lut_to_upper(line[0]) == 'T' && lut_to_upper(line[1]) == 'I' &&
            lut_to_upper(line[2]) == 'T' && lut_to_upper(line[3]) == 'L' &&
            lut_to_upper(line[4]) == 'E' && (line[5] == ' ' || line[5] == '\t')) {
            const char *t = line + 6;
            const char *e = line + ll;
            while (t < e && (*t == ' ' || *t == '\t' || *t == '"')) t++;
            while (e > t && (e[-1] == '"' || e[-1] == ' ' || e[-1] == '\t')) e--;
            uint32_t tl = (uint32_t)(e - t);
            if (tl > 0u) {
                if (tl >= sizeof(ent->title)) tl = sizeof(ent->title) - 1u;
                for (uint32_t k = 0u; k < tl; ++k) ent->title[k] = t[k];
                ent->title[tl] = '\0';
            }
        }
    }
    return 1;
}

/* Q8 input position. VLT uses power-of-two code steps, except
 * for the last cell which ends at 4095 (511 or 255 codes for 9/17).
 * Keep the fractional 12-bit position until the final division. */
static unsigned lut_axis_q8(unsigned q, unsigned cells, int vlt)
{
    if (!vlt) return q * cells >> 7;
    unsigned pos = q * 4095u;
    unsigned step = 4096u / cells;
    unsigned index = (pos >> 15) / step;
    unsigned width = step - (index == cells - 1u);
    return index * 256u + (pos - index * step * 32768u) / (width * 128u);
}

/* Trilinear Q15 evaluation of a parsed source RGB cube (uint16_t rgb[N^3 * 3], R-fastest). */
static inline void lut_eval_src_rgb_q15(const uint16_t *rgb, uint32_t n, int vlt,
                                        int32_t r_q15, int32_t g_q15, int32_t b_q15,
                                        int32_t *or_q15, int32_t *og_q15, int32_t *ob_q15) {
    if (r_q15 < 0) r_q15 = 0; else if (r_q15 > 32768) r_q15 = 32768;
    if (g_q15 < 0) g_q15 = 0; else if (g_q15 > 32768) g_q15 = 32768;
    if (b_q15 < 0) b_q15 = 0; else if (b_q15 > 32768) b_q15 = 32768;

    uint32_t nm1 = n - 1u;
    uint32_t rx = lut_axis_q8(r_q15, nm1, vlt); /* Q8 index */
    uint32_t gx = lut_axis_q8(g_q15, nm1, vlt);
    uint32_t bx = lut_axis_q8(b_q15, nm1, vlt);

    uint32_t r0 = rx >> 8, fr = rx & 0xFFu;
    uint32_t g0 = gx >> 8, fg = gx & 0xFFu;
    uint32_t b0 = bx >> 8, fb = bx & 0xFFu;
    if (r0 >= nm1) { r0 = nm1 - 1u; fr = 256u; }
    if (g0 >= nm1) { g0 = nm1 - 1u; fg = 256u; }
    if (b0 >= nm1) { b0 = nm1 - 1u; fb = 256u; }

    uint32_t sg = n * 3u;
    uint32_t sb = n * n * 3u;
    const uint16_t *p000 = rgb + b0 * sb + g0 * sg + r0 * 3u;
    const uint16_t *p100 = p000 + 3u;
    const uint16_t *p010 = p000 + sg;
    const uint16_t *p110 = p010 + 3u;
    const uint16_t *p001 = p000 + sb;
    const uint16_t *p101 = p001 + 3u;
    const uint16_t *p011 = p001 + sg;
    const uint16_t *p111 = p011 + 3u;

    int32_t res[3];
    for (uint32_t c = 0u; c < 3u; ++c) {
        int32_t c00 = (int32_t)p000[c] + ((((int32_t)p100[c] - (int32_t)p000[c]) * (int32_t)fr + 128) >> 8);
        int32_t c10 = (int32_t)p010[c] + ((((int32_t)p110[c] - (int32_t)p010[c]) * (int32_t)fr + 128) >> 8);
        int32_t c01 = (int32_t)p001[c] + ((((int32_t)p101[c] - (int32_t)p001[c]) * (int32_t)fr + 128) >> 8);
        int32_t c11 = (int32_t)p011[c] + ((((int32_t)p111[c] - (int32_t)p011[c]) * (int32_t)fr + 128) >> 8);
        int32_t c0  = c00 + (((c10 - c00) * (int32_t)fg + 128) >> 8);
        int32_t c1  = c01 + (((c11 - c01) * (int32_t)fg + 128) >> 8);
        res[c]      = c0  + (((c1  - c0)  * (int32_t)fb + 128) >> 8);
    }
    *or_q15 = res[0]; *og_q15 = res[1]; *ob_q15 = res[2];
}

typedef struct {
    unsigned vlt;
    const uint16_t *rgb_cube;
    uint32_t       *out_ycbcr;
    uint32_t        src_grid;
    uint32_t        target_grid;
    uint32_t        sh;
    int32_t         dom_min[3];
    int32_t         span[3];
} S1LutBakeCubeJob;

static void lut_bake_plane(const S1LutBakeCubeJob *j, uint32_t cr_i) {
    uint32_t tg = j->target_grid;
    uint32_t sh = j->sh;
    uint32_t plane = tg * tg;
    int32_t cr = (int32_t)((cr_i == tg - 1u) ? 255u : (cr_i << sh)) - 128;
    uint32_t idx = cr_i * plane;
    for (uint32_t cb_i = 0u; cb_i < tg; ++cb_i) {
        int32_t cb = (int32_t)((cb_i == tg - 1u) ? 255u : (cb_i << sh)) - 128;
        for (uint32_t y_i = 0u; y_i < tg; ++y_i) {
            int32_t y = (int32_t)((y_i == tg - 1u) ? 255u : (y_i << sh));

            /* BT.601 Full-Range YCbCr -> RGB Q15 */
            int32_t r8 = s1_clamp_u8(y + ((359 * cr + 128) >> 8));
            int32_t g8 = s1_clamp_u8(y - ((88 * cb + 183 * cr + 128) >> 8));
            int32_t b8 = s1_clamp_u8(y + ((454 * cb + 128) >> 8));

            int32_t rq = lut_domain(r8,j->dom_min[0],j->span[0]);
            int32_t gq = lut_domain(g8,j->dom_min[1],j->span[1]);
            int32_t bq = lut_domain(b8,j->dom_min[2],j->span[2]);

            int32_t orq, ogq, obq;
            lut_eval_src_rgb_q15(j->rgb_cube, j->src_grid, j->vlt, rq, gq, bq, &orq, &ogq, &obq);

            int32_t ro = (orq * 255 + 16384) >> 15;
            int32_t go = (ogq * 255 + 16384) >> 15;
            int32_t bo = (obq * 255 + 16384) >> 15;

            uint32_t oy  = s1_clamp_u8(( 77 * ro + 150 * go +  29 * bo + 128) >> 8);
            uint32_t ocb = s1_clamp_u8(((-43 * ro -  85 * go + 128 * bo + 128) >> 8) + 128);
            uint32_t ocr = s1_clamp_u8(((128 * ro - 107 * go -  21 * bo + 128) >> 8) + 128);
            j->out_ycbcr[idx++] = oy | (ocb << 8) | (ocr << 16);
        }
    }
}

#include "lut_stream.h"

#include "lut_cache.h"
#define S1_LUT_CODEC_INIT {1, sizeof(S1LutCodecV1), sizeof(S1LutCatalogEntry), sizeof(S1LutTask), \
                           lut_probe, lut_step, lut_release}
#endif

static inline const S1LutCodecV1 *lut_codec(const S1SdkApi *a)
{
#ifdef S1_LUT_CLIENT
    const S1LutCodecV1 *c = a && S1_IMAGE_HAS(a, lut_codec) ? s1_imaging(a)->lut_codec : 0;
    return c && c->version == 1 && c->bytes >= sizeof *c &&
           c->entry_bytes == sizeof(S1LutCatalogEntry) && c->task_bytes == sizeof(S1LutTask) &&
           c->probe && c->step && c->release ? c : 0;
#else
    (void)a;
    static const S1LutCodecV1 local = S1_LUT_CODEC_INIT;
    return &local;
#endif
}

static inline int lut_probe_entry_meta(const S1SdkApi *a, S1LutCatalogEntry *e, uint8_t *io)
{
    const S1LutCodecV1 *c = lut_codec(a);
    return c && a->vfs_open64 && a->vfs_read64 && a->vfs_close64 && c->probe(a, e, io);
}

#include "lut_client.h"
#endif /* S1_LUT_PARSER_H */
