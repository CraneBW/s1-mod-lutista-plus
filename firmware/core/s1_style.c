/* Lutista+ (DC-S1 V2.40) Camera Photo Style Service (s1_style.c).
 *
 * Maps canonical S1StyleId <-> verified DC-S1 V2.40 firmware byte @ 0x029003CE,
 * parses #LUMIXPHOTOSTYLE tags, and commits style changes safely through
 * Panasonic's stock setter 0x004A5E10 only during Live View idle.
 */
#include <stdint.h>
#include "s1_style_abi.h"
#include "s1_key_abi.h"
#include "s1_sched_abi.h"
#include "s1_fw_syms.h"

typedef struct {
    uint8_t     fw_raw;
    const char *tag;
    const char *label;
} S1StyleInfo;

static const S1StyleInfo k_styles[S1_STYLE_COUNT] = {
    [S1_STYLE_UNSET]  = { 0xFFu, "NONE",    "未设置 (回STD)|Unset (STD)" },
    [S1_STYLE_STD]    = { 0x00u, "STD",     "标准|Standard" },
    [S1_STYLE_VIVD]   = { 0x01u, "VIVD",    "鲜明|Vivid" },
    [S1_STYLE_NAT]    = { 0x02u, "NAT",     "自然|Natural" },
    [S1_STYLE_FLAT]   = { 0x0Du, "FLAT",    "平坦|Flat" },
    [S1_STYLE_LAND]   = { 0x05u, "LAND",    "风景|Landscape" },
    [S1_STYLE_PORT]   = { 0x06u, "PORT",    "人物|Portrait" },
    [S1_STYLE_MONO]   = { 0x03u, "MONO",    "单色|Monochrome" },
    [S1_STYLE_LMONO]  = { 0x04u, "LMONO",   "L.单色|L.Monochrome" },
    [S1_STYLE_LMONOD] = { 0x0Cu, "LMONOD",  "L.单色D|L.Mono D" },
    [S1_STYLE_CNED]   = { 0x07u, "CNED",    "电影D|Cinelike D" },
    [S1_STYLE_CNEV]   = { 0x08u, "CNEV",    "电影V|Cinelike V" },
    [S1_STYLE_709L]   = { 0x09u, "709L",     "Like709|Like709" },
    [S1_STYLE_VLOG]   = { 0x0Au, "VLOG",     "V-Log|V-Log" },
    [S1_STYLE_HLG]    = { 0x0Bu, "2100HLG",  "Like2100 HLG|Like2100 HLG" },
    [S1_STYLE_CLASN]  = { 0x17u, "L.CLAS N", "L.新经典|L.ClassicNeo" },
};

static uint8_t   s_lv_recommit_pending = 0u;
static uint8_t   s_deferred_style      = 0u;
#ifndef S1_HOST_TEST
static S1SchedId s_style_sched_id      = S1_SCHED_INVALID_ID;
#endif

#ifdef S1_HOST_TEST
static uint8_t  s_mock_fw_style     = 0x00u; /* STD */
static uint32_t s_mock_set_calls    = 0u;
static uint32_t s_mock_commit_calls = 0u;

void s1_style_host_reset(uint8_t initial_fw_style) {
    s_mock_fw_style       = initial_fw_style;
    s_mock_set_calls      = 0u;
    s_mock_commit_calls   = 0u;
    s_lv_recommit_pending = 0u;
    s_deferred_style      = 0u;
}

uint32_t s1_style_host_set_calls(void) {
    return s_mock_set_calls;
}

uint32_t s1_style_host_commit_calls(void) {
    return s_mock_commit_calls;
}
#endif

static char to_upper_ch(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static int tag_eq_ci(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (to_upper_ch(*a) != to_upper_ch(*b)) return 0;
        a++; b++;
    }
    return (*a == '\0' && *b == '\0');
}

uint8_t s1_style_get_fw_raw(void) {
#ifdef S1_HOST_TEST
    return s_mock_fw_style;
#else
    return *(const volatile uint8_t *)(uintptr_t)S1_RAM_PHOTO_STYLE;
#endif
}

uint8_t s1_style_from_fw_raw(uint8_t fw_raw) {
    if (fw_raw == 0x24u) return S1_STYLE_VLOG;
    for (uint8_t i = 1u; i < S1_STYLE_COUNT; ++i) {
        if (k_styles[i].fw_raw == fw_raw) return i;
    }
    return S1_STYLE_UNSET;
}

int s1_style_to_fw_raw(uint8_t style_id) {
    if (style_id == S1_STYLE_UNSET || style_id >= S1_STYLE_COUNT) return -1;
    return (int)k_styles[style_id].fw_raw;
}

uint8_t s1_style_parse_tag(const char *tag) {
    if (!tag || !tag[0]) return S1_STYLE_UNSET;
    /* Skip leading whitespace */
    while (*tag == ' ' || *tag == '\t') tag++;
    char clean[16];
    uint32_t n = 0u;
    while (tag[n] && tag[n] != ' ' && tag[n] != '\t' &&
           tag[n] != '\r' && tag[n] != '\n' && n + 1u < sizeof(clean)) {
        clean[n] = tag[n];
        n++;
    }
    clean[n] = '\0';
    if (n == 0u) return S1_STYLE_UNSET;

    for (uint8_t i = 1u; i < S1_STYLE_COUNT; ++i) {
        if (tag_eq_ci(clean, k_styles[i].tag)) return i;
    }
    /* Common Panasonic Real Time LUT aliases */
    if (tag_eq_ci(clean, "V-LOG") || tag_eq_ci(clean, "VLOGL")) return S1_STYLE_VLOG;
    if (tag_eq_ci(clean, "CNED2")) return S1_STYLE_CNED;
    if (tag_eq_ci(clean, "CNEV2")) return S1_STYLE_CNEV;
    if (tag_eq_ci(clean, "HLG") || tag_eq_ci(clean, "LIKE2100")) return S1_STYLE_HLG;
    if (tag_eq_ci(clean, "STANDARD")) return S1_STYLE_STD;
    if (tag_eq_ci(clean, "NATURAL")) return S1_STYLE_NAT;
    if (tag_eq_ci(clean, "VIVID")) return S1_STYLE_VIVD;
    if (tag_eq_ci(clean, "PORTRAIT")) return S1_STYLE_PORT;
    if (tag_eq_ci(clean, "SCENERY") || tag_eq_ci(clean, "LANDSCAPE")) return S1_STYLE_LAND;
    if (tag_eq_ci(clean, "L.CLAS") || tag_eq_ci(clean, "L.CLASN") ||
        tag_eq_ci(clean, "LCLASN") || tag_eq_ci(clean, "CLASN") ||
        tag_eq_ci(clean, "CLASSICNEO") || tag_eq_ci(clean, "LCLASSICNEO") ||
        tag_eq_ci(clean, "L.CLASSICNEO")) return S1_STYLE_CLASN;
    return S1_STYLE_UNSET;
}

const char *s1_style_label(uint8_t style_id) {
    if (style_id >= S1_STYLE_COUNT) style_id = S1_STYLE_UNSET;
    return k_styles[style_id].label;
}

const char *s1_style_short_tag(uint8_t style_id) {
    if (style_id >= S1_STYLE_COUNT) style_id = S1_STYLE_UNSET;
    return k_styles[style_id].tag;
}

static int style_is_recording(void) {
#ifdef S1_HOST_TEST
    return 0;
#else
    return (*(const volatile uint32_t *)(uintptr_t)S1_RAM_REC_FLAG_A != 0u ||
            *(const volatile uint32_t *)(uintptr_t)S1_RAM_REC_FLAG_B != 0u ||
            *(const volatile uint32_t *)(uintptr_t)S1_RAM_REC_STATE  != 0u) ? 1 : 0;
#endif
}

static int style_is_playback_hw(uint8_t scr) {
    if (scr == S1_KEY_SCOPE_PLAYBACK) return 1;
#ifndef S1_HOST_TEST
    if (*(const volatile uint8_t *)(uintptr_t)S1_RAM_LV_DISP_MODE == 2u) return 1;
#endif
    return 0;
}

static void style_commit_liveview_isp(void) {
#ifdef S1_HOST_TEST
    s_mock_commit_calls++;
#else
    typedef void (*fw_void_fn)(void);
    fw_void_fn fn_dirty     = (fw_void_fn)(uintptr_t)(S1_FW_STYLE_MARK_DIRTY | 1u);
    fw_void_fn fn_commit    = (fw_void_fn)(uintptr_t)(S1_FW_STYLE_ISP_COMMIT | 1u);
    fw_void_fn fn_cfg_dirty = (fw_void_fn)(uintptr_t)(S1_FW_CFG_MARK_DIRTY   | 1u);
    fw_void_fn fn_ui        = (fw_void_fn)(uintptr_t)(S1_FW_COMMIT_UI        | 1u);

    fn_dirty();
    /* Verified 03_program.bin @ 0x00370306 / 0x00588272 -> 0x004AB774 -> 0x004E7684:
     *   - 0x004E815A -> 0x004DF846 pushes Gamma/Matrix/AE/AVIO to the Live View ISP.
     *   - 0x004BB87E sets *(0x028E797C+0x4E0)=1 so uiTSK @ 0x002BD8A8 -> 0x004BB7B8 ->
     *     0x00577896 -> 0x0057697E copies 0x029003CE (S1_RAM_PHOTO_STYLE) into the live
     *     ISP/PB1 shared mailbox 0x026FCF40 (+0x34) & signals *(0x026FDF18)|=1 even when
     *     switching styles that do not trigger an ISO clamp inside 0x004A586A! */
    if (!style_is_recording()) {
        fn_commit();
        fn_cfg_dirty();
    }
    fn_ui();
#endif
}

static void s1_style_sched_tick(void *ctx) {
    (void)ctx;
    if (!s_lv_recommit_pending && s_deferred_style == 0u)
        return;

    uint8_t scr = s1_key_get_screen_state();
    if (scr != S1_KEY_SCOPE_LIVEVIEW || style_is_playback_hw(scr) || style_is_recording())
        return;

    if (s_deferred_style != 0u) {
        uint8_t st = s_deferred_style;
        s_deferred_style = 0u;
        (void)s1_style_apply_safe(st);
        return;
    }

    s_lv_recommit_pending = 0u;
    style_commit_liveview_isp();
}

#ifdef S1_HOST_TEST
void s1_style_host_tick(void) {
    s1_style_sched_tick(0);
}
#endif

void s1_style_init(void) {
    s_lv_recommit_pending = 0u;
    s_deferred_style      = 0u;
#ifndef S1_HOST_TEST
    if (s_style_sched_id == S1_SCHED_INVALID_ID) {
        s1_sched_set_loading_owner(-1);
        s_style_sched_id = s1_sched_add_timer(50u, s1_style_sched_tick, 0);
    }
#endif
}

int s1_style_apply_safe(uint8_t style_id) {
    int fw_raw = s1_style_to_fw_raw(style_id);
    if (fw_raw < 0) return -1;

    uint8_t scr = s1_key_get_screen_state();
    uint8_t cur = s1_style_get_fw_raw();

    /* Guard: never force Photo Style change during Playback/Auto-Review;
     * remember the desired style and auto-apply as soon as Live View resumes. */
    if (style_is_playback_hw(scr)) {
        if (cur != (uint8_t)fw_raw) {
            s_deferred_style = style_id;
            return 1;
        }
        s_deferred_style = 0u;
        return 0;
    }

    s_deferred_style = 0u;

    if (cur == (uint8_t)fw_raw) {
        if (s_lv_recommit_pending && scr == S1_KEY_SCOPE_LIVEVIEW && !style_is_recording()) {
            s_lv_recommit_pending = 0u;
            style_commit_liveview_isp();
        }
        return 0; /* Already in target Photo Style */
    }

#ifdef S1_HOST_TEST
    s_mock_fw_style = (uint8_t)fw_raw;
    s_mock_set_calls++;
    style_commit_liveview_isp();
    s_lv_recommit_pending = (scr != S1_KEY_SCOPE_LIVEVIEW) ? 1u : 0u;
    return 0;
#else
    /* Check stock mode eligibility (0x004A553E) before committing */
    typedef int  (*fw_is_allowed_fn)(uint32_t style);
    typedef void (*fw_set_style_fn)(uint32_t style, uint32_t a1, uint32_t a2);
    fw_is_allowed_fn fn_allow = (fw_is_allowed_fn)(uintptr_t)(S1_FW_IS_STYLE_ALLOWED | 1u);
    fw_set_style_fn  fn_set   = (fw_set_style_fn)(uintptr_t)(S1_FW_SET_PHOTO_STYLE | 1u);

    if (fw_raw != 0 && fn_allow((uint32_t)fw_raw) == 0)
        return -2; /* Current camera mode disallows target style (e.g., V-Log/HLG) */

    fn_set((uint32_t)fw_raw, 0u, 0u);
    style_commit_liveview_isp();

    /* Several Live View ISP sub-handlers inside 0x004DF846 -> 0x004D46D2 (e.g., 0x004AB874
     * checking selector == 0x1001) skip while Panasonic's Stock Menu is open underneath
     * Lutista+ Main Menu. Latch a one-shot recommit so the very first tick back in true
     * Live View idle (0x1001) pushes the updated Photo Style cleanly to the ISP! */
    s_lv_recommit_pending = (scr != S1_KEY_SCOPE_LIVEVIEW || style_is_recording()) ? 1u : 0u;
    return 0;
#endif
}
