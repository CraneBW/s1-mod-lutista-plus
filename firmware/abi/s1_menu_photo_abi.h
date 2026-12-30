#ifndef S1_MENU_PHOTO_ABI_H
#define S1_MENU_PHOTO_ABI_H

/* S1MB v2 (dim) and v3 (daylight, locally shaded by the skin): magic[4], version:u8, format:u8, width:u16, height:u16,
 * reserved:u16=0, payload CRC32:u32. All integers are little-endian.
 * Pixel words are 0xRRGGBBFF, left to right, bottom row first. */
#define S1_MENU_PHOTO_VERSION 2u
#define S1_MENU_PHOTO_DAYLIGHT 3u
#define S1_MENU_PHOTO_FORMAT  1u /* VG_sRGBA_8888 */
#define S1_MENU_PHOTO_WIDTH   512u
#define S1_MENU_PHOTO_HEIGHT  341u
#define S1_MENU_PHOTO_STRIDE  (S1_MENU_PHOTO_WIDTH * 4u)
#define S1_MENU_PHOTO_BYTES   (S1_MENU_PHOTO_STRIDE * S1_MENU_PHOTO_HEIGHT)
#define S1_MENU_PHOTO_HEADER  16u
#define S1_MENU_PHOTO_MAX_RGB 88u
#define S1_MENU_PHOTO_BAND    16u
#define S1_MENU_PHOTO_BATCH   4u /* hard cap per swap; stop early at the next ms tick */

/* S1MB v4. Each four-row strip holds 256 tagged 4x4 RGB blocks.
 * The desktop prefilter targets the 1024x512 VG surface. One reusable
 * 16-line expansion area follows the strip index, before the input. */
#define S1_MENU_DETAIL           4u
#define S1_DETAIL_RGB_BLOCKS     2u
#define S1_DETAIL_W              1024u
#define S1_DETAIL_H              512u
#define S1_DETAIL_VG_FORMAT      3u /* VG_sRGB_565 */
#define S1_DETAIL_GROUPS         (S1_DETAIL_H / 4u)
#define S1_DETAIL_ROW_MIN        (64u + 256u * 3u)
#define S1_DETAIL_ROW_MAX        (64u + 256u * 12u)
#define S1_DETAIL_MIN            (S1_DETAIL_GROUPS * S1_DETAIL_ROW_MIN)
#define S1_DETAIL_MAX            (S1_DETAIL_GROUPS * S1_DETAIL_ROW_MAX)
typedef struct {
    uint32_t offset[S1_DETAIL_GROUPS+16u]; /* end offset and cache-line padding */
    uint16_t band[S1_DETAIL_W * S1_MENU_PHOTO_BAND];
    uint8_t data[];
} S1DetailSource;
#define S1_DETAIL_ALLOCATION(n) (sizeof(S1DetailSource) + (((n)+63u) & ~63u))
_Static_assert(sizeof(S1DetailSource) % 64u == 0, "align the VFS buffer");
_Static_assert(S1_DETAIL_ALLOCATION(S1_DETAIL_MAX) < S1_MENU_PHOTO_BYTES, "bound retained RAM");

/* BG01 is a compact outcome, not a path, pointer or copy of user content. */
enum {
    S1_BG_PENDING=1, S1_BG_OPEN, S1_BG_HEADER, S1_BG_MEMORY, S1_BG_READ,
    S1_BG_CRC, S1_BG_FORMAT, S1_BG_READY, S1_BG_OUTPUT, S1_BG_CREATE,
    S1_BG_UPLOAD, S1_BG_DRAW, S1_BG_SHOWN, S1_BG_BUSY, S1_BG_OWNER,
    S1_BG_REGISTERED, S1_BG_PAGE, S1_BG_SURFACE, S1_BG_NO_FILL, S1_BG_REG_FAILED
};
typedef struct {
    uint32_t magic, status, detail, surface, viewport, output, rows;
} S1MenuPhotoLog;

/* Device-side counts for the current boot, staged only with settings.
 * Record first successful display per visit, not every repaint. */
enum { S1_BG_GPU=1, S1_BG_RAM=2, S1_BG_CARD=3, S1_BG_VISITS=12 };
typedef struct {
    uint16_t w, h, ms;
    uint8_t tier, original;
} S1BgVisit;
typedef struct {
    uint32_t magic, generation, loads, restores, shots, reclaimed;
    uint32_t source_bytes, ram_bytes, count;
    S1BgVisit visits[S1_BG_VISITS];
} S1BgCacheLog;

/* V2.40 MENU uses a separate controller per parent section. Route 2
 * alone also includes playback. Never follow an arbitrary page pointer. */
#define S1_MENU_ACTIVE_RECORD 0x0480d3e4u
static inline int s1_menu_is_list(uint32_t selector, uint32_t record) {
    switch (selector) {
    case 0x1002: return record == 0x01158b14u; /* photo */
    case 0x10c5: return record == 0x0115924cu; /* video */
    case 0x4002: return record == 0x01159ff0u; /* custom */
    case 0x0001: return record == 0x01158664u; /* setup */
    case 0x70a2: return record == 0x0115acbcu; /* my menu */
    case 0x3002: return record == 0x01159930u; /* playback menu, not the viewer */
    default: return 0;
    }
}

#endif
