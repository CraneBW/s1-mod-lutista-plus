#ifndef FILM_DEVELOP_UI_H
#define FILM_DEVELOP_UI_H
#include "film_optical.h"

#define FO_UI_WIDTH  1024
#define FO_UI_HEIGHT 682
#define FO_SLOW_DEFAULT 0
#define FO_SLOW_LABEL "高精光学引擎（慢速）|Optical Lab (Slow)"
#define FO_SLOW_WARNING "开启后冲印时间可能会很长"
#define FO_BACK_HINT "可随时按 BACK 取消"
#define FO_ENABLE_PROMPT FO_SLOW_WARNING "（" FO_BACK_HINT "）"

/* Stable IDs, not cursor indices. OFF exposes only the quick rows and
 * switch, with its warning as focus help. Never persist the switch. */
typedef enum {
    FO_MENU_PRESET, FO_MENU_STRENGTH, FO_MENU_EV, FO_MENU_CONTRAST, FO_MENU_SAT,
    FO_MENU_WARMTH, FO_MENU_TINT, FO_MENU_ROLL, FO_MENU_LIFT, FO_MENU_BASIC_GRAIN,
    FO_MENU_HALO, FO_MENU_BLOOM, FO_MENU_THRESHOLD, FO_MENU_CACHE,
    FO_MENU_SLOW,
    FO_MENU_PRECISION, FO_MENU_SHUTTER, FO_MENU_DIR, FO_MENU_CLUMP,
    FO_MENU_CHROMA, FO_MENU_TEMPERATURE, FO_MENU_LAB_RADIUS, FO_MENU_LAB_HALO,
    FO_MENU_LAB_BLOOM, FO_MENU_LAB_THRESHOLD, FO_MENU_LAB_KNEE,
    FO_MENU_WARNING, FO_MENU_DEVELOP,
    FO_MENU_COUNT
} FoMenuId;
typedef struct {
    FoMenuId id;
    const char *label, *help;
    int low, high, step; /* step = 0 for actions / information */
} FoMenuItem;

unsigned fo_menu_count(const FoOptions *options);
const FoMenuItem *fo_menu_row(const FoOptions *options, unsigned index);
/* Request ON with confirmed=0: returns mandatory confirmation text without
 * enabling. Only a subsequent confirmed=1 commits. OFF is immediate. */
const char *fo_ui_enable(FoOptions *options, int on, int confirmed);
FoResult fo_ui_adjust(FoOptions *options, FoMenuId id, int value);
int fo_ui_back(FoJob *job);

/* S1UiSkinDraw-compatible OpenVG subset: RGBA8, text cell center y,
 * signed relative polygon points. Consume all arguments synchronously. */
typedef struct {
    void (*rect)(int x, int y, int w, int h, uint32_t rgba);
    void (*path)(int x, int y, const int8_t *xy, int n, uint32_t rgba, int fill);
    void (*text)(int x, int cy, int width, int size, uint32_t rgba,
                 const char *s, int center);
} FoUiDraw;
typedef struct FoOverlay {
    uint32_t phase; /* FoPhase on the wire; no short-enum padding */
    uint32_t enabled, percent, edge, elapsed_ms, cache_hit;
    char stock_name[FO_NAME_BYTES]; /* copied: no pack or VFS dependency on display task */
} FoOverlay;

/* Copy on the owner task. Publish a stable snapshot to the render callback. */
void fo_ui_snapshot(FoOverlay *out, const FoJob *job, uint32_t elapsed_ms);
int fo_ui_render(const FoUiDraw *draw, const FoOverlay *view);
#endif
