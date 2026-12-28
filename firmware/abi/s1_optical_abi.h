/* Optional optical processing service for the Film module.
 * The only object shared with the renderer is a 56-byte value snapshot. */
#ifndef S1_OPTICAL_ABI_H
#define S1_OPTICAL_ABI_H
#include <stddef.h>
#include "s1_ui_skin_abi.h"

struct FoFrame;
struct FoOverlay;
enum { S1_F2_V1 = 1, S1_F2_OVERLAY_BYTES = 56 };
enum { S1_F2_OPEN = 1, S1_F2_RESCAN, S1_F2_FILM_TICK = 4 };
enum { S1_F2_LOW_POWER = 1, S1_F2_HOT = 2, S1_F2_FULL = 4, S1_F2_REVOKED = 8 };
enum { S1_SHOT_QUERY, S1_SHOT_PREP, S1_SHOT_RUN, S1_SHOT_DONE, S1_SHOT_ABORT };
enum { S1_SHOT_LUT = 1, S1_SHOT_HALO, S1_SHOT_GRAIN }; /* film_refresh stage in bits 8+ */

/* OPEN/RESCAN may only enqueue work. No VFS while entering a menu or
 * inside a callback from the LUT provider. Counts are copied by value.
 * FILM_TICK runs outside the scheduler lock. */
typedef void (*S1F2Event)(unsigned source, unsigned drive, unsigned built, unsigned hits, unsigned failed);
typedef int (*S1F2Render)(const S1UiSkinDraw *, const struct FoOverlay *);
/* Return 0 for preparing, 1 for cancelled, negative after reporting a refusal. */
typedef int (*S1F2Develop)(void);

typedef struct {
    uint16_t version, bytes;
    int (*bind)(const S1UiPage *, S1F2Event);
    void (*rescan)(unsigned drive, unsigned built, unsigned hits, unsigned failed);
    int (*renderer)(S1F2Render);
    int (*overlay)(const struct FoOverlay *, unsigned bytes); /* NULL withdraws */

    /* Optional nonblocking, memory-only snapshots in addition to
     * S1CacheV1.busy. A generation changes on removal/reinsertion even in
     * the same drive. Never probe the filesystem from a photo callback. */
    unsigned (*stop_reason)(unsigned drive);
    unsigned (*generation)(unsigned drive);
    /* Only a real host owner can provide BOTH operations and stop_reason.
     * Successful acquire returns an exclusive disposable copy, never the
     * original, remaining stable until release. ready hands off pixels, not
     * a claim that a JPEG was written. The shipping host leaves these NULL. */
    int (*acquire)(struct FoFrame *out, unsigned bytes);
    void (*release)(int ready);
    /* Optional tail. Only true after a successful swap carrying the latest
     * publication. Not a physical panel scan-out or frame-lease grant. */
    int (*presented)(void);
    /* Single main-CDU owner only. RAM mailbox; QUERY succeeds only
     * after PB1 presented this request. Never borrows a photo pointer. */
    int (*shutter_ui)(unsigned phase);
    unsigned (*film_window)(void); /* closed menu + native live view; veto only */
    unsigned (*shot_swaps)(void); /* cumulative successful swaps of active ticket */
    void (*film_refresh)(unsigned stage_percent); /* request bounded stock UI refresh, not a sensor restart */
    /* Optional diagnostics: progress sampled at the last successful RUN
     * strip swap for this ticket. The LCD never shows the numeric value.
     * Commits count UI submissions, not swaps. */
    unsigned (*shot_display)(unsigned *commits);
    /* Opt in the already-bound Film page during plugin init. The callback
     * runs only from a physical live-view hold, never from the shutter or
     * offline preview action. Unbind clears the opt-in. */
    int (*bind_develop_key)(const S1UiPage *, S1F2Develop);
} S1OpticalV1;
#define S1_OPTICAL_COVERS(port, member) \
    ((port)->bytes >= offsetof(S1OpticalV1, member) + sizeof((port)->member))
extern const S1OpticalV1 s1_optical_v1;
#endif
