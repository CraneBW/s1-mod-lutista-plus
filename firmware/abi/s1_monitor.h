#ifndef S1_MONITOR_H
#define S1_MONITOR_H

#include <stdint.h>

/* Display-only v1. Each publisher owns one part; NULL withdraws that
 * part. No pointers into a plugin are retained by the display task. */
enum { S1_MONITOR_V1 = 1, S1_MONITOR_GUIDES = 1, S1_MONITOR_EI = 2 };
typedef struct {
    uint16_t generation;             /* supplied by core on read */
    uint8_t frame, grid, safe, false_color;
    uint8_t base;                    /* OFF / 640 / 4000 */
    int8_t thirds;
    uint8_t bake_matte;              /* must be zero */
    uint8_t applied;                 /* Slot 0 acknowledged this generation */
} S1Monitor;

/* MS1 in a standard S1KV blob. Every word LE; packed byte order is
 * documented by tools/read_monitor_snapshot.py. No raw photo data. */
#define S1_MON_SNAP_MAGIC 0x0031534du
#define S1_MON_SNAP_KEY "_mon_snap"
typedef struct {
    uint32_t tick, gen, status, gate, grade, route, selector, modal, gui, style;
    uint32_t masks, request, types, slots, flags, receiver, format, commit;
} S1MonitorSnapshot;
typedef struct {
    uint32_t magic, bytes, present;  /* bit0 = failure, bit1 = accepted commit */
    S1MonitorSnapshot entry[2];
} S1MonitorSnapshotFile;
_Static_assert(sizeof(S1MonitorSnapshotFile) == 156, "MS1 wire format");
void s1_monitor_snapshot(const S1MonitorSnapshot *snapshot);

enum {
    S1_MON_WAIT_AVIO, S1_MON_ACTIVE, S1_MON_HDMI, S1_MON_HLG, S1_MON_PLAYBACK,
    S1_MON_SUPPRESS, S1_MON_STYLE, S1_MON_NO_MEM, S1_MON_CAP2, S1_MON_NO_APPLY,
    S1_MON_SURF_SKIP, S1_MON_DISPLAY, S1_MON_NO_HOOK, S1_MON_NO_TIMER,
    S1_MON_NO_SDK, S1_MON_NO_TICK,
    S1_MON_NO_STYLE_CB, S1_MON_STYLE_RACE, S1_MON_NO_INTERNAL, S1_MON_NO_PUSH,
    S1_MON_PUSH_ERR, S1_MON_TABLE_MISS, S1_MON_NO_PB1, S1_MON_NOT_LIVE,
    S1_MON_HDMI_RAW, S1_MON_HDMI_REQ, S1_MON_HDMI_CACHE, S1_MON_GUI_OUT,
    S1_MON_BUSY, S1_MON_NO_OWNER, S1_MON_LAST_PUSH,
    S1_MON_NO_STYLE_HK, S1_MON_NO_APPLY_HK, S1_MON_NO_PUSH_HK, S1_MON_NO_PB_HK,
    S1_MON_NO_PLANE, S1_MON_LAYER_MISS,
    S1_MON_QUEUED, S1_MON_UPLOADING, S1_MON_TAKEN, S1_MON_STOCK_OFF,
    S1_MON_TABLE_REPLACED, S1_MON_TAKE_UNKNOWN, S1_MON_FORMAT_UNKNOWN,
    S1_MON_WAIT_PLANE, S1_MON_WAIT_LCD, S1_MON_LCD_ROUTE, S1_MON_COUNT
};
static inline int s1_monitor_init_error(unsigned code)
{
    return (code >= S1_MON_NO_HOOK && code <= S1_MON_NO_TICK) || code == S1_MON_NO_OWNER ||
           (code >= S1_MON_NO_STYLE_HK && code <= S1_MON_NO_PB_HK);
}

/* A successful enqueue is NOT scanout evidence. Keep identical short
 * codes in both modules, the local diagnostics page and the live HUD. */
static inline const char *s1_monitor_code(unsigned code)
{
    static const char *const codes[S1_MON_COUNT] = {
        "WAIT_AVIO", "PUSH_OK", "HDMI", "HLG", "PLAYBACK", "SUPPRESS", "STYLE",
        "NO_MEM", "CAP2", "NO_APPLY", "SURF_SKIP", "DISPLAY", "NO_HOOK", "NO_TIMER",
        "NO_SDK", "NO_TICK", "NO_STYLE_CB", "STYLE_RACE", "NO_INTERNAL", "NO_PUSH",
        "PUSH_ERR", "TABLE_MISS", "NO_PB1", "NOT_LIVE", "HDMI_RAW", "HDMI_REQ",
        "HDMI_CACHE", "GUI_OUT", "BUSY", "NO_OWNER", "LAST_PUSH",
        "NO_STYLE_HK", "NO_APPLY_HK", "NO_PUSH_HK", "NO_PB_HK", "NO_PLANE", "LAYER_MISS",
        "QUEUED", "UPLOADING", "LUT_TAKEN", "STOCK_OFF", "TABLE_REPLACED", "TAKE_UNKNOWN",
        "FORMAT_UNKNOWN", "WAIT_PLANE", "WAIT_LCD", "LCD_ROUTE"
    };
    return code < S1_MON_COUNT ? codes[code] : "UNKNOWN";
}

static inline int s1_monitor_grade(const S1Monitor *m)
{
    return m->false_color || (m->base && m->thirds);
}

void s1_monitor_report(uint16_t generation, unsigned reason);
unsigned s1_monitor_status(void);
enum { S1_MON_SURF_OTHER, S1_MON_SURF_PRESENTED, S1_MON_SURF_FAILED };
void s1_monitor_surface(uint16_t generation, int result);
const char *s1_monitor_osd_status(uint16_t generation);

int s1_monitor_publish(unsigned version, unsigned part, const S1Monitor *settings);
int s1_monitor_read(unsigned version, S1Monitor *out);
void s1_monitor_applied(unsigned version, uint16_t generation, int active);

static inline unsigned s1_ei_gain(unsigned base, int thirds)
{
    static const uint32_t k[] = {
        262144,330281,416128,524288,660561,832255,1048576,
        1321123,1664511,2097152,2642246,3329021,4194304
    };
    if (base > 2 || thirds < -6 || thirds > 6) return 0;
    return base ? k[thirds + 6] : 1048576;
}

static inline unsigned s1_ei_index(unsigned base, int thirds)
{
    return base ? (((base == 1 ? 20 : 125) * s1_ei_gain(base, thirds) + 16384) >> 15) : 0;
}

static inline void s1_monitor_text(char *out, unsigned cap, const char *s)
{
    if (!out || !cap) return;
    while (--cap && *s) *out++ = *s++;
    *out = 0;
}

/* Display the same rounded third stop in the slider and live HUD. */
static inline void s1_ei_offset(char *out, unsigned cap, int thirds)
{
    if (thirds < -6 || thirds > 6) {
        s1_monitor_text(out, cap, "--");
        return;
    }
    unsigned t = thirds < 0 ? -thirds : thirds;
    char value[sizeof("+0.0 EV")];
    value[0] = thirds < 0 ? '-' : '+';
    value[1] = '0' + t / 3;
    value[2] = '.';
    value[3] = "037"[t % 3];
    s1_monitor_text(value + 4, sizeof value - 4, " EV");
    s1_monitor_text(out, cap, value);
}

static inline void s1_ei_label(char *out, unsigned cap, unsigned base, int thirds)
{
    unsigned ei = s1_ei_index(base, thirds);
    if (!ei) {
        s1_monitor_text(out, cap, "OFF");
        return;
    }
    char buf[24];
    s1_monitor_text(buf, sizeof buf, "EI ");
    unsigned n = 3, scale = 10000;
    while (ei < scale) scale /= 10;
    for (; scale; scale /= 10) buf[n++] = '0' + ei / scale % 10;
    buf[n++] = ' ';
    buf[n++] = '(';
    s1_ei_offset(buf+n, sizeof(buf)-n, thirds);
    n += sizeof("+0.0 EV") - 1;
    buf[n++] = ')';
    buf[n] = 0;
    s1_monitor_text(out, cap, buf);
}

#endif
