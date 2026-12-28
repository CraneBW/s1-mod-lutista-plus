/* FSD1; little-endian words on MC892. No image pointers or addresses are
 * written to KV. PB1 and the two native descriptor observers are separate. */
enum { FSD_DONE = 1, FSD_SHOT_GUARD, FSD_NO_SWAP, FSD_SETUP, FSD_KERNEL };
typedef struct {
    uint32_t magic, bytes, number, result, tick, edge, width, height;
    uint32_t prep_ms, color_ms, halo_ms, grain_ms, total_ms;
    uint32_t pauses, delay_errors, pb1_swaps, native_src_samples, native_src_moves;
    uint32_t native_dst_samples, native_dst_moves, worker_tiles, worker_replays;
    /* Size-discriminated FSD1 tail. The 88-byte V1 prefix is unchanged
     * except for its declared size; zeros here are observations, not
     * substitutes for measurements absent from old cards. */
    uint32_t delay_calls_phase[4], delay_ticks_phase[4]; /* PREP, LUT, HALO, GRAIN */
    uint32_t delay_req_ticks, delay_max_ticks, delay_min_ok_ticks, delay_zero_calls;
    uint32_t refresh_requests, ui_commits, progress_sent, progress_drawn, descriptor_probes;
    uint32_t layout, worker_flags, worker_posts, worker_withdrawn;
    uint32_t worker_delay_calls, worker_delay_ticks, worker_rows;
    uint32_t ring_bytes, halo_flags;
    uint32_t halo_steps[4], halo_step_ticks[4], halo_waits[4], halo_wait_ticks[4];
    /* No frame address, image bytes, path scan or file transfer on the
     * shutter path. Plane alignment is enough to explain vector eligibility. */
    uint32_t y_stride, uv_stride, grain_seed;
    uint8_t grid_source, y_mod8, uv_mod8, compact;
    uint8_t radius, threshold, halation, bloom, knee, strength, clump, chroma;
    FoGridIdentity identity;
} FilmShotDiag;
_Static_assert(offsetof(FilmShotDiag, delay_calls_phase) == 88 &&
               offsetof(FilmShotDiag, ring_bytes) == 184 && offsetof(FilmShotDiag, y_stride) == 256 &&
               offsetof(FilmShotDiag, identity) == 280 && sizeof(FilmShotDiag) == 308,
               "FSD1 layout");
enum { SH_LAYOUT_KNOWN=1, SH_LAYOUT_NV16=2, SH_LAYOUT_Y_CACHED=4, SH_LAYOUT_UV_CACHED=8,
       SH_LAYOUT_Y_BANK1=16, SH_LAYOUT_UV_BANK1=32, SH_DISPLAY_OBSERVED=64 };
enum { HS_CAPTURE, HS_FILTER, HS_COMPOSE, HS_OTHER };
enum { HS_TABLE_SPACE=1, HS_TABLE_EXPANDED=2 };
static struct {
    FilmShotDiag last;
    unsigned lock, number, published, staged;
    S1KvHandle kv;
} shot_diag = {.kv = S1_KV_INVALID_HANDLE};
typedef struct {
    FilmShotDiag d;
    uint32_t src, dst, swap_start, last_probe, report_time;
    unsigned commit_start;
} ShotWatch;
/* Only the main lane that changed SH_TRIGGERED to SH_PROCESSING
 * writes this working copy. No frame pointers; preserve shutter stack. */
static ShotWatch active_shot;

static unsigned shot_swap_count(void)
{
    return sd.port->bytes >= offsetof(S1OpticalV1, film_refresh) &&
           sd.port->shot_swaps ? sd.port->shot_swaps() : 0;
}

static unsigned shot_display(unsigned *commits)
{
    return S1_OPTICAL_COVERS(sd.port, shot_display) && sd.port->shot_display ?
           sd.port->shot_display(commits) : 0;
}

/* Do not follow either DMA pointer or assert that new buffers imply
 * new sensor pixels or panel scan-out. Qualify/stabilize descriptor reads
 * and count only transitions between valid samples. */
static uint32_t native_buffer(uint32_t va)
{
#if !defined(S1_HOST_TEST) || defined(S1_FILM_TEST_MMIO_CLOCK)
    volatile const uint32_t *p = (volatile const uint32_t *)(uintptr_t)va;
    uint32_t y = p[0x80/4], uv = p[0x84/4], w = p[0x74/4], h = p[0x78/4];
    if (!y || !uv || ((y | uv) & 63u) || !w || w > 8192 || !h || h > 6144 ||
        y != p[0x80/4] || uv != p[0x84/4] || w != p[0x74/4] || h != p[0x78/4])
        return 0;
    return y;
#else
    (void)va;
    return 0;
#endif
}

static void shot_sample(ShotWatch *w)
{
    ++w->d.descriptor_probes;
    uint32_t src = native_buffer(S1_VA_LV_FRAME_SRC), dst = native_buffer(S1_VA_LV_FRAME_DESC);
    if (src) {
        ++w->d.native_src_samples;
        w->d.native_src_moves += w->src && src != w->src;
    }
    if (dst) {
        ++w->d.native_dst_samples;
        w->d.native_dst_moves += w->dst && dst != w->dst;
    }
    w->src = src;
    w->dst = dst;
}

static void shot_finish(ShotWatch *w, unsigned result)
{
    shot_sample(w);
    w->d.magic = 0x31445346u; /* FSD1 */
    w->d.bytes = sizeof w->d;
    w->d.result = result;
    w->d.pb1_swaps = shot_swap_count() - w->swap_start;
    if (w->d.layout & SH_DISPLAY_OBSERVED) {
        unsigned commits = 0;
        w->d.progress_drawn = shot_display(&commits);
        w->d.ui_commits = commits - w->commit_start;
    }
    w->d.total_ms = now_ms() - w->d.tick;
    if (__atomic_exchange_n(&shot_diag.lock, 1, __ATOMIC_ACQUIRE)) return;
    w->d.number = ++shot_diag.number;
    shot_diag.last = w->d;
    __atomic_store_n(&shot_diag.published, w->d.number, __ATOMIC_RELEASE);
    __atomic_store_n(&shot_diag.lock, 0, __ATOMIC_RELEASE);
}

/* RAM mailbox only. The next ordinary CONFIG save writes the snapshot.
 * No new timer, SD diagnostic file or shutter-triggered flush. */
static void shot_diag_tick(void)
{
    /* Only uiTSK stages configuration. Keep its copy separate from the
     * shutter mailbox and off the Slot 7 stack (strict 256 B limit). */
    static FilmShotDiag snapshot;
    if (shot_diag.kv < 0 || !api->kv_set_blob ||
        __atomic_load_n(&shot_diag.published, __ATOMIC_ACQUIRE) == shot_diag.staged ||
        __atomic_exchange_n(&shot_diag.lock, 1, __ATOMIC_ACQUIRE)) return;
    snapshot = shot_diag.last;
    __atomic_store_n(&shot_diag.lock, 0, __ATOMIC_RELEASE);
    if (snapshot.number && snapshot.number != shot_diag.staged &&
        !api->kv_set_blob(shot_diag.kv, "_film_shot", &snapshot, sizeof snapshot))
        shot_diag.staged = snapshot.number;
}
