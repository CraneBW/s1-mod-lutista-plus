/* MC892 V2.40 rear shooting page, opt-in. These SDK registrations
 * belong to UI_STOCK. The original foreground, selection and page
 * controller always run. Files and texture lifetime use the same service
 * as the two Lutista+ layouts. No file access from a panel callback. */
#ifndef S1_UI_STOCK_SHOOTING_H
#define S1_UI_STOCK_SHOOTING_H

#define EARLY_SITE 0x00f60668u  /* sibling pass, same S1 composer */
#define PANEL_SITE 0x00f60694u  /* PB1 pass number -> page composer */
#define FILL_SITE  0x01063370u  /* PB1 palette rectangle to scaled fill */
#define MENU_RECORD 0x01158b14u
#define WORD(a) (*(volatile const uint32_t *)(uintptr_t)(a))
#define BYTE(a) (*(volatile const uint8_t *)(uintptr_t)(a))
#define FW(a, r, ...) ((r (*)(__VA_ARGS__))(uintptr_t)((a) | 1u))
#define ONE 0x3f800000u

static unsigned shooting_enabled, shooting_in_panel;
static S1HookId shooting_fill_id = -1, shooting_panel_id = -1;
typedef void (*ShootingPass)(uint32_t);
static S1HookId shooting_early_id = -1;
static ShootingPass shooting_next_panel, shooting_next_early;

static void shooting_observe(unsigned stage, unsigned reason) {
    if (host->struct_size >= offsetof(S1UiSkinHost, original_observe) +
                             sizeof(host->original_observe) && host->original_observe)
        host->original_observe(stage, reason);
}
static void (*shooting_next_fill)(int, int, int, int, const uint32_t *, int);
static struct {
    unsigned stage, painted, valid;
    uint32_t dpy, ctx;
    uint32_t page, record, fills, status;
} shooting;

static int shooting_compatible(void) {
    return !(WORD(S1_DOMAIN_PB1_BASE) != S1_DOMAIN_PB1_MAGIC ||
        WORD(EARLY_SITE) != 0xfd81f7ffu || WORD(PANEL_SITE) != 0xfd6bf7ffu ||
        WORD(0x00f6016eu - 2u) >> 16 != 0xb570u || WORD(FILL_SITE) != 0xff19f7ffu ||
        WORD(MENU_RECORD) != 0x1002u || WORD(MENU_RECORD + 4) != 0x0106f295u ||
        WORD(0x0106f294u) != 0x200049f8u || WORD(0x0106f678u) != 0x0113bdd4u ||
        WORD(0x01059a5cu) != 0xfc19f7a1u || WORD(0x010632c8u) != 0xd325f7c8u ||
        WORD(S1_FW_VG_CREATE_IMAGE) != 0x41fce92du ||
        WORD(S1_FW_VG_IMAGE_SUB_DATA) != 0x4ff0e92du ||
        WORD(S1_FW_VG_DESTROY_IMAGE) != 0x4604b510u ||
        WORD(S1_FW_VG_GET_ERROR) != 0xf001b510u);
}

/* The shooting selector alone is also used for subpages. Keep all three
 * checks: actual page record, main pass, and the paired full clears. */
static int shooting_menu(void) {
    return __atomic_load_n(&shooting_enabled, __ATOMIC_ACQUIRE) &&
        WORD(S1_RAM_UI_ROUTE) == 2 &&
        /* Transition masks and the last redraw reason vary between
         * language, top-level selection and active overlays. The current
         * controller, main pass, EGL draw surface and clear pair identify
         * the page independently of those transient values. */
        !WORD(S1_RAM_UI_MODAL) &&
        s1_menu_is_list(WORD(S1_RAM_UI_SELECTOR), WORD(S1_MENU_ACTIVE_RECORD)) &&
        host->state->mode == S1_UI_MODE_CLOSED && !host->state->disp_peek &&
        !WORD(S1_PB1_GUI_OUT_MODE_VA) &&
        !WORD(S1_RAM_REC_FLAG_A) && !WORD(S1_RAM_REC_FLAG_B) && !WORD(S1_RAM_REC_STATE) &&
        !WORD(S1_VA_LOW_BATT_FLAG_U32) && !WORD(S1_VA_POFF_REASON_U32) &&
        !(WORD(S1_VA_SHUTTER_STATE_U32) & 0x300u) &&
        !wall_sdk->key_is_phys_held(S1_KEY_ID_SHUTTER_HALF) &&
        !wall_sdk->key_is_phys_held(S1_KEY_ID_SHUTTER_FULL);
}

static int shooting_target(uint32_t *dpy, uint32_t *ctx) {
    if (WORD(S1_FW_VG_CLEAR) != 0x43f8e92du ||
        FW(S1_FW_EGL_QUERY_API, uint32_t, void)() != 0x30a1u) return 0;
    uint32_t d = FW(S1_FW_EGL_GET_CURRENT_DPY, uint32_t, void)();
    uint32_t c = FW(S1_FW_EGL_GET_CURRENT_CTX, uint32_t, void)();
    uint32_t s = FW(S1_FW_EGL_GET_CURRENT_SURF, uint32_t, uint32_t)(0x3059u);
    int32_t w = 0, h = 0;
    typedef uint32_t (*Query)(uint32_t, uint32_t, uint32_t, int32_t *);
    Query q = (Query)(uintptr_t)(S1_FW_EGL_QUERY_SURFACE | 1u);
    *dpy = d;
    *ctx = c;
    if (!d || !c || !s || !q(d, s, 0x3057u, &w) || !q(d, s, 0x3056u, &h) ||
        w != 1600 || h != 1200) return 0;
    for (unsigned k = 0; k < 2; ++k) {
        uint32_t desc = S1_PB1_OSD_DESC_VA + k*S1_PB1_OSD_DESC_STRIDE;
        uint32_t rec = WORD(desc + 0x2c);
        if (rec >= 0x04790000u && rec <= 0x04fffff8u && !(rec & 3u) &&
            s == WORD(rec + 4) && WORD(desc + 0x18) == 1024 &&
            WORD(desc + 0x1c) == 682 && WORD(desc + 0x0c) == ONE) return 1;
    }
    return 0;
}

static int shooting_gray(const uint32_t *p, uint32_t c) {
    return p[0] == c && p[1] == c && p[2] == c && p[3] == ONE;
}

static void shooting_fill(int x, int y, int w, int h, const uint32_t *p, int kind) {
    if (!__atomic_load_n(&shooting_in_panel, __ATOMIC_ACQUIRE) || !p) {
        shooting_next_fill(x, y, w, h, p, kind);
        return;
    }
    const uint32_t dark = 0x3b808081u;
    ++shooting.fills;
    unsigned i = shooting.stage;
    if (i < 2 && kind == 2 && !x && !y && w == 720 && h == 480 && shooting_gray(p, dark)) {
        shooting_next_fill(x, y, w, h, p, kind);
        if (++shooting.stage != 2) return;
        /* PB1 publishes the new controller during composition. Capture
         * ownership at the final full clear, not at pass entry. */
        shooting.page = WORD(S1_RAM_UI_SELECTOR);
        shooting.record = WORD(S1_MENU_ACTIVE_RECORD);
        if (!shooting_menu()) {
            shooting.status = S1_BG_PAGE;
            shooting_observe(S1_BG_PAGE, shooting.page);
            return;
        }
        if (!shooting_target(&shooting.dpy, &shooting.ctx)) {
            shooting.status = S1_BG_SURFACE;
            shooting_observe(S1_BG_SURFACE, shooting.page);
            return;
        }
        shooting.valid = 1;
        uint32_t ticket = host->shooting_photo_begin();
        if (!ticket) return;
        if (ticket != wall_shooting_ticket) {
            wall_mode(S1_UI_MODE_CLOSED);
            wall_shooting_ticket = ticket;
            wall_mode(S1_UI_MODE_MENU);
        }
        if (__atomic_load_n(&wall_photo_ready, __ATOMIC_ACQUIRE) == wall_epoch)
            shooting.painted = host->shooting_photo_draw(ticket, shooting.dpy, shooting.ctx);
        return;
    }
    /* Lists can have fewer than eight items and a different active
     * category. Match the rectangle that is actually being painted.
     * Keep selection fills, separators, icons and popup panels intact. */
    int row = kind == 1 && x == 174 && w == 536 && h == 52 &&
              y >= 53 && y <= 417 && (y-53)%52 == 0;
    int rail = kind == 2 && ((x == 8 && !y && w == 82 && h == 480) ||
               (x == 12 && w == 78 && h == 58 && y >= 66 && y <= 422));
    int plain = (row && (shooting_gray(p, dark) || shooting_gray(p, 0x3d888889u))) ||
                (rail && shooting_gray(p, dark));
    if (i >= 2 && plain && shooting.painted && shooting_menu()) {
        ++shooting.stage;
        /* Keep the normal helper's VG_CLEAR_COLOR side effect. */
        FW(S1_FW_VG_SETFV, void, uint32_t, int, const uint32_t *)(0x1121u, 4, p);
        return;
    }
    shooting_next_fill(x, y, w, h, p, kind);
}

static void shooting_compose(uint32_t pass, ShootingPass next) {
    /* Both 0 and 1 take the same list-composition branch on V2.40. */
    if (pass > 1 || WORD(S1_RAM_UI_ROUTE) != 2u ||
        host->state->mode != S1_UI_MODE_CLOSED || WORD(S1_RAM_UI_MODAL) ||
        __atomic_exchange_n(&shooting_in_panel, 1u, __ATOMIC_ACQUIRE)) {
        next(pass);
        return;
    }
    shooting.stage = shooting.painted = shooting.valid = shooting.fills = 0;
    shooting.page = WORD(S1_RAM_UI_SELECTOR);
    shooting.record = WORD(S1_MENU_ACTIVE_RECORD);
    shooting.status = 0;
    next(pass);
    if (shooting.fills && shooting.stage < 2)
        shooting_observe(S1_BG_NO_FILL, (shooting.stage << 16) | (shooting.page & 0xffffu));
    __atomic_store_n(&shooting_in_panel, 0u, __ATOMIC_RELEASE);
}

static void shooting_panel(uint32_t pass) { shooting_compose(pass, shooting_next_panel); }
static void shooting_early(uint32_t pass) { shooting_compose(pass, shooting_next_early); }

static void shooting_remove(void) {
    __atomic_store_n(&shooting_enabled, 0u, __ATOMIC_RELEASE);
    if (shooting_early_id >= 0 && !wall_sdk->hook_remove(shooting_early_id))
        shooting_early_id = -1;
    if (shooting_panel_id >= 0 && !wall_sdk->hook_remove(shooting_panel_id))
        shooting_panel_id = -1;
    if (shooting_fill_id >= 0 && !wall_sdk->hook_remove(shooting_fill_id))
        shooting_fill_id = -1;
}

static int shooting_enable(int on) {
    if (!on) {
        shooting_remove();
        return 0;
    }
    if (__atomic_load_n(&shooting_enabled, __ATOMIC_ACQUIRE)) {
        /* A full PB1 reload restores all three original graphics calls.
         * Reattach only on the verified stock set. Never replace a
         * partially loaded or unknown page implementation. */
        if (!shooting_compatible()) return 0;
        shooting_remove();
    }
    if (shooting_early_id >= 0 || shooting_panel_id >= 0 || shooting_fill_id >= 0 ||
        !shooting_compatible()) {
        shooting_observe(S1_BG_REG_FAILED, 1);
        return -1;
    }
    if (wall_sdk->hook_bl(FILL_SITE, (void *)shooting_fill, &shooting_fill_id,
                          (void **)&shooting_next_fill) ||
        wall_sdk->hook_bl(PANEL_SITE, (void *)shooting_panel, &shooting_panel_id,
                          (void **)&shooting_next_panel) ||
        wall_sdk->hook_bl(EARLY_SITE, (void *)shooting_early, &shooting_early_id,
                          (void **)&shooting_next_early)) {
        shooting_observe(S1_BG_REG_FAILED, shooting_fill_id < 0 ? 2 : shooting_panel_id < 0 ? 3 : 4);
        shooting_remove();
        return -1;
    }
    __atomic_store_n(&shooting_enabled, 1u, __ATOMIC_RELEASE);
    shooting_observe(S1_BG_REGISTERED, 0);
    return 0;
}

static void shooting_init(void) {
    if (!wall_sdk || !wall_sdk->hook_bl || !wall_sdk->hook_remove ||
        !wall_sdk->key_is_phys_held || !wall_has_photo() ||
        host->struct_size < offsetof(S1UiSkinHost, shooting_photo_draw) +
                            sizeof(host->shooting_photo_draw) ||
        !host->shooting_photo_begin || !host->shooting_photo_draw ||
        !host->bind_shooting_background) return;
    (void)host->bind_shooting_background(shooting_enable);
}

#undef ONE
#undef FW
#undef BYTE
#undef WORD
#undef MENU_RECORD
#undef FILL_SITE
#undef EARLY_SITE
#undef PANEL_SITE
#endif
