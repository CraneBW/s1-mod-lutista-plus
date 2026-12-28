#include "cache_feedback.h"

/* Explicit Rescan only. One cooperative configuration slice per scheduler
 * turn. This does not take the photo editor or borrow live/raw grids, SMP
 * stacks, an AVIO slot or Film's resident look. An interrupted scan never
 * publishes its scratch catalogue. The deployed ABI has no atomic rename:
 * stage the COMPLETE file in RAM, then publish only to a verified miss. */
enum WarmStage {
    W_MAN_A,
    W_MAN_B,
    W_DIR_A,
    W_DIR_B,
    W_META,
    W_NEXT,
    W_ENTRY
};
typedef struct {
    uint16_t beef[S1L_BEEF9_WORDS];
    uint32_t nodes[S1L_YCBCR17_NODES];
} WarmImage;
typedef struct {
    WarmImage image;
    S1LutCatalogEntry entries[LUT_MAX_CATALOG];
    ScanCtx catalog;
    S1LutTask task;
    const S1LutCodecV1 *codec;
    CatalogState previous;
    unsigned stage, index, kept, start, total, drive;
    unsigned warmed, skipped, failed, feedback_ms;
} WarmJob;

static WarmJob *s_warm;
static S1SchedId warm_timer = S1_SCHED_INVALID_ID;
static volatile unsigned warm_cancel;
enum { W_IDLE, W_RUNNING, W_STOPPED };
static unsigned warm_turn;
static unsigned warm_keys, warm_deinit;
static unsigned warm_token;
static const S1CacheV1 *warm_service;

static int warming(void)
{
    return warm_timer != S1_SCHED_INVALID_ID;
}

static int warm_busy(void)
{
    return lut_stop_reason(s_api, s_api->boot_env->drive_idx) || s_batch_busy || s_reconfig_busy || s_defer_apply || lut_playback_blocked() ||
           warm_service->busy() || s_api->key_is_phys_held(S1_KEY_ID_SHUTTER_HALF) ||
           s_api->key_is_phys_held(S1_KEY_ID_SHUTTER_FULL);
}

static void warm_note(WarmJob *w, int done)
{
    if (!s_api->ui_show_toast) return;
    Text b = {s_batch_msg, sizeof s_batch_msg};
    if (done) {
        cache_summary(&b, w->warmed, w->skipped, w->failed, warm_cancel);
    } else {
        unsigned now = lut_bake_now_ms();
        if (now - w->feedback_ms < 300) return;
        w->feedback_ms = now;
        add(&b, "校验 LUT ");
        number(&b, w->index + 1);
        add(&b, "/");
        number(&b, w->total);
        add(&b, "  BACK 取消|Check LUT ");
        number(&b, w->index + 1);
        add(&b, "/");
        number(&b, w->total);
        add(&b, "  BACK to cancel");
    }
    s_api->ui_show_toast(s_batch_msg,
                         S1_UI_TOAST_FLAG_LOWER |
                             (done && !w->failed && !warm_cancel ? S1_UI_TOAST_OK : S1_UI_TOAST_INFO));
}

static void warm_clear(WarmJob *w)
{
    int same = catalog_current(w->catalog.mount);
    const S1LutCatalogEntry *e = w->task.entry;
    if (w->task.partial && same && e) {
        /* The scratch catalogue may be discarded. Also retire the old
         * binding so a failed commit cannot hit via RAM on a later edit. */
        int idx = find_catalog_by_fname(e->fname);
        if (idx > 0 && s_mem->catalog[idx-1].drv == e->drv) {
            s_mem->catalog[idx-1].needs_rebuild = 1;
            if (lut_str_ieq(s_loaded_l1, e->fname)) s_loaded_l1[0] = 0;
            if (lut_str_ieq(s_loaded_l2, e->fname)) s_loaded_l2[0] = 0;
        }
        if (lut_stop_reason(s_api, e->drv)) same = 0;
    }
    w->codec->release(s_api, &w->task, same);
}

static void warm_finish(int shutdown)
{
    if (!warming()) return;
    S1SchedId id = warm_timer;
    warm_timer = S1_SCHED_INVALID_ID;
    s_api->sched_del_timer(id);
    if (s_warm) {
        warm_clear(s_warm);
        if (!catalog_current(s_cat_mount)) catalog_forget();
        else if (s_cat_state == CAT_SCANNING) s_cat_state = s_warm->previous;
        if (!shutdown) warm_note(s_warm, 1);
        s_api->heap_free(s_warm);
        s_warm = 0;
    }
    s1_imaging(s_api)->media_release();
}

/* One source chunk, CRC chunk, Cr plane, or output chunk. +1 = warmed,
 * +2 = validated skip, -1 = failure. No synchronous fallback. */
static int warm_slice(WarmJob *w, uint8_t *io, unsigned cap)
{
    ScanCtx *c = &w->catalog;
    switch (w->stage) {
    case W_MAN_A:
    case W_MAN_B:
        c->drv = w->stage - W_MAN_A;
        lut_scan_manifest(c);
        w->start = c->count;
        ++w->stage;
        return 0;
    case W_DIR_A:
    case W_DIR_B:
        c->drv = w->stage - W_DIR_A;
        if (c->drv)
            c->result[1] = s_api->fs_dir_list("B:\\LUT", on_dir_entry, c);
        else
            c->result[0] = s_api->fs_dir_list("A:\\LUT", on_dir_entry, c);
        if (c->result[c->drv] == -2) {
            s_cat_state = CAT_BUSY;
            ++w->failed;
            warm_finish(0);
            return 0;
        }
        if (++w->stage == W_META) sort_catalog_range_alpha(c, w->start, c->count);
        return 0;
    case W_META:
        if (w->index < c->count) {
            S1LutCatalogEntry *e = c->items + w->index++;
            if (lut_probe_entry_meta(s_api, e, io))
                c->items[w->kept++] = *e;
            else {
                c->incomplete = 1;
                ++w->failed;
            }
            return 0;
        }
        c->count = w->kept;
        w->index = 0;
        w->total = c->count;
        w->stage = W_NEXT;
        return 0;
    case W_NEXT:
        if (w->index == w->total) {
            lut_publish_catalog(c);
            if (!w->failed && (c->incomplete || (c->result[0] < 0 && c->result[1] < 0)))
                ++w->failed;
            sync_edit_and_float_mirrors();
            sync_ui_visibility();
            /* Only the explicit, completed scan sends this event. F1
             * never borrows the photo edit or changes a resident writer.
             * Release the media before slot 7 posts its first turn. */
            unsigned drive = w->drive, built = w->warmed, hits = w->skipped, failed = w->failed;
            warm_finish(0);
            const S1OpticalV1 *o = s1_sdk_optical(s_api);
            if (!warm_cancel && o && o->rescan) o->rescan(drive, built, hits, failed);
            return 0;
        }
        warm_note(w, 0);
        {
            S1LutCatalogEntry *e = c->items + w->index;
            if (e->fmt != S1_LUT_FMT_S1L) {
                char key[16], other_key[16];
                lut_make_cache_name(e->fname, e->fmt, key);
                for (unsigned i = 0; i < c->count; ++i) {
                    const S1LutCatalogEntry *other = c->items + i;
                    if (i == w->index || other->drv != e->drv || other->fmt != e->fmt) continue;
                    lut_make_cache_name(other->fname, other->fmt, other_key);
                    if (lut_str_ieq(key, other_key)) return -1;
                }
            }
            lut_reset_task(&w->task, LUT_WARM, e, w->image.beef, w->image.nodes);
            w->stage = W_ENTRY;
            return 0;
        }
    case W_ENTRY:
        return w->codec->step(s_api, &w->task, io, cap);
    }
    return -1;
}

static void warm_advance(void *ctx)
{
    if (!warming() || (uintptr_t)ctx != warm_token) return; /* stale timer snapshot */
    WarmJob *w = s_warm;
    if (warm_cancel || warm_busy() || !catalog_current(w->catalog.mount) ||
        (w->stage == W_ENTRY && lut_stop_reason(s_api, w->task.entry->drv))) {
        warm_cancel = 1;
        warm_finish(0);
        return;
    }
    uint32_t cap = 0;
    uint8_t *io = get_dfs_io_buf(&cap);
    if (!io || cap < S1_LUT_BATCH_IO) {
        ++w->failed;
        warm_finish(0);
        return;
    }
    int rc = warm_slice(w, io, cap);
    if (!rc) return;
    warm_clear(w);
    w->entries[w->index].needs_rebuild = rc < 0;
    if (rc == 1)
        ++w->warmed;
    else if (rc == 2)
        ++w->skipped;
    else {
        ++w->failed;
        /* A write refusal or short output may be the card-full guard.
         * Do not continue asking for more space on other files. */
        if (rc == LUT_ERR_CACHE_WR) {
            warm_finish(0);
            if (s_api->ui_show_toast)
                s_api->ui_show_toast("缓存写入失败，请重建|Cache write failed. Rebuild", S1_UI_TOAST_WARN);
            return;
        }
    }
    ++w->index;
    w->stage = W_NEXT;
}

/* Deinit must not release a live stream underneath an in-flight turn.
 * No waiting for the UI from the power notification. */
static int warm_claim(void)
{
    unsigned idle = W_IDLE;
    return __atomic_compare_exchange_n(&warm_turn, &idle, W_RUNNING, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void warm_done(void)
{
    unsigned running = W_RUNNING;
    if (!__atomic_compare_exchange_n(&warm_turn, &running, W_IDLE, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        warm_finish(1); /* deinit requested during this turn */
}

static void warm_tick(void *ctx)
{
    if (!warm_claim()) return;
    warm_advance(ctx);
    warm_done();
}

static void warm_shutdown(void)
{
    warm_cancel = 1;
    if (__atomic_exchange_n(&warm_turn, W_STOPPED, __ATOMIC_ACQ_REL) == W_IDLE) warm_finish(1);
}

static int warm_start(void)
{
    const S1SdkApi *a = s_api;
    if (!a || !lut_codec(a) || !warm_keys || !warm_deinit || warming() || !(warm_service = s1_sdk_cache(a)) || !a->boot_env ||
        a->boot_env->drive_idx > 1 || !a->sched_add_timer || !a->sched_del_timer || !a->key_is_phys_held ||
        !s1_imaging(a)->media_try || !s1_imaging(a)->media_release || !a->heap_alloc || !a->heap_free || !a->fs_dir_list ||
        !a->fs_file_exists || !a->fs_mkdir || !a->fs_unlink || !a->vfs_open64 || !a->vfs_read64 ||
        !a->vfs_write64 || !a->vfs_close64 || !a->vfs_size64 || warm_busy() ||
        !s1_imaging(a)->media_try())
        return -1;
    S1HeapStats stats = {0};
    if (ensure_heap_mem() && a->heap_get_stats) a->heap_get_stats(&stats);
    WarmJob *w = stats.free_bytes >= sizeof *w + 65536 && stats.largest_free >= sizeof *w
                     ? a->heap_alloc(sizeof *w, 64)
                     : 0;
    if (w) {
        *w = (WarmJob){.drive = a->boot_env->drive_idx};
        w->codec = lut_codec(a);
        w->feedback_ms = lut_bake_now_ms();
        w->previous = s_cat_state;
        w->catalog.mount = catalog_mount();
        w->catalog.items = w->entries;
        w->catalog.deferred = 1;
        w->catalog.manifest = (uint8_t *)&w->image;
        s_warm = w;
        warm_cancel = 0;
        warm_timer = a->sched_add_timer(0, warm_tick, (void *)(uintptr_t)++warm_token);
        if (warming()) {
            s_cat_state = CAT_SCANNING;
            if (a->ui_show_toast)
                a->ui_show_toast("正在扫描 LUT，按 BACK 取消|Scanning LUTs  BACK to cancel",
                                 S1_UI_TOAST_FLAG_LOWER | S1_UI_TOAST_INFO);
            return 0;
        }
        a->heap_free(w);
        s_warm = 0;
    }
    s1_imaging(a)->media_release();
    if (a->ui_show_toast) a->ui_show_toast("缓存任务忙，请重试|Cache task unavailable", S1_UI_TOAST_WARN);
    return -1;
}

static int act_rescan_luts(void *ctx)
{
    (void)ctx;
    if (!warm_claim()) return -1;
    int result = warm_start();
    warm_done();
    return result;
}
