/* TOOLS.S1P Submodule 4: Live View Exposure Monitor (EI Exposure Reference + False Color).
 *
 * Pure integer Zero-FPU, zero-libc, stack <= 256 B.
 * Registers a S1_AVIO_PRI_MONITOR (100) layer on Core Unified AVIO 9^3 (0xBEEF) arbiter:
 *   - Higher priority than LUT.S1P (S1_AVIO_PRI_LUT = 50), so Exposure Monitor cleanly
 *     overrides LUT without hook conflicts and automatically falls back to LUT (or stock)
 *     when disabled or unloaded.
 *   - Composes over any active lower-priority AVIO layer (via s1_sdk_avio_get_lower_table)
 *     and re-composes automatically via on_lower_change when the user switches LUTs!
 *   - Supports simultaneous EI + False Color in a single 729-node 9^3 pass:
 *       Step 1: EI display brightness gain 2^(thirds/3) around black level (0 or 16)
 *       Step 2: 6-band Rec.709 False Color mapping on EI-adjusted luma Y
 *   - Drives Core's Live View bottom status/legend bar (default ON, toggleable, hidden
 *     during Menu / Quick Float).
 *   - Strictly decoupled from LUT.S1P: works identically even if LUT.S1P is disabled.
 */
#ifndef TOOLS_MONITOR_H
#define TOOLS_MONITOR_H

#include <stdint.h>
#include "s1_ui_skin_abi.h"

#define MON_EI_BASE_COUNT 3u
#define MON_FC_MODE_COUNT 3u
#define MON_EI_MIN        (-6)
#define MON_EI_MAX        (6)

static const char *const k_mon_ei_base_opts[MON_EI_BASE_COUNT] = {
    "关闭|OFF",
    "640 (低基准)|640 (Low Base)",
    "4000 (高基准)|4000 (High Base)",
};

static const char *const k_mon_fc_opts[MON_FC_MODE_COUNT] = {
    "关闭|OFF",
    "视频范围 (16-235)|Video (16-235)",
    "完整范围 (0-255)|Full (0-255)",
};

static const char *const k_mon_fc_short_opts[MON_FC_MODE_COUNT] = {
    "关闭|OFF",
    "视频|Video",
    "完整|Full",
};

/* Q20 fixed-point gain table for 2^(thirds/3), thirds in [-6..+6] (1048576 == 1.0x) */
static const uint32_t k_mon_ei_gain_q20[13] = {
    262144u,  /* -2.0 EV (0.25x) */
    330281u,  /* -1.7 EV */
    416128u,  /* -1.3 EV */
    524288u,  /* -1.0 EV (0.50x) */
    660561u,  /* -0.7 EV */
    832255u,  /* -0.3 EV */
    1048576u, /*  0.0 EV (1.00x) */
    1321123u, /* +0.3 EV */
    1664511u, /* +0.7 EV */
    2097152u, /* +1.0 EV (2.00x) */
    2642246u, /* +1.3 EV */
    3329021u, /* +1.7 EV */
    4194304u, /* +2.0 EV (4.00x) */
};

static const uint16_t k_mon_ei640_iso[13] = {
    160u, 200u, 250u, 320u, 400u, 500u, 640u, 800u, 1000u, 1250u, 1600u, 2000u, 2500u
};
static const uint16_t k_mon_ei4000_iso[13] = {
    1000u, 1250u, 1600u, 2000u, 2500u, 3200u, 4000u, 5000u, 6400u, 8000u, 10000u, 12800u, 16000u
};
static const char *const k_mon_ev_str[13] = {
    "-2.0", "-1.7", "-1.3", "-1.0", "-0.7", "-0.3", "0.0",
    "+0.3", "+0.7", "+1.0", "+1.3", "+1.7", "+2.0"
};

static int32_t      s_mon_enabled   = 0;
static int32_t      s_mon_ei_base   = 0; /* 0=OFF, 1=640, 2=4000 */
static int32_t      s_mon_ei_thirds = 0; /* -6..+6 (-2.0..+2.0 EV in 1/3 stops) */
static int32_t      s_mon_fc_mode   = 0; /* 0=OFF, 1=Video 16-235, 2=Full 0-255 */
static int32_t      s_mon_bar_en    = 1; /* Default ON per user spec */
static int32_t      s_mon_float_en  = 0; /* Default OFF: opt-in to TOOLS Quick Float */
static S1AvioHandle s_mon_avio_h    = S1_AVIO_INVALID_HANDLE;
static uint8_t      s_mon_in_sync   = 0u;

static uint16_t s_mon_beef[S1_AVIO_BEEF9_WORDS] __attribute__((aligned(64)));

static void tools_sync_mon_float_visibility(void);

static void mon_clamp_state(void) {
    s_mon_enabled  = s_mon_enabled  ? 1 : 0;
    s_mon_bar_en   = s_mon_bar_en   ? 1 : 0;
    s_mon_float_en = s_mon_float_en ? 1 : 0;
    if (s_mon_ei_base < 0 || s_mon_ei_base >= (int32_t)MON_EI_BASE_COUNT) s_mon_ei_base = 0;
    if (s_mon_ei_thirds < MON_EI_MIN) s_mon_ei_thirds = MON_EI_MIN;
    if (s_mon_ei_thirds > MON_EI_MAX) s_mon_ei_thirds = MON_EI_MAX;
    if (s_mon_fc_mode < 0 || s_mon_fc_mode >= (int32_t)MON_FC_MODE_COUNT) s_mon_fc_mode = 0;
}

static int32_t mon_scale_chan(int32_t c, int32_t black, uint32_t gain_q20) {
    int32_t v = c - black;
    if (v <= 0) return black;
    uint32_t scaled = ((uint32_t)v * gain_q20 + (1u << 19)) >> 20;
    int32_t out = (int32_t)scaled + black;
    if (out > 255) out = 255;
    return out;
}

/* Pure-integer single-pass 9^3 0xBEEF builder:
 *   optional lower-layer decode -> optional EI gain -> optional 6-band False Color -> 6-bit pack. */
static void mon_build_beef9(uint16_t *dst, const uint16_t *lower,
                            int apply_ei, int32_t ei_thirds, int32_t fc_mode) {
    int use_lower = (lower != 0 && lower[0] == 0xBEEFu) ? 1 : 0;
    int32_t ei_idx = ei_thirds + 6;
    if (ei_idx < 0) ei_idx = 0;
    if (ei_idx > 12) ei_idx = 12;
    uint32_t gain = k_mon_ei_gain_q20[ei_idx];
    int32_t black = (fc_mode == 1) ? 16 : 0;
    int32_t span  = (fc_mode == 1) ? 219 : 255;

    dst[0] = 0xBEEFu;
    dst[1] = 1u;

    for (uint32_t bi = 0u; bi < 9u; ++bi) {
        for (uint32_t gi = 0u; gi < 9u; ++gi) {
            for (uint32_t ri = 0u; ri < 9u; ++ri) {
                uint32_t slot = s1_avio_beef9_slot_off(ri, gi, bi);
                int32_t r, g, b;
                if (use_lower) {
                    uint16_t lo = lower[2u + slot * 2u];
                    uint16_t hi = lower[3u + slot * 2u];
                    uint32_t r6 = (uint32_t)(lo & 63u);
                    uint32_t b6 = (uint32_t)((lo >> 6) & 63u);
                    uint32_t g6 = (uint32_t)(((lo >> 12) & 15u) | ((hi & 3u) << 4));
                    r = (int32_t)((r6 * 255u + 31u) / 63u);
                    g = (int32_t)((g6 * 255u + 31u) / 63u);
                    b = (int32_t)((b6 * 255u + 31u) / 63u);
                } else {
                    r = (int32_t)((ri * 255u + 4u) / 8u);
                    g = (int32_t)((gi * 255u + 4u) / 8u);
                    b = (int32_t)((bi * 255u + 4u) / 8u);
                }

                if (apply_ei) {
                    r = mon_scale_chan(r, black, gain);
                    g = mon_scale_chan(g, black, gain);
                    b = mon_scale_chan(b, black, gain);
                }

                if (fc_mode != 0) {
                    int32_t y = (54 * r + 183 * g + 19 * b + 128) >> 8;
                    if (y < 0) y = 0;
                    if (y > 255) y = 255;
                    int32_t yn = y - black;
                    if (yn < 0) yn = 0;
                    int32_t level = yn * 100;
                    if (level < 5 * span) {
                        r = 0x8B; g = 0x45; b = 0xFF; /* <5%: Purple (crushed shadows) */
                    } else if (level < 15 * span) {
                        r = 0x25; g = 0x80; b = 0xFF; /* 5-15%: Blue (deep shadows) */
                    } else if (level >= 36 * span && level < 46 * span) {
                        r = 0x28; g = 0xD6; b = 0x6B; /* 36-46%: Green (18% middle gray) */
                    } else if (level >= 55 * span && level < 70 * span) {
                        r = 0xFF; g = 0x80; b = 0xB8; /* 55-70%: Pink (skin tones) */
                    } else if (level >= 98 * span) {
                        r = 0xFF; g = 0x30; b = 0x30; /* 98+%: Red (clipping) */
                    } else if (level >= 86 * span) {
                        r = 0xFF; g = 0xDA; b = 0x28; /* 86-98%: Yellow (near clip) */
                    } else {
                        r = y; g = y; b = y;          /* Neutral grayscale context */
                    }
                }

                uint32_t r6 = ((uint32_t)r * 63u + 127u) / 255u;
                uint32_t g6 = ((uint32_t)g * 63u + 127u) / 255u;
                uint32_t b6 = ((uint32_t)b * 63u + 127u) / 255u;
                dst[2u + slot * 2u] = (uint16_t)(r6 | (b6 << 6) | ((g6 & 15u) << 12));
                dst[3u + slot * 2u] = (uint16_t)(g6 >> 4);
            }
        }
    }
    for (uint32_t i = 2u + 729u * 2u; i < S1_AVIO_BEEF9_WORDS; ++i)
        dst[i] = 0u;
}

static void mon_push_core(void) {
    if (s_mon_in_sync) return;
    s_mon_in_sync = 1u;
    mon_clamp_state();

    /* 1. Bottom status / legend bar (default ON; shown when master ON + at least EI or FC active) */
    S1UiLvMonitorBar bar;
    bar.visible   = (uint8_t)((s_mon_enabled && s_mon_bar_en && (s_mon_ei_base || s_mon_fc_mode)) ? 1u : 0u);
    bar.ei_base   = (uint8_t)s_mon_ei_base;
    bar.ei_thirds = (int8_t)s_mon_ei_thirds;
    bar.fc_mode   = (uint8_t)s_mon_fc_mode;
    (void)s1_sdk_set_lv_monitor_bar(s_tools_api, &bar);

    /* 2. Core AVIO 9^3 layer (only active when visual pixel transform is actually needed!)
     *    EI 0.0 EV with False Color OFF is a pure display reference (no LUT push needed). */
    int apply_ei = (s_mon_ei_base != 0 && s_mon_ei_thirds != 0) ? 1 : 0;
    int need_avio = (s_mon_enabled && (apply_ei || s_mon_fc_mode != 0)) ? 1 : 0;
    if (s_mon_avio_h != S1_AVIO_INVALID_HANDLE) {
        if (need_avio) {
            const uint16_t *lower = s1_sdk_avio_get_lower_table(s_tools_api, s_mon_avio_h);
            mon_build_beef9(s_mon_beef, lower, apply_ei, s_mon_ei_thirds, s_mon_fc_mode);
            (void)s1_sdk_avio_set_layer(s_tools_api, s_mon_avio_h, 1, s_mon_beef);
        } else {
            (void)s1_sdk_avio_set_layer(s_tools_api, s_mon_avio_h, 0, 0);
        }
    }
    s_mon_in_sync = 0u;
}

static void mon_on_lower_change(void *ctx) {
    (void)ctx;
    int apply_ei = (s_mon_ei_base != 0 && s_mon_ei_thirds != 0) ? 1 : 0;
    if (s_mon_enabled && (apply_ei || s_mon_fc_mode != 0))
        mon_push_core();
}

static uint32_t mon_app(char *dst, uint32_t pos, uint32_t cap, const char *s) {
    if (!dst || !s || cap == 0u) return pos;
    while (*s && pos + 1u < cap) dst[pos++] = *s++;
    dst[pos] = '\0';
    return pos;
}

static uint32_t mon_app_u32(char *dst, uint32_t pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) tmp[n++] = '0';
    else while (v && n < sizeof(tmp)) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n && pos + 1u < cap) dst[pos++] = tmp[--n];
    if (cap) dst[pos] = '\0';
    return pos;
}

static uint32_t mon_fmt_ei_short(char *dst, uint32_t pos, uint32_t cap) {
    int32_t idx = s_mon_ei_thirds + 6;
    if (idx < 0) idx = 0;
    if (idx > 12) idx = 12;
    uint16_t iso = (s_mon_ei_base == 2) ? k_mon_ei4000_iso[idx] : k_mon_ei640_iso[idx];
    pos = mon_app(dst, pos, cap, "EI ");
    pos = mon_app_u32(dst, pos, cap, iso);
    if (s_mon_ei_thirds != 0) {
        pos = mon_app(dst, pos, cap, "(");
        pos = mon_app(dst, pos, cap, k_mon_ev_str[idx]);
        pos = mon_app(dst, pos, cap, ")");
    }
    return pos;
}

static void mon_fmt_settings_summary(char *buf, uint32_t cap) {
    if (!buf || cap == 0u) return;
    mon_clamp_state();
    if (!s_mon_ei_base && !s_mon_fc_mode) {
        (void)mon_app(buf, 0u, cap, "未选|None");
        return;
    }
    uint32_t p = 0u;
    if (s_mon_ei_base && s_mon_fc_mode) {
        int32_t idx = s_mon_ei_thirds + 6;
        uint16_t iso = (s_mon_ei_base == 2) ? k_mon_ei4000_iso[idx] : k_mon_ei640_iso[idx];
        p = mon_app(buf, p, cap, "EI");
        p = mon_app_u32(buf, p, cap, iso);
        p = mon_app(buf, p, cap, " / 伪色|EI");
        p = mon_app_u32(buf, p, cap, iso);
        (void)mon_app(buf, p, cap, " / FC");
        return;
    }
    if (s_mon_ei_base) {
        p = mon_fmt_ei_short(buf, p, cap);
        p = mon_app(buf, p, cap, "|");
        (void)mon_fmt_ei_short(buf, p, cap);
        return;
    }
    (void)mon_app(buf, 0u, cap, (s_mon_fc_mode == 1) ? "伪色(视频)|FC(Video)" : "伪色(完整)|FC(Full)");
}

static void mon_fmt_live_ref(char *buf, uint32_t cap) {
    if (!buf || cap == 0u) return;
    mon_clamp_state();
    if (!s_mon_enabled) {
        (void)mon_app(buf, 0u, cap, "未启用 (需开启总开关)|Inactive (Master OFF)");
        return;
    }
    if (!s_mon_ei_base && !s_mon_fc_mode) {
        (void)mon_app(buf, 0u, cap, "请选择 EI 或伪色|Select EI or False Color");
        return;
    }
    uint32_t p = 0u;
    if (s_mon_ei_base) {
        int32_t idx = s_mon_ei_thirds + 6;
        uint16_t iso = (s_mon_ei_base == 2) ? k_mon_ei4000_iso[idx] : k_mon_ei640_iso[idx];
        p = mon_app(buf, p, cap, "EI ");
        p = mon_app_u32(buf, p, cap, iso);
        p = mon_app(buf, p, cap, " (");
        p = mon_app(buf, p, cap, k_mon_ev_str[idx]);
        p = mon_app(buf, p, cap, " EV)");
    }
    if (s_mon_fc_mode) {
        if (s_mon_ei_base) p = mon_app(buf, p, cap, " + ");
        p = mon_app(buf, p, cap, (s_mon_fc_mode == 1) ? "FC 16-235" : "FC 0-255");
    }
}

static void on_mon_enabled_chg(int32_t nv) {
    s_mon_enabled = nv ? 1 : 0;
    tools_sync_mon_float_visibility();
    mon_push_core();
    if (s_mon_enabled && !s_mon_ei_base && !s_mon_fc_mode && s_tools_api && s_tools_api->ui_show_toast) {
        s_tools_api->ui_show_toast(
            "曝光监看已开启\n请在设置中选择 EI 基准或伪色|Exposure Monitor ON\nSelect EI or False Color in Settings",
            S1_UI_TOAST_INFO);
    }
}

static void on_mon_param_chg(int32_t nv) {
    (void)nv;
    tools_sync_mon_float_visibility();
    mon_push_core();
}

static void on_mon_float_en_chg(int32_t nv) {
    s_mon_float_en = nv ? 1 : 0;
    tools_sync_mon_float_visibility();
    if (s_tools_api && s_tools_api->ui_show_toast) {
        s_tools_api->ui_show_toast(
            s_mon_float_en ? "曝光监看已加入 TOOLS 快捷浮窗|Monitor Added to TOOLS Float"
                           : "曝光监看已移出 TOOLS 快捷浮窗|Monitor Removed from TOOLS Float",
            S1_UI_TOAST_INFO);
    }
}

static void mon_reset_defaults(void) {
    s_mon_enabled   = 0;
    s_mon_ei_base   = 0;
    s_mon_ei_thirds = 0;
    s_mon_fc_mode   = 0;
    s_mon_bar_en    = 1; /* Default ON */
    s_mon_float_en  = 0; /* Default OFF */
    s_mon_avio_h    = S1_AVIO_INVALID_HANDLE;
    s_mon_in_sync   = 0u;
}

static void mon_init(void) {
    if (s1_sdk_has_avio(s_tools_api)) {
        S1AvioLayerSpec spec;
        spec.priority        = S1_AVIO_PRI_MONITOR;
        spec.reserved[0]     = 0u;
        spec.reserved[1]     = 0u;
        spec.reserved[2]     = 0u;
        spec.on_lower_change = mon_on_lower_change;
        spec.ctx             = 0;
        s_mon_avio_h = s1_sdk_avio_register(s_tools_api, &spec);
    }
    tools_sync_mon_float_visibility();
    mon_push_core();
}

static void mon_on_deinit(uint32_t reason) {
    (void)reason;
    S1UiLvMonitorBar off = { 0u, 0u, 0, 0u };
    (void)s1_sdk_set_lv_monitor_bar(s_tools_api, &off);
    if (s_mon_avio_h != S1_AVIO_INVALID_HANDLE) {
        (void)s1_sdk_avio_set_layer(s_tools_api, s_mon_avio_h, 0, 0);
        (void)s1_sdk_avio_unregister(s_tools_api, s_mon_avio_h);
        s_mon_avio_h = S1_AVIO_INVALID_HANDLE;
    }
}

#endif /* TOOLS_MONITOR_H */
