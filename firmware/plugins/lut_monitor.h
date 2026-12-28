/* Slot 0 only. The monitor owns a neutral display cube,
 * never the photo grid. All builds run from the configuration heartbeat. */
typedef uint16_t MonitorCube[S1L_BEEF9_WORDS];
_Static_assert(sizeof(MonitorCube) == 2944 && !(sizeof(MonitorCube) % 64), "AVIO block");
typedef struct {
    MonitorCube data;
    uint32_t octants[16];
} MonitorBlock;
#ifdef S1_HOST_TEST
#define S1_AVIO_STABLE_DESC 1
#endif
_Static_assert(sizeof(MonitorBlock) == 3008, "aligned BEEF and descriptor");
/* 13 gains, each OFF/limited/full FC, minus OFF at unity. EI base
 * labels and the guide geometry do not affect the cube. Five blocks
 * per allocation bounds the shared heap record cost without requiring
 * a 114 KiB contiguous span. The last page has exactly three blocks. */
enum {
    MON_GRADES = 13 * 3 - 1,
    MON_PAGE = 5,
    MON_PAGES = (MON_GRADES + MON_PAGE - 1) / MON_PAGE,
    MON_NEUTRAL = 6 * 3,
    MON_HEAP_BYTES = MON_GRADES * sizeof(MonitorBlock)
};
_Static_assert(MON_HEAP_BYTES == 114304 && MON_PAGES == 8, "monitor heap ceiling");

static const uint8_t preview_counts[] = {125, 100, 100, 80, 100, 80, 80, 64};

static void preview_pack_descriptor(uint32_t *octants, const uint16_t *cube)
{
    uint32_t address = (uint32_t)(uintptr_t)cube + 4u;
    for (unsigned n = 0; n < 8; ++n) {
        octants[2*n] = preview_counts[n];
        octants[2*n+1] = address;
        address += 4 * preview_counts[n];
    }
}

static void preview_prepare_source(const uint16_t *cube)
{
    if (!cube) return;
    for (unsigned i = 0; i < 3; ++i) {
        if (cube != source_bank(i) || source_octants[i][0]) continue;
        preview_pack_descriptor(source_octants[i], cube);
        if (s_api && s_api->dcache_clean)
            s_api->dcache_clean((uint32_t)(uintptr_t)source_octants[i], sizeof source_octants[i]);
        s1_bake_dsb();
    }
}

static struct {
    MonitorBlock *pages[MON_PAGES];
    uint8_t grade_block[MON_GRADES]; /* 1-based index, heartbeat only */
    uint32_t count; /* published only after data/descriptor cache clean */
    uint8_t ready, internal, stock_slot, pending_restore, external, retry, error, ticked;
    uint8_t armed, stock_lcd, attempts, mem_failed, pushed_layer, plain_miss;
    uint16_t lcd_gen, lcd_route;
    uint8_t lcd_samples;
    uint16_t arm_gen;
    uint16_t probe_gen;
    uint8_t probe, push_error;
    uint16_t try_gen, snap_gen;
    uint8_t snap_status, gate;
    uint32_t redraw;
} s_preview;

static MonitorBlock *preview_block(unsigned i)
{
    return &s_preview.pages[i / MON_PAGE][i % MON_PAGE];
}

/* Native cfg68 refers to the first node, not necessarily the currently
 * bound cube. Recognize every published address, including after OFF. */
static const MonitorBlock *preview_owned(uint32_t first)
{
    unsigned n = __atomic_load_n(&s_preview.count, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < n; i += MON_PAGE) {
        const MonitorBlock *page = s_preview.pages[i / MON_PAGE];
        uint32_t delta = first - ((uint32_t)(uintptr_t)page + 4u);
        unsigned used = n - i < MON_PAGE ? n - i : MON_PAGE;
        if (delta < used * sizeof *page && delta % sizeof *page == 0)
            return &page[delta / sizeof *page];
    }
    return 0;
}

/* Production and the real pinned consumer replay use the same read-only
 * RAM observer. The old portable UI mock has no native consumer state. */
#if !defined(S1_HOST_TEST) || defined(S1_AVIO_CONSUMER)
#define PREVIEW_CONSUMER 1
#define LCD_RECEIVER 0x026E9B04u /* 2BED64..7A: layer, then copied 68-byte cfg */
#define LCD_PENDING  0x02C6B510u /* 2BECF6..2BED06: output ID and descriptor */
#define LCD_DIRTY    0x026E9AF8u /* 2BED1C publishes, 2BEDCC clears after upload */
#define LCD_FORMAT   (S1_VA_AVIO_CH0_BASE + 0x928u) /* RAM shadow, never MMIO */
/* 48AAD6 sets this in RAM. 48AC82 clears it after 48AC7C writes the
 * format port. The independent +20bc request can span more fields. */
#define LCD_FMT_DUE  (S1_VA_AVIO_CH0_BASE + 0x20c0u)
#define LCD_RAM32(a) (*(volatile const uint32_t *)(uintptr_t)(a))
#define LCD_RAM8(a)  (*(volatile const uint8_t *)(uintptr_t)(a))
static struct {
    uint32_t descriptor;
#ifdef SOURCE_PROOF
    uint32_t ticket, serial, confirmed;
#else
    uint32_t before_format;
    uint8_t seen_dirty;
#endif
    uint8_t samples, phase, seen_receiver;
} s_consume;

static void preview_expect(uint32_t descriptor, unsigned layer)
{
    if (s_lv.monitor_pushed && s_preview.pushed_layer == layer &&
        __atomic_load_n(&s_consume.descriptor, __ATOMIC_ACQUIRE) == descriptor &&
        s_consume.phase == S1_MON_TAKEN) return; /* same immutable table already observed */
#ifdef SOURCE_PROOF
    __atomic_store_n(&s_consume.ticket, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_consume.confirmed, 0, __ATOMIC_RELAXED);
#else
    s_consume.before_format = LCD_RAM32(LCD_FORMAT);
    s_consume.seen_dirty = 0;
#endif
    __atomic_store_n(&s_consume.descriptor, descriptor, __ATOMIC_RELEASE);
#ifdef SOURCE_PROOF
    __atomic_store_n(&s_consume.ticket, (++s_consume.serial << 2) | layer, __ATOMIC_RELEASE);
#endif
    s_consume.samples = s_consume.seen_receiver = 0;
    s_consume.phase = S1_MON_QUEUED;
}

static unsigned preview_progress(void)
{
    unsigned phase = s_consume.phase;
    if (phase == S1_MON_TAKE_UNKNOWN || phase == S1_MON_STOCK_OFF ||
        phase == S1_MON_TABLE_REPLACED) return phase;
#ifdef SOURCE_PROOF
    uint32_t ticket = __atomic_load_n(&s_consume.ticket, __ATOMIC_ACQUIRE);
#endif
    uint32_t type = LCD_RAM32(LCD_RECEIVER + 4);
    uint32_t descriptor = LCD_RAM32(LCD_RECEIVER + 52);
    uint32_t format = LCD_RAM32(LCD_FORMAT);
    unsigned dirty = LCD_RAM8(LCD_DIRTY);
    uint32_t wanted = __atomic_load_n(&s_consume.descriptor, __ATOMIC_ACQUIRE);
    unsigned matches = type == 1 && wanted && descriptor == wanted &&
        LCD_RAM32(LCD_RECEIVER) == s_preview.pushed_layer &&
        LCD_RAM32(LCD_PENDING) == 0 && LCD_RAM32(LCD_PENDING + 4) == descriptor;
    /* Ignore a visibly torn cross-task observation. Never infer an epoch or
     * reader-drain fence from the producer's mutable shadow fields. */
    if (dirty != LCD_RAM8(LCD_DIRTY) || type != LCD_RAM32(LCD_RECEIVER + 4) ||
        descriptor != LCD_RAM32(LCD_RECEIVER + 52))
        return ++s_consume.samples >= 24 ? (s_consume.phase = S1_MON_TAKE_UNKNOWN) : S1_MON_UPLOADING;
    if (!dirty && (phase == S1_MON_TAKEN || phase == S1_MON_FORMAT_UNKNOWN) && format == 0x00200003u)
        return s_consume.phase = S1_MON_STOCK_OFF;
    if (matches) {
        const uint32_t expected = 0x03200000u | (s_preview.pushed_layer - 1u);
        s_consume.seen_receiver = 1;
        /* A complete bank upload can coexist with an OFF front format. */
        if (!dirty && (LCD_RAM32(LCD_FMT_DUE) || format != LCD_RAM32(LCD_FORMAT)))
            return ++s_consume.samples >= 24 ? (s_consume.phase = S1_MON_TAKE_UNKNOWN) : S1_MON_UPLOADING;
        /* Stock can override the selected layer with control 03200002.
         * Upload still finishes, but neither verified internal layer is
         * selected. Leave the data alone and suppress the legend. */
        if (!dirty && (format == 0x03200002u || LCD_RAM32(S1_VA_AVIO_CH0_BASE + 0x1898u)))
            return s_consume.phase = S1_MON_FORMAT_UNKNOWN;
        if (!dirty && format == expected &&
#ifdef SOURCE_PROOF
            ticket && ticket == __atomic_load_n(&s_consume.confirmed, __ATOMIC_ACQUIRE) &&
            ticket == __atomic_load_n(&s_consume.ticket, __ATOMIC_ACQUIRE)) {
#else
            (s_consume.seen_dirty || s_consume.before_format != expected ||
             phase == S1_MON_TAKEN)) {
#endif
            s_consume.samples = 0;
            return s_consume.phase = S1_MON_TAKEN;
        }
#ifndef SOURCE_PROOF
        if (dirty) s_consume.seen_dirty = 1;
#endif
    } else if (s_consume.seen_receiver) {
        if (type != 1 || descriptor != wanted)
            return s_consume.phase = !type && format == 0x00200003u ?
                                     S1_MON_STOCK_OFF : S1_MON_TABLE_REPLACED;
    }
    if (++s_consume.samples >= 24) return s_consume.phase = S1_MON_TAKE_UNKNOWN;
    return s_consume.seen_receiver ? S1_MON_UPLOADING : S1_MON_QUEUED;
}
#endif

/* A new binding can reuse the identical immutable address. Invalidate
 * the receipt on every withdrawal. Ordinary source changes leave it intact. */
static inline void preview_forget_ticket(void)
{
#ifdef PREVIEW_CONSUMER
#ifdef SOURCE_PROOF
    __atomic_store_n(&s_consume.ticket, 0, __ATOMIC_RELEASE);
#endif
    __atomic_store_n(&s_consume.descriptor, 0, __ATOMIC_RELEASE);
#endif
}

static unsigned preview_channel(unsigned c, unsigned black, unsigned k)
{
    if (c <= black) return c;
    unsigned v = black + (((c-black)*k + 524288) >> 20);
    return v > 255 ? 255 : v;
}

static uint32_t preview_rgb(unsigned mode, unsigned k, unsigned r, unsigned g, unsigned b)
{
    int black = mode == 1 ? 16 : 0;
    r = preview_channel(r,black,k);
    g = preview_channel(g,black,k);
    b = preview_channel(b,black,k);
    if (!mode) return r << 16 | g << 8 | b;
    int y = (54*r + 183*g + 19*b + 128) >> 8;
    int level = (y-black)*100, span = mode == 1 ? 219 : 255;
    if (level < 5*span) return 0x8b45ff;
    if (level < 15*span) return 0x2580ff;
    if (level >= 36*span && level < 46*span) return 0x28d66b;
    if (level >= 55*span && level < 70*span) return 0xff80b8;
    if (level >= 98*span) return 0xff3030;
    if (level >= 86*span) return 0xffda28;
    return y*0x010101u;
}

static unsigned preview_u8(unsigned c6) { return (255*c6+31)/63; }
static unsigned preview_u6(unsigned c8) { return (63*c8+127)/255; }

static void preview_build(uint16_t *dst, const uint16_t *source, const S1Monitor *m)
{
    unsigned gain = s1_ei_gain(m->base,m->thirds);
    dst[0] = 0xbeef;
    dst[1] = 1;
    for (unsigned i = 0; i < 729; ++i) {
        unsigned r, g, b, slot;
        if (source) {
            slot = i;
            unsigned lo = source[2+2*i], hi = source[3+2*i];
            r = lo & 63;
            b = (lo >> 6) & 63;
            g = (lo >> 12) | ((hi & 3) << 4);
        } else {
            r = i%9;
            b = i/9%9;
            g = i/81;
            slot = s1_beef9_slot_off(r,g,b);
            r = (63*r+4)/8;
            g = (63*g+4)/8;
            b = (63*b+4)/8;
        }
        unsigned rgb = preview_rgb(m->false_color,gain,preview_u8(r),preview_u8(g),preview_u8(b));
        r = preview_u6(rgb >> 16);
        g = preview_u6(rgb >> 8 & 255);
        b = preview_u6(rgb & 255);
        uint16_t lo = (uint16_t)(r | b << 6 | (g & 15) << 12);
        unsigned hi = g >> 4;
        dst[2+2*slot] = lo;
        dst[3+2*slot] = hi;
    }
    for (unsigned i = 1460; i < S1L_BEEF9_WORDS; ++i) dst[i] = 0;
}

static int preview_hlg(void)
{
    if (!s_api->style_from_fw_raw || !s_api->style_get_fw_raw ||
        s_api->style_from_fw_raw(s_api->style_get_fw_raw()) == S1_STYLE_HLG) return 1;
#ifdef S1_HOST_TEST
    const S1LvMockHw *hw = s_lv.mock_hw;
    return hw && (hw->lcd_type == 2 || hw->cached_type[0] == 2);
#else
    return *(volatile const uint8_t *)S1_RAM_LV_LCD_TYPE == 2 ||
           *(volatile const uint32_t *)S1_RAM_LV_CACHED_TYPE == 2;
#endif
}

static int preview_has_source(void)
{
    return s_guest || (s_enabled && s_comp_ready && s_beef_ready);
}

static void preview_apply_event(const S1LvAvioState *st, unsigned rr, unsigned slot, unsigned lcd,
                                unsigned hdmi, unsigned out, unsigned internal, unsigned external)
{
    S1_OBSERVE(st->diag, 'A', rr,
               rr == 1   ? 0x3f8
               : rr == 2 ? 0x3c7
                         : 0x3ff,
               slot, lcd, hdmi, out, internal, external, preview_has_source() ? st->source_gen : 0,
               st->monitor_gen, s_preview.internal, s_preview.stock_slot);
}

/* G.RR is also the diagnostic code. Only the legacy combined apply
 * requires the preference to be off; a preference is not a route. */
static void preview_decision(const S1Monitor *m, unsigned stage, unsigned rr, const uint32_t *route)
{
    uint32_t epoch = s1_diag_epoch(s_lv.diag);
    if (!epoch) return;
    uint32_t w[10];
    unsigned valid = m ? 0x9f : 0x95;
    w[0] = stage;
    w[2] = preview_has_source() ? s_lv.source_gen : 0;
    w[4] = s_preview.ready | s_preview.internal << 1 | !!s_enabled << 2 | s_guest << 3 | s_comp_ready << 4 |
           s_beef_ready << 5 | !!s_lv.monitor_buf << 6 | s_lv.applied << 7 | s_lv.pending_dirty << 8 |
           s_preview.pending_restore << 9;
    w[7] = s_pb_entering;
    if (m) {
        w[1] = m->generation;
        w[3] =
            m->false_color | m->base << 8 | (unsigned)(uint8_t)m->thirds << 16 | (unsigned)m->applied << 24;
    }
    if (route && rr != 0x10 && rr != 0x12) {
        valid |= 0x60;
        w[5] = route[0];
        w[6] = route[0] == 2;
        if (rr != 0x13) {
            valid |= 0x200;
            w[9] = route[1];
        }
        if (rr == 0x1e) {
            valid |= 0x100;
            w[8] = route[2];
        }
    }
    s_lv.diag->emit(epoch, S1_DIAG_TAG('G', rr, valid), w);
}

static void preview_event(const S1Monitor *m, unsigned stage, unsigned rr)
{
    preview_decision(m, stage, rr, 0);
}

static unsigned preview_gate(unsigned stage, const S1Monitor *m)
{
    unsigned rr = 0x10, valid = 0, candidate = 0, request = 0;
    uint32_t epoch;
    uint32_t x[10], route[3];
    if (!s_preview.ready) goto decided;
    if (s_pb_entering) {
        rr = 0x12;
        goto decided;
    }
    route[0] = s1_lv_disp_mode(&s_lv);
    if (route[0] != 1) {
        rr = 0x13;
        goto decided;
    }
    route[1] = s_api->key_get_screen_state();
    if (route[1] != S1_KEY_SCOPE_LIVEVIEW) {
        rr = 0x14;
        goto decided;
    }
    x[1] = s_api->style_get_fw_raw();
    x[2] = s_api->style_from_fw_raw(x[1]);
    valid = 6;
    if (!x[2])
        rr = 0x15;
    else if (x[2] == S1_STYLE_HLG)
        rr = 0x16;
    else {
#ifdef S1_HOST_TEST
        S1LvMockHw *hw = s_lv.mock_hw;
        if (!hw || hw->pb1_missing) {
            rr = 0x17;
            goto decided;
        }
        const uint32_t *cache = hw->cached_type;
#define VIEW(sym, field) hw->field
#define OTHER_MASKS hw->external_masks
#define LCD_SLOT hw->lcd_slot
#define CORE_SLOT hw->cached_slot[0]
#else
        if (*(volatile const uint32_t *)S1_DOMAIN_PB1_BASE != S1_DOMAIN_PB1_MAGIC) {
            rr = 0x17;
            goto decided;
        }
        const volatile uint32_t *cache = (const volatile uint32_t *)S1_RAM_LV_CACHED_TYPE;
#define VIEW(sym, field) (*(volatile const uint8_t *)(sym))
#define OTHER_MASKS (VIEW(S1_RAM_LV_FORCE_REPUSH + 13u, unused) | \
                     VIEW(S1_RAM_LV_FORCE_REPUSH + 14u, unused))
#define LCD_SLOT VIEW(S1_RAM_LV_LCD_TYPE + 1u, unused)
#define CORE_SLOT cache[6]
#endif
        /* Never prefetch the next volatile operand for diagnostics. */
        valid |= 8;
        if ((x[3] = VIEW(S1_RAM_HDMI_RAW_FLAG, hdmi_raw)))
            rr = 0x18;
        else if ((valid |= 32, x[5] = VIEW(S1_RAM_LV_HDMI_TYPE, hdmi_type)))
            rr = 0x19;
        else if ((request = VIEW(S1_RAM_LV_REQUEST_HDMI, hdmi_request)) > 1)
            rr = 0x4b;
        else if (s_preview.external || OTHER_MASKS)
            rr = 0x4c;
        else {
#ifdef S1_HOST_TEST
            x[8] = hw->gui_output;
#else
            x[8] = *(volatile const uint32_t *)S1_PB1_GUI_OUT_MODE_VA;
#endif
            valid |= 256;
            unsigned mask;
            if (x[8] && x[8] != 1 && x[8] != 12)
                rr = 0x1b;
            else if ((valid |= 128, x[7] = cache[1] | cache[2]))
                rr = 0x1d;
            else if ((valid |= 16, x[4] = VIEW(S1_RAM_LV_LCD_TYPE, lcd_type)) > 1)
                rr = 0x1a;
            else if ((valid |= 64, x[6] = cache[0]) > 1)
                rr = 0x1c;
            /* 4D40E8 uses 0x70 for an automatic repush edge, not as
             * permission for an explicit apply. Stock STD HUD is 0x8B. */
            else if (!(mask = s1_lv_plane_mask(&s_lv)))
                rr = 0x4d;
            /* On menu return, the UI can be live for five scans while
             * both LCD fields still describe the menu. Wait on this
             * specific pair, without imposing a mask on other modes. */
            else if ((mask & ~0x30u) == 0x88 && VIEW(S1_RAM_LV_PLANE_REASON1, plane_reason1) == 0xf8)
                rr = 0x4e;
            else {
                unsigned sup = route[2] = s1_lv_is_suppressed(&s_lv);
                valid |= 512;
                x[9] = sup & 255;
                if (sup) rr = 0x1e;
                else if (request || s_lv.lcd_only) {
                    /* 4D40E8 can add/remove the two layer record bits
                     * independently of the live HUD reason. Only accept
                     * the verified rear HUD family, not arbitrary masks. */
                    rr = 0x4f;
#ifdef S1_HOST_TEST
                    if (!hw->lcd_apply) goto decided;
#else
                    if (*(volatile const uint32_t *)S1_FW_LV_LCD_APPLY != 0x4606b570u ||
                        *(volatile const uint32_t *)(S1_FW_LV_LCD_APPLY + 4) != 0xffc4f7ffu) goto decided;
#endif
                    if ((mask & ~0x30u) != 0x8b ||
                        (VIEW(S1_RAM_LV_PLANE_REASON1, plane_reason1) & 0x8bu) != 0x8b) goto decided;
                    if (s_lv.lcd_only) rr = 0;
                    else if (stage == 1 && m && (m->base || m->false_color)) {
                        /* Both stock layers agree on the pre-existing
                         * type/slot, so its selection can be restored. */
                        unsigned slot = x[4] ? LCD_SLOT : 0;
                        if (x[4] != x[6] || slot > 4 || (x[4] && slot != CORE_SLOT))
                            goto decided;
                        unsigned tuple = mask | x[4] << 8 | slot << 9 | x[8] << 12;
                        rr = 0x0a;
                        candidate = 1;
                        if (s_preview.lcd_gen != m->generation || s_preview.lcd_route != tuple) {
                            s_preview.lcd_gen = m->generation;
                            s_preview.lcd_route = tuple;
                            s_preview.lcd_samples = 0;
                        }
                        if (++s_preview.lcd_samples >= 3) {
                            s_preview.lcd_samples = 0;
                            s_lv.lcd_only = 1;
                            if (!s_lv.applied || !s1_lv_lcd_selected(&s_lv)) {
                                s_preview.stock_lcd = x[4];
                                s_preview.stock_slot = slot;
                            }
                            rr = 0;
                        }
                    }
                } else rr = (stage != 9 && !s_preview.internal) ? 0x11 : 0;
            }
        }
#undef VIEW
#undef OTHER_MASKS
#undef LCD_SLOT
#undef CORE_SLOT
    }
decided:
    s_preview.gate = rr;
    if (stage == 1 && !candidate) s_preview.lcd_samples = 0;
    epoch = s1_diag_epoch(s_lv.diag);
    if (epoch) {
        if (valid) {
            x[0] = stage << 16 | (m ? m->generation : s_lv.monitor_gen);
            s_lv.diag->emit(epoch, S1_DIAG_TAG('X', rr, valid | 1), x);
        }
        if (rr) preview_decision(m, stage, rr, route);
    }
    return rr;
}

static unsigned preview_status(unsigned rr)
{
    if (!rr) return S1_MON_ACTIVE;
    if (rr == 0x30 || rr == 0x31) return S1_MON_BUSY;
    if (rr == 0x32 || rr == 0x33) return S1_MON_NO_APPLY;
    if (rr == 0x10) return S1_MON_WAIT_AVIO;
    if (rr == 0x11) return s_preview.probe ? s_preview.probe : S1_MON_NO_INTERNAL;
    if (rr == 0x12 || (rr == 0x13 && s1_lv_is_playback(&s_lv))) return S1_MON_PLAYBACK;
    if (rr == 0x13) return S1_MON_DISPLAY;
    if (rr == 0x14) return S1_MON_NOT_LIVE;
    if (rr == 0x17) return S1_MON_NO_PB1;
    if (rr == 0x18) return S1_MON_HDMI_RAW;
    if (rr == 0x1b) return S1_MON_GUI_OUT;
    if (rr == 0x1d) return S1_MON_HDMI_CACHE;
    if (rr == 0x4b) return S1_MON_HDMI_REQ;
    if (rr == 0x0a) return S1_MON_WAIT_LCD;
    if (rr == 0x4f) return S1_MON_LCD_ROUTE;
    if (rr == 0x4d) return S1_MON_NO_PLANE;
    if (rr == 0x4e) return S1_MON_WAIT_PLANE;
    if (rr == 0x16) return S1_MON_HLG;
    if (rr == 0x15 || rr == 0x1a || rr == 0x1c) return preview_hlg() ? S1_MON_HLG : S1_MON_STYLE;
    if (rr == 0x1e) return S1_MON_SUPPRESS;
    return S1_MON_HDMI;
}

/* A display refresh or repush can arrive between the UI publishing a
 * different generation and the next heartbeat. Never forward a stale
 * monitor block in that interval, even on a still-valid physical route. */
static unsigned preview_recheck(unsigned stage, unsigned generation)
{
    S1Monitor current;
    unsigned rr = !s_preview.ready                               ? 0x10
                  : s_reconfig_busy                              ? 0x30
                  : s_batch_busy                                 ? 0x31
                  : s1_imaging(s_api)->monitor_read(S1_MONITOR_V1, &current) ? 0x32
                  : generation != current.generation             ? 0x33
                                                                 : 0;
    if (!rr) return preview_gate(stage, &current);
    preview_event(rr == 0x33 ? &current : 0, stage, rr);
    return rr;
}

static int preview_menu(void)
{
    const S1UiSkinHost *ui = S1_IMAGE_HAS(s_api, skin.ui_skin_host) ? s1_imaging(s_api)->skin.ui_skin_host() : 0;
    return ui && ui->state && ui->state->mode == S1_UI_MODE_MENU;
}

static int preview_requested(S1Monitor *m)
{
    return s_preview.ready && !s_reconfig_busy && !s_batch_busy && !s1_imaging(s_api)->monitor_read(S1_MONITOR_V1, m) &&
           s1_monitor_grade(m) && !preview_menu();
}

#ifndef S1_HOST_TEST
/* Observe only real decision edges while a grade is requested. Do not
 * replace an actionable result on ordinary menu entry, OFF or waits. */
static __attribute__((noinline)) void preview_snapshot(const S1Monitor *m, unsigned status)
{
    if (!S1_IMAGE_HAS(s_api, monitor_snapshot) || !s1_monitor_grade(m) || preview_menu() ||
        status == S1_MON_ACTIVE || status == S1_MON_WAIT_AVIO || status == S1_MON_WAIT_LCD ||
        status == S1_MON_QUEUED || status == S1_MON_UPLOADING || status == S1_MON_WAIT_PLANE ||
        status == S1_MON_NOT_LIVE || status == S1_MON_PLAYBACK ||
        (s_preview.snap_gen == m->generation && s_preview.snap_status == status)) return;
    s_preview.snap_gen = m->generation;
    s_preview.snap_status = status;
    const volatile uint8_t *request = (const volatile uint8_t *)S1_RAM_LV_REQUEST_SLOT;
    const volatile uint8_t *mask = (const volatile uint8_t *)S1_RAM_LV_FORCE_REPUSH + 12;
    const volatile uint8_t *mode = (const volatile uint8_t *)S1_RAM_LV_LCD_TYPE;
    const volatile uint32_t *cache = (const volatile uint32_t *)S1_RAM_LV_CACHED_TYPE;
    S1MonitorSnapshot v = {
        .tick = LCD_RAM32(S1_VA_RTOS_TICK_MS), .gen = m->generation, .status = status, .gate = s_preview.gate,
        .grade = m->false_color | m->base << 8 | (unsigned)(uint8_t)m->thirds << 16,
        .route = LCD_RAM32(S1_RAM_UI_ROUTE), .selector = LCD_RAM32(S1_RAM_UI_SELECTOR),
        .modal = LCD_RAM32(S1_RAM_UI_MODAL), .style = LCD_RAM8(S1_RAM_PHOTO_STYLE),
        .gui = LCD_RAM32(S1_DOMAIN_PB1_BASE) == S1_DOMAIN_PB1_MAGIC ? LCD_RAM32(S1_PB1_GUI_OUT_MODE_VA) : UINT32_MAX,
        .masks = mask[0] | mask[1] << 8 | mask[2] << 16 | (unsigned)LCD_RAM8(S1_RAM_LV_PLANE_REASON1) << 24,
        .request = request[0] | request[1] << 8 | request[2] << 16 | (unsigned)LCD_RAM8(S1_RAM_HDMI_RAW_FLAG) << 24,
        .types = mode[0] | mode[2] << 8 | (cache[0] & 255u) << 16 | cache[1] << 24,
        .slots = mode[1] | mode[3] << 8 | (cache[6] & 255u) << 16 | cache[7] << 24,
        .flags = s_preview.external | s_preview.internal << 8 | s_lv.lcd_only << 9 |
                 (unsigned)!!s_lv.monitor_buf << 10 | s_lv.monitor_pushed << 11 | (cache[2] & 255u) << 16 |
                 (unsigned)LCD_RAM8(S1_RAM_LV_DISP_MODE) << 24,
        .receiver = (LCD_RAM32(LCD_RECEIVER) & 255u) | LCD_RAM32(LCD_RECEIVER + 4) << 8,
        .format = LCD_RAM32(LCD_FORMAT),
        .commit = LCD_RAM8(LCD_DIRTY) | (unsigned)!!LCD_RAM32(LCD_FMT_DUE) << 8 |
                  s_consume.phase << 16 | (unsigned)(status == S1_MON_TAKEN) << 24
    };
    s1_imaging(s_api)->monitor_snapshot(&v);
}
#endif

static void preview_report(const S1Monitor *m, unsigned reason)
{
    if (reason == S1_MON_NOT_LIVE && preview_menu()) return;
    if (S1_IMAGE_HAS(s_api, monitor_report)) s1_imaging(s_api)->monitor_report(m->generation, reason);
#ifndef S1_HOST_TEST
    preview_snapshot(m, reason);
#endif
#ifdef PREVIEW_CONSUMER
    /* Stage 10 is evidence from the display worker's RAM, distinct from
     * a W (producer) record and U (overlay viewport). Keep the per-event
     * acknowledgement tied to this generation even on a late withdrawal. */
    if (reason >= S1_MON_QUEUED && reason <= S1_MON_FORMAT_UNKNOWN && s1_diag_epoch(s_lv.diag)) {
        S1Monitor observed;
        if (!s1_imaging(s_api)->monitor_read(S1_MONITOR_V1, &observed) && observed.generation == m->generation)
            preview_event(&observed, 10, 0x50 + (reason - S1_MON_QUEUED));
    }
#endif
}

/* No implicit firmware refresh follows a Lutista KV change. Ask uiTSK to
 * run its normal decision ONCE per eligible request/route entry. Never
 * synthesize a tuple, arm the branch or acknowledge a table here. */
static unsigned preview_route(const S1Monitor *m)
{
    unsigned rr = preview_gate(1, m);
    if (rr != 0x11) {
        s_preview.probe = 0;
        return rr;
    }
    if (s_preview.probe && s_preview.probe_gen == m->generation) return rr;
    rr = preview_recheck(9, m->generation); /* includes suppression */
    if (rr) return rr;
    s_preview.probe_gen = m->generation;
    s_preview.probe = S1_MON_NO_STYLE_CB;
#ifdef S1_HOST_TEST
    if (s_lv.mock_hw->update_all) s_lv.mock_hw->update_all();
#else
    ((void (*)(void))(uintptr_t)(S1_FW_LV_LUT_UPDATE_ALL | 1u))();
#endif
    s_preview.armed = 0; /* a partial update cannot authorize a later OFF */
    rr = preview_recheck(1, m->generation);
    if (rr != 0x11) s_preview.probe = 0;
    return rr;
}

/* A published table and its descriptor are never overwritten or freed:
 * producer completion is not reader retirement. The bounded cache key
 * ignores the displayed EI base and guides; hits don't regenerate nodes. */
static __attribute__((noinline)) const uint16_t *preview_table(const S1Monitor *m)
{
    int gain = m->base ? m->thirds + 6 : 6;
    unsigned grade = 3u * (unsigned)gain + m->false_color;
    s_preview.error = 0x21;
    if ((unsigned)gain >= 13 || m->base > 2 || m->false_color > 2 || grade == MON_NEUTRAL) return 0;
    unsigned key = grade - (grade > MON_NEUTRAL);
    unsigned i = s_preview.grade_block[key];
    if (i) {
        preview_event(m,2,0x29);
        return preview_block(i - 1)->data;
    }
    i = s_preview.count; /* only the configuration heartbeat appends */
    if (i >= MON_GRADES) return 0; /* invariant; not a normal capacity refusal */
    if (i % MON_PAGE == 0) {
        unsigned blocks = MON_GRADES - i < MON_PAGE ? MON_GRADES - i : MON_PAGE;
        unsigned bytes = blocks * sizeof(MonitorBlock);
        S1HeapStats stats;
        s_api->heap_get_stats(&stats);
        unsigned rr = !stats.pool_size        ? 0x22
                      : stats.free_bytes < bytes   ? 0x23
                      : stats.largest_free < bytes ? 0x24
                                                   : 0;
        if (!rr) {
            MonitorBlock *page = s_api->heap_alloc(bytes, 64);
            if (!page)
                rr = 0x25;
            else if ((uintptr_t)page & 63) {
                s_api->heap_free(page); /* not built or published */
                rr = 0x26;
            } else
                s_preview.pages[i / MON_PAGE] = page;
        }
        S1_OBSERVE(s_lv.diag, 'Q',
                   !rr         ? 5
                   : rr < 0x25 ? 2
                               : rr - 0x22,
                   0x1ff, m->generation, 0, grade + 1, stats.pool_size, stats.free_bytes,
                   stats.largest_free, stats.alloc_count, bytes, 64);
        if (rr) {
            s_preview.error = rr;
            return 0;
        }
    }
    MonitorBlock *block = preview_block(i);
    preview_build(block->data,0,m);
    preview_pack_descriptor(block->octants, block->data);
    s_api->dcache_clean((uint32_t)(uintptr_t)block,sizeof *block);
    s1_bake_dsb();
    s_preview.grade_block[key] = i + 1;
    __atomic_store_n(&s_preview.count, i + 1, __ATOMIC_RELEASE);
    preview_event(m,2,0x2a);
    return block->data;
}

/* Unlink immediately, including while firmware pushes are suppressed.
 * An apply already in progress must finish through its original callback. */
static void preview_unlink(void)
{
    if (!s_lv.monitor_buf) return;
    s1_lv_mark_force_dirty(&s_lv);
    s1_lv_forget_monitor(&s_lv);
    s1_lv_restore_slot1(&s_lv);
    s_lv.applied = s_lv.pending_dirty = 0;
    s_preview.pending_restore = 1;
    s_preview.redraw = UINT32_MAX;
}

static void preview_restore(void)
{
    preview_unlink();
    if (!s_preview.pending_restore) {
        if (!s_lv.hold_source) s_lv.lcd_only = 0;
        return;
    }
    unsigned rr;
    if (s1_lv_is_suppressed(&s_lv)) {
        preview_event(0, 8, 0x46);
        return;
    }
    if (lut_playback_blocked())
        rr = 0x47;
    else if (preview_hlg())
        rr = 0x48;
    /* A stock combined apply also programs the external channel. Only
     * restore it on the same safe internal route, never during HDMI. */
    else if (preview_gate(8, 0))
        return;
    else
        rr = !s_lv.hold_source && preview_has_source() ? 0x49 : 0x4a;
    s_preview.pending_restore = 0;
    preview_event(0, 8, rr);
    if (rr == 0x47) s1_lv_avio_on_pb_enter(&s_lv, 1);
    if (rr == 0x49) s1_lv_avio_sync(&s_lv, 1);
    if (rr == 0x4a) {
        s_lv.hw_lut_on = 0;
        s1_lv_call_fw_apply(&s_lv, s_preview.stock_slot, s_preview.stock_lcd, 0);
    }
    if (!s_lv.hold_source) s_lv.lcd_only = 0;
}

/* Pause an owned ordinary LUT even if this grade has no cube (EI at
 * unity or an allocation refusal). Caller has already checked the
 * route, including whether the stock LCD-only entry is required. */
static void preview_pause_source(void)
{
    if (s_lv.monitor_buf || !s_lv.applied || !preview_has_source()) return;
    volatile uint32_t *slots = s1_lv_slot_ptrs(&s_lv);
    if (slots && slots[1] == s_lv.beef_addr) s1_lv_avio_sync(&s_lv,0);
}

static __attribute__((noinline)) void preview_transform(S1Monitor m)
{
    S1Monitor latest;
    unsigned rr = preview_route(&m);
    unsigned gate = preview_status(rr);
    volatile uint32_t *ptrs = s1_lv_slot_ptrs(&s_lv);
    if (gate != S1_MON_ACTIVE || !ptrs) {
        s_preview.attempts = 0;
        if (!rr) preview_event(&m, 1, 0x1f);
        preview_report(&m, ptrs ? gate : S1_MON_NO_APPLY);
        preview_restore();
        return;
    }
    if (s_preview.try_gen != m.generation) {
        s_preview.try_gen = m.generation;
        s_preview.attempts = s_preview.retry = s_preview.mem_failed = 0;
    }
    /* Retry memory only after a settings generation changes (e.g. OFF
     * and back), not on every heartbeat while an optical cache is busy. */
    if (s_preview.mem_failed) {
        preview_report(&m, S1_MON_NO_MEM);
        preview_restore();
        return;
    }
    int current = s_lv.monitor_buf && s_lv.monitor_gen == m.generation &&
                  ptrs[1] == (uint32_t)(uintptr_t)s_lv.monitor_buf;
    if (current && s_lv.monitor_pushed &&
        (s_preview.pushed_layer != (s1_lv_plane_mask(&s_lv) & 0x10 ? 1u : 2u) ||
         !s1_lv_lcd_selected(&s_lv))) {
        /* Observe a changed stock selection; queue success on the old
         * selection cannot continue to authorize its legend. */
        s_lv.monitor_pushed = s_preview.retry = 0;
        preview_forget_ticket();
        s1_imaging(s_api)->monitor_applied(S1_MONITOR_V1, m.generation, 0);
    }
    if (current && m.applied && s_lv.monitor_pushed && !s_lv.pending_dirty && s_lv.applied) {
#ifdef PREVIEW_CONSUMER
        unsigned phase = preview_progress();
        if (phase != S1_MON_TAKEN) {
            s1_imaging(s_api)->monitor_applied(S1_MONITOR_V1, m.generation, 0);
            preview_report(&m, phase);
            return;
        }
#endif
        preview_event(&m, 1, 0x20);
        return;
    }
    /* No unbounded retry loop on a missing or refused peripheral callback.
     * A new request/route or a subsequent genuine stock event can recover. */
    if (s_preview.attempts >= 3 && !s_lv.monitor_pushed) return;
    const uint16_t *table = preview_table(&m);
    rr = !table ? s_preview.error : preview_recheck(3, m.generation);
    if (rr) {
        if (!table) {
            preview_event(&m, 2, rr);
            s_preview.mem_failed = rr >= 0x22 && rr <= 0x26;
            preview_pause_source(); /* route already qualified above */
        }
        preview_report(&m, rr < 0x20 || rr >= 0x4b    ? preview_status(rr)
                           : rr >= 0x22 && rr <= 0x26 ? S1_MON_NO_MEM
                                                      : S1_MON_NO_APPLY);
        preview_restore();
        return;
    }
    s_preview.pending_restore = 0;
    if (!current || table != s_lv.monitor_buf || s_lv.pending_dirty || !s_lv.applied ||
        (!s_lv.monitor_pushed && !s_preview.retry)) {
        s_lv.monitor_gen = m.generation;
        s_lv.monitor_buf = table;
        s_lv.monitor_pushed = 0;
        s_preview.push_error = S1_MON_NO_PUSH;
        s_preview.retry = 8;
        ++s_preview.attempts;
        s1_lv_avio_sync(&s_lv, 1);
    } else if (s_preview.retry)
        --s_preview.retry;
    rr = s_lv.monitor_buf != table               ? 0x34
         : ptrs[1] != (uint32_t)(uintptr_t)table ? 0x35
         : s_lv.pending_dirty                    ? 0x36
         : !s_lv.applied                         ? 0x37
                                                 : preview_gate(4, &m);
    if (rr) {
        if (rr >= 0x34 && rr <= 0x37) preview_event(&m, 4, rr);
        preview_report(&m, rr >= 0x34 && rr <= 0x37 ? S1_MON_NO_APPLY : preview_status(rr));
        preview_restore();
        return;
    }
    /* Binding a pointer is not evidence of a hardware push. The LCD may
     * still be using the previous table. Retry at a bounded rate. */
#ifdef PREVIEW_CONSUMER
    unsigned phase = s_lv.monitor_pushed ? preview_progress() : s_preview.push_error;
    if (m.applied != (phase == S1_MON_TAKEN))
        s1_imaging(s_api)->monitor_applied(S1_MONITOR_V1, m.generation, phase == S1_MON_TAKEN);
#else
    unsigned phase = s_lv.monitor_pushed ? S1_MON_ACTIVE : s_preview.push_error;
    s1_imaging(s_api)->monitor_applied(S1_MONITOR_V1, m.generation, s_lv.monitor_pushed);
#endif
    rr = s1_imaging(s_api)->monitor_read(S1_MONITOR_V1, &latest) ? 0x38
         : latest.generation != m.generation         ? 0x3a
         : !latest.applied                           ? 0x39
                                                     : 0;
    preview_event(rr == 0x38 ? &m : &latest, 5, rr);
    if (rr == 0x38 || rr == 0x3a) {
        preview_restore();
        return;
    }
    preview_report(&m, phase);
}

static void preview_tick(void)
{
    if (!s_preview.ready) {
        preview_event(0, 1, 3);
        return;
    }
    S1Monitor m;
    if (s1_imaging(s_api)->monitor_read(S1_MONITOR_V1, &m)) {
        preview_event(0, 1, 4);
        preview_restore();
        return;
    }
    if (!s_preview.ticked) {
        preview_report(&m, S1_MON_WAIT_AVIO);
        s_preview.ticked = 1;
    }
    /* The display owner is separate from photo activation. Even a zero
     * offset EI reference must not show a Film look. Keep the source for
     * restoration, including changes made while the monitor was active. */
    unsigned held = s_lv.hold_source;
    s_lv.hold_source = !!(m.base || m.false_color);
    if (held && !s_lv.hold_source && !s_lv.monitor_buf && !s_preview.pending_restore &&
        preview_has_source() && !s_source_pending) {
        if (s_lv.lcd_only) s_preview.pending_restore = 1;
        else s_lv.pending_dirty = 1;
    }
    if (!s1_monitor_grade(&m)) {
        if (m.base && !s_lv.monitor_buf && s_lv.applied && preview_has_source() &&
            !preview_menu() && !preview_gate(s1_lv_external_requested(&s_lv) || s_lv.lcd_only ? 1 : 9,&m))
            preview_pause_source();
        else if (!m.base) s_preview.lcd_samples = 0;
        preview_event(&m, 1, 5);
        if (!m.base && !s_preview.redraw && !s_lv.monitor_buf && !s_preview.pending_restore) return;
        s_preview.probe = 0;
        preview_restore();
    }
    /* The overlay menu can leave the stock selector on LiveView. Do
     * not allocate or enqueue any grade while scrolling in the menu. */
    if (preview_menu() && !lut_playback_blocked()) {
        s_preview.lcd_samples = 0;
        s_preview.probe = 0;
        s_preview.attempts = 0;
        if (m.base || m.false_color) s_preview.redraw = UINT32_MAX;
        if (s_lv.monitor_buf && (s_lv.monitor_gen != m.generation || preview_gate(6, &m)))
            preview_restore();
        return;
    }
    if (s1_monitor_grade(&m)) preview_transform(m);

    /* The first swap after dismissal can precede the AVIO callback.
     * Invalidate on a state edge, never on every tick or from a swap. */
    if (!s_api->ui_invalidate || !S1_IMAGE_HAS(s_api, monitor_status)) return;
    unsigned status = s1_imaging(s_api)->monitor_status();
    if (status == S1_MON_SURF_SKIP) status = S1_MON_ACTIVE;
    uint32_t key = (m.base || m.false_color) ? ((uint32_t)m.generation << 16 | (status + 1)) : 0;
    if (key == s_preview.redraw) return;
    if (s1_lv_disp_mode(&s_lv) == 1 && s_api->key_get_screen_state() == S1_KEY_SCOPE_LIVEVIEW) {
        s_preview.redraw = key;
        s_api->ui_invalidate();
    }
}

static void preview_shutdown(void *ctx, uint32_t reason)
{
    (void)ctx;
    (void)reason;
    warm_shutdown();
    if (!s_preview.ready) return;
    s_preview.ready = 0;
    if (s_sched_hb_id != S1_SCHED_INVALID_ID && s_api->sched_del_timer)
        s_api->sched_del_timer(s_sched_hb_id);
    if (preview_has_source()) {
        s1_lv_forget_monitor(&s_lv);
        if (!preview_hlg()) s1_lv_avio_sync(&s_lv,0);
    } else preview_restore();
    s1_lv_restore_slot1(&s_lv);
    /* No free: immutable monitor pages have session lifetime. The
     * platform provides no bounded reader-drain service on shutdown. */
}
