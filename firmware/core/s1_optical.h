/* Included by s1_ui_mgr.c: page entry, progress and skin registration
 * remain under the existing UI owner. No catalog work on idle ticks. */
#include "../../features/film_optical/film_develop_ui.h"

_Static_assert(sizeof(FoOverlay) == S1_F2_OVERLAY_BYTES, "F2 overlay ABI");
static struct {
    const S1UiPage *page;
    S1F2Event event;
} external_pages[1];
static S1F2Develop develop_key_cb;
static S1F2Render optical_render;
static FoOverlay optical_view;
static unsigned optical_visible, optical_lock;
/* Even = pending, odd = swapped. A late return from either swap entry
 * cannot acknowledge a newer frame, even across cancel/restart. */
static unsigned optical_serial, optical_ticket;
/* CDU publishes; uiTSK292 owns stock dirty; PB1 owns swap evidence.
 * None of the three waits for either of the others. Zero is stopped. */
static unsigned shot_ticket, shot_shown, shot_swapped, shot_progress;
static unsigned shot_drawn, shot_commits, shot_prep_at, shot_result_at, shot_failed_run;
static unsigned shot_retired; /* timer consumer suppresses display; never takes producer ownership */
static unsigned shot_requested, shot_requested_progress, shot_painted, shot_cleared;
#define SHOT_DRAWN_TAG(t) (((t) & 0x00fffff8u) << 8)
enum { SHOT_PREP_MS = 100, SHOT_RESULT_MS = 1000 };

static uint32_t ui_now_tick_ms(void);
static int ui_request_shot_paint(void);

static uint32_t shot_now(void)
{
#ifndef S1_HOST_TEST
    return *(const volatile uint32_t *)(uintptr_t)S1_VA_RTOS_TICK_MS;
#else
    return ui_now_tick_ms() * 13u;
#endif
}

static unsigned shot_load(void)
{
    return __atomic_load_n(&shot_ticket, __ATOMIC_ACQUIRE);
}

#define S1_SHOT_RECEIPT_IMPL
#include "s1_shot_receipt.h"
#undef S1_SHOT_RECEIPT_IMPL

static unsigned shot_next(unsigned ticket, unsigned phase)
{
    return SHOT_TICKET_BIT | (((ticket & ~7u) + 8u) & ~SHOT_TICKET_BIT) | phase;
}

void s1_ui_shutter_stop(void)
{
    /* Preserve the generation even on repeated stop/init in resident RAM. */
    unsigned ticket = shot_load();
    __atomic_store_n(&shot_ticket, ticket & ~SHOT_TICKET_BIT & ~7u, __ATOMIC_RELEASE);
}

static void shutter_ui_init(void)
{
    shot_requested = shot_requested_progress = 0;
    shot_cleared = __atomic_load_n(&shot_painted, __ATOMIC_ACQUIRE);
    __atomic_store_n(&shot_retired, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&shot_ticket, shot_next(shot_load(), 0), __ATOMIC_RELEASE);
}

static int shot_expired(unsigned phase)
{
    if (phase == S1_SHOT_PREP)
        return shot_now() - __atomic_load_n(&shot_prep_at, __ATOMIC_RELAXED) >= SHOT_PREP_MS;
    if (phase == S1_SHOT_DONE || phase == S1_SHOT_ABORT)
        return shot_now() - __atomic_load_n(&shot_result_at, __ATOMIC_RELAXED) >= SHOT_RESULT_MS;
    return 0;
}

unsigned s1_ui_shutter_ticket(void)
{
    unsigned ticket = shot_load();
    unsigned phase = ticket & 7u;
    return phase && __atomic_load_n(&shot_retired, __ATOMIC_ACQUIRE) != ticket &&
           !shot_expired(phase) ? ticket : 0;
}

static unsigned shot_read_progress(void)
{
    return __atomic_load_n(&shot_progress, __ATOMIC_ACQUIRE);
}

unsigned s1_ui_shutter_progress(unsigned ticket)
{
    unsigned progress = shot_read_progress();
    return shot_load() == ticket ? progress : 0;
}

unsigned s1_ui_optical_ticket(void)
{
    return __atomic_load_n(&optical_ticket, __ATOMIC_ACQUIRE);
}

void s1_ui_shutter_swapped(unsigned ticket, unsigned progress)
{
    if (!(shot_load() & SHOT_TICKET_BIT)) return;
    __atomic_store_n(&shot_painted, ticket, __ATOMIC_RELEASE);
    if (s1_ui_shutter_ticket() != ticket) return;
    unsigned phase = ticket & 7u;
    if (phase == S1_SHOT_RUN && progress) {
        unsigned tag = SHOT_DRAWN_TAG(ticket);
        unsigned prev = __atomic_load_n(&shot_drawn, __ATOMIC_ACQUIRE);
        /* Two distinct PB1 surfaces may finish out of order. Never regress
         * or credit the producer's current value to an older swap. */
        while ((prev & ~2047u) == tag && (tag | progress) > prev)
            if (__atomic_compare_exchange_n(&shot_drawn, &prev, tag | progress, 0,
                                            __ATOMIC_RELEASE, __ATOMIC_RELAXED)) break;
        __atomic_add_fetch(&shot_swapped, 1, __ATOMIC_RELAXED);
    } else if (phase == S1_SHOT_PREP) {
        unsigned pending = ticket & ~7u;
        __atomic_add_fetch(&shot_swapped, 1, __ATOMIC_RELAXED);
        (void)__atomic_compare_exchange_n(&shot_shown, &pending, ticket, 0,
                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
}

void s1_ui_optical_swapped(unsigned ticket)
{
    if (ticket & SHOT_TICKET_BIT) return;
    if (ticket && !(ticket & 1))
        __atomic_compare_exchange_n(&optical_ticket, &ticket, ticket | 1, 0,
                                    __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

static int shutter_ui(unsigned phase)
{
    unsigned prev = shot_load();
    if (!(prev & SHOT_TICKET_BIT)) return 0;
    if (phase == S1_SHOT_QUERY)
        /* Timeout limits acquisition, not consumption of this generation's
         * already successful PREP when CDU is rescheduled a little late. */
        return (prev & 7u) == S1_SHOT_PREP &&
               __atomic_load_n(&shot_shown, __ATOMIC_ACQUIRE) == prev && shot_load() == prev;
    if (phase > S1_SHOT_ABORT) return 0;
    /* Early CDU refusal may publish ABORT without ever publishing PREP. */
    if (phase == S1_SHOT_DONE && (prev & 7u) != S1_SHOT_RUN) return 0;
    if (phase == S1_SHOT_RUN && ((prev & 7u) != S1_SHOT_PREP ||
                               __atomic_load_n(&shot_shown, __ATOMIC_ACQUIRE) != prev))
        return 0;
    unsigned ticket = shot_next(prev, phase);
    if (phase == S1_SHOT_PREP) {
        /* Do not carry the preceding photo's last stage into a new PREP.
         * Its completed diagnostic record already belongs to Slot 7. */
        __atomic_store_n(&shot_progress, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&shot_prep_at, shot_now(), __ATOMIC_RELAXED);
        sdr_anchor_flags = sdr_candidate_ticket == prev ? SDR_START_VALID : 0;
        sdr_start_at = sdr_anchor_flags ? sdr_candidate_at : 0;
        sdr_finish_at = 0;
        sdr_candidate_ticket = 0;
        __atomic_store_n(&shot_shown, ticket & ~7u, __ATOMIC_RELEASE);
    } else if (phase == S1_SHOT_RUN) {
        __atomic_store_n(&shot_progress, S1_SHOT_LUT << 8, __ATOMIC_RELEASE);
        __atomic_store_n(&shot_drawn, SHOT_DRAWN_TAG(ticket), __ATOMIC_RELEASE);
        sdr_run_at = shot_now();
    } else {
        __atomic_store_n(&shot_failed_run, (prev & 7u) == S1_SHOT_RUN, __ATOMIC_RELAXED);
        __atomic_store_n(&shot_result_at, shot_now(), __ATOMIC_RELAXED);
    }
    int published = __atomic_compare_exchange_n(&shot_ticket, &prev, ticket, 0,
                                                 __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    if (published && phase > S1_SHOT_RUN && (prev & 7u) == S1_SHOT_RUN)
        sdr_publish(prev, __atomic_load_n(&shot_result_at, __ATOMIC_RELAXED));
    return published;
}

/* Before the existing stock display callback, make changed, uncovered content
 * eligible for stock consumption. A pending stock dirty bit already represents
 * the newest content: no queue traffic or retries for an unchanged value. */
void s1_ui_shutter_tick(void)
{
    unsigned raw = shot_load();
    unsigned phase = raw & 7u;
    if (!(raw & SHOT_TICKET_BIT)) return;
    if (phase == S1_SHOT_RUN) s1_ui_shot_observe(raw, SDR_UI_TICK);
    unsigned painted = __atomic_load_n(&shot_painted, __ATOMIC_ACQUIRE);
    unsigned ticket = phase && __atomic_load_n(&shot_retired, __ATOMIC_ACQUIRE) != raw ? raw : 0;
    if (!ticket && !shot_requested && painted == shot_cleared) return;
    if (ticket && shot_expired(phase)) {
        __atomic_store_n(&shot_retired, ticket, __ATOMIC_RELEASE);
        ticket = 0;
    }
    if (s_prog.active || (phase <= S1_SHOT_RUN && s_ui.mode != S1_UI_MODE_CLOSED)) {
        if (phase == S1_SHOT_RUN) s1_ui_shot_observe(raw, SDR_UI_COVERED);
        ticket = 0;
    }
    unsigned progress = ticket && phase == S1_SHOT_RUN ? s1_ui_shutter_progress(ticket) : 0;
    int same_window = ticket == shot_requested;
    if (same_window && (ticket || painted == shot_cleared)) {
        /* Static artwork. Keep a swap sample when a new processing stage
         * has work, without requesting a redraw for every percentage.
         * A stock repaint can always read the latest, unrounded sample. */
        if (!(progress & 255u) || (progress >> 8) == (shot_requested_progress >> 8)) return;
    }
    if (!ticket) shot_cleared = painted;
    shot_requested = ticket;
    shot_requested_progress = progress;
    if (progress) sdr_progress(ticket);
    if (same_window && progress) {
        unsigned drawn = __atomic_load_n(&shot_drawn, __ATOMIC_ACQUIRE);
        if ((drawn & ~2047u) == SHOT_DRAWN_TAG(ticket) && (drawn & 2047u) >= progress) return;
    }
    if ((shot_load() & SHOT_TICKET_BIT) && ui_request_shot_paint()) {
        __atomic_add_fetch(&shot_commits, 1, __ATOMIC_RELAXED);
        if (progress) s1_ui_shot_observe(ticket, SDR_CORE_DIRTY);
    }
}

/* A result belongs to the shot, not the shared toast buffer. No terminal
 * message says the stock encoder wrote or saved a JPEG. */
const char *s1_ui_shutter_result(unsigned ticket, uint8_t *kind)
{
    if (!ticket || s1_ui_shutter_ticket() != ticket) return 0;
    switch (ticket & 7u) {
    case S1_SHOT_DONE:
        *kind = S1_UI_TOAST_OK;
        return "冲印处理完成 · 由相机保存|Developed · camera handles saving";
    case S1_SHOT_ABORT:
        *kind = S1_UI_TOAST_WARN;
        if (__atomic_load_n(&shot_failed_run, __ATOMIC_RELAXED))
            return "冲印未完成 · 由相机处理|Development did not finish · camera handles output";
        return "本张未冲印：画面或拍摄条件不符|Not developed: display or shot not qualified";
    default:
        return 0;
    }
}

static int optical_presented(void)
{
    return s1_ui_optical_ticket() & 1;
}

static int optical_bind(const S1UiPage *page, S1F2Event event)
{
    if (!page) return -1;
    if (!event) {
        if (external_pages[0].page == page) {
            __atomic_store_n(&external_pages[0].event, 0, __ATOMIC_RELEASE);
            external_pages[0].page = 0;
            __atomic_store_n(&develop_key_cb, 0, __ATOMIC_RELEASE);
            ui_sync_long_press_bindings();
        }
        return 0;
    }
    if (s_loading_slot != 7) return -1;
    for (unsigned i = 0; i < attached_count; ++i)
        if (attached[i].row.u.subpage.page == page) {
            external_pages[0].page = page;
            __atomic_store_n(&external_pages[0].event, event, __ATOMIC_RELEASE);
            return 0;
        }
    return -1;
}

static int bind_develop_key(const S1UiPage *page, S1F2Develop cb)
{
    if (!page || !cb || s_loading_slot != 7 || lut_tab < 0 || page != external_pages[0].page ||
        !external_pages[0].event) return -1;
    __atomic_store_n(&develop_key_cb, cb, __ATOMIC_RELEASE);
    ui_sync_long_press_bindings();
    return 0;
}

/* Free the prompt for a new explicit action. Retire only the observed
 * terminal ticket, never PREP/RUN or a later shot's completion. */
static void acknowledge_shot_result(void)
{
    unsigned ticket = s1_ui_shutter_ticket();
    if ((ticket & 7u) == S1_SHOT_DONE || (ticket & 7u) == S1_SHOT_ABORT)
        __atomic_store_n(&shot_retired, ticket, __ATOMIC_RELEASE);
}

static void optical_develop_key(void)
{
    S1F2Develop cb = __atomic_load_n(&develop_key_cb, __ATOMIC_ACQUIRE);
    if (!cb) return;
    acknowledge_shot_result();
    int rc = cb();
    if (rc >= 0)
        s1_ui_show_toast(rc ? "预约已取消|Cancelled" :
                         "正在准备 · 冲印较慢 · BACK 取消|Preparing · slow process · BACK to cancel",
                         S1_UI_TOAST_INFO);
}

static void optical_enter(const S1UiPage *page)
{
    S1F2Event event = __atomic_load_n(&external_pages[0].event, __ATOMIC_ACQUIRE);
    if (event && external_pages[0].page == page) event(S1_F2_OPEN, 0, 0, 0, 0);
}

static void optical_rescan(unsigned drive, unsigned built, unsigned hits, unsigned failed)
{
    S1F2Event event = external_pages[0].event;
    if (event && drive < 2) event(S1_F2_RESCAN, drive, built, hits, failed);
}

/* Advance Film work from the existing UI heartbeat. */
void s1_ui_style_tick(void)
{
    S1F2Event film = __atomic_load_n(&external_pages[0].event, __ATOMIC_ACQUIRE);
    if (film) film(S1_F2_FILM_TICK, 0, 0, 0, 0);

}

static int optical_renderer(S1F2Render render)
{
    if (!render || s_loading_slot != 6 || s_skin_owner != 6) return -1;
#ifndef S1_HOST_TEST
    if (!skin_code((uintptr_t)render)) return -1;
#endif
    __atomic_store_n(&optical_render, render, __ATOMIC_RELEASE);
    return 0;
}

/* One publisher, nonwaiting reader. Never draw while holding the copy
 * guard. A contended animation frame falls back to the generic progress
 * panel; withdrawal never waits for a display callback. */
static int optical_overlay(const FoOverlay *v, unsigned bytes)
{
    if (bytes != sizeof optical_view) return -1;
    if (!v) {
        __atomic_store_n(&optical_ticket, 0, __ATOMIC_RELEASE);
        if (__atomic_exchange_n(&optical_visible, 0, __ATOMIC_ACQ_REL))
            s1_ui_set_progress(0, 0, 0, 0, 0, 0);
        return 0;
    }
    if (v->enabled != 1 || v->percent > 100 ||
        (s_prog.active && !__atomic_load_n(&optical_visible, __ATOMIC_ACQUIRE)))
        return -1;
    if (__atomic_exchange_n(&optical_lock, 1, __ATOMIC_ACQUIRE)) return -1;
    optical_view = *v;
    __atomic_store_n(&optical_visible, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&optical_lock, 0, __ATOMIC_RELEASE);
    s1_ui_set_progress(1, 1, 1, v->percent, v->phase == FO_CACHE_WARM ? "正在预热 · 光学缓存" :
                       "正在冲印 · " FO_SLOW_WARNING, FO_BACK_HINT);
    /* Publish only after BOTH render paths have the new data. */
    optical_serial += 2;
    if (!optical_serial) optical_serial = 2;
    __atomic_store_n(&optical_ticket, optical_serial, __ATOMIC_RELEASE);
    s1_ui_invalidate();
    return 0;
}

int s1_ui_draw_optical(const S1UiSkinDraw *draw)
{
    /* Only render_progress_modal enters here, under s_render_busy.
     * The producer can publish the next snapshot while VG draws this one. */
    static FoOverlay view;
    S1F2Render render = __atomic_load_n(&optical_render, __ATOMIC_ACQUIRE);
    if (!render || !ui_active_skin() || !__atomic_load_n(&optical_visible, __ATOMIC_ACQUIRE) ||
        __atomic_exchange_n(&optical_lock, 1, __ATOMIC_ACQUIRE))
        return 0;
    view = optical_view;
    __atomic_store_n(&optical_lock, 0, __ATOMIC_RELEASE);
    return render(draw, &view);
}

static int shutter_held(void);

static void film_refresh(unsigned progress)
{
    if ((s1_ui_shutter_ticket() & 7u) != S1_SHOT_RUN) return;
    /* Legacy film_refresh(0) is only a hint to re-submit. The stock level
     * already coalesces outstanding work; never make an empty repoke. */
    if ((progress & 255u) > 100 || progress >> 8 > S1_SHOT_GRAIN ||
        progress <= shot_read_progress()) return;
    __atomic_store_n(&shot_progress, progress, __ATOMIC_RELEASE);
}

static unsigned film_window(void)
{
    return s_ui.mode == S1_UI_MODE_CLOSED && !s_prog.active && !shutter_held() &&
           s1_key_get_screen_state() == S1_KEY_SCOPE_LIVEVIEW;
}

static unsigned shot_swaps(void)
{
    return __atomic_load_n(&shot_swapped, __ATOMIC_RELAXED);
}

static unsigned shot_display(unsigned *commits)
{
    *commits = __atomic_load_n(&shot_commits, __ATOMIC_RELAXED);
    unsigned ticket = s1_ui_shutter_ticket();
    unsigned drawn = __atomic_load_n(&shot_drawn, __ATOMIC_ACQUIRE);
    if ((ticket & 7u) == S1_SHOT_RUN) {
        sdr_finish_at = shot_now();
#ifndef S1_HOST_TEST
        sdr_anchor_flags = (sdr_anchor_flags & SDR_START_VALID) | SDR_FINISH_VALID | SDR_STOCK_VALID | sdr_stock() << 27;
#else
        sdr_anchor_flags |= SDR_FINISH_VALID;
#endif
    } else if ((ticket & 7u) != S1_SHOT_PREP) {
        sdr_candidate_ticket = shot_load();
        sdr_candidate_at = shot_now();
    }
    return (ticket & 7u) == S1_SHOT_RUN && (drawn & ~2047u) == SHOT_DRAWN_TAG(ticket) ?
           drawn & 2047u : 0;
}

const S1OpticalV1 s1_optical_v1 = {.version = S1_F2_V1,
                                   .bytes = sizeof(S1OpticalV1),
                                   .bind = optical_bind,
                                   .rescan = optical_rescan,
                                   .renderer = optical_renderer,
                                   .overlay = optical_overlay,
                                   .presented = optical_presented, .shutter_ui = shutter_ui,
                                   .film_window = film_window, .shot_swaps = shot_swaps,
                                   .film_refresh = film_refresh, .shot_display = shot_display,
                                   .bind_develop_key = bind_develop_key};
