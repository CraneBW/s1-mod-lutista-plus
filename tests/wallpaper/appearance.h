/* MC892 application test. Inputs use the installed key filter, including
 * the shutter close. No direct appearance or navigation writes. */
enum { RIGHT=2, DOWN=8, SET=16, BACK=128, HALF=256 };
static void tap(unsigned key) { scene_key(0, key); }
static const S1UiItem *focus_row(const char *label) {
    const S1UiItem *items[32];
    unsigned count = host->items(items, 32), p = host->cursor();
    REQUIRE(p < count);
    if (!eq(items[p]->label, label)) {
        metric("wrong cursor=", p);
        metric("row count=", count);
        fail(__LINE__, label);
    }
    return items[p];
}
static void draw_loaded(char letter) {
    scene_turn(4);
    unsigned io = fs_ops;
    for (int i=0; i<9; ++i) {
        char key[]="a-1";
        key[0]=letter; key[2]='1'+i;
        scene_frame(key, main_swap, 0);
        scene_turn(1);
    }
    REQUIRE(fs_ops == io);
}
static void again(void) {
    tap(HALF);
    REQUIRE(host->state->mode == S1_UI_MODE_CLOSED);
    scene_turn(144);
    scene_open();
}
static void run_scene(void) {
#if !defined(MC892_REPLAY_TEST_KV) && !defined(MC892_EXPORT_TEST_KV)
#error "Run the appearance scene with a virtual settings export or replay"
#endif
    REQUIRE(EXPECT_SKIN);
    scene_open();
    REQUIRE(host->state->plugin_count == 5);
    for (unsigned i=0; i<5; ++i) tap(RIGHT);
    REQUIRE(eq(host->tab_title(host->state->active_tab), "CORE"));
    tap(SET); tap(SET);
    tap(DOWN); tap(DOWN);
    const S1UiItem *layout=focus_row("界面布局|Menu layout");
    REQUIRE(layout->type==S1_UI_ENUM && !*layout->u.enm.val);
    const S1UiItem *rows[12];
    REQUIRE(host->items(rows, 12)==8);
    REQUIRE(rows[7]->type == S1_UI_TOGGLE && !*rows[7]->u.toggle.val);
    REQUIRE(eq(rows[7]->label, "原厂菜单背景|Original menu background"));
#ifdef MC892_REPLAY_TEST_KV
    const S1UiItem *bg=rows[6];
    REQUIRE(eq(bg->label,"菜单背景|Menu background") && bg->type==S1_UI_ENUM);
    REQUIRE(*bg->u.enm.val==S1_BG_SHADE);
    draw_loaded('a');
    scene_frame("kept-stock",main_swap,0);
    tap(RIGHT);
    REQUIRE(*layout->u.enm.val==1 && *bg->u.enm.val==S1_BG_CLEAR);
    again();
    draw_loaded('b');
    scene_frame("kept-cine",main_swap,0);
    REQUIRE(kv_creates==0 && kv_writes==0);
#else
    draw_loaded('a');
    scene_frame("stock-config",alt_swap,0);
    tap(RIGHT);
    REQUIRE(*layout->u.enm.val == 1);
    scene_frame("next-open",main_swap,0);
    again();
    REQUIRE(focus_row("界面布局|Menu layout") == layout);
    draw_loaded('b');
    scene_frame("cine-config",alt_swap,0);
    tap(DOWN);
    const S1UiItem *bg=focus_row("菜单背景|Menu background");
    REQUIRE(bg->type==S1_UI_ENUM && *bg->u.enm.val==S1_BG_SHADE);
    tap(SET);
    REQUIRE(host->picker(0)==bg);
    scene_frame("cine-picker",alt_swap,0);
    tap(4); tap(SET);
    REQUIRE(!host->picker(0) && *bg->u.enm.val==S1_BG_CLEAR);
    scene_frame("cine-clear",main_swap,0);
    tap(SET); tap(4); tap(SET);
    REQUIRE(*bg->u.enm.val==S1_BG_OFF);
    again();
    REQUIRE(focus_row("菜单背景|Menu background")==bg);
    scene_turn(8);
    scene_frame("cine-plain",main_swap,0);
    tap(SET); tap(4); tap(SET);
    REQUIRE(*bg->u.enm.val==S1_BG_SHADE);
    again();
    draw_loaded('c');
    scene_frame("cine-background",alt_swap,0);
    tap(4);
    REQUIRE(focus_row("界面布局|Menu layout")==layout);
    tap(RIGHT);
    REQUIRE(!*layout->u.enm.val);
    again();
    draw_loaded('d');
    REQUIRE(focus_row("界面布局|Menu layout")==layout);
    scene_frame("restored",main_swap,0);
    tap(DOWN);
    REQUIRE(focus_row("菜单背景|Menu background")==bg);
    REQUIRE(*bg->u.enm.val==S1_BG_CLEAR);
    tap(SET);
    REQUIRE(host->picker(0)==bg);
    scene_frame("stock-picker",alt_swap,0);
    tap(DOWN); tap(SET);
    REQUIRE(*bg->u.enm.val==S1_BG_SHADE);
    scene_frame("stock-shade",main_swap,0);
    /* Leave both choices opposite the defaults. The last close is an
     * explicit BACK. No earlier shutter close may save settings. */
    REQUIRE(kv_creates==0 && kv_writes==0);
    tap(4);
    REQUIRE(focus_row("界面布局|Menu layout")==layout);
    tap(RIGHT);
    REQUIRE(*layout->u.enm.val==1 && *bg->u.enm.val==S1_BG_SHADE);
    tap(DOWN); tap(SET); tap(4); tap(SET);
    REQUIRE(*bg->u.enm.val==S1_BG_CLEAR);
    tap(4); tap(RIGHT);
    REQUIRE(*layout->u.enm.val==0 && *bg->u.enm.val==S1_BG_SHADE);
    tap(BACK); tap(BACK); tap(BACK);
    REQUIRE(host->state->mode == S1_UI_MODE_CLOSED && kv_creates==1 && kv_writes==1);
    scene_turn(4);
    scene_frame("leave",main_swap,0);
#endif
}
