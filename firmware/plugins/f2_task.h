/* One instance in each external catalog plugin. An event or explicit action
 * posts the first turn. There is no polling timer, and at most one outstanding
 * continuation. Power notification may interrupt VFS: the current owner then
 * performs the final close instead of freeing storage under the transfer. */
#ifndef S1_F2_TASK_H
#define S1_F2_TASK_H
#include "s1_memory.h"

enum { F2_IDLE, F2_RUNNING, F2_WAITING, F2_SHUTDOWN };
enum { F2_DONE, F2_AGAIN, F2_HANDOFF, F2_STOP = -1, F2_ERROR = -2 };
enum { F2_RESERVE = 65536 };

/* Shared PB3 watermark; a successful preflight is not an allocation grant. */
static void *f2_alloc(uint32_t bytes)
{
    if (!bytes || bytes > UINT32_MAX - 63) return 0;
    uint32_t n = (bytes + 63u) & ~63u;
    S1HeapStats h;
    api->heap_get_stats(&h);
    if (n > h.largest_free || n > h.free_bytes || h.free_bytes - n < F2_RESERVE) return 0;
    void *p = api->heap_alloc(n, 64);
    if ((uintptr_t)p & 63u) {
        api->heap_free(p);
        return 0;
    }
    return p;
}
static struct {
    const S1OpticalV1 *port;
    const S1CacheV1 *gate;
    const S1UiPage *page;
    S1KeyHandle keys;
    unsigned drive, generation, active, cancelled, turn, token;
} sd = {.keys = -1};

static int f2_step(void);
static void f2_end(int result);
static void f2_retire(void);

static int f2_present(unsigned drive, unsigned generation)
{
    return api->boot_env && drive < 2 && drive == api->boot_env->drive_idx && sd.port &&
           (!sd.port->generation || generation == sd.port->generation(drive));
}

static int f2_stop(void *ctx)
{
    (void)ctx;
#ifdef F2_LOCAL_STOP
    if (F2_LOCAL_STOP()) return 1;
#endif
    return __atomic_load_n(&sd.cancelled, __ATOMIC_ACQUIRE) || !f2_present(sd.drive, sd.generation) ||
           sd.gate != s1_imaging(api)->cache || sd.gate->busy() ||
           (sd.port->stop_reason && sd.port->stop_reason(sd.drive)) ||
           api->key_is_phys_held(S1_KEY_ID_SHUTTER_HALF) || api->key_is_phys_held(S1_KEY_ID_SHUTTER_FULL) ||
           api->key_is_phys_held(S1_KEY_ID_BACK) || api->key_is_phys_held(S1_KEY_ID_BACK_ALT);
}

static int f2_key(const S1KeyEventInfo *ev, void *ctx)
{
    (void)ctx;
#ifdef F2_LOCAL_KEY
    if (ev) F2_LOCAL_KEY(ev);
#endif
    if (__atomic_load_n(&sd.active, __ATOMIC_ACQUIRE) && ev &&
        (ev->key_id == S1_KEY_ID_BACK || ev->key_id == S1_KEY_ID_BACK_ALT ||
         ev->key_id == S1_KEY_ID_SHUTTER_HALF || ev->key_id == S1_KEY_ID_SHUTTER_FULL))
        __atomic_store_n(&sd.cancelled, 1, __ATOMIC_RELEASE);
    return S1_KEY_PASS;
}

static void f2_init(const S1UiPage *page, S1F2Event event)
{
    const S1KeyHookSpec keys = {.key_id = S1_KEY_ID_ANY,
                                .events = S1_KEY_EV_PRESS,
                                .scope = S1_KEY_SCOPE_ALL,
                                .priority = 254,
                                .cb = f2_key};
    sd.turn = F2_IDLE;
    sd.port = s1_sdk_optical(api);
    sd.page = page;
    sd.keys = -1;
    if (!sd.port || !sd.port->bind || !api->boot_env || !s1_imaging(api)->media_try || !s1_imaging(api)->media_release ||
        !api->sched_post_deferred || !api->heap_get_stats || !api->heap_alloc || !api->heap_free ||
        !api->vfs_open64 || !api->vfs_read64 || !api->vfs_size64 || !api->vfs_close64 ||
        !api->dcache_clean_inv || !api->dcache_clean || !api->key_register || !api->key_unregister ||
        !api->key_is_phys_held)
        return;
    if (!sd.port->bind(page, event)) sd.keys = api->key_register(&keys);
}

static int f2_claim(unsigned from)
{
    return __atomic_compare_exchange_n(&sd.turn, &from, F2_RUNNING, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void f2_finish(int result)
{
    if (sd.active) {
        f2_end(result);
        s1_imaging(api)->media_release();
        __atomic_store_n(&sd.active, 0, __ATOMIC_RELEASE);
    }
}

static void f2_leave(void)
{
    unsigned running = F2_RUNNING;
    if (!__atomic_compare_exchange_n(&sd.turn, &running, F2_IDLE, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
        f2_finish(F2_STOP);
        f2_retire();
    }
}

static void f2_shutdown(void)
{
    __atomic_store_n(&sd.cancelled, 1, __ATOMIC_RELEASE);
    if (sd.keys >= 0) api->key_unregister(sd.keys);
    sd.keys = -1;
    if (sd.port && sd.port->bind && sd.page) sd.port->bind(sd.page, 0);
    unsigned from = __atomic_exchange_n(&sd.turn, F2_SHUTDOWN, __ATOMIC_ACQ_REL);
    if (from == F2_IDLE || from == F2_WAITING) {
        f2_finish(F2_STOP);
        f2_retire();
    }
}

static void f2_tick(void *ctx);

/* Reserve the next turn exclusively for this continuation. A simultaneous
 * page entry must never consume the turn and strand a media/frame lease.
 * No job memory is touched after handing it off to the scheduler. */
static int f2_post(void)
{
    unsigned running = F2_RUNNING;
    unsigned token = __atomic_add_fetch(&sd.token, 1, __ATOMIC_RELAXED);
    if (!__atomic_compare_exchange_n(&sd.turn, &running, F2_WAITING, 0, __ATOMIC_RELEASE,
                                     __ATOMIC_RELAXED)) {
        f2_leave();
        return -1;
    }
    int rc = api->sched_post_deferred(1, f2_tick, (void *)(uintptr_t)token);
    if (rc && f2_claim(F2_WAITING)) {
        f2_finish(F2_ERROR);
        f2_leave();
    }
    return rc;
}

static void f2_tick(void *ctx)
{
    if ((uintptr_t)ctx != __atomic_load_n(&sd.token, __ATOMIC_ACQUIRE) || !f2_claim(F2_WAITING)) return;
    int rc = f2_stop(0) ? F2_STOP : f2_step();
    if (rc == F2_HANDOFF) return;
    if (rc == F2_AGAIN) {
        (void)f2_post();
        return;
    }
    f2_finish(rc);
    f2_leave();
}

/* Caller sets up the work only after acquiring this turn. */
static int f2_begin(void)
{
    if (!f2_claim(F2_IDLE)) return 0;
    /* Core grants the media gate only AFTER synchronous plugin loading
     * and successful lifecycle registration. Never cache a boot grant. */
    if (!sd.active && sd.keys >= 0 && api->boot_env->drive_idx < 2 && sd.port == s1_sdk_optical(api) &&
        (sd.gate = s1_sdk_cache(api))) {
        sd.drive = api->boot_env->drive_idx;
        sd.generation = sd.port->generation ? sd.port->generation(sd.drive) : 0;
        __atomic_store_n(&sd.cancelled, 0, __ATOMIC_RELEASE);
        if (!f2_stop(0) && s1_imaging(api)->media_try()) {
            __atomic_store_n(&sd.active, 1, __ATOMIC_RELEASE);
            return 1;
        }
    }
    f2_leave();
    return 0;
}

static int f2_read(void *h, void *block, unsigned n)
{
    if (f2_stop(0)) return -1;
    api->dcache_clean_inv((uint32_t)(uintptr_t)block, n);
    int got = api->vfs_read64(h, block, n);
    api->dcache_clean_inv((uint32_t)(uintptr_t)block, n);
    return got;
}
#endif
