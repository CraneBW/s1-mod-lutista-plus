/* Display-only exposure correction. No extra metering pass is scheduled.
 * The camera result and exposure settings belong to a single sample. */
#ifndef TOOLS_AMBIENT_H
#define TOOLS_AMBIENT_H
#include "tools_ambient_meter.h"
static const S1UiSkinHost *s_amb_host;
#include "tools_native_preview.h"

enum { AMB_OFF, AMB_METER, AMB_REF, AMB_COUNT };
enum { AMB_OK, AMB_NOT_M, AMB_NO_ISO, AMB_BULB, AMB_NO_LENS,
       AMB_NATIVE_CP, AMB_EI, AMB_BUSY, AMB_DIAL };
enum { AMB_PERIOD_MS = 33, AMB_HOLD_MS = 2000 };
static int32_t s_amb_mode, s_amb_float;
/* The UI value is signed milli-EV for stock sliders, the remote
 * control and KV. Snap each input to an absolute 1/48 EV position to
 * avoid accumulating rounding error over a complete dial turn. */
#ifndef S1_PREVIEW_TRIM_STEPS
#define S1_PREVIEW_TRIM_STEPS 0
#endif
_Static_assert(S1_PREVIEW_TRIM_STEPS >= -48 && S1_PREVIEW_TRIM_STEPS <= 48, "preview trim");
static int32_t s_amb_trim;
static int amb_div_round(int value, int n) {
    return (value + (value < 0 ? -n/2 : n/2))/n;
}
static int amb_steps(int milli) {
    if (milli <= -1000) return -48;
    if (milli >= 1000) return 48;
    return amb_div_round(milli*48, 1000);
}
static int amb_milli(int steps) { return amb_div_round(steps*1000, 48); }
static int s_amb_sync_failed;
static void amb_sync_controls(void);
static S1SchedId s_amb_timer = S1_SCHED_INVALID_ID;
static S1HookId s_amb_hook = S1_HOOK_INVALID_ID;
static uint32_t s_amb_listen, s_amb_lock, s_amb_epoch;
static AmbMeterReading s_amb_sample;
static uint8_t s_amb_flash, s_amb_follow_cp;
static int s_amb_ref;
static uint8_t s_amb_ref_valid, s_amb_hold, s_amb_transition, s_amb_shot;
static uint32_t s_amb_last_ms;
static int s_amb_q8, s_amb_anchor;
static const char *const k_amb_opts[AMB_COUNT] = {
    "关闭|Off", "跟随测光|Meter", "相对参考|Relative"
};

/* No spinning on either the AE or UI task. A missed frame can use the
 * previous observation; the reader never sees two different samples. */
static int amb_try_lock(void) {
    uint32_t expected = 0;
    return __atomic_compare_exchange_n(&s_amb_lock, &expected, 1u, 1,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static int amb_setting(int iso, int av, int tv) {
    /* ISO code 25 is undefined. 27/28, 31/32 and 35/36 are duplicate steps. */
    int sv = iso - 5 - (iso > 25) - (iso >= 28) - (iso >= 32) - (iso >= 36);
    return sv * 256 - 3 * (tv + av);
}

#ifndef S1_HOST_TEST
typedef int32_t (*AmbMeter)(void *, const uint8_t *, int32_t, int32_t, int32_t);
static AmbMeter s_amb_next;

/* The private solver arguments are not the camera dials. Read the
 * command frame paired with this return and never ask for a new reading. */
static int32_t amb_observe(void *ae, const uint8_t *input, int32_t x, int32_t y, int32_t z) {
    uint32_t epoch = __atomic_load_n(&s_amb_listen, __ATOMIC_ACQUIRE);
    int32_t v = s_amb_next(ae, input, x, y, z);
    AmbMeterReading snapshot;
    if (epoch && amb_meter_return(ae, input, v, &snapshot) && amb_try_lock()) {
        if (epoch == __atomic_load_n(&s_amb_listen, __ATOMIC_ACQUIRE)) {
            s_amb_sample = snapshot;
            s_amb_epoch = epoch;
        }
        __atomic_store_n(&s_amb_lock, 0u, __ATOMIC_RELEASE);
    }
    return v;
}

static int amb_subscribe(void) {
    if (s_amb_hook != S1_HOOK_INVALID_ID) return 1;
    if (!s_tools_api->hook_inline || !s_tools_api->hook_remove ||
        tf_rd32(S1_FW_STILL_METER) != S1_FP_STILL_METER_0 ||
        tf_rd32(S1_FW_STILL_METER+4) != S1_FP_STILL_METER_1 ||
        tf_rd32(S1_FW_STILL_METER+0x2cu) != S1_FP_STILL_METER_STORE ||
        tf_rd32(S1_FW_STILL_METER+0xccu) != S1_RAM_STILL_METER_Q8 ||
        tf_rd32(S1_FW_STILL_METER+0x50u) != S1_FP_STILL_METER_CLAMP)
        return 0;
    /* The SDK's code slots are monotonic. Register only on first use,
     * keep one pass-through observer until deinit across menu toggles. */
    return s_tools_api->hook_inline(S1_FW_STILL_METER, (void *)amb_observe,
              &s_amb_hook, (void **)&s_amb_next) == S1_HOOK_OK;
}

static unsigned amb_inputs(int *setting) {
    if (s_mon_enabled) return AMB_EI;
    if (tf_rd_rec_mode() != 18u) return AMB_NOT_M;
    if (tf_rd8(S1_RAM_LV_DISP_MODE) != 1u || !tf_is_rec_idle() ||
        tf_is_mf_assist() || tf_rd8(S1_RAM_ISO_DB_MODE) ||
        tf_classify_drive() == TF_DRIVE_BLOCKED) return AMB_BUSY;
    int tv = (int16_t)tf_rd16(S1_RAM_STILL_TV_Q8);
    int av = (int16_t)tf_rd16(S1_RAM_STILL_AV_Q8);
    unsigned iso = mon_hw_get_iso();
    if (tv < -1536 || tv > 3328 || tf_is_bulb()) return AMB_BULB;
    if (av < -512 || av > 3328) return AMB_NO_LENS;
    if (iso < 2 || iso == 25 || iso > 42) return AMB_NO_ISO;
    unsigned flash = tf_rd8(S1_RAM_STILL_FLASH_CMD);
    unsigned cp = (tf_rd32(S1_RAM_STILL_CP_WORK) >> 13) & 1u;
    if (tf_rd8(S1_RAM_STILL_RX) != 18u || tf_rd8(S1_RAM_STILL_RX+4) != flash ||
        tf_rd8(S1_RAM_STILL_RX+127) != cp || tf_rd8(S1_RAM_STILL_RX+128) == 1u)
        return AMB_BUSY;
    /* Effective flash commands 4 and 5 permit factory CP. With CP enabled,
     * avoid double simulation. Recognise the external-command class only
     * when both the source and the delivered command agree. */
    if (cp) {
        unsigned route = (tf_rd32(S1_VA_HW_PKT_MIRROR+0x30u) >> 18) & 7u;
        /* The unconverted branch retains codes 0..8. The external
         * translation adds 9, 10, 14 and 15. Neither implies TTL ready. */
        if (!route || flash == 4u || flash == 5u || (flash > 10u && flash != 14u && flash != 15u))
            return AMB_NATIVE_CP;
    }
    {
        /* The settings cache may be one update ahead of the consumer. */
        if ((int16_t)tf_rd16(S1_RAM_STILL_RX+572) != av ||
            (int16_t)tf_rd16(S1_RAM_STILL_RX+574) != tv ||
            tf_rd8(S1_RAM_STILL_RX+25) != iso) return AMB_DIAL;
        *setting = amb_setting((int)iso, av, tv);
    }
    if (tf_rd_rec_mode() != 18u || !tf_is_rec_idle() || iso != mon_hw_get_iso() ||
        tv != (int16_t)tf_rd16(S1_RAM_STILL_TV_Q8) ||
        av != (int16_t)tf_rd16(S1_RAM_STILL_AV_Q8)) return AMB_BUSY;
    return AMB_OK;
}
#else
/* Host tests do not supply a camera AE task. The ARM scene is authoritative. */
static int amb_subscribe(void) { return 0; }
static unsigned amb_inputs(int *setting) { (void)setting; return AMB_BUSY; }
#endif

static void amb_pause(void) {
    __atomic_store_n(&s_amb_listen, 0u, __ATOMIC_RELEASE);
}
static void amb_forget(void) {
    amb_pause();
    s_amb_hold = s_amb_transition = s_amb_shot = 0;
}

/* Continue an existing correction only across the factory still-ISO
 * selector. Leave the global key scope and factory overlay ownership alone.
 * Route 121 (WB), 123 (exposure compensation), and other modals never match. */
static int amb_in_iso(void) {
#ifndef S1_HOST_TEST
    if (tf_rd32(S1_RAM_UI_ROUTE) != 122u || tf_rd32(S1_RAM_UI_SELECTOR) != 0x1072u ||
        tf_rd32(S1_RAM_UI_MODAL) || tf_rd8(S1_RAM_LV_DISP_MODE) != 1u) return 0;
    return tf_rd32(S1_RAM_UI_SELECTOR) == 0x1072u && tf_rd32(S1_RAM_UI_ROUTE) == 122u;
#else
    return 0;
#endif
}
static uint16_t amb_exposure(unsigned kind, int shift, int delta) {
    /* amb_setting is in 1/256 thirds; the native solver is in 1/256 EV. */
    int q8 = shift + (delta + (delta < 0 ? -1 : 1)) / 3;
    if (q8 < -S1_LV_AMB_LIMIT_Q8) q8 = -S1_LV_AMB_LIMIT_Q8;
    if (q8 >  S1_LV_AMB_LIMIT_Q8) q8 =  S1_LV_AMB_LIMIT_Q8;
    int step = (3*q8 + (q8 < 0 ? -128 : 128)) / 256;
    int rem = 3*q8 - 256*step;
    if (step >= -9 && step <= 9 && rem >= -1 && rem <= 1)
        return (uint16_t)(kind + (unsigned)(step + 9));
    return (uint16_t)((kind == S1_LV_AMB_REF ? S1_LV_AMB_FINE_REF : S1_LV_AMB_FINE) +
                      (unsigned)(q8 + S1_LV_AMB_LIMIT_Q8));
}

static int amb_trim_steps(void) {
    return s_amb_mode == AMB_METER && !s_mon_enabled && !s_mon_fc_mode ? amb_steps(s_amb_trim) : 0;
}

/* Keep the raw observation and held sample unmodified. A display-only
 * trim goes into the same exposure transform before the creative LUT.
 * Never add it while colour bins or EI are judging exposure. */
static uint16_t amb_present(void) {
    int n = amb_trim_steps();
    if (!n || !s1_lv_amb_valid(s_amb_tag)) return s_amb_tag;
    int shift = amb_div_round(n*256,48);
    unsigned kind = (s_amb_tag >= S1_LV_AMB_FINE_REF ||
                     (s_amb_tag >= S1_LV_AMB_REF && s_amb_tag < S1_LV_AMB_FINE)) ?
                    S1_LV_AMB_REF : S1_LV_AMB_METER;
    return amb_exposure(kind, s1_lv_amb_q8(s_amb_tag)+shift, 0);
}

static void amb_log_sample(const AmbMeterReading *reading) {
    if (!s_amb_host || s_mon_fc_mode ||
        s_amb_host->struct_size < offsetof(S1UiSkinHost, meter_receipt) +
                                  sizeof(s_amb_host->meter_receipt) ||
        !s_amb_host->meter_receipt) return;
    int n = amb_trim_steps();
    int ev = s_amb_q8 + amb_div_round(n*256,48);
    uint16_t tag = amb_exposure(S1_LV_AMB_METER, ev, 0);
    S1UiMeterReceipt r = {
        reading->at_ms, reading->tv_q8, reading->av_q8, reading->ev_q8, s1_lv_amb_q8(tag),
        reading->iso, reading->flash, mon_hw_get_style(), (int8_t)n
    };
    s_amb_host->meter_receipt(&r);
}

static void amb_trim_change(int32_t choice) {
    s_amb_trim = amb_milli(amb_steps(choice));
    if (s_amb_mode == AMB_METER && s1_lv_amb_valid(s_amb_tag)) mon_push_core();
}

static int amb_trim_zero(void *unused) {
    (void)unused;
    amb_trim_change(0);
    return 0;
}

static uint16_t amb_update(void) {
    static uint32_t session;
    int current = 0;
    unsigned screen = tf_screen_state();
    int iso_page = screen == S1_KEY_SCOPE_OTHER && amb_in_iso();
    if (!s_amb_mode || !s_amb_host || s_mon_enabled ||
        (s_amb_host->state->mode != S1_UI_MODE_CLOSED && s_amb_host->state->mode != S1_UI_MODE_FLOAT) ||
        tf_rd_rec_mode() != 18u) {
        amb_forget();
        return 0;
    }
    /* Keep the applied table across the shutter edges. We do not schedule
     * a fresh pass, churn the display queue, or trust a TTL preflash here. */
    unsigned now = tf_now_ms();
    int full = tf_is_phys_full() || s_tf.virt_shutter_on;
    int pressed = full || tf_is_phys_half();
    if (full && s_amb_hold) s_amb_shot = 1;
    if (screen != S1_KEY_SCOPE_LIVEVIEW && !iso_page) {
        /* Auto review uses playback. Clear the live layer while reviewing
         * the JPEG, but keep the last anchor briefly after a full press. */
        if (screen == S1_KEY_SCOPE_PLAYBACK && s_amb_shot &&
            now - s_amb_last_ms <= AMB_HOLD_MS) amb_pause();
        else amb_forget();
        return 0;
    }
    if (pressed) {
        amb_pause();
        return s_amb_tag;
    }
    unsigned status = amb_inputs(&current);
    if ((status == AMB_DIAL || (status == AMB_BUSY && s_amb_shot)) &&
        s_amb_transition < 3u) {
        ++s_amb_transition;
        return s_amb_tag;
    }
    s_amb_transition = 0;
    if (status != AMB_OK || (iso_page && !amb_in_iso())) {
        amb_forget();
        return 0;
    }
    if (s_amb_mode == AMB_REF) {
        if (!s_amb_ref_valid) {
            s_amb_ref = current;
            s_amb_ref_valid = 1;
        }
        return amb_exposure(S1_LV_AMB_REF,0,current - s_amb_ref);
    }
    if (!__atomic_load_n(&s_amb_listen, __ATOMIC_RELAXED)) {
        if (!++session) ++session;
        __atomic_store_n(&s_amb_listen, session, __ATOMIC_RELEASE);
    }
    unsigned flash = 0;
#ifndef S1_HOST_TEST
    flash = tf_rd8(S1_RAM_STILL_FLASH_CMD);
#endif
    if (s_amb_hold && flash != s_amb_flash) s_amb_hold = s_amb_shot = 0;
    if (amb_try_lock()) {
        AmbMeterReading reading = s_amb_sample;
        uint32_t epoch = s_amb_epoch;
        s_amb_epoch = 0u;
        __atomic_store_n(&s_amb_lock, 0u, __ATOMIC_RELEASE);
        if (epoch == session && flash == reading.flash) {
            int setting = amb_setting(reading.iso, reading.av_q8, reading.tv_q8);
            int drift = reading.ev_q8 - s_amb_q8;
            /* Suppress tiny meter noise only. Return to zero and every
             * change of the dials must reach the display immediately. */
            if (!s_amb_hold || !reading.ev_q8 || setting != s_amb_anchor ||
                drift >= 4 || drift <= -4) s_amb_q8 = reading.ev_q8;
            s_amb_hold = 1;
            s_amb_shot = 0;
            s_amb_anchor = setting;
            s_amb_flash = reading.flash;
            s_amb_last_ms = reading.at_ms;
            /* A return can land between the UI's first time read and copy. */
            now = tf_now_ms();
            if (current == setting && now - reading.at_ms <= AMB_HOLD_MS)
                amb_log_sample(&reading);
        }
    }
    /* Only bridge a temporary AE hold. Parameter deltas do not extend
     * freshness, and a change of shooting context invalidates the anchor. */
    if (!s_amb_hold || now - s_amb_last_ms > AMB_HOLD_MS) {
        s_amb_hold = s_amb_shot = 0;
        return 0;
    }
    int delta = current - s_amb_anchor;
    return amb_exposure(delta < -127 || delta > 127 ? S1_LV_AMB_REF : S1_LV_AMB_METER,
                        s_amb_q8, delta);
}

static void amb_stop(void);
static void amb_tick(void *ctx) {
    (void)ctx;
#ifndef S1_HOST_TEST
    if (tf_rd32(S1_VA_LOW_BATT_FLAG_U32) || tf_rd32(S1_VA_POFF_REASON_U32)) {
        amb_forget();
        return;
    }
#endif
    /* A native change takes precedence. With a live external flash the
     * camera can ignore the CP flag; only stop on an effective override. */
    if (native_preview_pending()) return;
    int native_cp = native_preview_read();
    if (!native_cp) s_amb_follow_cp = 1;
    if (s_amb_follow_cp && native_cp == 1 && !tf_is_phys_half() && !tf_is_phys_full()) {
        int setting;
        unsigned status = amb_inputs(&setting);
        if (status == AMB_OK) s_amb_follow_cp = 0;
        if (status == AMB_NATIVE_CP) {
            amb_stop();
            amb_sync_controls();
            mon_push_core();
            return;
        }
    }
    uint16_t next = amb_update();
    if (next == s_amb_tag && (!s1_lv_amb_valid(next) || mon_hw_get_style() == s_mon_last_style))
        return;
    s_amb_tag = next;
    mon_push_core();
}

static void amb_stop(void) {
    amb_forget();
    if (s_amb_timer != S1_SCHED_INVALID_ID) {
        s_tools_api->sched_del_timer(s_amb_timer);
        s_amb_timer = S1_SCHED_INVALID_ID;
    }
    s_amb_tag = 0;
    s_amb_follow_cp = 0;
    s_amb_ref_valid = 0;
    s_amb_mode = AMB_OFF;
}

static void amb_native_done(int on, int result) {
    s_amb_sync_failed = result != NATIVE_PREVIEW_OK ? on + 1 : 0;
    s_amb_follow_cp = !on && result == NATIVE_PREVIEW_OK;
    if (result != NATIVE_PREVIEW_OK && !on) {
        /* Never simulate twice. An external flash may already suppress
         * native CP and allow preview even if its preference is locked. */
        int setting;
        if (amb_inputs(&setting) != AMB_OK) {
            amb_stop();
            amb_sync_controls();
            mon_push_core();
        }
    }
    if (s_amb_host && s_amb_host->state->mode != S1_UI_MODE_CLOSED &&
        s_tools_api->ui_invalidate) s_tools_api->ui_invalidate();
}

static void amb_select(int32_t mode) {
    int was_on = s_amb_timer != S1_SCHED_INVALID_ID;
    uint8_t follow = s_amb_follow_cp;
    amb_stop();
    const char *err = 0;
    if (mode > AMB_OFF && mode < AMB_COUNT) {
        if (!s_amb_host || s_mon_avio_h == S1_AVIO_INVALID_HANDLE)
            err = "取景接口不可用|Preview unavailable";
        else if (mode == AMB_METER && !amb_subscribe())
            err = "无法读取测光，可选相对参考|Meter unavailable, use Relative";
        else {
            s_amb_timer = s_tools_api->sched_add_timer(AMB_PERIOD_MS, amb_tick, 0);
            if (s_amb_timer == S1_SCHED_INVALID_ID)
                err = "取景资源忙，请稍后重试|Preview busy, retry later";
            else s_amb_mode = mode;
        }
    }
    amb_sync_controls();
    mon_push_core();
    if (err) {
        if (s_tools_api->ui_show_toast) s_tools_api->ui_show_toast(err, S1_UI_TOAST_WARN);
        return;
    }
    if (was_on && s_amb_mode != AMB_OFF) s_amb_follow_cp = follow;
    /* Also honour an explicit re-selection after an earlier busy reply. */
    if (!s_amb_mode || !was_on || native_preview_read() != 0) {
        int on = s_amb_mode == AMB_OFF;
        int rc = native_preview_request(on, amb_native_done);
        if (rc) amb_native_done(on, rc);
    }
}

static void amb_init(int deinit_ok) {
    s_amb_host = 0;
    s_amb_sync_failed = 0;
    s_amb_tag = 0;
    s_amb_mode = AMB_OFF;
    s_amb_timer = S1_SCHED_INVALID_ID;
    s_amb_hook = S1_HOOK_INVALID_ID;
    amb_forget();
    amb_sync_controls();
    if (!deinit_ok || !s_tools_api->key_get_screen_state || !s_tools_api->sched_add_timer ||
        !s_tools_api->sched_del_timer || !S1_SKIN_SDK_HAS(s_tools_api, ui_skin_host)) return;
    const S1UiSkinSdk *sdk = (const S1UiSkinSdk *)s_tools_api;
    const S1UiSkinHost *host = sdk->ui_skin_host ? sdk->ui_skin_host() : 0;
    if (host && host->abi_version == S1_UI_SKIN_ABI && host->state)
        s_amb_host = host;
}

static void amb_deinit(void) {
    native_preview_cancel();
    amb_stop();
    if (s_amb_hook != S1_HOOK_INVALID_ID) {
        (void)s_tools_api->hook_remove(s_amb_hook);
        s_amb_hook = S1_HOOK_INVALID_ID;
    }
    s_amb_host = 0;
}

static int amb_zero(void *ctx) {
    (void)ctx;
    if (s_amb_mode == AMB_REF) {
        s_amb_ref_valid = 0;
        if (s_tools_api->ui_invalidate) s_tools_api->ui_invalidate();
    }
    return 0;
}

static void amb_float_change(int32_t value) {
    s_amb_float = !!value;
    tools_sync_mon_float_visibility();
}

static void amb_summary(char *buf, uint32_t cap) {
    mon_app(buf, 0, cap, k_amb_opts[s_amb_mode]);
}
static void amb_status(char *buf, uint32_t cap) {
    static const char *const tips[] = {
        "M 档，固定 ISO|M, fixed ISO", "请切到 M 档|Select M", "请用固定 ISO|Use fixed ISO",
        "不支持 B 门|Bulb unavailable", "未读到光圈|No aperture",
        "请关恒定预览|Turn off Constant Preview", "EI 优先|EI takes priority",
        "拍照取景中生效|Photo live view", "参数更新中|Updating"
    };
    int x = 0;
    if (!s_amb_host || s_mon_avio_h == S1_AVIO_INVALID_HANDLE) {
        mon_app(buf, 0, cap, "取景接口不可用|Preview unavailable");
        return;
    }
    unsigned status = amb_inputs(&x);
    if (status == AMB_NATIVE_CP && !s_amb_mode) status = AMB_OK;
    if (status == AMB_OK && s_amb_mode == AMB_REF && !s_amb_ref_valid)
        mon_app(buf, 0, cap, "回到取景后设零点|Zero on return to LV");
    else mon_app(buf, 0, cap, tips[status]);
}
static void amb_constant(char *buf, uint32_t cap) {
    int state = native_preview_read();
    mon_app(buf, 0, cap, native_preview_pending() ? "切换中|Switching" :
            state < 0 ? "未确认|Unconfirmed" :
            s_amb_sync_failed && state != s_amb_sync_failed - 1 ?
                (state ? "开，未同步|On, not synced" : "关，未同步|Off, not synced") :
            state ? "开|On" : "关|Off");
}
static void amb_help(char *buf, uint32_t cap) {
    mon_app(buf, 0, cap, "只预览环境光，最多 ±6 EV|Ambient only, up to ±6 EV");
}

static S1UiItem k_amb_items[] = {
    { .label="环境光预览|Ambient preview", .type=S1_UI_ENUM,
      .u.enm={ &s_amb_mode, k_amb_opts, AMB_COUNT, amb_select } },
    { .label="取景校准|Preview Trim", .type=S1_UI_INT,
      .flags=S1_UI_FLAG_PERSIST, .persist_id=30u,
      .u.num={ &s_amb_trim, -1000, 1000, 21, 8, 3, "EV", amb_trim_change } },
    { .label="校准归零|Reset trim", .type=S1_UI_ACTION,
      .u.action={ "0 EV", amb_trim_zero, 0 } },
    { .label="恒定预览|Constant Preview", .type=S1_UI_INFO, .u.info={ 500, amb_constant } },
    { .label="机身状态|Camera", .type=S1_UI_INFO, .u.info={ 500, amb_status } },
    { .label="闪光拍照|With flash", .type=S1_UI_INFO, .u.info={ 0, amb_help } },
    { .label="加入工具浮窗|Show in Tools Float", .type=S1_UI_TOGGLE,
      .flags=S1_UI_FLAG_PERSIST, .persist_id=26u, .u.toggle={ &s_amb_float, amb_float_change } },
    { .label="相对参考零点|Relative reference", .type=S1_UI_ACTION,
      .flags=S1_UI_FLAG_DISABLED, .u.action={ "重设|Reset", amb_zero, 0 } }
};

static void amb_sync_controls(void) {
    tools_sync_mon_float_visibility();
    k_amb_items[sizeof(k_amb_items)/sizeof(k_amb_items[0])-1].flags =
        s_amb_mode == AMB_REF ? 0 : S1_UI_FLAG_DISABLED;
}
static const S1UiPage k_amb_page = {
    .title="流畅取景|Smooth Live View", .items=k_amb_items,
    .count=sizeof(k_amb_items)/sizeof(k_amb_items[0])
};
#endif
