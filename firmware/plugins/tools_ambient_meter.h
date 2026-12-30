/* MC892 V2.40. Include after tools_trapfocus.h. Use only inside the existing
 * still-meter observer, after calling its continuation once. */
#ifndef TOOLS_AMBIENT_METER_H
#define TOOLS_AMBIENT_METER_H

#include <stdint.h>

typedef struct {
    uint32_t at_ms;
    int16_t av_q8, tv_q8;
    uint8_t iso, flash;
    int16_t ev_q8;
} AmbMeterReading;

#ifndef S1_HOST_TEST
/* Do not retain either argument. The native code reads the command pointer
 * at frame+632 (0x314264); 0x52319c..0x5231b2 fills the frame copy. The
 * reduced LV fixture passes the receiver itself. Reject any other layout.
 * Pass a local output, not a shared mailbox. On failure nothing is written. */
static inline int amb_meter_return(const void *frame, const uint8_t *cycle,
                                   int32_t thirds, AmbMeterReading *out)
{
    if (!frame || !cycle || !out || cycle[32] != 1 || ((const uint8_t *)frame)[638] != 18 ||
        thirds < -9 || thirds > 9) return 0;
    uint32_t cmd = tf_rd32((uintptr_t)frame + 632u);
    if (cmd != 0x0278C9F8u && cmd != S1_RAM_STILL_RX) return 0;
    if (tf_rd8(cmd) != 18 || tf_rd8(cmd + 128u) == 1) return 0;

    /* Av and Tv share one aligned word. Do not substitute newer controls
     * from the UI, or interpret the solver's internal arguments as dials. */
    uint32_t pair = tf_rd32(cmd + 572u);
    int16_t av = (int16_t)pair, tv = (int16_t)(pair >> 16);
    uint8_t iso = tf_rd8(cmd + 25u), flash = tf_rd8(cmd + 4u);
    if (av < -512 || av > 3328 || tv < -1536 || tv > 3328 ||
        iso < 2 || iso == 25 || iso > 42) return 0;
    if (pair != tf_rd32(cmd + 572u) || iso != tf_rd8(cmd + 25u) ||
        flash != tf_rd8(cmd + 4u) || tf_rd8(cmd) != 18 || tf_rd8(cmd + 128u) == 1) return 0;
    /* The still solver wrote this value during the same fresh cycle,
     * before it rounded and clamped the display scale. Held cycles were
     * rejected above. Keep the original return as a consistency check. */
    int q8 = (int16_t)tf_rd16(S1_RAM_STILL_METER_Q8);
    int error = 3*q8 - 256*thirds;
    if (q8 < -8192 || q8 > 8192 ||
        (thirds != -9 && error < -128) || (thirds != 9 && error > 128) ||
        (int16_t)tf_rd16(S1_RAM_STILL_METER_Q8) != q8)
        q8 = (thirds * 256 + (thirds < 0 ? -1 : 1)) / 3;
    *out = (AmbMeterReading){ tf_now_ms(), av, tv, iso, flash, (int16_t)q8 };
    return 1;
}
#endif

#endif
