/* Exercise the private slot 7 row adapter against the unchanged standalone
 * optical menu. The test-only reference is never linked in the .S1P. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../plugins/film_sim_plugin.c"

static _Alignas(64) uint8_t image[FO_PACK_BYTES(FO_PACK_MAX)];
static unsigned checks;

static s1_sched_cb_fn pending;
static void *pending_ctx;
static char notice[192];
static unsigned media, reads, shutter_ui_calls;
static int busy_photo;

static int post_turn(uint32_t ms, s1_sched_cb_fn cb, void *ctx)
{
    assert(ms && !pending);
    pending = cb;
    pending_ctx = ctx;
    return 0;
}

static void run_turns(void)
{
    unsigned limit = 2048;
    while (pending) {
        assert(limit--);
        s1_sched_cb_fn cb = pending;
        pending = 0;
        cb(pending_ctx);
    }
    assert(!sd.active && !media);
}

static int media_try(void) { return !media && ++media; }
static void media_release(void) { assert(media == 1); --media; }
static int photo_edit(S1PhotoHandle h) { assert(h == handle); return busy_photo; }
static void photo_end(S1PhotoHandle h) { assert(h == handle); }
static int photo_active(S1PhotoHandle h, int active) { assert(h == handle && active == 1); return 0; }
static unsigned live_window(void) { return 1; }
static uint8_t live_screen(void) { return S1_KEY_SCOPE_LIVEVIEW; }
static int no_key(uint16_t key) { (void)key; return 0; }
static int no_busy(void) { return 0; }
static int shot_ui(unsigned phase) { (void)phase; ++shutter_ui_calls; return 0; }
static void notice_toast(const char *msg, uint8_t kind)
{
    (void)kind;
    assert(strlen(msg) < sizeof notice);
    strcpy(notice, msg);
}
static int no_file(const char *path) { (void)path; return 0; }
static int missing_grid(void *fd, const char *path, uint32_t disp, uint32_t mode)
{
    (void)fd; (void)path;
    assert(disp == S1_VFS_DISP_OPEN_EXISTING && mode == S1_VFS_MODE_READ_ONLY);
    ++reads;
    return -1;
}
static int acquire_preview(struct FoFrame *frame, unsigned bytes)
{
    (void)frame;
    (void)bytes;
    assert(!"unexpected offline preview");
    return -1;
}
static void stats(S1HeapStats *h) { h->free_bytes = h->largest_free = 8u << 20; }
static void *alloc_aligned(uint32_t n, uint32_t align)
{
    void *p = NULL;
    return posix_memalign(&p, align, n) ? NULL : p;
}
static void cache_bind(S1PhotoHandle h, S1FilmCacheFn build) { (void)h; (void)build; }
static const char *cache_film(unsigned preset, char name[13], uint32_t *grid, unsigned plane)
{
    (void)preset; (void)name; (void)grid; (void)plane;
    return 0;
}
static const S1PhotoFast *no_fast(void) { return 0; }

static void verify_hotkey_appointment(const FoPack *input)
{
    static S1BootstrapEnv env;
    static const S1OpticalV1 port = {
        .version = S1_F2_V1, .bytes = sizeof port,
        .film_window = live_window, .shutter_ui = shot_ui, .acquire = acquire_preview
    };
    static const S1CacheV1 gate = {
        .version = 1, .bytes = sizeof gate, .busy = no_busy, .bind = cache_bind, .film = cache_film
    };
    static const S1ImagingSdk sdk = {
        .skin.base = {
            .struct_size = sizeof sdk, .boot_env = &env, .sched_post_deferred = post_turn,
            .key_get_screen_state = live_screen, .key_is_phys_held = no_key, .ui_show_toast = notice_toast,
            .heap_alloc = alloc_aligned, .heap_free = free, .heap_get_stats = stats,
            .photo_set_active = photo_active, .vfs_open64 = missing_grid, .fs_file_exists = no_file
        },
        .photo_fast = no_fast, .photo_begin_edit = photo_edit, .photo_end_edit = photo_end,
        .media_try = media_try, .media_release = media_release, .cache = &gate, .optical = &port
    };
    api = &sdk.skin.base;
    sd.port = &port;
    sd.keys = 0;
    handle = 0;
    pack = *input;
    count = fo_pack_count(&pack);
    assert(!fo_options_default(&lab, &pack));
    requested.look = applied.look = lab.look;
    assert(shutter_hotkey() < 0 && !pending && strstr(notice, "请启用胶片"));
    requested.enabled = applied.enabled = 1;
    Settings before = applied;
    lab.edge = 33;
    busy_photo = 1;
    assert(shutter_hotkey() < 0 && !pending && !media);
    busy_photo = 0;
    assert(!lab.enabled && !shutter_hotkey() && op == SHUTTER && shutter_state() == SH_LOADING);
    assert(!reads && !shutter_ui_calls); /* input callback only schedules work */
    assert(shutter_hotkey() == 1 && shutter_state() == SH_IDLE);
    run_turns();
    assert(!reads && !shutter_ui_calls);
    assert(!shutter_hotkey() && shutter_state() == SH_LOADING);
    run_turns();
    assert(reads && !shutter_ui_calls && !lab.enabled && shutter_state() == SH_READY);
    assert(!strcmp(notice, "下张 33³|Next 33³") && shutter.options.edge == 33);
    assert(!memcmp(&applied, &before, sizeof before) && !memcmp(&requested, &before, sizeof before));
    const S1KeyEventInfo back = {.key_id = S1_KEY_ID_BACK, .screen = S1_KEY_SCOPE_LIVEVIEW};
    shutter_key(&back);
    assert(shutter_state() == SH_IDLE && !strcmp(notice, "预约已取消|Cancelled"));
    for (Operation kind = SH_AUTO; kind <= SH_STORE; ++kind) {
        /* Use the real preparation / finish path with a resident table.
         * The STORE worker has already returned its grid at this boundary. */
        assert(start_work(kind) && shutter_request_options(work));
        if (kind == SH_STORE) { work->stage = 1; work->aux = 1; work->aux_result = FO_OK; }
        cache_request_rev = work->shot_rev;
        assert(!f2_post());
        assert(!shutter_hotkey() && shutter_state() == SH_LOADING);
        assert(shutter_hotkey() == 1 && !sd.cancelled); /* cancel intent, not the warm worker */
        assert(!shutter_hotkey() && shutter_state() == SH_LOADING);
        notice[0] = 0;
        run_turns();
        assert(shutter_state() == SH_READY && !strcmp(notice, "下张 33³|Next 33³"));
        shutter_key(&back);
    }
    lab.edge = 65;
    assert(!shutter_hotkey());
    run_turns();
    assert(!strcmp(notice, "下张 65³|Next 65³") && shutter.options.edge == 65);
    cache_request_rev = shot_rev; /* photo dispatch can race warm retirement */
    __atomic_store_n(&shutter.state, SH_PROCESSING, __ATOMIC_RELEASE);
    assert(shutter_hotkey() < 0 && shutter_state() == SH_PROCESSING && !pending);
    __atomic_store_n(&shutter.state, SH_TRIGGERED, __ATOMIC_RELEASE);
    assert(shutter_hotkey() < 0 && shutter_state() == SH_TRIGGERED && !pending);
    shutter_key(&back);
    assert(shutter_state() == SH_IDLE && !shutter_ui_calls);
    shutter_release();
    pack = (FoPack){0};
    puts("[PASS] Film appointment: no Lab/offline/shutter, cancel, busy, warm joins, 33/65 and triggered guard");
}

static void verify(const FoOptions *initial, unsigned id, FoMenuId ref_id, int32_t value)
{
    FoOptions expected;
    memcpy(&lab, initial, sizeof lab);
    memcpy(&expected, initial, sizeof expected);
    const int match = initial->enabled && fo_ui_adjust(&expected, ref_id, value) == FO_OK;
    assert(lab_adjust(id, value) == match);
    assert(!memcmp(&lab, &expected, sizeof lab));
    ++checks;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    FILE *f = fopen(argv[1], "rb");
    assert(f);
    const size_t size = fread(image, 1, sizeof image, f);
    assert(!ferror(f) && fgetc(f) == EOF && !fclose(f));
    FoPack input = {0};
    assert(fo_pack_mount(&input, image, size) == FO_OK);
    assert(fo_pack_count(&input));
    static const FoMenuId ref_ids[] = {
        FO_MENU_PRECISION, FO_MENU_SHUTTER, FO_MENU_DIR, FO_MENU_CLUMP,
        FO_MENU_LAB_RADIUS, FO_MENU_LAB_HALO, FO_MENU_LAB_BLOOM, FO_MENU_LAB_THRESHOLD,
        FO_MENU_BASIC_GRAIN, FO_MENU_CHROMA, FO_MENU_TEMPERATURE, FO_MENU_LAB_KNEE
    };
    _Static_assert(sizeof ref_ids / sizeof *ref_ids == CTRL_COUNT, "cover every Lab control");
    for (unsigned preset = 0; preset < fo_pack_count(&input); ++preset) {
        FoOptions initial;
        memset(&initial, 0, sizeof initial);
        assert(fo_options_default(&initial, &input) == FO_OK);
        assert(fo_options_select(&initial, &input, preset) == FO_OK);
        assert(!fo_ui_enable(&initial, 1, 1));
        for (unsigned id = 0; id < CTRL_COUNT; ++id) {
            const S1UiItem *row = id < CTRL_BASIC_GRAIN ? &items[SLOW + 1 + id] :
                                                       &extra_rows[id - CTRL_BASIC_GRAIN];
            const FoMenuItem *ref = fo_menu_row(&initial, ref_ids[id]);
            assert(ref && ref->id == ref_ids[id]);
            if (row->type == S1_UI_ENUM) {
                assert(row->u.enm.val == controls + id && !ref->low && ref->step == 1);
                assert(row->u.enm.count == ref->high + 1);
            } else {
                assert(row->type == S1_UI_INT && row->u.num.val == controls + id);
                assert(row->u.num.min == ref->low && row->u.num.max == ref->high && row->u.num.step == ref->step);
            }
            for (int value = ref->low - 2; value <= ref->high + 2; ++value)
                verify(&initial, id, ref->id, value);
            verify(&initial, id, ref->id, INT32_MIN);
            verify(&initial, id, ref->id, INT32_MAX);
            FoOptions rejected = initial;
            rejected.enabled = 0;
            verify(&rejected, id, ref->id, ref->low);
            rejected = initial;
            rejected.look.pack = NULL;
            verify(&rejected, id, ref->id, ref->low);
        }
    }
    printf("PASS: %u Lab row comparisons (%u presets, valid and rejected values)\n",
           checks, fo_pack_count(&input));
    verify_hotkey_appointment(&input);
    fo_pack_close(&input);
}
