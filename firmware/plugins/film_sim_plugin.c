/* Slot 7: external Film Sim configuration, daily Classic writer and
 * cooperative Optical Lab. No filesystem or heap calls in film_process. */
#define S1_PHOTO_PERF_TIME_ONLY
#include "photo_perf.h"
#undef S1_PHOTO_PERF_TIME_ONLY
#include "../../features/film_optical/film_develop_ui.h"

static const S1SdkApi *api;
static const S1DiagV1 *diag;
static S1PhotoHandle handle = S1_PHOTO_INVALID_HANDLE;
static void shutter_key(const S1KeyEventInfo *ev);
static int film_work_stop(void);
static unsigned film_window(void);
#define F2_LOCAL_STOP film_work_stop
#define F2_LOCAL_KEY shutter_key
#include "f2_task.h"
#undef F2_LOCAL_KEY
#undef F2_LOCAL_STOP
#include "film_sd.h"
#include "cache_feedback.h"

typedef struct {
    FoLook look;
    int32_t enabled, grain, coarse, halo, bloom, threshold, fine;
} Settings;
static Settings requested, applied;
static int32_t show_badge, warm_depth;
static Perf perf;
static FoPack pack;
static FoOptions lab;
static unsigned lab_edit;
static int lab_try(void) { return !__atomic_exchange_n(&lab_edit, 1, __ATOMIC_ACQUIRE); }
static void lab_unlock(void) { __atomic_store_n(&lab_edit, 0, __ATOMIC_RELEASE); }
static unsigned pack_drive, pack_generation, count, color_hit;
static char names[FO_PACK_MAX][FO_NAME_BYTES];
static struct {
    const char *cache, *status;
    uint32_t resident, saved_fine;
    char saved_name[13];
    uint8_t restore_kv, mounted;
} catalog = {.cache = "OFF", .status = "OFF", .resident = UINT32_MAX, .saved_fine = UINT32_MAX};
/* The offline release replay reads the publication marker from the ELF. */
static const char *published_state;
static const char saved17[] = "Saved 17³";
static uint32_t *table; /* pack lifetime, no dormant in-slot grid */
static void shutter_release(void);
static int shutter_reset(void);
static void optical_changed(void);
static void optical_tick(void);
static unsigned dirty, delay, skipped_halo, deferred_change;
static unsigned custom_progress; /* nonzero only while a manual cache action has visible work */
static unsigned lab_result; /* last completed Lab grid, not the menu selection */
enum { LAB_HIT = 128, LAB_REDUCED = 256, LAB_BUILT = 512, LAB_RESIDENT = 1024 };
static void visibility(void);
static void update_lab(void);
static void default_silver(int32_t daily_grain);
static int load_pack(Operation kind, unsigned built, unsigned hits, unsigned failed);
static void toast(const char *msg, unsigned kind)
{
    if (sd.turn != F2_SHUTDOWN && api->ui_show_toast) api->ui_show_toast(msg, kind);
}

static uint16_t picker_count(void *ctx)
{
    (void)ctx;
    return f2_present(pack_drive, pack_generation) ? __atomic_load_n(&count, __ATOMIC_ACQUIRE) : 0;
}

static void picker_label(uint16_t i, char *buf, uint32_t cap, void *ctx)
{
    Text b = {buf, cap};
    add(&b, i < picker_count(ctx) ? names[i] : "OFF");
}

/* Mixed radix fits 32 records; identity of the mounted pack is handled
 * separately. Expanding Lab and changing grain do not change these nodes. */
static uint32_t key(const FoLook *l)
{
    uint32_t k = (unsigned)l->preset * 101 + l->strength;
    k = k * 9 + (l->ev10 + 20) / 5;
    k = k * 7 + l->contrast + 3;
    k = k * 7 + l->saturation + 3;
    k = k * 7 + l->warmth + 3;
    k = k * 7 + l->tint + 3;
    return (k * 3 + l->roll) * 4 + l->lift;
}

/* The filename is just an index. Bind the complete control key AND
 * external color fingerprint in the existing S1L1 title (verified on read). */
static void cache_id(char name[13], char title[20])
{
    static const char hex[] = "0123456789ABCDEF";
    uint32_t k = key(&requested.look);
    uint32_t crc = fo_pack_film(&pack, requested.look.preset)->color_crc;
    uint32_t file = k ^ crc;
    for (int i = 7; i >= 0; --i) {
        title[i + 2] = hex[k & 15];
        k >>= 4;
        title[i + 10] = hex[crc & 15];
        crc >>= 4;
        name[i] = i == 3 ? 'F' : hex[file & 15];
        if (i != 3) file >>= 4;
    }
    title[0] = 'F';
    title[1] = '2';
    title[18] = 0;
    name[8] = '.';
    name[9] = 'S';
    name[10] = '1';
    name[11] = 'L';
    name[12] = 0;
}

static int fast_file(int save)
{
    if (f2_stop(0) || s1_imaging(api)->photo_begin_edit(handle)) return -1;
    const S1PhotoFast *f = s1_imaging(api)->photo_fast();
    char name[13], title[20];
    cache_id(name, title);
    int rc = !f || !f->file || f->file(name, title, table, save);
    if (applied.enabled && api->photo_set_active(handle, 1)) rc = -1;
    s1_imaging(api)->photo_end_edit(handle);
    if (!rc && save)
        for (unsigned i = 0; i < sizeof name; ++i) catalog.saved_name[i] = name[i];
    if (!rc && !save)
        for (unsigned i = 0; i < FO_NODE_COUNT(17); ++i)
            if (table[i] >> 24) return -1;
    return rc;
}

/* No mutable spatial state shared between main and tiny. The two rings
 * are acquired at publication, never in the photo or display callbacks. */
typedef struct {
    FoClassicHalo plan[2];
    FoClassicDiffusion settings;
    unsigned main_bytes, tiny_bytes;
    uint8_t data[];
} Rings;
static Rings *rings;

static void free_rings(void)
{
    if (rings) api->heap_free(rings);
    rings = 0;
}

static int set_diffusion(void)
{
    FoRadius r = (FoRadius)requested.halo;
    if (!r && requested.bloom) r = FO_MEDIUM;
    unsigned main = fo_classic_halo_bytes(8192, r, 1);
    unsigned tiny = fo_classic_halo_bytes(1024, r, 1);
    if (!main) free_rings();
    else if (!rings || rings->main_bytes < main) {
        Rings *next = reserve(0, sizeof *rings + main + tiny, FO_LINE);
        if (!next) return -1;
        free_rings();
        rings = next;
        rings->main_bytes = main;
        rings->tiny_bytes = tiny;
    }
    __atomic_store_n(&skipped_halo, 0, __ATOMIC_RELAXED);
    if (!rings) return 0;
    rings->settings = fo_classic_diffusion_preset(&pack, r);
    if (!requested.halo || (fo_pack_film(&pack, requested.look.preset)->flags & FO_FILM_MONO))
        rings->settings.halation = 0;
    rings->settings.bloom = requested.bloom;
    rings->settings.threshold = requested.threshold;
    return 0;
}

static int film_off(void)
{
    if (sd.active && (op == PREPARE || op == LOAD_SELECT))
        __atomic_store_n(&sd.cancelled, 1, __ATOMIC_RELEASE);
    if (applied.enabled) {
        api->photo_set_active(handle, 0);
        const S1PhotoFast *f = s1_imaging(api)->photo_fast();
        if (f) f->publish(0);
    }
    free_rings();
    shutter_release();
    published_state = 0;
    __atomic_store_n(&skipped_halo, 0, __ATOMIC_RELAXED);
    requested.enabled = applied.enabled = 0;
    default_silver(applied.grain);
    optical_changed();
    return 0;
}

static __attribute__((noinline)) void accept_selection(void)
{
    /* Don't discard an explicit Lab value for a rejected Classic edit. */
    if (requested.grain != applied.grain) default_silver(requested.grain);
    applied = requested;
}

/* The provider copies the verified grid under the editor reservation.
 * The transient load buffer is never borrowed by either photo lane. */
static int publish(int color, FilmWork *source)
{
    if (edit(api, handle, requested.enabled && !applied.enabled)) return -1;
    const S1PhotoFast *f = s1_imaging(api)->photo_fast();
    int fail = 0;
    if (requested.enabled && set_diffusion()) {
        if (applied.enabled) api->photo_set_active(handle, 1);
        s1_imaging(api)->photo_end_edit(handle);
        toast("日常扩散未更改：内存不足|Diffusion unchanged: low memory", S1_UI_TOAST_WARN);
        return -1;
    }
    if (!requested.enabled)
        film_off();
    else if (!f)
        fail = 1;
    else if (color) {
        color_hit = catalog.resident == UINT32_MAX ? 1 : 2;
        int fine = source && f->file && f->file(0, 0, 0, 0) == S1_PHOTO_FAST_GRID_TAG &&
                   f->publish_grid && !f->publish_grid(source->grid, 33);
        if (source) discard_cache(source);
        if (fine)
            published_state = "33³";
        else {
            fail = f->publish(table);
            published_state = requested.fine ? "17³ (回退)|17³ (fallback)" : catalog.cache;
        }
    }
    accept_selection();
    optical_changed();
    api->photo_bump_cfg_gen();
    if (fail || api->photo_set_active(handle, requested.enabled)) {
        film_off();
        fail = 1;
    }
    s1_imaging(api)->photo_end_edit(handle);
    return fail ? -1 : 0;
}

static __attribute__((noinline)) void restore_selection(void)
{
    requested = applied;
}

static void revert_selection(void)
{
    restore_selection();
    if (lab.look.preset != requested.look.preset && picker_count(0) && lab_try()) {
        (void)fo_options_select(&lab, &pack, requested.look.preset);
        default_silver(applied.grain);
        update_lab();
        optical_changed();
        lab_unlock();
    }
}

static int same_spatial(void)
{
    return requested.grain == applied.grain && requested.coarse == applied.coarse &&
           requested.halo == applied.halo && requested.bloom == applied.bloom &&
           requested.threshold == applied.threshold;
}

static int same_color(uint32_t k)
{
    return applied.enabled && k == key(&applied.look) && requested.fine == applied.fine;
}

static void change(int32_t value)
{
    (void)value;
    if (requested.enabled && applied.enabled && !requested.look.strength)
        requested.enabled = 0;
    if (sd.active && (op == SH_AUTO || op == SH_STORE)) {
        deferred_change = 1;
        optical_changed();
        return;
    }
    if (sd.active && op != PREPARE && op != LOAD_SELECT && (requested.enabled || !applied.enabled))
        goto busy;
    if (!requested.enabled) {
        if (sd.active && (op == PREPARE || op == LOAD_SELECT))
            __atomic_store_n(&sd.cancelled, 1, __ATOMIC_RELEASE);
        if (applied.enabled && publish(0, 0)) goto busy;
        accept_selection();
        return;
    }
    if (sd.active && op == LOAD_SELECT) return;
    const unsigned available = picker_count(0);
    const int group = group_api(api);
    if (!available || !group) {
        /* First explicit quick-bar selection is also a configuration
         * event. Do not probe a card merely on opening the float. */
        if (requested.enabled && !applied.enabled && group && !load_pack(LOAD_SELECT, 0, 0, 0))
            return;
        revert_selection();
        toast(fo_pack_message(FO_PACK_MISSING), S1_UI_TOAST_WARN);
        return;
    }
    if (!fo_look_valid(&requested.look) || (unsigned)requested.grain > 3 ||
        (unsigned)requested.coarse > 1 || (unsigned)requested.enabled > 1)
        goto busy;
    if (!requested.look.strength) requested.look.strength = 100;
    if (sd.active) {
        if (op != PREPARE || sd.cancelled) goto busy;
        dirty = 1;
        delay = 3;
        return;
    }
    uint32_t k = key(&requested.look);
    if (same_color(k)) {
        if (same_spatial()) return;
        if (publish(0, 0)) goto busy;
        return;
    }
    /* A precision-only downgrade needs no media or scratch lease. */
    if (applied.enabled && !requested.fine && catalog.resident == k) {
        if (publish(1, 0)) goto busy;
        return;
    }
    if (!start_work(PREPARE)) {
        if (requested.fine && catalog.resident == k && sd.turn == F2_IDLE && sd.gate &&
            !f2_stop(0) && !publish(1, 0)) return;
        goto busy;
    }
    dirty = 0;
    delay = applied.enabled && k != key(&applied.look) ? 3 : 0;
    if (!f2_post()) return;
busy:
    revert_selection();
    photo_busy(api);
}

static void select_stock(int32_t index)
{
    if ((unsigned)index >= picker_count(0) || (sd.active && op != PREPARE && op != SH_AUTO && op != SH_STORE)) {
        revert_selection();
        return;
    }
    if (index != lab.look.preset) {
        if (!lab_try()) {
            restore_selection();
            photo_busy(api);
            return;
        }
        int fail = fo_look_default(&requested.look, &pack, index, 0) || fo_options_select(&lab, &pack, index);
        if (!fail) {
            default_silver(applied.grain);
            update_lab();
            optical_changed();
        }
        lab_unlock();
        if (fail) return;
    }
    change(index);
}

static int generate(void *ctx)
{
    (void)ctx;
    if (!picker_count(0) || !fo_look_valid(&requested.look) || !group_api(api) ||
        !start_work(requested.fine ? SAVE_FINE : SAVE_FAST))
        return -1;
    dirty = delay = 0;
    return f2_post();
}

/* Legacy replays only exercise the step bound. The dedicated timing
 * replay maps the RTOS clock and exercises the same elapsed-time load
 * as the target (which never uses a test clock override). */
static unsigned slice_ms(void)
{
#if defined(S1_HOST_TEST) && !defined(S1_FILM_TEST_MMIO_CLOCK)
    return 0;
#else
    return now_ms();
#endif
}

static int slice_left(unsigned i, unsigned start)
{
    return i < 8 && slice_ms() - start < 4;
}

static __attribute__((noinline)) int load_daily17(uint32_t k)
{
    if (fast_file(0)) return 0;
    catalog.resident = k;
    catalog.cache = ".S1L 17³";
    return 1;
}

static __attribute__((noinline)) int begin_daily33(FilmWork *w, FoCacheMode mode)
{
    if (fo_cache_begin(&w->cache, mode, &w->io, &requested.look, 33, w->grid,
                       FO_LUT_BYTES(33)) != FO_OK) return F2_ERROR;
    w->stage = 1;
    return F2_AGAIN;
}

static int save_fine_step(FilmWork *w)
{
    if (!w->stage) {
        w->grid = reserve(0, FO_LUT_BYTES(33), FO_LINE);
        return w->grid ? begin_daily33(w, FO_ENSURE_ONE) : F2_ERROR;
    }
    unsigned start = slice_ms(), i = 0;
    FoResult rc;
    do { rc = fo_cache_step(&w->cache); } while (rc == FO_MORE && slice_left(++i, start));
    if (rc == FO_MORE) return F2_AGAIN;
    if (rc != FO_OK || f2_stop(0)) return rc == FO_CANCELLED || rc == FO_OK ? F2_STOP : F2_ERROR;
    catalog.saved_fine = key(&requested.look);
    if (!applied.enabled) return F2_DONE;
    /* The codec either validated the existing file or closed, reopened
     * and compared every node. Publish through the normal edit gate. */
    if (publish(1, w)) {
        revert_selection();
        return F2_ERROR;
    }
    return F2_DONE;
}

/* Fast retains S1L1 priority and RAM-only slider edits. Fine tries the
 * exact Classic S1L3 first; it never builds or saves a 33^3 table. */
static int prepare_step(FilmWork *w)
{
    FoResult rc;
    int fine = op == PREPARE && requested.fine;
    FilmWork *source = 0;
    if (dirty) {
        discard_cache(w);
        w->stage = dirty = 0;
        w->cache.result = FO_OK;
    }
    if (delay) {
        --delay;
        return F2_AGAIN;
    }
    if (!picker_count(0) || !fo_look_valid(&requested.look)) return F2_STOP;
    uint32_t k = key(&requested.look);
    if (!w->stage) {
        if (op == PREPARE && same_color(k))
            return same_spatial() || !publish(0, 0) ? F2_DONE : F2_ERROR;
        if (catalog.resident == k && (op == SAVE_FAST || (!fine && applied.enabled))) goto ready;
        if (!fine) catalog.resident = UINT32_MAX;
        if (fine || !applied.enabled || applied.look.preset != requested.look.preset) {
            if (!fine && op != SAVE_FAST && load_daily17(k)) goto ready;
            if (f2_stop(0)) return F2_STOP;
            w->grid = reserve(0, FO_LUT_BYTES(33), FO_LINE);
            if (!w->grid) w->cache.result = FO_NOMEM;
        }
        if (w->grid) return begin_daily33(w, FO_LOAD_ONLY);
        w->stage = 2;
    }
    if (w->stage == 1) {
        unsigned start = slice_ms(), i = 0;
        rc = w->cache.result;
        while (w->cache.stage) {
            rc = fo_cache_step(&w->cache);
            /* The codec retains a terminal result, too. A slow final
             * read must yield before extraction, fallback or publication. */
            if (!slice_left(++i, start)) return F2_AGAIN;
        }
        if (rc == FO_OK) {
            /* Preserve a verified Fast baseline (including its source)
             * across precision-only round trips. */
            if (catalog.resident != k) {
                if (fo_extract17(w->grid, 33, table)) return F2_ERROR;
                catalog.cache = "33³ → 17³";
                catalog.resident = k;
            }
            if (fine) source = w;
            goto ready;
        }
        if (rc != FO_MISS && rc != FO_BAD_CACHE && rc != FO_IO_ERROR)
            return rc == FO_CANCELLED ? F2_STOP : F2_ERROR;
        w->stage = 2;
    }
    if (w->stage == 2) {
        if (fine) {
            if (catalog.resident == k) goto ready;
            catalog.resident = UINT32_MAX;
            if (load_daily17(k)) goto ready;
        }
        if (fo_baker_init(&w->cache.baker, &requested.look, 17, table, FO_LUT_BYTES(17))) return F2_ERROR;
        w->stage = 3;
    }
    unsigned start = slice_ms(), i = 0;
    do {
        if (f2_stop(0)) return F2_STOP;
        rc = fo_baker_step(&w->cache.baker);
    } while (rc == FO_MORE && slice_left(++i, start));
    if (rc == FO_MORE) return F2_AGAIN;
    if (rc != FO_OK) return F2_ERROR;
    if (w->cache.result == FO_NOMEM) catalog.cache = "RAM 17³ MEM";
    else if (!w->grid) catalog.cache = "RAM 17³";
    else if (w->cache.result == FO_IO_ERROR) catalog.cache = "RAM 17³ I/O";
    else catalog.cache = w->cache.result == FO_MISS ? "RAM 17³ 未命中" : "RAM 17³ INVALID";
ready:
    if (f2_stop(0)) return F2_STOP;
    if (!source) discard_cache(w);
    if (op == SAVE_FAST) {
        if (fast_file(1)) return F2_ERROR;
        catalog.cache = saved17;
    } else if (publish(1, source))
        return F2_ERROR;
    catalog.resident = k;
    return F2_DONE;
}

/* Replace only after validating an inactive image. Readers of the old
 * pack (including both spatial lanes) retire under the photo editor. */
static int replace_pack(FoPack *next)
{
    if (next && picker_count(0) && pack.image &&
        pack.image->header.payload_crc == next->image->header.payload_crc) {
        fo_pack_close(next);
        return 1;
    }
    if (applied.enabled) {
        if (s1_imaging(api)->photo_begin_edit(handle)) {
            catalog.status = "Photo busy";
            toast(catalog.status, S1_UI_TOAST_WARN);
            return 0;
        }
        film_off();
        api->photo_bump_cfg_gen();
        s1_imaging(api)->photo_end_edit(handle);
    }
    __atomic_store_n(&count, 0, __ATOMIC_RELEASE);
    fo_pack_close(&pack);
    catalog.resident = UINT32_MAX;
    catalog.saved_fine = UINT32_MAX;
    catalog.cache = "OFF";
    lab_result = 0;
    if (!next && table) {
        api->heap_free(table);
        table = 0;
    }
    if (next) {
        if (!table) table = reserve(0, FO_LUT_BYTES(17), FO_LINE);
        if (!table) {
            catalog.status = "内存不足|Low memory";
            visibility();
            return 0;
        }
        pack = *next;
        *next = (FoPack){0};
        pack_drive = sd.drive;
        pack_generation = sd.generation;
        unsigned n = fo_pack_count(&pack);
        for (unsigned i = 0; i < n; ++i) {
            const char *name = fo_stock_name(&pack, i);
            for (unsigned j = 0; j < FO_NAME_BYTES; ++j) names[i][j] = name[j];
        }
        unsigned idx =
            !catalog.mounted && (unsigned)requested.look.preset < n ? (unsigned)requested.look.preset : 0;
        const int restore = !catalog.mounted && catalog.restore_kv && requested.look.preset == (int32_t)idx;
        fo_options_default(&lab, &pack);
        fo_options_select(&lab, &pack, idx);
        if (restore) {
            requested.look.pack = &pack;
            requested.look.kelvin = lab.look.kelvin;
            requested.look.shutter_us = lab.look.shutter_us;
            requested.look.dir = lab.look.dir;
        }
        if (!restore || !fo_look_valid(&requested.look)) requested.look = lab.look;
        catalog.mounted = 1;
        requested.enabled = requested.halo = requested.bloom = 0;
        requested.threshold = lab.diffusion.threshold;
        default_silver(requested.grain);
        accept_selection();
        update_lab();
        __atomic_store_n(&count, n, __ATOMIC_RELEASE);
    } else {
        fo_options_default(&lab, 0);
        default_silver(0);
    }
    visibility();
    return 1;
}

static int load_pack(Operation kind, unsigned built, unsigned hits, unsigned failed)
{
    if (!start_work(kind)) return -1;
    work->built = built;
    work->hits = hits;
    work->failed = failed;
    work->depth = (unsigned)warm_depth <= 2 ? (unsigned)warm_depth : 0;
    if (fo_pack_begin(&work->load, &work->candidate, &work->services) != FO_OK) {
        f2_finish(F2_ERROR);
        f2_leave();
        return -1;
    }
    catalog.status = "Reading STOCKS.F2P";
    return f2_post();
}

static int refresh(void *ctx)
{
    (void)ctx;
    return load_pack(LOAD_PACK, 0, 0, 0);
}

static void page_event(unsigned source, unsigned drive, unsigned built, unsigned hits, unsigned failed)
{
    if (source == S1_F2_FILM_TICK) { optical_tick(); return; }
    if (source != S1_F2_OPEN && source != S1_F2_RESCAN) return;
    /* A host without a mount generation still needs the explicit
     * menu-entry recheck (including same-drive replacement). */
    if (source == S1_F2_OPEN && sd.port && sd.port->generation && picker_count(0)) return;
    if (source == S1_F2_RESCAN && (!api->boot_env || api->boot_env->drive_idx != drive)) return;
    if (load_pack(source == S1_F2_OPEN ? LOAD_PACK : RESCAN, built, hits, failed) && !sd.active) {
        catalog.status = "SD busy";
        visibility();
    }
}

/* Compose into a private copy; even a rejected/cancelled job must not
 * change the Classic recipe, the Lab controls or the next lane count. */
static void lab_recipe(FoLook *out)
{
    *out = requested.look;
    out->spectral = 1;
    out->kelvin = lab.look.kelvin;
    out->shutter_us = lab.look.shutter_us;
    out->dir = lab.look.dir;
}

#include "film_shutter.h"

static __attribute__((noinline)) FoResult begin_lab(FilmWork *w)
{
    FoOptions recipe = lab;
    lab_recipe(&recipe.look);
    recipe.lanes = 1;
    return fo_develop_begin(&w->job, &recipe, FO_DARKROOM_DEVELOP, &w->target, &w->services);
}

static int build_custom(void *ctx)
{
    (void)ctx;
    /* SH_AUTO/SH_STORE can retire before the queued Classic edit publishes. */
    if (deferred_change) return -1;
    if (!lab.enabled && requested.fine) return generate(0);
    if (!picker_count(0) || !start_work(CUSTOM)) return -1;
    work->shot_rev = __atomic_load_n(&shot_rev, __ATOMIC_ACQUIRE);
    return f2_post();
}

static int can_present(void)
{
    return sd.port && sd.port->bytes >= offsetof(S1OpticalV1, shutter_ui) && sd.port->presented && sd.port->overlay;
}

/* No drawing on the job stack. The scheduler returns to the stock display
 * owner after each publication. Wait for the matching swap, not a delay. */
static int panel(FilmWork *w, unsigned phase, unsigned edge, unsigned pct, unsigned preset)
{
    FoOverlay v;
    unsigned now = now_ms();
    if (w->modal == phase && now - w->last_ms < 100) return F2_AGAIN;
    if (!w->modal) w->start_ms = now;
    if (w->leased)
        fo_ui_snapshot(&v, &w->job, now - w->start_ms);
    else {
        v = (FoOverlay){phase, 1, pct, edge, now - w->start_ms, 0, {0}};
        for (unsigned i = 0; i < FO_NAME_BYTES; ++i) v.stock_name[i] = names[preset][i];
    }
    if (!can_present() || sd.port->overlay(&v, sizeof v)) return F2_ERROR;
    w->last_ms = now;
    w->modal = phase;
    w->wait = 1;
    return F2_AGAIN;
}

/* Bound both work and time. Each elementary operation checks cancellation
 * before entering one VFS transfer, 256 nodes, strip or PSF step. */
static FoResult slice(FilmWork *w, int develop_job)
{
    unsigned start = slice_ms();
    for (unsigned i = 1;; ++i) {
        FoPhase phase = w->job.phase;
        FoResult rc = develop_job ? fo_develop_step(&w->job) : fo_warm_step(&w->warm);
        if (rc != FO_MORE || phase != w->job.phase || !slice_left(i, start)) return rc;
    }
}

/* Only the cache row omits the edge; the rescan toast prints it twice. */
static __attribute__((noinline)) void cache_progress(Text *b, unsigned progress, int edge, int building)
{
    if (edge >= 0) {
        number(b, edge);
        add(b, "³ ");
    }
    add(b, building ? "生成 " : "校验 ");
    number(b, progress);
    add(b, edge >= 0 ? "%  BACK 取消|" : "% · BACK 取消|");
    if (edge >= 0) {
        number(b, edge);
        add(b, "³ ");
    }
    add(b, building ? "Build " : "Check ");
    number(b, progress);
    add(b, edge >= 0 ? "%  BACK to cancel" : "% · BACK");
}

static int resume_photo(void)
{
    int active = api->photo_set_active(handle, applied.enabled);
    s1_imaging(api)->photo_end_edit(handle);
    return active;
}

static int warm_step(FilmWork *w)
{
    if (!w->warm.work) {
        FoLook look;
        unsigned edge = 33;
        if (op == CUSTOM) {
            if (lab.enabled) {
                lab_recipe(&look);
                edge = lab.edge;
                /* Explicit preheat shares a verified resident grid with
                 * auto preparation. Never claim an SD read for this hit.
                 * A rescan, an unsealed RAM bake or an altered recipe
                 * must still take the ordinary validating card path. */
                if (shutter.nodes && shutter_state() == SH_IDLE) {
                    if (s1_imaging(api)->photo_begin_edit(handle)) return F2_STOP;
                    w->job.options.look = look;
                    w->job.options.edge = edge;
                    int same = grid_matches(w);
                    int reuse = same && (shutter.grid_source == SC_BUILT || shutter.grid_source == SC_HIT);
                    if (!same && shutter_state() == SH_IDLE) shutter_drop_grid();
                    if (resume_photo() || f2_stop(0)) return F2_STOP;
                    if (reuse) {
                        lab_result = edge | LAB_RESIDENT;
                        ++w->hits;
                        return F2_DONE;
                    }
                }
            } else look = requested.look;
        } else {
            if (fo_look_default(&look, &pack, 0, w->batch != 0)) return F2_ERROR;
            if (w->batch == 2) edge = 65;
        }
        FoResult rc = fo_warm_begin(&w->warm, op == CUSTOM ? FO_BUILD_CUSTOM : FO_RESCAN_LUTS, &w->services,
                                    &look, edge);
        if (rc != FO_OK) return rc == FO_CANCELLED ? F2_STOP : F2_ERROR;
        w->last_pct = 101;
        w->last_ms = now_ms();
        return F2_AGAIN;
    }
    /* No frame is owned by a cache job. Neither a missing LCD swap nor a
     * slow viewfinder should hold the card. Keep the usual 8-step/4 ms
     * budget and the per-step media, shutdown and BACK checks. */
    FoResult rc = slice(w, 0);
    FoCache *t = &w->warm.task;
    if (rc == FO_MORE) {
        unsigned now = now_ms();
        if (t->progress != w->last_pct && now - w->last_ms >= 250) {
            w->last_ms = now;
            w->last_pct = t->progress;
            if (op == CUSTOM) {
                /* The cache page has room on its target row. A fast hit
                 * never paints over the menu, even with no swap service. */
                unsigned state = (t->baker.index && !t->verify ? 512 : 256) | t->progress;
                if (!__atomic_exchange_n(&custom_progress, state, __ATOMIC_RELEASE)) visibility();
                if (api->ui_invalidate) api->ui_invalidate();
                return F2_AGAIN;
            }
            char buf[96];
            Text b = {buf, sizeof buf};
            cache_progress(&b, t->progress, t->baker.edge, t->baker.index && !t->verify);
            toast(buf, S1_UI_TOAST_FLAG_LOWER | S1_UI_TOAST_INFO);
        }
        return F2_AGAIN;
    }
    w->built += t->built;
    w->hits += t->hits;
    if (rc != FO_OK) return rc == FO_CANCELLED ? F2_STOP : F2_ERROR;
    if (op == CUSTOM && t->baker.look.spectral)
        lab_result = t->baker.edge | (t->hits ? LAB_HIT : LAB_BUILT);
    if (op == RESCAN && w->batch < w->depth) {
        ++w->batch;
        return F2_AGAIN;
    }
    return F2_DONE;
}

static int darkroom_available(void)
{
    return can_present() && sd.port->acquire && sd.port->release && sd.port->stop_reason &&
           sd.port->generation;
}

static int develop(void *ctx)
{
    (void)ctx;
    if (!darkroom_available()) return shutter_start(0);
    if (deferred_change || !lab.enabled || !picker_count(0) || !start_work(DEVELOP)) return -1;
    return f2_post();
}

static int develop_step(FilmWork *w)
{
    FoResult rc;
    if (!w->modal) return panel(w, FO_WAIT_FRAME, lab.edge, 0, lab.look.preset);
    if (!w->leased) {
        if (sd.port->acquire(&w->target, sizeof w->target)) return F2_ERROR;
        w->leased = 1;
        rc = begin_lab(w);
        if (rc != FO_OK && rc != FO_FALLBACK_33 && rc != FO_FALLBACK_17)
            return rc == FO_CANCELLED ? F2_STOP : F2_ERROR;
    } else {
        rc = slice(w, 1);
        if (rc == FO_OK && !f2_stop(0)) return F2_DONE;
        if (rc != FO_MORE) return rc == FO_CANCELLED ? F2_STOP : F2_ERROR;
    }
    return panel(w, w->job.phase, 0, 0, 0);
}

static int f2_step(void)
{
    FilmWork *w = work;
    if (w->wait) {
        if (!sd.port->presented()) {
            if (++w->wait > 100) return F2_ERROR;
            if (!(w->wait % 8) && api->ui_invalidate) api->ui_invalidate();
            return F2_AGAIN;
        }
        w->wait = 0;
    }
    if (w->load.stage) {
        unsigned start = slice_ms(), i = 0;
        FoResult rc;
        do {
            rc = fo_pack_step(&w->load);
            /* Keep pack VFS turns separate; the record validation after
             * EOF has no media wait and can use the remaining budget. */
        } while (rc == FO_MORE && w->load.storage && !w->load.opened && slice_left(++i, start));
        if (rc == FO_MORE) return F2_AGAIN;
        if (rc == FO_CANCELLED || f2_stop(0)) return F2_STOP;
        if (rc != FO_OK) {
            catalog.status = rc == FO_PACK_MISSING ? "STOCKS.F2P · Missing" : fo_pack_message(rc);
            if (!catalog.status) catalog.status = rc == FO_NOMEM ? "No memory" : "SD I/O error";
            replace_pack(0);
            return F2_ERROR;
        }
        if (!replace_pack(&w->candidate)) return F2_ERROR;
        if (!lab.enabled) w->depth = 0;
        catalog.status = "STOCKS.F2P";
        if (op == LOAD_SELECT) {
            requested.enabled = 1;
            if (!requested.look.strength) requested.look.strength = 100;
            dirty = delay = 0;
            op = PREPARE;
        }
        if (op == LOAD_PACK) return F2_DONE;
        return F2_AGAIN;
    }
    if (op == RESCAN || op == CUSTOM) return warm_step(w);
    if (op == SAVE_FINE) return save_fine_step(w);
    if (op == SHUTTER || op == SH_AUTO || op == SH_STORE) return shutter_prepare(w);
    if (op == DEVELOP) return develop_step(w);
    return prepare_step(w);
}

static void warm_result(FilmWork *w, int result)
{
    if (op == CUSTOM) {
        __atomic_store_n(&custom_progress, 0, __ATOMIC_RELEASE);
        if (lab.enabled && result == F2_STOP && sd.cancelled &&
            w->shot_rev == __atomic_load_n(&shot_rev, __ATOMIC_ACQUIRE)) {
            /* A pending auto turn must not restart the recipe that BACK
             * just cancelled. A new edit creates a fresh revision. */
            auto_done = w->shot_rev;
            store_rev = 0;
            auto_state = SC_STOP;
            return; /* show cancellation on the menu instead of covering a different row */
        }
        if (!result && !w->failed && lab.enabled) {
            if (auto_state == SC_STOP) {
                if (lab_result & LAB_RESIDENT) auto_state = shutter.grid_source;
                else {
                    auto_done = auto_retries = 0;
                    auto_after = now_ms();
                    auto_state = applied.enabled ? SC_PENDING : SC_OFF;
                }
            }
            if (w->hits) return; /* result is on the next row */
        }
    }
    char buf[96];
    Text b = {buf, sizeof buf};
    cache_summary(&b, w->built, w->hits, w->failed + (result == F2_ERROR), result == F2_STOP);
    toast(buf, S1_UI_TOAST_FLAG_LOWER | (result || w->failed ? S1_UI_TOAST_WARN : S1_UI_TOAST_OK));
}

static void f2_end(int result)
{
    FilmWork *w = work;
    if (!w) return;
    if (w->warm.work) {
        w->built += w->warm.task.built;
        w->hits += w->warm.task.hits;
    }
    drain(w);
    if (w->modal) sd.port->overlay(0, sizeof(FoOverlay));
    if (op == DEVELOP) {
        if (result == F2_DONE)
            lab_result = w->job.edge | (w->job.cache_hit ? LAB_HIT : 0) |
                         (w->job.edge != lab.edge ? LAB_REDUCED : 0);
        if (w->leased) sd.port->release(result == F2_DONE && w->job.phase == FO_ENCODE_DONE && !f2_stop(0));
    }
    if (pack.image && !f2_present(pack_drive, pack_generation)) replace_pack(0);
    if (op == SHUTTER || op == SH_AUTO || op == SH_STORE)
        shutter_finished(w, result); else if (w->wait > 100)
        toast("显示超时 · 已取消|Display timeout", S1_UI_TOAST_WARN);
    else if (op == RESCAN || op == CUSTOM)
        warm_result(w, result);
    else if (op == SAVE_FAST)
        toast(result ? "缓存失败|Cache error" : "胶片 .S1L 已校验|Film .S1L verified", result ? S1_UI_TOAST_WARN : S1_UI_TOAST_OK);
    else if (op == SAVE_FINE)
        toast(result == F2_STOP ? "33³ 预热已取消|33³ warm cancelled" :
              result ? "33³ 未发布，请检查缓存或拍摄状态|33³ not applied; check cache or camera state" :
              applied.enabled && requested.fine && published_state && published_state[0] == '3' ?
                  "33³ 缓存已校验并生效|33³ verified and active" : "33³ 缓存已校验|33³ cache verified",
              result ? S1_UI_TOAST_WARN : S1_UI_TOAST_OK);
    else if ((op == PREPARE || op == LOAD_SELECT) && result) {
        revert_selection();
        if (result != F2_STOP)
            toast(op == LOAD_SELECT ? fo_pack_message(FO_PACK_MISSING) : "Classic / Check SD",
                  S1_UI_TOAST_WARN);
    } else if (op == LOAD_PACK && result == F2_STOP)
        catalog.status = "Cancelled";
    else if (op == DEVELOP && result)
        toast(result == F2_STOP ? "Cancelled" : "No output", S1_UI_TOAST_WARN);
    api->heap_free(w);
    work = 0;
    dirty = delay = 0;
    if (sd.turn != F2_SHUTDOWN) {
        visibility();
        if (api->ui_invalidate) api->ui_invalidate();
    }
}

#include "film_controls.h"

#include "film_classic_grain.h"

/* Called inside the strip, before clean or bounce writeback. */
static void grain(uint8_t *y, uint32_t width, uint32_t row, uint32_t x)
{
    int scale = (applied.grain * applied.look.strength * 4 + 50) / 100;
    film_classic_grain(y, width, row, x, (unsigned)applied.coarse, scale);
}

static void notify(void *ctx)
{
    (void)ctx;
    if (!applied.enabled || !show_badge || (unsigned)applied.look.preset >= picker_count(0)) return;
    char buf[40];
    Text b = {buf, sizeof buf};
    add(&b, "FILM ");
    add(&b, names[applied.look.preset]);
    toast(buf, S1_UI_TOAST_FLAG_LOW_PRI);
}

/* The core bounds each slice against the mapped capacities. Keep the
 * exact last-row extent and phase; never turn estimates into neighbours. */
static int frame_for(FoFrame *f, const S1PhotoPass *p, const S1PhotoSlice *s)
{
    uint32_t rows = p->is_nv16 ? s->h : s->h / 2;
    uint32_t aligned = (p->w + 63u) & ~63u;
    uint64_t y = (uint64_t)(s->h - 1) * s->ys + (p->y_cached ? aligned : p->w);
    uint64_t c = (uint64_t)(rows - 1) * s->cs + (p->c_cached ? aligned : p->w);
    if (y > UINT32_MAX || c > UINT32_MAX) return 0;
    *f = (FoFrame){{(uint8_t *)(uintptr_t)s->y_va, s->ys, (size_t)y, p->y_cached},
                   {(uint8_t *)(uintptr_t)s->c_va, s->cs, (size_t)c, p->c_cached},
                   p->w,
                   s->h,
                   s->phys_row0,
                   s->phys_step,
                   p->is_nv16 ? FO_NV16 : FO_NV12,
                   0,
                   0};
    return fo_frame_valid(f);
}

static void film_process(void *ctx, S1PhotoPass *p)
{
    (void)ctx;
    if (!applied.enabled || !applied.look.strength || !picker_count(0) || !phase_valid(p)) return;
    const S1PhotoFast *f = s1_imaging(api)->photo_fast();
    if (!f) return;
    FoFrame frame;
    for (unsigned i = 0; i < p->slice_count; ++i)
        if (!frame_for(&frame, p, p->slices + i)) return;
    if (shutter_photo(p, &frame)) return;
    unsigned tiny = p->w < 1024 && p->bake_h < 1024;
    FoClassicHalo *halo = 0;
    if (rings) {
        unsigned offset = tiny ? rings->main_bytes : 0;
        if (!p->is_est && !p->decimated && p->skip_step <= 1 && p->slice_count == 1 && !frame.row0 &&
            frame.row_step == 1 && frame.height == p->phys_h &&
            fo_classic_halo_init(rings->plan + tiny, &frame, rings->settings, 1, rings->data + offset,
                                 tiny ? rings->tiny_bytes : rings->main_bytes) == FO_OK)
            halo = rings->plan + tiny;
        if (!tiny && !p->is_est) __atomic_store_n(&skipped_halo, !halo, __ATOMIC_RELAXED);
    }
    uint32_t start = now_ms();
    S1DiagPhoto *o = s1_diag_photo(diag, p);
    if (o) {
        o->mode = applied.look.preset;
        o->cache_hit = color_hit;
        o->source1 = color_hit == 2 ? 3 : 4;
        o->source2 = 0;
        o->strength = applied.look.strength;
        o->grain = applied.grain;
        o->coarse = applied.coarse;
    }
    f->bake(p, applied.grain ? grain : 0);
    if (halo) {
        if (p->modified) {
            ShotPace pace = {0, now_ms()};
            while (fo_classic_halo_step(halo, 0) == FO_MORE) {
                /* Keep both lanes independent. A full native still task
                 * can yield UI time without releasing its frame/lock. */
                if (!tiny && p->context == S1_PHOTO_CTX_STILL_FINAL) shot_turn(&pace, 0, 0, 0, 0);
            }
        }
        halo->frame = 0;
    }
    if (p->modified && p->w >= 1024 && complete(&perf, p, now_ms() - start) && show_badge)
        badge(api, notify);
}

static void f2_retire(void)
{
    if (handle < 0) return;
    /* Sleep/rollback must not free state below an in-flight photo lane.
     * If it still owns the buffers, leave them quarantined until core
     * teardown resets the native task table and PB3. Do not queue behind
     * a shot from the plugin deinit path. */
    if (s1_imaging(api)->photo_begin_edit(handle)) {
        (void)shutter_reset();
        return;
    }
    film_off();
    s1_imaging(api)->photo_end_edit(handle);
    if (table) api->heap_free(table);
    table = 0;
    __atomic_store_n(&count, 0, __ATOMIC_RELEASE);
    fo_pack_close(&pack);
    catalog.resident = UINT32_MAX;
    api->photo_unregister(handle);
    handle = S1_PHOTO_INVALID_HANDLE;
}

static void shutdown_film(void *ctx, uint32_t reason)
{
    (void)ctx;
    (void)reason;
    f2_shutdown();
}

__attribute__((section(".text.plugin_init"))) int plugin_init(const S1SdkApi *a)
{
    static const S1PhotoEffectSpec spec = {
        0x46494C4Du, S1_PHOTO_FLAG_EXCLUSIVE | S1_PHOTO_FLAG_NV12 | S1_PHOTO_FLAG_DECIMATED_NV16,
        160,         120,
        0,           film_process};
    /* The photo callbacks require the shared fast provider. Do not publish
     * a page on a partial core which cannot negotiate the active owner. */
    if (!phase_photo_sdk(a) || !S1_IMAGE_HAS(a, ui_attach_page) || !group_api(a)) return -1;
    api = a;
    diag = s1_sdk_diag(a);
    if (a->deinit_register(shutdown_film, 0) < 0) return -1;
    S1PhotoHandle pending = a->photo_register(&spec);
    if (pending < 0) return -1;
    requested.look.strength = 100;
    if (s1_imaging(a)->ui_attach_page(S1_UI_PAGE_V1, "LUT", &page) < 0) {
        /* Still inactive and unpublished. An edit reservation may not be
         * available yet, e.g. before the playback guard is installed. */
        a->photo_unregister(pending);
        return -1;
    }
    handle = pending;
    s1_imaging(a)->photo_bind_group(handle, film_off, 0);
    f2_init(&page, page_event);
    if (sd.keys >= 0 && S1_OPTICAL_COVERS(sd.port, bind_develop_key) &&
        sd.port->bind_develop_key && shutter_available())
        sd.port->bind_develop_key(&page, shutter_hotkey);
    int32_t saved;
    shot_diag.kv = a->kv_open_self ? a->kv_open_self() : S1_KV_INVALID_HANDLE;
    catalog.restore_kv = shot_diag.kv >= 0 && a->kv_get_i32 && !a->kv_get_i32(shot_diag.kv, "_u1", &saved);
    requested.look.ev10 = requested.look.ev10 / 5 * 5;
    accept_selection();
    visibility();
    return 0;
}
