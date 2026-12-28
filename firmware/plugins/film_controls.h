/* The first twelve persistence IDs and first six quick-bar projections
 * are unchanged. All Lab settings are session-only. */
static const char *const roll[] = {"OFF", "Soft", "Strong"};
static const char *const grains[] = {"OFF", "Low", "Mid", "High"};
static const char *const sizes[] = {"Fine", "Coarse"};
static const char *const daily[] = {"17³ 高速|17³ Fast", "33³ 精细|33³ Fine"};
static const char *const levels[] = {"OFF", "Subtle", "Medium", "Strong"};
static const char *const batches[] = {"Classic 33³", "+ Lab 33³", "+ Lab 33³ + 65³"};
static const char *const edges[] = {"65³", "33³"};
static const char *const times[] = {"1/60 s", "1/4 s", "1 s", "4 s", "15 s", "30 s", "60 s", "240 s"};
/* Dense, in row order: first the Film page, then its Lab subpage.
 * The SDK requires int32_t locations even for unsigned Lab settings. */
enum { CTRL_PRECISION, CTRL_SHUTTER, CTRL_DIR, CTRL_CLUMP,
       CTRL_LAB_RADIUS, CTRL_LAB_HALO, CTRL_LAB_BLOOM, CTRL_LAB_THRESHOLD,
       CTRL_BASIC_GRAIN, CTRL_CHROMA, CTRL_TEMPERATURE, CTRL_LAB_KNEE, CTRL_COUNT };
static int32_t controls[CTRL_COUNT];
static const uint32_t shutter_us[] = {
    16667, 250000, 1000000, 4000000, 15000000, 30000000, 60000000, 240000000
};

static void lease_status(char *buf, uint32_t cap);
static int lab_adjust(unsigned id, int32_t value);

/* Reset both the recipe used by the workers and the UI projection. An
 * explicit Lab edit may override this default until the next reset. */
static __attribute__((noinline)) void default_silver(int32_t daily_grain)
{
    const FoFilm *stock = daily_grain ? fo_pack_film(&pack, lab.look.preset) : 0;
    controls[CTRL_BASIC_GRAIN] = lab.grain.strength = stock ? stock->strength : 0;
}

static void update_lab(void)
{
    controls[CTRL_PRECISION] = lab.edge == 33;
    unsigned i = 0;
    while (i < sizeof shutter_us / sizeof *shutter_us - 1 && shutter_us[i] < lab.look.shutter_us) ++i;
    controls[CTRL_SHUTTER] = i;
    controls[CTRL_DIR] = lab.look.dir;
    controls[CTRL_BASIC_GRAIN] = lab.grain.strength;
    controls[CTRL_CLUMP] = lab.grain.clump;
    controls[CTRL_CHROMA] = lab.grain.chroma;
    controls[CTRL_TEMPERATURE] = lab.look.kelvin;
    controls[CTRL_LAB_RADIUS] = lab.lab.radius;
    controls[CTRL_LAB_HALO] = lab.lab.halation;
    controls[CTRL_LAB_BLOOM] = lab.lab.bloom;
    controls[CTRL_LAB_THRESHOLD] = lab.lab.threshold;
    controls[CTRL_LAB_KNEE] = lab.lab.knee;
}

static __attribute__((noinline)) void lab_change(unsigned id, int32_t value)
{
    if (!lab_try()) return;
    if (lab.enabled && (!sd.active || op == SH_AUTO || op == SH_STORE) && !shutter_reset() &&
        lab_adjust(id, value))
        optical_changed();
    update_lab();
    lab_unlock();
}

#define LAB_CHANGE(id) static void set_##id(int32_t x) { lab_change(CTRL_##id, x); }
LAB_CHANGE(PRECISION)
LAB_CHANGE(SHUTTER)
LAB_CHANGE(DIR)
LAB_CHANGE(BASIC_GRAIN)
LAB_CHANGE(CLUMP)
LAB_CHANGE(CHROMA)
LAB_CHANGE(TEMPERATURE)
LAB_CHANGE(LAB_RADIUS)
LAB_CHANGE(LAB_HALO)
LAB_CHANGE(LAB_BLOOM)
LAB_CHANGE(LAB_THRESHOLD)
LAB_CHANGE(LAB_KNEE)
#undef LAB_CHANGE

static int slow(void *ctx)
{
    (void)ctx;
    int auto_job = sd.active && (op == SH_AUTO || op == SH_STORE);
    if (!auto_job && !f2_claim(F2_IDLE)) {
        toast("任务进行中 · BACK 取消|Busy · BACK to cancel", S1_UI_TOAST_WARN);
        return -1;
    }
    if (!lab_try()) {
        if (!auto_job) f2_leave();
        return -1;
    }
    if (!picker_count(0) || shutter_reset() || fo_ui_enable(&lab, !lab.enabled, 1)) {
        lab_unlock();
        if (!auto_job) f2_leave();
        return -1;
    }
    if (!lab.enabled) {
        default_silver(applied.grain);
        lab_result = dirty = delay = 0;
        warm_depth = 0;
        if (!s1_imaging(api)->photo_begin_edit(handle)) {
            shutter_release();
            (void)resume_photo();
        }
    }
    optical_changed();
    update_lab();
    visibility();
    lab_unlock();
    if (!auto_job) f2_leave();
    return 0;
}

static void status(char *buf, uint32_t cap)
{
    Text b = {buf, cap};
    unsigned n = picker_count(0);
    if (!n)
        add(&b, catalog.status);
    else if (__atomic_load_n(&skipped_halo, __ATOMIC_RELAXED))
        add(&b, "日常扩散未应用：非完整帧|Diffusion not applied: incomplete frame");
    else if (applied.enabled && applied.halo && rings && !rings->settings.halation)
        add(&b, "黑白配方：无暖色红晕|Monochrome: no warm halation");
    else if (!__atomic_load_n(&perf.frames, __ATOMIC_ACQUIRE) && (unsigned)requested.look.preset < n) {
        add(&b, names[requested.look.preset]);
        add(&b, "  ");
        number(&b, requested.look.preset + 1);
        add(&b, "/");
        number(&b, n);
    } else
        timing(&b, &perf);
}

static void cache_info(char *buf, uint32_t cap)
{
    Text b = {buf, cap};
    const char *msg;
    if (!picker_count(0)) msg = fo_pack_message(FO_PACK_MISSING);
    else if (sd.active && op == PREPARE) msg = "准备中|Preparing";
    else if (sd.active && (op == SAVE_FINE || op == SAVE_FAST)) msg = "正在校验缓存|Verifying cache";
    else if (applied.enabled && published_state) msg = published_state;
    else if (requested.fine)
        msg = catalog.saved_fine == key(&requested.look) ? "33³ 已校验（未启用）|33³ verified (disabled)" :
                                                   "未启用 · 可预热 33³|Disabled · warm 33³";
    else if (catalog.cache == saved17 && catalog.resident == key(&requested.look)) {
        add(&b, catalog.cache);
        add(&b, " ");
        msg = catalog.saved_name;
    } else msg = "OFF";
    add(&b, msg);
}

static void cache_format(char *buf, uint32_t cap)
{
    Text b = {buf, cap};
    add(&b, !picker_count(0) ? "重新读取|Reload"
            : !lab.enabled   ? "Classic 33³"
            : auto_state == SC_STOP && !(sd.active && op == CUSTOM) ? "已取消|Cancelled"
            : lab.edge == 65 ? "Lab 65³"
                             : "Lab 33³");
}

static void cache_job(char *buf, uint32_t cap)
{
    Text b = {buf, cap};
    unsigned progress = __atomic_load_n(&custom_progress, __ATOMIC_ACQUIRE);
    if (progress) {
        cache_progress(&b, progress & 255, -1, progress & 512);
        return;
    }
    cache_format(buf, cap);
}

static void last_lab(char *buf, uint32_t cap)
{
    Text b = {buf, cap};
    unsigned result = lab_result, edge = result & 127;
    if (result & LAB_RESIDENT) {
        add(&b, edge == 65 ? "65³ 内存复用|65³ RAM hit" : "33³ 内存复用|33³ RAM hit");
        return;
    }
    if (!edge) {
        add(&b, "--");
        return;
    }
    add(&b, edge == 65 ? "65³" : edge == 33 ? "33³" : "17³");
    if (result & LAB_REDUCED) add(&b, " MEM");
    add(&b, result & LAB_HIT ? " HIT" : result & LAB_BUILT ? " BUILT" : " 未命中");
}

static void daily_precision_changed(int32_t value)
{
    change(value);
    visibility();
}

static void optical_cache_info(char *buf, uint32_t cap)
{
    static const char *const states[] = {
        "关闭|Off", "等取景空闲|Waiting for idle live view", "后台准备中|Preparing in background",
        "命中 · 未写卡|Hit · no write", "已生成并校验|Built and verified", "仅内存就绪|Ready in RAM",
        "相机或存储忙|Camera or media busy", "已暂停/取消|Paused or cancelled", "卡或内存错误|Card or RAM error"
    };
    Text b = {buf, cap};
    add(&b, __atomic_load_n(&custom_progress, __ATOMIC_ACQUIRE) ? "手动准备中|Manual build" : states[auto_state]);
}

#define LAB_INT(id, text, min, max, step, unit)                                                            \
    {                                                                                                      \
        S1_UI_INT, .label = text, .u.num = {&controls[CTRL_##id], min, max, step, 5, 0, unit, set_##id} \
    }
#define LAB_ENUM(id, text, opts)                                                           \
    {                                                                                      \
        S1_UI_ENUM, .label = text,                                                         \
            .u.enm = {&controls[CTRL_##id], opts, sizeof opts / sizeof *opts, set_##id} \
    }

#define SAVE(n) .flags = S1_UI_FLAG_PERSIST, .persist_id = (n)
static S1UiItem cache_rows[] = {
    {S1_UI_ACTION, .label = "重新读取预设包|Reload Film Pack", .u.action = {"STOCKS.F2P", refresh, 0}},
    {S1_UI_ENUM, .label = "扫描时预热|Rescan LUTs", .u.enm = {&warm_depth, batches, 3, 0}},
    {S1_UI_INFO, .label = "本次任务|Current Job", .u.info = {0, cache_job}},
    {S1_UI_ACTION, .label = "预热光学配方|Warm optical recipe", .u.action = {"开始|Start", build_custom, 0}},
    {S1_UI_INFO, .label = "上次光学缓存|Last Lab Cache", .u.info = {0, last_lab}},
    {S1_UI_TOGGLE, SAVE(12), .label = "完成提示|Photo Badge", .u.toggle = {&show_badge, 0}},
    {S1_UI_INFO, .label = "高精光学缓存|Optical cache", .u.info = {0, optical_cache_info}},
};
static S1UiItem extra_rows[] = {
    LAB_INT(BASIC_GRAIN, "银盐强度|Silver Grain", 0, 100, 5, "%"),
    LAB_INT(CHROMA, "色度颗粒|Dye Clouds", 0, 200, 5, "%"),
    LAB_INT(TEMPERATURE, "光源色温|Illuminant", 2500, 10000, 100, "K"),
    LAB_INT(LAB_KNEE, "Lab 软拐点|Lab Knee", 0, 3, 1, ""),
    {S1_UI_INFO, .label = "温电与全帧租约|Power / Thermal / Frame", .u.info = {0, lease_status}}};
#define PAGE(title, rows) {title, rows, sizeof rows / sizeof *rows}
static const S1UiPage cache_page = PAGE("预设与缓存|Pack & Cache", cache_rows);
static const S1UiPage extra_page = PAGE("光学参数|Lab Controls", extra_rows);

#define ADJUST(id, text, field)                                                                          \
    {                                                                                                    \
        S1_UI_INT, SAVE(id), .label = text, .u.num = {&requested.look.field, -3, 3, 1, 2, 0, "", change} \
    }
enum { DAILY_CACHE = 13, CACHE_PAGE = 16, SLOW = 20, LEASE = 30, LAST = 31 };
static S1UiItem items[] = {
    {S1_UI_TOGGLE, .label = "启用|Enable", .u.toggle = {&requested.enabled, change}},
    {S1_UI_PICKER, SAVE(1), .label = "预设|Preset",
     .u.picker = {.val = &requested.look.preset,
                  .get_count = picker_count,
                  .get_label = picker_label,
                  .on_change = select_stock}},
    {S1_UI_INT, SAVE(2), .label = "强度|Strength",
     .u.num = {&requested.look.strength, 0, 100, 5, 4, 0, "%", change}},
    {S1_UI_ENUM, SAVE(3), .label = "颗粒强度|Grain", .u.enm = {&requested.grain, grains, 4, change}},
    {S1_UI_ENUM, SAVE(4), .label = "颗粒大小|Grain Size", .u.enm = {&requested.coarse, sizes, 2, change}},
    {S1_UI_INT, SAVE(5), .label = "曝光补偿|Push/Pull",
     .u.num = {&requested.look.ev10, -20, 20, 5, 2, 1, "EV", change}},
    ADJUST(6, "对比度|Contrast", contrast),
    ADJUST(7, "饱和度|Saturation", saturation),
    ADJUST(8, "暖度|Warmth", warmth),
    ADJUST(9, "色调|Tint", tint),
    {S1_UI_ENUM, SAVE(10), .label = "高光过渡|Highlight Roll-off",
     .u.enm = {&requested.look.roll, roll, 3, change}},
    {S1_UI_INT, SAVE(11), .label = "暗部提升|Shadow Lift",
     .u.num = {&requested.look.lift, 0, 3, 1, 2, 0, "", change}},
    {S1_UI_ENUM, SAVE(13), .label = "日常精度|Daily Precision",
     .u.enm = {&requested.fine, daily, 2, daily_precision_changed}},
    {S1_UI_ACTION, .label = "生成日常缓存|Build Daily Cache", .u.action = {"17³ .S1L", generate, 0}},
    {S1_UI_INFO, .label = "缓存|Cache", .u.info = {0, cache_info}},
    {S1_UI_INFO, .label = "状态|Status", .u.info = {0, status}},
    {S1_UI_SUBPAGE, .label = "预设与缓存|Pack & Cache", .u.subpage = {&cache_page, cache_format}},
    {S1_UI_ENUM, .label = "日常红晕 · 低开销|Classic Halation",
     .u.enm = {&requested.halo, levels, 4, change}},
    {S1_UI_INT, .label = "日常柔光|Classic Bloom",
     .u.num = {&requested.bloom, 0, 255, 1, 10, 0, "", change}},
    {S1_UI_INT, .label = "日常高光阈值|Classic Threshold",
     .u.num = {&requested.threshold, 0, 255, 1, 10, 0, "", change}},
    {S1_UI_ACTION, .label = FO_SLOW_LABEL, .u.action = {"OFF", slow, (void *)FO_ENABLE_PROMPT}},
    LAB_ENUM(PRECISION, "冲印精度|Lab Precision", edges),
    LAB_ENUM(SHUTTER, "互易律快门|Reciprocity", times),
    LAB_INT(DIR, "染料层串扰|DIR", 0, 200, 5, "%"),
    LAB_INT(CLUMP, "银盐颗粒 · 聚团|Silver Clumping", 0, 200, 5, "%"),
    LAB_ENUM(LAB_RADIUS, "光学扩散 · 线性光|Lab PSF · Linear", levels),
    LAB_INT(LAB_HALO, "光学片基红晕|Lab Halation", 0, 255, 1, ""),
    LAB_INT(LAB_BLOOM, "光学柔光|Lab Bloom", 0, 255, 1, ""),
    LAB_INT(LAB_THRESHOLD, "光学高光阈值|Lab Threshold", 0, 255, 1, ""),
    {S1_UI_SUBPAGE, .label = "颗粒与色温|Lab Controls", .u.subpage = {&extra_page, 0}},
    {S1_UI_INFO, .label = "单张租约|Frame Lease", .u.info = {0, lease_status}},
    {S1_UI_ACTION, .label = "单张冲印|Darkroom Develop",
     .u.action = {"NEEDS_CAPTURE", develop, FO_ENABLE_PROMPT}}};
_Static_assert(sizeof items / sizeof *items == LAST + 1 && LAST < 32, "stock menu capacity");
_Static_assert(SLOW + 1 + CTRL_BASIC_GRAIN == LEASE - 1 &&
               CTRL_COUNT - CTRL_BASIC_GRAIN + 1 == sizeof extra_rows / sizeof *extra_rows,
               "Lab row projection");
static const S1UiPage page = PAGE("胶片模拟|Film Sim", items);

/* The attached SDK rows already describe the bounds for every Lab edit.
 * Use those rows instead of linking the separate standalone FO menu and
 * its bilingual strings solely to validate these numeric controls. */
static int lab_adjust(unsigned id, int32_t value)
{
    if (lab.enabled != 1 || !fo_pack_count(lab.look.pack) || id >= CTRL_COUNT) return 0;
    const S1UiItem *row = id < CTRL_BASIC_GRAIN ? &items[SLOW + 1 + id] :
                                               &extra_rows[id - CTRL_BASIC_GRAIN];
    if (row->type == S1_UI_ENUM) {
        if ((uint32_t)value >= row->u.enm.count) return 0;
    } else if (row->type != S1_UI_INT || value < row->u.num.min || value > row->u.num.max ||
               (value - row->u.num.min) % row->u.num.step) {
        return 0;
    }
    if (id == CTRL_PRECISION) lab.edge = value ? 33 : 65;
    else if (id == CTRL_SHUTTER) lab.look.shutter_us = shutter_us[value];
    else if (id == CTRL_LAB_RADIUS) lab.lab = fo_lab_diffusion_preset(lab.look.pack, (FoRadius)value);
    else {
        /* These targets are actual uint32_t members of this object;
         * use the layout from this build, including on the replay host. */
        _Static_assert(sizeof(FoOptions) <= 256, "compact Lab member offsets");
        static const uint8_t field[CTRL_COUNT] = {
            [CTRL_DIR] = offsetof(FoOptions, look.dir),
            [CTRL_CLUMP] = offsetof(FoOptions, grain.clump),
            [CTRL_LAB_HALO] = offsetof(FoOptions, lab.halation),
            [CTRL_LAB_BLOOM] = offsetof(FoOptions, lab.bloom),
            [CTRL_LAB_THRESHOLD] = offsetof(FoOptions, lab.threshold),
            [CTRL_BASIC_GRAIN] = offsetof(FoOptions, grain.strength),
            [CTRL_CHROMA] = offsetof(FoOptions, grain.chroma),
            [CTRL_TEMPERATURE] = offsetof(FoOptions, look.kelvin),
            [CTRL_LAB_KNEE] = offsetof(FoOptions, lab.knee)
        };
        *(uint32_t *)((uint8_t *)&lab + field[id]) = (uint32_t)value;
    }
    return 1;
}

static void lease_status(char *buf, uint32_t cap)
{
    Text b = {buf, cap};
    add(&b, darkroom_available() ? "离线预览|Offline preview" :
        shutter_state() == SH_IDLE && (auto_state == SC_PENDING || auto_state == SC_WORK) ?
        "缓存准备中 · 未预约|Preparing cache · not armed" : shutter_status());
}

static void visibility(void)
{
    const unsigned empty = !picker_count(0);
    const unsigned offline = darkroom_available();
    const unsigned expanded = lab.enabled;
    const unsigned hide = S1_UI_FLAG_HIDDEN | S1_UI_FLAG_DISABLED;
    const unsigned fold = expanded && !empty ? 0 : hide;

    items[DAILY_CACHE].u.action.btn_text = requested.fine ? "33³ .L33" : "17³ .S1L";
    items[DAILY_CACHE + 1].label = empty ? "胶片预设包|Film Pack" : "日常缓存|Daily Cache";
    for (unsigned i = 0; i < SLOW; ++i) {
        unsigned flags = items[i].flags & ~hide;
        if (empty && (i <= DAILY_CACHE || i > CACHE_PAGE))
            flags |= i < 2 ? S1_UI_FLAG_DISABLED : hide;
        items[i].flags = flags;
    }
    S1UiItem *slow_row = items + SLOW;
    slow_row->label = !expanded ? FO_SLOW_LABEL : offline ? "Optical Lab (Slow)" :
                      "光学冲印 · 慢速|Optical Lab (Slow)";
    slow_row->u.action.btn_text = !expanded ? "OFF" : offline ? "ON" : "已展开|Controls";
    slow_row->flags = S1_UI_FLAG_LOCAL | (!expanded && offline ? S1_UI_FLAG_CONFIRM : 0) |
                      (empty ? hide : 0);
    for (unsigned i = SLOW + 1; i < LEASE; ++i) items[i].flags = fold;
    for (unsigned i = 0; i < extra_page.count; ++i) extra_rows[i].flags = fold;

    items[LEASE].flags = offline ? fold : 0;
    items[LAST].flags = items[LEASE].flags | S1_UI_FLAG_LOCAL | S1_UI_FLAG_CONFIRM;
    if (offline) {
        items[LEASE].label = "单张租约|Frame Lease";
        items[LAST].label = "单张冲印|Darkroom Develop";
        items[LAST].u.action.btn_text = "预览|Preview";
        items[LAST].u.action.ctx = FO_ENABLE_PROMPT;
    } else {
        items[LEASE].label = "快门冲印状态|Shutter status";
        items[LAST].label = "下张快门冲印|Develop next shot";
        items[LAST].u.action.btn_text = "预热并预约 / 取消|Warm & arm / cancel";
        items[LAST].u.action.ctx = "仅下张普通快门，冲印较慢；BACK 返回|One ordinary shot. Slow; BACK to cancel.";
    }
    /* Never request spectral batches from an OFF or replacement pack. */
    if (fold) warm_depth = 0;
    cache_rows[4].flags = cache_rows[1].flags = fold;
    cache_rows[3].flags = empty ? S1_UI_FLAG_DISABLED : 0;
    cache_rows[3].label = expanded ? "预热光学配方|Warm optical recipe" : "预热日常 33³|Warm Daily 33³";
    cache_rows[3].u.action.btn_text = __atomic_load_n(&custom_progress, __ATOMIC_ACQUIRE) ?
        "进行中|Working" : expanded ? "开始|Start" : "33³ .L33";
}
