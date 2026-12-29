/* Lutista+ Core Unified AVIO 9^3 (0xBEEF) Live View Hardware 3D-LUT Arbiter ABI.
 *
 * Centralizes all 4 verified %4 == 0 AVIO Live View hooks in S1_DK.BIN so multiple
 * plugins (LUT.S1P, TOOLS.S1P EI/False Color, future Astro/Film plugins) can share
 * the single hardware 3D-LUT scanout slot cleanly by priority without hook conflicts
 * or cross-plugin dependencies.
 *
 * Higher priority overrides lower priority; disabling or unloading a layer cleanly
 * falls back to the next-highest active layer (or pure stock).
 */
#ifndef S1_AVIO_ABI_H
#define S1_AVIO_ABI_H

#include <stdint.h>

#define S1_AVIO_BEEF9_WORDS    1472u /* 2-word hdr (0xBEEF, 1) + 729*2 words + 12 pad = 2944 B */
#define S1_AVIO_BEEF9_BYTES    (S1_AVIO_BEEF9_WORDS * 2u)
#define S1_AVIO_MAX_LAYERS     8u
#define S1_AVIO_INVALID_HANDLE (-1)

typedef int32_t S1AvioHandle;

/* Standard plugin priority tiers (0..255; higher overrides lower) */
#define S1_AVIO_PRI_LUT        50u  /* Creative 3D-LUT / Film preview */
#define S1_AVIO_PRI_MONITOR    100u /* Exposure Monitor (EI / False Color / Clipping) */
#define S1_AVIO_PRI_OVERRIDE   200u /* Special overrides (Astro Night Vision, Negative Invert) */

typedef void (*s1_avio_lower_cb_fn)(void *ctx);

typedef struct S1AvioLayerSpec {
    uint8_t             priority;        /* 0..255; higher overrides lower */
    uint8_t             reserved[3];
    s1_avio_lower_cb_fn on_lower_change; /* Optional: invoked when a lower-priority layer updates */
    void               *ctx;
} S1AvioLayerSpec;

/* Core lifecycle & public API */
int             s1_avio_init(void);
void            s1_avio_shutdown(void);
void            s1_avio_set_loading_owner(int32_t owner_slot);
void            s1_avio_remove_owner(int32_t owner_slot);

S1AvioHandle    s1_avio_register(const S1AvioLayerSpec *spec);
int             s1_avio_unregister(S1AvioHandle h);
int             s1_avio_set_layer(S1AvioHandle h, int active, const uint16_t *beef_buf);
const uint16_t *s1_avio_get_lower_table(S1AvioHandle h);

/* Pure-integer 9^3 0xBEEF octant slot bijection (verified MC892 0x166000) */
static inline uint32_t s1_avio_beef9_slot_off(uint32_t ri, uint32_t gi, uint32_t bi) {
    uint32_t oct = ((bi & 1u) << 2) | ((gi & 1u) << 1) | (ri & 1u);
    uint32_t base = (oct & 4u) ? 450u : 0u;
    if (oct & 2u) base += (oct & 4u) ? 150u : 250u;
    if (oct & 1u) {
        if (oct == 1u) base += 125u;
        else if (oct == 3u) base += 100u;
        else if (oct == 5u) base += 75u;
        else base += 60u;
    }
    uint32_t cr = (ri & 1u) ? 4u : 5u;
    uint32_t cg = (gi & 1u) ? 4u : 5u;
    return base + (bi >> 1) * (cr * cg) + (gi >> 1) * cr + (ri >> 1);
}

#endif /* S1_AVIO_ABI_H */
