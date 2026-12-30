/* One validated wallpaper for both layouts and the optional shooting page. */
#ifndef S1_UI_STOCK_WALLPAPER_H
#define S1_UI_STOCK_WALLPAPER_H

#include "s1_fw_syms.h"
#include "s1_menu_photo_abi.h"

#define WALL_W 12u
#define WALL_H 8u
#define WALL_CELLS (WALL_W * WALL_H)
#define WALL_PIXELS (WALL_CELLS * 3u)
#define WALL_HEADER 16u
#define WALL_BYTES (WALL_HEADER + WALL_PIXELS)
#define WALL_MAX 32u

static const S1SdkApi *wall_sdk;
static unsigned wall_cache(unsigned action, uint32_t ticket) {
    if (host && host->struct_size >= offsetof(S1UiSkinHost, menu_photo_cache) +
                                    sizeof(host->menu_photo_cache) && host->menu_photo_cache)
        return host->menu_photo_cache(action, ticket);
    return 0;
}
#ifndef S1_HOST_TEST
static void wall_warm(void *cookie);
static unsigned wall_tries;
#endif
static uint32_t wall_epoch, wall_ready, wall_photo_ready, wall_cells[WALL_CELLS];
static uint32_t wall_day_epoch;
static uint8_t wall_open;
static uint32_t wall_shooting_ticket;
static uint8_t wall_header[64] __attribute__((aligned(64)));
enum { WALL_DIM = 1, WALL_DAYLIGHT = 2 };
static char wall_path[] = "A:\\LUTISTA\\MENUBG.S1B";

static int wall_open_file(const S1SdkApi *api, uint32_t fd[8]) {
    /* Explicit stores: the slot is freestanding and has no libc memset. */
    volatile uint32_t *words = fd;
    for (unsigned i = 0; i < 8; ++i) words[i] = 0;
    return api->vfs_open64(fd, wall_path, S1_VFS_DISP_OPEN_EXISTING, S1_VFS_MODE_READ_ONLY);
}

static void wall_reset(void) {
    __atomic_store_n(&wall_ready, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&wall_photo_ready, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&wall_day_epoch, 0, __ATOMIC_RELEASE);
    __atomic_add_fetch(&wall_epoch, 1, __ATOMIC_ACQ_REL);
}

static void wall_deinit(void *ctx, uint32_t reason) {
    (void)ctx;
    (void)reason;
    wall_reset();
    wall_open = 0;
    wall_shooting_ticket = 0;
}

/* The boot-time media probe can run before the FS is ready. Register
 * the lifecycle independently and open just once when a menu needs art. */
static void wall_init(const S1SdkApi *api) {
    wall_sdk = 0;
#ifndef S1_HOST_TEST
    wall_tries = 0;
#endif
    wall_open = 0;
    wall_reset();
    if (!api->boot_env || api->boot_env->drive_idx > 1 ||
        !api->vfs_open64 || !api->vfs_read64 || !api->vfs_close64 || !api->crc32 ||
        !api->vfs_size64 || !api->sched_post_deferred || !api->deinit_register)
        return;
    wall_path[0] = api->boot_env->drive_idx ? 'B' : 'A';
    if (api->deinit_register(wall_deinit, 0) >= 0) {
        wall_sdk = api;
#ifndef S1_HOST_TEST
        if (host->struct_size >= offsetof(S1UiSkinHost, menu_photo_cache) +
                                 sizeof(host->menu_photo_cache) && host->menu_photo_cache)
            (void)api->sched_post_deferred(1100, wall_warm, (void *)(uintptr_t)wall_epoch);
#endif
    }
}

static void wall_note(uint32_t ticket, uint32_t code, uint32_t detail) {
    if (ticket && host->struct_size >= offsetof(S1UiSkinHost, menu_photo_note) +
                                    sizeof(host->menu_photo_note) && host->menu_photo_note)
        host->menu_photo_note(ticket, code, detail);
}

static int wall_has_photo(void) {
    return host->struct_size >= offsetof(S1UiSkinHost, menu_photo_draw) + sizeof(host->menu_photo_draw) &&
           host->menu_photo_ticket && host->menu_photo_publish && host->menu_photo_draw;
}

static uint32_t wall_le32(const uint8_t *p) {
    return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* vfs_read64 can signal an error on a read past EOF. Check length on
 * the open handle, read exactly the advertised bytes and verify their CRC.
 * A short successful transfer advances the cursor and is continued. */
static int wall_complete(const S1SdkApi *api, uint32_t fd[8], unsigned size) {
    int64_t final_size = api->vfs_size64(fd);
    return api->vfs_close64(fd) == 0 && final_size == size;
}

static int wall_cancelled(const S1SdkApi *api, uint32_t epoch) {
#ifndef S1_HOST_TEST
    if (*(const volatile uint32_t *)(uintptr_t)S1_VA_LOW_BATT_FLAG_U32 ||
        *(const volatile uint32_t *)(uintptr_t)S1_VA_POFF_REASON_U32 ||
        (api->key_is_phys_held &&
         (api->key_is_phys_held(S1_KEY_ID_SHUTTER_HALF) ||
          api->key_is_phys_held(S1_KEY_ID_SHUTTER_FULL)))) return 1;
#else
    (void)api;
#endif
    return epoch != __atomic_load_n(&wall_epoch, __ATOMIC_ACQUIRE) ||
           (wall_shooting_ticket && host->menu_photo_ticket() != wall_shooting_ticket);
}

static int32_t wall_read(const S1SdkApi *api, uint32_t fd[8], uint8_t *p,
                         unsigned n, uint32_t epoch) {
    unsigned done = 0;
    /* Limit VFS requests and bound a medium that returns tiny fragments. */
    for (unsigned attempt = 0; done < n && attempt < 256u; ++attempt) {
        if (wall_cancelled(api, epoch)) return -1;
        unsigned want = n-done < 65536u ? n-done : 65536u;
        int32_t got = api->vfs_read64(fd, p+done, want);
        if (got <= 0 || (uint32_t)got > want) return got;
        done += (unsigned)got;
    }
    return (int32_t)done;
}

static void wall_load_photo(const S1SdkApi *api, uint32_t fd[8], const uint8_t h[WALL_HEADER],
                            uint32_t epoch, uint32_t ticket, uint32_t bytes) {
    int detail = h[4] == S1_MENU_DETAIL;
    int capable = host->struct_size >= offsetof(S1UiSkinHost, menu_detail_publish) +
                      sizeof(host->menu_detail_publish) && host->menu_detail_publish;
    if (!ticket || !api->heap_alloc || !api->heap_free ||
        (detail && (!capable || bytes < S1_DETAIL_MIN || bytes > S1_DETAIL_MAX)) ||
        (!detail && bytes != S1_MENU_PHOTO_BYTES) ||
        h[5] != (detail ? S1_DETAIL_RGB_BLOCKS : S1_MENU_PHOTO_FORMAT) ||
        (h[6] | ((uint32_t)h[7] << 8)) != (detail ? S1_DETAIL_W : S1_MENU_PHOTO_WIDTH) ||
        (h[8] | ((uint32_t)h[9] << 8)) != (detail ? S1_DETAIL_H : S1_MENU_PHOTO_HEIGHT) ||
        h[10] || h[11]) {
        (void)api->vfs_close64(fd);
        wall_note(ticket, S1_BG_FORMAT, 0);
        return;
    }
    uint32_t allocation = detail ? S1_DETAIL_ALLOCATION(bytes) : S1_MENU_PHOTO_BYTES;
    uint32_t *pixels = api->heap_alloc(allocation, S1_HEAP_MIN_ALIGN);
    if (!pixels) {
        (void)api->vfs_close64(fd);
        S1HeapStats stats;
        if (api->heap_get_stats) api->heap_get_stats(&stats);
        wall_note(ticket, S1_BG_MEMORY, api->heap_get_stats ? stats.largest_free : 0u);
        return;
    }
    /* Exactly the allocated cache-line-aligned span, never the header or stack.
     * Match the SDK's existing large VFS read cache-maintenance contract. */
    uint8_t *payload = detail ? ((S1DetailSource *)pixels)->data : (uint8_t *)pixels;
    uint32_t span = (bytes+63u) & ~63u;
    if (api->dcache_clean_inv) api->dcache_clean_inv((uint32_t)(uintptr_t)payload, span);
    int32_t n = wall_read(api, fd, payload, bytes, epoch);
    if (api->dcache_clean_inv) api->dcache_clean_inv((uint32_t)(uintptr_t)payload, span);
    if (!wall_complete(api, fd, S1_MENU_PHOTO_HEADER + bytes) ||
        n != (int32_t)bytes || wall_cancelled(api, epoch)) {
        wall_note(ticket, S1_BG_READ, (uint32_t)n);
        goto fail;
    }
    uint32_t crc = api->crc32(payload, bytes);
    if (crc != wall_le32(h + 12)) {
        wall_note(ticket, S1_BG_CRC, crc);
        goto fail;
    }
    int bright = detail || h[4] == S1_MENU_PHOTO_DAYLIGHT;
    for (unsigned i = 0; !detail && i < S1_MENU_PHOTO_BYTES / 4u; ++i) {
        uint32_t rgba = pixels[i];
        if ((rgba & 255u) != 255u) goto bad_pixel;
        if (!bright && ((rgba >> 24) > S1_MENU_PHOTO_MAX_RGB ||
                        ((rgba >> 16) & 255u) > S1_MENU_PHOTO_MAX_RGB ||
                        ((rgba >> 8) & 255u) > S1_MENU_PHOTO_MAX_RGB))
            goto bad_pixel;
    }
    if (!wall_cancelled(api, epoch) &&
        (detail ? host->menu_detail_publish(ticket, pixels, bytes) :
                  host->menu_photo_publish(ticket, pixels))) {
        (void)wall_cache(bright ? S1_PHOTO_BRIGHT : S1_PHOTO_DIM, ticket);
        wall_note(ticket, S1_BG_READY, (uint32_t)n);
        if (bright) __atomic_store_n(&wall_day_epoch, epoch, __ATOMIC_RELEASE);
        __atomic_store_n(&wall_photo_ready, epoch, __ATOMIC_RELEASE);
        if (wall_open) host->invalidate();
        return;
    }
    wall_note(ticket, detail ? S1_BG_FORMAT : S1_BG_OWNER, 0);
    goto fail;
bad_pixel:
    wall_note(ticket, S1_BG_FORMAT, 1);
fail:
    api->heap_free(pixels);
}

static void wall_load(void *cookie) {
    uint32_t epoch = (uint32_t)(uintptr_t)cookie;
    if (!wall_sdk || !epoch || epoch != __atomic_load_n(&wall_epoch, __ATOMIC_ACQUIRE))
        return;
    const S1SdkApi *api = wall_sdk;
    uint32_t ticket = wall_has_photo() ? host->menu_photo_ticket() : 0;
    if (wall_cancelled(api,epoch)) {
        wall_note(ticket, S1_BG_BUSY, 1);
        return;
    }
    uint32_t fd[8];
    int rc = wall_open_file(api, fd);
    if (rc != 0) {
        wall_note(ticket, S1_BG_OPEN, (uint32_t)rc);
        return;
    }
    int64_t size = api->vfs_size64(fd);
    uint8_t *raw = wall_header, pixels[WALL_PIXELS];
    int is_detail_size = size >= S1_MENU_PHOTO_HEADER + S1_DETAIL_MIN &&
                         size <= S1_MENU_PHOTO_HEADER + S1_DETAIL_MAX;
    if (size != WALL_BYTES && size != S1_MENU_PHOTO_HEADER + S1_MENU_PHOTO_BYTES &&
        !is_detail_size) {
        (void)api->vfs_close64(fd);
        wall_note(ticket, S1_BG_HEADER, (uint32_t)size);
        return;
    }
    if (api->dcache_clean_inv) api->dcache_clean_inv((uint32_t)(uintptr_t)raw, sizeof(wall_header));
    int32_t got = wall_read(api, fd, raw, WALL_HEADER, epoch);
    if (api->dcache_clean_inv) api->dcache_clean_inv((uint32_t)(uintptr_t)raw, sizeof(wall_header));
    if (got != WALL_HEADER || raw[0] != 'S' || raw[1] != '1' || raw[2] != 'M' || raw[3] != 'B') {
        (void)api->vfs_close64(fd);
        wall_note(ticket, S1_BG_HEADER, (uint32_t)got);
        return;
    }
    if ((size == S1_MENU_PHOTO_HEADER + S1_MENU_PHOTO_BYTES &&
         (raw[4] == S1_MENU_PHOTO_VERSION || raw[4] == S1_MENU_PHOTO_DAYLIGHT)) ||
        (is_detail_size && raw[4] == S1_MENU_DETAIL)) {
        wall_load_photo(api, fd, raw, epoch, ticket, (uint32_t)size-S1_MENU_PHOTO_HEADER);
        return;
    }
    if (size != WALL_BYTES || raw[4] != 1 || raw[5] != WALL_W || raw[6] != WALL_H || raw[7] != 0 ||
        raw[12] || raw[13] || raw[14] || raw[15]) {
        (void)api->vfs_close64(fd);
        return;
    }
    int32_t n = wall_read(api, fd, pixels, sizeof(pixels), epoch);
    if (!wall_complete(api, fd, WALL_BYTES) || n != (int32_t)sizeof(pixels) ||
        api->crc32(pixels, WALL_PIXELS) != wall_le32(raw + 8))
        return;
    for (unsigned i = 0; i < WALL_PIXELS; ++i)
        if (pixels[i] > WALL_MAX) return;
    for (unsigned i = 0; i < WALL_CELLS; ++i) {
        const uint8_t *rgb = pixels + i * 3u;
        uint32_t rgba = ((uint32_t)rgb[0] << 24) | ((uint32_t)rgb[1] << 16) |
                        ((uint32_t)rgb[2] << 8) | 255u;
        __atomic_store_n(&wall_cells[i], rgba, __ATOMIC_RELAXED);
    }
    if (epoch == __atomic_load_n(&wall_epoch, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&wall_ready, epoch, __ATOMIC_RELEASE);
        host->invalidate();
    }
}

#ifndef S1_HOST_TEST
static void wall_warm(void *cookie) {
    if (!wall_sdk || wall_open || (uint32_t)(uintptr_t)cookie != wall_epoch) return;
    uint32_t ticket = wall_cache(S1_PHOTO_PREPARE, 0);
    if (!ticket) {
        /* Some bodies still have their startup display at the first
         * deadline. Do not retry reads, or enqueue work during a shot. */
        if (++wall_tries < 3 && !wall_cancelled(wall_sdk, wall_epoch) &&
            !*(const volatile uint32_t *)(uintptr_t)S1_RAM_REC_STATE &&
            (host->state->mode == S1_UI_MODE_CLOSED))
            (void)wall_sdk->sched_post_deferred(1100, wall_warm, cookie);
        return;
    }
    wall_load(cookie);
    if (!wall_cache(S1_PHOTO_QUERY, ticket)) (void)wall_cache(S1_PHOTO_CANCEL, ticket);
}
#endif

static void wall_mode(uint8_t mode) {
    if (!wall_sdk) return;
    uint8_t open = mode == S1_UI_MODE_MENU;
    if (wall_open == open) return;
    wall_open = open;
    if (!open) wall_shooting_ticket = 0;
    wall_reset();
    if (open && wall_has_photo()) {
        unsigned cached = wall_cache(S1_PHOTO_QUERY, host->menu_photo_ticket());
        if (cached) {
            if (cached == S1_PHOTO_BRIGHT) __atomic_store_n(&wall_day_epoch, wall_epoch, __ATOMIC_RELEASE);
            __atomic_store_n(&wall_photo_ready, wall_epoch, __ATOMIC_RELEASE);
            return;
        }
    }
    if (open && wall_sdk->sched_post_deferred(1, wall_load,
                    (void *)(uintptr_t)__atomic_load_n(&wall_epoch, __ATOMIC_ACQUIRE)) < 0 &&
        wall_has_photo()) wall_note(host->menu_photo_ticket(), S1_BG_BUSY, 2);
}

static int wall_draw_photo(void) {
    uint32_t epoch = __atomic_load_n(&wall_photo_ready, __ATOMIC_ACQUIRE);
    if (!epoch || epoch != __atomic_load_n(&wall_epoch, __ATOMIC_ACQUIRE) ||
        !host->menu_photo_draw()) return 0;
    return __atomic_load_n(&wall_day_epoch, __ATOMIC_ACQUIRE) == epoch ? WALL_DAYLIGHT : WALL_DIM;
}

/* Only background, before chrome, text and selected rectangles. Bounded to
 * 96 opaque fills on the existing VG path; no reads, writes or timers here. */
__attribute__((noinline))
static int wall_draw(const S1UiSkinDraw *d) {
    uint32_t epoch = __atomic_load_n(&wall_ready, __ATOMIC_ACQUIRE);
    if (!epoch || epoch != __atomic_load_n(&wall_epoch, __ATOMIC_ACQUIRE))
        return 0;
#ifndef S1_HOST_TEST
    if (*(const volatile uint32_t *)(uintptr_t)S1_PB1_GUI_OUT_MODE_VA != 0)
        return 0;
#endif
    uint32_t cells[WALL_CELLS];
    for (unsigned i = 0; i < WALL_CELLS; ++i)
        cells[i] = __atomic_load_n(&wall_cells[i], __ATOMIC_RELAXED);
    if (epoch != __atomic_load_n(&wall_ready, __ATOMIC_ACQUIRE) ||
        epoch != __atomic_load_n(&wall_epoch, __ATOMIC_ACQUIRE))
        return 0;
    for (unsigned y = 0; y < WALL_H; ++y) {
        int y0 = (int)(y * UI_H / WALL_H), y1 = (int)((y + 1u) * UI_H / WALL_H);
        for (unsigned x = 0; x < WALL_W; ++x) {
            int x0 = (int)(x * UI_W / WALL_W), x1 = (int)((x + 1u) * UI_W / WALL_W);
            d->rect(x0, y0, x1 - x0, y1 - y0, cells[y * WALL_W + x]);
        }
    }
    return 1;
}

#endif
