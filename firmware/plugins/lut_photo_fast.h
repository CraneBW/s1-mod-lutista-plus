/* Optional v2.5 tail. The normal LUT recipe stays OFF while another group
 * member borrows this provider. The editor reservation excludes batch jobs;
 * per-lane photo locks serialize the two static bake descriptors. */
static int lut_group_off(void)
{
    if (!s_enabled && !s_comp_ready && !s_defer_apply) return 0;
    if (s_reconfig_busy || s_batch_busy) return -1;
    s_enabled = s_comp_ready = s_beef_ready = 0;
    s_source_pending = 0;
    s_defer_apply = s_defer_style = s_deferred_uitsk_sync = 0;
    sync_photo_active(0);
    if (!s_lv.monitor_buf) s1_lv_avio_sync(&s_lv, 0);
    lut_apply_style_linkage();
    if (s_kv >= 0 && s_api->kv_set_i32) s_api->kv_set_i32(s_kv, "en", 0);
    return 0;
}

static void fast_strips(uint32_t count, S1PhotoStripFn fn, void *job)
{
    s1_smp_pool_run(s_mem ? &s_smp : 0, s_api, count, 1, 4, fn, job);
}

static int fast_publish_grid(const uint32_t *nodes, uint32_t grid)
{
    if (grid != 17 && grid != 33) return -1;
    if (!nodes) {
        s_guest = guest_grid = 0;
        s_source_pending = 0;
        if (!s_lv.monitor_buf) s1_lv_avio_sync(&s_lv, 0);
        return 0;
    }
    if (s_enabled || s_batch_busy || !ensure_heap_mem()) return -1;
    uint32_t *sub = grid == 33 ? s_mem->comp_ycbcr17 : 0;
    s1_lut_compose_dual_ex(nodes, grid, 100, 0, 0, 0, grid, s_mem->comp_ycbcr,
                           sub, s_mem->y17_hot, 0, &s_comp_is_mono);
    guest_grid = grid;
    s_guest = 1;
    if (source_publish(1)) s1_lv_avio_sync(&s_lv, lv_want_enable());
    return 0;
}

static int fast_publish(const uint32_t *nodes)
{
    return fast_publish_grid(nodes, 17);
}

static void fast_bake(S1PhotoPass *p, S1PhotoGrainFn grain)
{
    if (!s_guest || !s_mem || lut_playback_blocked()) return;
    int tiny = p->w < 1024 && p->bake_h < 1024;
    uint8_t grid = guest_grid;
    const uint32_t *lut = s_mem->comp_ycbcr;
    if (grid == 33 && !lut_fine_size(p)) {
        grid = 17;
        lut = s_mem->comp_ycbcr17;
    }
    /* Color-only uses the same complete writer as an ordinary LUT. */
    if (!grain) {
        if (tiny)
            s1_lut_bake_pass_single(p, 17, s_comp_is_mono, S1_LUT_DITHER_OFF,
                s_mem->y17_hot, lut, &s_mem->bounce_tiny);
        else
            s1_lut_bake_pass(&s_smp, s_api, p, grid, s_comp_is_mono, S1_LUT_DITHER_OFF,
                s_mem->y17_hot, lut, s_mem->bounce);
        return;
    }
    S1LutBakeJob *job = tiny ? &s_lut_tiny_job : &s_lut_bake_job;
    uint32_t n = s1_lut_bake_init_job(job, p, grid, s_comp_is_mono, S1_LUT_DITHER_OFF,
        s_mem->y17_hot, lut, tiny ? &s_mem->bounce_tiny : s_mem->bounce);
    job->grain = grain;
    S1PhotoStripFn fn=bake_worker(job,p);
    if (tiny) fn(job, 0, n, 0);
    else fast_strips(n, fn, job);
    p->modified = 1;
}

/* Film keys have 'F' at byte 3, never the manual builder's 'C'/'V'.
 * Use a full 33^3 scratch destination even when expecting a 17^3 file. */
static int fast_file(const char *name, const char *title, uint32_t *nodes, int save)
{
    if (!name && !title && !nodes)
        return save == -1 ? S1_PHOTO_FAST_AUX_TAG : !save ? S1_PHOTO_FAST_GRID_TAG : -1;
    const S1SdkApi *a = s_api;
    if (!a->boot_env || !a->vfs_open64 || !a->vfs_read64 || !a->vfs_close64 ||
        !a->vfs_size64 || !nodes || !name || s_batch_busy || !ensure_heap_mem() ||
        (save && (warming() || !title || !a->fs_mkdir || !a->vfs_write64))) return -1;
    uint8_t drive = a->boot_env->drive_idx;
    if (drive > 1) return -1;
    uint32_t i = 0;
    while (i < 8 && ((name[i] >= 'A' && name[i] <= 'Z') ||
                     (name[i] >= '0' && name[i] <= '9') || (!title && name[i] == '_'))) ++i;
    if (!i || !lut_str_ieq(name + i, ".S1L") || (title && (i != 8 || name[3] != 'F')))
        return -1;
    uint32_t cap, grid;
    uint8_t *io = get_dfs_io_buf(&cap);
    if (!io || cap < S1_LUT_BATCH_IO) return -1;
    /* The codec now compares both a hit and a newly closed file against
     * the staged bytes. No third pass or raw-slot eviction on save. */
    if (save) return lut_save_s1l_cache(a, drive, name, title, S1_STYLE_UNSET, 0,
                       nodes, 17, s_mem->beef_scratch, io, cap);
    char path[32];
    lut_build_path(path, sizeof path, drive, title ? "CACHE" : "ARRI", name);
    /* Reuse the inactive raw slot, invalidating its filename binding first. */
    s_lut2_grid = 0;
    s_loaded_l2[0] = 0;
    uint32_t *tmp = s_mem->lut2_raw;
    if (lut_load_s1l_file(a, path, io, cap, 0, tmp, &grid, 0) ||
        grid != 17 || s_lut_parse_scratch.hdr.reserved[S1L_HDR_STYLE_IDX] !=
                      (title ? S1_STYLE_UNSET : S1_STYLE_VLOG) ||
        s_lut_parse_scratch.hdr.flags != (S1L_FLAG_BEEF9 | S1L_FLAG_YCBCR17)) return -1;
    /* A shortened cache filename alone cannot identify an external recipe. */
    if (title) {
        const char *id = s_lut_parse_scratch.hdr.title;
        for (i = 0; i < sizeof s_lut_parse_scratch.hdr.title; ++i) {
            if (id[i] != title[i]) return -1;
            if (!id[i]) break;
        }
        if (i == sizeof s_lut_parse_scratch.hdr.title) return -1;
    }
    for (i = 0; i < S1L_YCBCR17_NODES; ++i) nodes[i] = tmp[i];
    return 0;
}

/* Only the owner of the application media reservation may call this.
 * The workers are the existing MC892 dormant tasks: no new TID/stack.
 * Never wait for an in-use pool, and never accept native image pointers. */
static int fast_aux_try(void (*fn)(void *), void *ctx)
{
#ifndef S1_HOST_TEST
    if (s_mem && !s_batch_busy && !s_reconfig_busy && !s_smp.running &&
        !s_smp.active_mask) {
        if (!fn) {
            s1_smp_pool_warmup(&s_smp);
            return s_smp.state == 1u && s_smp.workers;
        }
        return s1_smp_aux_submit(&s_smp, fn, ctx);
    }
#else
    (void)fn; (void)ctx;
#endif
    return 0;
}

static const S1PhotoFast fast = {fast_strips, fast_publish, fast_bake, fast_file, fast_publish_grid, fast_aux_try};
