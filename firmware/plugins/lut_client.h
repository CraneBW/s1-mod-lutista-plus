/* Synchronous adapter for a reserved live/manual edit. The explicit
 * rescan instead advances a private instance from its scheduler turns. */
static S1LutTask s_lut_parse_scratch;

static inline void lut_reset_task(S1LutTask *t, unsigned mode, const S1LutCatalogEntry *e,
                                  uint16_t *beef, uint32_t *nodes)
{
    for (unsigned i = 0; i < sizeof *t; ++i) ((uint8_t *)t)[i] = 0;
    t->mode = mode;
    t->entry = e;
    t->beef = beef;
    t->nodes = nodes;
}

static inline unsigned lut_generation(const S1SdkApi *a, unsigned drv)
{
    const S1OpticalV1 *o = s1_sdk_optical(a);
    return o && o->generation && drv < 2 ? o->generation(drv) : 0;
}

static inline int lut_stop_reason(const S1SdkApi *a, unsigned drv)
{
    const S1OpticalV1 *o = s1_sdk_optical(a);
    return o && o->stop_reason && drv < 2 && o->stop_reason(drv);
}

static int lut_run(const S1SdkApi *a, S1LutTask *t, uint8_t *io, unsigned cap,
                   s1_lut_prog_cb_fn progress, void *ctx)
{
    const S1LutCodecV1 *codec = lut_codec(a);
    if (!codec) return -2;
    unsigned drv = t->entry ? t->entry->drv : t->path[0] == 'B';
    unsigned boot = a->boot_env ? a->boot_env->drive_idx : 0;
    unsigned generation = lut_generation(a, drv), last = 0;
    int building = t->mode == LUT_MANUAL || t->mode == LUT_SAVE;
    int rc;
    do {
        if ((a->boot_env && boot != a->boot_env->drive_idx) || lut_generation(a, drv) != generation ||
            (building && lut_stop_reason(a, drv))) {
            rc = t->partial ? LUT_ERR_CACHE_WR : -2;
            break;
        }
        rc = codec->step(a, t, io, cap);
        if (!rc && t->mode == LUT_MANUAL) {
            unsigned pct = t->stage == L_HASH ? t->offset * 15 / t->meta.src_size :
                           t->stage == L_PARSE ? 15 + t->offset * 25 / t->meta.src_size :
                           t->stage == L_PLANE ? 40 + t->offset * 45 / t->grid :
                           t->prepared ? 85 : 15;
            if (progress && pct >= last + 10) {
                last = pct;
                progress(pct, ctx);
            }
            if (a->yield_ms && (t->stage == L_HASH || t->stage == L_PARSE ||
                (t->stage == L_PLANE && !(t->offset & 7)))) a->yield_ms(1);
        }
    } while (!rc);
    int same = generation == lut_generation(a, drv) && (!a->boot_env || boot == a->boot_env->drive_idx);
    codec->release(a, t, same && !lut_stop_reason(a, drv));
    t->entry = 0;
    if (!same && rc != LUT_ERR_CACHE_WR) rc = -8;
    t->last_cache_rc = rc < 0 ? rc : 0;
    if (rc > 0 && progress) progress(100, ctx);
    return rc;
}

static inline int lut_load_s1l_file(const S1SdkApi *a, const char *path, uint8_t *io, uint32_t cap,
                                     const S1LCacheMeta *expect, uint32_t *nodes, uint32_t *grid,
                                     uint8_t *style)
{
    S1LutTask *t = &s_lut_parse_scratch;
    lut_reset_task(t, LUT_DIRECT, 0, 0, nodes);
    lut_str_copy(t->path, sizeof t->path, path);
    if (expect) t->meta = *expect;
    t->native = 1;
    t->stage = L_CHECK;
    int rc = lut_run(a, t, io, cap, 0, 0);
    if (rc < 0) return rc;
    *grid = t->grid;
    if (style) *style = t->hdr.reserved[S1L_HDR_STYLE_IDX];
    return 0;
}

/* Explicit Fast Film export, not a text-derived cache. */
static inline int lut_save_s1l_cache(const S1SdkApi *a, uint8_t drive, const char *name,
                                      const char *title, uint8_t style, const S1LCacheMeta *meta,
                                      uint32_t *nodes, uint32_t grid, uint16_t *beef,
                                      uint8_t *io, uint32_t cap)
{
    if (drive > 1 || !title || !name) return -2;
    unsigned len = 0;
    while (len < sizeof s_lut_parse_scratch.hdr.title && title[len]) ++len;
    if (len == sizeof s_lut_parse_scratch.hdr.title) return -2;
    S1LutCatalogEntry e = {.drv = drive, .style = style};
    lut_str_copy(e.title, sizeof e.title, title);
    S1LutTask *t = &s_lut_parse_scratch;
    lut_reset_task(t, LUT_SAVE, &e, beef, nodes);
    lut_build_path(t->dst, sizeof t->dst, drive, "CACHE", name);
    if (meta) t->meta = *meta;
    t->grid = grid;
    t->stage = L_PACK;
    int rc = lut_run(a, t, io, cap, 0, 0);
    t->entry = 0;
    return rc < 0 ? rc : 0;
}

static inline int lut_load_entry_ex(const S1SdkApi *a, const S1LutCatalogEntry *e,
                                     uint8_t *io, uint32_t cap, uint16_t *beef,
                                     uint32_t *nodes, uint32_t *grid, uint8_t *rebaked,
                                     int build, S1SmpPool *smp, s1_lut_prog_cb_fn progress, void *ctx)
{
    (void)smp; /* no nested worker pool in a configuration operation */
    S1LutTask *t = &s_lut_parse_scratch;
    lut_reset_task(t, build ? LUT_MANUAL : LUT_LIVE, e, beef, nodes);
    if (rebaked) *rebaked = 0;
    int rc = lut_run(a, t, io, cap, progress, ctx);
    if (rc < 0) return !build && e->fmt != S1_LUT_FMT_S1L ? LUT_ERR_NO_CACHE : rc;
    *grid = t->grid;
    if (rebaked) *rebaked = rc == 1;
    return 0;
}

static inline int lut_load_entry(const S1SdkApi *a, const S1LutCatalogEntry *e, uint8_t *io,
                                  uint16_t *beef, uint32_t *nodes, uint32_t *grid,
                                  uint8_t *rebaked, int build)
{
    return lut_load_entry_ex(a, e, io, S1_LUT_IO_CHUNK, beef, nodes, grid, rebaked, build, 0, 0, 0);
}
