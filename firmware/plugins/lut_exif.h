/* Lutista+ (DC-S1 V2.40) Still EXIF Metadata Injector (lut_exif.h).
 *
 * Pure-integer, Zero-FPU IFD0 tag injector for BOTH .JPG and .RW2 files using
 * Panasonic's native dynamic table-driven TIFF/EXIF engine in 07_postboot3.bin:
 *   - ImageDescription (0x010E, ASCII/UTF-8): read by Lightroom, Capture One,
 *     macOS/iOS/Android Photos, ExifTool, and modern watermark apps.
 *   - XPTitle (0x9C9B, BYTE/UTF-16LE): emitted ONLY when the description contains
 *     non-ASCII UTF-8 (e.g. Chinese custom LUT names), giving Windows Explorer
 *     Properties native mojibake-free Chinese display with zero overhead on ASCII.
 *
 * Strict ascending TIFF 6.0 IFD0 tag order is preserved in both tables:
 *   - JPEG (19 -> 21): [0x010E, 0x010F..0x8825, 0x9C9B, 0xC4A5..0xC6D3]
 *   - RW2  (16 -> 18): [0x0103, 0x010E, 0x010F..0x9005, 0x9C9B]
 * When EXIF writing is disabled or no LUT/Film/Optics effect is active, stock
 * IFD0 tables are left completely untouched (100% bit-identical to stock!).
 */
#ifndef S1_LUT_EXIF_H
#define S1_LUT_EXIF_H

#include <stdint.h>
#include "s1_sdk_abi.h"
#include "s1_fw_syms.h"

#define S1_EXIF_UTF8_CAP     128u
#define S1_EXIF_UTF16_CAP    256u
#define S1_EXIF_JPG_EXT_CNT  (S1_PB3_JPG_IFD0_COUNT + 2u) /* 21 */
#define S1_EXIF_RW2_EXT_CNT  (S1_PB3_RW2_IFD0_COUNT + 2u) /* 18 */

typedef struct {
    uint16_t tag;
    uint16_t type;
    uint32_t count;
    uint32_t struct_off;
    uint32_t fn;
} S1Pb3IfdTagEntry;

typedef struct {
    uint32_t f0;
    uint32_t buf_va;    /* +0x04: TIFF header base pointer */
    uint32_t endian;    /* +0x08: 0 = little-endian ("II"), non-zero = big-endian ("MM") */
} S1Pb3ExifOut;

typedef struct {
    uint32_t src_va;      /* +0x00 */
    uint32_t flags;       /* +0x04 */
    uint32_t tbl_va;      /* +0x08 */
    uint32_t tbl_cnt;     /* +0x0C */
    uint32_t ifd_off;     /* +0x10 */
    uint32_t data_cursor; /* +0x14 */
} S1Pb3IfdDesc;

typedef uint32_t (*s1_pb3_exif_jpg_fn)(void *plan, uint32_t a1, uint32_t a2, uint32_t a3);
typedef uint32_t (*s1_pb3_exif_rw2_fn)(void *plan, uint32_t a1, uint32_t a2);

typedef struct {
    uint8_t          utf8[S1_EXIF_UTF8_CAP];
    uint8_t          utf16[S1_EXIF_UTF16_CAP];
    S1Pb3IfdTagEntry jpg_tbl[S1_EXIF_JPG_EXT_CNT];
    S1Pb3IfdTagEntry rw2_tbl[S1_EXIF_RW2_EXT_CNT];
} S1LutExifMem;

static S1LutExifMem     *s_exif_mem         = 0;
static uint32_t          s_exif_utf8_len    = 0u; /* Includes NUL terminator when > 0 */
static uint32_t          s_exif_utf16_bytes = 0u; /* Includes 2-byte NUL when > 0 (non-ASCII only) */
static volatile uint32_t s_exif_ready       = 0u;
static uint8_t           s_exif_hooks_ok    = 0u;
#ifndef S1_HOST_TEST
static S1HookId           s_hid_exif_jpg  = S1_HOOK_INVALID_ID;
static S1HookId           s_hid_exif_rw2  = S1_HOOK_INVALID_ID;
static s1_pb3_exif_jpg_fn s_next_exif_jpg = 0;
static s1_pb3_exif_rw2_fn s_next_exif_rw2 = 0;
#endif

static inline void exif_put16(uint8_t *p, uint16_t v, uint32_t endian) {
    /* Verified PB3 0x01642A44: cmp r2, #1; beq big_endian (1 = MM big-endian, 0/2 = II little-endian!) */
    if (endian == 1u) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)(v & 0xFFu); }
    else              { p[0] = (uint8_t)(v & 0xFFu); p[1] = (uint8_t)(v >> 8); }
}

static inline void exif_put32(uint8_t *p, uint32_t v, uint32_t endian) {
    /* Verified PB3 0x01642A62: cmp r2, #1; beq big_endian (1 = MM big-endian, 0/2 = II little-endian!) */
    if (endian == 1u) {
        p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
        p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)(v & 0xFFu);
    } else {
        p[0] = (uint8_t)(v & 0xFFu); p[1] = (uint8_t)(v >> 8);
        p[2] = (uint8_t)(v >> 16);   p[3] = (uint8_t)(v >> 24);
    }
}

/* Convert UTF-8 string into UTF-16LE bytes (NUL-terminated). Returns byte count (0 if pure ASCII). */
static uint32_t s1_exif_utf8_to_utf16le(const uint8_t *src, uint8_t *dst, uint32_t dst_cap) {
    if (!src || !dst || dst_cap < 4u) return 0u;
    int has_non_ascii = 0;
    for (uint32_t i = 0u; src[i] != 0u; ++i) {
        if (src[i] >= 0x80u) { has_non_ascii = 1; break; }
    }
    if (!has_non_ascii) return 0u;

    uint32_t pos = 0u;
    uint32_t i   = 0u;
    while (src[i] != 0u && pos + 4u <= dst_cap) {
        uint8_t b0 = src[i++];
        uint32_t cp = 0x3Fu; /* '?' fallback */
        if (b0 < 0x80u) {
            cp = b0;
        } else if ((b0 & 0xE0u) == 0xC0u && (src[i] & 0xC0u) == 0x80u) {
            cp = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(src[i++] & 0x3Fu);
        } else if ((b0 & 0xF0u) == 0xE0u &&
                   (src[i] & 0xC0u) == 0x80u && (src[i + 1u] & 0xC0u) == 0x80u) {
            cp = ((uint32_t)(b0 & 0x0Fu) << 12) |
                 ((uint32_t)(src[i] & 0x3Fu) << 6) |
                 (uint32_t)(src[i + 1u] & 0x3Fu);
            i += 2u;
        } else if ((b0 & 0xF8u) == 0xF0u &&
                   (src[i] & 0xC0u) == 0x80u &&
                   (src[i + 1u] & 0xC0u) == 0x80u &&
                   (src[i + 2u] & 0xC0u) == 0x80u) {
            cp = ((uint32_t)(b0 & 0x07u) << 18) |
                 ((uint32_t)(src[i] & 0x3Fu) << 12) |
                 ((uint32_t)(src[i + 1u] & 0x3Fu) << 6) |
                 (uint32_t)(src[i + 2u] & 0x3Fu);
            i += 3u;
        }
        if (cp <= 0xFFFFu) {
            dst[pos++] = (uint8_t)(cp & 0xFFu);
            dst[pos++] = (uint8_t)(cp >> 8);
        } else if (cp <= 0x10FFFFu && pos + 6u <= dst_cap) {
            uint32_t u = cp - 0x10000u;
            uint16_t hi = (uint16_t)(0xD800u | (u >> 10));
            uint16_t lo = (uint16_t)(0xDC00u | (u & 0x3FFu));
            dst[pos++] = (uint8_t)(hi & 0xFFu);
            dst[pos++] = (uint8_t)(hi >> 8);
            dst[pos++] = (uint8_t)(lo & 0xFFu);
            dst[pos++] = (uint8_t)(lo >> 8);
        }
    }
    dst[pos++] = 0u;
    dst[pos++] = 0u;
    return pos;
}

static void s1_exif_set_text(const char *utf8_str) {
    s_exif_ready = 0u;
#ifndef S1_HOST_TEST
    __asm__ volatile("dmb sy" ::: "memory");
#endif
    if (!s_exif_mem || !utf8_str || !utf8_str[0]) {
        if (s_exif_mem) s_exif_mem->utf8[0] = 0u;
        s_exif_utf8_len    = 0u;
        s_exif_utf16_bytes = 0u;
        return;
    }
    uint8_t *u8 = s_exif_mem->utf8;
    uint32_t n = 0u;
    while (utf8_str[n] && n + 1u < S1_EXIF_UTF8_CAP) {
        u8[n] = (uint8_t)utf8_str[n];
        n++;
    }
    /* Avoid truncating in the middle of a multi-byte UTF-8 sequence */
    while (n > 0u && (u8[n - 1u] & 0xC0u) == 0x80u) {
        uint32_t s = n - 1u;
        while (s > 0u && (u8[s] & 0xC0u) == 0x80u) s--;
        uint8_t lead = u8[s];
        uint32_t expect = ((lead & 0xE0u) == 0xC0u) ? 2u
                        : ((lead & 0xF0u) == 0xE0u) ? 3u
                        : ((lead & 0xF8u) == 0xF0u) ? 4u : 1u;
        if (n - s < expect) n = s;
        else break;
    }
    u8[n]              = 0u;
    s_exif_utf8_len    = (n > 0u) ? (n + 1u) : 0u;
    s_exif_utf16_bytes = (n > 0u) ? s1_exif_utf8_to_utf16le(u8, s_exif_mem->utf16, S1_EXIF_UTF16_CAP) : 0u;
#ifndef S1_HOST_TEST
    __asm__ volatile("dmb sy" ::: "memory");
#endif
    s_exif_ready = (s_exif_utf8_len > 0u) ? 1u : 0u;
}

/* Shared TIFF tag emitter matching PB3 0x0142B4EE ABI:
 *   returns 0 if tag emitted (entry_off += 12), non-zero to skip tag cleanly! */
static int s1_exif_emit_bytes(S1Pb3ExifOut *out, uint32_t entry_off, S1Pb3IfdDesc *desc,
                              const S1Pb3IfdTagEntry *ent, const uint8_t *payload, uint32_t len) {
    if (!out || !desc || !ent || !payload || len == 0u || out->buf_va == 0u) return 1;
    uint8_t *base = (uint8_t *)s1_bake_va(out->buf_va);
    if (!base) return 1;
    uint32_t be = out->endian;
    uint8_t *ep = base + entry_off;

    exif_put16(ep + 0u, ent->tag,  be);
    exif_put16(ep + 2u, ent->type, be);
    exif_put32(ep + 4u, len,       be);

    if (len <= 4u) {
        ep[8] = 0u; ep[9] = 0u; ep[10] = 0u; ep[11] = 0u;
        for (uint32_t i = 0u; i < len; ++i) ep[8u + i] = payload[i];
    } else {
        uint32_t off = desc->data_cursor;
        exif_put32(ep + 8u, off, be);
        uint8_t *dp = base + off;
        for (uint32_t i = 0u; i < len; ++i) dp[i] = payload[i];
        if (len & 1u) {
            dp[len] = 0u;
            desc->data_cursor = off + len + 1u;
        } else {
            desc->data_cursor = off + len;
        }
    }
    return 0;
}

static int s1_exif_cb_image_desc(S1Pb3ExifOut *out, uint32_t entry_off, S1Pb3IfdDesc *desc,
                                 const S1Pb3IfdTagEntry *ent, uint32_t struct_off) {
    (void)struct_off;
    if (!s_exif_mem || !s_exif_ready || s_exif_utf8_len == 0u) return 1;
    return s1_exif_emit_bytes(out, entry_off, desc, ent, s_exif_mem->utf8, s_exif_utf8_len);
}

static int s1_exif_cb_xptitle(S1Pb3ExifOut *out, uint32_t entry_off, S1Pb3IfdDesc *desc,
                              const S1Pb3IfdTagEntry *ent, uint32_t struct_off) {
    (void)struct_off;
    if (!s_exif_mem || !s_exif_ready || s_exif_utf16_bytes == 0u) return 1;
    return s1_exif_emit_bytes(out, entry_off, desc, ent, s_exif_mem->utf16, s_exif_utf16_bytes);
}

/* Build extended JPEG (21-entry) & RW2 (18-entry) IFD0 tables preserving strict ascending tag order. */
static void s1_exif_build_tables(const S1Pb3IfdTagEntry *stock_jpg, const S1Pb3IfdTagEntry *stock_rw2) {
    if (!s_exif_mem) return;
    uint32_t fn_desc = (uint32_t)(uintptr_t)s1_exif_cb_image_desc;
    uint32_t fn_xpt  = (uint32_t)(uintptr_t)s1_exif_cb_xptitle;
#ifndef S1_HOST_TEST
    fn_desc |= 1u;
    fn_xpt  |= 1u;
#endif
    S1Pb3IfdTagEntry e_desc = { 0x010Eu, 2u /* ASCII */, S1_EXIF_UTF8_CAP,  0u, fn_desc };
    S1Pb3IfdTagEntry e_xpt  = { 0x9C9Bu, 1u /* BYTE  */, S1_EXIF_UTF16_CAP, 0u, fn_xpt  };

    /* JPEG: [0x010E, 0x010F..0x8825 (16), 0x9C9B, 0xC4A5..0xC6D3 (3)] */
    s_exif_mem->jpg_tbl[0] = e_desc;
    for (uint32_t i = 0u; i < 16u; ++i) s_exif_mem->jpg_tbl[1u + i] = stock_jpg[i];
    s_exif_mem->jpg_tbl[17] = e_xpt;
    for (uint32_t i = 16u; i < S1_PB3_JPG_IFD0_COUNT; ++i) s_exif_mem->jpg_tbl[2u + i] = stock_jpg[i];

    /* RW2: [0x0103 (1), 0x010E, 0x010F..0x9005 (15), 0x9C9B] */
    s_exif_mem->rw2_tbl[0] = stock_rw2[0];
    s_exif_mem->rw2_tbl[1] = e_desc;
    for (uint32_t i = 1u; i < S1_PB3_RW2_IFD0_COUNT; ++i) s_exif_mem->rw2_tbl[1u + i] = stock_rw2[i];
    s_exif_mem->rw2_tbl[17] = e_xpt;
}

static volatile uint32_t s_exif_last_bake_ms    = 0u;
static volatile uint8_t  s_exif_last_bake_armed = 0u;

static inline void s1_exif_note_bake_ms(uint32_t now_ms) {
    s_exif_last_bake_ms    = now_ms;
    s_exif_last_bake_armed = 1u;
}

#ifndef S1_HOST_TEST
static int s1_exif_is_still_capture(void) {
    if (*(const volatile uint32_t *)(uintptr_t)S1_RAM_REC_FLAG_A != 0u ||
        *(const volatile uint32_t *)(uintptr_t)S1_RAM_REC_FLAG_B != 0u ||
        *(const volatile uint32_t *)(uintptr_t)S1_RAM_REC_STATE  != 0u)
        return 0;
    if (*(const volatile uint8_t *)(uintptr_t)S1_RAM_LV_DISP_MODE == 2u) {
        if (!s_exif_last_bake_armed)
            return 0;
        uint32_t now_ms = *(const volatile uint32_t *)(uintptr_t)S1_VA_RTOS_TICK_MS;
        if ((uint32_t)(now_ms - s_exif_last_bake_ms) > 4500u) {
            s_exif_last_bake_armed = 0u;
            return 0;
        }
    }
    return 1;
}

static uint32_t hook_pb3_exif_jpg(void *plan, uint32_t a1, uint32_t a2, uint32_t a3) {
    if (plan && s_exif_mem && s_exif_ready && s1_exif_is_still_capture()) {
        uint32_t *w = (uint32_t *)plan;
        if (w[7] == S1_VA_PB3_JPG_IFD0_TBL && w[8] == S1_PB3_JPG_IFD0_COUNT) {
            w[7] = (uint32_t)(uintptr_t)s_exif_mem->jpg_tbl;
            w[8] = S1_EXIF_JPG_EXT_CNT;
        }
    }
    return s_next_exif_jpg ? s_next_exif_jpg(plan, a1, a2, a3) : 0u;
}

static uint32_t hook_pb3_exif_rw2(void *plan, uint32_t a1, uint32_t a2) {
    if (plan && s_exif_mem && s_exif_ready && s1_exif_is_still_capture()) {
        uint32_t *w = (uint32_t *)plan;
        if (w[7] == S1_VA_PB3_RW2_IFD0_TBL && w[8] == S1_PB3_RW2_IFD0_COUNT) {
            w[7] = (uint32_t)(uintptr_t)s_exif_mem->rw2_tbl;
            w[8] = S1_EXIF_RW2_EXT_CNT;
        }
    }
    return s_next_exif_rw2 ? s_next_exif_rw2(plan, a1, a2) : 0u;
}

static void s1_exif_try_install(const S1SdkApi *api) {
    if (s_exif_hooks_ok || !s_exif_mem || !api || !api->hook_bl) return;
    if (*(const volatile uint32_t *)(uintptr_t)S1_DOMAIN_PB3_BASE != S1_DOMAIN_PB3_MAGIC)
        return;
    if (*(const volatile uint32_t *)(uintptr_t)S1_PB3_DATA_VMA_CHECK != S1_PB3_DATA_VMA_MAGIC)
        return;
    if (*(const volatile uint32_t *)(uintptr_t)S1_SITE_PB3_EXIF_JPG_BL != S1_FP_PB3_EXIF_JPG_W0 ||
        *(const volatile uint32_t *)(uintptr_t)S1_SITE_PB3_EXIF_RW2_BL != S1_FP_PB3_EXIF_RW2_W0)
        return;

    const S1Pb3IfdTagEntry *s_jpg = (const S1Pb3IfdTagEntry *)(uintptr_t)S1_VA_PB3_JPG_IFD0_TBL;
    const S1Pb3IfdTagEntry *s_rw2 = (const S1Pb3IfdTagEntry *)(uintptr_t)S1_VA_PB3_RW2_IFD0_TBL;
    if (s_jpg[0].tag != 0x010Fu || s_jpg[15].tag != 0x8825u || s_jpg[16].tag != 0xC4A5u ||
        s_rw2[0].tag != 0x0103u || s_rw2[1].tag != 0x010Fu || s_rw2[15].tag != 0x9005u)
        return;

    s1_exif_build_tables(s_jpg, s_rw2);
    if (api->hook_bl(S1_SITE_PB3_EXIF_JPG_BL, (void *)hook_pb3_exif_jpg,
                     &s_hid_exif_jpg, (void **)&s_next_exif_jpg) == S1_HOOK_OK) {
        (void)api->hook_bl(S1_SITE_PB3_EXIF_RW2_BL, (void *)hook_pb3_exif_rw2,
                           &s_hid_exif_rw2, (void **)&s_next_exif_rw2);
        s_exif_hooks_ok = 1u;
    }
}
#else
static void s1_exif_try_install(const S1SdkApi *api) { (void)api; }
#endif

#endif /* S1_LUT_EXIF_H */
