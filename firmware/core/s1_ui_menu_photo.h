/* Private to the renderer. A single immutable source is published from uiTSK;
 * VG work runs on a verified PB1 paint or swap in the owning EGL context. */
#ifndef S1_UI_MENU_PHOTO_H
#define S1_UI_MENU_PHOTO_H
#include "s1_menu_photo_abi.h"
#include "s1_ui_detail.h"
#include "s1_sched_abi.h"

#define PHOTO_VG_BLEND_SRC 0x2000u
#ifndef PHOTO_TICK
#define PHOTO_TICK() (*(volatile const uint32_t *)(uintptr_t)S1_VA_RTOS_TICK_MS)
#endif

/* Both the padded PB1 drawable and an exact-sized drawable can present
 * the rear viewport. An unlatched handle needs an independent LCD route. */
static int photo_lcd_origin(int matched, int half, uint32_t mode, int sw, int sh, int vw, int vh) {
    if (!matched || half || mode != 0u || vw != 1024 || vh != 682) return -1;
    if (!((sw == 1600 && sh == 1200) || (sw == vw && sh == vh))) return -1;
    return sh - vh;
}

/* The IRQ-masked lock protects only metadata. Never hold it over heap/VG/
 * scheduler calls. Swap itself already serializes readers of the source. */
static S1MenuPhotoLog s_photo_log, s_photo_original_log;
static uint32_t s_photo_lock;
static uint32_t s_photo_ticket = 1u, s_photo_redraw, s_shooting_ticket;
static int s_photo_open;
/* One completed image belongs to the current display context until
 * explicit invalidation. Reuse costs no tick, timer or source file. */
static uint32_t s_photo_warm, s_photo_parked;
#ifndef S1_HOST_TEST
static uint32_t s_photo_park_ms;
#endif
static unsigned s_photo_kind;
static const uint8_t *s_photo_pixels, *s_photo_reader;
/* Exclusive ownership: a verified source is either in use by the uploader
 * or kept as a reclaimable PB3 allocation. No second pixel buffer. */
static const uint8_t *s_photo_spare;
static uint32_t s_photo_paused, s_photo_detail_bytes;
static S1BgCacheLog s_photo_cache_log;
static uint32_t s_photo_visit_at;
static unsigned s_photo_via;
static uint32_t s_photo_owned, s_photo_dpy, s_photo_ctx, s_photo_lost;
/* Draw-thread only (including photo_collect on the next verified swap). */
static uint32_t s_photo_image, s_photo_version, s_photo_rows;
/* 0x1002 is VG_OUT_OF_MEMORY_ERROR. The raw file and the displayed
 * extent stay constant. Only the driver's texture needs to shrink. */
enum { PHOTO_OOM = 0x1002u, PHOTO_MAX_SHIFT = 3u };
static unsigned s_photo_shift, s_photo_hint;
static unsigned s_photo_strip, s_photo_mapped;
static volatile unsigned s_photo_columns; /* diagnostic progress for the low-memory route */
static uint32_t s_photo_pressure_at;
static uint32_t s_photo_tile[(S1_MENU_PHOTO_WIDTH/2)*(S1_MENU_PHOTO_BAND/2)]
        __attribute__((aligned(64)));
_Static_assert(S1_MENU_PHOTO_BAND % (1u << PHOTO_MAX_SHIFT) == 0, "complete tile bands");
_Static_assert((S1_MENU_PHOTO_WIDTH >> 2) * ((S1_MENU_PHOTO_BAND*S1_MENU_PHOTO_BATCH) >> 2)
               <= sizeof(s_photo_tile)/sizeof(s_photo_tile[0]), "compact upload workspace");
static struct { uint32_t dpy, ctx; int y0, allowed, painted, cine, shade; } s_photo_frame;

/* Sample 4 texels per band segment, up to 32 by 32 segments,
 * while that band is already warm, once per upload. No surface readback. */
static uint8_t s_photo_luma[S1_DETAIL_H/S1_MENU_PHOTO_BAND][32];

static unsigned photo_source_height(void) {
    return s_photo_detail_bytes ? S1_DETAIL_H : S1_MENU_PHOTO_HEIGHT;
}

static void photo_map_band(const uint8_t *band, unsigned y, unsigned n, unsigned hd) {
    uint8_t *out = s_photo_luma[y >> 4];
    for (unsigned x=0; x<32; ++x) {
        unsigned sum = 0;
        for (unsigned j=0; j<2; ++j) {
            unsigned row = (1u + 2u*j) * n >> 2;
            /* Both input strides are 2048. Sample V4 in the same byte
             * locations, expanding only the four required 565 texels. */
            const uint8_t *p = band + row*S1_MENU_PHOTO_STRIDE + 64u*x + 16u;
            for (unsigned k=0; k<2; ++k, p+=32u) {
                if (hd) {
                    unsigned v = detail_expand(p[0] | ((unsigned)p[1]<<8));
                    sum += 54u*(v>>24) + 183u*((v>>16)&255u) + 19u*((v>>8)&255u);
                } else sum += 54u*p[3] + 183u*p[2] + 19u*p[1];
            }
        }
        unsigned value = (sum + 512u) >> 10;
        out[x] = value;
    }
}

int s1_ui_menu_photo_light(int x, int cy, int width) {
    if (!s_photo_frame.painted || s_photo_frame.shade || width <= 0 || x >= 1024 || x < -1024 ||
        width > 2048 || cy < 0 || cy >= 682 || x + width <= 0) return 0;
    unsigned end = x+width < 1024 ? (unsigned)(x+width-1) >> 5 : 31u;
    unsigned begin = x >= 0 ? (unsigned)x >> 5 : 0;
    unsigned row = (681u - (unsigned)cy) * photo_source_height() / (682u*S1_MENU_PHOTO_BAND);
    unsigned lum = 0;
    for (unsigned i=begin; i<=end; ++i) lum += s_photo_luma[row][i];
    return lum >= 132u * (end+1u-begin);
}

static uint32_t photo_lock(void) {
    uint32_t irq = 0;
#ifndef S1_HOST_TEST
    __asm__ volatile("mrs %0, cpsr\n\tcpsid i" : "=r"(irq) :: "memory");
#endif
    while (__atomic_exchange_n(&s_photo_lock, 1u, __ATOMIC_ACQUIRE)) {}
    return irq;
}

static void photo_unlock(uint32_t irq) {
    __atomic_store_n(&s_photo_lock, 0u, __ATOMIC_RELEASE);
#ifndef S1_HOST_TEST
    __asm__ volatile("msr cpsr_c, %0" :: "r"(irq) : "memory");
#else
    (void)irq;
#endif
}

static uint32_t photo_generation(void) {
    return __atomic_load_n(&s_photo_ticket, __ATOMIC_ACQUIRE);
}

/* Only a bounded snapshot under the existing session lock. Storage is
 * handled by the UI configuration flush, never by the render callback. */
int s1_ui_menu_photo_log(S1MenuPhotoLog *out) {
    uint32_t irq = photo_lock();
    *out = s_photo_log;
    photo_unlock(irq);
    return out->status && out->status != S1_BG_PENDING;
}

int s1_ui_original_photo_log(S1MenuPhotoLog *out) {
    uint32_t irq = photo_lock();
    *out = s_photo_original_log;
    photo_unlock(irq);
    return out->status != 0;
}

/* Registration and page failures precede the image lease. Keep these
 * visible even if the operator subsequently opens the app to save. */
void s1_ui_original_observe(uint32_t stage, uint32_t detail) {
    if (stage < S1_BG_REGISTERED || stage > S1_BG_REG_FAILED) return;
    uint32_t irq = photo_lock();
    if (s_photo_original_log.status != S1_BG_SHOWN || stage == S1_BG_REG_FAILED) {
        s_photo_original_log.magic = 0x31304742u;
        s_photo_original_log.status = stage;
        s_photo_original_log.detail = detail;
        s_photo_original_log.surface = s_photo_original_log.viewport = 0;
        s_photo_original_log.output = s_photo_original_log.rows = 0;
    }
    photo_unlock(irq);
}

int s1_ui_bg_cache_log(S1BgCacheLog *out) {
    uint32_t irq = photo_lock();
    for (unsigned i = 0; i < sizeof(*out); ++i)
        ((uint8_t *)out)[i] = ((const uint8_t *)&s_photo_cache_log)[i];
    out->magic = 0x31304342u; /* BC01 */
    out->ram_bytes = (s_photo_pixels || s_photo_spare) ?
        (s_photo_detail_bytes ? S1_DETAIL_ALLOCATION(s_photo_detail_bytes) : S1_MENU_PHOTO_BYTES) : 0;
    photo_unlock(irq);
    return out->loads != 0;
}

void s1_ui_menu_photo_note(uint32_t ticket, uint32_t status, uint32_t detail) {
    uint32_t irq = photo_lock();
    if (ticket && ticket == photo_generation() && s_photo_open) {
        s_photo_log.status = status;
        s_photo_log.detail = detail;
        if (status >= S1_BG_OUTPUT && status <= S1_BG_SHOWN)
            s_photo_log.rows = s_photo_rows;
        if (status == S1_BG_SHOWN && s_photo_via) {
            uint32_t elapsed = PHOTO_TICK() - s_photo_visit_at;
            S1BgVisit *v = &s_photo_cache_log.visits[s_photo_cache_log.count++ % S1_BG_VISITS];
            v->w = detail ? detail >> 16 : S1_MENU_PHOTO_WIDTH;
            v->h = detail ? detail & 65535u : S1_MENU_PHOTO_HEIGHT;
            v->ms = elapsed < 65535u ? elapsed : 65535u;
            v->tier = s_photo_via;
            v->original = ticket == __atomic_load_n(&s_shooting_ticket, __ATOMIC_ACQUIRE);
            s_photo_via = 0;
        }
        /* A later visit to CORE to save must not replace the MENU result. */
        if (ticket == __atomic_load_n(&s_shooting_ticket, __ATOMIC_ACQUIRE))
            s_photo_original_log = s_photo_log;
    }
    photo_unlock(irq);
}

static void photo_route(int matched, uint32_t mode, int sw, int sh, int vw, int vh) {
    uint32_t irq = photo_lock();
    if (s_photo_open) {
        s_photo_log.surface = ((uint32_t)sw << 16) | (uint16_t)sh;
        s_photo_log.viewport = ((uint32_t)vw << 16) | (uint16_t)vh;
        s_photo_log.output = ((uint32_t)matched << 24) | (mode & 0xffffffu);
    }
    photo_unlock(irq);
}

uint32_t s1_ui_menu_photo_ticket(void) {
    uint32_t irq = photo_lock();
    uint32_t ticket = s_photo_open ? photo_generation() : 0;
    photo_unlock(irq);
    return ticket;
}

static int photo_publish(uint32_t ticket, void *pixels, unsigned bytes) {
    if (!pixels || ((uintptr_t)pixels & (S1_HEAP_MIN_ALIGN - 1u))) return 0;
    uint32_t irq = photo_lock();
    int accepted = s_photo_open && !s_photo_kind && !s_photo_pixels && ticket == photo_generation();
    if (accepted) {
        s_photo_pixels = pixels;
        s_photo_via = S1_BG_CARD;
        ++s_photo_cache_log.loads;
        s_photo_detail_bytes = bytes;
        s_photo_log.magic = bytes ? 0x32304742u : 0x31304742u;
        s_photo_cache_log.source_bytes = bytes ? bytes : S1_MENU_PHOTO_BYTES;
    }
    photo_unlock(irq);
    return accepted;
}

int s1_ui_menu_photo_publish(uint32_t ticket, void *pixels) {
    return photo_publish(ticket, pixels, 0);
}

int s1_ui_menu_detail_publish(uint32_t ticket, void *buffer, uint32_t bytes) {
    if (!buffer || ((uintptr_t)buffer & (S1_HEAP_MIN_ALIGN-1u)) ||
        !detail_index(buffer, bytes)) return 0;
    return photo_publish(ticket, buffer, bytes);
}

/* Keep a warm source through the first draw. Some drivers allocate a
 * second surface only at that point. After a successful tiny draw, the
 * texture can cross a shot alone. Only PB3 storage may be retained. */
static void photo_keep_locked(void) {
#ifndef S1_HOST_TEST
    uintptr_t p = (uintptr_t)s_photo_pixels;
    uint32_t room = s_photo_detail_bytes ? S1_DETAIL_ALLOCATION(s_photo_detail_bytes) : S1_MENU_PHOTO_BYTES;
    if (!s_photo_spare && !s_photo_reader &&
        (s_photo_warm || s_photo_shift < 2u + !!s_photo_detail_bytes) &&
        s_photo_kind && p >= S1_PB3_HEAP_BASE && p <= S1_PB3_HEAP_BASE + S1_PB3_HEAP_SIZE - room) {
        s_photo_spare = s_photo_pixels;
        s_photo_pixels = 0;
    }
#endif
}

int s1_ui_reclaim_menu_photo(void) {
    uint32_t irq = photo_lock();
    const uint8_t *p = s_photo_spare;
    if (p) ++s_photo_cache_log.reclaimed;
    s_photo_spare = 0;
    if (p && s_photo_strip && s_photo_parked) {
        /* A strip has no complete resident picture without the source. */
        uint32_t next = photo_generation()+1u;
        s_photo_kind=0;
        __atomic_store_n(&s_photo_parked, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&s_photo_ticket, next ? next : 1u, __ATOMIC_RELEASE);
    }
    if (s_photo_paused) {
        s_photo_kind = 0;
        __atomic_store_n(&s_photo_paused, 0u, __ATOMIC_RELEASE);
    }
    photo_unlock(irq);
    if (p) s1_heap_free((void *)p);
    return p != 0;
}

static void photo_retire_if(uint32_t ticket, int open, int idle_only) {
    uint32_t irq = photo_lock();
    const uint8_t *release = 0;
    uint32_t live = photo_generation();
    if ((!ticket || ticket == live) &&
        (!idle_only || s_photo_parked || s_photo_warm || s_photo_paused)) {
        release = s_photo_spare;
        s_photo_spare = 0;
        __atomic_store_n(&s_photo_paused, 0u, __ATOMIC_RELEASE);
        if (s_photo_pixels && s_photo_pixels != s_photo_reader) release = s_photo_pixels;
        s_photo_pixels = 0;
        s_photo_open = open;
        s_photo_kind = 0;
        __atomic_store_n(&s_photo_warm, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&s_photo_parked, 0u, __ATOMIC_RELEASE);
        s_photo_via = 0;
        s_photo_detail_bytes = 0;
        if (open) {
            s_photo_visit_at = PHOTO_TICK();
            s_photo_log.magic = 0x31304742u;
            s_photo_log.status = S1_BG_PENDING;
            s_photo_log.detail = s_photo_log.rows = 0;
            s_photo_log.surface = s_photo_log.viewport = s_photo_log.output = 0;
        }
        uint32_t next = live + 1u;
        __atomic_store_n(&s_photo_ticket, next ? next : 1u, __ATOMIC_RELEASE);
    }
    photo_unlock(irq);
    if (release) s1_heap_free((void *)release);
}

static void photo_retire(uint32_t ticket, int open) {
    photo_retire_if(ticket, open, 0);
}

/* Keep large source bytes revocable independently of the VG image. */
static int photo_park(uint32_t ticket) {
    uint32_t irq = photo_lock();
    const uint8_t *release = 0;
    int ok = ticket && ticket == photo_generation() && s_photo_kind &&
             !s_photo_lost && s_photo_image && s_photo_version == ticket &&
             (s_photo_rows == photo_source_height() || s_photo_strip);
    if (ok) {
        photo_keep_locked();
        if (s_photo_strip && !s_photo_spare) ok=0;
    }
    if (ok) {
        if (s_photo_pixels != s_photo_reader) release = s_photo_pixels;
        if (!s_photo_warm && s_photo_spare && s_photo_shift >= 2u + !!s_photo_detail_bytes) {
            release = s_photo_spare;
            s_photo_spare = 0;
        }
        s_photo_pixels = 0;
        s_photo_open = 0;
        __atomic_store_n(&s_photo_warm, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&s_photo_parked, ticket, __ATOMIC_RELEASE);
    }
    photo_unlock(irq);
    if (release) s1_heap_free((void *)release);
    return ok;
}

/* A shutter may interrupt a previous rebuild. Yield the VG generation
 * before capture. Only a fully validated CPU source may cross the shot. */
#ifndef S1_HOST_TEST
static int photo_pause_for_still(uint32_t ticket) {
    uint32_t irq = photo_lock();
    int ok = ticket && ticket == photo_generation() && !s_photo_lost &&
        (ticket == s_photo_parked || ticket == s_photo_warm) &&
        s_photo_kind && !s_photo_reader;
    if (ok) {
        photo_keep_locked();
        ok = s_photo_spare != 0;
    }
    if (ok) {
        ++s_photo_cache_log.shots;
        uint32_t next = ticket + 1u;
        if (!next) next = 1u;
        s_photo_open = 0;
        __atomic_store_n(&s_photo_parked, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&s_photo_warm, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&s_photo_ticket, next, __ATOMIC_RELEASE);
        __atomic_store_n(&s_photo_paused, next, __ATOMIC_RELEASE);
    }
    photo_unlock(irq);
    return ok;
}
#endif

static int photo_restore_locked(uint32_t ticket) {
    if (!ticket || ticket != s_photo_paused || ticket != photo_generation() ||
        !s_photo_spare || s_photo_reader || s_photo_pixels || !s_photo_kind) return 0;
    s_photo_pixels = s_photo_spare;
    s_photo_spare = 0;
    ++s_photo_cache_log.restores;
    s_photo_via = S1_BG_RAM;
    s_photo_open = 1;
    __atomic_store_n(&s_photo_paused, 0u, __ATOMIC_RELEASE);
    return 1;
}

static int photo_resume(uint32_t from_shooting) {
    uint32_t irq = photo_lock();
    /* Online Manual can enter the app before the last native list closes.
     * Its image is still in use, so neither idle flag is set. Adopt only
     * the current generation. A partially uploaded image must still own
     * its validated source. The draw path checks EGL ownership again. */
    int direct = from_shooting && from_shooting == photo_generation() &&
        s_photo_open && (s_photo_pixels ||
            (s_photo_image && s_photo_version == from_shooting &&
             s_photo_rows == photo_source_height()));
    int ready = s_photo_kind && !s_photo_lost &&
        (direct || (s_photo_warm && s_photo_pixels) || s_photo_parked ||
         photo_restore_locked(s_photo_paused));
    if (ready && s_photo_strip && s_photo_parked) {
        if (s_photo_spare && !s_photo_pixels && !s_photo_reader) {
            s_photo_pixels=s_photo_spare;
            s_photo_spare=0;
            ++s_photo_cache_log.restores;
        } else ready=0;
    }
    if (ready) {
        s_photo_visit_at = PHOTO_TICK();
        if (s_photo_parked || (direct && s_photo_rows == photo_source_height()))
            s_photo_via = s_photo_strip ? S1_BG_RAM : S1_BG_GPU;
        s_photo_open = 1;
        __atomic_store_n(&s_photo_warm, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&s_photo_parked, 0u, __ATOMIC_RELEASE);
    }
    photo_unlock(irq);
    return ready;
}

void s1_ui_menu_photo_session(int open) {
    uint32_t native = __atomic_exchange_n(&s_shooting_ticket, 0u, __ATOMIC_ACQ_REL);
    if (open && photo_resume(native)) return;
    if (!open && (__atomic_load_n(&s_photo_parked, __ATOMIC_ACQUIRE) ||
                  __atomic_load_n(&s_photo_paused, __ATOMIC_ACQUIRE) ||
                  photo_park(photo_generation()))) return;
    photo_retire(0, open);
}

static const uint8_t *photo_acquire(uint32_t *ticket, uint32_t *bytes) {
    uint32_t irq = photo_lock();
    *ticket = photo_generation();
    *bytes = s_photo_detail_bytes;
    const uint8_t *pixels = s_photo_reader = s_photo_pixels;
    photo_unlock(irq);
    return pixels;
}

static void photo_release(void) {
    uint32_t irq = photo_lock();
    const uint8_t *release = s_photo_reader != s_photo_pixels ? s_photo_reader : 0;
    s_photo_reader = 0;
    photo_unlock(irq);
    if (release) s1_heap_free((void *)release);
}

/* Record successful EGL loss, even if the lost context is not the most
 * recent paint context. Do NOT destroy a handle through a different context. */
static void photo_context_lost(uint32_t dpy, uint32_t ctx) {
    if (!__atomic_load_n(&s_photo_owned, __ATOMIC_ACQUIRE)) return;
    uint32_t irq = photo_lock();
    const uint8_t *release = 0;
    if (s_photo_dpy == dpy && (!ctx || s_photo_ctx == ctx)) {
        s_photo_lost = 1u;
        /* Do not reuse the spare if the owning context is lost. */
        if (!s_photo_pixels && (s_photo_version == photo_generation() || s_photo_paused)) {
            release = s_photo_spare;
            s_photo_spare = 0;
            __atomic_store_n(&s_photo_paused, 0u, __ATOMIC_RELEASE);
            s_photo_kind = 0;
            __atomic_store_n(&s_photo_parked, 0u, __ATOMIC_RELEASE);
        }
    }
    photo_unlock(irq);
    if (release) s1_heap_free((void *)release);
}

/* Run even on an otherwise idle stock swap to collect a retired image.
 * A temporary context/surface switch alone is not proof of destruction. */
static void photo_collect(uint32_t dpy, uint32_t ctx) {
    if (!__atomic_load_n(&s_photo_owned, __ATOMIC_ACQUIRE)) return;
    uint32_t irq = photo_lock(), destroy = 0;
    if (s_photo_lost || (dpy == s_photo_dpy && ctx == s_photo_ctx &&
                         s_photo_version != photo_generation())) {
        if (!s_photo_lost) destroy = s_photo_image;
        else __atomic_store_n(&s_photo_hint, 0u, __ATOMIC_RELEASE);
        s_photo_shift = s_photo_strip = s_photo_mapped = 0;
        s_photo_columns = 0;
        s_photo_image = s_photo_rows = s_photo_version = s_photo_lost = 0;
        s_photo_dpy = s_photo_ctx = 0;
        __atomic_store_n(&s_photo_owned, 0u, __ATOMIC_RELEASE);
    }
    photo_unlock(irq);
    if (destroy) FW_VG_DESTROY_IMAGE(destroy);
}

static int photo_bind(uint32_t ticket) {
    uint32_t irq = photo_lock();
    int fresh = !__atomic_load_n(&s_photo_owned, __ATOMIC_RELAXED);
    int valid = (fresh || (s_photo_dpy == s_photo_frame.dpy && s_photo_ctx == s_photo_frame.ctx &&
                          s_photo_version == ticket)) &&
                !s_photo_lost && ticket == photo_generation();
    if (fresh && valid) {
        s_photo_dpy = s_photo_frame.dpy;
        s_photo_ctx = s_photo_frame.ctx;
        s_photo_version = ticket;
        __atomic_store_n(&s_photo_owned, 1u, __ATOMIC_RELEASE);
    }
    photo_unlock(irq);
    return valid;
}

#ifndef S1_HOST_TEST
static int photo_idle_ready(void);
/* At most one initial request, one per incomplete source band and
 * a narrow image attempt and smaller sizes. No recurring timer. */
enum { PHOTO_WARM_REQUEST_LIMIT =
    (S1_MENU_PHOTO_HEIGHT + S1_MENU_PHOTO_BAND - 1) / S1_MENU_PHOTO_BAND + PHOTO_MAX_SHIFT,
    PHOTO_DETAIL_LIMIT = (S1_DETAIL_H + S1_MENU_PHOTO_BAND - 1) / S1_MENU_PHOTO_BAND +
                         PHOTO_MAX_SHIFT + 2 };
static unsigned s_photo_warm_requests;
#endif

static void photo_redraw(void *cookie) {
    uint32_t ticket = (uint32_t)(uintptr_t)cookie, expected = ticket;
    if (!__atomic_compare_exchange_n(&s_photo_redraw, &expected, 0u, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED) ||
        ticket != photo_generation() ||
        __atomic_load_n(&s_photo_parked, __ATOMIC_ACQUIRE) == ticket) return;
#ifndef S1_HOST_TEST
    if (__atomic_load_n(&s_photo_warm, __ATOMIC_ACQUIRE) == ticket) {
        unsigned limit = s_photo_detail_bytes ? PHOTO_DETAIL_LIMIT : PHOTO_WARM_REQUEST_LIMIT;
        if (s_photo_warm_requests >= limit || !photo_idle_ready()) return;
        ++s_photo_warm_requests;
    }
#endif
    s1_ui_invalidate();
}

static void photo_request_redraw(uint32_t ticket) {
    uint32_t expected = 0u;
    if (__atomic_compare_exchange_n(&s_photo_redraw, &expected, ticket, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED) &&
        s1_sched_post_deferred(1u, photo_redraw, (void *)(uintptr_t)ticket) != 0) {
        expected = ticket;
        (void)__atomic_compare_exchange_n(&s_photo_redraw, &expected, 0u, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
}

/* Fold one source band. Average only opaque, already CRC-checked pixels.
 * R and B share two 16-bit lanes, never more than 256 samples. Replicate
 * the last source row of a partial band. No heap allocation per swap. */
static const uint8_t *photo_tile(const uint8_t *band, unsigned rows, unsigned shift,
                                 unsigned offset, unsigned hd) {
    if (!shift) return band;
    const uint32_t *src = (const uint32_t *)band;
    const uint16_t *detail = (const uint16_t *)band;
    const unsigned step = 1u << shift, bits = 2u * shift, half = (step*step) >> 1;
    /* V4: compact in place after reading each full box. The packed
     * payload is disjoint from the reusable band. V3 stays immutable. */
    unsigned width = S1_MENU_PHOTO_WIDTH << hd;
    uint8_t *base = hd ? (uint8_t *)(uintptr_t)band : (uint8_t *)s_photo_tile;
    uint8_t *out = base + offset*4u;
    for (unsigned y = 0; y < rows; y += step) {
        for (unsigned x = 0; x < width; x += step) {
            uint32_t rb = half * 0x10001u, g = half;
            for (unsigned dy = 0; dy < step; ++dy) {
                unsigned sy = y+dy < rows ? y+dy : rows-1;
                unsigned pos = sy*width + x;
                for (unsigned dx = 0; dx < step; ++dx) {
                    uint32_t v = hd ? detail_expand(detail[pos+dx]) : src[pos+dx];
                    rb += (v >> 8) & 0x00ff00ffu;
                    g += (v >> 16) & 255u;
                }
            }
            /* Little-endian RGBA words. After halving both dimensions
             * each output byte lies behind the remaining source texels. */
            out[0]=255u; out[1]=rb>>bits; out[2]=g>>bits; out[3]=rb>>(bits+16u);
            out+=4;
        }
    }
    return (const uint8_t *)base;
}

static unsigned photo_height(unsigned lines) {
    return (lines + (1u << s_photo_shift) - 1u) >> s_photo_shift;
}

static int photo_shrink(uint32_t ticket, uint32_t error, unsigned hd) {
    if (error != PHOTO_OOM || s_photo_shift >= PHOTO_MAX_SHIFT+hd ||
        !photo_bind(ticket)) return 0;
    /* Some native drivers allocate their display copy at first draw,
     * after the warm texture has been parked. Reacquire the PB3 source
     * before reducing resolution. The failing frame must not use it. */
    if (!s_photo_reader) {
        uint32_t irq = photo_lock();
        if (s_photo_spare && !s_photo_pixels && ticket == photo_generation() &&
            s_photo_open && !s_photo_lost) {
            s_photo_reader = s_photo_pixels = s_photo_spare;
            s_photo_spare = 0;
            s_photo_via = S1_BG_RAM;
            ++s_photo_cache_log.restores;
        }
        photo_unlock(irq);
        if (!s_photo_reader) return 0;
    }
    if (s_photo_image) {
        FW_VG_DESTROY_IMAGE(s_photo_image);
        s_photo_image = 0;
        if (FW_VG_GET_ERROR()) return 0;
    }
    if (hd && !s_photo_shift && !s_photo_strip) {
        s_photo_strip=1; /* try native resolution with a narrow scratch image */
    } else {
        s_photo_strip=0;
        ++s_photo_shift;
    }
    s_photo_rows = 0;
    s_photo_pressure_at = PHOTO_TICK();
    photo_request_redraw(ticket);
    return 1;
}

static uint32_t photo_draw_opaque(uint32_t image, int y0, unsigned hd,
                                  uint32_t ticket, unsigned bytes) {
    int32_t mode = FW_VG_GETI(VG_MATRIX_MODE), blend = FW_VG_GETI(VG_BLEND_MODE);
    int32_t image_mode = FW_VG_GETI(VG_IMAGE_MODE), quality = FW_VG_GETI(VG_IMAGE_QUALITY);
    uint32_t saved[9];
    /* OpenVG column-major. Pixels are bottom-up; the path matrix is not used. */
    /* Scale in each dimension to exactly 1024 x 682. Values are the
     * binary32 encodings of 682 / {341,171,86,43}. */
    static const uint32_t sy[] = {F32_2_0, 0x407f4060u, 0x40fdc477u, 0x417dc477u};
    unsigned zoom = s_photo_shift + 1u - hd;
    /* In v4 the desktop fits 682 panel rows into 512 texture rows. */
    uint32_t scale_y = hd ? 0x3faa8000u + (zoom << 23) : sy[s_photo_shift];
    uint32_t matrix[9] = {F32_1_0 + (zoom << 23), 0, 0, 0, scale_y,
                          0, 0, i32_to_f32(y0), F32_1_0};
    FW_VG_SETI(VG_MATRIX_MODE, VG_MATRIX_IMAGE_U2S);
    FW_VG_GET_MAT(saved);
    FW_VG_LOAD_MAT(matrix);
    FW_VG_SETI(VG_IMAGE_MODE, VG_DRAW_IMAGE_NORMAL);
    FW_VG_SETI(VG_IMAGE_QUALITY, VG_IMAGE_QUAL_BETTER);
    FW_VG_SETI(VG_BLEND_MODE, PHOTO_VG_BLEND_SRC);
    uint32_t error = 0;
    if (!s_photo_strip) {
        FW_VG_DRAW_IMAGE(image);
        error = FW_VG_GET_ERROR();
    } else {
        /* Reuse one 32 KiB image. Integer X boundaries avoid seams.
         * Full-height columns share one filter and one image transform.
         * Every pixel comes from the checked RAM cache, with no media I/O. */
        S1DetailSource *s = (S1DetailSource *)(uintptr_t)s_photo_reader;
        s_photo_columns = s_photo_rows = 0;
        for (unsigned col=0; col<DETAIL_COLUMNS; ++col) {
            if (!s || !photo_bind(ticket) || !detail_column(s,bytes,col,s_photo_tile)) {
                error=0x1001u;
                break;
            }
            if (!s_photo_mapped) {
                for (unsigned r=0;r<32;++r) {
                    unsigned sum=0;
                    for (unsigned y=4;y<16;y+=8) {
                        const uint16_t *src = s->band+(16*r+y)*DETAIL_COLUMN_W;
                        for (unsigned x=8;x<DETAIL_COLUMN_W;x+=16) {
                            uint32_t v=detail_expand(src[x]);
                            sum+=54u*(v>>24)+183u*((v>>16)&255u)+19u*((v>>8)&255u);
                        }
                    }
                    s_photo_luma[r][col]=(sum+512u)>>10;
                }
            }
            FW_VG_IMAGE_SUB_DATA(image, s->band, DETAIL_COLUMN_W*2, S1_DETAIL_VG_FORMAT,
                                 0, 0, DETAIL_COLUMN_W, S1_DETAIL_H);
            error = FW_VG_GET_ERROR();
            if (error) break;
            matrix[6]=i32_to_f32((int32_t)(col*DETAIL_COLUMN_W));
            FW_VG_LOAD_MAT(matrix);
            FW_VG_DRAW_IMAGE(image);
            error=FW_VG_GET_ERROR();
            if (error) break;
            ++s_photo_columns;
        }
        if (!error && s_photo_columns==DETAIL_COLUMNS) {
            s_photo_rows=S1_DETAIL_H;
            s_photo_mapped=1;
        }
    }
    FW_VG_LOAD_MAT(saved);
    FW_VG_SETI(VG_MATRIX_MODE, mode);
    FW_VG_SETI(VG_BLEND_MODE, blend);
    FW_VG_SETI(VG_IMAGE_MODE, image_mode);
    FW_VG_SETI(VG_IMAGE_QUALITY, quality);
    return error;
}

static int photo_transfer(int upload_only) {
    if (!s_photo_frame.allowed) {
        if (!s_photo_frame.painted)
            s1_ui_menu_photo_note(photo_generation(), S1_BG_OUTPUT, 0);
        return 0;
    }
    s_photo_frame.allowed = 0; /* One bounded upload batch and at most one opaque draw per swap. */
    uint32_t ticket, bytes;
    const uint8_t *pixels = photo_acquire(&ticket, &bytes);
    unsigned hd = bytes != 0, width = S1_MENU_PHOTO_WIDTH << hd;
    unsigned height = hd ? S1_DETAIL_H : S1_MENU_PHOTO_HEIGHT;
    if (!pixels && !(s_photo_image && s_photo_version == ticket &&
                     s_photo_rows == height && s_photo_kind)) return 0;
    int drawn = 0;
    if (!photo_bind(ticket)) {
        s1_ui_menu_photo_note(ticket, S1_BG_OWNER, 1);
        goto done;
    }
    (void)FW_VG_GET_ERROR(); /* An existing VG error is not our creation/upload result. */
    if (!s_photo_image) {
        unsigned hint = __atomic_load_n(&s_photo_hint, __ATOMIC_ACQUIRE);
        if (!s_photo_strip && !s_photo_shift && hint && hint <= PHOTO_MAX_SHIFT+hd &&
            PHOTO_TICK() - s_photo_pressure_at < 30000u)
            s_photo_shift = hint;
        /* V2.40 reserves a second surface on the first draw. A 1024x682
         * 565 upload can succeed and still run out of space on display. */
        int wide = hd && !s_photo_shift;
        s_photo_image = FW_VG_CREATE_IMAGE(wide ? S1_DETAIL_VG_FORMAT : S1_MENU_PHOTO_FORMAT,
                            s_photo_strip ? DETAIL_COLUMN_W : width >> s_photo_shift, photo_height(height),
                            VG_IMAGE_QUAL_BETTER);
        uint32_t error = FW_VG_GET_ERROR();
        if (!s_photo_image || error) {
            s1_ui_menu_photo_note(ticket, S1_BG_CREATE, error);
            if (photo_shrink(ticket, error, hd)) goto done;
            goto fail;
        }
    }
    if (!s_photo_strip && s_photo_rows < height) {
        /* A slow upload can take an entire turn. Never start another band
         * after a tick change, a closed menu or a new ownership epoch. */
        uint32_t start = PHOTO_TICK();
        unsigned i = 0;
        while (i < S1_MENU_PHOTO_BATCH && s_photo_rows < height) {
            if (i && PHOTO_TICK()!=start) break;
            if (i && !photo_bind(ticket)) goto done;
            /* Four reduced 128x4 bands fit the same 8 KiB tile as one
             * 256x8 band. Keep the original per-band yield checks and
             * issue one transfer for adjacent rows in this turn. */
            uint32_t n = 0;
            const uint8_t *data;
            do {
                unsigned y = s_photo_rows + n;
                unsigned take = height - y;
                if (take > S1_MENU_PHOTO_BAND) take = S1_MENU_PHOTO_BAND;
                const uint8_t *band;
                if (hd) {
                    S1DetailSource *source = (S1DetailSource *)(uintptr_t)pixels;
                    if (!detail_band(source, bytes, y, take)) {
                        s1_ui_menu_photo_note(ticket, S1_BG_FORMAT, y);
                        goto fail;
                    }
                    band = (const uint8_t *)source->band;
                } else {
                    band = pixels + y*S1_MENU_PHOTO_STRIDE;
                }
                photo_map_band(band, y, take, hd);
                data = photo_tile(band, take, s_photo_shift,
                                  photo_height(n)*(width >> s_photo_shift), hd);
                n += take;
                ++i;
            } while (!hd && s_photo_shift >= 2 && i < S1_MENU_PHOTO_BATCH &&
                     s_photo_rows+n < height && PHOTO_TICK() == start &&
                     photo_bind(ticket));
            if (!photo_bind(ticket)) goto done;
            unsigned dst_y = s_photo_rows >> s_photo_shift;
            unsigned dst_h = photo_height(n);
            int direct = hd && !s_photo_shift;
            FW_VG_IMAGE_SUB_DATA(s_photo_image, data,
                                 (width*(direct ? 2u : 4u)) >> s_photo_shift,
                                 direct ? S1_DETAIL_VG_FORMAT : S1_MENU_PHOTO_FORMAT,
                                 0, dst_y, width >> s_photo_shift, dst_h);
            uint32_t error = FW_VG_GET_ERROR();
            if (error) {
                s1_ui_menu_photo_note(ticket, S1_BG_UPLOAD, error);
                if (photo_shrink(ticket, error, hd)) goto done;
                goto fail;
            }
            s_photo_rows += n;
        }
        if (s_photo_rows < height) {
            s1_ui_menu_photo_note(ticket, S1_BG_UPLOAD, 0);
            photo_request_redraw(ticket);
            goto done;
        }
    }
    if (!photo_bind(ticket)) goto done;
    if (upload_only) {
        __atomic_store_n(&s_photo_hint, s_photo_shift, __ATOMIC_RELEASE);
        drawn = 1; /* Full upload or an empty scratch image ready, no LCD writes. */
        goto done;
    }
    uint32_t error = photo_draw_opaque(s_photo_image, s_photo_frame.y0, hd, ticket, bytes);
    if (!error) {
        drawn = 1;
        s_photo_frame.painted = 1;
        __atomic_store_n(&s_photo_hint, s_photo_shift, __ATOMIC_RELEASE);
        s1_ui_menu_photo_note(ticket, S1_BG_SHOWN, hd || s_photo_shift ?
            ((s_photo_strip ? DETAIL_COLUMN_W : width >> s_photo_shift) << 16) | photo_height(height) : 0);
        goto done;
    }
    s1_ui_menu_photo_note(ticket, S1_BG_DRAW, error);
    if (photo_shrink(ticket, error, hd)) goto done;
fail:
    /* Do not retry a broken asset or a failed allocation on every frame.
     * Re-entering the menu gets a new ticket and may try again. */
    photo_retire(ticket, 0);
    photo_collect(s_photo_frame.dpy, s_photo_frame.ctx);
done:
    photo_release();
    return drawn;
}

int s1_ui_menu_photo_draw(void) { return photo_transfer(0); }
#endif
