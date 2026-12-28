/* Session-only, one full JPEG per explicit confirmation. All storage
 * access and scratch allocation finish before the shutter is armed. */
enum { SH_IDLE, SH_READY, SH_TRIGGERED, SH_PROCESSING, SH_DONE, SH_SKIPPED, SH_FAILED, SH_LOADING, SH_MEMORY, SH_CACHE };
static struct {
    FoLabHalo halo;
    FoPass color, grain;
    FoOptions options;
    FoLook grid_look;
    FoGridIdentity grid_identity;
    uint32_t *nodes;
    void *ring;
    unsigned ring_bytes, state, pressed, grid_edge, grid_drive, grid_gen, grid_source;
} shutter;

enum { SC_OFF, SC_PENDING, SC_WORK, SC_HIT, SC_BUILT, SC_RAM, SC_BUSY, SC_STOP, SC_ERROR };
static unsigned shot_rev, auto_done, auto_state, auto_after, auto_retries, arm_rev, store_rev, cache_request_rev;
static unsigned media_ready = 1;
#include "film_shot_diag.h"
#include "film_shot_pace.h"
#include "film_shot_ring.h"
static void optical_changed(void);
static unsigned film_window(void)
{
    return sd.port && sd.port->bytes >= offsetof(S1OpticalV1, shot_swaps) &&
           sd.port->film_window && sd.port->film_window();
}

static int power_or_media_stop(void)
{
#ifndef S1_HOST_TEST
    return *(volatile const uint32_t *)S1_VA_LOW_BATT_FLAG_U32 ||
           *(volatile const uint32_t *)S1_VA_POFF_REASON_U32 ||
           !*(volatile const uint32_t *)S1_FW_STORAGE_RPC_READY_VA ||
           *(volatile const uint32_t *)S1_RAM_REC_FLAG_A ||
           *(volatile const uint32_t *)S1_RAM_REC_FLAG_B ||
           *(volatile const uint32_t *)S1_RAM_REC_STATE;
#else
    return 0;
#endif
}

static int film_work_stop(void)
{
    if (power_or_media_stop()) return 1;
    /* Initial reservation is not yet a running job. The scheduler/aux
     * owns work until its media handle and in-flight transfer retire. */
    if (!__atomic_load_n(&sd.active, __ATOMIC_ACQUIRE) || !work) return 0;
    if (op != SH_AUTO && op != SH_STORE && op != SHUTTER) return 0;
    if (!work->shot_rev) return 0;
    return work->shot_rev != __atomic_load_n(&shot_rev, __ATOMIC_ACQUIRE);
}

static unsigned shutter_state(void)
{
    return __atomic_load_n(&shutter.state, __ATOMIC_ACQUIRE);
}

static int shutter_available(void)
{
    return sd.port && sd.port->bytes >= offsetof(S1OpticalV1, film_window) && sd.port->shutter_ui &&
           api->key_get_screen_state;
}

static int single_drive(void)
{
#ifdef S1_HOST_TEST
    return 1;
#else
    return ((*(volatile const uint32_t *)(S1_VA_HW_PKT_MIRROR + 0x30u) >> 4) & 15u) == 2 &&
            !*(volatile const uint8_t *)(S1_VA_AF_STATUS_BASE + S1_AF_OFF_LOG_DRIVE_U8);
#endif
}

static __attribute__((noinline)) int cancel_appointment(unsigned state)
{
    __atomic_store_n(&arm_rev, 0, __ATOMIC_RELEASE);
    return __atomic_compare_exchange_n(&shutter.state, &state, SH_IDLE, 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static void shutter_key(const S1KeyEventInfo *ev)
{
    unsigned state = shutter_state();
    if (ev->key_id == S1_KEY_ID_BACK || ev->key_id == S1_KEY_ID_BACK_ALT) {
        if ((state == SH_READY || state == SH_TRIGGERED || state == SH_LOADING) &&
            cancel_appointment(state))
            toast("预约已取消|Cancelled", S1_UI_TOAST_INFO);
        return;
    }
    if (state != SH_READY && state != SH_TRIGGERED) return;
    if (ev->key_id == S1_KEY_ID_SHUTTER_FULL && api->key_is_phys_held(S1_KEY_ID_SHUTTER_FULL)) {
        unsigned accepted = state == SH_READY && ev->screen == S1_KEY_SCOPE_LIVEVIEW && single_drive();
        if (accepted) shutter.pressed = now_ms();
        /* A second physical press before a qualified CDU pass cannot
         * retarget the first appointment to the next photograph. */
        __atomic_compare_exchange_n(&shutter.state, &state, accepted ? SH_TRIGGERED : SH_SKIPPED,
                                    0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
}

static void shutter_drop_grid(void);
static void shutter_aux_trim(void);

/* Photo editor reservation or shutdown owns both buffers here. */
static void shutter_release(void)
{
    __atomic_store_n(&shutter.state, SH_IDLE, __ATOMIC_RELEASE);
    shutter_drop_grid();
    if (shutter.ring) api->heap_free(shutter.ring);
    shutter_aux_trim();
    shutter.nodes = 0;
    shutter.ring = 0;
}

static int shutter_reset(void)
{
    unsigned state = shutter_state();
    if (state == SH_PROCESSING) return -1;
    if (state != SH_IDLE && !__atomic_compare_exchange_n(&shutter.state, &state, SH_IDLE, 0,
                                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return -1;
    return 0;
}

static void optical_changed(void)
{
    (void)shutter_reset();
    __atomic_store_n(&arm_rev, 0, __ATOMIC_RELEASE);
    __atomic_add_fetch(&shot_rev, 1, __ATOMIC_RELEASE);
    auto_retries = 0;
    auto_after = now_ms() + 120;
    auto_state = !lab.enabled || !applied.enabled ? SC_OFF : SC_PENDING;
}

static const char *shutter_status(void)
{
    switch (shutter_state()) {
    case SH_READY: return shutter.options.edge == 65 ? "下张 65³|Next 65³" : "下张 33³|Next 33³";
    case SH_PROCESSING: return "正在冲印|Developing";
    case SH_TRIGGERED: return "等待普通快门主图|Waiting for ordinary-shot main image";
    case SH_DONE: return shutter.options.edge == 65 ? "已冲印 65³|Done 65³" : "已冲印 33³|Done 33³";
    case SH_SKIPPED: return "本张未冲印|Shot not developed";
    case SH_MEMORY: return "内存不足|Low memory";
    case SH_CACHE: return "请先预热配方|Build cache";
    case SH_FAILED: return "检查缓存或内存|Check cache / RAM";
    case SH_LOADING: return "正在准备|Preparing";
    default: return applied.enabled ? "未预约|Not armed" : "请先启用胶片|Enable Film first";
    }
}

static int shutter_request_options(FilmWork *w)
{
    /* The key task can edit Lab during a queued/background turn. Copy
     * a whole recipe while excluding both that writer and photo config
     * publication; do not read the mutable menu's requested look. */
    if (!lab_try()) return 0;
    if (!applied.enabled || lab.look.preset != applied.look.preset || s1_imaging(api)->photo_begin_edit(handle)) {
        lab_unlock();
        return 0;
    }
    w->job.options = lab;
    w->job.options.enabled = 1;
    FoLook *look = &w->job.options.look;
    *look = applied.look;
    look->spectral = 1;
    look->kelvin = lab.look.kelvin;
    look->shutter_us = lab.look.shutter_us;
    look->dir = lab.look.dir;
    w->shot_rev = __atomic_load_n(&shot_rev, __ATOMIC_ACQUIRE);
    if (!w->shot_rev) w->shot_rev = __atomic_add_fetch(&shot_rev, 1, __ATOMIC_RELEASE);
    int restore = api->photo_set_active(handle, applied.enabled);
    s1_imaging(api)->photo_end_edit(handle);
    lab_unlock();
    return !restore;
}

static int shutter_start(int hotkey)
{
    if (!picker_count(0) || !shutter_available() || !single_drive() || !applied.enabled) {
        toast("未预约：请启用胶片并选择单张拍摄|Enable Film and use single drive", S1_UI_TOAST_WARN);
        return -1;
    }
    if (hotkey && power_or_media_stop()) goto busy;
    unsigned state = shutter_state();
    if (state == SH_READY || state == SH_LOADING || (!hotkey && state == SH_TRIGGERED)) {
        /* Cancel only the state we observed, not a shot which took ownership
         * as READY went to TRIGGERED. */
        if (!cancel_appointment(state)) goto busy;
        if (state == SH_LOADING && (!hotkey || op == SHUTTER))
            __atomic_store_n(&sd.cancelled, 1, __ATOMIC_RELEASE);
        return hotkey;
    }
    /* Do not join a retiring warm worker once the shutter owns this shot. */
    if (state == SH_TRIGGERED || state == SH_PROCESSING) goto busy;
    unsigned rev = __atomic_load_n(&shot_rev, __ATOMIC_ACQUIRE);
    if (rev && __atomic_load_n(&cache_request_rev, __ATOMIC_ACQUIRE) == rev &&
        !__atomic_load_n(&sd.cancelled, __ATOMIC_ACQUIRE) &&
        __atomic_compare_exchange_n(&shutter.state, &state, SH_LOADING, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&arm_rev, rev, __ATOMIC_RELEASE);
        if (rev != __atomic_load_n(&shot_rev, __ATOMIC_ACQUIRE)) (void)shutter_reset();
        return 0; /* explicitly join; do not follow the worker's possibly retired pointer */
    }
    if (sd.active || deferred_change || !start_work(SHUTTER)) goto busy;
    if (!shutter_request_options(work)) {
        f2_finish(F2_STOP);
        f2_leave();
        goto busy;
    }
    __atomic_store_n(&shutter.state, SH_LOADING, __ATOMIC_RELEASE);
    return f2_post();
busy:
    toast("未预约：相机忙|Not armed: busy", S1_UI_TOAST_WARN);
    return -1;
}

static int shutter_hotkey(void) { return shutter_start(1); }

static int grid_matches(const FilmWork *w)
{
    const FoLook *x = &shutter.grid_look, *y = &w->job.options.look;
    return shutter.nodes && shutter.grid_edge == w->job.options.edge && shutter.grid_drive == sd.drive &&
           shutter.grid_gen == sd.generation && x->pack == y->pack && x->preset == y->preset &&
           x->strength == y->strength && x->ev10 == y->ev10 && x->contrast == y->contrast &&
           x->saturation == y->saturation && x->warmth == y->warmth && x->tint == y->tint &&
           x->roll == y->roll && x->lift == y->lift && x->spectral == y->spectral &&
           x->kelvin == y->kelvin && x->shutter_us == y->shutter_us && x->dir == y->dir;
}

static int aux_try(void (*fn)(void *), void *ctx)
{
    const S1PhotoFast *f = s1_imaging(api)->photo_fast();
    return f && f->file && f->file(0, 0, 0, -1) == S1_PHOTO_FAST_AUX_TAG && f->aux_try &&
           f->aux_try(fn, ctx);
}

static int aux_fp_ready(void)
{
#ifndef S1_HOST_TEST
    unsigned cp, exc;
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 2" : "=r"(cp));
    if ((cp & 0xc0f00000u) != 0x00f00000u) return 0;
    __asm__ volatile("vmrs %0, fpexc" : "=r"(exc));
    if ((exc & 0xc0000000u) != 0x40000000u) return 0;
#endif
    return 1;
}

static void shutter_cache_worker(void *ctx)
{
    FilmWork *w = ctx;
    if (!aux_fp_ready()) {
        w->aux_result = FO_BYPASS;
        (void)f2_post();
        return;
    }
    FoResult rc;
    unsigned batch = 0, units = 0, last = now_ms();
    do {
        rc = fo_cache_step(&w->cache);
        unsigned now = now_ms();
        if (rc == FO_MORE && (++units >= SH_TURN_UNITS || now - last >= SH_TURN_TICKS)) {
            if (api->yield_ms) api->yield_ms(1);
            last = now_ms();
            units = 0;
        }
    } while (rc == FO_MORE && ++batch < 4096);
    if (rc == FO_MORE) {
        fo_cache_cancel(&w->cache);
        rc = fo_cache_step(&w->cache);
    }
    w->aux_result = rc;
    (void)f2_post();
}

static void shutter_aux_prepare(void);
static int shutter_aux_idle(void);

static int shutter_install(FilmWork *w)
{
    if (f2_stop(0) || !applied.enabled || s1_imaging(api)->photo_begin_edit(handle)) return F2_STOP;
    int rc = F2_STOP;
    if (w->shot_rev == __atomic_load_n(&shot_rev, __ATOMIC_ACQUIRE) && !sd.cancelled &&
        (op == SH_AUTO || shutter_state() == SH_LOADING)) {
        if (w->grid) {
            shutter_drop_grid();
            shutter.nodes = w->grid;
            w->grid = 0;
            shutter.grid_look = w->job.options.look;
            shutter.grid_identity = w->cache.identity;
            shutter.grid_edge = w->job.options.edge;
            shutter.grid_drive = sd.drive;
            shutter.grid_gen = sd.generation;
            shutter.grid_source = w->cache.hits ? SC_HIT : w->cache.built ? SC_BUILT : SC_RAM;
            if (lab.enabled && w->cache.was_missing && shutter.grid_source == SC_RAM)
                store_rev = w->shot_rev; /* a single eligible writeback, with no rebake */
        }
        if (op != SHUTTER && (shutter_state() != SH_LOADING ||
            __atomic_load_n(&arm_rev, __ATOMIC_ACQUIRE) != w->shot_rev)) rc = F2_DONE;
        else {
            if (!shutter.ring) shutter.ring = shot_ring_alloc(&shutter.ring_bytes);
            if (shutter.ring) {
                shutter.options = w->job.options;
                shutter_aux_prepare();
                unsigned expected = SH_LOADING;
                if (__atomic_compare_exchange_n(&shutter.state, &expected, SH_READY, 0,
                                                __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
                    __atomic_store_n(&arm_rev, 0, __ATOMIC_RELEASE);
                    rc = F2_DONE;
                }
            } else {
                __atomic_store_n(&shutter.state, SH_MEMORY, __ATOMIC_RELEASE);
                rc = F2_ERROR;
            }
        }
    }
    if (api->photo_set_active(handle, applied.enabled)) {
        (void)shutter_reset();
        rc = F2_ERROR;
    }
    s1_imaging(api)->photo_end_edit(handle);
    return rc;
}

static int shutter_prepare(FilmWork *w)
{
    if (op == SH_STORE && !w->stage) {
        if (!grid_matches(w) || !film_window() || !shutter_aux_idle() ||
            !aux_try(0, 0) || s1_imaging(api)->photo_begin_edit(handle))
            return F2_STOP;
        /* Move the complete application-owned table under the edit gate.
         * No armed shot can refer to it; a new explicit request can join
         * this work and is installed only after it retires. */
        w->grid = shutter.nodes;
        shutter.nodes = 0;
        int active = api->photo_set_active(handle, applied.enabled);
        s1_imaging(api)->photo_end_edit(handle);
        if (active) return F2_ERROR;
        w->stage = 1;
        if (fo_cache_begin(&w->cache, FO_PERSIST_NEW, &w->io, &w->job.options.look, w->job.options.edge,
                           w->grid, FO_LUT_BYTES(w->job.options.edge)) != FO_OK) return F2_ERROR;
        w->aux = 1;
        if (aux_try(shutter_cache_worker, w)) return F2_HANDOFF;
        w->aux = 0;
        w->cache.stage = 0;
        return shutter_install(w); /* pool busy, RAM table still valid */
    }
    if (!w->stage) {
        if (grid_matches(w)) return shutter_install(w);
        /* Drop a mismatched inactive grid before allocating another 65³. */
        if (s1_imaging(api)->photo_begin_edit(handle)) return F2_STOP;
        shutter_drop_grid();
        int active = api->photo_set_active(handle, applied.enabled);
        s1_imaging(api)->photo_end_edit(handle);
        if (active) return F2_ERROR;
        unsigned edge = w->job.options.edge, bytes = FO_LUT_BYTES(edge);
        w->grid = reserve(0, bytes, FO_LINE);
        if (!w->grid) {
            if (op != SH_AUTO) __atomic_store_n(&shutter.state, SH_MEMORY, __ATOMIC_RELEASE);
            return F2_ERROR;
        }
        FoCacheMode mode = FO_ENSURE_RAM;
        w->stage = 1;
        {
            /* The VFS write path is reachable only on the dormant RTOS
             * worker. With no task, build the exact same grid RAM-only. */
            FoCacheMode bg = op == SH_AUTO && film_window() && api->vfs_write64 && api->fs_mkdir ?
                             FO_ENSURE_NEW : FO_ENSURE_RAM;
            if (fo_cache_begin(&w->cache, bg, &w->io, &w->job.options.look, edge, w->grid, bytes) != FO_OK)
                return F2_ERROR;
            w->aux = 1;
            (void)aux_try(0, 0);
            if (aux_try(shutter_cache_worker, w)) return F2_HANDOFF;
            w->aux = 0;
            w->cache.stage = 0; /* no step was dispatched so no file was opened */
        }
        if (fo_cache_begin(&w->cache, mode, &w->io, &w->job.options.look, edge, w->grid, bytes) != FO_OK) return F2_ERROR;
    }
    unsigned start = slice_ms(), i = 0;
    FoResult rc;
    if (w->aux) rc = w->aux_result;
    else do {
        rc = fo_cache_step(&w->cache);
    } while (rc == FO_MORE && slice_left(++i, start));
    if (rc == FO_MORE) return F2_AGAIN;
    if (w->aux && rc == FO_BYPASS) {
        w->aux = 0;
        w->cache.stage = 0; /* admission denied before any transfer */
        if (op == SH_STORE) return shutter_install(w);
        if (fo_cache_begin(&w->cache, FO_ENSURE_RAM, &w->io, &w->job.options.look, w->job.options.edge, w->grid,
                           FO_LUT_BYTES(w->job.options.edge)) != FO_OK) return F2_ERROR;
        return F2_AGAIN;
    }
    if (rc == FO_CANCELLED) return F2_STOP;
    if (rc != FO_OK && (op == SH_STORE ||
        (op == SH_AUTO && w->cache.baked_nodes == FO_NODE_COUNT(w->job.options.edge)))) {
        /* A write/verification error does not invalidate a complete,
         * never-published RAM grid. No automatic retry/overwrite. */
        w->cache.was_missing = 0;
        return shutter_install(w);
    }
    if (rc != FO_OK) {
        if (op != SH_AUTO && (rc == FO_MISS || rc == FO_BAD_CACHE))
            __atomic_store_n(&shutter.state, SH_CACHE, __ATOMIC_RELEASE);
        return F2_ERROR;
    }
    return shutter_install(w);
}

static void shutter_finished(FilmWork *w, int result)
{
    if (op == SH_AUTO || op == SH_STORE) {
        __atomic_store_n(&cache_request_rev, 0, __ATOMIC_RELEASE);
        if (w->shot_rev != __atomic_load_n(&shot_rev, __ATOMIC_ACQUIRE)) return;
        auto_state = !result ? shutter.grid_source : result == F2_STOP ? SC_STOP : SC_ERROR;
        if (op == SH_AUTO && result == F2_STOP && !sd.cancelled && auto_retries < 4 && !power_or_media_stop()) {
            auto_done = 0; /* transient open UI or photo contention */
            auto_after = now_ms() + 250;
            ++auto_retries;
        }
        /* Background-only work stays silent. A joined explicit appointment
         * reports through the same completion path as a manual job. */
        if (result ? __atomic_load_n(&arm_rev, __ATOMIC_ACQUIRE) != w->shot_rev :
                     shutter_state() != SH_READY) return;
    }
    unsigned state = SH_LOADING;
    if (result && !__atomic_compare_exchange_n(&shutter.state, &state, result == F2_STOP ? SH_IDLE : SH_FAILED,
                                                0, __ATOMIC_RELEASE, __ATOMIC_RELAXED) &&
        state == SH_IDLE) return; /* BACK or hotkey already cancelled */
    toast(shutter_status(), result ? S1_UI_TOAST_WARN : S1_UI_TOAST_OK);
}

static void shutter_aux_collect(void);

static void optical_tick(void)
{
    shutter_aux_collect();
    if (shutter_state() == SH_DONE || shutter_state() == SH_SKIPPED || shutter_state() == SH_FAILED ||
        shutter_state() == SH_IDLE) shot_diag_tick();
    if ((!lab.enabled || !applied.enabled) && !shutter.nodes && !deferred_change) return;
    unsigned state = shutter_state();
    if (state == SH_TRIGGERED && now_ms() - shutter.pressed > 4000)
        __atomic_compare_exchange_n(&shutter.state, &state, SH_SKIPPED, 0,
                                    __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    if (!sd.active && state == SH_LOADING) {
        /* The explicit SET may have arrived during cache installation.
         * Resolve that one immutable intent without resurrecting a BACK. */
        unsigned rev = __atomic_exchange_n(&arm_rev, 0, __ATOMIC_ACQ_REL);
        if (rev && rev == __atomic_load_n(&shot_rev, __ATOMIC_ACQUIRE)) {
            if (start_work(SHUTTER)) {
                if (shutter_request_options(work)) { (void)f2_post(); return; }
                f2_finish(F2_STOP);
                f2_leave();
            }
            unsigned loading = SH_LOADING;
            __atomic_compare_exchange_n(&shutter.state, &loading, SH_FAILED, 0,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        }
    }
    if (deferred_change && !sd.active) {
        deferred_change = 0;
        change(0);
    }
#ifndef S1_HOST_TEST
    unsigned ready = !!*(volatile const uint32_t *)S1_FW_STORAGE_RPC_READY_VA;
#else
    unsigned ready = 1;
#endif
    if ((!ready && media_ready) || (shutter.nodes && !f2_present(shutter.grid_drive, shutter.grid_gen))) {
        if (shutter_state() != SH_PROCESSING && !s1_imaging(api)->photo_begin_edit(handle)) {
            shutter_release();
            (void)api->photo_set_active(handle, applied.enabled);
            s1_imaging(api)->photo_end_edit(handle);
        }
        optical_changed();
    }
    media_ready = ready;
    if (!lab.enabled && !sd.active && shutter.nodes && state != SH_READY && state != SH_TRIGGERED &&
        state != SH_PROCESSING && !s1_imaging(api)->photo_begin_edit(handle)) {
        shutter_drop_grid();
        shutter_aux_trim();
        if (shutter.ring) api->heap_free(shutter.ring);
        shutter.ring = 0;
        (void)api->photo_set_active(handle, applied.enabled);
        s1_imaging(api)->photo_end_edit(handle);
    }
    if (!lab.enabled || !applied.enabled || !picker_count(0) || sd.active ||
        (sd.port && sd.port->acquire) || shutter_state() == SH_READY || shutter_state() == SH_TRIGGERED)
        return;
    unsigned rev = __atomic_load_n(&shot_rev, __ATOMIC_ACQUIRE);
    if (store_rev == rev && rev && shutter_aux_idle() && film_window() && !power_or_media_stop() &&
        api->vfs_write64 && api->fs_mkdir) {
        store_rev = 0;
        if (aux_try(0, 0)) {
            if (start_work(SH_STORE)) {
                if (shutter_request_options(work)) {
                    __atomic_store_n(&cache_request_rev, work->shot_rev, __ATOMIC_RELEASE);
                    auto_state = SC_WORK;
                    (void)f2_post();
                } else {
                    f2_finish(F2_STOP);
                    f2_leave();
                    auto_state = SC_BUSY;
                }
            } else auto_state = SC_BUSY;
        }
        return;
    }
    if (auto_done == rev || (int32_t)(now_ms() - auto_after) < 0 || power_or_media_stop()) return;
    if (!start_work(SH_AUTO)) {
        auto_after = now_ms() + 500;
        auto_state = SC_BUSY;
        if (++auto_retries >= 4) auto_done = __atomic_load_n(&shot_rev, __ATOMIC_ACQUIRE);
        return;
    }
    if (!shutter_request_options(work)) {
        f2_finish(F2_STOP);
        f2_leave();
        auto_after = now_ms() + 500;
        auto_state = SC_BUSY;
        if (++auto_retries >= 4) auto_done = rev;
        return;
    }
    __atomic_store_n(&cache_request_rev, work->shot_rev, __ATOMIC_RELEASE);
    auto_done = work->shot_rev;
    auto_state = SC_WORK;
    (void)f2_post();
}

static int shutter_stop(void)
{
    return !single_drive() || !f2_present(pack_drive, pack_generation) || power_or_media_stop() ||
        (sd.port->stop_reason && sd.port->stop_reason(pack_drive)) ||
        api->key_get_screen_state() != S1_KEY_SCOPE_LIVEVIEW;
}

static int shutter_delay(unsigned ms)
{
#ifdef S1_HOST_TEST
    if (!api->yield_ms) return -1;
    api->yield_ms(ms);
    return 0;
#else
    unsigned psr;
    __asm__ volatile("mrs %0, cpsr" : "=r"(psr));
    if ((psr & 0x80u) || ((psr & 0x1fu) != 0x13u && (psr & 0x1fu) != 0x1fu)) return -1;
    return ((int (*)(unsigned))(S1_FW_RTOS_DLY_TSK | 1u))(ms);
#endif
}

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include "film_shot_worker.h"

static void shutter_strips(FoPass *pass, unsigned phase, ShotPace *pace, ShotWatch *watch)
{
    for (unsigned i = 0; i < pass->count; ++i) {
        fo_strip_worker(pass, i, i+1, 0);
        unsigned rows = (i+1)*FO_STRIP_ROWS, height = pass->frame->height;
        shot_turn(pace, watch, phase, rows, height);
    }
}

/* Serial bounded kernel calls, independent from cooperative delay. A
 * cursor change proves the class only when exactly one cursor moved.
 * Do not split a future fused call (or a no-op/error) using guessed time. */
static __attribute__((noinline)) FoResult shutter_halo(ShotPace *pace, ShotWatch *watch)
{
    static const uint8_t substage[8] = {
        HS_OTHER, HS_CAPTURE, HS_FILTER, HS_OTHER, HS_COMPOSE, HS_OTHER, HS_OTHER, HS_OTHER
    };
    FoLabHalo *h = &shutter.halo;
    if (h->curve_space) watch->d.halo_flags |= HS_TABLE_SPACE;
    FoResult rc;
    do {
        unsigned a = h->captured, b = h->filtered, c = h->next;
        unsigned begin = now_ms();
        rc = fo_lab_halo_step(h, 0);
        unsigned end = now_ms();
        unsigned k = substage[(a != h->captured) | (b != h->filtered)<<1 | (c != h->next)<<2];
        ++watch->d.halo_steps[k];
        watch->d.halo_step_ticks[k] += end - begin;
        unsigned waiting = watch->d.delay_ticks_phase[S1_SHOT_HALO];
        if (shot_turn_at(pace, watch, S1_SHOT_HALO, h->progress, 100, end)) {
            ++watch->d.halo_waits[k];
            watch->d.halo_wait_ticks[k] += watch->d.delay_ticks_phase[S1_SHOT_HALO] - waiting;
        }
    } while (rc == FO_MORE);
    if (h->expanded) watch->d.halo_flags |= HS_TABLE_EXPANDED;
    return rc;
}

static __attribute__((noinline)) int shutter_photo(S1PhotoPass *p, const FoFrame *frame)
{
    if (shutter_state() != SH_TRIGGERED || (p->w < 2560 && !(p->w == 2016 && p->phys_h == 2016))) return 0;
    /* The native rate-control estimate remains unmodified, so the
     * final candidate can still cover every row. */
    if (p->is_est) return 1;
    unsigned expected = SH_TRIGGERED;
    if (!__atomic_compare_exchange_n(&shutter.state, &expected, SH_PROCESSING, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
    const FoOptions *o = &shutter.options;
    ShotWatch *watch = &active_shot;
    *watch = (ShotWatch){0};
    watch->d.tick = watch->last_probe = now_ms();
    watch->d.edge = o->edge;
    watch->d.width = p->w;
    watch->d.height = p->phys_h;
    watch->d.ring_bytes = shutter.ring_bytes;
    watch->d.layout = SH_LAYOUT_KNOWN | (p->is_nv16 ? SH_LAYOUT_NV16 : 0) |
                     (p->y_cached ? SH_LAYOUT_Y_CACHED : 0) | (p->c_cached ? SH_LAYOUT_UV_CACHED : 0) |
                     (p->y_va >= 0x82000000u ? SH_LAYOUT_Y_BANK1 : 0) |
                     (p->c_va >= 0x82000000u ? SH_LAYOUT_UV_BANK1 : 0);
    if (S1_OPTICAL_COVERS(sd.port, shot_display) && sd.port->shot_display) {
        watch->d.layout |= SH_DISPLAY_OBSERVED;
        (void)shot_display(&watch->commit_start);
    }
    watch->swap_start = shot_swap_count();
    shot_sample(watch);
    unsigned reason = FSD_SHOT_GUARD;
    FoLabDiffusion d = o->lab;
    if (fo_pack_film(&pack, o->look.preset)->flags & FO_FILM_MONO) d.halation = 0;
    /* Capture the actual installed table and the armed spatial settings,
     * including the monochrome clamp. Never sample mutable menu settings. */
    watch->d.identity = shutter.grid_identity;
    watch->d.grid_source = shutter.grid_source;
    watch->d.y_stride = frame->y.stride;
    watch->d.uv_stride = frame->uv.stride;
    watch->d.y_mod8 = (uintptr_t)frame->y.data & 7;
    watch->d.uv_mod8 = (uintptr_t)frame->uv.data & 7;
    watch->d.compact = d.compact;
    watch->d.radius = d.radius;
    watch->d.threshold = d.threshold;
    watch->d.halation = d.halation;
    watch->d.bloom = d.bloom;
    watch->d.knee = d.knee;
    watch->d.grain_seed = o->grain.seed;
    watch->d.strength = o->grain.strength;
    watch->d.clump = o->grain.clump;
    watch->d.chroma = o->grain.chroma;
    /* Validate everything before changing the encoder input. Only the
     * native still caller holds the complete frame during these yields. */
    if (p->context != S1_PHOTO_CTX_STILL_FINAL || now_ms() - shutter.pressed > 4000 ||
        shutter_stop() || p->w * p->phys_h > 24576000u || p->decimated ||
        p->skip_step > 1 || p->slice_count != 1 || frame->row0 ||
        frame->row_step != 1 || frame->height != p->phys_h)
        goto refuse;
    reason = FSD_SETUP;
    if (fo_lut_plan(&shutter.color, frame, shutter.nodes, o->edge, FO_LUT_BYTES(o->edge)) != FO_OK ||
        fo_grain_plan(&shutter.grain, frame, &pack, o->look.preset, o->grain) != FO_OK ||
        fo_lab_halo_init(&shutter.halo, frame, d, 1, shutter.ring, shutter.ring_bytes) != FO_OK)
        goto refuse;
    sd.port->shutter_ui(S1_SHOT_PREP);
    unsigned started = now_ms();
    reason = FSD_NO_SWAP;
    for (unsigned i = 0; !sd.port->shutter_ui(S1_SHOT_QUERY); ++i) {
        unsigned now = now_ms();
        if (i == 32 || now - started >= 100 || shot_wait(watch, 0)) goto refuse;
    }
    reason = FSD_SHOT_GUARD;
    if (shutter_stop()) goto refuse;
    /* No cancellation once writing begins. All non-failing passes are
     * joined synchronously before returning the borrowed frame. */
    unsigned stage = now_ms();
    ShotPace pace = {0, stage};
    watch->d.prep_ms = stage - watch->d.tick;
    watch->report_time = stage;
    watch->d.progress_sent = S1_SHOT_LUT << 8;
    sd.port->shutter_ui(S1_SHOT_RUN);
    if (!color_worker_strips(&shutter.color, &pace, watch))
        shutter_strips(&shutter.color, S1_SHOT_LUT, &pace, watch);
    watch->d.worker_tiles = shot_aux.used;
    watch->d.worker_replays = shot_aux.missed;
    watch->d.color_ms = now_ms() - stage;
    stage += watch->d.color_ms;
    shot_report(watch, S1_SHOT_HALO << 8, stage);
    FoResult result = shutter_halo(&pace, watch);
    watch->d.halo_ms = now_ms() - stage;
    stage += watch->d.halo_ms;
    if (o->grain.strength) {
        shot_report(watch, S1_SHOT_GRAIN << 8, stage);
        shutter_strips(&shutter.grain, S1_SHOT_GRAIN, &pace, watch);
    }
    watch->d.grain_ms = now_ms() - stage;
    p->modified = 1;
    complete(&perf, p, now_ms() - started);
    shutter.color.frame = shutter.grain.frame = shutter.halo.frame = 0;
    if ((watch->d.worker_flags & AX_LAUNCHED) &&
        __atomic_load_n(&shot_aux.life, __ATOMIC_ACQUIRE) == AX_RUN)
        watch->d.worker_flags |= AX_ACTIVE_AT_RETURN;
    shot_finish(watch, result == FO_OK ? FSD_DONE : FSD_KERNEL);
    sd.port->shutter_ui(result == FO_OK ? S1_SHOT_DONE : S1_SHOT_ABORT);
    __atomic_store_n(&shutter.state, result == FO_OK ? SH_DONE : SH_FAILED, __ATOMIC_RELEASE);
    return 1;
refuse:
    watch->d.prep_ms = now_ms() - watch->d.tick;
    shot_finish(watch, reason);
    shutter.color.frame = shutter.grain.frame = shutter.halo.frame = 0;
    sd.port->shutter_ui(S1_SHOT_ABORT);
    __atomic_store_n(&shutter.state, SH_SKIPPED, __ATOMIC_RELEASE);
    return 1; /* Opted-in frame stays unmodified; native encoder may save it. */
}
