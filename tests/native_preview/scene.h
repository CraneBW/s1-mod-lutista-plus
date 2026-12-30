/* External mc892_lutista/run.py --lv-exposure scene. The runner boots
 * the packaged plugins and checks their entries and all six tab titles.
 * This file is never included in TOOLS. */
enum { CP_RIGHT=2, CP_UP=4, CP_DOWN=8, CP_SET=16, CP_HALF=256, CP_FULL=512 };
static uint8_t cp_profile[0x1a44]; /* 55e064: size of the stock settings copy */

/* The reduced board relocates PB1/PB3 but not the main program. Restore
 * only the original option list, power defaults and lens dial table. */
static void cp_scatter(unsigned dest, unsigned len)
{
    unsigned src=W(0x1300fc), base=W(0x130100), bytes=W(0x130104);
    REQUIRE(src==0x00db50c4 && base==0x026b0000 && bytes==0x40f3c);
    REQUIRE(dest>=base && dest+len<=base+bytes && !(len&3));
    for (unsigned i=0; i<len; i+=4) {
        REQUIRE(!W(dest+i));
        W(dest+i)=W(src+(dest-base)+i);
    }
}

static void cp_setup(void)
{
    lv_start();
    REQUIRE(W(0xdbbf94)==0x01040162 && W(0xdbbf98)==0x026b6568);
    cp_scatter(W(0xdbbf98),24);
    cp_scatter(S1_VA_POFF_STATE_BASE,0x60);
    cp_scatter(0x026e6d28,0x30);
    /* Virtual lens identification, aperture limits and no aperture ring.
     * Retail input consumers from 40718a and 4bb542/550/5f2. */
    uint32_t lens[52]={1};
    lens[5]=0x7fff;
    V2(0x2889d0,512,2048);
    V2(0x4bf2c4,512,2048);
    V1(0x4bf896,1);
    FN(0x4bedc4,void (*)(unsigned,unsigned,const void *))(1,0,lens);
    REQUIRE(FN(0x4becbe,unsigned (*)(void))());
    V1(0x4e8c76,6); /* factory neutral meter input via 62e068 */
}

static void cp_camera(int tv, int av, unsigned iso, unsigned accessory,
                      unsigned silent, unsigned extra)
{
    V1(0x4e37ec,extra); /* separate SET option, 62c504 */
    lv_body(18,1,accessory);
    if (silent) V1(0x4e360c,1);
    /* The transient lv_dials() alone would leave the profile stale.
     * Use actual user dial setters, never re-apply after the plugin. */
    V1(S1_FW_SET_ISO,iso);
    V1(0x4e2ccc,av);
    V1(0x4e2e0a,tv);
    lv_light(tv+av-((int)iso-5)*256/3,1);
    lv_turn(10);
    REQUIRE(H(LV_AV)==av && (int16_t)H(LV_TV)==tv && B(S1_RAM_ISO_CODE)==iso);
    REQUIRE(FN(0x4af4ac,unsigned (*)(void))()==silent && B(LV_RX+530)==extra);
    REQUIRE(B(LV_RX+4)==(accessory ? (silent ? 5 : 6) : 4));
    memcpy(cp_profile,(const void *)0x15f000,sizeof cp_profile);
}

static void cp_check(unsigned on)
{
    REQUIRE(FN(0x4d81f4,unsigned (*)(void))()==on);
    REQUIRE(B(LV_TX+127)==on && B(LV_RX+127)==on && !(W(0x026fdf18)&3u));
    REQUIRE(lv_ae_work[136/4]==on); /* retail AE work builder, photo M */
    REQUIRE(FN(0x4e37e4,unsigned (*)(void))()==cp_profile[0xcc9]);
    REQUIRE(B(LV_RX+530)==cp_profile[0xcc9]);
    REQUIRE(FN(0x4af4ac,unsigned (*)(void))()==((cp_profile[0x8ad]>>2)&1u));
    for (unsigned i=0; i<sizeof cp_profile; ++i) {
        unsigned delta=B(0x15f000+i)^cp_profile[i];
        REQUIRE(delta==((i==0x8a9 && !on) ? 0x20u : 0u));
    }
    metric("monitor CP delivered=",on);
    metric("monitor CP extra=",B(LV_RX+530));
    metric("monitor silent=",(W(0x29041d8)>>10)&1u);
}

static void cp_key(unsigned key)
{
    unsigned io=fs_ops;
    scene_key(0,key);
    REQUIRE(fs_ops==io);
}

static void cp_select(unsigned on)
{
    /* ON here is the factory target, opposite to Smooth Live View. */
    cp_key(CP_SET);
    uint16_t cursor;
    if (host->picker(&cursor)) {
        REQUIRE(cursor==on);
        cp_key(on ? CP_UP : CP_DOWN);
        REQUIRE(host->picker(&cursor) && cursor==!on);
        cp_key(CP_SET);
    }
}

static void cp_switch(unsigned on)
{
    cp_select(on);
    REQUIRE(B(LV_RX+127)!=on && FN(0x4d81f4,unsigned (*)(void))()!=on);
    scene_turn(3); /* only scheduler turns; receiver not yet serviced */
    REQUIRE(FN(0x4d81f4,unsigned (*)(void))()==on && B(LV_TX+127)==on);
    REQUIRE(B(LV_RX+127)!=on && (W(0x026fdf18)&1u));
    metric("monitor CP in flight=",B(LV_RX+127));
    lv_turn(8);
    cp_check(on);
}

static void cp_probe(void *ctx) { (void)ctx; REQUIRE(0); }
static int cp_probe_slot(void)
{
    S1SchedId id=api->sched_add_timer(60000,cp_probe,0);
    REQUIRE(id!=S1_SCHED_INVALID_ID && api->sched_del_timer(id)==0);
    return id;
}

static void run_scene(void)
{
    cp_setup();
    int slot=cp_probe_slot();
    cp_camera(-256,1024,5,0,0,1);
    cp_check(1);
    scene_open();
    cp_key(CP_RIGHT); cp_key(CP_RIGHT); cp_key(CP_SET);
    cp_key(CP_DOWN); cp_key(CP_DOWN);
    REQUIRE(host->state->active_tab==2 && !host->state->nav_depth);
    scene_frame("tools",alt_swap,0);
    cp_key(CP_SET);
    REQUIRE(host->state->nav_depth==1);
    scene_frame("before",alt_swap,0);
    cp_switch(0);
    scene_frame("smooth",alt_swap,0);
    cp_key(CP_HALF);
    lv_turn(12);
    REQUIRE(host->state->mode==S1_UI_MODE_CLOSED);
    scene_frame("live",main_swap,0);
    cp_check(0);
    scene_open();
    cp_switch(1);
    scene_frame("restored",alt_swap,0);

    cp_camera(768,1280,8,1,0,0);
    cp_check(1);
    scene_frame("flash",alt_swap,0);
    cp_switch(0);
    scene_frame("flash-smooth",alt_swap,0);
    cp_switch(1);
    scene_frame("flash-restored",alt_swap,0);

    cp_camera(256,1024,5,1,1,1);
    cp_check(1);
    scene_frame("silent",alt_swap,0);
    cp_switch(0);
    scene_frame("silent-smooth",alt_swap,0);
    cp_switch(1);
    scene_frame("silent-restored",alt_swap,0);
    cp_key(CP_HALF);
    unsigned io=fs_ops, sent=submits;
    lv_key_packet(CP_HALF,CP_HALF,0);
    lv_key_packet(CP_HALF|CP_FULL,CP_FULL,0);
    lv_key_packet(0,0,CP_HALF|CP_FULL);
    lv_turn(60);
    REQUIRE(io==fs_ops && sent==submits);
    cp_check(1);
    scene_frame("idle",main_swap,0);
    REQUIRE(cp_probe_slot()==slot);
    scene_open();

    /* A reversal before dispatch coalesces without a write. */
    cp_select(0); cp_select(1); lv_turn(6);
    cp_check(1);
    REQUIRE(cp_probe_slot()==slot);
    scene_frame("coalesced",alt_swap,0);

    /* In flight: avoid a second command until the first reaches RX. */
    cp_select(0); scene_turn(3);
    REQUIRE(!B(LV_TX+127) && B(LV_RX+127));
    cp_select(1); scene_turn(4);
    REQUIRE(!B(LV_TX+127) && B(LV_RX+127));
    lv_turn(10);
    cp_check(1);
    scene_frame("reversed",alt_swap,0);

    /* One in-flight command, no receiver turns until after the deadline. */
    cp_select(0); scene_turn(69);
    REQUIRE(!B(LV_TX+127) && B(LV_RX+127));
    REQUIRE(cp_probe_slot()==slot);
    lv_turn(3);
    cp_check(0);
    scene_frame("late",alt_swap,0);
    cp_select(0); lv_turn(6); /* explicit retry, already delivered */
    cp_switch(1);
    lv_turn(180);
    scene_frame("recovered",alt_swap,0);

    /* The real native function-key handler, not an edit to pref or RX. */
    cp_switch(0);
    cp_key(CP_HALF); lv_turn(10);
    REQUIRE(FN(0x3fdd96,unsigned (*)(unsigned))(0xb4)==1);
    lv_turn(20);
    cp_check(1);
    scene_open();
    REQUIRE(cp_probe_slot()==slot);
    scene_frame("manual",alt_swap,0);

    /* Full shutter arrives after the choice but before the first turn. */
    cp_select(0);
    io=fs_ops;
    lv_key_packet(CP_HALF,CP_HALF,0);
    lv_key_packet(CP_HALF|CP_FULL,CP_FULL,0);
    lv_turn(72); cp_check(1);  /* No setter during capture or the old timeout. */
    lv_key_packet(0,0,CP_HALF|CP_FULL);
    lv_turn(9); cp_check(0);
    REQUIRE(io==fs_ops);
    scene_open();
    scene_frame("shutter",alt_swap,0);

    /* Reverse transition, using the exact body dials in the field receipt.
     * Preserve silent and keep the received flash command at 5. */
    cp_switch(1);
    V1(0x4e360c,0); /* Return through the OEM silent-mode setter before changing profiles. */
    lv_turn(8);
    cp_camera(1792,1196,22,1,1,0);
    cp_switch(0);
    cp_select(1);
    io=fs_ops;
    lv_key_packet(CP_HALF,CP_HALF,0); lv_turn(7); cp_check(0);
    lv_key_packet(0,0,CP_HALF); lv_turn(12); cp_check(1);
    REQUIRE(io==fs_ops && cp_probe_slot()==slot);
    scene_open();
    scene_frame("released",alt_swap,0);

    /* An OEM live ISO/Av/Tv override differs from the saved dial bank. */
    lv_dials(171,1280,8); lv_turn(6);
    scene_frame("transient",alt_swap,0);
    cp_select(0); lv_turn(72);
    cp_check(1);
    REQUIRE(cp_probe_slot()==slot);
    scene_frame("unsafe",alt_swap,0);

    /* A queued request is not a power-off action. Stop at core teardown. */
    cp_select(0);
    REQUIRE(cp_probe_slot()!=slot && bl_target(S1_SITE_DRAM_SLEEP_PRE)!=(S1_FW_GET_CORE_ID|1u));
    io=fs_ops;
    LINK(S1_SITE_DRAM_SLEEP_PRE,unsigned (*)(void))();
    REQUIRE(!api->hook_active_count() && !env->loaded && !cs->magic);
    REQUIRE(bl_target(S1_SITE_DRAM_SLEEP_PRE)==(S1_FW_GET_CORE_ID|1u) && fs_ops==io);
    cp_check(1);
    metric("monitor CP teardown=",1);
}
