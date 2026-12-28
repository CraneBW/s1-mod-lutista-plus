/* Included once by the UI manager. One native word keeps reads bounded even
 * if a configuration task is preempted. Bits 0..9 belong to TOOLS, 10..14
 * to UNLOCK (0 = OFF, 1..26 = two banks of 13 thirds), 15 to the AVIO acknowledgment, 16..31 to core. */
static uint32_t monitor_state;

int s1_monitor_publish(unsigned version, unsigned part, const S1Monitor *s)
{
    uint32_t mask, value = 0;
    if (version != S1_MONITOR_V1 || (s && s->bake_matte)) return -1;
    if (part == S1_MONITOR_GUIDES) {
        mask = 0x3ff;
        if (s) {
            if (s->frame > 7 || s->grid > 7 || s->safe > 3 || s->false_color > 2) return -1;
            value = s->frame | s->grid << 3 | s->safe << 6 | s->false_color << 8;
        }
    } else if (part == S1_MONITOR_EI) {
        mask = 0x7c00;
        if (s) {
            if (!s1_ei_gain(s->base, s->thirds)) return -1;
            if (s->base) value = ((s->base-1)*13 + s->thirds + 7) << 10;
        }
    } else return -1;

    uint32_t old = __atomic_load_n(&monitor_state, __ATOMIC_ACQUIRE);
    for (;;) {
        if ((old & mask) == value) return 0;
        uint32_t next = ((old + 0x10000u) & 0xffff0000u) | (old & (0x7fff ^ mask)) | value;
        if (__atomic_compare_exchange_n(&monitor_state, &old, next, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
    }
}

int s1_monitor_read(unsigned version, S1Monitor *out)
{
    if (!out || version != S1_MONITOR_V1) return -1;
    uint32_t v = __atomic_load_n(&monitor_state, __ATOMIC_ACQUIRE);
    out->generation = v >> 16;
    out->frame = v & 7;
    out->grid = v >> 3 & 7;
    out->safe = v >> 6 & 3;
    out->false_color = v >> 8 & 3;
    int ei = (v >> 10) & 31;
    out->base = ei ? (ei > 13 ? 2 : 1) : 0;
    out->thirds = ei ? ei - (ei > 13 ? 20 : 7) : 0;
    out->bake_matte = 0;
    out->applied = v >> 15 & 1;
    return 0;
}

void s1_monitor_applied(unsigned version, uint16_t generation, int active)
{
    uint32_t old = __atomic_load_n(&monitor_state, __ATOMIC_ACQUIRE);
    if (version != S1_MONITOR_V1 || generation != old >> 16) return;
    uint32_t next = (old & ~0x8000u) | (active ? 0x8000 : 0);
    __atomic_compare_exchange_n(&monitor_state, &old, next, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

/* Keep observations separate: neither a swap nor a diagnostic acknowledges
 * an AVIO generation. Opening the menu retains the last LiveView result. */
static uint32_t monitor_reason, monitor_surface;

void s1_monitor_report(uint16_t generation, unsigned reason)
{
    if (reason < S1_MON_COUNT &&
        generation == __atomic_load_n(&monitor_state, __ATOMIC_ACQUIRE) >> 16)
        __atomic_store_n(&monitor_reason, (uint32_t)generation << 16 | reason, __ATOMIC_RELEASE);
}

void s1_monitor_surface(uint16_t generation, int result)
{
    uint32_t gen = (uint32_t)generation << 16;
    uint32_t old = __atomic_load_n(&monitor_surface, __ATOMIC_ACQUIRE);
    if ((gen | 2u) == old && result == S1_MON_SURF_OTHER) return;
    if (generation != __atomic_load_n(&monitor_state, __ATOMIC_ACQUIRE) >> 16) return;
    uint32_t next = gen | (result == S1_MON_SURF_PRESENTED ? 2u : 1u);
    __atomic_compare_exchange_n(&monitor_surface, &old, next, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

const char *s1_monitor_osd_status(uint16_t generation)
{
    uint32_t surface = __atomic_load_n(&monitor_surface, __ATOMIC_ACQUIRE);
    if (!surface || generation != surface >> 16) return "NO_SWAP";
    return (surface & 1) ? "SURF_SKIP" : "VP_MATCH";
}

unsigned s1_monitor_status(void)
{
    uint32_t word = __atomic_load_n(&monitor_state, __ATOMIC_ACQUIRE);
    uint32_t reason = __atomic_load_n(&monitor_reason, __ATOMIC_ACQUIRE);
    /* Initialization failures are independent of the requested grade. */
    if (s1_monitor_init_error(reason & 0xffff)) return reason & 0xffff;
    unsigned result = ((word ^ reason) >> 16) ? S1_MON_WAIT_AVIO : reason & 0xffff;
    if (__atomic_load_n(&monitor_surface, __ATOMIC_ACQUIRE) == ((word & 0xffff0000u) | 1u) &&
        (result == S1_MON_ACTIVE || result == S1_MON_TAKEN || !(word & 0x7f00))) return S1_MON_SURF_SKIP;
    if ((result == S1_MON_ACTIVE || result == S1_MON_TAKEN) && !(word & 0x8000)) return S1_MON_LAST_PUSH;
    return result;
}
static S1MonitorSnapshotFile monitor_snapshot_ram;
static unsigned monitor_snapshot_lock;

void s1_monitor_snapshot(const S1MonitorSnapshot *v)
{
    if (!v || __atomic_exchange_n(&monitor_snapshot_lock, 1, __ATOMIC_ACQUIRE)) return;
    unsigned i = v->status == S1_MON_TAKEN;
    monitor_snapshot_ram.entry[i] = *v;
    monitor_snapshot_ram.present |= 1u << i;
    __atomic_store_n(&monitor_snapshot_lock, 0, __ATOMIC_RELEASE);
}

static int copy_monitor_snapshot(S1MonitorSnapshotFile *out)
{
    if (__atomic_exchange_n(&monitor_snapshot_lock, 1, __ATOMIC_ACQUIRE)) return -1;
    *out = monitor_snapshot_ram;
    __atomic_store_n(&monitor_snapshot_lock, 0, __ATOMIC_RELEASE);
    out->magic = S1_MON_SNAP_MAGIC;
    out->bytes = sizeof *out;
    return out->present ? 0 : -1;
}
