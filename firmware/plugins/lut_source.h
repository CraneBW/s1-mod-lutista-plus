/* MC892 V2.40 ordinary display bank ownership. The codec scratch and the
 * photo grids are not readers of the delivery banks. No native RAM writes. */
#ifdef SOURCE_PROOF
#define SOURCE_WRITER 0x002BEC08u  /* shared by queued and saved-config apply */
#define SOURCE_RECEIVE 0x0029BE5Cu /* BL 0x002BED4C, message type 20 */
#define SOURCE_UPLOAD 0x002F63C8u  /* BL 0x0048AC90, bank writes before return */
#define SOURCE_WRITER_WORD 0xb095b5f0u
#define SOURCE_RECEIVE_WORD 0xff76f022u
#define SOURCE_UPLOAD_WORD 0xfc62f194u
#define SOURCE_READ(a) (*(const volatile uint32_t *)(uintptr_t)(a))
typedef void (*source_write_fn)(uint32_t, uint32_t, const void *);
typedef void (*source_upload_fn)(void *, const uint32_t *);
typedef struct { uint32_t active, begun; } SourceCalls;
static source_write_fn s_source_receive, s_source_write;
static source_upload_fn s_source_upload;
static SourceCalls s_source_access, s_source_writes;
static uint32_t s_source_turn;
static uint32_t s_source_queued[3];
static uint8_t s_source_hooks, s_source_session, s_source_warned;

/* Readers/writers never wait. A brief native overlap invalidates the
 * optimistic snapshot even if the native call has already returned. */
static __attribute__((noinline)) void source_enter(SourceCalls *calls)
{
    __atomic_fetch_add(&calls->active, 1, __ATOMIC_ACQ_REL);
    __atomic_fetch_add(&calls->begun, 1, __ATOMIC_ACQ_REL);
}

static int source_idle(SourceCalls *calls, uint32_t *stamp)
{
    *stamp = __atomic_load_n(&calls->begun, __ATOMIC_ACQUIRE);
    return !__atomic_load_n(&calls->active, __ATOMIC_ACQUIRE);
}

static int source_unchanged(SourceCalls *calls, uint32_t stamp)
{
    __atomic_thread_fence(__ATOMIC_ACQ_REL);
    return !__atomic_load_n(&calls->active, __ATOMIC_ACQUIRE) &&
           stamp == __atomic_load_n(&calls->begun, __ATOMIC_ACQUIRE);
}

static int source_index(uint32_t addr)
{
    if (!s_mem) return -1;
    for (unsigned i = 0; i < 3; ++i)
        if ((uint32_t)(uintptr_t)source_octants[i] == addr) return (int)i;
    return -1;
}

static void source_done(void)
{
    __atomic_fetch_sub(&s_source_access.active, 1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&s_source_turn, 1, __ATOMIC_RELEASE);
}

static void source_receive(uint32_t output, uint32_t layer, const void *cfg)
{
    const uint32_t *words = cfg;
    int i = __atomic_load_n(&s_source_session, __ATOMIC_ACQUIRE) &&
            words && words[0] == 1 ? source_index(words[12]) : -1;
    s_source_receive(output, layer, cfg);
    if (i >= 0) {
        __atomic_fetch_sub(&s_source_queued[i], 1, __ATOMIC_RELEASE);
        __atomic_fetch_add(&s_source_turn, 1, __ATOMIC_RELEASE);
    }
}

static void source_write(uint32_t output, uint32_t layer, const void *cfg)
{
    if (!__atomic_load_n(&s_source_session, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&s_consume.ticket, __ATOMIC_ACQUIRE)) {
        s_source_write(output, layer, cfg);
        return;
    }
    source_enter(&s_source_access);
    source_enter(&s_source_writes);
    s_source_write(output, layer, cfg);
    __atomic_fetch_sub(&s_source_writes.active, 1, __ATOMIC_RELEASE);
    source_done();
}

static void source_upload(void *context, const uint32_t *record)
{
    uint32_t ticket = __atomic_load_n(&s_consume.ticket, __ATOMIC_ACQUIRE);
    if (!ticket && !__atomic_load_n(&s_source_session, __ATOMIC_ACQUIRE)) {
        s_source_upload(context, record);
        return;
    }
    source_enter(&s_source_access);
    uint32_t stamp;
    uint32_t desc = __atomic_load_n(&s_consume.descriptor, __ATOMIC_ACQUIRE);
    int eligible = ticket && (uintptr_t)context == S1_VA_AVIO_CH0_BASE &&
                   (uintptr_t)record == LCD_PENDING && source_idle(&s_source_writes, &stamp) &&
                   desc && SOURCE_READ(LCD_PENDING + 4u) == desc &&
                   SOURCE_READ(LCD_RECEIVER) == (ticket & 3u) && SOURCE_READ(LCD_RECEIVER + 4u) == 1u;
    s_source_upload(context, record);
    /* 48AC98 reads the original record, not a substituted/cached operand.
     * Any overlapping writer can change which descriptor it actually fetched. */
    /* A writer already in stock before the first ticket cannot publish our
     * descriptor; the final compare also rejects that pre-observer overwrite. */
    if (eligible && SOURCE_READ(LCD_PENDING + 4u) == desc &&
        source_unchanged(&s_source_writes, stamp) &&
        ticket == __atomic_load_n(&s_consume.ticket, __ATOMIC_ACQUIRE))
        __atomic_store_n(&s_consume.confirmed, ticket, __ATOMIC_RELEASE);
    source_done();
}

static void source_init_hooks(void)
{
    if (!s_api->hook_bl || !s_api->hook_inline || !s_api->hook_remove) return;
#ifndef S1_HOST_TEST
    if (SOURCE_READ(SOURCE_WRITER) != SOURCE_WRITER_WORD ||
        SOURCE_READ(SOURCE_RECEIVE) != SOURCE_RECEIVE_WORD ||
        SOURCE_READ(SOURCE_UPLOAD) != SOURCE_UPLOAD_WORD) return;
#endif
    S1HookId write, receive, upload;
    if (s_api->hook_inline(SOURCE_WRITER, (void *)source_write, &write, (void **)&s_source_write) != S1_HOOK_OK) return;
    if (s_api->hook_bl(SOURCE_RECEIVE, (void *)source_receive, &receive, (void **)&s_source_receive) != S1_HOOK_OK) {
        s_api->hook_remove(write);
        return;
    }
    if (s_api->hook_bl(SOURCE_UPLOAD, (void *)source_upload, &upload, (void **)&s_source_upload) != S1_HOOK_OK) {
        s_api->hook_remove(receive);
        s_api->hook_remove(write);
        return;
    }
    s_source_hooks = 1;
}

static int source_unreferenced(unsigned i)
{
    uint32_t desc = (uint32_t)(uintptr_t)source_octants[i];
    if (__atomic_load_n(&s_source_queued[i], __ATOMIC_ACQUIRE)) return 0;
    if (SOURCE_READ(0x026E9B00u) == desc) return 0; /* HDMI's second upload record */
    for (unsigned n = 0; n < 3; ++n) {
        if (SOURCE_READ(LCD_RECEIVER + 52u + 72u*n) == desc ||
            SOURCE_READ(LCD_PENDING + 4u + 8u*n) == desc) return 0;
    }
    return 1;
}
#endif

#ifdef SOURCE_PROOF
static uint32_t s_source_wait;
#endif

static uint16_t *source_choose(void)
{
#ifdef SOURCE_PROOF
    uint32_t stamp;
    if (!s_source_hooks || !source_idle(&s_source_access, &stamp)) return 0;
#endif
    volatile uint32_t *slots = s1_lv_slot_ptrs(&s_lv);
    uint32_t slot = slots ? slots[1] : 0;
    uint16_t *p = 0;
    for (unsigned n = 1; n <= 3; ++n) {
        unsigned i = (s_beef_idx + n) % 3;
        uint16_t *candidate = source_bank(i);
        if (candidate == s_lv.beef_buf || (uint32_t)(uintptr_t)candidate == slot) continue;
#ifdef SOURCE_PROOF
        if (!source_unreferenced(i)) continue;
#endif
        p = candidate;
        break;
    }
#ifdef SOURCE_PROOF
    if (!source_unchanged(&s_source_access, stamp)) return 0;
#endif
    return p;
}

/* Three small 9^3 delivery banks in the existing heap allocation allow
 * one retained HDMI config and two LCD revisions. Older native pointers
 * are never recycled on age. */
static int source_publish(int fresh)
{
#ifdef SOURCE_PROOF
    if (!s_source_hooks) {
        s_source_pending = 0;
        if (!s_source_warned && s_api->ui_show_toast) {
            s_source_warned = 1;
            s_api->ui_show_toast("监看不可用，可直出|Preview unavailable; photo LUT on",S1_UI_TOAST_WARN);
        }
        return 0;
    }
    __atomic_store_n(&s_source_session, 1, __ATOMIC_RELEASE);
    uint32_t turn = __atomic_load_n(&s_source_turn, __ATOMIC_ACQUIRE);
    if (!fresh && turn == s_source_wait) return 0;
    s_source_wait = turn;
#else
    (void)fresh;
#endif
    s_source_pending = 1;
    uint16_t *candidate = source_choose();
    if (!candidate) return 0;
    unsigned grid = s_guest ? guest_grid : s_comp_grid;
    const uint32_t *nodes = s_guest && grid == 33 ? s_mem->comp_ycbcr17 : s_mem->comp_ycbcr;
    s1_lut_build_beef9_from_ycbcr(nodes, s_guest ? 17 : grid, candidate);
    if (s_lv.beef_buf) {
        unsigned i = 0;
        while (i < S1L_BEEF9_WORDS && candidate[i] == s_lv.beef_buf[i]) ++i;
        if (i == S1L_BEEF9_WORDS) {
            s_source_pending = 0;
            s_beef_ready = 1;
            return !s_lv.hold_source && !s_lv.applied;
        }
    }
    if (s_api->dcache_clean) s_api->dcache_clean((uint32_t)(uintptr_t)candidate, S1L_BEEF9_BYTES);
    s1_bake_dsb();
    for (unsigned i = 0; i < 3; ++i)
        if (source_bank(i) == candidate) s_beef_idx = i;
    s1_lv_avio_set_buf(&s_lv, candidate);
    s_source_pending = 0;
    s_beef_ready = 1;
    if (s_lv.hold_source || s_lv.monitor_buf) return 0;
    s_lv.pending_dirty = 1;
    return 1;
}
