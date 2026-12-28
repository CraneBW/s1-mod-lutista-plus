#include "fixture.h"

void test_color(void);
void test_package_loader(void);
void test_pixels(void);
void test_cache(void);
static uint8_t y[82*56] ALIGNED, uv[sizeof y] ALIGNED;
static unsigned seen, polygons, commands, ui_hash;
static const char *phase_label, *resolution;

static void rect(int x, int y0, int w, int h, uint32_t c)
{
    REQUIRE(x >= 0 && y0 >= 0 && x+w <= 1024 && y0+h <= 682 && w > 0 && h > 0);
    ui_hash = (ui_hash*31 + c) ^ (unsigned)(x+y0+w+h);
    ++commands;
}

static void path(int x, int y0, const int8_t *xy, int n, uint32_t c, int draw_fill)
{
    REQUIRE(n >= 3 && n <= 10 && draw_fill == 1);
    for (int i = 0; i < n; ++i) {
        REQUIRE(x+xy[2*i] >= 0 && x+xy[2*i] < 1024);
        REQUIRE(y0+xy[2*i+1] >= 0 && y0+xy[2*i+1] < 682);
    }
    ++commands; ++polygons;
    ui_hash = ui_hash*31 + (c ^ fast_hash(xy, 2*(unsigned)n));
}

static void text(int x, int cy, int w, int size, uint32_t c, const char *s, int center)
{
    (void)c; (void)center;
    REQUIRE(s && *s && x >= 0 && cy >= size/2 && x+w <= 1024 && cy+size/2 <= 682);
    if (equal(s, "开启后冲印时间可能会很长")) seen |= 1;
    if (equal(s, "可随时按 BACK 取消")) seen |= 2;
    if (equal(s, phase_label)) seen |= 4;
    if (equal(s, resolution)) seen |= 8;
    if (equal(s, "BACK  返回")) seen |= 16;
    if (equal(s, "CACHE  HIT")) seen |= 32;
    ++commands;
    for (unsigned i = 0; s[i]; ++i) ui_hash = ui_hash*31 + (uint8_t)s[i];
}

static const FoUiDraw drawing = {rect, path, text};

static void ui_test(void)
{
    FoOptions o;
    REQUIRE(fo_options_default(&o, test_pack()) == FO_OK);
    FoOptions initial = o;
    REQUIRE(!o.enabled && !o.look.spectral && FO_SLOW_DEFAULT == 0);
    REQUIRE(fo_menu_count(&o) == FO_MENU_SLOW+1);
    REQUIRE(equal(fo_menu_row(&o, FO_MENU_CACHE)->help, "S1L3"));
    for (unsigned i = 0; i < FO_MENU_COUNT; ++i) {
        const FoMenuItem *row = fo_menu_row(&o, i);
        if (i <= FO_MENU_SLOW) REQUIRE(row && (unsigned)row->id == i);
        else REQUIRE(!row && fo_ui_adjust(&o, (FoMenuId)i, 0) == FO_INVALID);
    }
    const FoMenuItem *toggle = fo_menu_row(&o, FO_MENU_SLOW);
    REQUIRE(equal(toggle->label, "高精光学引擎（慢速）|Optical Lab (Slow)"));
    REQUIRE(equal(toggle->help, "开启后冲印时间可能会很长（可随时按 BACK 取消）"));
    REQUIRE(fo_ui_adjust(&o, FO_MENU_SLOW, 1) == FO_INVALID && !o.enabled);
    REQUIRE(equal(fo_ui_enable(&o, 1, 0), toggle->help) && !o.enabled);
    REQUIRE(!fo_ui_enable(&o, 1, 1) && o.enabled && o.look.spectral);
    REQUIRE(fo_menu_count(&o) == FO_MENU_COUNT);
    REQUIRE(equal(fo_menu_row(&o, FO_MENU_CACHE)->help, "S1L6 / S1L3"));
    for (unsigned i = 0; i < FO_MENU_COUNT; ++i) REQUIRE(fo_menu_row(&o, i)->id == (FoMenuId)i);
    REQUIRE(equal(fo_menu_row(&o, FO_MENU_WARNING)->label, "开启后冲印时间可能会很长"));
    REQUIRE(equal(fo_menu_row(&o, FO_MENU_WARNING)->help, "可随时按 BACK 取消"));
    REQUIRE(fo_ui_adjust(&o, FO_MENU_PRECISION, 1) == FO_OK && o.edge == 33);
    REQUIRE(fo_ui_adjust(&o, FO_MENU_PRECISION, 0) == FO_OK && o.edge == 65);
    REQUIRE(fo_ui_adjust(&o, FO_MENU_SHUTTER, 7) == FO_OK && o.look.shutter_us == 240000000);
    REQUIRE(fo_ui_adjust(&o, FO_MENU_SHUTTER, 8) == FO_INVALID);
    REQUIRE(fo_ui_adjust(&o, FO_MENU_DIR, 170) == FO_OK && o.look.dir == 170);
    REQUIRE(fo_ui_adjust(&o, FO_MENU_CLUMP, 20) == FO_OK && o.grain.clump == 20);
    REQUIRE(fo_ui_adjust(&o, FO_MENU_CHROMA, 85) == FO_OK && o.grain.chroma == 85);
    REQUIRE(fo_ui_adjust(&o, FO_MENU_TEMPERATURE, 3200) == FO_OK);
    REQUIRE(fo_ui_adjust(&o, FO_MENU_LAB_RADIUS, FO_STRONG) == FO_OK);
    REQUIRE(fo_ui_adjust(&o, FO_MENU_LAB_HALO, 220) == FO_OK);
    REQUIRE(fo_ui_adjust(&o, FO_MENU_LAB_BLOOM, 110) == FO_OK);
    REQUIRE(fo_ui_adjust(&o, FO_MENU_PRECISION, 1) == FO_OK);
    REQUIRE(fo_ui_adjust(&o, FO_MENU_LAB_KNEE, 3) == FO_OK);
    REQUIRE(fo_ui_adjust(&o, FO_MENU_LAB_THRESHOLD, 55) == FO_OK);
    REQUIRE(fo_ui_adjust(&o, FO_MENU_BASIC_GRAIN, 95) == FO_OK);
    o.lanes = 1;
    o.lab.compact = 1;
    REQUIRE(o.lab.halation == 220 && o.lab.bloom == 110 && o.diffusion.radius == FO_OFF);
    REQUIRE(fo_ui_adjust(&o, FO_MENU_EV, 1) == FO_INVALID);
    REQUIRE(!fo_ui_enable(&o, 0, 0) && !o.enabled && fo_look_valid(&o.look));
    REQUIRE(!o.look.spectral && o.edge == initial.edge && o.lanes == initial.lanes);
    REQUIRE(o.look.dir == initial.look.dir && o.look.kelvin == initial.look.kelvin &&
            o.look.shutter_us == initial.look.shutter_us);
    REQUIRE(!o.lab.compact && o.lab.halation == initial.lab.halation && o.lab.bloom == initial.lab.bloom &&
            o.lab.radius == initial.lab.radius && o.lab.knee == initial.lab.knee &&
            o.lab.threshold == initial.lab.threshold && o.lab.pack == initial.lab.pack);
    REQUIRE(o.grain.seed == initial.grain.seed && o.grain.strength == initial.grain.strength &&
            o.grain.chroma == initial.grain.chroma && o.grain.clump == initial.grain.clump);
    REQUIRE(!fo_menu_row(&o, FO_MENU_DEVELOP));
    /* OFF resets to the selected stock, not stock zero or the last Lab edit. */
    REQUIRE(fo_ui_adjust(&o, FO_MENU_PRESET, 1) == FO_OK);
    uint32_t seed = o.grain.seed;
    REQUIRE(fo_ui_adjust(&o, FO_MENU_STRENGTH, 75) == FO_OK);
    REQUIRE(fo_ui_adjust(&o, FO_MENU_BLOOM, 123) == FO_OK);
    REQUIRE(!fo_ui_enable(&o, 1, 1));
    REQUIRE(fo_ui_adjust(&o, FO_MENU_DIR, 155) == FO_OK);
    REQUIRE(!fo_ui_enable(&o, 0, 0) && fo_look_valid(&o.look));
    REQUIRE(o.look.preset == 1 && o.grain.seed == seed && o.look.strength == 75 && o.diffusion.bloom == 123);
    REQUIRE(!fo_ui_enable(&o, 1, 1));
    o.look.pack = NULL;
    REQUIRE(!fo_ui_enable(&o, 0, 0) && !o.enabled && !o.look.pack && !o.look.spectral);
    REQUIRE(o.edge == initial.edge && o.lanes == initial.lanes && !o.grain.seed && !o.diffusion.pack && !o.lab.pack);
    FoOverlay v = {.phase=FO_SPECTRAL_BAKE, .edge=65};
    copy(v.stock_name, fo_stock_name(test_pack(), 2), FO_NAME_BYTES);
    REQUIRE(!fo_ui_render(&drawing, &v) && !commands);
    static const char *const labels[] = {
        "", "正在冲印 · 读取缓存", "正在冲印 · 光谱显影", "正在冲印 · 染料耦合",
        "正在冲印 · 红晕柔光", "正在冲印 · 银盐颗粒", "冲印完成"
    };
    static const unsigned percent[] = {0, 0, 3, 28, 56, 84, 100};
    v.enabled = 1;
    for (unsigned i = 1; i < ARRAY_LEN(labels); ++i) {
        seen = polygons = 0;
        v.phase = (FoPhase)i;
        v.percent = percent[i];
        v.edge = i&1 ? 33 : 65;
        v.elapsed_ms = i*1382;
        v.cache_hit = i == FO_DYE_CROSSTALK;
        phase_label = labels[i];
        resolution = i&1 ? "33³" : "65³";
        REQUIRE(fo_ui_render(&drawing, &v) && polygons >= 72);
        unsigned want = i == FO_ENCODE_DONE ? 29 : 15;
        REQUIRE(seen == (want | (v.cache_hit ? 32 : 0)));
    }
    v.percent = 101;
    REQUIRE(!fo_ui_render(&drawing, &v));
    v.phase = FO_GRAIN; v.percent = 88;
    v.elapsed_ms = UINT32_MAX;
    REQUIRE(fo_ui_render(&drawing, &v));
    signature("ui-commands", ui_hash);
    ui_hash = 0;
    REQUIRE(fo_ui_render(&drawing, &v));
    unsigned one = ui_hash;
    ui_hash = 0;
    v.elapsed_ms -= 200;
    REQUIRE(fo_ui_render(&drawing, &v) && ui_hash != one);
}

static void cancellation(FoFrame *f, const FoOptions *o)
{
    for (unsigned p = FO_SPECTRAL_BAKE; p <= FO_GRAIN; ++p) {
        FoJob j = {0};
        reset_heap(MAX_WORK, MAX_WORK);
        pattern(f);
        uint32_t before = frame_hash(f);
        REQUIRE(fo_develop_begin(&j, o, FO_DARKROOM_DEVELOP, f, &services) == FO_OK);
        while ((unsigned)j.phase != p) REQUIRE(fo_develop_step(&j) == FO_MORE);
        REQUIRE(fo_develop_step(&j) == FO_MORE && (unsigned)j.phase == p);
        FoOverlay v = {0};
        fo_ui_snapshot(&v, &j, 700);
        REQUIRE(v.enabled && v.phase == j.phase);
        REQUIRE(fo_ui_back(&j) == 1);
        REQUIRE(fo_develop_step(&j) == FO_CANCELLED);
        REQUIRE(j.percent < 100 && j.active == 0 && !heap.in_use && heap.frees == 1);
        REQUIRE(!fo_ui_back(&j) && fo_develop_step(&j) == FO_INVALID && heap.frees == 1);
        fo_ui_snapshot(&v, &j, 800);
        REQUIRE(!v.enabled && !fo_ui_render(&drawing, &v));
        if (p == FO_SPECTRAL_BAKE) REQUIRE(frame_hash(f) == before && !j.applied);
        else REQUIRE(j.applied);
    }
}

static void develop_test(void)
{
    FoFrame f = frame(y, uv, 78, 56, 82, FO_NV12);
    FoOptions o;
    FoJob j = {0};
    REQUIRE(fo_options_default(&o, test_pack()) == FO_OK);
    reset_heap(MAX_WORK, MAX_WORK);
    reset_card();
    pattern(&f);
    uint32_t input = frame_hash(&f);
    services.cache = &storage;
    REQUIRE(fo_develop_begin(&j, &o, FO_DARKROOM_DEVELOP, &f, &services) == FO_BYPASS);
    REQUIRE(fo_develop_begin(&j, &o, FO_NORMAL, NULL, NULL) == FO_BYPASS);
    REQUIRE(fo_ui_enable(&o, 1, 0) && !o.enabled);
    REQUIRE(fo_develop_begin(&j, &o, FO_DARKROOM_DEVELOP, &f, &services) == FO_BYPASS);
    fo_ui_enable(&o, 1, 1);
    REQUIRE(fo_develop_begin(&j, &o, FO_BURST, &f, &services) == FO_BYPASS);
    REQUIRE(fo_develop_begin(&j, &o, FO_NORMAL, &f, &services) == FO_BYPASS);
    REQUIRE(!j.active && !heap.requests && !heap.polls && !card.polls && frame_hash(&f) == input);
    services.cache = NULL;
    o.look.preset = FO_CINESTILL_800T;
    o.look.shutter_us = 30000000;
    o.lab = fo_lab_diffusion_preset(test_pack(), FO_STRONG);
    services.reserve = 8192;
    reset_heap(MAX_WORK + services.reserve, MAX_WORK);
    REQUIRE(fo_develop_begin(&j, &o, FO_DARKROOM_DEVELOP, &f, &services) == FO_OK);
    REQUIRE(heap.requests == 1 && heap.last_request == MAX_WORK && j.edge == 65);
    REQUIRE(fo_develop_begin(&j, &o, FO_DARKROOM_DEVELOP, &f, &services) == FO_BUSY);
    REQUIRE(fo_develop_begin(&j, &o, FO_NORMAL, &f, &services) == FO_BYPASS && j.active);
    REQUIRE(develop_run(&j) == FO_OK && heap.frees == 1 && j.baked_nodes == FO_NODE_COUNT(65));
    uint32_t full = frame_hash(&f);
    REQUIRE(input != full);
    signature("cold65", full);
    FoOverlay v;
    fo_ui_snapshot(&v, &j, 3800);
    REQUIRE(v.enabled && v.percent == 100 && v.phase == FO_ENCODE_DONE);
    /* Identical output on a cache hit, with zero spectral nodes evaluated. */
    FoCache task = {0};
    REQUIRE(fo_cache_begin(&task, FO_ENSURE_ONE, &storage, &o.look, 65, nodes, sizeof nodes) == FO_OK);
    REQUIRE(cache_run(&task) == FO_OK && task.built == 1);
    services.cache = &storage;
    pattern(&f);
    REQUIRE(fo_develop_begin(&j, &o, FO_DARKROOM_DEVELOP, &f, &services) == FO_OK);
    REQUIRE(j.phase == FO_CACHE_READ);
    while (j.phase == FO_CACHE_READ) REQUIRE(fo_develop_step(&j) == FO_MORE);
    REQUIRE(j.phase == FO_DYE_CROSSTALK && j.cache_hit && !j.baked_nodes);
    REQUIRE(develop_run(&j) == FO_OK && frame_hash(&f) == full && !j.baked_nodes);
    signature("S1L6-hit", frame_hash(&f));
    pattern(&f);
    REQUIRE(fo_develop_begin(&j, &o, FO_DARKROOM_DEVELOP, &f, &services) == FO_OK);
    REQUIRE(fo_develop_step(&j) == FO_MORE && card.opened && fo_ui_back(&j));
    REQUIRE(fo_develop_step(&j) == FO_CANCELLED && !card.opened && !heap.in_use);
    card.short_read = 1;
    REQUIRE(fo_develop_begin(&j, &o, FO_DARKROOM_DEVELOP, &f, &services) == FO_OK);
    REQUIRE(develop_run(&j) == FO_IO_ERROR && !j.applied && frame_hash(&f) == input);
    card.short_read = 0;
    file_data[0][77] ^= 1;
    REQUIRE(fo_develop_begin(&j, &o, FO_DARKROOM_DEVELOP, &f, &services) == FO_OK);
    REQUIRE(develop_run(&j) == FO_OK && !j.cache_hit && j.baked_nodes == FO_NODE_COUNT(65));
    REQUIRE(frame_hash(&f) == full);
    file_data[0][77] ^= 1;
    /* Budget exactly one byte below aligned 65^3 + reserve. */
    reset_heap(MAX_WORK + services.reserve - 1, MAX_WORK);
    pattern(&f);
    REQUIRE(fo_develop_begin(&j, &o, FO_DARKROOM_DEVELOP, &f, &services) == FO_FALLBACK_33);
    REQUIRE(j.edge == 33 && j.resolution == FO_FALLBACK_33 && heap.requests == 1);
    REQUIRE(develop_run(&j) == FO_OK && j.baked_nodes == FO_NODE_COUNT(33));
    uint32_t fallback = frame_hash(&f);
    signature("fallback33", fallback);
    REQUIRE(fo_cache_begin(&task, FO_ENSURE_ONE, &storage, &o.look, 33, nodes, sizeof nodes) == FO_OK);
    REQUIRE(cache_run(&task) == FO_OK);
    reset_heap(2*MAX_WORK, ROUND64(FO_LUT_BYTES(33)));
    pattern(&f);
    REQUIRE(fo_develop_begin(&j, &o, FO_DARKROOM_DEVELOP, &f, &services) == FO_FALLBACK_33);
    REQUIRE(develop_run(&j) == FO_OK && j.cache_hit && !j.baked_nodes && frame_hash(&f) == fallback);
    signature("S1L3-hit", frame_hash(&f));
    services.cache = NULL;
    services.reserve = 0;
    reset_heap(MAX_WORK, MAX_WORK);
    heap.fail_once = 1;
    pattern(&f);
    REQUIRE(fo_develop_begin(&j, &o, FO_DARKROOM_DEVELOP, &f, &services) == FO_FALLBACK_33);
    REQUIRE(heap.requests == 2 && develop_run(&j) == FO_OK && frame_hash(&f) == fallback);
    reset_heap(ROUND64(FO_LUT_BYTES(17)), MAX_WORK);
    pattern(&f);
    REQUIRE(fo_develop_begin(&j, &o, FO_DARKROOM_DEVELOP, &f, &services) == FO_FALLBACK_17);
    REQUIRE(develop_run(&j) == FO_OK && j.edge == 17);
    signature("fallback17", frame_hash(&f));
    reset_heap(ROUND64(FO_LUT_BYTES(17))-1, MAX_WORK);
    REQUIRE(fo_develop_begin(&j, &o, FO_DARKROOM_DEVELOP, &f, &services) == FO_NOMEM);
    REQUIRE(!heap.requests && !heap.in_use);
    reset_heap(MAX_WORK, MAX_WORK);
    heap.misalign = 1;
    REQUIRE(fo_develop_begin(&j, &o, FO_DARKROOM_DEVELOP, &f, &services) == FO_INVALID);
    REQUIRE(heap.frees == 1 && !heap.in_use);
    reset_heap(MAX_WORK, MAX_WORK);
    heap.stop_at = 5;
    REQUIRE(fo_develop_begin(&j, &o, FO_DARKROOM_DEVELOP, &f, &services) == FO_OK);
    REQUIRE(develop_run(&j) == FO_CANCELLED && !j.applied && heap.frees == 1);
    cancellation(&f, &o);
    for (unsigned k = 0; k < 2; ++k) {
        reset_heap(MAX_WORK, MAX_WORK);
        pattern(&f);
        REQUIRE(fo_develop_begin(&j, &o, FO_DARKROOM_DEVELOP, &f, &services) == FO_OK);
        while (j.phase != FO_HALATION || (k ? !j.halo.next : !j.halo.filtered))
            REQUIRE(fo_develop_step(&j) == FO_MORE);
        REQUIRE(fo_ui_back(&j) && fo_develop_step(&j) == FO_CANCELLED);
        REQUIRE(j.applied && j.percent < 80 && heap.frees == 1);
    }
    signature("cancel-phases", FO_GRAIN);
    print("PASS default-OFF / Slow warning / opt-in / BACK / guards / immediate free\n");
}

static void curve_budget(void)
{
    /* Use two idle mock card buffers as frame planes. No cache service is
     * present. The full-size request and the compact fallback must choose
     * the very same grid, strip count and optical parameters. */
    FoFrame f = frame(file_data[4], file_data[5], 1024, 1024, 1024, FO_NV16);
    FoOptions o;
    REQUIRE(fo_options_default(&o, test_pack()) == FO_OK);
    fo_ui_enable(&o, 1, 1);
    o.edge = 33;
    o.lab = fo_lab_diffusion_preset(test_pack(), FO_STRONG);
    FoServices svc = services;
    svc.cache = NULL;
    svc.reserve = 8192;
    unsigned ring = fo_lab_halo_bytes(&f, o.lab, o.lanes);
    unsigned small = ROUND64(ring > FO_LUT_BYTES(33) ? ring : FO_LUT_BYTES(33));
    unsigned fast = ROUND64(ring + 32769u * sizeof(uint16_t));
    REQUIRE(fast > small && fast <= MAX_WORK);
    uint32_t reference = 0;
    for (unsigned i = 0; i < 3; ++i) {
        FoJob j = {0};
        pattern(&f);
        reset_heap(fast + svc.reserve - (i == 1), MAX_WORK);
        heap.fail_once = i == 2;
        REQUIRE(fo_develop_begin(&j, &o, FO_DARKROOM_DEVELOP, &f, &svc) == FO_OK);
        REQUIRE(j.edge == 33 && j.lanes == o.lanes && j.bytes == (i ? small : fast));
        REQUIRE(heap.requests == (i == 2 ? 2u : 1u));
        REQUIRE(develop_run(&j) == FO_OK && !heap.in_use && heap.frees == 1);
        REQUIRE(!j.halo.curve_space && !j.halo.expanded);
        if (!i) reference = frame_hash(&f);
        else REQUIRE(frame_hash(&f) == reference);
    }
    print("PASS Lab curve memory reserve, retry and 33-cube parity\n");
}

int main(void)
{
    test_package_loader();
    test_color();
    test_pixels();
    test_cache();
    ui_test();
    develop_test();
    curve_budget();
    print("PASS Film Optical Lab\n");
    return 0;
}
