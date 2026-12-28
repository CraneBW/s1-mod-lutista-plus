/* One bounded mailbox to a verified dormant MC892 RTOS worker. The
 * worker receives ONLY an owned tile and immutable pinned nodes. No
 * native frame, S1PhotoPass, CDU lock, caller stack, or VFS handle. */
#include "../../features/film_optical/film_internal.h"
enum { AX_IDLE, AX_RUN, AX_EXIT };
enum { AX_EMPTY, AX_POST, AX_BUSY, AX_DONE };
enum { AX_BYTES = 18 * 1024 }; /* unchanged PB3 reservation */
enum { AX_LAUNCHED=1, AX_ENTERED=2, AX_FP_READY=4, AX_LATE=8, AX_MISS_LIMIT=16, AX_REJECTED=32,
       AX_ACTIVE_AT_RETURN=64 };
static struct {
    unsigned life, cell, closing, detached, trim;
    unsigned used, missed, posts, withdrawn, rows;
    unsigned flags, wait_calls, wait_ticks;
    uint8_t *tile;
    uint32_t *retired;
    FoFrame frame;
    FoPass pass;
} shot_aux;

static int shutter_aux_idle(void)
{
    return __atomic_load_n(&shot_aux.life, __ATOMIC_ACQUIRE) == AX_IDLE;
}

static int shutter_aux_reapable(void)
{
    return __atomic_load_n(&shot_aux.life, __ATOMIC_ACQUIRE) == AX_EXIT &&
           __atomic_load_n(&shot_aux.detached, __ATOMIC_ACQUIRE);
}

/* Only the editor may reap, including on the synchronous OFF path. EXIT
 * is published after the worker's last access, not after dly_tsk starts. */
static void shutter_aux_reap(void)
{
    if (shot_aux.retired) api->heap_free(shot_aux.retired);
    shot_aux.retired = 0;
    shot_aux.pass.nodes = 0;
    shot_aux.pass.frame = 0;
    shot_aux.frame.y.data = shot_aux.frame.uv.data = 0;
    if (shot_aux.trim && shot_aux.tile) {
        api->heap_free(shot_aux.tile);
        shot_aux.tile = 0;
    }
    __atomic_store_n(&shot_aux.life, AX_IDLE, __ATOMIC_RELEASE);
}

static void shutter_aux_collect(void)
{
    if (!shutter_aux_reapable() || s1_imaging(api)->photo_begin_edit(handle)) return;
    if (shutter_aux_reapable()) shutter_aux_reap();
    (void)api->photo_set_active(handle, applied.enabled);
    s1_imaging(api)->photo_end_edit(handle);
}

/* Caller holds the nonwaiting photo editor or main lane. A late
 * sibling pins at most one old grid and one tile, never the main image. */
static void shutter_drop_grid(void)
{
    if (!shutter.nodes) return;
    if (!shutter_aux_idle() && shot_aux.pass.nodes == shutter.nodes)
        shot_aux.retired = shutter.nodes;
    else api->heap_free(shutter.nodes);
    shutter.nodes = 0;
}

static void shutter_aux_trim(void)
{
    shot_aux.trim = 1;
    if (shutter_aux_reapable()) shutter_aux_reap();
    if (shot_aux.tile && shutter_aux_idle()) {
        api->heap_free(shot_aux.tile);
        shot_aux.tile = 0;
    }
}

static void shutter_aux_prepare(void)
{
    if (shutter_aux_reapable()) shutter_aux_reap();
    if (!shutter_aux_idle() || !aux_try(0, 0)) return;
    shot_aux.trim = 0;
    if (!shot_aux.tile) shot_aux.tile = reserve(0, AX_BYTES, FO_LINE);
}

static void shot_aux_worker(void *ctx)
{
    (void)ctx;
    unsigned safe = aux_fp_ready();
    __atomic_fetch_or(&shot_aux.flags, AX_ENTERED | (safe ? AX_FP_READY : 0), __ATOMIC_RELAXED);
    /* The initial tile was posted BEFORE native start. An empty mailbox
     * is an interval, not a spin. Closing/idle/total bounds are independent
     * of the clock, so a lost coordinator cannot strand a runnable task. */
    unsigned idle = 0;
    for (unsigned i = 0; safe && i < 6144 &&
            !__atomic_load_n(&shot_aux.closing, __ATOMIC_ACQUIRE); ++i) {
        unsigned cell = __atomic_load_n(&shot_aux.cell, __ATOMIC_ACQUIRE);
        if (cell == AX_POST && __atomic_compare_exchange_n(&shot_aux.cell, &cell, AX_BUSY, 0,
                                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            fo_strip_worker(&shot_aux.pass, 0, 1, 1);
            __atomic_store_n(&shot_aux.cell, AX_DONE, __ATOMIC_RELEASE);
            idle = 0;
        } else {
            if (++idle >= 8 || __atomic_load_n(&shot_aux.closing, __ATOMIC_ACQUIRE)) break;
            unsigned before = now_ms();
            __atomic_add_fetch(&shot_aux.wait_calls, 1, __ATOMIC_RELAXED);
            int rc = shutter_delay(1);
            __atomic_add_fetch(&shot_aux.wait_ticks, now_ms() - before, __ATOMIC_RELAXED);
            if (rc) break;
        }
    }
    __atomic_store_n(&shot_aux.life, AX_EXIT, __ATOMIC_RELEASE);
}

#include "film_shot_copy.h"

static void transfer_tile(const FoFrame *frame, unsigned row, int commit)
{
    unsigned n = shot_aux.frame.height;
    unsigned sub = frame->format == FO_NV12;
    /* Same row-exact clean/invalidates as the serial LUT. Do not span
     * pitch gaps (which can contain the other plane), or DSB per plane. */
    if (!commit) fo_maintain(frame, row, n, FO_CLEAN_INV, 0);
    copy_plane(&frame->y, row, n, shot_aux.frame.y.data, frame->width, commit);
    copy_plane(&frame->uv, row >> sub, n >> sub, shot_aux.frame.uv.data, frame->width, commit);
    if (commit) fo_maintain(frame, row, n, FO_CLEAN, 0);
}

static int stage_tile(const FoPass *p, unsigned row, unsigned tile_rows)
{
    const FoFrame *f = p->frame;
    unsigned n = f->height - row, w = f->width;
    if (n > tile_rows) n = tile_rows;
    unsigned y = n*w, uv = (f->format == FO_NV12 ? y/2 : y);
    shot_aux.frame = (FoFrame){{shot_aux.tile,w,y,0}, {shot_aux.tile+y,w,uv,0},
                               w,n,0,1,f->format,0,0};
    if (fo_lut_plan(&shot_aux.pass, &shot_aux.frame, p->nodes, p->edge, FO_LUT_BYTES(p->edge)) != FO_OK)
        return 0;
    transfer_tile(f, row, 0);
    ++shot_aux.posts;
    __atomic_store_n(&shot_aux.cell, AX_POST, __ATOMIC_RELEASE);
    return 1;
}

/* Coordinator never waits for a tile. It does full local bands between
 * mailbox requests, recomputes an exact missed band and withdraws a
 * not-yet-started copy atomically. Repeated misses retire the sibling. */
static int color_worker_strips(FoPass *p, ShotPace *pace, ShotWatch *watch)
{
    shot_aux.used = shot_aux.missed = 0;
    const FoFrame *f = p->frame;
    unsigned pair = f->format == FO_NV12 ? 2 : 1;
    unsigned tile = pair * (AX_BYTES / (f->width*(pair+1)));
    if (tile > FO_STRIP_ROWS) tile = FO_STRIP_ROWS;
    if (!shot_aux.tile || !shutter_aux_idle() || p->count < 4 || !tile) return 0;

    shot_aux.closing = shot_aux.detached = 0;
    shot_aux.flags = shot_aux.wait_calls = shot_aux.wait_ticks = 0;
    shot_aux.posts = shot_aux.withdrawn = shot_aux.rows = 0;
    if (!stage_tile(p, 0, tile)) return 0;
    __atomic_store_n(&shot_aux.life, AX_RUN, __ATOMIC_RELEASE);
    if (!aux_try(shot_aux_worker, 0)) {
        shot_aux.cell = AX_EMPTY;
        __atomic_store_n(&shot_aux.life, AX_IDLE, __ATOMIC_RELEASE);
        if (watch) watch->d.worker_flags = AX_REJECTED;
        return 0;
    }

    unsigned row = tile, delegated = 0, misses = 0, flags = AX_LAUNCHED;
    for (;;) {
        /* Give the sibling computation comparable to the owned band;
         * after a miss leave twice that work before the next judgement. */
        unsigned end = fo_min(row + (delegated ? (misses ? 2u : 1u) * tile : FO_STRIP_ROWS), f->height);
        if (row != end) {
            fo_lut_band(p, row, end);
            row = end;
        }
        unsigned cell = __atomic_load_n(&shot_aux.cell, __ATOMIC_ACQUIRE);
        if (cell == AX_POST && __atomic_compare_exchange_n(&shot_aux.cell, &cell, AX_EMPTY, 0,
                                                           __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            ++shot_aux.withdrawn;
        if (cell == AX_DONE) {
            transfer_tile(f, delegated, 1);
            ++shot_aux.used;
            shot_aux.rows += shot_aux.frame.height;
            misses = 0;
        } else {
            fo_lut_band(p, delegated, fo_min(delegated + tile, f->height));
            ++shot_aux.missed;
            ++misses;
        }
        int yielded = shot_turn(pace, watch, S1_SHOT_LUT, row, f->height);
        if (row == f->height || __atomic_load_n(&shot_aux.life, __ATOMIC_ACQUIRE) != AX_RUN ||
            (yielded && power_or_media_stop())) break;
        if (misses >= 3) { flags |= AX_MISS_LIMIT; break; }
        /* A busy job which has already missed its deadline is never
         * copied late. Work locally until its OWN tile can be reused. */
        for (;;) {
            if (row == f->height || __atomic_load_n(&shot_aux.life, __ATOMIC_ACQUIRE) != AX_RUN)
                goto detach;
            cell = __atomic_load_n(&shot_aux.cell, __ATOMIC_ACQUIRE);
            if (cell != AX_BUSY) break;
            end = fo_min(row + FO_STRIP_ROWS, f->height);
            fo_lut_band(p, row, end);
            row = end;
            if (shot_turn(pace, watch, S1_SHOT_LUT, row, f->height) && power_or_media_stop()) goto detach;
        }
        if (!stage_tile(p, row, tile)) break;
        delegated = row;
        row = fo_min(row + tile, f->height);
    }
detach:
    __atomic_store_n(&shot_aux.closing, 1, __ATOMIC_RELEASE);
    unsigned detached_late = __atomic_load_n(&shot_aux.life, __ATOMIC_ACQUIRE) != AX_EXIT;
    __atomic_store_n(&shot_aux.detached, 1, __ATOMIC_RELEASE);

    while (row < f->height) {
        unsigned end = fo_min(row + FO_STRIP_ROWS, f->height);
        fo_lut_band(p, row, end);
        row = end;
        shot_turn(pace, watch, S1_SHOT_LUT, row, f->height);
    }
    if (watch) {
        watch->d.worker_posts = shot_aux.posts;
        watch->d.worker_withdrawn = shot_aux.withdrawn;
        watch->d.worker_rows = shot_aux.rows;
        watch->d.worker_flags = flags | __atomic_load_n(&shot_aux.flags, __ATOMIC_RELAXED) |
                                (detached_late ? AX_LATE : 0);
        watch->d.worker_delay_calls = __atomic_load_n(&shot_aux.wait_calls, __ATOMIC_RELAXED);
        watch->d.worker_delay_ticks = __atomic_load_n(&shot_aux.wait_ticks, __ATOMIC_RELAXED);
    }
    return 1;
}
