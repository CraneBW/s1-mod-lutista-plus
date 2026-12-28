#ifndef S1_SHOT_RECEIPT_H
#define S1_SHOT_RECEIPT_H

/* Core only. Wire flags in order; a bit means observed at least once in
 * RUN, not an event count or a causal relationship with another bit. */
enum {
    SDR_UI_TICK, SDR_UI_CHANGE, SDR_UI_COVERED,
    SDR_STOCK_00, SDR_STOCK_DIRTY, SDR_STOCK_PENDING, SDR_STOCK_BOTH,
    SDR_CORE_DIRTY, SDR_LATER_CLEAN,
    SDR_PB_MAIN, SDR_PB_ALT, SDR_RENDER_BUSY, SDR_SURFACE_BUSY,
    SDR_EGL, SDR_DIMENSIONS, SDR_ASSETS, SDR_LCD, SDR_NOT_LCD, SDR_COVERED,
    SDR_FDL, SDR_RESERVE, SDR_TEXT_FAIL, SDR_TEXT_OK, SDR_VG_ERROR,
    SDR_DRAW_OK, SDR_SWAP_FAIL, SDR_SWAP_OK, SDR_EVENTS
};

void s1_ui_shot_observe(unsigned ticket, unsigned event);

#ifdef S1_SHOT_RECEIPT_IMPL
/* MC892 V2.40 program: 584254 writes dirty, 584958 clears it.
 * 584558 reads pending, 584DE4 sets it, and 5841B8 clears it. */
#define S1_RAM_MENU_DIRTY 0x026D22D8u
#define SDR_RAM_PENDING   0x026D22B4u
#define SDR_KEY "_shot_disp"
#define SDR_MAGIC 0x31524453u /* SDR1 */
#define SDR_START_VALID (1u << 29)
#define SDR_FINISH_VALID (1u << 30)
#define SDR_STOCK_VALID (1u << 31)

typedef struct {
    uint32_t magic, bytes, start, run, finish, terminal, flags;
} ShotReceipt;
_Static_assert(sizeof(ShotReceipt) == 28 && SDR_EVENTS == 27, "SDR1 layout");
static unsigned sdr_seen[SDR_EVENTS], sdr_lock;
static ShotReceipt sdr_last;
/* These anchors are owned only by the existing CDU caller. The first
 * shot_display call follows the FSD1 start read; it is not that read. */
static uint32_t sdr_candidate_at, sdr_candidate_ticket, sdr_start_at, sdr_run_at;
static uint32_t sdr_anchor_flags, sdr_finish_at;

static unsigned sdr_stock(void)
{
#ifndef S1_HOST_TEST
    unsigned dirty = *(const volatile uint32_t *)(uintptr_t)S1_RAM_MENU_DIRTY != 0;
    unsigned pending = *(const volatile uint32_t *)(uintptr_t)SDR_RAM_PENDING != 0;
    return dirty | pending << 1;
#else
    return 0;
#endif
}

void s1_ui_shot_observe(unsigned ticket, unsigned event)
{
    if ((ticket & 7u) != S1_SHOT_RUN) return;
    unsigned before = __atomic_load_n(sdr_seen + event, __ATOMIC_RELAXED);
    /* After the first witness only a relaxed load; no spin. CAS cannot
     * overwrite an intervening witness from another RUN or PB1 surface. */
    if (before != ticket && shot_load() == ticket)
        (void)__atomic_compare_exchange_n(sdr_seen + event, &before, ticket, 0,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

static void sdr_progress(unsigned ticket)
{
    unsigned stock = sdr_stock();
    s1_ui_shot_observe(ticket, SDR_UI_CHANGE);
#ifndef S1_HOST_TEST
    s1_ui_shot_observe(ticket, SDR_STOCK_00 + stock);
    if (!(stock & 1u) && __atomic_load_n(sdr_seen + SDR_CORE_DIRTY, __ATOMIC_RELAXED) == ticket)
        s1_ui_shot_observe(ticket, SDR_LATER_CLEAN);
#else
    (void)stock;
#endif
}

static void sdr_publish(unsigned run_ticket, uint32_t terminal)
{
    /* The optional copy never waits for a manual save, and vice versa. */
    if (__atomic_exchange_n(&sdr_lock, 1, __ATOMIC_ACQUIRE)) return;
    unsigned flags = sdr_anchor_flags;
    for (unsigned i = 0; i < SDR_EVENTS; ++i)
        if (__atomic_load_n(sdr_seen+i, __ATOMIC_RELAXED) == run_ticket)
            flags |= 1u << i;
    sdr_last = (ShotReceipt){SDR_MAGIC, sizeof(ShotReceipt), sdr_start_at,
                            sdr_run_at, sdr_finish_at, terminal, flags};
    __atomic_store_n(&sdr_lock, 0, __ATOMIC_RELEASE);
}

static void sdr_save(S1KvHandle kv)
{
    if (kv < 0 || __atomic_exchange_n(&sdr_lock, 1, __ATOMIC_ACQUIRE)) return;
    ShotReceipt copy = sdr_last;
    __atomic_store_n(&sdr_lock, 0, __ATOMIC_RELEASE);
    if (!copy.magic) return;
    const S1KvRuntimeState *st = s1_kv_get_state();
    /* All existing settings are staged first. Bound wire overhead for
     * even maximum-length names; keep room for the other diagnostic keys. */
    unsigned wire = 24u + st->pool_used_bytes + st->mod_count * (S1_KV_NAME_MAX + 3u)
                    + st->entry_count * (S1_KV_KEY_MAX + 3u);
    unsigned reserve = 784u + sizeof(S1MonitorSnapshotFile) + 2u * (S1_KV_KEY_MAX + 3u);
    if (wire + reserve + sizeof copy + sizeof SDR_KEY + 3u <= S1_KV_WIRE_BUF_BYTES &&
        st->pool_used_bytes + reserve + sizeof copy <= S1_KV_POOL_BYTES &&
        st->entry_count + 3u <= S1_KV_MAX_ENTRIES)
        (void)s1_kv_set_blob(kv, SDR_KEY, &copy, sizeof copy);
}
#endif
#endif
