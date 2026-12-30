/* DC-S1 MC892 V2.40 / TOOLS. Include after tools_trapfocus.h.
 * Explicit menu/float requests only. See docs/native_preview.md for the
 * setting transaction, readback boundary and integration contract. */
#ifndef TOOLS_NATIVE_PREVIEW_H
#define TOOLS_NATIVE_PREVIEW_H

enum {
    NATIVE_PREVIEW_OK = 0,
    NATIVE_PREVIEW_UNAVAILABLE = -1,
    NATIVE_PREVIEW_BUSY = -2,
    NATIVE_PREVIEW_REJECTED = -3,
    NATIVE_PREVIEW_TIMEOUT = -4,
    NATIVE_PREVIEW_CHANGED = -5
};
typedef void (*NativePreviewDone)(int on, int result);

#ifndef S1_HOST_TEST

enum {
    NP_SETTING = 0x9d,
    NP_DISPATCH = 0x0036fee6,
    NP_OPTIONS = 0x026b6568,
    NP_PROFILE = 0x0015f000,
    NP_PREF = NP_PROFILE + 0x8a8,
    NP_EXTRA = NP_PROFILE + 0xcc9,
    NP_LENS = 0x026d20fc,
    NP_DIAL = 0x026e6d28,
    NP_ISO_BANK = 0x02906f52,
    NP_FLASH_CHOICE = 0x02903931,
    NP_FLASH_AUX = 0x029003d8,
    NP_GET_FLASH = 0x004d89ac,
    NP_FLASH_CMD = 0x005d5b76,
    NP_TX = 0x026fcf40,
    NP_RX = S1_RAM_STILL_RX,
    NP_PENDING = 0x026fdf18,
    NP_PERIOD_MS = 26,
    NP_TIMEOUT_MS = 780,
    NP_RELEASE_MS = 8000
};

/* 4d81f4 reads bit 13. No firmware call from a formatter or key handler.
 * Report the setting received by AE, not whether the present shooting
 * conditions allow the effect (e.g. using flash can suppress the effect). */
static int np_preference(void) {
    return (tf_rd16(NP_PREF) >> 13) & 1u;
}

static int native_preview_read(void) {
    int on = np_preference();
    if (tf_rd32(0x004d81f4u) != 0x880048d9u || tf_rd32(0x004d855cu) != NP_PREF ||
        tf_rd32(0x004d81f8u) != 0x3040f3c0u ||
        !tf_rd8(NP_RX) || tf_rd8(NP_RX) != tf_rd8(NP_TX) ||
        ((tf_rd16(S1_RAM_STILL_CP_WORK) >> 13) & 1) != on ||
        tf_rd8(NP_TX + 127) != on || tf_rd8(NP_RX + 127) != on ||
        np_preference() != on) return -1;
    return on;
}

/* Check the MC892 dispatcher, both jump tables, the value check, the
 * one-bit setter and its rebuild tail. Never substitute a raw write or
 * replay a toggling Fn event on a refusal. All loads are aligned. */
static int np_supported(void) {
    static const uint32_t words[][2] = {
        {0x0036fee8, 0x000c4ff7}, {0x0036fef0, 0xf007d00c},
        {0x0036fef4, 0xb158f894}, {0x0036ff00, 0xfc9ff7fd},
        {0x0036d8a0 + 4*NP_SETTING, 0x1b0c}, {0x0036f67c, NP_OPTIONS},
        {0x0036f3b4, 0xf170782e}, {0x0036f3b8, 0xb1e0fea5},
        {0x004e0104, 0x7a40488b}, {0x004e0108, 0x00c0f3c0},
        {0x0036ff88 + 4*NP_SETTING, 0x0e4a}, {0x00370dd8, 0xf97ff16f},
        {0x0037121c, 0xfe89f212}, {0x00371220, 0xfffcf212},
        {0x004e00dc, 0x3908b510}, {0x004e00e0, 0xf360680a},
        {0x004e00e4, 0x488a324d}, {0x004e00ec, 0x3240f3c2},
        {0x004e00f0, 0xf3626801}, {0x004e00f4, 0x6001314d},
        {0x004e00f8, 0xfbc1f7db}, {0x004e0100, 0xbba1f7ff},
        {0x004e030c, NP_PREF + 8}, {0x004e0310, S1_RAM_STILL_CP_WORK + 8},
        {0x004de6e8, 0xfd84f7f9}, {0x00576dd4, 0x3740f3c7},
        {0x00307f6c, 0x2a01207f},
        /* Read-only flash selection and accessory translation in 4dd7c6. */
        {0x004de5d4, 0xf9eaf7fa}, {NP_GET_FLASH, 0x4cfeb570},
        {0x004deb04, 0xf0f77800}, {0x004deb08, 0x49bcf836},
        {0x005d5b78, 0x460e0015}, {0x00576cd0, 0xf8927187},
        {0x00576cd4, 0xf8807a88}, {0x00576cd8, 0xf6447188}
    };
    for (unsigned i = 0; i < sizeof words / sizeof words[0]; ++i)
        if (tf_rd32(words[i][0]) != words[i][1]) return 0;
    /* Bound the stock sentinel search; the stock code checks availability. */
    return tf_rd16(NP_DISPATCH) == 0xe92du && tf_rd16(0x004e00dau) == 0x498cu &&
           tf_rd16(NP_FLASH_CMD) == 0xb570u && tf_rd16(NP_OPTIONS) == 1 &&
           tf_rd16(NP_OPTIONS + 8) == 0 && tf_rd16(NP_OPTIONS + 16) == 0xffffu;
}

static int np_idle(void) {
    unsigned screen = tf_screen_state();
    /* A live shooting menu can share route 2 with playback. Only accept
     * the verified shooting record and its live rear display. */
    int menu = tf_rd32(S1_RAM_UI_ROUTE) == 2u &&
               tf_rd32(S1_RAM_UI_SELECTOR) == 0x1002u &&
               tf_rd32(0x0480d3e4u) == 0x01158b14u;
    return (screen == S1_KEY_SCOPE_LIVEVIEW || screen == S1_KEY_SCOPE_MENU || menu) &&
           !tf_rd32(S1_RAM_UI_MODAL) && tf_rd8(S1_RAM_LV_DISP_MODE) == 1 &&
           tf_is_rec_idle() && !tf_is_mf_assist() && !tf_is_bulb() &&
           !tf_is_phys_half() && !tf_is_phys_full() && !s_tf.virt_shutter_on &&
           !(tf_rd32(S1_VA_SHUTTER_STATE_U32) & 0x300u) &&
           !tf_rd32(S1_VA_LOW_BATT_FLAG_U32) && !tf_rd32(S1_VA_POFF_REASON_U32);
}

typedef struct {
    uint16_t mode, av, tv;
    uint8_t iso, flash, choice, silent, extra;
    uint8_t shutter, offset, compensation;
} NativePreviewControls;

static NativePreviewControls np_controls(void) {
    return (NativePreviewControls){
        tf_rd16(S1_VA_CAM_STATE_BASE + S1_CAM_OFF_REC_MODE_U8),
        tf_rd16(S1_RAM_STILL_AV_Q8), tf_rd16(S1_RAM_STILL_TV_Q8),
        tf_rd8(S1_RAM_ISO_CODE), tf_rd8(S1_RAM_STILL_FLASH_CMD),
        tf_rd8(NP_FLASH_CHOICE), (tf_rd16(NP_PREF + 4) >> 10) & 1u, tf_rd8(NP_EXTRA),
        tf_rd8(0x029042beu), tf_rd8(0x02906f5du), tf_rd8(0x02906f7eu)
    };
}

static int np_unchanged(const NativePreviewControls *a) {
    NativePreviewControls b = np_controls();
    return a->mode == b.mode && a->av == b.av && a->tv == b.tv && a->iso == b.iso &&
           a->flash == b.flash && a->choice == b.choice && a->silent == b.silent &&
           a->extra == b.extra && a->shutter == b.shutter &&
           a->offset == b.offset && a->compensation == b.compensation;
}

static int np_matches(unsigned group, const NativePreviewControls *c) {
    return tf_rd8(group) == (uint8_t)c->mode && tf_rd8(group + 4) == c->flash &&
           tf_rd8(group + 25) == c->iso && tf_rd8(group + 530) == c->extra &&
           tf_rd8(group + 507) == c->offset && tf_rd8(group + 584) == c->compensation &&
           tf_rd16(group + 572) == c->av && tf_rd16(group + 574) == c->tv;
}

static int np_delivered(const NativePreviewControls *c) {
    /* 576cd2..576cd6 copies 28ff950+2696 into command byte 444.
     * It can still be one after flash removal. The native Fn action and
     * menu setter recompute it. Require the current copies to agree, not
     * a guessed idle value. Never select or clear a flash setting here. */
    unsigned aux = tf_rd8(NP_FLASH_AUX);
    return aux <= 1 && tf_rd8(NP_TX+444) == aux && tf_rd8(NP_RX+444) == aux &&
           np_matches(NP_TX, c) && np_matches(NP_RX, c) &&
           tf_rd8(0x029045f5u) == c->extra &&
           ((tf_rd16(S1_RAM_STILL_CP_WORK + 4) >> 10) & 1u) == c->silent;
}

/* The setter rebuilds the entire active profile. A transient ISO/iris,
 * a stale lens or flash command, or a conflicting LV Boost preference can
 * otherwise change other controls. Do not try to repair them afterwards. */
enum { NP_OK, NP_RECEIVER, NP_SHUTTER, NP_DELIVERY, NP_MODE, NP_SENSITIVITY,
       NP_DIALS, NP_LENS_STATE, NP_OFFSET, NP_FLASH_STATE, NP_CHANGE, NP_ACK, NP_POWER };
static unsigned np_profile_blocker(const NativePreviewControls *c) {
    unsigned mode = (uint8_t)c->mode;
    unsigned bank = tf_rd8(NP_ISO_BANK);
    if ((mode != 11 && mode != 16 && mode != 17 && mode != 18) ||
        tf_rd16(NP_PROFILE + 2) != c->mode || tf_rd8(NP_RX + 128) ||
        (tf_rd8(0x029045a9u) == 1 && (tf_rd8(0x028efcaeu) & 1u)) ||
        c->extra > 1) return NP_MODE;
    if (tf_rd8(S1_RAM_ISO_DB_MODE) || bank >= 3 ||
        tf_rd8(NP_PROFILE + 0xb8d + bank) != c->iso) return NP_SENSITIVITY;
    if (tf_rd16(NP_PROFILE + 0xb58) != c->av || tf_rd16(NP_PROFILE + 0xb5c) != c->tv ||
        c->tv == 0x4000 || c->av == 0x7fff ||
        (mode == 18 && tf_rd8(NP_PROFILE + 0xb7b))) return NP_DIALS;
    /* 4becbe, 288d5a, 288ae0 and 288d32: no missing lens, ring
     * override or dial limit that could change the current Av/Tv. */
    unsigned ring = tf_rd16(NP_DIAL + 28);
    if (tf_rd8(NP_LENS) != 1 || tf_rd8(NP_LENS + 1) == 1 || !tf_rd32(NP_LENS + 72) ||
        (ring != 0x8000 && ring != 0x7fff && ring != c->av) ||
        (int16_t)c->av < (int16_t)tf_rd16(NP_DIAL + 6) ||
        (int16_t)c->av > (int16_t)tf_rd16(NP_DIAL + 8) ||
        (int16_t)c->tv < (int16_t)tf_rd16(NP_DIAL + 18) ||
        (int16_t)c->tv > (int16_t)tf_rd16(NP_DIAL + 16)) return NP_LENS_STATE;
    /* 4abd68 indexes a stored offset. A temporary adjustment is not
     * necessarily the value that would be reloaded from the profile. */
    static const uint8_t offsets[] = { 9, 7, 8, 10 };
    unsigned scale = tf_rd8(0x02903a1du);
    if (scale >= 4 || tf_rd8(NP_PROFILE + 0xbb0 + offsets[scale]) != c->offset)
        return NP_OFFSET;
    /* 4de5d4 and 4deaf4..4deb0c. Neither function selects a flash mode. */
    typedef unsigned (*Choice)(void);
    typedef unsigned (*Command)(unsigned, unsigned, unsigned);
    unsigned choice = ((Choice)(uintptr_t)(NP_GET_FLASH | 1u))();
    unsigned sw = tf_rd32(S1_VA_HW_PKT_MIRROR + 0x30);
    return choice == c->choice && ((Command)(uintptr_t)(NP_FLASH_CMD | 1u))(
           choice, (sw >> 18) & 3u, (sw >> 20) & 1u) == c->flash ? NP_OK : NP_FLASH_STATE;
}

static struct {
    S1SchedId timer;
    NativePreviewDone done;
    NativePreviewControls before;
    uint32_t start, sent_at;
    uint16_t turns;
    uint8_t target, origin, submitted, blocker, unsettled;
} s_np = { .timer = S1_SCHED_INVALID_ID };

static int native_preview_pending(void) { return s_np.timer != S1_SCHED_INVALID_ID; }

static void native_preview_cancel(void) {
    if (native_preview_pending()) s_tools_api->sched_del_timer(s_np.timer);
    s_np.timer = S1_SCHED_INVALID_ID;
    s_np.done = 0;
}

static void np_finish(int result) {
    NativePreviewDone done = s_np.done;
    int on = s_np.target;
    uint32_t now = tf_now_ms(), dt = now - s_np.start;
    if (s_amb_host && s_amb_host->struct_size >= offsetof(S1UiSkinHost, constant_receipt) +
        sizeof(s_amb_host->constant_receipt) && s_amb_host->constant_receipt) {
        S1UiConstantReceipt e = {
            now, dt > 65535u ? 65535u : dt, on, -result, s_np.blocker, s_np.submitted,
            np_preference(), (tf_rd16(S1_RAM_STILL_CP_WORK) >> 13) & 1u,
            tf_rd8(NP_TX+127), tf_rd8(NP_RX+127),
            tf_rd8(S1_RAM_LV_DISP_MODE), tf_rd8(S1_RAM_STILL_FLASH_CMD)
        };
        s_amb_host->constant_receipt(&e);
    }
    native_preview_cancel();
    if (done) done(on, result);
}

static void np_tick(void *ctx) {
    (void)ctx;
    if (!native_preview_pending()) return;
    uint32_t limit = s_np.submitted ? NP_TIMEOUT_MS : NP_RELEASE_MS;
    uint32_t since = s_np.submitted ? s_np.sent_at : s_np.start;
    if (tf_now_ms() - since >= limit || ++s_np.turns > limit / NP_PERIOD_MS)
        return np_finish(NATIVE_PREVIEW_TIMEOUT);
    if (tf_rd32(S1_VA_LOW_BATT_FLAG_U32) || tf_rd32(S1_VA_POFF_REASON_U32)) {
        s_np.blocker = NP_POWER;
        return np_finish(NATIVE_PREVIEW_BUSY);
    }

    int value = native_preview_read();
    if (s_np.submitted) {
        if (np_preference() != s_np.target || !np_unchanged(&s_np.before))
            return np_finish(NATIVE_PREVIEW_CHANGED);
        if (value == s_np.target && np_delivered(&s_np.before) &&
            native_preview_read() == value) {
            s_np.blocker = NP_OK;
            np_finish(NATIVE_PREVIEW_OK);
        }
        return; /* No second write, including on slow delivery. */
    }
    /* A shutter edge can close the UI before the first scheduled turn.
     * Park the latest explicit choice. Never run the setter on that edge. */
    if (value == s_np.target && !(tf_rd32(NP_PENDING) & 1u)) {
        s_np.blocker = NP_OK;
        return np_finish(NATIVE_PREVIEW_OK);
    }
    if (!np_idle()) {
        s_np.blocker = NP_SHUTTER;
        return;
    }
    if (value < 0 || (tf_rd32(NP_PENDING) & 1u)) {
        s_np.blocker = NP_RECEIVER;
        return;
    }
    if (value != s_np.origin) return np_finish(NATIVE_PREVIEW_CHANGED);
    if (!np_supported()) return np_finish(NATIVE_PREVIEW_UNAVAILABLE);
    s_np.before = np_controls();
    s_np.blocker = np_delivered(&s_np.before) ? np_profile_blocker(&s_np.before) : NP_DELIVERY;
    if (!s_np.blocker && (!np_unchanged(&s_np.before) || !np_idle() ||
                          native_preview_read() != value)) s_np.blocker = NP_CHANGE;
    if (s_np.blocker) {
        /* Briefly let the active dial bank and AE receiver catch up.
         * A persistent override does not grant permission to rebuild it. */
        if (++s_np.unsettled >= NP_TIMEOUT_MS / NP_PERIOD_MS) np_finish(NATIVE_PREVIEW_BUSY);
        return;
    }

    typedef unsigned (*Set)(unsigned, const uint8_t *, unsigned);
    uint8_t target = s_np.target;
    s_np.submitted = 1;
    s_np.blocker = NP_ACK;
    s_np.sent_at = tf_now_ms();
    s_np.turns = 0;
    if (((Set)(uintptr_t)(NP_DISPATCH | 1u))(NP_SETTING, &target, 1) != 0)
        np_finish(NATIVE_PREVIEW_REJECTED);
    /* Even a zero result needs a later receiver turn. */
}

/* Serialized UI actions. Last explicit choice wins. Zero means queued,
 * not applied; only the latest callback receives the terminal result. */
static int native_preview_request(int on, NativePreviewDone done) {
    if ((unsigned)on > 1 || !done || !s_tools_api ||
        !s_tools_api->sched_add_timer || !s_tools_api->sched_del_timer)
        return NATIVE_PREVIEW_UNAVAILABLE;
    if (!native_preview_pending()) {
        s_np.timer = s_tools_api->sched_add_timer(NP_PERIOD_MS, np_tick, 0);
        if (!native_preview_pending()) return NATIVE_PREVIEW_BUSY;
    } else if (on == s_np.target) {
        s_np.done = done;
        return NATIVE_PREVIEW_OK;
    }
    s_np.done = done;
    s_np.start = tf_now_ms();
    s_np.target = (uint8_t)on;
    s_np.origin = np_preference();
    s_np.submitted = s_np.turns = s_np.blocker = s_np.unsettled = 0;
    return NATIVE_PREVIEW_OK;
}

#else
/* A desktop UI test has no camera controller or receiver. */
static int native_preview_read(void) { return -1; }
static int native_preview_pending(void) { return 0; }
static void native_preview_cancel(void) {}
static int native_preview_request(int on, NativePreviewDone done) {
    (void)on; (void)done;
    return NATIVE_PREVIEW_UNAVAILABLE;
}
#endif
#endif
