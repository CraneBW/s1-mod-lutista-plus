/* One input model for both renderers. Only the three float pickers use
 * filtered ranks. Main menu, KV and composition always retain raw indices. */
static int filter_favorites;
static const S1UiItem *bar_lut, *bar_film;
static S1UiItem bar_mode;
static int32_t bar_value;

/* Source indices are stable even when a row is hidden. Only project a
 * complete v2.5 descriptor; generic or older float providers pass through. */
enum { BAR_MODE=1, BAR_PRESET, BAR_LUT1, BAR_STR1, BAR_LUT2, BAR_STR2 };
static void bar_bind(const S1UiPluginDesc *d)
{
    const S1UiItem *it = d->float_items;
    if (!it || !d->main_items || d->main_count != 17 || d->float_count != 9 ||
        it->type != S1_UI_TOGGLE || !it->u.toggle.val || !it->u.toggle.on_change ||
        it[BAR_MODE].type != S1_UI_ENUM || !it[BAR_MODE].u.enm.val ||
        it[BAR_MODE].u.enm.count != 2 || !it[BAR_MODE].u.enm.on_change ||
        it[BAR_STR1].type != S1_UI_INT || it[BAR_STR2].type != S1_UI_INT ||
        d->main_items[12].type != S1_UI_TOGGLE) return;
    for (unsigned i=BAR_PRESET;i<=BAR_LUT2;++i) {
        if (i == BAR_STR1) continue;
        if (it[i].type != S1_UI_PICKER || !(it[i].flags & S1_UI_FLAG_FAVORITES) ||
            !it[i].u.picker.ctx || !it[i].u.picker.val || !it[i].u.picker.get_label) return;
    }
    bar_lut = it;
}

static unsigned raw_count(const S1UiItem *it)
{
    return it->u.picker.get_count ? it->u.picker.get_count(it->u.picker.ctx) : it->u.picker.count;
}

static int marked(const S1UiItem *it, unsigned i)
{
    const S1UiFavorites *marks = it->u.picker.ctx;
    return marks && i && i <= S1_UI_FAV_CAP &&
           (marks->bits[(i-1)/8] & (1u << ((i-1)%8)));
}

static int filtered(const S1UiItem *it)
{
    return filter_favorites && (it->flags & S1_UI_FLAG_FAVORITES);
}

static int bar_rank(const S1UiItem *it)
{
    int current = *it->u.picker.val;
    if (!filtered(it)) return current;
    if (!marked(it,current)) return -1; /* Never select a different file on filter change. */
    int rank = 0;
    for (int i=1;i<current;++i) rank += !!marked(it,i);
    return rank;
}

static int raw_index(const S1UiItem *it, int rank)
{
    if (!filtered(it)) return rank;
    unsigned n = raw_count(it);
    for (unsigned i=1;i<n;++i)
        if (marked(it,i) && !rank--) return i;
    return -1;
}

static void bar_sync_mode(void)
{
    if (bar_lut && bar_film)
        bar_value = *bar_film->u.toggle.val ? 2 : *bar_lut[BAR_MODE].u.enm.val;
}

static void bar_change_mode(int32_t value)
{
    if (value == 2) {
        *bar_film->u.toggle.val = 1;
        bar_film->u.toggle.on_change(1);
    } else if (*bar_film->u.toggle.val) {
        /* Select the LUT writer synchronously, not after debounce. */
        int old = *bar_lut[BAR_MODE].u.enm.val;
        *bar_lut[BAR_MODE].u.enm.val = value;
        *bar_lut->u.toggle.val = 1;
        bar_lut->u.toggle.on_change(1);
        if (*bar_film->u.toggle.val) *bar_lut[BAR_MODE].u.enm.val = old;
    } else ui_commit_full_list_item(bar_lut+BAR_MODE,value);
    bar_sync_mode(); /* also rolls the projection back after a busy edit */
}

static void bar_attach(const S1UiPluginDesc *lut, const S1UiPage *film)
{
    static const char *const modes[] = {"自由 LUT|Free LUT","预设组|Presets","胶片模拟|Film Sim"};
    const S1UiItem *f = film->items;
    if (!bar_lut || bar_lut != lut->float_items || film->count < 16 ||
        f[0].type != S1_UI_TOGGLE || !f->u.toggle.val || !f->u.toggle.on_change ||
        (f[1].type != S1_UI_ENUM && f[1].type != S1_UI_PICKER) ||
        f[2].type != S1_UI_INT || f[3].type != S1_UI_ENUM ||
        f[5].type != S1_UI_INT) return;
    bar_film = f;
    bar_mode.type = S1_UI_ENUM;
    bar_mode.label = "模式|Mode";
    bar_mode.flags = S1_UI_FLAG_FLOAT_SET_CLOSE;
    bar_mode.u.enm.val = &bar_value;
    bar_mode.u.enm.opts = modes;
    bar_mode.u.enm.count = 3;
    bar_mode.u.enm.on_change = bar_change_mode;
    bar_sync_mode();
}

static void bar_info(S1UiQuick *q, const S1UiItem *it, unsigned action)
{
    q->mode = q->name = q->strength = q->dither = 0;
    q->favorite = q->lut = q->film = q->filtered = q->empty = 0;
    if (!bar_lut || s_ui.active_float_idx >= s_ui.plugin_count) return;
    const S1UiPluginDesc *d = s_plugins[s_ui.active_float_idx].desc;
    if (d->float_items != bar_lut) return;
    q->lut = 1;
    q->mode = bar_film ? &bar_mode : bar_lut+BAR_MODE;
    if (bar_film && bar_value == 2) {
        q->film = 1;
        q->name = bar_film+1;
        q->strength = bar_film+2;
        return;
    }
    int second = it == bar_lut+BAR_LUT2 || it == bar_lut+BAR_STR2;
    q->name = bar_lut + (*bar_lut[BAR_MODE].u.enm.val ? BAR_PRESET : second ? BAR_LUT2 : BAR_LUT1);
    q->strength = bar_lut + (second ? BAR_STR2 : BAR_STR1);
    if (q->strength->flags & S1_UI_FLAG_HIDDEN) q->strength = 0;
    q->dither = d->main_items+12;
    unsigned i = *q->name->u.picker.val;
    S1UiFavorites *marks = q->name->u.picker.ctx;
    if (action == S1_QUICK_FILTER) filter_favorites ^= 1;
    if (action == S1_QUICK_STAR && marks && i && i <= S1_UI_FAV_CAP && i < raw_count(q->name))
        marks->bits[(i-1)/8] ^= 1u << ((i-1)%8);
    q->favorite = !!marked(q->name,i);
    q->filtered = filter_favorites;
    q->empty = filter_favorites && !s1_ui_picker_count(q->name);
}
