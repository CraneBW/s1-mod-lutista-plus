/* TOOLS.S1P Submodule 4: Live View Exposure Monitor (Exact 1-EV Cine EI + False Color + Native ISO Lock).
 *
 * Pure integer Zero-FPU, zero-libc, stack <= 256 B.
 * Registers a S1_AVIO_PRI_MONITOR (100) layer on Core Unified AVIO 9^3 (0xBEEF) arbiter:
 *   - EI and false color share the stock signal. They mask the creative
 *     preview, without changing its recipe or its still-photo activation.
 *   - Whole EI stops (-2..+2 EV) and metered thirds (-3..+3 EV) use transfer curves
 *     automatically selected by the camera's active Photo Style:
 *       * V-Log (0x0A / 0x24)          -> Panasonic V-Log OETF/EOTF (Low 640 / High 4000)
 *       * Like2100 HLG (0x0B)          -> ITU-R BT.2100 HLG OETF/EOTF (Low 400 / High 3200)
 *       * Cinelike D / V (0x07 / 0x08) -> Gamma 2.2 + soft shoulder (Low 200 / High 1600)
 *       * Standard & others            -> Gamma 2.2 + soft shoulder (Low 100 / High 800)
 *   - Optional Auto-Lock Native ISO (default ON): saves pre-EI camera ISO (including AUTO=0),
 *     locks camera ISO via verified DC-S1 V2.40 setter 0x004F5588 to the active style's Low/High
 *     native ISO, tracks live Photo Style switches via s1_sched, and restores original ISO on
 *     disable or power-off deinit. Safety-gated against Playback, Video REC, and dB Gain mode.
 *   - Simultaneous 6-band Rec.709 False Color (Video 16-235 / Full 0-255) in one 729-node pass.
 *   - Drives Core's Live View bottom status/legend bar (default ON, toggleable, hidden in Menu/Float).
 *   - Strictly decoupled from LUT.S1P: works identically even if LUT.S1P is disabled.
 */
#ifndef TOOLS_MONITOR_H
#define TOOLS_MONITOR_H

#include <stdint.h>
#include "s1_ui_skin_abi.h"
#include "s1_fw_syms.h"

#define MON_EI_BASE_COUNT  2u /* 0=Low Native, 1=High Native */
#define MON_FLT_MODE_COUNT 3u /* Quick Float: 0=OFF, 1=Low Native, 2=High Native */
#define MON_FC_MODE_COUNT  3u
#define MON_EI_MIN         (-2)
#define MON_EI_MAX         (2)

enum {
    MON_CURVE_G22  = 0u,
    MON_CURVE_VLOG = 1u,
    MON_CURVE_HLG  = 2u,
};

/* Verified DC-S1 V2.40 ISO codes (0x00308828 TBB & 0x004F5588) */
#define MON_ISO_CODE_AUTO  0u
#define MON_ISO_CODE_100   5u
#define MON_ISO_CODE_200   8u
#define MON_ISO_CODE_400   11u
#define MON_ISO_CODE_640   13u
#define MON_ISO_CODE_800   14u
#define MON_ISO_CODE_1600  17u
#define MON_ISO_CODE_3200  20u
#define MON_ISO_CODE_4000  21u

static const char *const k_mon_ei_base_opts[MON_EI_BASE_COUNT] = {
    "低原生 (自动匹配)|Low Native (Auto)",
    "高原生 (自动匹配)|High Native (Auto)",
};

static const char *const k_mon_flt_mode_opts[MON_FLT_MODE_COUNT] = {
    "关闭|OFF",
    "低原生|Low",
    "高原生|High",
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

/* Nine 8-bit input levels per third of a stop. Integer EI stops keep
 * the original Q8 -> 8 bit rounding, including shoulder and log toe.
 * Fractional entries use the same transfer functions. No per-pixel math. */
static const uint8_t k_mon_levels[3][19][9] = {
    [MON_CURVE_G22] = {
        {  0,  12,  25,  37,  50,  62,  74,  87,  99 }, /* -3 EV */
        {  0,  14,  28,  41,  55,  69,  83,  96, 110 },
        {  0,  15,  31,  46,  61,  76,  92, 107, 122 },
        {  0,  17,  34,  51,  68,  85, 102, 119, 136 }, /* -2 EV */
        {  0,  19,  38,  57,  75,  94, 113, 132, 151 },
        {  0,  21,  42,  63,  84, 105, 126, 147, 168 },
        {  0,  23,  47,  70,  93, 116, 140, 163, 186 }, /* -1 EV */
        {  0,  26,  52,  78, 103, 129, 155, 181, 207 },
        {  0,  29,  57,  86, 115, 143, 172, 201, 230 },
        {  0,  32,  64,  96, 128, 159, 191, 223, 255 }, /* 0 EV */
        {  0,  35,  71, 106, 142, 177, 212, 244, 255 },
        {  0,  39,  79, 118, 157, 197, 236, 252, 255 },
        {  0,  44,  87, 131, 175, 218, 251, 255, 255 }, /* 1 EV */
        {  0,  49,  97, 146, 194, 241, 254, 255, 255 },
        {  0,  54, 108, 162, 216, 251, 255, 255, 255 },
        {  0,  60, 120, 180, 239, 255, 255, 255, 255 }, /* 2 EV */
        {  0,  66, 133, 199, 251, 255, 255, 255, 255 },
        {  0,  74, 148, 222, 254, 255, 255, 255, 255 },
        {  0,  82, 164, 243, 255, 255, 255, 255, 255 }, /* 3 EV */
    },
    [MON_CURVE_VLOG] = {
        {  0,  32,  37,  51,  76, 105, 136, 168, 199 }, /* -3 EV */
        {  0,  32,  38,  55,  81, 111, 142, 174, 206 },
        {  0,  32,  40,  59,  87, 117, 148, 180, 212 },
        {  0,  32,  42,  64,  92, 123, 154, 186, 218 }, /* -2 EV */
        {  0,  32,  44,  69,  98, 129, 160, 192, 224 },
        {  0,  32,  47,  74, 104, 135, 167, 198, 230 },
        {  0,  32,  51,  79, 110, 141, 173, 205, 236 }, /* -1 EV */
        {  0,  32,  55,  84, 115, 147, 179, 211, 243 },
        {  0,  32,  59,  90, 121, 153, 185, 217, 249 },
        {  0,  32,  64,  96, 128, 159, 191, 223, 255 }, /* 0 EV */
        {  0,  32,  69, 101, 134, 166, 197, 229, 255 },
        {  0,  32,  74, 107, 140, 172, 204, 235, 255 },
        {  0,  32,  79, 113, 146, 178, 210, 242, 255 }, /* 1 EV */
        {  0,  32,  84, 119, 152, 184, 216, 248, 255 },
        {  0,  32,  90, 125, 158, 190, 222, 254, 255 },
        {  0,  32,  96, 131, 164, 196, 228, 255, 255 }, /* 2 EV */
        {  0,  32, 101, 137, 170, 202, 234, 255, 255 },
        {  0,  32, 107, 143, 176, 209, 241, 255, 255 },
        {  0,  32, 113, 149, 183, 215, 247, 255, 255 }, /* 3 EV */
    },
    [MON_CURVE_HLG] = {
        {  0,  11,  23,  34,  45,  59,  80, 111, 152 }, /* -3 EV */
        {  0,  13,  25,  38,  51,  66,  90, 125, 164 },
        {  0,  14,  28,  43,  57,  75, 101, 139, 177 },
        {  0,  16,  32,  48,  64,  84, 114, 153, 188 }, /* -2 EV */
        {  0,  18,  36,  54,  72,  94, 128, 165, 200 },
        {  0,  20,  40,  60,  80, 105, 142, 177, 211 },
        {  0,  23,  45,  68,  90, 118, 155, 189, 222 }, /* -1 EV */
        {  0,  25,  51,  76, 101, 133, 167, 201, 233 },
        {  0,  28,  57,  85, 114, 146, 180, 212, 244 },
        {  0,  32,  64,  96, 128, 159, 191, 223, 255 }, /* 0 EV */
        {  0,  36,  72, 107, 142, 172, 203, 234, 255 },
        {  0,  40,  80, 120, 155, 184, 214, 245, 255 },
        {  0,  45,  90, 135, 167, 195, 225, 255, 255 }, /* 1 EV */
        {  0,  51, 101, 148, 179, 207, 236, 255, 255 },
        {  0,  57, 114, 161, 191, 218, 247, 255, 255 },
        {  0,  64, 128, 174, 203, 229, 255, 255, 255 }, /* 2 EV */
        {  0,  72, 142, 185, 214, 240, 255, 255, 255 },
        {  0,  80, 155, 197, 225, 251, 255, 255, 255 },
        {  0,  90, 167, 208, 236, 255, 255, 255, 255 }, /* 3 EV */
    },
};

static const char *const k_mon_ev_str[5] = { "-2", "-1", "0", "+1", "+2" };

#ifdef S1_HOST_TEST
typedef struct MonMockHw {
    uint8_t  fw_style;     /* 0x00=STD, 0x07=CNED, 0x08=CNEV, 0x0A=VLOG, 0x0B=HLG */
    uint8_t  iso_code;     /* 0=AUTO, 5=100, 8=200, 11=400, 13=640, 14=800, 17=1600, 20=3200, 21=4000 */
    uint8_t  db_mode;      /* 0=ISO mode, 1=dB Gain mode */
    uint8_t  disp_mode;    /* 1=LV, 2=PB */
    uint8_t  rec_busy;     /* 1=Video REC active */
    uint8_t  bad_fp;       /* 1=simulate fingerprint mismatch */
    uint32_t set_iso_calls;
} MonMockHw;
static MonMockHw *s_mon_mock = 0;
#endif

static int32_t      s_mon_enabled    = 0;
static int32_t      s_mon_ei_base    = 0; /* 0=Low Native, 1=High Native */
static int32_t      s_mon_flt_mode   = 0; /* Quick Float mirror: 0=OFF, 1=Low, 2=High */
static int32_t      s_mon_ei_ev      = 0; /* -2..+2 exact 1-EV stops */
static int32_t      s_mon_lock_iso   = 1; /* Default ON: auto-lock camera ISO to native base */
static int32_t      s_mon_fc_mode    = 0; /* 0=OFF, 1=Video 16-235, 2=Full 0-255 */
static int32_t      s_mon_bar_en      = 1; /* Default ON */
static int32_t      s_mon_float_en    = 0; /* Default OFF: opt-in EI to TOOLS Quick Float */
static int32_t      s_mon_fc_float_en = 0; /* Default OFF: opt-in False Color to TOOLS Quick Float */
static S1AvioHandle s_mon_avio_h     = S1_AVIO_INVALID_HANDLE;
static S1SchedId    s_mon_sched_id   = S1_SCHED_INVALID_ID;
static uint8_t      s_mon_in_sync    = 0u;
static uint8_t      s_mon_iso_locked = 0u;
static uint8_t      s_mon_saved_valid;
static uint8_t      s_mon_iso_sent, s_mon_iso_seen;
static int32_t      s_mon_table_key;
static uint16_t     s_amb_tag; /* display correction, never a separate legend */
static uint8_t      s_mon_saved_iso  = MON_ISO_CODE_AUTO;
static uint8_t      s_mon_iso_pending = 0u;
static uint8_t      s_mon_last_style = 0xFFu;

static uint16_t s_mon_beef[S1_AVIO_BEEF9_WORDS] __attribute__((aligned(64)));

static void tools_sync_mon_float_visibility(void);

/* --- Hardware Accessors (Host-Mockable, Fingerprint-Guarded) --- */
static uint8_t mon_hw_get_style(void) {
#ifdef S1_HOST_TEST
    return s_mon_mock ? s_mon_mock->fw_style : 0x00u;
#else
    return *(const volatile uint8_t *)(uintptr_t)S1_RAM_PHOTO_STYLE;
#endif
}

static uint8_t mon_hw_get_iso(void) {
#ifdef S1_HOST_TEST
    return s_mon_mock ? s_mon_mock->iso_code : MON_ISO_CODE_AUTO;
#else
    return *(const volatile uint8_t *)(uintptr_t)S1_RAM_ISO_CODE;
#endif
}

static int mon_hw_iso_can_touch(void) {
#ifdef S1_HOST_TEST
    if (s_mon_mock) {
        if (s_mon_mock->bad_fp || s_mon_mock->db_mode ||
            s_mon_mock->disp_mode == 2u || s_mon_mock->rec_busy)
            return 0;
    }
    return 1;
#else
    if (*(const volatile uint16_t *)(uintptr_t)S1_FW_SET_ISO != S1_FP_SET_ISO_HW0 ||
        *(const volatile uint16_t *)(uintptr_t)(S1_FW_SET_ISO + 2u) != S1_FP_SET_ISO_HW1)
        return 0;
    if (*(const volatile uint8_t *)(uintptr_t)S1_RAM_LV_DISP_MODE == 2u)
        return 0;
    if (*(const volatile uint32_t *)(uintptr_t)S1_RAM_REC_STATE != 0u ||
        *(const volatile uint32_t *)(uintptr_t)S1_RAM_REC_FLAG_A != 0u ||
        *(const volatile uint32_t *)(uintptr_t)S1_RAM_REC_FLAG_B != 0u)
        return 0;
    if (*(const volatile uint8_t *)(uintptr_t)S1_RAM_ISO_DB_MODE != 0u)
        return 0;
    return 1;
#endif
}

static void mon_hw_set_iso(uint8_t iso_code) {
#ifdef S1_HOST_TEST
    if (s_mon_mock) {
        s_mon_mock->iso_code = iso_code;
        s_mon_mock->set_iso_calls++;
    }
#else
    typedef void (*fw_set_iso_fn)(uint32_t code);
    ((fw_set_iso_fn)(uintptr_t)(S1_FW_SET_ISO | 1u))((uint32_t)iso_code);
#endif
}

/* Resolve DC-S1 Dual Native ISO & OETF curve for the active Photo Style:
 *   V-Log (0x0A/0x24): 640 / 4000, V-Log curve
 *   HLG   (0x0B)     : 400 / 3200, BT.2100 HLG curve
 *   CineD/V (07/08)  : 200 / 1600, Gamma 2.2 curve
 *   Standard & other : 100 / 800,  Gamma 2.2 curve */
static void mon_resolve_style(uint8_t fw_style, uint16_t *out_base_iso,
                              uint8_t *out_iso_code, uint8_t *out_curve) {
    uint16_t lo_iso = 100u, hi_iso = 800u;
    uint8_t  lo_cd  = MON_ISO_CODE_100, hi_cd = MON_ISO_CODE_800;
    uint8_t  curve  = MON_CURVE_G22;

    if (fw_style == 0x0Au || fw_style == 0x24u) {
        lo_iso = 640u; hi_iso = 4000u;
        lo_cd  = MON_ISO_CODE_640; hi_cd = MON_ISO_CODE_4000;
        curve  = MON_CURVE_VLOG;
    } else if (fw_style == 0x0Bu) {
        lo_iso = 400u; hi_iso = 3200u;
        lo_cd  = MON_ISO_CODE_400; hi_cd = MON_ISO_CODE_3200;
        curve  = MON_CURVE_HLG;
    } else if (fw_style == 0x07u || fw_style == 0x08u) {
        lo_iso = 200u; hi_iso = 1600u;
        lo_cd  = MON_ISO_CODE_200; hi_cd = MON_ISO_CODE_1600;
        curve  = MON_CURVE_G22;
    }

    int high = (s_mon_ei_base != 0) ? 1 : 0;
    if (out_base_iso) *out_base_iso = high ? hi_iso : lo_iso;
    if (out_iso_code) *out_iso_code = high ? hi_cd  : lo_cd;
    if (out_curve)    *out_curve    = curve;
}

static uint16_t mon_effective_ei_iso(uint8_t fw_style) {
    uint16_t base = 100u;
    mon_resolve_style(fw_style, &base, 0, 0);
    if (s_mon_ei_ev >= 0) return (uint16_t)(base << s_mon_ei_ev);
    return (uint16_t)(base >> (-s_mon_ei_ev));
}

static void mon_clamp_state(void) {
    s_mon_enabled  = s_mon_enabled  ? 1 : 0;
    s_mon_lock_iso = s_mon_lock_iso ? 1 : 0;
    s_mon_bar_en      = s_mon_bar_en      ? 1 : 0;
    s_mon_float_en    = s_mon_float_en    ? 1 : 0;
    s_mon_fc_float_en = s_mon_fc_float_en ? 1 : 0;
    if (s_mon_ei_base < 0) s_mon_ei_base = 0;
    if (s_mon_ei_base >= (int32_t)MON_EI_BASE_COUNT) s_mon_ei_base = (int32_t)MON_EI_BASE_COUNT - 1;
    if (s_mon_ei_ev < MON_EI_MIN) s_mon_ei_ev = MON_EI_MIN;
    if (s_mon_ei_ev > MON_EI_MAX) s_mon_ei_ev = MON_EI_MAX;
    if (s_mon_fc_mode < 0 || s_mon_fc_mode >= (int32_t)MON_FC_MODE_COUNT) s_mon_fc_mode = 0;
    s_mon_flt_mode = s_mon_enabled ? (s_mon_ei_base ? 2 : 1) : 0;
}

/* Quantize nine input levels once. No sampling of another plugin's
 * preview, including when EI and false color are enabled together. */
typedef uint32_t MonWord __attribute__((may_alias));
#define MON_CH6(x) (((x) * 63u + 127u) / 255u)
#define MON_RGB6(r,g,b) (MON_CH6(r) | (MON_CH6(b) << 6) | (MON_CH6(g) << 12))

static uint32_t mon_false_color(int y, int black, int span) {
    int level = (y - black) * 100;
    if (level < 5 * span)       return MON_RGB6(0x8B, 0x45, 0xFF);
    if (level < 15 * span)      return MON_RGB6(0x25, 0x80, 0xFF);
    if (level >= 98 * span)     return MON_RGB6(0xFF, 0x30, 0x30);
    if (level >= 86 * span)     return MON_RGB6(0xFF, 0xDA, 0x28);
    if (level >= 36 * span && level < 46 * span) return MON_RGB6(0x28, 0xD6, 0x6B);
    if (level >= 55 * span && level < 70 * span) return MON_RGB6(0xFF, 0x80, 0xB8);
    return MON_CH6((unsigned)y) * 0x1041u;
}

/* Nine input knots, recomputed only for a new display request. The
 * layer holds the pointer for composition with LUT/film after this call,
 * so leave its current buffer untouched until publication succeeds. */
static uint8_t s_amb_knots[2][9], s_amb_bank;

static void mon_ambient_levels(uint8_t out[9], uint8_t curve, int q8) {
    /* round(8192 * 2^((i-24)/(4*2.2))) on quarter-stop boundaries.
     * Interpolate the gain, then clip each knot. The EI shoulder and
     * shutter/photo pipeline are intentionally left alone. */
    static const uint16_t gain[49] = {
        1237, 1338, 1448, 1567, 1695, 1834, 1984,
        2147, 2323, 2513, 2719, 2942, 3183, 3444,
        3727, 4032, 4362, 4720, 5107, 5525, 5978,
        6468, 6998, 7572, 8192, 8863, 9590, 10376,
        11226, 12146, 13141, 14218, 15383, 16644, 18008,
        19484, 21081, 22808, 24678, 26700, 28888, 31255,
        33817, 36588, 39587, 42831, 46341, 50139, 54248
    };
    if (curve == MON_CURVE_G22) {
        unsigned x = (unsigned)(q8 + S1_LV_AMB_LIMIT_Q8), i = x >> 6, u = x & 63u;
        unsigned g = i == 48u ? gain[48] : (gain[i]*(64-u) + gain[i+1]*u + 32u) >> 6;
        for (unsigned k=0; k<9; ++k) {
            /* The LCD grid has 32-code intervals and ends at 255.
             * A clipped segment bends below the intended highlight knee.
             * Fit only its last unsaturated knot, holding the adjacent
             * nodes fixed. For a crossing t, the least-squares increment
             * is (white-y) * (1-t) * (2-t) / 4. Do not adjust FC bins. */
            unsigned y = g * (k == 8 ? 255u : 32u*k);
            unsigned white = 255u << 13;
            if (k && k < 8 && y < white && !s_mon_fc_mode) {
                unsigned span = g * (k == 7 ? 31u : 32u);
                unsigned rem = white - y;
                if (rem < span) {
                    unsigned t = (rem << 8) / span;
                    unsigned inc = (rem * (256u-t) + 512u) >> 10;
                    y += (inc * (512u-t) + 128u) >> 8;
                }
            }
            out[k] = y >= white ? 255u : (y + 4096u) >> 13;
        }
        return;
    }
    /* V-Log and HLG: interpolate the existing camera-space curves. For
     * wider offsets apply the residual to the signed three-stop curve. */
    const uint8_t *edge = 0;
    if (q8 < -768) { edge = k_mon_levels[curve][0]; q8 += 768; }
    if (q8 >  768) { edge = k_mon_levels[curve][18]; q8 -= 768; }
    unsigned x = 3u*(unsigned)(q8+768), i = x >> 8, u = x & 255u;
    const uint8_t *lo = k_mon_levels[curve][i], *hi = k_mon_levels[curve][i+(u != 0)];
    for (unsigned k=0; k<9; ++k) {
        unsigned v = (lo[k]*(256-u) + hi[k]*u + 128u) >> 8;
        if (edge && v < 255u) {
            unsigned idx = 8u*v/255u, mix = 8u*v - 255u*idx;
            v = (edge[idx]*(255u-mix) + edge[idx+1]*mix + 127u)/255u;
        } else if (edge) v = edge[8];
        out[k] = v;
    }
}

/* Stream little-endian R6 B6 G6 words in the hardware octant order.
 * Within an octant the 4^3 interior precedes the three faces, three
 * edges and corner at index 8. Only even coordinates have that endpoint.
 * This is the inverse traversal of s1_avio_beef9_slot_off(). */
static void mon_build_beef9(uint16_t *dst, const uint8_t l[9], int32_t fc_mode) {
    static const uint8_t boundary[8] = { 0, 4, 2, 1, 6, 5, 3, 7 };
    uint16_t q[9];
    for (unsigned i=0; i<9; ++i) q[i] = MON_CH6(l[i]);
    /* One 1 KiB palette per active range, shared by all exposure levels. */
    static uint32_t palette[256];
    static int cached_range;
    if (fc_mode && fc_mode != cached_range) {
        int black = fc_mode == 1 ? 16 : 0;
        int span = fc_mode == 1 ? 219 : 255;
        for (int y=0; y<256; ++y) palette[y] = mon_false_color(y, black, span);
        cached_range = fc_mode;
    }
    dst[0] = 0xBEEFu;
    dst[1] = 1u;
    MonWord *out = (MonWord *)(void *)(dst + 2);
    for (unsigned oct=0; oct<8; ++oct) {
        unsigned ro = oct & 1;
        for (unsigned k=0; k<8; ++k) {
            unsigned face = boundary[k];
            if (oct & face) continue;
            unsigned g0 = (face & 4) ? 8 : (oct >> 2);
            unsigned b0 = (face & 2) ? 8 : ((oct >> 1) & 1);
            for (unsigned g=g0; g<(g0==8 ? 9u : 8u); g+=2) {
                for (unsigned b=b0; b<(b0==8 ? 9u : 8u); b+=2) {
                    if (fc_mode) {
                        int gb = 183*l[g] + 19*l[b] + 128;
                        unsigned r0 = (face & 1) ? 8 : ro;
                        for (unsigned r=r0; r<(r0==8 ? 9u : 8u); r+=2)
                            *out++ = palette[(gb + 54*l[r]) >> 8];
                    } else {
                        unsigned gb = (q[g] << 12) | (q[b] << 6);
                        if (face & 1) *out++ = gb | q[8];
                        else {
                            *out++ = gb | q[ro];
                            *out++ = gb | q[ro+2];
                            *out++ = gb | q[ro+4];
                            *out++ = gb | q[ro+6];
                        }
                    }
                }
            }
        }
    }
    for (unsigned i=2u+729u*2u; i<S1_AVIO_BEEF9_WORDS; ++i) dst[i] = 0u;
}
#undef MON_RGB6
#undef MON_CH6

static void mon_sync_native_iso(uint8_t fw_style) {
    int want = s_mon_enabled && s_mon_lock_iso;
    s_mon_iso_locked = 0u;
    s_mon_iso_pending = 0u;
    if (!want && !s_mon_saved_valid) return;
    if (!mon_hw_iso_can_touch()) {
        s_mon_iso_pending = 1u;
        return;
    }
    uint8_t current = mon_hw_get_iso();
    if (!want) {
        if (current != s_mon_saved_iso) mon_hw_set_iso(s_mon_saved_iso);
        s_mon_iso_sent = s_mon_saved_valid = 0u;
        return;
    }
    if (!s_mon_saved_valid) {
        s_mon_saved_iso = current;
        s_mon_saved_valid = 1u;
    }
    uint8_t target;
    mon_resolve_style(fw_style, 0, &target, 0);
    /* A request may be deferred or declined. Do not keep sending it from
     * every EV key and timer tick while the same readback is pending. */
    if (current != target && (s_mon_iso_sent != target || s_mon_iso_seen != current)) {
        s_mon_iso_sent = target;
        s_mon_iso_seen = current;
        mon_hw_set_iso(target);
        current = mon_hw_get_iso();
    }
    if (current == target) {
        s_mon_iso_sent = 0u;
        s_mon_iso_locked = 1u;
    }
}

static void mon_sched_tick(void *ctx);

static void mon_schedule(void) {
    if (!s_tools_api || !s_tools_api->sched_add_timer || !s_tools_api->sched_del_timer) return;
    if (s_mon_enabled || s_mon_iso_pending) {
        if (s_mon_sched_id == S1_SCHED_INVALID_ID)
            s_mon_sched_id = s_tools_api->sched_add_timer(250u, mon_sched_tick, 0);
    } else if (s_mon_sched_id != S1_SCHED_INVALID_ID) {
        (void)s_tools_api->sched_del_timer(s_mon_sched_id);
        s_mon_sched_id = S1_SCHED_INVALID_ID;
    }
}

static uint16_t amb_present(void);
static void mon_push_core(void) {
    if (s_mon_in_sync) return;
    s_mon_in_sync = 1u;
    mon_clamp_state();

    uint8_t fw_style = mon_hw_get_style();
    s_mon_last_style = fw_style;
    uint8_t curve = MON_CURVE_G22;
    mon_resolve_style(fw_style, 0, 0, &curve);

    /* 1. Auto-lock or restore camera native ISO */
    mon_sync_native_iso(fw_style);
    mon_schedule();

    /* 2. Bottom status / legend bar (default ON; EI and False Color are completely independent) */
    uint16_t eff_iso = s_mon_enabled ? mon_effective_ei_iso(fw_style) : 0u;
    /* EI has its own base ISO. Never apply two exposure offsets. */
    uint16_t ambient = s_mon_enabled ? 0u : amb_present();
    int correcting = s1_lv_amb_valid(ambient);
    S1UiLvMonitorBar bar;
    bar.visible    = (uint8_t)(s_mon_bar_en && (s_mon_enabled || s_mon_fc_mode));
    bar.fc_mode    = (uint8_t)s_mon_fc_mode;
    bar.ei_ev      = s_mon_enabled ? (int8_t)s_mon_ei_ev : 0;
    bar.iso_locked = s_mon_iso_locked;
    bar.ei_iso     = eff_iso;
    bar.reserved   = ambient;

    /* Only EI owns neutral. Zero or unavailable ambient leaves the
     * original LUT untouched. Keep zero distinct from an explicit OFF
     * for LCD clear recovery, and ambient distinct from EI at equal EV. */
    int ei = s_mon_enabled ? s_mon_ei_ev : 0;
    if (ei < MON_EI_MIN) ei = MON_EI_MIN;
    if (ei > MON_EI_MAX) ei = MON_EI_MAX;
    int q8 = correcting ? s1_lv_amb_q8(ambient) : ei * 256;
    if (!q8 || curve > MON_CURVE_HLG) curve = MON_CURVE_G22;
    int mode = (q8 || s_mon_fc_mode) ? 1 : s_mon_enabled ? S1_AVIO_ACTIVE_NEUTRAL : 0;
    /* Ambient has a different response even at an EI stop with false
     * colour enabled. Never reuse EI's table on that transition. */
    int kind = s_mon_fc_mode + (correcting && q8 ? MON_FC_MODE_COUNT : 0);
    int key = mode == 1 ? 1 + (q8+S1_LV_AMB_LIMIT_Q8) + 4096*(curve + 3*kind) :
              correcting ? -2 : -mode;
    if (s_mon_avio_h != S1_AVIO_INVALID_HANDLE && key != s_mon_table_key) {
        const uint8_t *levels = 0;
        if (mode == 1) {
            const uint8_t *l = k_mon_levels[curve][9 + 3*ei];
            if (correcting && q8) {
                uint8_t *next = s_amb_knots[s_amb_bank ^ 1u];
                mon_ambient_levels(next, curve, q8);
                l = next;
                if (!s_mon_fc_mode) levels = l;
            }
            mon_build_beef9(s_mon_beef, l, s_mon_fc_mode);
        }
        int rc = s1_sdk_avio_set_preview(s_tools_api, s_mon_avio_h, mode,
                                         mode == 1 ? s_mon_beef : 0, levels, 0);
        if (!rc && levels) s_amb_bank ^= 1u;
        s_mon_table_key = rc == 0 ? key : -1;
        if (rc && s_tools_api->ui_show_toast)
            s_tools_api->ui_show_toast("监看未应用，请检查核心版本|Check Monitor Core", S1_UI_TOAST_WARN);
    }
    if (key != s_mon_table_key) bar.visible = 0u;
    (void)s1_sdk_set_lv_monitor_bar(s_tools_api, &bar);
    s_mon_in_sync = 0u;
}

static void mon_sched_tick(void *ctx) {
    (void)ctx;
    if (!s_mon_enabled && !s_mon_iso_pending) return;
    uint8_t style = mon_hw_get_style();
    if ((s_mon_enabled && style != s_mon_last_style) ||
        (s_mon_iso_pending && mon_hw_iso_can_touch())) {
        mon_push_core();
        return;
    }
    if (s_mon_enabled && s_mon_lock_iso && !s_mon_iso_pending) {
        uint8_t target;
        mon_resolve_style(style, 0, &target, 0);
        uint8_t now = mon_hw_get_iso();
        if ((s_mon_iso_locked && now != target) ||
            (!s_mon_iso_locked && (now == target || now != s_mon_iso_seen)))
            mon_push_core();
    }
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

static uint32_t mon_fmt_ei_short(char *dst, uint32_t pos, uint32_t cap, uint8_t fw_style) {
    uint16_t iso = mon_effective_ei_iso(fw_style);
    pos = mon_app(dst, pos, cap, "EI ");
    pos = mon_app_u32(dst, pos, cap, iso);
    pos = mon_app(dst, pos, cap, "(");
    pos = mon_app(dst, pos, cap, k_mon_ev_str[s_mon_ei_ev + 2]);
    return mon_app(dst, pos, cap, "EV)");
}

static void mon_fmt_settings_summary(char *buf, uint32_t cap) {
    if (!buf || cap == 0u) return;
    if (!s_mon_enabled) {
        (void)mon_app(buf, 0, cap, "关闭|OFF");
        return;
    }
    mon_clamp_state();
    (void)mon_fmt_ei_short(buf, 0, cap, mon_hw_get_style());
}

static void mon_fmt_live_ref(char *buf, uint32_t cap) {
    if (!buf || cap == 0u) return;
    mon_clamp_state();
    if (!s_mon_enabled && !s_mon_fc_mode) {
        (void)mon_app(buf, 0u, cap, "启用后优先于胶片和 LUT|Overrides Film and LUT preview");
        return;
    }
    uint8_t fw_style = mon_hw_get_style();
    uint32_t p = 0u;
    if (s_mon_enabled) {
        uint16_t base_iso = 100u;
        mon_resolve_style(fw_style, &base_iso, 0, 0);
        uint16_t eff_iso = mon_effective_ei_iso(fw_style);
        if (s_mon_iso_locked) {
            p = mon_app(buf, p, cap, "ISO");
            p = mon_app_u32(buf, p, cap, base_iso);
            p = mon_app(buf, p, cap, " → ");
        }
        p = mon_app(buf, p, cap, "EI ");
        p = mon_app_u32(buf, p, cap, eff_iso);
        p = mon_app(buf, p, cap, "(");
        p = mon_app(buf, p, cap, k_mon_ev_str[s_mon_ei_ev + 2]);
        p = mon_app(buf, p, cap, "EV)");
    }
    if (s_mon_enabled && s_mon_lock_iso && !s_mon_iso_locked) {
        p = mon_app(buf, p, cap, " ISO?");
    }
    if (s_mon_fc_mode) {
        if (s_mon_enabled) p = mon_app(buf, p, cap, " + ");
        (void)mon_app(buf, p, cap, (s_mon_fc_mode == 1) ? "FC 16-235" : "FC 0-255");
    }
}

static void on_mon_enabled_chg(int32_t nv) {
    s_mon_enabled = nv ? 1 : 0;
    mon_clamp_state();
    tools_sync_mon_float_visibility();
    mon_push_core();
}

static void on_mon_param_chg(int32_t nv) {
    (void)nv;
    mon_clamp_state();
    tools_sync_mon_float_visibility();
    mon_push_core();
}

static void on_mon_flt_mode_chg(int32_t nv) {
    if (nv <= 0) {
        s_mon_flt_mode = 0;
        s_mon_enabled  = 0;
    } else {
        s_mon_flt_mode = (nv >= 2) ? 2 : 1;
        s_mon_enabled  = 1;
        s_mon_ei_base  = (s_mon_flt_mode == 2) ? 1 : 0;
    }
    tools_sync_mon_float_visibility();
    mon_push_core();
}

static void on_mon_float_en_chg(int32_t nv) {
    s_mon_float_en = nv ? 1 : 0;
    tools_sync_mon_float_visibility();
    if (s_tools_api && s_tools_api->ui_show_toast) {
        s_tools_api->ui_show_toast(
            s_mon_float_en ? "EI 已加入 TOOLS 快捷浮窗|EI Added to TOOLS Float"
                           : "EI 已移出 TOOLS 快捷浮窗|EI Removed from TOOLS Float",
            S1_UI_TOAST_INFO);
    }
}

static void on_mon_fc_float_en_chg(int32_t nv) {
    s_mon_fc_float_en = nv ? 1 : 0;
    tools_sync_mon_float_visibility();
    if (s_tools_api && s_tools_api->ui_show_toast) {
        s_tools_api->ui_show_toast(
            s_mon_fc_float_en ? "伪色已加入 TOOLS 快捷浮窗|False Color Added to Float"
                              : "伪色已移出 TOOLS 快捷浮窗|False Color Removed from Float",
            S1_UI_TOAST_INFO);
    }
}

static void mon_reset_defaults(void) {
    s_mon_enabled     = 0;
    s_mon_ei_base     = 0; /* Default Low Native */
    s_mon_flt_mode    = 0; /* OFF */
    s_mon_ei_ev       = 0;
    s_mon_lock_iso    = 1; /* Default ON: lock camera ISO to active style's native ISO */
    s_mon_fc_mode     = 0;
    s_mon_bar_en      = 1; /* Default ON */
    s_mon_float_en    = 0; /* Default OFF */
    s_mon_fc_float_en = 0; /* Default OFF */
    s_mon_avio_h      = S1_AVIO_INVALID_HANDLE;
    s_mon_sched_id    = S1_SCHED_INVALID_ID;
    s_mon_in_sync     = 0u;
    s_mon_iso_locked  = 0u;
    s_mon_saved_valid = s_mon_iso_sent = s_mon_iso_seen = 0u;
    s_mon_table_key   = 0;
    s_mon_saved_iso   = MON_ISO_CODE_AUTO;
    s_mon_iso_pending = 0u;
    s_mon_last_style  = 0xFFu;
}

static void mon_init(void) {
    if (s1_sdk_has_avio(s_tools_api)) {
        S1AvioLayerSpec spec;
        spec.priority        = S1_AVIO_PRI_MONITOR;
        spec.reserved[0]     = 0u;
        spec.reserved[1]     = 0u;
        spec.reserved[2]     = 0u;
        spec.on_lower_change = 0;
        spec.ctx             = 0;
        s_mon_avio_h = s1_sdk_avio_register(s_tools_api, &spec);
    }
    tools_sync_mon_float_visibility();
    mon_push_core();
}

static void mon_on_deinit(uint32_t reason) {
    (void)reason;
    if (s_mon_sched_id != S1_SCHED_INVALID_ID && s_tools_api && s_tools_api->sched_del_timer) {
        (void)s_tools_api->sched_del_timer(s_mon_sched_id);
        s_mon_sched_id = S1_SCHED_INVALID_ID;
    }
    if (s_mon_saved_valid && mon_hw_iso_can_touch()) {
        if (mon_hw_get_iso() != s_mon_saved_iso)
            mon_hw_set_iso(s_mon_saved_iso);
    }
    s_mon_iso_locked  = 0u;
    s_mon_iso_pending = 0u;

    S1UiLvMonitorBar off = { 0u, 0u, 0, 0u, 0u, 0u };
    (void)s1_sdk_set_lv_monitor_bar(s_tools_api, &off);
    if (s_mon_avio_h != S1_AVIO_INVALID_HANDLE) {
        (void)s1_sdk_avio_set_layer(s_tools_api, s_mon_avio_h, 0, 0);
        (void)s1_sdk_avio_unregister(s_tools_api, s_mon_avio_h);
        s_mon_avio_h = S1_AVIO_INVALID_HANDLE;
    }
}

#endif /* TOOLS_MONITOR_H */
