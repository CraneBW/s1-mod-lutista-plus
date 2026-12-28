/* Lutista+ (DC-S1 V2.40) AVIO 9^3 Hardware Live View 3D-LUT State Machine.
 *
 * Uses verified %4 == 0 BL callsites:
 *   - S1_SITE_LV_STYLE_GATE    (0x004A4B24 -> BL 0x004A552E is_vlog_style)
 *   - S1_SITE_LV_LUT_APPLY     (0x004A4C00 -> BL 0x004A4AD2 lv_lut_apply)
 *   - S1_SITE_AVIO_HW_LUT_PUSH (0x0056C558 -> BL 0x002BEBC0 sole HW 3D-LUT push)
 *
 * Guarantees:
 *   - Zero NVRAM writes (hijacks RAM lut_slot_ptrs[1] @ 0x026CE0FC only)
 *   - Survives ISO / shutter / aperture / WB / Photo Style resets
 *   - Playback / Auto Review HOLD (disp_mode @ 0x026D1C64 == 2 OR UI route Playback):
 *       * NEVER binds ptrs[1] to our_beef while in Playback
 *       * ALWAYS restores stock Slot 1 and blocks V-Log/custom 3D-LUT pushes at the
 *         single HW choke point 0x0056C558 (including 0x004D4136 plane-switch repush!)
 *       * Heartbeat tick force-clears any stale Plane V0 3D-LUT left active across
 *         0x004BC3AA -> set_disp_mode(2) (which does not call lv_lut_update_all),
 *         so 1-up Video covers and Video Playback ALWAYS show original color!
 *   - Suppression guard (0x004C1FC8() != 0): defers push/disable cleanly
 */
#ifndef S1_LUT_LV_AVIO_H
#define S1_LUT_LV_AVIO_H

#include <stdint.h>
#include "s1_imaging_abi.h"
#include "s1_fw_syms.h"
#include "lut_math.h"

typedef int      (*s1_lv_style_fn)(uint32_t style);
typedef void     (*s1_lv_apply_fn)(uint32_t slot, uint32_t lcd_en, uint32_t hdmi_en);
typedef uint32_t (*s1_lv_suppress_fn)(void);
typedef uint32_t (*s1_lv_hw_push_fn)(uint32_t output, uint32_t layer, const void *cfg68);
typedef void     (*s1_lv_va_set_fn)(uint32_t output, uint32_t type, uint32_t slot);
typedef void     (*s1_pb_enter_fn)(uint32_t arg);

#ifdef S1_HOST_TEST
typedef struct S1LvMockHw {
    uint32_t       slot_ptrs[8];
    uint32_t       force_repush[3];
    uint32_t       cached_type[3];
    uint32_t       cached_slot[3];
    uint32_t       lcd_force;
    uint32_t       hdmi_force;
    uint8_t        disp_mode;
    uint8_t        is_playback_screen;
    uint8_t        lcd_type;
    uint8_t        hdmi_type;
    uint32_t       suppress;
    uint8_t        photo_style, gui_output, hdmi_raw, hdmi_request, pb1_missing;
    uint8_t        plane_mask, plane_reason1, external_masks, lcd_slot;
    void (*lcd_apply)(unsigned type, unsigned slot);
    s1_lv_apply_fn direct_apply_fn;
    void (*update_all)(void);
    uint32_t first_data;
    uint32_t octants[16];
} S1LvMockHw;
#endif

typedef struct S1LvAvioState {
    const S1SdkApi *api;
    const S1DiagV1 *diag;
    const uint16_t *beef_buf;
    uint32_t        beef_addr;
    /* The unadjusted source above is never replaced by a graded table. */
    const uint16_t *monitor_buf;
    uint32_t        source_gen;
    uint16_t        monitor_gen;
    uint32_t        saved_slot1;
    uint32_t        bound_addr;
    uint32_t        apply_hits;
    uint32_t        defer_hits;
    uint32_t        pb_block_hits;
    uint8_t         saved_valid;
    uint8_t         applied;
    uint8_t         hw_lut_on;
    uint8_t         pending_dirty;
    uint8_t         pending_disable;
    uint8_t         boot_sync;
    uint8_t         lcd_only, hold_source;
    volatile uint8_t monitor_pushed; /* observed LCD type 1, not a DMA fence */
#ifdef S1_HOST_TEST
    S1LvMockHw     *mock_hw;
#endif
} S1LvAvioState;

static inline void s1_lv_avio_init(S1LvAvioState *st, const S1SdkApi *api,
                                   const uint16_t *beef_buf) {
    if (!st) return;
    st->api             = api;
    st->diag            = s1_sdk_diag(api);
    st->beef_buf        = beef_buf;
    st->beef_addr       = (uint32_t)(uintptr_t)beef_buf;
    st->lcd_only = st->hold_source = 0;
    st->monitor_buf     = 0;
    st->monitor_pushed  = 0;
    st->source_gen      = 1;
    st->monitor_gen     = 0;
    st->saved_slot1     = 0u;
    st->bound_addr      = 0u;
    st->apply_hits      = 0u;
    st->defer_hits      = 0u;
    st->pb_block_hits   = 0u;
    st->saved_valid     = 0u;
    st->applied         = 0u;
    st->hw_lut_on       = 0u;
    st->pending_dirty   = 0u;
    st->pending_disable = 0u;
    st->boot_sync       = 1u;
#ifdef S1_HOST_TEST
    st->mock_hw         = 0;
#endif
}

static inline int s1_lv_beef_valid(const S1LvAvioState *st) {
    if (!st) return 0;
    const uint16_t *buf = st->monitor_buf ? st->monitor_buf : st->beef_buf;
    return buf && buf[0] == 0xBEEFu && buf[1] == 1u;
}

static inline uint8_t s1_lv_disp_mode(const S1LvAvioState *st) {
#ifdef S1_HOST_TEST
    return (st && st->mock_hw) ? st->mock_hw->disp_mode : 0u;
#else
    (void)st;
    return *(const volatile uint8_t *)(uintptr_t)S1_RAM_LV_DISP_MODE;
#endif
}

static inline int s1_lv_is_playback(const S1LvAvioState *st) {
    /* Verified on real DC-S1 V2.40: Stock Menu from Live View sets UI_ROUTE=2 while
     * disp_mode stays 1 (D1 R2 F0), whereas Playback/Auto-Review strictly sets disp_mode=2! */
    return (s1_lv_disp_mode(st) == 2u) ? 1 : 0;
}

static inline uint32_t s1_lv_is_suppressed(const S1LvAvioState *st) {
#ifdef S1_HOST_TEST
    return (st && st->mock_hw) ? st->mock_hw->suppress : 0u;
#else
    (void)st;
    return ((s1_lv_suppress_fn)(uintptr_t)(S1_FW_LV_SUPPRESS_FN | 1u))();
#endif
}

static inline unsigned s1_lv_external_requested(const S1LvAvioState *st) {
#ifdef S1_HOST_TEST
    return st->mock_hw && st->mock_hw->hdmi_request == 1;
#else
    (void)st;
    return *(volatile const uint8_t *)S1_RAM_LV_REQUEST_HDMI == 1;
#endif
}

static inline unsigned s1_lv_plane_mask(const S1LvAvioState *st) {
#ifdef S1_HOST_TEST
    return st->mock_hw ? st->mock_hw->plane_mask : 0;
#else
    (void)st;
    /* MC892 4D413E: byte 0 follows the three force words. */
    return *(const volatile uint8_t *)(S1_RAM_LV_FORCE_REPUSH + 12u);
#endif
}

static inline int s1_lv_lcd_selected(const S1LvAvioState *st) {
#ifdef S1_HOST_TEST
    return st->mock_hw && st->mock_hw->cached_type[0] == 1 && st->mock_hw->cached_slot[0] == 1 &&
           st->mock_hw->slot_ptrs[1] == st->bound_addr;
#else
    /* 56C43A writes type and 56C456 stores the type-1 slot, +24. */
    const volatile uint32_t *cache = (const volatile uint32_t *)S1_RAM_LV_CACHED_TYPE;
    const volatile uint32_t *ptrs = (const volatile uint32_t *)S1_RAM_LV_SLOT_PTRS;
    return cache[0] == 1 && cache[6] == 1 && ptrs[1] == st->bound_addr;
#endif
}

static inline int s1_lv_fw_cache_is_vlog_on(const S1LvAvioState *st) {
#ifdef S1_HOST_TEST
    if (!st || !st->mock_hw) return 0;
    return (st->mock_hw->lcd_type == 1u || st->mock_hw->hdmi_type == 1u ||
            st->mock_hw->cached_type[0] == 1u || st->mock_hw->cached_type[1] == 1u);
#else
    (void)st;
    uint8_t lcd_t  = *(const volatile uint8_t *)(uintptr_t)S1_RAM_LV_LCD_TYPE;
    uint8_t hdmi_t = *(const volatile uint8_t *)(uintptr_t)S1_RAM_LV_HDMI_TYPE;
    const volatile uint32_t *ct = (const volatile uint32_t *)(uintptr_t)S1_RAM_LV_CACHED_TYPE;
    return (lcd_t == 1u || hdmi_t == 1u || ct[0] == 1u || ct[1] == 1u);
#endif
}

static inline volatile uint32_t *s1_lv_slot_ptrs(S1LvAvioState *st) {
#ifdef S1_HOST_TEST
    return (st && st->mock_hw) ? st->mock_hw->slot_ptrs : 0;
#else
    (void)st;
    return (volatile uint32_t *)(uintptr_t)S1_RAM_LV_SLOT_PTRS;
#endif
}

static inline void s1_lv_force_channels(S1LvAvioState *st, int external) {
#ifdef S1_HOST_TEST
    if (st && st->mock_hw) {
        st->mock_hw->lcd_force       = 1u;
        if (external) st->mock_hw->hdmi_force = 1u;
        st->mock_hw->force_repush[0] = 1u;
        if (external) st->mock_hw->force_repush[1] = 1u;
    }
#else
    (void)st;
    *(volatile uint32_t *)(uintptr_t)S1_RAM_LV_LCD_FORCE  = 1u;
    if (external) *(volatile uint32_t *)(uintptr_t)S1_RAM_LV_HDMI_FORCE = 1u;
    volatile uint32_t *fp = (volatile uint32_t *)(uintptr_t)S1_RAM_LV_FORCE_REPUSH;
    fp[0] = 1u;
    if (external) fp[1] = 1u;
#endif
}

static inline void s1_lv_mark_force_dirty(S1LvAvioState *st) {
    s1_lv_force_channels(st, !st->monitor_buf && !st->lcd_only);
}

static inline void preview_forget_ticket(void);

static inline void s1_lv_forget_monitor(S1LvAvioState *st) {
    if (!st->monitor_buf) return;
    preview_forget_ticket();
    st->monitor_buf = 0;
    st->monitor_pushed = 0;
    if (st->api && S1_IMAGE_HAS(st->api, monitor_applied))
        s1_imaging(st->api)->monitor_applied(S1_MONITOR_V1, st->monitor_gen, 0);
}

static void preview_prepare_source(const uint16_t *cube);

static inline void s1_lv_avio_set_buf(S1LvAvioState *st, const uint16_t *beef_buf) {
    if (!st) return;
    preview_prepare_source(beef_buf);
    ++st->source_gen;
    st->beef_buf  = beef_buf;
    st->beef_addr = (uint32_t)(uintptr_t)beef_buf;
}

static inline void s1_lv_bind_slot1(S1LvAvioState *st) {
    if (!st || (!st->monitor_buf && !st->beef_buf)) return;
    if (s1_lv_is_playback(st)) return; /* NEVER bind custom LUT buffer during Playback! */
    volatile uint32_t *ptrs = s1_lv_slot_ptrs(st);
    if (!ptrs) return;
    const uint16_t *monitor = st->monitor_buf;
    uint32_t addr = monitor ? (uint32_t)(uintptr_t)monitor : st->beef_addr;
    if (!monitor && st->api && st->api->dcache_clean)
        st->api->dcache_clean(addr, S1L_BEEF9_BYTES);
    /* Preserve stock reloads; never record one of our transitions as stock. */
    uint32_t previous = ptrs[1];
    if (previous != addr && (!st->saved_valid || previous != st->bound_addr)) {
        st->saved_slot1 = previous;
        st->saved_valid = 1u;
    }
    st->bound_addr = addr;
    ptrs[1] = addr;
}

static inline void s1_lv_restore_slot1(S1LvAvioState *st) {
    if (!st) return;
    volatile uint32_t *ptrs = s1_lv_slot_ptrs(st);
    if (!ptrs) return;
    if (st->saved_valid && ptrs[1] == st->bound_addr)
        ptrs[1] = st->saved_slot1;
}

/* The owning plugin also supplies the generation and latch at entry. */
static void preview_apply_event(const S1LvAvioState *st, unsigned rr,
                                unsigned slot, unsigned lcd, unsigned hdmi,
                                unsigned out, unsigned internal, unsigned external);

static inline void s1_lv_call_fw_apply(S1LvAvioState *st, uint32_t slot,
                                       uint32_t lcd_en, uint32_t hdmi_en) {
#ifdef S1_HOST_TEST
    if (st && st->lcd_only) {
        if (st->mock_hw && st->mock_hw->lcd_apply) st->mock_hw->lcd_apply(lcd_en, slot);
        return;
    }
    if (!st || !st->mock_hw || !st->mock_hw->direct_apply_fn) return;
    s1_lv_apply_fn apply=st->mock_hw->direct_apply_fn;
#else
    if (st->lcd_only) {
        ((void (*)(unsigned,unsigned))(uintptr_t)(S1_FW_LV_LCD_APPLY | 1u))(lcd_en, slot);
        return;
    }
    s1_lv_apply_fn apply=(s1_lv_apply_fn)(uintptr_t)(S1_FW_LV_LUT_APPLY | 1u);
#endif
    if (s1_diag_epoch(st->diag)) preview_apply_event(st,1,0,0,0,slot,lcd_en,hdmi_en);
    apply(slot,lcd_en,hdmi_en);
}

static void s1_lv_repush_live(S1LvAvioState *st) {
    /* 4A4BF8 loads the external enable from stock settings. An LCD BEEF
     * publication must not manufacture an external type-1 cache entry. */
    unsigned external = !st->lcd_only && !st->monitor_buf && s1_lv_external_requested(st);
    s1_lv_force_channels(st, external);
    s1_lv_call_fw_apply(st, 1u, 1u, external);
}

/* Synchronous zero-latency AVIO 3D-LUT teardown invoked at S1_SITE_PLAYBACK_ENTER
 * (0x004BC3A4, 6 bytes before set_disp_mode(2) @ 0x004BC3AA).
 * Ensures ptrs[1] is restored AND AVIO HW LUT is disabled BEFORE Playback starts
 * initializing or decoding the 1-up Video Cover (even if 0x004C1FC8() suppress is set!). */
static inline void s1_lv_avio_on_pb_enter(S1LvAvioState *st, int want_enable) {
    if (!st) return;
    s1_lv_restore_slot1(st);
    if (!want_enable && !st->applied && !st->hw_lut_on && !s1_lv_fw_cache_is_vlog_on(st))
        return;

    st->applied       = 0u;
    st->hw_lut_on     = 0u;
    st->pending_dirty = want_enable ? 1u : 0u;
    s1_lv_mark_force_dirty(st);
    if (s1_lv_is_suppressed(st) == 0u) {
        s1_lv_call_fw_apply(st, 0u, 0u, 0u);
    } else {
#ifdef S1_HOST_TEST
        s1_lv_call_fw_apply(st, 0u, 0u, 0u);
#else
        /* Suppress flag set during transition: disable AVIO HW directly via AVIO_ViewAssistSetup */
        s1_lv_va_set_fn va_set = (s1_lv_va_set_fn)(uintptr_t)(S1_FW_AVIO_VA_SET | 1u);
        va_set(0u, 0u, 0u);
        if (!st->lcd_only) va_set(1u, 0u, 0u);
        *(volatile uint8_t *)(uintptr_t)S1_RAM_LV_LCD_TYPE  = 0u;
        if (!st->lcd_only) *(volatile uint8_t *)(uintptr_t)S1_RAM_LV_HDMI_TYPE = 0u;
#endif
    }
    st->pb_block_hits++;
}

static inline void s1_lv_avio_sync(S1LvAvioState *st, int want_enable) {
    if (!st) return;
    volatile uint32_t *ptrs = s1_lv_slot_ptrs(st);
    int      pb  = s1_lv_is_playback(st);
    uint32_t sup = s1_lv_is_suppressed(st);

    if (!want_enable || !s1_lv_beef_valid(st)) {
        s1_lv_forget_monitor(st);
        int was_active = (st->applied != 0u) ||
                         (st->hw_lut_on != 0u) ||
                         (st->beef_addr && ptrs && ptrs[1] == st->beef_addr) ||
                         (st->pending_disable != 0u);
        s1_lv_restore_slot1(st);
        st->applied       = 0u;
        st->pending_dirty = 0u;
        if (was_active) {
            if (sup == 0u) {
                st->pending_disable = 0u;
                st->hw_lut_on       = 0u;
                s1_lv_mark_force_dirty(st);
                s1_lv_call_fw_apply(st, 0u, 0u, 0u);
            } else {
                st->pending_disable = 1u;
                st->defer_hits++;
            }
        }
        return;
    }

    st->pending_disable = 0u;
    if (pb) {
        /* Never bind our_beef or push V-Log LUT during Playback; defer until Live View returns! */
        s1_lv_restore_slot1(st);
        if (st->applied || st->hw_lut_on || s1_lv_fw_cache_is_vlog_on(st)) {
            if (sup == 0u) {
                s1_lv_mark_force_dirty(st);
                s1_lv_call_fw_apply(st, 0u, 0u, 0u);
                st->hw_lut_on = 0u;
            }
        }
        st->applied       = 0u;
        st->pending_dirty = 1u;
        st->defer_hits++;
        return;
    }

    s1_lv_bind_slot1(st);
    st->applied = 1u;

    if (sup == 0u) {
        st->pending_dirty = 0u;
        s1_lv_repush_live(st);
    } else {
        st->pending_dirty = 1u;
        st->defer_hits++;
    }
}

/* Periodic uiTSK heartbeat guard:
 *   1. On Playback entry (even when set_disp_mode(2) @ 0x004BC3AA skips lv_lut_update_all),
 *      immediately restores stock Slot 1 and force-disables any stale Plane V0 3D-LUT so
 *      1-up Video covers and Video Playback NEVER inherit Live View's LUT.
 *   2. On return to Live View, seamlessly re-binds our_beef and re-pushes if pending_dirty. */
static inline void s1_lv_avio_tick(S1LvAvioState *st, int want_enable) {
    if (!st) return;
    int pb = s1_lv_is_playback(st);
    if (pb) {
        s1_lv_restore_slot1(st);
        if (want_enable && (st->applied || st->hw_lut_on || s1_lv_fw_cache_is_vlog_on(st))) {
            st->pending_dirty = 1u;
            if (s1_lv_is_suppressed(st) == 0u) {
                st->applied   = 0u;
                st->hw_lut_on = 0u;
                s1_lv_mark_force_dirty(st);
                s1_lv_call_fw_apply(st, 0u, 0u, 0u);
                st->pb_block_hits++;
            }
        } else if (!want_enable && st->pending_disable) {
            if (s1_lv_is_suppressed(st) == 0u) {
                st->pending_disable = 0u;
                st->applied         = 0u;
                st->hw_lut_on       = 0u;
                s1_lv_mark_force_dirty(st);
                s1_lv_call_fw_apply(st, 0u, 0u, 0u);
            }
        }
        return;
    }

    /* Live View: flush deferred re-enable (after Playback/suppression) or deferred disable */
    if (want_enable && s1_lv_beef_valid(st) && st->pending_dirty) {
        if (s1_lv_is_suppressed(st) == 0u) {
            s1_lv_bind_slot1(st);
            st->pending_dirty   = 0u;
            st->pending_disable = 0u;
            st->boot_sync       = 0u;
            st->applied         = 1u;
            s1_lv_repush_live(st);
        }
    } else if (!want_enable && st->pending_disable) {
        if (s1_lv_is_suppressed(st) == 0u) {
            s1_lv_restore_slot1(st);
            s1_lv_mark_force_dirty(st);
            st->pending_disable = 0u;
            st->applied         = 0u;
            st->hw_lut_on       = 0u;
            s1_lv_call_fw_apply(st, 0u, 0u, 0u);
        }
    }
}

static inline int s1_lv_avio_on_style_gate(S1LvAvioState *st, uint32_t style,
                                           int want_enable, int monitor_request,
                                           s1_lv_style_fn next_style) {
    /* An eligible monitor request selects the combined apply branch even
     * before an identity-source cube exists. Never bind anything here. */
    if ((monitor_request || (want_enable && s1_lv_beef_valid(st))) && !s1_lv_is_playback(st))
        return 1;
    if (st && st->pending_disable && !s1_lv_is_playback(st) && s1_lv_is_suppressed(st) == 0u) {
        s1_lv_restore_slot1(st);
        s1_lv_mark_force_dirty(st);
        st->pending_disable = 0u;
    }
    return next_style ? next_style(style) : 0;
}

/* Observe the actual next-hop tuple at the forwarding boundary. */
static inline void s1_lv_forward(S1LvAvioState *st,s1_lv_apply_fn next,unsigned reason,
                                 unsigned slot,unsigned lcd,unsigned hdmi,
                                 unsigned out,unsigned internal,unsigned external) {
    if (st && s1_diag_epoch(st->diag))
        preview_apply_event(st,next ? reason : 2,slot,lcd,hdmi,out,internal,external);
    if (next) next(out,internal,external);
}

static inline void s1_lv_avio_on_apply(S1LvAvioState *st,
                                       uint32_t slot, uint32_t lcd_en, uint32_t hdmi_en,
                                       int want_enable, s1_lv_apply_fn next_apply) {
    if (!s1_lv_is_playback(st)) {
        if (st && want_enable && s1_lv_beef_valid(st)) {
            unsigned external = !st->monitor_buf && hdmi_en == 1;
            s1_lv_bind_slot1(st);
            if (s1_lv_is_suppressed(st) == 0u) {
                if (st->pending_dirty || st->boot_sync) {
                    s1_lv_force_channels(st, external);
                    st->pending_dirty = 0u;
                    st->boot_sync     = 0u;
                }
            } else {
                st->pending_dirty = 1u;
                st->defer_hits++;
            }
            st->pending_disable = 0u;
            st->applied = 1u;
            st->apply_hits++;
            s1_lv_forward(st,next_apply,0,slot,lcd_en,hdmi_en,1,1,external);
            return;
        }
        if (st && (st->applied || st->pending_disable)) {
            s1_lv_restore_slot1(st);
            st->applied = 0u;
            if (s1_lv_is_suppressed(st) == 0u) {
                s1_lv_mark_force_dirty(st);
                st->pending_disable = 0u;
            }
        }
        s1_lv_forward(st,next_apply,0,slot,lcd_en,hdmi_en,slot,lcd_en,hdmi_en);
        return;
    }

    /* Playback / Auto Review HOLD: ALWAYS restore stock Slot 1 and suppress AVIO LUT
     * while our plugin is enabled (SOOC JPEGs are already baked, and videos stay clean!). */
    if (st) {
        if (st->applied || st->hw_lut_on)
            st->pending_dirty = 1u;
        s1_lv_restore_slot1(st);
        st->applied   = 0u;
        st->hw_lut_on = 0u;
    }
    if (want_enable && (lcd_en != 0u || hdmi_en != 0u)) {
        s1_lv_mark_force_dirty(st);
        s1_lv_forward(st,next_apply,4,slot,lcd_en,hdmi_en,0,0,0);
        return;
    }
    s1_lv_forward(st,next_apply,0,slot,lcd_en,hdmi_en,slot,lcd_en,hdmi_en);
}

/* Single hardware choke-point hook @ S1_SITE_AVIO_HW_LUT_PUSH (0x0056C558 -> BL 0x002BEBC0).
 * Catches EVERY HW 3D-LUT push (AVIO_ViewAssistSetup AND 0x004D4136 plane-switch repush!):
 *   - cfg[0] == 0: OFF -> track hw_lut_on = 0, pass through
 *   - cfg[0] == 2: HLG -> pass through untouched
 *   - cfg[0] == 1: V-Log / custom 3D-LUT -> if Playback && want_enable, force OFF (zeroed cfg)! */
static inline uint32_t s1_lv_avio_on_hw_push(S1LvAvioState *st,
                                             uint32_t output, uint32_t layer,
                                             const void *cfg68, int want_enable,
                                             s1_lv_hw_push_fn next_hw_push, uint32_t *forwarded) {
    uint32_t cfg_type = cfg68 ? *(const uint32_t *)cfg68 : 0u;
    if (cfg_type == 1u) {
        if (want_enable && s1_lv_is_playback(st)) {
            uint32_t off_cfg[17];
            if (forwarded) *forwarded=0;
            for (uint32_t i = 0u; i < 17u; ++i) off_cfg[i] = 0u;
            if (st) {
                s1_lv_restore_slot1(st);
                st->applied       = 0u;
                st->hw_lut_on     = 0u;
                st->pending_dirty = 1u;
                st->pb_block_hits++;
            }
            return next_hw_push ? next_hw_push(output, layer, off_cfg) : 0u;
        }
        if (st && output <= 1u)
            st->hw_lut_on = 1u;
    } else if (cfg_type == 0u) {
        if (st && output <= 1u)
            st->hw_lut_on = 0u;
    }
    return next_hw_push ? next_hw_push(output, layer, cfg68) : 0u;
}

#endif /* S1_LUT_LV_AVIO_H */
