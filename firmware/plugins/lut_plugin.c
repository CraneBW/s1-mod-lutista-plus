/* Lutista+ (DC-S1 V2.40) Dual-LUT Real-Time Preview & SOOC Photo Plugin (LUT.S1P).
 *
 * Implements the locked 3-layer architecture:
 *   Layer 1: Card Catalog (A:\LUT\ + B:\LUT\, .S1L / .CUBE / .VLT + CACHE\*.S1L)
 *   Layer 2: Dual-LUT High-Precision Q8 Memory Pre-Composition (LUT1 -> LUT2)
 *            feeding single-table 9^3 AVIO Hardware Live View (60 fps, 0 CPU)
 *            and single-table 17^3/33^3 Direct-YCbCr SOOC JPEG baking
 *   Layer 3: Free LUT Mode + Initially-Empty Preset Groups (pure-ASCII naming)
 *            + Unidirectional Photo Style Auto-Linkage (reverts to STD on OFF/Unset)
 *
 * Zero NAND reflash required. Heavy tables allocated from Core s1_heap (PB3 3.06 MiB).
 */
#include <stdint.h>
#include <stddef.h>
#include "s1_imaging_abi.h"
#include "s1_fw_syms.h"
#include "lut_math.h"
#include "lut_lv_avio.h"
#include "lut_smp_pool.h"
#define S1_LUT_CLIENT
#include "lut_parser.h"
#include "lut_bake.h"

#include "s1_memory.h"

#define LUT_MAX_CATALOG    S1_UI_FAV_CAP
#define LUT_MAX_PRESETS    16u
#define LUT_PRESET_MAGIC   0x504C3153u /* "S1LP" */

enum {
    LUT_WORK_FREE   = 0,
    LUT_WORK_PRESET = 1,
};

typedef struct S1LutPreset {
    uint32_t magic;
    char     name[16];  /* Pure ASCII English (1..15 chars + NUL) */
    char     lut1[64];  /* Filename in <DRV>:\LUT\ ("" = OFF) */
    char     lut2[64];  /* Filename in <DRV>:\LUT\ ("" = OFF) */
    uint8_t  str1;      /* 0..100 */
    uint8_t  str2;      /* 0..100 */
    uint8_t  style;     /* S1StyleId */
    uint8_t  flags;
} S1LutPreset;

/* Heap-allocated heavy buffers (~495 KiB in PB3 tail RAM, 0 bloat in 64 KiB slot) */
typedef struct S1LutHeapMem {
    uint32_t          lut1_raw[S1L_YCBCR33_NODES];
    uint32_t          lut2_raw[S1L_YCBCR33_NODES];
    uint32_t          comp_ycbcr[S1L_YCBCR33_NODES];
    uint32_t          comp_ycbcr17[S1L_YCBCR17_NODES]; /* Simultaneous 17^3 sub-grid for 17^3 Fast & preview fast path */
    uint8_t           y17_hot[S1L_YCBCR17_NODES]       __attribute__((aligned(64)));
    S1BakeBounce      bounce[3]                        __attribute__((aligned(64))); /* 3x3 KiB Cached L1 burst tiles */
    S1BakeBounce      bounce_tiny                      __attribute__((aligned(64))); /* 1x3 KiB dedicated CH1 tiny-thumb tile */
    uint32_t          smp_stk[2][2048]                 __attribute__((aligned(64))); /* 2x8 KiB shared SMP & Batch stacks */
    S1LutCatalogEntry catalog[LUT_MAX_CATALOG];
    uint8_t io_fallback[S1_LUT_IO_CHUNK] __attribute__((aligned(64)));
    uint16_t beef_scratch[S1L_BEEF9_WORDS] __attribute__((aligned(64)));
#ifndef S1_HOST_TEST
    uint16_t beef_bank[3][S1L_BEEF9_WORDS] __attribute__((aligned(64)));
    uint32_t beef_octants[3][16] __attribute__((aligned(64)));
#endif
} S1LutHeapMem;

/* --- Persistent Plugin State --- */
static const S1SdkApi *s_api = 0;
static S1KvHandle      s_kv  = S1_KV_INVALID_HANDLE;
static S1LutHeapMem   *s_mem = 0;

#define s_io_buf (s_mem->io_fallback) /* only used after ensure_heap_mem() */
#ifdef S1_HOST_TEST
static uint8_t         s_host_uncached_io[S1_LUT_BATCH_IO] __attribute__((aligned(64)));
#else
static uint8_t        *s_uncached_io     = 0;
static uint32_t        s_uncached_io_cap = 0u;
static uint8_t         s_uncached_tried  = 0u;
#endif
#ifdef S1_HOST_TEST
static uint16_t s_beef_buf[3][S1L_BEEF9_WORDS] __attribute__((aligned(64)));
static uint32_t source_octants[3][16] __attribute__((aligned(64)));
#else
#define source_octants (s_mem->beef_octants)
#endif
static inline uint16_t *source_bank(unsigned i)
{
#ifdef S1_HOST_TEST
    return s_beef_buf[i];
#else
    return s_mem ? s_mem->beef_bank[i] : 0;
#endif
}
static uint8_t         s_beef_idx = 0u;
static volatile uint32_t s_reconfig_busy       = 0u;
static volatile uint32_t s_batch_busy          = 0u;
static int             s_batch_lease;
static volatile uint32_t s_deferred_uitsk_sync = 0u;
static char            s_batch_msg[96];

static S1LvAvioState   s_lv;
static s1_lv_style_fn  s_next_style_gate = 0;
static s1_lv_apply_fn  s_next_lv_apply   = 0;
static s1_lv_hw_push_fn s_next_hw_lut    = 0;
static s1_pb_enter_fn  s_next_pb_enter   = 0;
static S1HookId        s_hid_style_gate  = S1_HOOK_INVALID_ID;
static S1HookId        s_hid_lv_apply    = S1_HOOK_INVALID_ID;
static S1HookId        s_hid_hw_lut      = S1_HOOK_INVALID_ID;
static S1HookId        s_hid_pb_enter    = S1_HOOK_INVALID_ID;
static volatile uint32_t s_pb_cdu_skips  = 0u;
static volatile uint8_t  s_pb_entering   = 0u;

typedef void (*s1_ui_hb_fn)(void);
static s1_ui_hb_fn     s_next_ui_hb      = 0;
static S1HookId        s_hid_ui_hb       = S1_HOOK_INVALID_ID;
static S1SchedId       s_sched_hb_id     = S1_SCHED_INVALID_ID;

/* Zero-blocking debounced Live View switching (coalesces rapid wheel spins & slider drags!) */
#define LUT_SWITCH_DEBOUNCE_MS    70u /* ~5.4 ticks @ 77.16 Hz */
#define LUT_SWITCH_DEBOUNCE_TICKS 6u  /* Fallback heartbeat count if 1ms timer is static */
static uint8_t           s_defer_mode_en  = 0u;
static volatile uint8_t  s_defer_apply    = 0u;
static volatile uint8_t  s_defer_style    = 0u;
static volatile uint8_t  s_defer_hb_ticks = 0u;
static volatile uint32_t s_defer_last_ms  = 0u;

static S1PhotoHandle   s_photo_h         = S1_PHOTO_INVALID_HANDLE;
static S1SmpPool       s_smp             __attribute__((aligned(64)));
static uint32_t        s_baked_shots     = 0u;

static S1UiFavorites lut_marks, preset_marks;
typedef enum {
    CAT_UNSEEN, CAT_SCANNING, CAT_EMPTY_VALID, CAT_READY, CAT_INCOMPLETE, CAT_BUSY
} CatalogState;
typedef struct { unsigned drive, a, b; } CatalogMount;
static CatalogState s_cat_state;
static CatalogMount s_cat_mount;
static uint32_t        s_cat_cnt       = 0u;
static uint32_t        s_cat_cnt_a     = 0u;
static uint32_t        s_cat_cnt_b     = 0u;
static uint32_t        s_cat_cnt_c     = 0u;
static uint32_t        s_lut1_grid     = 0u; /* 0 = unloaded, 17 or 33 */
static uint32_t        s_lut2_grid     = 0u;
static uint32_t        s_comp_grid     = 17u;
static uint8_t         s_comp_ready    = 0u;
static uint8_t         s_comp_is_mono  = 0u;
static uint8_t         s_guest         = 0u; /* borrowed preview, not a LUT recipe */
static uint8_t         guest_grid;
static uint8_t         s_beef_ready    = 0u;
static int32_t         s_last_apply_rc = 0;
static char            s_loaded_l1[64];
static char            s_loaded_l2[64];
static uint8_t         s_origin[2]={255,255}; /* unknown before observation */

/* Master & mode controls (all persisted in s_kv) */
static int32_t         s_enabled       = 0; /* Master LUT switch (forces LV + SOOC together) */
static int32_t         s_work_mode     = LUT_WORK_FREE;
static int32_t         s_style_link    = 1; /* Photo Style linkage switch */
static int32_t         s_dither        = 1; /* 4x4 Bayer ordered dithering */
static int32_t         s_bake_prec     = 0; /* 0 = 17^3 Fast (L1-hot, default), 1 = 33^3 Fine (previews still 17^3) */

/* Free LUT mode state (all persisted in s_kv) */
static int32_t         s_free_l1_idx   = 0;   /* 0=OFF, 1..s_cat_cnt */
static int32_t         s_free_str1     = 100; /* 0..100% */
static int32_t         s_free_l2_idx   = 0;   /* 0=OFF, 1..s_cat_cnt */
static int32_t         s_free_str2     = 50;  /* 0..100% */
static int32_t         s_free_style    = (int32_t)S1_STYLE_UNSET;
static char            s_free_l1_name[64];
static char            s_free_l2_name[64];

/* Preset Group mode state (initially EMPTY = 0 presets!) */
static S1LutPreset     s_presets[LUT_MAX_PRESETS];
static int32_t         s_preset_cnt    = 0;
static int32_t         s_preset_idx    = 0; /* 0=OFF (or empty), 1..s_preset_cnt */

/* Mirror variables for Edit-Preset subpage & Float strength sliders */
static int32_t         s_ed_l1_idx     = 0;
static int32_t         s_ed_str1       = 100;
static int32_t         s_ed_l2_idx     = 0;
static int32_t         s_ed_str2       = 50;
static int32_t         s_ed_style      = (int32_t)S1_STYLE_UNSET;
static int32_t         s_flt_str1      = 100;
static int32_t         s_flt_str2      = 50;

static const char *const k_work_mode_opts[2] = {
    "自由 LUT|Free LUT",
    "预设组|Presets"
};

static const char *const k_prec_opts[2] = {
    "17^3 高速|17^3 Fast",
    "33^3 精细|33^3 Fine"
};

/* Forward declarations */
static void sync_ui_visibility(void);
static void lut_apply_all(int allow_style_switch);
static void lut_schedule_apply(int allow_style_switch);
static void lut_flush_deferred(void);
static void lut_save_kv(int do_flush);

/* --- Small string helpers --- */
static uint32_t append_str(char *dst, uint32_t pos, uint32_t cap, const char *s) {
    if (!dst || !s) return pos;
    while (*s && pos + 1u < cap) dst[pos++] = *s++;
    dst[pos] = '\0';
    return pos;
}

static uint32_t append_u32(char *dst, uint32_t pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) tmp[n++] = '0';
    else { while (v > 0u && n < sizeof(tmp)) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; } }
    while (n > 0u && pos + 1u < cap) dst[pos++] = tmp[--n];
    if (cap > 0u) dst[pos] = '\0';
    return pos;
}

static int find_catalog_by_fname(const char *fname) {
    if (!s_mem || !fname || !fname[0]) return 0;
    for (uint32_t i = 0u; i < s_cat_cnt; ++i) {
        if (lut_str_ieq(s_mem->catalog[i].fname, fname))
            return (int)(i + 1u);
    }
    return 0;
}

/* Allocate a persistent 16 KiB Uncached DRAM I/O buffer (Pool 1 @ 0x16100000..0x6FFFFFFF,
 * identical to stock s1_fw_fs_find_first @ 0x0048F49C) so vfs_read64 / vfs_write64 take the
 * Uncached dfs fast path (0x005B76EC: dsb sy) and NEVER trigger 0x0026CC8A (SMP-unsafe
 * full L1+L2 set/way DCCISW with IRQs disabled)! */
static uint8_t *get_dfs_io_buf(uint32_t *out_cap) {
#ifdef S1_HOST_TEST
    if (out_cap) *out_cap = S1_LUT_BATCH_IO;
    return s_host_uncached_io;
#else
    if (!s_uncached_tried) {
        s_uncached_tried = 1u;
        typedef uint32_t (*fw_dram_alloc_fn)(uint32_t size, uint32_t tag, uint32_t flags);
        typedef void     (*fw_dram_free_fn)(uint32_t hnd);
        typedef uint32_t (*fw_dram_get_addr_fn)(uint32_t hnd);
        typedef uint32_t (*fw_dram_get_size_fn)(uint32_t hnd);
        typedef uint32_t (*fw_dma_to_va_fn)(uint32_t dma_addr);
        fw_dram_alloc_fn    fn_alloc = (fw_dram_alloc_fn)(uintptr_t)(S1_FW_DRAM_ALLOC | 1u);
        fw_dram_free_fn     fn_free  = (fw_dram_free_fn)(uintptr_t)(S1_FW_DRAM_FREE | 1u);
        fw_dram_get_addr_fn fn_addr  = (fw_dram_get_addr_fn)(uintptr_t)(S1_FW_DRAM_GET_ADDR | 1u);
        fw_dram_get_size_fn fn_size  = (fw_dram_get_size_fn)(uintptr_t)(S1_FW_DRAM_GET_SIZE | 1u);
        fw_dma_to_va_fn     fn_tova  = (fw_dma_to_va_fn)(uintptr_t)(S1_FW_DMA_TO_CPU_VA | 1u);

        uint32_t h = fn_alloc(S1_LUT_BATCH_IO, 1u, 0x0800u);
        if (h < 0xFFFF0000u) {
            uint32_t dma = fn_addr(h);
            uint32_t va  = fn_tova(dma);
            uint32_t sz  = fn_size(h);
            if (((va >= 0x16100000u && va < 0x70000000u) ||
                 (va >= 0x82000000u && va < 0xF0000000u)) &&
                sz >= S1_LUT_BATCH_IO && (va & 63u) == 0u) {
                s_uncached_io     = (uint8_t *)(uintptr_t)va;
                s_uncached_io_cap = S1_LUT_BATCH_IO;
            } else {
                fn_free(h);
            }
        }
    }
    if (s_uncached_io) {
        if (out_cap) *out_cap = s_uncached_io_cap;
        return s_uncached_io;
    }
    if (out_cap) *out_cap = S1_LUT_IO_CHUNK;
    return s_io_buf;
#endif
}

static int ensure_heap_mem(void) {
    if (s_mem) return 1;
    if (!s_api || !s_api->heap_alloc) return 0;
    s_mem = (S1LutHeapMem *)s_api->heap_alloc((uint32_t)sizeof(S1LutHeapMem), 64u);
    if (s_mem) {
#ifndef S1_HOST_TEST
        for (unsigned i = 0; i < 3; ++i) source_octants[i][0] = 0;
#endif
        s1_smp_pool_init(&s_smp, s_mem->smp_stk, (uint32_t)sizeof(s_mem->smp_stk[0]));
    }
    return (s_mem != 0);
}

/* --- Catalog Scanning (A:\LUT\ + B:\LUT\) --- */
typedef struct {
    uint8_t drv;
    uint8_t deferred;
    uint8_t incomplete;
    unsigned count;
    S1LutCatalogEntry *items;
    uint8_t *manifest;
    CatalogMount mount;
    int result[2];
} ScanCtx;

static CatalogMount catalog_mount(void)
{
    return (CatalogMount){s_api && s_api->boot_env ? s_api->boot_env->drive_idx : 0,
                          lut_generation(s_api, 0), lut_generation(s_api, 1)};
}

static int catalog_current(CatalogMount m)
{
    CatalogMount now = catalog_mount();
    return now.drive == m.drive && now.a == m.a && now.b == m.b;
}

static int on_dir_entry(const S1DirEntry *ent, void *ctx) {
    ScanCtx *sc = (ScanCtx *)ctx;
    if (!s_mem || !ent || sc->count >= LUT_MAX_CATALOG) return 0;
    if (ent->attr & (S1_FS_ATTR_DIR | S1_FS_ATTR_HIDDEN | S1_FS_ATTR_SYSTEM)) return 1;
    if (ent->name[0] == '.' || (ent->name[0] == '.' && ent->name[1] == '_')) return 1;
    if (ent->size == 0u || ent->size > (16u * 1024u * 1024u)) return 1;

    int fmt = lut_detect_fmt(ent->name);
    if (fmt < 0) return 1;

    /* Avoid duplicate filenames across A: and B: (A: takes priority) */
    for (uint32_t i = 0u; i < sc->count; ++i) {
        if (lut_str_ieq(sc->items[i].fname, ent->name))
            return 1;
    }

    S1LutCatalogEntry *dst = &sc->items[sc->count++];
    lut_str_copy(dst->fname, sizeof(dst->fname), ent->name);
    dst->drv   = sc->drv;
    dst->fmt   = (uint8_t)fmt;
    dst->style = S1_STYLE_UNSET;
    dst->needs_rebuild = 0;
    dst->title[0] = '\0';
    return (sc->count < LUT_MAX_CATALOG) ? 1 : 0;
}

static void sort_catalog_range_alpha(ScanCtx *sc, uint32_t start_idx, uint32_t end_idx) {
    if (!s_mem || end_idx <= start_idx + 1u) return;
    for (uint32_t i = start_idx + 1u; i < end_idx; ++i) {
        S1LutCatalogEntry key = sc->items[i];
        int32_t j = (int32_t)i - 1;
        while (j >= (int32_t)start_idx) {
            const char *a = sc->items[j].fname;
            const char *b = key.fname;
            int cmp = 0;
            while (*a && *b) {
                char ua = lut_to_upper(*a), ub = lut_to_upper(*b);
                if (ua != ub) { cmp = (int)ua - (int)ub; break; }
                a++; b++;
            }
            if (cmp == 0) cmp = (int)(uint8_t)*a - (int)(uint8_t)*b;
            if (cmp <= 0) break;
            sc->items[j + 1] = sc->items[j];
            j--;
        }
        sc->items[j + 1] = key;
    }
}

/* Layer 1: Manifest scan (<DRV>:\LUT\LIST.TXT) via direct vfs_open64.
 * On DC-S1 exFAT cards, Linux /usr/pvc/bin/dfs cmd 26 (find_first) hardcodes an 8.3 filter
 * (len <= 12, stem <= 8, ext <= 3), silently skipping .CUBE (4-char ext) and long filenames,
 * whereas vfs_open64 natively opens full 255-char exFAT filenames, spaces, and .CUBE!
 * Line syntax: "filename.cube" or "filename.cube|Custom UTF-8 Display Title". */
static void __attribute__((noinline)) lut_scan_manifest(ScanCtx *sc) {
    unsigned drv=sc->drv;
    if (!s_api || !s_api->vfs_open64 || !s_api->vfs_read64 || !s_api->vfs_close64 || !s_mem) {
        sc->incomplete = 1;
        return;
    }
    char path[32];
    uint32_t handle[8] __attribute__((aligned(8)));
    lut_build_path(path, sizeof path, drv, 0, "LIST.TXT");

    if (s_api->vfs_open64(handle, path, S1_VFS_DISP_OPEN_EXISTING, S1_VFS_MODE_READ_ONLY) != 0) {
        if (s_api->fs_file_exists && s_api->fs_file_exists(path)) sc->incomplete = 1;
        return;
    }

    /* Boot uses an idle raw table. Rescan uses a private temporary image. */
    uint32_t io_cap = 0u;
    uint8_t *io_ptr = get_dfs_io_buf(&io_cap);
    uint8_t *mbuf = sc->manifest;
    uint32_t mlen = 0u;
    const uint32_t mcap = 16383u;
    while (mlen < mcap) {
        uint32_t want = mcap - mlen;
        if (want > io_cap) want = io_cap;
        int32_t got = lut_vfs_read_dma(s_api, handle, io_ptr, want);
        if (got < 0 || (uint32_t)got > want) { sc->incomplete = 1; break; }
        if (!got) break;
        for (int32_t i = 0; i < got; ++i) mbuf[mlen++] = io_ptr[i];
        if ((uint32_t)got < want) break;
    }
    if (s_api->vfs_size64 && s_api->vfs_size64(handle) != mlen) sc->incomplete = 1;
    if (s_api->vfs_close64(handle)) sc->incomplete = 1;
    mbuf[mlen] = '\0';

    const char *p = (const char *)mbuf;
    /* Strip UTF-8 BOM if present */
    if (mlen >= 3u && (uint8_t)p[0] == 0xEFu && (uint8_t)p[1] == 0xBBu && (uint8_t)p[2] == 0xBFu)
        p += 3;

    while (*p && sc->count < LUT_MAX_CATALOG) {
        const char *line = p;
        while (*p && *p != '\n') p++;
        uint32_t ll = (uint32_t)(p - line);
        if (*p == '\n') p++;
        while (ll > 0u && (line[ll - 1u] == '\r' || line[ll - 1u] == ' ' || line[ll - 1u] == '\t')) ll--;
        while (ll > 0u && (*line == ' ' || *line == '\t')) { line++; ll--; }
        if (ll == 0u || line[0] == '#') continue;

        /* Split optional "fname|Custom Display Title" */
        uint32_t fn_len = ll;
        const char *custom_title = 0;
        uint32_t ct_len = 0u;
        for (uint32_t k = 0u; k < ll; ++k) {
            if (line[k] == '|') {
                fn_len = k;
                custom_title = line + k + 1u;
                ct_len = ll - (k + 1u);
                break;
            }
        }
        while (fn_len > 0u && (line[fn_len - 1u] == ' ' || line[fn_len - 1u] == '\t')) fn_len--;
        if (fn_len == 0u || fn_len >= sizeof(sc->items[0].fname)) continue;

        /* Build directly in the next unpublished catalogue slot. */
        S1LutCatalogEntry *entry=sc->items+sc->count;
        char *name=entry->fname;
        for (uint32_t k = 0u; k < fn_len; ++k) name[k] = line[k];
        name[fn_len] = '\0';

        int safe=1;
        for (unsigned i=0; i<fn_len; ++i)
            if (name[i]=='/' || name[i]=='\\' || name[i]==':') safe=0;
        if (!safe) continue;
        int fmt = lut_detect_fmt(name);
        if (fmt < 0) continue;

        int dup = 0;
        for (uint32_t i = 0u; i < sc->count; ++i) {
            if (lut_str_ieq(sc->items[i].fname, name)) { dup = 1; break; }
        }
        if (dup) continue;

        entry->drv = drv;
        entry->fmt = (uint8_t)fmt;
        entry->style = S1_STYLE_UNSET;
        entry->needs_rebuild = 0u;
        entry->title[0] = '\0';
        if (custom_title && ct_len > 0u) {
            while (ct_len > 0u && (*custom_title == ' ' || *custom_title == '\t')) { custom_title++; ct_len--; }
            if (ct_len >= sizeof(entry->title)) ct_len = sizeof(entry->title) - 1u;
            for (uint32_t k = 0u; k < ct_len; ++k) entry->title[k] = custom_title[k];
            entry->title[ct_len] = '\0';
        }
        /* Verify the listed file actually exists & opens cleanly via vfs_open64 */
        if (sc->deferred || lut_probe_entry_meta(s_api, entry, io_ptr)) ++sc->count;
        else sc->incomplete = 1;
    }
}

static void catalog_forget(void)
{
    /* Invalidate filename-to-RAM bindings, not the active photo writer. */
    s_cat_cnt = s_cat_cnt_a = s_cat_cnt_b = s_cat_cnt_c = 0;
    s_loaded_l1[0] = s_loaded_l2[0] = 0;
    s_free_l1_idx = s_free_l2_idx = 0;
    s_cat_state = CAT_UNSEEN;
}

static void lut_publish_catalog(const ScanCtx *scan)
{
    s_cat_mount = scan->mount;
    if (!catalog_current(s_cat_mount)) {
        catalog_forget();
        return;
    }
    if (scan->result[0] == -2 || scan->result[1] == -2) {
        s_cat_state = CAT_BUSY;
        return;
    }
    lut_marks = (S1UiFavorites){0};
    s_cat_cnt_a = s_cat_cnt_b = s_cat_cnt_c = 0;
    for (unsigned i = 0; i < scan->count; ++i) {
        const S1LutCatalogEntry *e = scan->items + i;
        if (e->drv)
            ++s_cat_cnt_b;
        else
            ++s_cat_cnt_a;
        if (scan->items != s_mem->catalog) s_mem->catalog[i] = *e;
    }
    s_cat_cnt = scan->count;
    s_loaded_l1[0] = s_loaded_l2[0] = 0;
    s_free_l1_idx = find_catalog_by_fname(s_free_l1_name);
    s_free_l2_idx = find_catalog_by_fname(s_free_l2_name);
    s_cat_state = scan->incomplete || scan->result[0] < 0 || scan->result[1] < 0 ||
                  scan->count == LUT_MAX_CATALOG ? CAT_INCOMPLETE :
                  s_cat_cnt ? CAT_READY : CAT_EMPTY_VALID;
}

static void lut_scan_catalog(void)
{
    if (s_cat_state == CAT_SCANNING) return;
    catalog_forget();
    s_cat_state = CAT_SCANNING;
    s_cat_mount = catalog_mount();
    if (!s_api || !s_api->fs_dir_list || !lut_codec(s_api) || !ensure_heap_mem()) {
        s_cat_state = CAT_INCOMPLETE;
        return;
    }
    ScanCtx scan = {.items = s_mem->catalog, .manifest = (uint8_t *)s_mem->lut1_raw, .mount = s_cat_mount};
    lut_scan_manifest(&scan);
    scan.drv = 1;
    lut_scan_manifest(&scan);
    unsigned start = scan.count;
    scan.drv = 0;
    scan.result[0] = s_api->fs_dir_list("A:\\LUT", on_dir_entry, &scan);
    scan.drv = 1;
    scan.result[1] = s_api->fs_dir_list("B:\\LUT", on_dir_entry, &scan);
    sort_catalog_range_alpha(&scan, start, scan.count);
    uint8_t *io = get_dfs_io_buf(0);
    unsigned kept = start;
    for (unsigned i = start; i < scan.count; ++i) {
        if (lut_probe_entry_meta(s_api, scan.items + i, io)) scan.items[kept++] = scan.items[i];
        else scan.incomplete = 1;
    }
    scan.count = kept;
    lut_publish_catalog(&scan);
}

/* Count is not a validity bit. Even failed/busy scans wait for an
 * explicit retry or a mount event, never polling an absent card. */
static void lut_ensure_catalog(void) {
    if (s_cat_state != CAT_SCANNING && (s_cat_state == CAT_UNSEEN || !catalog_current(s_cat_mount)))
        lut_scan_catalog();
}

/* --- Active Recipe Resolution (Free LUT vs Preset Mode) --- */
static void get_active_recipe(const char **out_l1, int32_t *out_s1,
                              const char **out_l2, int32_t *out_s2,
                              uint8_t *out_style) {
    *out_l1 = ""; *out_s1 = 0;
    *out_l2 = ""; *out_s2 = 0;
    *out_style = S1_STYLE_UNSET;

    if (s_work_mode == LUT_WORK_FREE) {
        if (s_free_l1_idx > 0 && (uint32_t)s_free_l1_idx <= s_cat_cnt && s_mem)
            *out_l1 = s_mem->catalog[s_free_l1_idx - 1].fname;
        if (s_free_l2_idx > 0 && (uint32_t)s_free_l2_idx <= s_cat_cnt && s_mem)
            *out_l2 = s_mem->catalog[s_free_l2_idx - 1].fname;
        *out_s1 = s_free_str1;
        *out_s2 = s_free_str2;
        *out_style = (uint8_t)s_free_style;
    } else {
        if (s_preset_idx > 0 && s_preset_idx <= s_preset_cnt) {
            const S1LutPreset *pr = &s_presets[s_preset_idx - 1];
            *out_l1 = pr->lut1;
            *out_s1 = (int32_t)pr->str1;
            *out_l2 = pr->lut2;
            *out_s2 = (int32_t)pr->str2;
            *out_style = pr->style;
        }
    }
}

static int has_active_lut_recipe(void) {
    const char *l1, *l2;
    int32_t s1, s2;
    uint8_t st;
    get_active_recipe(&l1, &s1, &l2, &s2, &st);
    return ((l1[0] != '\0' && s1 > 0) || (l2[0] != '\0' && s2 > 0));
}

static void sync_edit_and_float_mirrors(void) {
    if (s_work_mode == LUT_WORK_FREE) {
        s_flt_str1 = s_free_str1;
        s_flt_str2 = s_free_str2;
    } else if (s_preset_idx > 0 && s_preset_idx <= s_preset_cnt) {
        const S1LutPreset *pr = &s_presets[s_preset_idx - 1];
        s_ed_l1_idx = find_catalog_by_fname(pr->lut1);
        s_ed_str1   = (int32_t)pr->str1;
        s_ed_l2_idx = find_catalog_by_fname(pr->lut2);
        s_ed_str2   = (int32_t)pr->str2;
        s_ed_style  = (int32_t)pr->style;
        s_flt_str1  = (int32_t)pr->str1;
        s_flt_str2  = (int32_t)pr->str2;
    } else {
        s_ed_l1_idx = 0; s_ed_str1 = 100;
        s_ed_l2_idx = 0; s_ed_str2 = 50;
        s_ed_style  = (int32_t)S1_STYLE_UNSET;
        s_flt_str1  = 0; s_flt_str2 = 0;
    }
}

/* --- Photo Style Linkage (strictly per user spec: OFF/Unset -> STD) --- */
static void lut_apply_style_linkage(void) {
    if (s_guest || !s_api || !s_api->style_apply_safe || !s_style_link)
        return;

    uint8_t target = S1_STYLE_STD;
    if (s_enabled && has_active_lut_recipe()) {
        const char *l1, *l2;
        int32_t s1, s2;
        uint8_t want = S1_STYLE_UNSET;
        get_active_recipe(&l1, &s1, &l2, &s2, &want);
        target = (want != S1_STYLE_UNSET && want < S1_STYLE_COUNT) ? want : S1_STYLE_STD;
    }
    int rc = s_api->style_apply_safe(target);
    if (rc == -2 && s_api->ui_show_toast)
        s_api->ui_show_toast("当前模式不支持该照片格调|Style Unsupported", S1_UI_TOAST_WARN);
}

/* --- Load Active Dual-LUT Slot (CACHE-ONLY during live switching: zero live .CUBE bake!) --- */
static int lut_ensure_slot_loaded(const char *fname, char loaded_name[64],
                                  uint32_t *raw_buf, uint32_t *out_grid) {
    if (!fname || !fname[0]) {
        loaded_name[0] = '\0';
        *out_grid = 0u;
        return 0;
    }
    unsigned which=loaded_name==s_loaded_l2;
    if (*out_grid != 0u && lut_str_ieq(loaded_name, fname)) {
        if (s1_diag_epoch(s_lv.diag)) s_origin[which]=1;
        return 0; /* Already resident in RAM! */
    }

    int idx = find_catalog_by_fname(fname);
    if (idx <= 0 || !s_mem) {
        loaded_name[0] = '\0';
        *out_grid = 0u;
        return -1;
    }
    uint8_t rebaked = 0u;
    uint32_t io_cap = 0u;
    uint8_t *io_ptr = get_dfs_io_buf(&io_cap);
    uint16_t *scratch_beef = s_mem->beef_scratch;
    int rc = lut_load_entry_ex(s_api, &s_mem->catalog[idx - 1], io_ptr, io_cap, scratch_beef,
                               raw_buf, out_grid, &rebaked, 0 /* cache-only! */, 0, 0, 0);
    if (rc != 0) {
        loaded_name[0] = '\0';
        *out_grid = 0u;
        if (s_api && s_api->ui_show_toast) {
            if (rc == LUT_ERR_NO_CACHE) {
                s_api->ui_show_toast(
                    "当前LUT还没有高速缓存，请到Lutista+设置中生成|LUT not cached: Build in Lutista+ Menu",
                    S1_UI_TOAST_WARN);
            } else {
                s_api->ui_show_toast(rc == -3 ? "LUT 校验失败|LUT CRC Error" : "LUT 读取失败|LUT Read Error",
                                     S1_UI_TOAST_WARN);
            }
        }
        return rc;
    }
    lut_str_copy(loaded_name, 64u, fname);
    if (s1_diag_epoch(s_lv.diag))
        s_origin[which]=s_mem->catalog[idx-1].fmt==S1_LUT_FMT_S1L ? 2 : 3;
    return 0;
}

static int lv_want_enable(void) {
    return (s_lv.monitor_buf || (!s_lv.hold_source &&
            (s_guest || (s_enabled && s_comp_ready && s_beef_ready)))) && s1_lv_beef_valid(&s_lv);
}

static int lut_playback_blocked(void) {
    return s_pb_entering || s1_lv_is_playback(&s_lv);
}

static uint32_t lut_bake_now_ms(void);
#include "lut_warm.h"
#if !defined(S1_HOST_TEST) || defined(S1_AVIO_LIFETIME_REPLAY)
#define SOURCE_PROOF 1
#endif
static uint8_t s_source_pending;
#include "lut_monitor.h"
#include "lut_source.h"

static int32_t s_photo_dither = 1;

static int has_photo_editor(void) {
    return s_api && s_api->abi_minor >= 5u &&
           S1_IMAGE_COVERS(s_api, photo_bind_playback) &&
           s1_imaging(s_api)->photo_begin_edit && s1_imaging(s_api)->photo_end_edit && s_photo_h >= 0;
}

/* Caller holds s_reconfig_busy. A declined edit never changes the live
 * recipe, including across estimate -> final and asynchronous batch work. */
static int has_photo_group(void) {
    return has_photo_editor() && S1_IMAGE_COVERS(s_api, photo_fast) && s1_imaging(s_api)->photo_bind_group && s1_imaging(s_api)->photo_select;
}

static int lut_begin_edit(int select) {
    if (!has_photo_editor() || !(select && has_photo_group() ?
        s1_imaging(s_api)->photo_select(s_photo_h) : s1_imaging(s_api)->photo_begin_edit(s_photo_h))) return 1;
    s_enabled = s_comp_ready;
    if (s_api->ui_show_toast) s_api->ui_show_toast("Photo busy", S1_UI_TOAST_WARN);
    __sync_lock_release(&s_reconfig_busy);
    return 0;
}

static void lut_end_edit(void) {
    if (has_photo_editor()) s1_imaging(s_api)->photo_end_edit(s_photo_h);
}

static void sync_photo_active(int active) {
    if (active) s_photo_dither = s_dither;
    if (s_api && s_api->photo_set_active && s_photo_h != S1_PHOTO_INVALID_HANDLE)
        (void)s_api->photo_set_active(s_photo_h, active ? 1 : 0);
}

static volatile uint32_t s_last_bake_ms = 0u;
static volatile uint32_t s_est_bake_ms  = 0u;
#ifdef S1_HOST_TEST
static uint32_t s_host_bake_tick_ms   = 1000u;
static uint32_t s_host_bake_tick_step = 42u;
static uint32_t lut_bake_now_ms(void) {
    uint32_t v = s_host_bake_tick_ms;
    s_host_bake_tick_ms += s_host_bake_tick_step;
    return v;
}
#else
static uint32_t lut_bake_now_ms(void) {
    return s1_smp_tick_ms();
}
#endif

/* 2016x2016 is MC892 1:1 S, not a preview. Preserve Fine for this
 * square still; 160x120 thumbnails and screen-nails remain 17^3. */
static int lut_fine_size(const S1PhotoPass *pass) {
    return pass->w >= 2560u || (pass->w == 2016u && pass->phys_h == 2016u);
}

static void lut_on_photo_pass(void *ctx, S1PhotoPass *pass) {
    (void)ctx;
    if (!pass || !s_comp_ready || !s_mem || (!s_enabled && !has_photo_editor()))
        return;
#ifndef S1_HOST_TEST
    /* Never bake any CDU pass while in Playback mode (disp_mode == 2, sole write @ 0x4A4C18
     * from 0x4BC3AA; restored to 1 @ 0x4BC2F0 on exit) or during 0x4BC3A4->0x4BC3AA entry! */
    if (*(const volatile uint8_t *)(uintptr_t)S1_RAM_LV_DISP_MODE == 2u || s_pb_entering != 0u) {
        s_pb_cdu_skips++;
        return;
    }
#endif
    uint8_t dmode = S1_LUT_DITHER_OFF;
    if (has_photo_editor() ? s_photo_dither : s_dither) {
        /* Auto-select STRONG 5:6:5 Bayer on DC-S1 V-Log (0x0A / 0x24) */
        dmode = (pass->photo_style_raw == 0x0Au || pass->photo_style_raw == 0x24u)
                ? S1_LUT_DITHER_STRONG : S1_LUT_DITHER_STD;
    }
    S1DiagPhoto *o = s1_diag_photo(s_lv.diag, pass);
    if (o) {
        o->source1 = s_lut1_grid ? s_origin[0] : 0;
        o->source2 = s_lut2_grid ? s_origin[1] : 0;
        if (o->source1 <= 3 && o->source2 <= 3) o->cache_hit = 2;
    }
    uint8_t         bake_grid = (uint8_t)s_comp_grid;
    const uint32_t *bake_lut  = s_mem->comp_ycbcr;
    if (bake_grid == 33u && !lut_fine_size(pass)) {
        bake_grid = 17u;
        bake_lut  = s_mem->comp_ycbcr17;
    }

    /* Dedicated single-core fast lane for small EXIF / Playback-Grid thumbnails (< 1024x1024,
     * e.g. 160x120 / 320x212 / 800x600): runs on CH1's core with dedicated bounce_tiny so it
     * NEVER touches s_smp, s_lut_bake_job, CH0's bounce[0..2], or shared timing stats! */
    if (pass->w < 1024u && pass->bake_h < 1024u) {
        s1_lut_bake_pass_single(pass, bake_grid, s_comp_is_mono,
                                dmode, s_mem->y17_hot, bake_lut, &s_mem->bounce_tiny);
        return;
    }

    uint32_t t0 = lut_bake_now_ms();
    s1_lut_bake_pass(&s_smp, s_api, pass, bake_grid, s_comp_is_mono,
                     dmode, s_mem->y17_hot, bake_lut, s_mem->bounce);
    uint32_t dt = (uint32_t)(lut_bake_now_ms() - t0);
    if (lut_fine_size(pass)) {
        /* On DC-S1 V2.40, Pass 1 of the 6000x4000 Main JPEG is a FULL-FRAME estimate
         * (is_est=1, decimated=0) so Pass 2 is skipped as DUP; distinguish true
         * strided decimated estimates via pass->decimated, NEVER pass->is_est! */
        if (pass->decimated) {
            s_est_bake_ms = dt;
        } else {
            uint32_t tot = dt + ((pass->skip_step > 1u) ? s_est_bake_ms : 0u);
            s_est_bake_ms  = 0u;
            s_last_bake_ms = (tot > 0u) ? tot : 1u;
        }
    } else if (s_last_bake_ms == 0u && !pass->decimated) {
        /* Pure-RAW fallback (no w>=2560 Main JPEG pass): record CH1 preview bake ms */
        s_last_bake_ms = (dt > 0u) ? dt : 1u;
    }
    if (!pass->decimated)
        s_baked_shots++;
}

static void lut_apply_all(int allow_style_switch) {
    /* Any direct apply supersedes pending debounced requests */
    s_defer_apply    = 0u;
    s_defer_style    = 0u;
    s_defer_hb_ticks = 0u;
#ifndef S1_HOST_TEST
    if (__sync_lock_test_and_set(&s_reconfig_busy, 1u) != 0u)
        return;
#else
    if (s_reconfig_busy != 0u)
        return;
    s_reconfig_busy = 1u;
#endif

    if (!lut_begin_edit(s_enabled)) return;
    s_source_pending = 0;
    s_last_apply_rc = 0;
    lut_ensure_catalog();
    sync_edit_and_float_mirrors();
    sync_ui_visibility();

    if (!s_enabled || !has_active_lut_recipe()) {
        s_comp_ready = 0u;
        s_beef_ready = 0u;
        sync_photo_active(0);
        if (!s_lv.monitor_buf) s1_lv_avio_sync(&s_lv, 0);
        if (allow_style_switch) lut_apply_style_linkage();
        goto out_unlock;
    }

    if (!ensure_heap_mem()) {
        s_comp_ready = 0u;
        s_beef_ready = 0u;
        sync_photo_active(0);
        if (!s_lv.monitor_buf) s1_lv_avio_sync(&s_lv, 0);
        goto out_unlock;
    }

    /* Drain any in-flight CDU bake BEFORE mutating s_mem->lut1_raw / comp_ycbcr! */
    s_comp_ready = 0u;
    sync_photo_active(0);

    const char *l1, *l2;
    int32_t s1, s2;
    uint8_t st;
    get_active_recipe(&l1, &s1, &l2, &s2, &st);

    int rc1 = 0, rc2 = 0;
    if (l1[0] != '\0' && s1 > 0)
        rc1 = lut_ensure_slot_loaded(l1, s_loaded_l1, s_mem->lut1_raw, &s_lut1_grid);
    else { s_loaded_l1[0] = '\0'; s_lut1_grid = 0u; }

    if (!rc1 && l2[0] != '\0' && s2 > 0)
        rc2 = lut_ensure_slot_loaded(l2, s_loaded_l2, s_mem->lut2_raw, &s_lut2_grid);
    else if (l2[0] == '\0' || s2 <= 0) { s_loaded_l2[0] = '\0'; s_lut2_grid = 0u; }

    /* Never publish half of a pair when a requested table fails verification. */
    if (rc1 || rc2) {
        s_last_apply_rc = rc1 ? rc1 : rc2;
        s_comp_ready = 0u;
        s_beef_ready = 0u;
        sync_photo_active(0);
        if (!s_lv.monitor_buf) s1_lv_avio_sync(&s_lv, 0);
        goto out_unlock;
    }
    const uint32_t *p1 = (s_lut1_grid != 0u && s1 > 0) ? s_mem->lut1_raw : 0;
    const uint32_t *p2 = (s_lut2_grid != 0u && s2 > 0) ? s_mem->lut2_raw : 0;
    if (!p1 && !p2) {
        s_comp_ready = 0u;
        s_beef_ready = 0u;
        if (!s_lv.monitor_buf) s1_lv_avio_sync(&s_lv, 0);
        if (allow_style_switch) lut_apply_style_linkage();
        goto out_unlock;
    }

    s_comp_grid = s1_lut_compose_dual_ex(
        p1, s_lut1_grid, s1,
        p2, s_lut2_grid, s2,
        s_bake_prec ? 33u : 17u,
        s_mem->comp_ycbcr, s_mem->comp_ycbcr17, s_mem->y17_hot,
        0, &s_comp_is_mono
    );
    s_comp_ready = 1u;

    if (s_api && s_api->photo_bump_cfg_gen)
        s_api->photo_bump_cfg_gen();
    sync_photo_active(1);

    int published = source_publish(1);
    if (allow_style_switch) lut_apply_style_linkage();
    if (published && !lut_playback_blocked()) s1_lv_avio_sync(&s_lv, lv_want_enable());

out_unlock:
    lut_end_edit();
#ifndef S1_HOST_TEST
    __sync_lock_release(&s_reconfig_busy);
#else
    s_reconfig_busy = 0u;
#endif
}

/* Zero-blocking switch scheduler for Live View 2-Row Quick Float:
 *   - Updates UI labels, mirrors & visibility immediately (0 ms visual lag).
 *   - When turning OFF (0 SD I/O) or outside Live View (Main Menu): applies immediately.
 *   - During Live View Float scrolling/dragging: coalesces rapid wheel spins & slider
 *     drags and defers SD read + LUT compose to uiTSK heartbeat (0x002BD8AC) once the
 *     user pauses for ~70 ms — or flushes immediately on SET / UP / BACK / Shutter! */
static void lut_schedule_apply(int allow_style_switch) {
    lut_ensure_catalog();
    sync_edit_and_float_mirrors();
    sync_ui_visibility();

    if (s_defer_mode_en && !s_batch_busy && s_enabled && has_active_lut_recipe() &&
        s_api && s_api->key_get_screen_state &&
        s_api->key_get_screen_state() == S1_KEY_SCOPE_LIVEVIEW) {
        if (allow_style_switch) s_defer_style = 1u;
        s_defer_last_ms  = lut_bake_now_ms();
        s_defer_hb_ticks = 0u;
        s_defer_apply    = 1u;
        return;
    }
    lut_apply_all(allow_style_switch);
}

static void lut_flush_deferred(void) {
    if (!s_defer_apply || s_batch_busy) return;
    int allow_style = (s_defer_style != 0u) ? 1 : 0;
    s_defer_apply    = 0u;
    s_defer_style    = 0u;
    s_defer_hb_ticks = 0u;
    lut_apply_all(allow_style);
}

static void lut_heartbeat_tick(void) {
    if ((s_batch_busy || s_reconfig_busy) && s_preview.ready) {
        S1Monitor m;
        if (!s1_imaging(s_api)->monitor_read(S1_MONITOR_V1, &m) && s1_monitor_grade(&m) && (!m.applied || s_batch_busy))
            preview_report(&m, S1_MON_BUSY);
    }
    if (s_batch_busy) {
        preview_event(0,0,1);
        if (s_lv.monitor_buf) preview_restore();
        return;
    }
    if (s_source_pending && !s_deferred_uitsk_sync && !s_reconfig_busy && !lut_playback_blocked() &&
        (s_guest || (s_enabled && s_comp_ready)) && source_publish(0))
        s1_lv_avio_sync(&s_lv, lv_want_enable());
    if (!s_reconfig_busy) preview_tick();
    else preview_event(0,0,2);
    if (s1_lv_is_playback(&s_lv)) {
        s_pb_entering = 0u;
    } else if (s_pb_entering > 0u) {
        s_pb_entering--;
    }
    if (s_deferred_uitsk_sync) {
        s_deferred_uitsk_sync = 0u;
        int published = (s_guest || (s_enabled && s_comp_ready)) && source_publish(1);
        lut_apply_style_linkage();
        if (published && !lut_playback_blocked()) s1_lv_avio_sync(&s_lv, lv_want_enable());
    } else if (s_pb_entering == 0u) {
        if (!s_source_pending || s_lv.monitor_buf || lut_playback_blocked())
            s1_lv_avio_tick(&s_lv, lv_want_enable());
        /* Standard's native OFF branch bypasses the combined apply
         * hook. A guest source (Film/LogC3) must not stay displaced by
         * a later stock selection. Only correct an observed overwrite
         * on a still-eligible route; never force a plane or external LUT. */
        if (!s_source_pending && s_guest && !s_lv.hold_source && !s_lv.monitor_buf && s_lv.applied && !s_lv.pending_dirty) {
            if (s1_lv_lcd_selected(&s_lv) || preview_menu()) s_preview.plain_miss = 0;
            else if (!s_preview.plain_miss && !preview_gate(9,0)) {
                s_preview.plain_miss = 1;
                s1_lv_avio_sync(&s_lv, 1);
            }
        } else s_preview.plain_miss = 0;
    }
    if (s_defer_apply) {
        s_defer_hb_ticks++;
        uint32_t dt = (uint32_t)(lut_bake_now_ms() - s_defer_last_ms);
        if (dt >= LUT_SWITCH_DEBOUNCE_MS || s_defer_hb_ticks >= LUT_SWITCH_DEBOUNCE_TICKS)
            lut_flush_deferred();
    }
}

static void lut_sched_hb_cb(void *ctx) {
    (void)ctx;
    lut_heartbeat_tick();
}

static void hook_ui_heartbeat(void) {
    /* Legacy v2.2 fallback when Core v2.3 unified s1_sched is unavailable */
    if (s_next_ui_hb) s_next_ui_hb();
    lut_heartbeat_tick();
}

/* --- AVIO Live View 9^3 Hardware 3-Hook Handlers --- */
static int lv_style_decision(uint32_t style)
{
    S1Monitor m;
    s_preview.armed = 0;
    if (style == 0x0b && s_preview.ready) {
        s_preview.internal = 0;
        preview_event(0, 9, 0x40);
        preview_unlink();
        return s_next_style_gate ? s_next_style_gate(style) : 0;
    }
    /* STD normally takes 4A4B2C -> 4A4BB4 and never visits 4A4C00.
     * Select that branch for one verified grade, not for guides/EI HUD. */
    if (preview_requested(&m)) {
        if (style != s_api->style_get_fw_raw()) {
            s_preview.probe = S1_MON_STYLE_RACE;
            s_preview.probe_gen = m.generation;
            s_preview.internal = 0;
            preview_unlink();
            return s_next_style_gate(style);
        }
        unsigned rr = preview_gate(9, &m);
        if (!rr && !s_lv.lcd_only) {
            if (s_preview.probe) s_preview.probe = S1_MON_NO_INTERNAL;
            s_preview.arm_gen = m.generation;
            s_preview.armed = 1;
        } else if (rr) {
            preview_report(&m, preview_status(rr));
            preview_unlink();
        }
    }
    return s1_lv_avio_on_style_gate(&s_lv, style, !s_lv.hold_source && preview_has_source(), s_preview.armed, s_next_style_gate);
}

static int hook_lv_style_gate(uint32_t style)
{
    int result = lv_style_decision(style);
    S1_OBSERVE(s_lv.diag, 'J', 1, 0x47, style, result, style, 0, 0, 0, s_pb_entering);
    return result;
}

static void hook_lv_lut_apply(uint32_t slot, uint32_t lcd_en, uint32_t hdmi_en)
{
    if (s_preview.ready) {
        S1Monitor m;
        int armed = s_preview.armed;
        s_preview.armed = 0;
        /* lcd_en is the stock LUT enable, not panel power. A stock OFF
         * qualifies only following the matching checked style branch. */
        s_preview.internal = slot <= 4 && !hdmi_en &&
                             (lcd_en == 1 || (!lcd_en && armed && preview_requested(&m) &&
                                              m.generation == s_preview.arm_gen && !preview_gate(9, &m)));
        if (s_preview.internal) {
            s_preview.stock_slot = slot;
            s_preview.stock_lcd = lcd_en;
        }
        /* A real combined call with external enable owns both outputs.
         * Never forward it with a shared slot bound to the monitor cube. */
        if (s_lv.monitor_buf && (hdmi_en || preview_recheck(6, s_lv.monitor_gen))) preview_unlink();
        s_preview.pending_restore = 0;
        if (!s_lv.monitor_buf) s_lv.lcd_only = 0;
        if (preview_hlg()) {
            s1_lv_restore_slot1(&s_lv);
            preview_event(0, 6, 0x41);
            s1_lv_forward(&s_lv, s_next_lv_apply, 3, slot, lcd_en, hdmi_en, slot, lcd_en, hdmi_en);
            return;
        }
    }
    s1_lv_avio_on_apply(&s_lv, slot, lcd_en, hdmi_en, lv_want_enable(), s_next_lv_apply);
}

/* MC892 0056C4E2..EC: cfg[12] points to fixed RAM populated by
 * 0056C906, not inline payload. Its 8-byte records contain a uint16_t
 * count and a uint32_t address; the first node follows the 4-byte header. */
static const volatile uint32_t *preview_descriptor(const void *cfg68)
{
    const uint32_t desc = S1_RAM_LV_OCTANTS;
    if (((const uint32_t *)cfg68)[12] != desc) return 0;
#ifdef S1_HOST_TEST
    return s_lv.mock_hw ? s_lv.mock_hw->octants : 0;
#else
    return (const volatile uint32_t *)(uintptr_t)desc;
#endif
}

static int preview_payload(const volatile uint32_t *oct, const uint16_t *cube)
{
    uint32_t address = (uint32_t)(uintptr_t)cube + 4u;
    for (unsigned i = 0; i < 8; ++i) {
        if ((oct[2*i] & 0xffff) != preview_counts[i] || oct[2*i+1] != address) return 0;
        address += 4 * preview_counts[i];
    }
    return 1;
}

static uint32_t preview_enqueue(uint32_t output, uint32_t layer, const void *cfg68,
                                const uint32_t *octants, uint32_t *forwarded)
{
    /* 2BEBC0 copies the outer 68 bytes, not the eight records. 2BEC08
     * saves the pointer and 48AC90 dereferences it later. Keep the
     * descriptor and its node data immutable for the same lifetime. */
    uint32_t cfg[17];
    for (unsigned i = 0; i < 17; ++i) cfg[i] = ((const uint32_t *)cfg68)[i];
    cfg[12] = (uint32_t)(uintptr_t)octants;
    return s1_lv_avio_on_hw_push(&s_lv, output, layer, cfg, lv_want_enable(),
                                s_next_hw_lut, forwarded);
}

static uint32_t hook_avio_hw_lut(uint32_t output, uint32_t layer, const void *cfg68)
{
    unsigned type = cfg68 ? *(const uint32_t *)cfg68 : 0;
    uint32_t before = s_preview.internal, forwarded = type;
    uint32_t rc;
    /* An explicit external OFF, not the absence of a callback, can
     * retire the last external observation. The RAM gates still apply. */
    if (output && output < 3 && cfg68 && !type) s_preview.external &= ~(1u << output);
    if (s_preview.ready && (type == 2 || (type && output != 0))) {
        s_preview.internal = 0;
        if (output) s_preview.external |= 1u << (output < 3 ? output : 3);
        preview_event(0, 7, 0x42);
    }
    /* LCD OFF clears the applied state, not the last positive route
     * observation. A normal profile can turn its own LUT off on every
     * refresh. The next heartbeat must be able to reinstall the grade. */
    if (!output && cfg68 && !type && s_lv.monitor_buf) preview_unlink();
    const uint16_t *cube = s_lv.monitor_buf;
    const volatile uint32_t *oct = type == 1 && (cube || __atomic_load_n(&s_preview.count, __ATOMIC_ACQUIRE) || s_mem) ?
                                   preview_descriptor(cfg68) : 0;
    const MonitorBlock *block = 0;
    const uint32_t *plain = 0;
    int bad_source = 0;
    unsigned generation = s_lv.monitor_gen;
    unsigned invalid = cube && preview_recheck(7, generation);
    unsigned mask = 0, checked_plane = 0;
    if (invalid) {
        preview_unlink();
        if (type != 1) s_preview.pending_restore = 0;
    }
    if (oct) {
        uint32_t first = oct[1];
        block = preview_owned(first);
        /* A stale address can arrive after unlink, or on another output.
         * Only suppress our own stale payload, never an unrelated stock LUT. */
        if (block && (output || block->data != s_lv.monitor_buf)) {
            static const uint32_t off[17] = {0};
            rc = s_next_hw_lut(output, layer, off);
            forwarded = 0;
            preview_event(0, 7, 0x43);
            goto observed;
        }
        if (!block && s_mem) for (unsigned i = 0; i < 3; ++i) {
            if (!source_octants[i][0] || first != source_octants[i][1]) continue;
            if ((!output && s_lv.hold_source) || !preview_has_source() || source_bank(i) != s_lv.beef_buf ||
                !preview_payload(oct, source_bank(i))) bad_source = 1;
            else plain = source_octants[i];
            break;
        }
    }
    int wanted = lv_want_enable();
    int check = !invalid && !output && type == 1 && cube;
    volatile uint32_t *ptrs = check ? s1_lv_slot_ptrs(&s_lv) : 0;
    unsigned error = 0;
    if (check) {
        checked_plane = 0x200;
        mask = s1_lv_plane_mask(&s_lv);
        if (!mask || layer != (mask & 0x10 ? 1u : 2u))
            error = S1_MON_LAYER_MISS;
        else if (!block || !ptrs || ptrs[1] != (uint32_t)(uintptr_t)cube || !preview_payload(oct, cube))
            error = S1_MON_TABLE_MISS;
    }
    if (check && !error) {
#ifdef PREVIEW_CONSUMER
        preview_expect((uint32_t)(uintptr_t)block->octants, layer);
#endif
        rc = preview_enqueue(output, layer, cfg68, block->octants, &forwarded);
        if (rc) error = S1_MON_PUSH_ERR;
        else if (forwarded != 1) error = S1_MON_NO_APPLY;
    } else if (block || bad_source) {
        /* A malformed owned descriptor is not a stock LUT. */
        forwarded = 0;
        rc = 2;
    } else if (plain) {
#ifdef SOURCE_PROOF
        int i = source_index((uint32_t)(uintptr_t)plain);
        rc = 2;
        if (s_source_hooks && output < 2 && i >= 0) {
            source_enter(&s_source_access);
            if (source_bank(i) == s_lv.beef_buf && preview_has_source()) {
                __atomic_fetch_add(&s_source_queued[i], 1, __ATOMIC_RELEASE);
                rc = preview_enqueue(output, layer, cfg68, plain, &forwarded);
                if (rc || forwarded != 1) __atomic_fetch_sub(&s_source_queued[i], 1, __ATOMIC_RELEASE);
            }
            source_done();
        }
        if (rc) forwarded = 0;
#else
        rc = preview_enqueue(output, layer, cfg68, plain, &forwarded);
#endif
    } else {
        rc = s1_lv_avio_on_hw_push(&s_lv, output, layer, cfg68, wanted, s_next_hw_lut, &forwarded);
    }
    if (check && cube == s_lv.monitor_buf && generation == s_lv.monitor_gen) {
        s_lv.monitor_pushed = !error;
        if (!error) {
            s_preview.pushed_layer = layer;
            s_preview.attempts = 0;
        } else {
            s_preview.push_error = error;
            s1_imaging(s_api)->monitor_applied(S1_MONITOR_V1, s_lv.monitor_gen, 0);
            if (S1_IMAGE_HAS(s_api, monitor_report)) s1_imaging(s_api)->monitor_report(s_lv.monitor_gen, error);
        }
    }
observed:
    S1_OBSERVE(s_lv.diag, 'W', 0, cfg68 ? 0x1ff | checked_plane : 0x1f3, output, layer, type, forwarded, rc, !!cfg68, before,
               s_preview.internal, s_lv.monitor_gen, mask);
    return rc;
}

static void hook_pb_enter(uint32_t arg)
{
    s_preview.armed = 0;
    s_pb_entering = 16u; /* ~200ms safety latch across 0x4BC3A4 -> 0x4BC3AA set_disp_mode(2) */
    preview_event(0, 9, 0x44);
    S1_OBSERVE(s_lv.diag, 'J', 2, 0x41, arg, 0, 0, 0, 0, 0, s_pb_entering);
    int wanted = lv_want_enable();
    preview_unlink();
    s_preview.pending_restore = 0;
    s1_lv_avio_on_pb_enter(&s_lv, wanted);
    if (s_next_pb_enter) s_next_pb_enter(arg);
}

/* --- KV Persistence (A/B Ping-Pong) --- */
static void make_preset_key(uint32_t idx, char out[8]) {
    out[0] = 'p'; out[1] = 'r';
    out[2] = (char)('0' + (idx / 10u) % 10u);
    out[3] = (char)('0' + (idx % 10u));
    out[4] = '\0';
}

static void lut_save_kv(int do_flush) {
    if (!s_api || s_kv == S1_KV_INVALID_HANDLE) return;
    (void)s_api->kv_set_i32(s_kv, "en",    s_enabled ? 1 : 0);
    (void)s_api->kv_set_i32(s_kv, "mode",  s_work_mode);
    (void)s_api->kv_set_i32(s_kv, "slink", s_style_link ? 1 : 0);
    (void)s_api->kv_set_i32(s_kv, "dith",  s_dither ? 1 : 0);
    (void)s_api->kv_set_i32(s_kv, "prec",  s_bake_prec ? 1 : 0);

    (void)s_api->kv_set_str(s_kv, "f_l1",  s_free_l1_name);
    (void)s_api->kv_set_i32(s_kv, "f_s1",  s_free_str1);
    (void)s_api->kv_set_str(s_kv, "f_l2",  s_free_l2_name);
    (void)s_api->kv_set_i32(s_kv, "f_s2",  s_free_str2);
    (void)s_api->kv_set_i32(s_kv, "f_st",  s_free_style);

    (void)s_api->kv_set_i32(s_kv, "p_cnt", s_preset_cnt);
    (void)s_api->kv_set_i32(s_kv, "p_idx", s_preset_idx);
    for (int32_t i = 0; i < s_preset_cnt && i < (int32_t)LUT_MAX_PRESETS; ++i) {
        char k[8];
        make_preset_key((uint32_t)i, k);
        (void)s_api->kv_set_blob(s_kv, k, &s_presets[i], (uint32_t)sizeof(S1LutPreset));
    }
    if (do_flush && s_api->kv_flush)
        (void)s_api->kv_flush();
}

static void lut_load_kv(void) {
    if (!s_api || s_kv == S1_KV_INVALID_HANDLE) return;
    int32_t v = 0;
    if (s_api->kv_get_i32(s_kv, "en", &v) == S1_KV_OK)    s_enabled    = v ? 1 : 0;
    if (s_api->kv_get_i32(s_kv, "mode", &v) == S1_KV_OK)  s_work_mode  = (v == LUT_WORK_PRESET) ? LUT_WORK_PRESET : LUT_WORK_FREE;
    if (s_api->kv_get_i32(s_kv, "slink", &v) == S1_KV_OK) s_style_link = v ? 1 : 0;
    if (s_api->kv_get_i32(s_kv, "dith", &v) == S1_KV_OK)  s_dither     = v ? 1 : 0;
    if (s_api->kv_get_i32(s_kv, "prec", &v) == S1_KV_OK)  s_bake_prec  = v ? 1 : 0;

    if (s_api->kv_get_str(s_kv, "f_l1", s_free_l1_name, sizeof(s_free_l1_name), 0) != S1_KV_OK)
        s_free_l1_name[0] = '\0';
    if (s_api->kv_get_i32(s_kv, "f_s1", &v) == S1_KV_OK && v >= 0 && v <= 100) s_free_str1 = v;
    if (s_api->kv_get_str(s_kv, "f_l2", s_free_l2_name, sizeof(s_free_l2_name), 0) != S1_KV_OK)
        s_free_l2_name[0] = '\0';
    if (s_api->kv_get_i32(s_kv, "f_s2", &v) == S1_KV_OK && v >= 0 && v <= 100) s_free_str2 = v;
    if (s_api->kv_get_i32(s_kv, "f_st", &v) == S1_KV_OK && v >= 0 && v < (int32_t)S1_STYLE_COUNT)
        s_free_style = v;

    /* Presets default to 0 (EMPTY!) when no KV entries exist */
    s_preset_cnt = 0;
    s_preset_idx = 0;
    if (s_api->kv_get_i32(s_kv, "p_cnt", &v) == S1_KV_OK && v > 0 && v <= (int32_t)LUT_MAX_PRESETS) {
        int32_t valid = 0;
        for (int32_t i = 0; i < v; ++i) {
            char k[8];
            make_preset_key((uint32_t)i, k);
            S1LutPreset tmp;
            uint32_t blen = 0u;
            if (s_api->kv_get_blob(s_kv, k, &tmp, (uint32_t)sizeof(tmp), &blen) == S1_KV_OK &&
                blen == (uint32_t)sizeof(tmp) && tmp.magic == LUT_PRESET_MAGIC) {
                tmp.name[sizeof(tmp.name) - 1u] = '\0';
                tmp.lut1[sizeof(tmp.lut1) - 1u] = '\0';
                tmp.lut2[sizeof(tmp.lut2) - 1u] = '\0';
                if (tmp.str1 > 100u) tmp.str1 = 100u;
                if (tmp.str2 > 100u) tmp.str2 = 100u;
                if (tmp.style >= S1_STYLE_COUNT) tmp.style = S1_STYLE_UNSET;
                s_presets[valid++] = tmp;
            }
        }
        s_preset_cnt = valid;
    }
    if (s_api->kv_get_i32(s_kv, "p_idx", &v) == S1_KV_OK && v >= 0 && v <= s_preset_cnt)
        s_preset_idx = v;
}

/* --- Dynamic Picker Callbacks --- */
static uint16_t pick_lut_count(void *ctx) {
    (void)ctx;
    /* Both renderers may query this from swap. Rescan only from the
     * configuration paths (including the existing Rescan LUTs action). */
    return (uint16_t)(s_cat_cnt + 1u); /* 0 = OFF, 1..s_cat_cnt = catalog */
}

static void pick_lut_label(uint16_t idx, char *buf, uint32_t cap, void *ctx) {
    (void)ctx;
    if (idx == 0u || !s_mem || idx > s_cat_cnt) {
        lut_str_copy(buf, cap, "OFF 关闭|OFF");
        return;
    }
    const S1LutCatalogEntry *e = &s_mem->catalog[idx - 1u];
    uint32_t p = append_str(buf, 0u, cap, e->title[0] ? e->title : e->fname);
    if (e->style != S1_STYLE_UNSET && s_api && s_api->style_short_tag) {
        p = append_str(buf, p, cap, " [");
        p = append_str(buf, p, cap, s_api->style_short_tag(e->style));
        (void)append_str(buf, p, cap, "]");
    }
}

static uint16_t pick_style_count(void *ctx) {
    (void)ctx;
    return (uint16_t)S1_STYLE_COUNT;
}

static void pick_style_label(uint16_t idx, char *buf, uint32_t cap, void *ctx) {
    (void)ctx;
    if (s_api && s_api->style_label)
        lut_str_copy(buf, cap, s_api->style_label((uint8_t)idx));
    else
        lut_str_copy(buf, cap, "STD");
}

static uint16_t pick_preset_count(void *ctx) {
    (void)ctx;
    return (uint16_t)(s_preset_cnt + 1); /* 0 = OFF or Empty hint */
}

static void pick_preset_label(uint16_t idx, char *buf, uint32_t cap, void *ctx) {
    (void)ctx;
    if (s_preset_cnt == 0) {
        lut_str_copy(buf, cap, "(空 - 请新建)|(Empty)");
        return;
    }
    if (idx == 0u || (int32_t)idx > s_preset_cnt) {
        lut_str_copy(buf, cap, "OFF 关闭|OFF");
        return;
    }
    const S1LutPreset *pr = &s_presets[idx - 1u];
    uint32_t p = append_str(buf, 0u, cap, pr->name[0] ? pr->name : "PRESET");
    if (pr->style != S1_STYLE_UNSET && s_api && s_api->style_short_tag) {
        p = append_str(buf, p, cap, " [");
        p = append_str(buf, p, cap, s_api->style_short_tag(pr->style));
        (void)append_str(buf, p, cap, "]");
    }
}

#include "lut_photo_fast.h"

/* --- UI Change Callbacks --- */
static void on_enabled_chg(int32_t v) {
    s_enabled = v ? 1 : 0;
    if (s_enabled && has_photo_group()) lut_apply_all(1);
    else lut_schedule_apply(1);
    lut_save_kv(0);
    if (s_enabled && s_api && s_api->ui_show_toast)
        s_api->ui_show_toast("仅支持照片直出\n视频为仅预览|Photo SOOC Only\nVideo Preview Only",
                             (uint8_t)(S1_UI_TOAST_INFO | S1_UI_TOAST_FLAG_LOW_PRI));
}

static void on_work_mode_chg(int32_t v) {
    s_work_mode = (v == LUT_WORK_PRESET) ? LUT_WORK_PRESET : LUT_WORK_FREE;
    lut_schedule_apply(1);
    lut_save_kv(0);
}

static void on_style_link_chg(int32_t v) {
    s_style_link = v ? 1 : 0;
    if (s_style_link) lut_apply_style_linkage();
    lut_save_kv(0);
}

static void on_dither_chg(int32_t v) {
    s_dither = v ? 1 : 0;
    if (has_photo_editor()) {
        if (s_comp_ready) {
            if (s1_imaging(s_api)->photo_begin_edit(s_photo_h)) {
                s_dither = s_photo_dither;
                return;
            }
            if (s_api->photo_bump_cfg_gen) s_api->photo_bump_cfg_gen();
            sync_photo_active(1);
            lut_end_edit();
        }
    } else if (s_api && s_api->photo_bump_cfg_gen) {
        s_api->photo_bump_cfg_gen();
    }
    lut_save_kv(0);
}

static void on_prec_chg(int32_t v) {
    s_bake_prec = v ? 1 : 0;
    lut_apply_all(0);
    lut_save_kv(1);
    if (s_api && s_api->ui_show_toast) {
        if (!s_bake_prec) {
            s_api->ui_show_toast(
                "已切至 17^3 高速 (无需重建缓存)|17^3 Fast (No rebuild needed)",
                S1_UI_TOAST_OK);
        } else if (s_comp_ready && s_comp_grid == 17u) {
            s_api->ui_show_toast(
                "33^3 精细 (当前LUT原生为17^3)|33^3 Fine (LUT is native 17^3)",
                S1_UI_TOAST_INFO);
        } else {
            s_api->ui_show_toast(
                "已切至 33^3 精细 (无需重建缓存)|33^3 Fine (No rebuild needed)",
                S1_UI_TOAST_OK);
        }
    }
}

static void on_free_l1_chg(int32_t idx) {
    s_free_l1_idx = idx;
    if (idx > 0 && (uint32_t)idx <= s_cat_cnt && s_mem) {
        const S1LutCatalogEntry *e = &s_mem->catalog[idx - 1];
        lut_str_copy(s_free_l1_name, sizeof(s_free_l1_name), e->fname);
        /* Auto-populate LUT 1's target Photo Style from file tag (can be overridden!) */
        s_free_style = (int32_t)e->style;
    } else {
        s_free_l1_name[0] = '\0';
        s_free_style = (int32_t)S1_STYLE_UNSET;
    }
    lut_schedule_apply(1);
    lut_save_kv(0);
}

static void on_free_str1_chg(int32_t v) {
    s_free_str1 = v;
    lut_schedule_apply(0);
    lut_save_kv(0);
}

static void on_free_l2_chg(int32_t idx) {
    s_free_l2_idx = idx;
    if (idx > 0 && (uint32_t)idx <= s_cat_cnt && s_mem)
        lut_str_copy(s_free_l2_name, sizeof(s_free_l2_name), s_mem->catalog[idx - 1].fname);
    else
        s_free_l2_name[0] = '\0';
    lut_schedule_apply(0);
    lut_save_kv(0);
}

static void on_free_str2_chg(int32_t v) {
    s_free_str2 = v;
    lut_schedule_apply(0);
    lut_save_kv(0);
}

static void on_free_style_chg(int32_t v) {
    s_free_style = v;
    lut_apply_style_linkage();
    lut_save_kv(0);
}

static void on_preset_sel_chg(int32_t idx) {
    if (s_preset_cnt == 0) { s_preset_idx = 0; return; }
    if (idx < 0 || idx > s_preset_cnt) idx = 0;
    s_preset_idx = idx;
    lut_schedule_apply(1);
    lut_save_kv(0);
}

/* Float-bar shared strength callbacks (routes to Free OR active Preset!) */
static void on_float_str1_chg(int32_t v) {
    s_flt_str1 = v;
    if (s_work_mode == LUT_WORK_FREE) {
        s_free_str1 = v;
    } else if (s_preset_idx > 0 && s_preset_idx <= s_preset_cnt) {
        s_presets[s_preset_idx - 1].str1 = (uint8_t)v;
        s_ed_str1 = v;
    }
    lut_schedule_apply(0);
    lut_save_kv(0);
}

static void on_float_str2_chg(int32_t v) {
    s_flt_str2 = v;
    if (s_work_mode == LUT_WORK_FREE) {
        s_free_str2 = v;
    } else if (s_preset_idx > 0 && s_preset_idx <= s_preset_cnt) {
        s_presets[s_preset_idx - 1].str2 = (uint8_t)v;
        s_ed_str2 = v;
    }
    lut_schedule_apply(0);
    lut_save_kv(0);
}

/* Edit-Preset Subpage Callbacks */
static void on_ed_l1_chg(int32_t idx) {
    if (s_preset_idx <= 0 || s_preset_idx > s_preset_cnt) return;
    S1LutPreset *pr = &s_presets[s_preset_idx - 1];
    s_ed_l1_idx = idx;
    if (idx > 0 && (uint32_t)idx <= s_cat_cnt && s_mem) {
        const S1LutCatalogEntry *e = &s_mem->catalog[idx - 1];
        lut_str_copy(pr->lut1, sizeof(pr->lut1), e->fname);
        pr->style = e->style;
        s_ed_style = (int32_t)e->style;
    } else {
        pr->lut1[0] = '\0';
    }
    lut_apply_all(1);
    lut_save_kv(0);
}

static void on_ed_str1_chg(int32_t v) {
    if (s_preset_idx <= 0 || s_preset_idx > s_preset_cnt) return;
    s_ed_str1 = v;
    s_presets[s_preset_idx - 1].str1 = (uint8_t)v;
    lut_apply_all(0);
    lut_save_kv(0);
}

static void on_ed_l2_chg(int32_t idx) {
    if (s_preset_idx <= 0 || s_preset_idx > s_preset_cnt) return;
    S1LutPreset *pr = &s_presets[s_preset_idx - 1];
    s_ed_l2_idx = idx;
    if (idx > 0 && (uint32_t)idx <= s_cat_cnt && s_mem)
        lut_str_copy(pr->lut2, sizeof(pr->lut2), s_mem->catalog[idx - 1].fname);
    else
        pr->lut2[0] = '\0';
    lut_apply_all(0);
    lut_save_kv(0);
}

static void on_ed_str2_chg(int32_t v) {
    if (s_preset_idx <= 0 || s_preset_idx > s_preset_cnt) return;
    s_ed_str2 = v;
    s_presets[s_preset_idx - 1].str2 = (uint8_t)v;
    lut_apply_all(0);
    lut_save_kv(0);
}

static void on_ed_style_chg(int32_t v) {
    if (s_preset_idx <= 0 || s_preset_idx > s_preset_cnt) return;
    s_ed_style = v;
    s_presets[s_preset_idx - 1].style = (uint8_t)v;
    lut_apply_style_linkage();
    lut_save_kv(0);
}

/* Preset CRUD (New / Rename via pure-ASCII English Modal + Delete) */
static void on_new_preset_named(int confirmed, const char *text, void *ctx) {
    (void)ctx;
    if (!confirmed || s_preset_cnt >= (int32_t)LUT_MAX_PRESETS) return;
    char nm[16];
    lut_str_copy(nm, sizeof(nm), text);
    if (nm[0] == '\0') {
        uint32_t p = append_str(nm, 0u, sizeof(nm), "PRESET_");
        (void)append_u32(nm, p, sizeof(nm), (uint32_t)(s_preset_cnt + 1));
    }

    S1LutPreset *pr = &s_presets[s_preset_cnt++];
    pr->magic = LUT_PRESET_MAGIC;
    lut_str_copy(pr->name, sizeof(pr->name), nm);
    /* Seed new preset from current Free LUT recipe so creating is effortless! */
    lut_str_copy(pr->lut1, sizeof(pr->lut1), s_free_l1_name);
    lut_str_copy(pr->lut2, sizeof(pr->lut2), s_free_l2_name);
    pr->str1  = (uint8_t)s_free_str1;
    pr->str2  = (uint8_t)s_free_str2;
    pr->style = (uint8_t)s_free_style;
    pr->flags = 0u;

    s_preset_idx = s_preset_cnt;
    lut_apply_all(1);
    lut_save_kv(1);
    if (s_api && s_api->ui_show_toast)
        s_api->ui_show_toast("已新建预设|Preset Created", S1_UI_TOAST_OK);
}

static int act_new_preset(void *ctx) {
    (void)ctx;
    if (s_preset_cnt >= (int32_t)LUT_MAX_PRESETS) {
        if (s_api && s_api->ui_show_toast)
            s_api->ui_show_toast("预设已满 (最多16组)|Max 16 Presets", S1_UI_TOAST_WARN);
        return -1;
    }
    if (s_api && s_api->ui_open_text_input)
        return s_api->ui_open_text_input("新建预设 (纯英文)|New Preset (ASCII)", "", 15u, on_new_preset_named, 0);
    return -1;
}

static void on_rename_preset_done(int confirmed, const char *text, void *ctx) {
    (void)ctx;
    if (!confirmed || !text || !text[0]) return;
    if (s_preset_idx <= 0 || s_preset_idx > s_preset_cnt) return;
    lut_str_copy(s_presets[s_preset_idx - 1].name, sizeof(s_presets[0].name), text);
    lut_save_kv(1);
    if (s_api && s_api->ui_show_toast)
        s_api->ui_show_toast("已重命名预设|Preset Renamed", S1_UI_TOAST_OK);
}

static int act_rename_preset(void *ctx) {
    (void)ctx;
    if (s_preset_idx <= 0 || s_preset_idx > s_preset_cnt) return -1;
    if (s_api && s_api->ui_open_text_input)
        return s_api->ui_open_text_input("重命名预设|Rename Preset",
                                         s_presets[s_preset_idx - 1].name, 15u,
                                         on_rename_preset_done, 0);
    return -1;
}

static int act_delete_preset(void *ctx) {
    (void)ctx;
    if (s_preset_idx <= 0 || s_preset_idx > s_preset_cnt) return -1;
    int32_t del_i = s_preset_idx - 1;
    for (int32_t i = del_i; i + 1 < s_preset_cnt; ++i)
        s_presets[i] = s_presets[i + 1];
    s_preset_cnt--;
    preset_marks = (S1UiFavorites){0};
    char k[8];
    make_preset_key((uint32_t)s_preset_cnt, k);
    if (s_api && s_api->kv_del) (void)s_api->kv_del(s_kv, k);

    if (s_preset_idx > s_preset_cnt) s_preset_idx = s_preset_cnt;
    lut_apply_all(1);
    lut_save_kv(1);
    if (s_api && s_api->ui_show_toast)
        s_api->ui_show_toast("已删除预设|Preset Deleted", S1_UI_TOAST_INFO);
    return 0;
}

static int on_batch_key_hook(const S1KeyEventInfo *ev, void *ctx) {
    (void)ctx;
    if (warming() && ev && ev->ev_type==S1_KEY_EV_PRESS &&
        (ev->key_id==S1_KEY_ID_SHUTTER_HALF || ev->key_id==S1_KEY_ID_SHUTTER_FULL ||
         ev->key_id==S1_KEY_ID_BACK || ev->key_id==S1_KEY_ID_BACK_ALT)) {
        warm_cancel=1; /* the configuration turn cleans up; never consume a shutter */
        return S1_KEY_PASS;
    }
    if (s_batch_busy)
        return S1_KEY_CONSUME_ALL;
    /* Immediately flush any debounced Live View LUT switch before capture, confirm, or UI exit! */
    if (s_defer_apply && ev && ev->ev_type == S1_KEY_EV_PRESS) {
        uint16_t k = ev->key_id;
        if (k == S1_KEY_ID_SHUTTER_HALF || k == S1_KEY_ID_SHUTTER_FULL ||
            k == S1_KEY_ID_CENTER       || k == S1_KEY_ID_JOY_CENTER ||
            k == S1_KEY_ID_UP           || k == S1_KEY_ID_JOY_UP ||
            k == S1_KEY_ID_BACK         || k == S1_KEY_ID_BACK_ALT ||
            k == S1_KEY_ID_Q_MENU) {
            lut_flush_deferred();
        }
    }
    return S1_KEY_PASS;
}

/* Pure RAM/SD active-LUT composition safe to invoke from background worker (zero UI/AVIO/Style FW calls!) */
static void lut_prepare_active_from_worker(void) {
    if (s1_diag_epoch(s_lv.diag)) s_origin[0]=s_origin[1]=255;
    sync_edit_and_float_mirrors();
    sync_ui_visibility();
    if (!s_enabled || !has_active_lut_recipe() || !s_mem)
        return;

    const char *l1, *l2;
    int32_t s1, s2;
    uint8_t st;
    get_active_recipe(&l1, &s1, &l2, &s2, &st);

    uint32_t io_cap = 0u;
    uint8_t *io_ptr = get_dfs_io_buf(&io_cap);
    uint16_t *scratch_beef = s_mem->beef_scratch;

    if (l1[0] != '\0' && s1 > 0) {
        int idx = find_catalog_by_fname(l1);
        uint8_t rb = 0u;
        if (idx > 0 && lut_load_entry_ex(s_api, &s_mem->catalog[idx - 1], io_ptr, io_cap,
                                         scratch_beef, s_mem->lut1_raw, &s_lut1_grid, &rb, 0, 0, 0, 0) == 0)
            lut_str_copy(s_loaded_l1, sizeof(s_loaded_l1), l1);
        else { s_loaded_l1[0] = '\0'; s_lut1_grid = 0u; return; }
    } else {
        s_loaded_l1[0] = '\0'; s_lut1_grid = 0u;
    }

    if (l2[0] != '\0' && s2 > 0) {
        int idx = find_catalog_by_fname(l2);
        uint8_t rb = 0u;
        if (idx > 0 && lut_load_entry_ex(s_api, &s_mem->catalog[idx - 1], io_ptr, io_cap,
                                         scratch_beef, s_mem->lut2_raw, &s_lut2_grid, &rb, 0, 0, 0, 0) == 0)
            lut_str_copy(s_loaded_l2, sizeof(s_loaded_l2), l2);
        else { s_loaded_l2[0] = '\0'; s_lut2_grid = 0u; return; }
    } else {
        s_loaded_l2[0] = '\0'; s_lut2_grid = 0u;
    }

    const uint32_t *p1 = (s_lut1_grid != 0u && s1 > 0) ? s_mem->lut1_raw : 0;
    const uint32_t *p2 = (s_lut2_grid != 0u && s2 > 0) ? s_mem->lut2_raw : 0;
    if (!p1 && !p2) return;

    s_comp_grid = s1_lut_compose_dual_ex(
        p1, s_lut1_grid, s1,
        p2, s_lut2_grid, s2,
        s_bake_prec ? 33u : 17u,
        s_mem->comp_ycbcr, s_mem->comp_ycbcr17, s_mem->y17_hot,
        0, &s_comp_is_mono
    );
    s_comp_ready = 1u;
    s_source_pending = 1;

    if (s_api && s_api->photo_bump_cfg_gen)
        s_api->photo_bump_cfg_gen();
    sync_photo_active(1);
    s_deferred_uitsk_sync = 1u;
}

typedef struct {
    uint32_t idx;
    uint32_t total;
    uint32_t updated_ms;
    const char *label;
} S1BatchProgCtx;

static const char k_batch_title[] = "生成 LUT 缓存|Building LUT Cache";
static const char k_check_title[] = "校验 LUT 缓存|Checking LUT Cache";

static void batch_release(void)
{
    if (s_batch_lease) s1_imaging(s_api)->media_release();
    s_batch_lease = 0;
}

static void batch_on_file_prog(uint32_t phase_pct, void *vctx) {
    S1BatchProgCtx *bc = vctx;
    if (!bc || !s_api || !s_api->ui_set_progress || !bc->total || phase_pct >= 100) return;
    uint32_t now = lut_bake_now_ms();
    if (now - bc->updated_ms < 200u) return;
    bc->updated_ms = now;
    uint32_t overall = (bc->idx * 100u + phase_pct) / bc->total;
    s_api->ui_set_progress(1, (uint16_t)(bc->idx + 1u), (uint16_t)bc->total, (uint8_t)overall,
                           phase_pct > 15 ? k_batch_title : k_check_title, bc->label);
}

#ifndef S1_HOST_TEST
/* Return the shared photo worker immediately. Only a single menu repaint
 * is needed after the completion toast expires. */
static void batch_toast_expired(void *ctx)
{
    (void)ctx;
    if (!s_batch_busy) *(volatile uint32_t *)(uintptr_t)0x026D22D8u = 1u;
}
#endif

static int lut_batch_worker_body(int is_async) {
    if (!s_api || !s_mem) return -1;

    uint32_t io_cap = 0u;
    uint8_t *io_ptr = get_dfs_io_buf(&io_cap);

    uint32_t built_cnt = 0u, already_cnt = 0u, fail_cnt = 0u;
    int write_failed = 0;
    S1BatchProgCtx bpc = {.total = s_cat_cnt, .updated_ms = lut_bake_now_ms()};
    uint16_t *scratch_beef = s_mem->beef_scratch;

    for (uint32_t i = 0u; i < s_cat_cnt; ++i) {
        S1LutCatalogEntry *e = &s_mem->catalog[i];
        if (!catalog_current(s_cat_mount) || lut_stop_reason(s_api, e->drv)) {
            ++fail_cnt;
            break;
        }
        bpc.idx = i;
        bpc.label = e->title[0] ? e->title : e->fname;
        batch_on_file_prog(0, &bpc);
        {
            uint32_t tmp_grid = 0u;
            uint8_t rebaked = 0u;
            /* Run single-core inside pinned s_batch_tid (smp = 0) to eliminate nested
             * 3-core SMP task re-pinning / TCB state races (~4 ms per 33^3 cube)! */
            int rc = lut_load_entry_ex(s_api, e, io_ptr, io_cap, scratch_beef,
                                       s_mem->lut1_raw, &tmp_grid, &rebaked,
                                       1 /* allow_bake */, 0 /* single-core */,
                                       batch_on_file_prog, &bpc);
            e->needs_rebuild = rc != 0;
            if (rc == 0) {
                if (rebaked) {
                    ++built_cnt;
                    /* Only a committed file needs a metadata flush interval.
                     * Cache hits still verify the source and the full target. */
                    if (s_api->yield_ms) s_api->yield_ms(4u);
                } else ++already_cnt;
            } else {
                fail_cnt++;
                if (rc == LUT_ERR_CACHE_WR || rc == -8) {
                    write_failed = rc == LUT_ERR_CACHE_WR;
                    break; /* also handles a card-full refusal */
                }
            }
        }
    }

    /* Either name can refer to a replaced or explicitly failed object. */
    s_loaded_l1[0] = s_loaded_l2[0] = '\0';
    s_lut1_grid = s_lut2_grid = 0u;

    if (is_async) {
        if (catalog_current(s_cat_mount) && !write_failed) lut_prepare_active_from_worker();
        batch_release();
        lut_end_edit();
#ifndef S1_HOST_TEST
        __sync_lock_release(&s_reconfig_busy);
#else
        s_reconfig_busy = 0u;
#endif
    } else {
        batch_release();
        lut_end_edit();
#ifndef S1_HOST_TEST
        __sync_lock_release(&s_reconfig_busy);
#else
        s_reconfig_busy = 0u;
#endif
        if (!write_failed && catalog_current(s_cat_mount)) lut_apply_all(1);
    }

    if (s_api->ui_show_toast) {
        uint32_t p = 0u;
        if (write_failed) {
            s_api->ui_show_toast("缓存写入失败，请重建|Cache write failed. Rebuild", S1_UI_TOAST_WARN);
        } else if (fail_cnt > 0u) {
            p = append_str(s_batch_msg, p, sizeof(s_batch_msg), "缓存完成: 新建 ");
            p = append_u32(s_batch_msg, p, sizeof(s_batch_msg), built_cnt);
            p = append_str(s_batch_msg, p, sizeof(s_batch_msg), " 失败 ");
            p = append_u32(s_batch_msg, p, sizeof(s_batch_msg), fail_cnt);
            p = append_str(s_batch_msg, p, sizeof(s_batch_msg), "|Cache: ");
            p = append_u32(s_batch_msg, p, sizeof(s_batch_msg), built_cnt);
            p = append_str(s_batch_msg, p, sizeof(s_batch_msg), " ok ");
            p = append_u32(s_batch_msg, p, sizeof(s_batch_msg), fail_cnt);
            (void)append_str(s_batch_msg, p, sizeof(s_batch_msg), " fail");
            s_api->ui_show_toast(s_batch_msg, S1_UI_TOAST_WARN);
        } else if (built_cnt > 0u) {
            p = append_str(s_batch_msg, p, sizeof(s_batch_msg), "缓存生成完成: 新增 ");
            p = append_u32(s_batch_msg, p, sizeof(s_batch_msg), built_cnt);
            p = append_str(s_batch_msg, p, sizeof(s_batch_msg), " 个|Cache Built: ");
            p = append_u32(s_batch_msg, p, sizeof(s_batch_msg), built_cnt);
            (void)append_str(s_batch_msg, p, sizeof(s_batch_msg), " new");
            s_api->ui_show_toast(s_batch_msg, S1_UI_TOAST_OK);
        } else {
            p = append_str(s_batch_msg, p, sizeof(s_batch_msg), "全部 ");
            p = append_u32(s_batch_msg, p, sizeof(s_batch_msg), already_cnt);
            p = append_str(s_batch_msg, p, sizeof(s_batch_msg), " 个LUT已有高速缓存|All ");
            p = append_u32(s_batch_msg, p, sizeof(s_batch_msg), already_cnt);
            (void)append_str(s_batch_msg, p, sizeof(s_batch_msg), " LUTs Cached");
            s_api->ui_show_toast(s_batch_msg, S1_UI_TOAST_OK);
        }
    }

    if (s_api->ui_set_progress)
        s_api->ui_set_progress(0, 0u, 0u, 0u, 0, 0);
#ifndef S1_HOST_TEST
    __asm__ volatile("dmb sy" ::: "memory");
#endif
    s_batch_busy = 0u;
#ifndef S1_HOST_TEST
    if (is_async && (s_api->struct_size >= offsetof(S1SdkApi, sched_post_deferred) + sizeof(s_api->sched_post_deferred) && s_api->sched_post_deferred))
        (void)s_api->sched_post_deferred(1060u, batch_toast_expired, 0);
#endif
    return (fail_cnt == 0u) ? 0 : -1;
}

#ifndef S1_HOST_TEST
static void lut_batch_aux_entry(void *ctx) {
    (void)ctx;
    (void)lut_batch_worker_body(1);
}

/* Reuse dormant SMP worker 0 (TID 297, 8 KiB stack) for async batch cache generation so
 * we NEVER consume DC-S1's 3rd free TID -> photo baking ALWAYS gets full 3-Core SMP (3C)! */
static int lut_batch_launch_async(void) {
    if (!s_mem) return 0;
    return s1_smp_pool_launch_aux(&s_smp, s_api, lut_batch_aux_entry, 0);
}
#endif

static int act_build_lut_cache(void *ctx) {
    (void)ctx;
    if (!s_api || warming() || !lut_codec(s_api)) return -1;
    const S1CacheV1 *gate = s1_sdk_cache(s_api);
    if (gate && gate->busy()) return -1;
#ifndef S1_HOST_TEST
    if (__sync_lock_test_and_set(&s_reconfig_busy, 1u) != 0u)
        return -1;
#else
    if (s_reconfig_busy != 0u)
        return -1;
    s_reconfig_busy = 1u;
#endif

    if (S1_IMAGE_HAS(s_api, media_try) && S1_IMAGE_HAS(s_api, media_release)) {
        if (!s1_imaging(s_api)->media_try()) {
            __sync_lock_release(&s_reconfig_busy);
            return -1;
        }
        s_batch_lease = 1;
    }
    if (!lut_begin_edit(0)) { batch_release(); return -1; }
    /* Reject user buttons/dials during batch cache generation (preserving hardware power switch!) */
    s_batch_busy = 1u;

    lut_ensure_catalog();

    if (!s_mem || s_cat_cnt == 0u) {
        batch_release();
        if (s_comp_ready) sync_photo_active(1);
        lut_end_edit();
        s_batch_busy = 0u;
#ifndef S1_HOST_TEST
        __sync_lock_release(&s_reconfig_busy);
#else
        s_reconfig_busy = 0u;
#endif
        if (s_api->ui_show_toast)
            s_api->ui_show_toast("LUT 目录无可用文件|No LUTs Found", S1_UI_TOAST_WARN);
        return 0;
    }

    /* Pause Live View & drain CDU ON uiTSK BEFORE spawning s_batch_tid! */
#ifndef S1_HOST_TEST
    unsigned old_comp=s_comp_ready, old_beef=s_beef_ready;
#endif
    s_comp_ready = 0u;
    s_beef_ready = 0u;
    sync_photo_active(0);
    s1_lv_avio_sync(&s_lv, 0);
    s_loaded_l1[0] = '\0'; s_lut1_grid = 0u;
    s_loaded_l2[0] = '\0'; s_lut2_grid = 0u;

    /* Pre-allocate Uncached 16 KiB dfs IO buffer on uiTSK before worker starts */
    (void)get_dfs_io_buf(0);

    /* Reserve the controls before the worker starts. Item zero keeps
     * the existing menu visible during short validations. */
    if (s_api->ui_set_progress)
        s_api->ui_set_progress(1, 0, (uint16_t)s_cat_cnt, 0, k_check_title, "");

#ifndef S1_HOST_TEST
    if (lut_batch_launch_async()) return 0;
    /* Never replace a failed launch with an unbounded uiTSK bake. The
     * original composed grids have not been written by a worker. */
    s_comp_ready=old_comp;
    s_beef_ready=old_beef;
    if (old_comp) sync_photo_active(1);
    batch_release();
    lut_end_edit();
    s_batch_busy=0;
    __sync_lock_release(&s_reconfig_busy);
    if (s_api->ui_set_progress) s_api->ui_set_progress(0,0,0,0,0,0);
    if (s_api->ui_show_toast) s_api->ui_show_toast("缓存任务忙，请重试|Cache task unavailable",S1_UI_TOAST_WARN);
    s_deferred_uitsk_sync=1;
    return -1;
#else
    return lut_batch_worker_body(0); /* deterministic manual-builder fixture only */
#endif
}

static void fmt_edit_preset_summary(char *buf, uint32_t cap) {
    if (s_preset_idx > 0 && s_preset_idx <= s_preset_cnt)
        lut_str_copy(buf, cap, s_presets[s_preset_idx - 1].name);
    else
        lut_str_copy(buf, cap, "--");
}

static void fmt_lut_status(char *buf, uint32_t cap) {
#ifdef SOURCE_PROOF
    if ((s_guest || (s_enabled && s_comp_ready)) && !s_source_hooks) {
        lut_str_copy(buf,cap,"监看不可用，可直出|Preview unavailable; photo LUT on");
        return;
    }
    if (s_source_pending) {
        lut_str_copy(buf,cap,"监看等待更新|Preview waiting for display");
        return;
    }
#endif
    if (s_mem && !s_cat_cnt) {
        lut_str_copy(buf, cap, s_cat_state == CAT_EMPTY_VALID ? "空目录，添加后重扫|Empty: add LUTs, rescan" :
                     s_cat_state == CAT_SCANNING ? "正在扫描|Scanning" :
                     s_cat_state == CAT_BUSY ? "存储忙，请重扫|Busy: rescan" :
                     "目录未就绪，请重扫|Not ready: rescan");
        return;
    }
    uint32_t p = 0u;
    p = append_str(buf, p, cap, "A:");
    p = append_u32(buf, p, cap, s_cat_cnt_a);
    if (s_cat_cnt == 0u || s_cat_cnt_b > 0u) {
        p = append_str(buf, p, cap, " B:");
        p = append_u32(buf, p, cap, s_cat_cnt_b);
    }
    if (s_cat_cnt_c > 0u) {
        p = append_str(buf, p, cap, " C:");
        p = append_u32(buf, p, cap, s_cat_cnt_c);
    }
    p = append_str(buf, p, cap, " PR:");
    p = append_u32(buf, p, cap, (uint32_t)s_preset_cnt);
    if (!s_mem) {
        (void)append_str(buf, p, cap, " NOHEAP");
    } else if (s_enabled && s_comp_ready) {
        if (s_smp.state == 0u)
            s1_smp_pool_warmup(&s_smp);
        p = append_str(buf, p, cap, " ");
        p = append_u32(buf, p, cap, s_comp_grid);
        p = append_str(buf, p, cap, "^3");
        if (s_comp_is_mono) p = append_str(buf, p, cap, "M");
        p = append_str(buf, p, cap, " SH:");
        p = append_u32(buf, p, cap, s_baked_shots);
        if (s_pb_cdu_skips > 0u) {
            p = append_str(buf, p, cap, " PB:");
            p = append_u32(buf, p, cap, s_pb_cdu_skips);
        }
        if (s_api && s_api->photo_get_stats) {
            S1PhotoStats pst;
            s_api->photo_get_stats(&pst);
            if (pst.err_addr > 0u || pst.err_geom > 0u) {
                p = append_str(buf, p, cap, " E:");
                p = append_u32(buf, p, cap, pst.err_addr);
                p = append_str(buf, p, cap, "/");
                p = append_u32(buf, p, cap, pst.err_geom);
                if (pst.last_err_w > 0u) {
                    p = append_str(buf, p, cap, " ");
                    p = append_u32(buf, p, cap, pst.last_err_w);
                    p = append_str(buf, p, cap, "x");
                    p = append_u32(buf, p, cap, pst.last_err_h);
                    p = append_str(buf, p, cap, "@");
                    static const char k_hx[] = "0123456789ABCDEF";
                    for (int sh = 28; sh >= 0 && p + 1u < cap; sh -= 4)
                        buf[p++] = k_hx[(pst.last_err_y_dma >> sh) & 0xFu];
                    if (cap > 0u) buf[p] = '\0';
                }
            }
        }
        p = append_str(buf, p, cap, " ");
        p = append_u32(buf, p, cap, (uint32_t)(1u + s_smp.workers));
        p = append_str(buf, p, cap, "C");
        if (s_smp.workers == 0u && s_smp.fail_code != 0u && p + 2u < cap) {
            buf[p++] = ':';
            buf[p++] = (char)s_smp.fail_code;
            buf[p]   = '\0';
        }
        if (s_last_bake_ms > 0u) {
            p = append_str(buf, p, cap, " ");
            p = append_u32(buf, p, cap, s_last_bake_ms);
            p = append_str(buf, p, cap, "ms");
        }
#ifndef S1_HOST_TEST
        if (s_api && s_api->heap_get_stats) {
            S1HeapStats hst;
            s_api->heap_get_stats(&hst);
            if (hst.pool_base >= 0x16100000u)
                (void)append_str(buf, p, cap, "U");
        }
#endif
    } else if (s_enabled && s_last_apply_rc == LUT_ERR_NO_CACHE && s_lut_parse_scratch.last_cache_rc != 0) {
        p = append_str(buf, p, cap, " NOCACHE(");
        int32_t cr = s_lut_parse_scratch.last_cache_rc;
        if (cr < 0) { p = append_str(buf, p, cap, "-"); cr = -cr; }
        p = append_u32(buf, p, cap, (uint32_t)cr);
        (void)append_str(buf, p, cap, ")");
    } else {
        (void)append_str(buf, p, cap, " BYPASS");
    }
}

/* --- Declarative UI Tables (Mutable so sync_ui_visibility() toggles S1_UI_FLAG_HIDDEN) --- */
static S1UiItem s_edit_preset_items[] = {
    {
        .type = S1_UI_ACTION, .flags = 0u, .persist_id = 0u,
        .label = "预设名称 (纯英文)|Preset Name",
        .u.action = { "重命名|Rename", act_rename_preset, 0 }
    },
    {
        .type = S1_UI_PICKER, .flags = 0u, .persist_id = 0u,
        .label = "LUT 1",
        .u.picker = { &s_ed_l1_idx, 0, 0u, pick_lut_count, pick_lut_label, 0, on_ed_l1_chg }
    },
    {
        .type = S1_UI_INT, .flags = 0u, .persist_id = 0u,
        .label = "LUT 1 强度|LUT 1 Strength",
        .u.num = { &s_ed_str1, 0, 100, 5, 4, 0, "%", on_ed_str1_chg }
    },
    {
        .type = S1_UI_PICKER, .flags = 0u, .persist_id = 0u,
        .label = "LUT 2",
        .u.picker = { &s_ed_l2_idx, 0, 0u, pick_lut_count, pick_lut_label, 0, on_ed_l2_chg }
    },
    {
        .type = S1_UI_INT, .flags = 0u, .persist_id = 0u,
        .label = "LUT 2 强度|LUT 2 Strength",
        .u.num = { &s_ed_str2, 0, 100, 5, 4, 0, "%", on_ed_str2_chg }
    },
    {
        .type = S1_UI_PICKER, .flags = 0u, .persist_id = 0u,
        .label = "目标照片格调|Target Style",
        .u.picker = { &s_ed_style, 0, 0u, pick_style_count, pick_style_label, 0, on_ed_style_chg }
    },
};

static const S1UiPage s_edit_preset_page = {
    .title = "编辑预设|Edit Preset",
    .items = s_edit_preset_items,
    .count = (uint16_t)(sizeof(s_edit_preset_items) / sizeof(s_edit_preset_items[0])),
};

/* Main Menu Indices */
enum {
    MI_ENABLE = 0,
    MI_MODE,
    MI_FREE_L1,
    MI_FREE_S1,
    MI_FREE_L2,
    MI_FREE_S2,
    MI_FREE_STYLE,
    MI_PR_ACTIVE,
    MI_PR_NEW,
    MI_PR_EDIT,
    MI_PR_DEL,
    MI_STYLE_LINK,
    MI_DITHER,
    MI_PREC,
    MI_RESCAN,
    MI_BUILD_CACHE,
    MI_STATUS,
    MI_COUNT
};

static S1UiItem s_main_items[MI_COUNT] = {
    [MI_ENABLE] = {
        .type = S1_UI_TOGGLE, .flags = 0u, .persist_id = 0u,
        .label = "启用 LUT (监看+直出)|Enable LUT",
        .u.toggle = { &s_enabled, on_enabled_chg }
    },
    [MI_MODE] = {
        .type = S1_UI_ENUM, .flags = 0u, .persist_id = 0u,
        .label = "工作模式|Work Mode",
        .u.enm = { &s_work_mode, k_work_mode_opts, 2u, on_work_mode_chg }
    },
    [MI_FREE_L1] = {
        .type = S1_UI_PICKER, .flags = 0u, .persist_id = 0u,
        .label = "LUT 1",
        .u.picker = { &s_free_l1_idx, 0, 0u, pick_lut_count, pick_lut_label, 0, on_free_l1_chg }
    },
    [MI_FREE_S1] = {
        .type = S1_UI_INT, .flags = 0u, .persist_id = 0u,
        .label = "LUT 1 强度|LUT 1 Strength",
        .u.num = { &s_free_str1, 0, 100, 5, 4, 0, "%", on_free_str1_chg }
    },
    [MI_FREE_L2] = {
        .type = S1_UI_PICKER, .flags = 0u, .persist_id = 0u,
        .label = "LUT 2 (叠加)|LUT 2 (Stack)",
        .u.picker = { &s_free_l2_idx, 0, 0u, pick_lut_count, pick_lut_label, 0, on_free_l2_chg }
    },
    [MI_FREE_S2] = {
        .type = S1_UI_INT, .flags = 0u, .persist_id = 0u,
        .label = "LUT 2 强度|LUT 2 Strength",
        .u.num = { &s_free_str2, 0, 100, 5, 4, 0, "%", on_free_str2_chg }
    },
    [MI_FREE_STYLE] = {
        .type = S1_UI_PICKER, .flags = 0u, .persist_id = 0u,
        .label = "LUT 1 目标格调|LUT 1 Style",
        .u.picker = { &s_free_style, 0, 0u, pick_style_count, pick_style_label, 0, on_free_style_chg }
    },
    [MI_PR_ACTIVE] = {
        .type = S1_UI_PICKER, .flags = 0u, .persist_id = 0u,
        .label = "当前预设|Active Preset",
        .u.picker = { &s_preset_idx, 0, 0u, pick_preset_count, pick_preset_label, 0, on_preset_sel_chg }
    },
    [MI_PR_NEW] = {
        .type = S1_UI_ACTION, .flags = 0u, .persist_id = 0u,
        .label = "新建预设|New Preset",
        .u.action = { "新建|Add", act_new_preset, 0 }
    },
    [MI_PR_EDIT] = {
        .type = S1_UI_SUBPAGE, .flags = 0u, .persist_id = 0u,
        .label = "编辑当前预设|Edit Preset",
        .u.subpage = { &s_edit_preset_page, fmt_edit_preset_summary }
    },
    [MI_PR_DEL] = {
        .type = S1_UI_ACTION, .flags = S1_UI_FLAG_CONFIRM, .persist_id = 0u,
        .label = "删除当前预设|Delete Preset",
        .u.action = { "删除|Delete", act_delete_preset, 0 }
    },
    [MI_STYLE_LINK] = {
        .type = S1_UI_TOGGLE, .flags = 0u, .persist_id = 0u,
        .label = "照片格调联动|Style Linkage",
        .u.toggle = { &s_style_link, on_style_link_chg }
    },
    [MI_DITHER] = {
        .type = S1_UI_TOGGLE, .flags = 0u, .persist_id = 0u,
        .label = "Bayer 防断层|Bayer Dither",
        .u.toggle = { &s_dither, on_dither_chg }
    },
    [MI_PREC] = {
        .type = S1_UI_ENUM, .flags = 0u, .persist_id = 0u,
        .label = "直出精度|Bake Precision",
        .u.enm = { &s_bake_prec, k_prec_opts, 2u, on_prec_chg }
    },
    [MI_RESCAN] = {
        .type = S1_UI_ACTION, .flags = 0u, .persist_id = 0u,
        .label = "刷新卡内 LUT|Rescan LUTs",
        .u.action = { "扫描|Scan", act_rescan_luts, 0 }
    },
    [MI_BUILD_CACHE] = {
        .type = S1_UI_ACTION, .flags = 0u, .persist_id = 0u,
        .label = "生成高速缓存|Build LUT Cache",
        .u.action = { "生成|Build", act_build_lut_cache, 0 }
    },
    [MI_STATUS] = {
        .type = S1_UI_INFO, .flags = 0u, .persist_id = 0u,
        .label = "运行状态|Status",
        .u.info = { 500u, fmt_lut_status }
    },
};

/* 2-Row Live View Quick Float Strip (Row 1 adaptive, Row 2 adjusts focused Row 1 item!) */
enum {
    FI_ENABLE = 0,
    FI_MODE,
    FI_PRESET,
    FI_LUT1,
    FI_STR1,
    FI_LUT2,
    FI_STR2,
    FI_STYLE_LINK,
    FI_FREE_STYLE,
    FI_COUNT
};

static S1UiItem s_float_items[FI_COUNT] = {
    [FI_ENABLE] = {
        .type = S1_UI_TOGGLE, .flags = S1_UI_FLAG_FLOAT_SET_CLOSE, .persist_id = 0u,
        .label = "LUT开关|LUT",
        .u.toggle = { &s_enabled, on_enabled_chg }
    },
    [FI_MODE] = {
        .type = S1_UI_ENUM, .flags = 0u, .persist_id = 0u,
        .label = "模式|Mode",
        .u.enm = { &s_work_mode, k_work_mode_opts, 2u, on_work_mode_chg }
    },
    [FI_PRESET] = {
        .type = S1_UI_PICKER, .flags = S1_UI_FLAG_FAVORITES, .persist_id = 0u,
        .label = "当前预设|Preset",
        .u.picker = { &s_preset_idx, 0, 0u, pick_preset_count, pick_preset_label, &preset_marks, on_preset_sel_chg }
    },
    [FI_LUT1] = {
        .type = S1_UI_PICKER, .flags = S1_UI_FLAG_FAVORITES, .persist_id = 0u,
        .label = "LUT 1",
        .u.picker = { &s_free_l1_idx, 0, 0u, pick_lut_count, pick_lut_label, &lut_marks, on_free_l1_chg }
    },
    [FI_STR1] = {
        .type = S1_UI_INT, .flags = 0u, .persist_id = 0u,
        .label = "LUT1强度|Str 1",
        .u.num = { &s_flt_str1, 0, 100, 5, 4, 0, "%", on_float_str1_chg }
    },
    [FI_LUT2] = {
        .type = S1_UI_PICKER, .flags = S1_UI_FLAG_FAVORITES, .persist_id = 0u,
        .label = "LUT 2",
        .u.picker = { &s_free_l2_idx, 0, 0u, pick_lut_count, pick_lut_label, &lut_marks, on_free_l2_chg }
    },
    [FI_STR2] = {
        .type = S1_UI_INT, .flags = 0u, .persist_id = 0u,
        .label = "LUT2强度|Str 2",
        .u.num = { &s_flt_str2, 0, 100, 5, 4, 0, "%", on_float_str2_chg }
    },
    [FI_STYLE_LINK] = {
        .type = S1_UI_TOGGLE, .flags = 0u, .persist_id = 0u,
        .label = "格调联动|Link",
        .u.toggle = { &s_style_link, on_style_link_chg }
    },
    [FI_FREE_STYLE] = {
        .type = S1_UI_PICKER, .flags = 0u, .persist_id = 0u,
        .label = "目标格调|Style",
        .u.picker = { &s_free_style, 0, 0u, pick_style_count, pick_style_label, 0, on_free_style_chg }
    },
};

static void set_hidden(S1UiItem *it, int hide) {
    if (hide) it->flags |= S1_UI_FLAG_HIDDEN;
    else      it->flags &= (uint8_t)~S1_UI_FLAG_HIDDEN;
}

static void sync_ui_visibility(void) {
    int is_free = (s_work_mode == LUT_WORK_FREE);
    int has_pr  = (!is_free && s_preset_idx > 0 && s_preset_idx <= s_preset_cnt);

    /* Main Menu adaptive rows */
    set_hidden(&s_main_items[MI_FREE_L1],    !is_free);
    set_hidden(&s_main_items[MI_FREE_S1],    !is_free);
    set_hidden(&s_main_items[MI_FREE_L2],    !is_free);
    set_hidden(&s_main_items[MI_FREE_S2],    !is_free);
    set_hidden(&s_main_items[MI_FREE_STYLE], !is_free);

    set_hidden(&s_main_items[MI_PR_ACTIVE],  is_free);
    set_hidden(&s_main_items[MI_PR_NEW],     is_free);
    set_hidden(&s_main_items[MI_PR_EDIT],    !has_pr);
    set_hidden(&s_main_items[MI_PR_DEL],     !has_pr);

    /* 2-Row Float adaptive strip:
     *   Free  : | LUT开关 | 模式 | LUT 1 | LUT1强度 | LUT 2 | LUT2强度 | 格调联动 | 目标格调 |
     *   Preset: | LUT开关 | 模式 | 当前预设 | (LUT1强度 | LUT2强度 when preset active) | 格调联动 | */
    set_hidden(&s_float_items[FI_PRESET],     is_free);
    set_hidden(&s_float_items[FI_LUT1],       !is_free);
    set_hidden(&s_float_items[FI_STR1],       (!is_free && !has_pr));
    set_hidden(&s_float_items[FI_LUT2],       !is_free);
    set_hidden(&s_float_items[FI_STR2],       (!is_free && !has_pr));
    set_hidden(&s_float_items[FI_FREE_STYLE], !is_free);
}

static const S1UiPluginDesc s_lut_ui_desc = {
    .tab_title        = "LUT",
    .main_items       = s_main_items,
    .main_count       = (uint16_t)MI_COUNT,
    .float_items      = s_float_items,
    .float_count      = (uint16_t)FI_COUNT,
    .default_hotkey   = S1_KEY_FN1,
    .default_float_en = 1u,
};

#ifndef S1_HOST_TEST
__attribute__((section(".text.plugin_init")))
#endif
int plugin_init(const S1SdkApi *api) {
    if (!api || api->abi_major != 2u || api->abi_minor < 5u || !lut_codec(api) || !api->ui_register_plugin)
        return -1;

    s_api = api;
    s_kv  = api->kv_open_self ? api->kv_open_self() : S1_KV_INVALID_HANDLE;
    s_beef_idx = 0u;
    s_reconfig_busy = 0u;
    s1_lv_avio_init(&s_lv, api, source_bank(0));
    s_source_pending = 0;
    s_bake_diag = s_lv.diag;

    /* Load saved settings & presets (initially empty if none saved), then scan A:\LUT\ & B:\LUT\ */
    s_cat_state = CAT_UNSEEN;
    lut_load_kv();
    lut_scan_catalog();
    sync_edit_and_float_mirrors();
    sync_ui_visibility();

    /* Install verified %4 == 0 AVIO Live View 9^3 LUT BL hooks & uiTSK scheduler tick */
    s_defer_mode_en  = 0u;
    s_defer_apply    = 0u;
    s_defer_style    = 0u;
    s_defer_hb_ticks = 0u;
    s_sched_hb_id    = S1_SCHED_INVALID_ID;
    /* Keep the original callbacks independent. All four must be live
     * before the monitor service is eligible to change the slot. */
    unsigned avio_error = S1_MON_NO_HOOK;
    s_preview.ready = s_preview.internal = s_preview.pending_restore = 0;
    s_preview.external = s_preview.retry = s_preview.ticked = s_preview.armed = 0;
    s_preview.probe = s_preview.redraw = 0;
    if (api->hook_bl) {
        int style = api->hook_bl(S1_SITE_LV_STYLE_GATE, (void *)hook_lv_style_gate,
                           &s_hid_style_gate, (void **)&s_next_style_gate) == S1_HOOK_OK;
        int apply = api->hook_bl(S1_SITE_LV_LUT_APPLY, (void *)hook_lv_lut_apply,
                           &s_hid_lv_apply, (void **)&s_next_lv_apply) == S1_HOOK_OK;
        int push = api->hook_bl(S1_SITE_AVIO_HW_LUT_PUSH, (void *)hook_avio_hw_lut,
                           &s_hid_hw_lut, (void **)&s_next_hw_lut) == S1_HOOK_OK;
        int playback = api->hook_bl(S1_SITE_PLAYBACK_ENTER, (void *)hook_pb_enter,
                           &s_hid_pb_enter, (void **)&s_next_pb_enter) == S1_HOOK_OK;
        avio_error = !style || !s_next_style_gate ? S1_MON_NO_STYLE_HK :
                     !apply || !s_next_lv_apply   ? S1_MON_NO_APPLY_HK :
                     !push || !s_next_hw_lut      ? S1_MON_NO_PUSH_HK :
                     !playback || !s_next_pb_enter ? S1_MON_NO_PB_HK : 0;
    }
#ifdef SOURCE_PROOF
    if (!avio_error) {
        source_init_hooks();
        if (!s_source_hooks) avio_error = S1_MON_NO_HOOK;
    }
#endif
    if (api->abi_minor >= 3u && api->sched_add_timer) {
        s_sched_hb_id = api->sched_add_timer(0u, lut_sched_hb_cb, 0);
        if (s_sched_hb_id != S1_SCHED_INVALID_ID) {
#ifndef S1_HOST_TEST
            s_defer_mode_en = 1u;
#endif
        }
    } else if (api->hook_bl) {
        if (api->hook_bl(S1_SITE_UI_HEARTBEAT, (void *)hook_ui_heartbeat,
                         &s_hid_ui_hb, (void **)&s_next_ui_hb) == S1_HOOK_OK) {
#ifndef S1_HOST_TEST
            s_defer_mode_en = 1u;
#endif
        }
    }

    /* Register permanent batch key-lockout & uiTSK deferred sync hook (zero cross-thread register/unregister!).
     * IMPORTANT: Do NOT include S1_KEY_EV_LONG_PRESS on S1_KEY_ID_ANY, otherwise s1_key would
     * defer rising edges on every button across all screens! */
    warm_keys=warm_turn=0;
    if (api->key_register) {
        S1KeyHookSpec lk = {
            .key_id        = S1_KEY_ID_ANY,
            .events        = S1_KEY_EV_PRESS | S1_KEY_EV_REPEAT | S1_KEY_EV_RELEASE,
            .scope         = S1_KEY_SCOPE_ALL,
            .long_press_ms = 0u,
            .priority      = 255u,
            .reserved      = 0u,
            .cb            = on_batch_key_hook,
            .ctx           = 0,
        };
        warm_keys=api->key_register(&lk)>=0;
    }

    /* Register SOOC JPEG Direct-YCbCr baker with Core Photo Pipeline Service */
    if (api->photo_register) {
        S1PhotoEffectSpec pspec;
        pspec.plugin_fourcc = 0x4C555450u; /* "LUTP" */
        pspec.flags         = S1_PHOTO_FLAG_DECIMATED_NV16 | S1_PHOTO_FLAG_NV12 | S1_PHOTO_FLAG_HIGHRES_JPEG;
        pspec.min_w         = 64u;
        pspec.min_h         = 48u;
        pspec.ctx           = 0;
        pspec.process       = lut_on_photo_pass;
        s_photo_h = api->photo_register(&pspec);
        if (has_photo_group())
            s1_imaging(api)->photo_bind_group(s_photo_h, lut_group_off, &fast);
        if (has_photo_editor() && s1_imaging(api)->photo_bind_playback &&
            s_hid_pb_enter != S1_HOOK_INVALID_ID)
            s1_imaging(api)->photo_bind_playback(s_photo_h, lut_playback_blocked);
    }

    if (api->ui_register_plugin(&s_lut_ui_desc) < 0)
        return -2;

    warm_deinit=(api->struct_size >= offsetof(S1SdkApi, deinit_register) + sizeof(api->deinit_register) && api->deinit_register) && api->deinit_register(preview_shutdown,0)>=0;
    if (warm_deinit && S1_IMAGE_HAS(api, monitor_read) && S1_IMAGE_HAS(api, monitor_applied))
        s_preview.ready = !avio_error && s_sched_hb_id != S1_SCHED_INVALID_ID && api->dcache_clean &&
            api->heap_alloc && api->heap_free && api->heap_get_stats && api->key_get_screen_state &&
            api->style_get_fw_raw && api->style_from_fw_raw;
    if (S1_IMAGE_HAS(api, monitor_report) && S1_IMAGE_HAS(api, monitor_read)) {
        S1Monitor m;
        if (!s1_imaging(api)->monitor_read(S1_MONITOR_V1,&m))
            preview_report(&m,avio_error ? avio_error :
                s_sched_hb_id == S1_SCHED_INVALID_ID ? S1_MON_NO_TIMER :
                !s_preview.ready ? S1_MON_NO_SDK : S1_MON_NO_TICK);
    }

    /* Apply persisted LUT silently on boot (avoid jarring style switch mid-boot) */
    if (s_enabled && has_active_lut_recipe())
        lut_apply_all(0);

    if (api->log_str) api->log_str("LUT_PLUGIN_OK");
    return 0;
}
