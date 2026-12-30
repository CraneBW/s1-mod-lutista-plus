/* MC892 external scene. Use the release key filter and the actual LUT
 * and TOOLS menus, not the monitor or LUT setters. */
enum { FILM_UP=4, FILM_DOWN=8, FILM_SET=16, FILM_HALF=256, FULL=512 };

static const S1UiItem *film_focus(const char *name)
{
    const S1UiItem *items[64];
    unsigned n=host->items(items,64), pos=0;
    while (pos<n && !eq(items[pos]->label,name)) ++pos;
    if (pos==n) fail(__LINE__,name);
    for (unsigned i=0; host->cursor()!=pos; ++i) {
        REQUIRE(i<n);
        scene_key(0,host->cursor()<pos ? FILM_DOWN : FILM_UP);
    }
    return items[pos];
}

static void film_pick(const S1UiItem *item, const char *value, const char *frame)
{
    scene_key(0,FILM_SET);
    for (unsigned i=0; i<host->count(item); ++i) {
        uint16_t cursor;
        char text[96];
        REQUIRE(host->picker(&cursor)==item);
        host->choice(item,cursor,text,sizeof text);
        out("choice: "); out(text); out("\n");
        if (eq(text,value)) {
            if (frame) scene_frame(frame,alt_swap,0);
            scene_key(0,FILM_SET);
            return;
        }
        scene_key(0,FILM_DOWN);
    }
    fail(__LINE__,value);
}

#include "film_monitor_guest.h"
#include "film_photo_guest.h"

/* Read-only observations from the matched release ELFs (color.py).
 * Record the unshaped creative bank, not the monitor's output bank. */
static void view(const char *name)
{
    const uint16_t *src=s1_sdk_avio_get_lower_table(api,W(MON_HANDLE));
    metric("monitor owner=",W(AVIO_OWNER));
    metric("monitor tag=",H(AMBIENT_TAG));
    metric("monitor generation=",W(PHOTO_GEN));
    metric("monitor source=",src ? crc32((const uint8_t *)src,S1_AVIO_BEEF9_BYTES) : 0);
    scene_frame(name,main_swap,0);
}

static void live(void)
{
    unsigned io=fs_ops;
    scene_key(0,FILM_HALF);
    REQUIRE(host->state->mode==S1_UI_MODE_CLOSED && fs_ops==io);
    lv_turn(14);
}

static void dial(int tv)
{
    lv_dials(tv,1024,5);
    lv_turn(12);
}

static void preview(int on)
{
    film_focus("流畅取景|Smooth Live View");
    scene_key(0,FILM_SET);
    const S1UiItem *it=film_focus("环境光预览|Ambient preview");
    film_pick(it,on ? "相对参考|Relative" : "关闭|Off",0);
    scene_key(0,MON_BACK);
    live();
}

/* Same guarded, pre-encode NV16 job and native BL as the suite's film
 * fixture. Compare every byte in guest RAM, including guards and pitch.
 * Use a separate area of the fixture's synthetic photo buffers. */
static void shot(unsigned active, int compare)
{
    uint8_t *ref=photo_blob+PHOTO_BYTES;
    film_photo_seed();
    if (!active) memcpy(ref,photo_blob,PHOTO_BYTES);
    uint32_t args[0xd0/4]={1,(uintptr_t)photo_y+0x80000000u,(uintptr_t)photo_c+0x80000000u};
    args[0x20/4]=PHOTO_W; args[0x24/4]=PHOTO_H;
    args[0x28/4]=args[0x2c/4]=PHOTO_PITCH;
    args[0x48/4]=1; args[0x74/4]=8000000;
    S1PhotoStats a,b;
    api->photo_get_stats(&a);
    unsigned io=fs_ops, sent=submits, gen=W(PHOTO_GEN);
    uint16_t tag=H(AMBIENT_TAG);
    REQUIRE(a.hooks_installed && a.active_count==active);
    lv_key_packet(FULL,FULL,0);
    lv_key_packet(0,0,FULL);
    REQUIRE(H(AMBIENT_TAG)==tag && W(PHOTO_GEN)==gen);
    __asm__ volatile("cpsie i" ::: "memory");
    unsigned rc=film_cdu(args);
    __asm__ volatile("cpsid i" ::: "memory");
    api->photo_get_stats(&b);
    REQUIRE(rc==0x12f && b.active_count==active && b.cdu_calls-a.cdu_calls==active &&
            b.bakes_run-a.bakes_run==active && fs_ops==io && submits==sent && !kv_writes &&
            W(PHOTO_GEN)==gen);
    metric("monitor photo active=",b.active_count);
    metric("monitor photo tag=",tag);
    metric("monitor photo CRC=",crc32(photo_blob,PHOTO_BYTES));
    if (compare) {
        for (unsigned i=0; i<PHOTO_BYTES; ++i) REQUIRE(photo_blob[i]==ref[i]);
        metric("monitor photo equal bytes=",PHOTO_BYTES);
    } else memcpy(ref,photo_blob,PHOTO_BYTES);
    lv_turn(14);
}

/* Keep light fixed. Change only Tv relative to the zero point. Take
 * both stills at the same Tv with the same active recipe. */
static void bracket(const char *original, const char *zero, const char *minus,
                    const char *plus, const char *stable)
{
    view(original);
    shot(1,0);
    dial(256);
    scene_open();
    mon_tab(2);
    preview(1);
    view(zero);
    unsigned io=fs_ops;
    dial(512);
    view(minus);
    dial(0);
    view(plus);
    unsigned sent=submits;
    lv_turn(48);
    REQUIRE(fs_ops==io && sent==submits);
    view(stable);
    shot(1,1);
}

static void run_scene(void)
{
    lv_start();
    lv_body(18,0,0);
    lv_light(5*256,1);
    dial(0);
    REQUIRE(W(LUT_HANDLE)!=W(MON_HANDLE) && W(LUT_HANDLE)<S1_AVIO_MAX_LAYERS &&
            W(MON_HANDLE)<S1_AVIO_MAX_LAYERS);
    metric("monitor LUT handle=",W(LUT_HANDLE));
    metric("monitor TOOLS handle=",W(MON_HANDLE));
    /* Return only after the real stock BL; no JPEG hardware in this guest. */
    REQUIRE(W(0x0065e054)==0xf844f782u && H(0x0065e058)==0xf240 &&
            bl_target(0x0065e054)==(S1_FW_CDU_JPEG_ENC|1u));
    H(0x0065e058)=0xbd10;
    cache_sync(0,0);
    view("stock");
    scene_open();
    REQUIRE(!host->state->active_tab && !EXPECT_SKIN);
    scene_key(0,FILM_SET);
    const char *master="启用 LUT (监看+直出)|Enable LUT";
    const S1UiItem *enable=film_focus(master);
    REQUIRE(!*enable->u.toggle.val && !*film_focus("工作模式|Work Mode")->u.enm.val);
    film_pick(film_focus("LUT 1"),"Mono HiContrast","lut-picker");
    film_focus(master);
    scene_key(0,FILM_SET);
    REQUIRE(*enable->u.toggle.val);
    scene_turn(8);
    live();
    lv_turn(80); /* let the normal LUT activation toast expire */
    bracket("lut-original","lut-zero","lut-minus","lut-plus","lut-stable");
    unsigned io=fs_ops;
    lv_body(18,1,1);
    dial(0);
    lamp_begin();
    lamp_wait(2,2);
    view("lut-flash");
    REQUIRE(fs_ops==io);
    scene_open();
    preview(0);
    view("lut-restored");

    scene_open();
    mon_tab(0);
    film_pick(film_focus("工作模式|Work Mode"),"胶片模拟|Film Sim",0);
    film_pick(film_focus("当前胶片|Film Stock"),"Sample 17 [STD]","film-picker");
    REQUIRE(*enable->u.toggle.val);
    scene_turn(8);
    live();
    bracket("film-original","film-zero","film-minus","film-plus","film-stable");
    io=fs_ops;
    lv_key_packet(FILM_HALF,FILM_HALF,0);
    lv_turn(8);
    view("film-half");
    lv_key_packet(FILM_HALF|FULL,FULL,0);
    lv_turn(8);
    view("film-full");
    lv_key_packet(0,0,FILM_HALF|FULL);
    lv_turn(12);
    view("film-resumed");
    dial(256);
    view("film-back-zero");
    dial(0);
    REQUIRE(fs_ops==io);
    scene_open();
    mon_fc_select(1);
    live();
    view("film-fc");
    scene_open();
    mon_fc_select(0);
    mon_ei_toggle(1);
    live();
    view("film-ei-zero");
    scene_open();
    mon_ei_page();
    const S1UiItem *ei=film_focus("EI 曝光档位|EI Stops");
    REQUIRE(!*ei->u.num.val);
    scene_key(0,MON_RIGHT);
    REQUIRE(*ei->u.num.val==1);
    scene_key(0,MON_BACK);
    live();
    view("film-ei-plus");
    scene_open();
    mon_ei_toggle(0);
    live();
    view("film-return");
    lamp_wait(0,0);
    lv_body(18,0,0);
    dial(0);
    view("film-no-flash");
    /* Refuse the LCD's zero transition and three retries. Explicit
     * OFF must restore the original film even with no active monitor. */
    drop_enqueue=LV_LCD_POOL;
    dial(256);
    lv_turn(108);
    REQUIRE(declines==4);
    view("film-stalled");
    drop_enqueue=0;
    scene_open();
    preview(0);
    view("film-restored");
    io=fs_ops;
    unsigned sent=submits;
    lv_turn(64);
    REQUIRE(fs_ops==io && sent==submits);

    scene_open();
    mon_tab(0);
    film_focus(master);
    scene_key(0,FILM_SET);
    REQUIRE(!*enable->u.toggle.val);
    mon_tab(2);
    /* Compare EI against EI without a creative source. A calibrated
     * ambient display no longer has the EI film shoulder. */
    mon_ei_toggle(1);
    live();
    view("ei-only");
    scene_open();
    mon_ei_toggle(0);
    dial(256);
    preview(1);
    dial(0);
    view("ambient-only");
    shot(0,1);
    scene_open();
    mon_fc_select(1);
    live();
    view("fc-alone");
    scene_open();
    mon_fc_select(0);
    preview(0);
    view("off");
    REQUIRE(!kv_creates && !kv_writes);
}
