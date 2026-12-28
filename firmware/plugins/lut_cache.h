/* One step consumes at most one source/cache page or one Cr plane.
 * The RAM candidate is header + BEEF9 + the caller's complete grid.
 * Never alias the candidate with a destination being checked. */
static int lut_close(const S1SdkApi *a, S1LutTask *t)
{
    if (!t->open) return 0;
    t->open = 0;
    return a->vfs_close64(t->handle);
}

static void lut_release(const S1SdkApi *a, S1LutTask *t, int same_media)
{
    lut_close(a, t);
    /* Only an output we created for a confirmed miss, never a source,
     * an unreadable existing object or a path on a replacement card.
     * Once storage is vetoed leave a short object for length/CRC rejection. */
#ifdef S1_LUT_MEDIA_BLOCKED
    if (t->partial && S1_LUT_MEDIA_BLOCKED()) same_media = 0;
#endif
    if (t->partial && same_media && a->fs_unlink) a->fs_unlink(t->dst);
    t->partial = 0;
    if (t->stream.rgb) a->heap_free(t->stream.rgb);
    t->stream.rgb = 0;
}

static int lut_open(const S1SdkApi *a, S1LutTask *t, const char *path, int write)
{
    t->open = !a->vfs_open64(t->handle, path,
                            write ? S1_VFS_DISP_CREATE_ALWAYS : S1_VFS_DISP_OPEN_EXISTING,
                            write ? S1_VFS_MODE_WRITE_ONLY : S1_VFS_MODE_READ_ONLY);
    t->offset = 0;
    t->crc = ~0u;
    return t->open;
}

static int lut_start(const S1SdkApi *a, S1LutTask *t)
{
    const S1LutCatalogEntry *e = t->entry;
    if (!e || e->drv > 1 || e->fmt > S1_LUT_FMT_CUBE || e->style >= S1_STYLE_COUNT ||
        (t->mode == LUT_LIVE && e->needs_rebuild)) return -2;
    lut_build_path(t->path, sizeof t->path, e->drv, 0, e->fname);
    t->native = e->fmt == S1_LUT_FMT_S1L;
    t->stage = L_CHECK;
    if (t->native) return 0;
    char key[16];
    lut_make_cache_name(e->fname, e->fmt, key);
    lut_build_path(t->dst, sizeof t->dst, e->drv, "CACHE", key);
    t->meta = (S1LCacheMeta){.magic = S1L_CACHE_MAGIC, .name_crc = lut_name_crc(e->fname),
                             .parser_rev = S1L_PARSER_REV, .fmt = e->fmt, .style = e->style};
    if (t->mode == LUT_LIVE) return 0; /* never open a text source while switching */
    if (!lut_open(a, t, t->path, 0)) return -1;
    int64_t len = a->vfs_size64(t->handle);
    if (len <= 0 || len > 16 * 1024 * 1024) return -2;
    t->meta.src_size = len;
    t->stage = L_HASH;
    return 0;
}

static int lut_source_step(const S1SdkApi *a, S1LutTask *t, uint8_t *io, unsigned cap)
{
    unsigned n = t->meta.src_size - t->offset;
    if (n > cap) n = cap;
    if (n) {
        if (lut_vfs_read_dma(a, t->handle, io, n) != (int)n) return -2;
        t->crc = lut_crc32_update(t->crc, io, n);
        t->offset += n;
    }
    if (t->stage == L_PARSE) {
        int rc = lut_stream_feed(&t->stream, a, t->entry->fmt, io, n);
        if (rc) return rc;
    }
    if (n) return 0;
    if (a->vfs_size64(t->handle) != t->meta.src_size || lut_close(a, t)) return -2;
    if (t->stage == L_HASH) {
        t->meta.src_crc = ~t->crc;
        t->stage = L_CHECK;
    } else {
        /* Bind the pixels to the exact bytes consumed, not a different
         * version observed in the first pass. */
        if (~t->crc != t->meta.src_crc) return -4;
        t->meta.src_grid = t->stream.size;
        t->grid = t->mode == LUT_MANUAL && t->stream.size >= 33 ? 33 : 17;
        t->offset = 0;
        t->stage = L_PLANE;
    }
    return 0;
}

/* A transient read/close failure is NOT evidence of a stale target.
 * A confirmed miss can only publish after all source/shape checks and
 * complete RAM staging, including both header and payload checksums. */
static int lut_miss(const S1SdkApi *a, S1LutTask *t, int reason)
{
    if (lut_close(a, t)) return -2;
    if (t->native || t->mode == LUT_LIVE || t->mode == LUT_DIRECT) return reason;
    if (t->prepared) {
        t->stage = L_COMMIT;
        return 0;
    }
    if (!lut_open(a, t, t->path, 0) || a->vfs_size64(t->handle) != t->meta.src_size) return -2;
    lut_stream_init(&t->stream);
    t->stage = L_PARSE;
    return 0;
}

static int lut_check_target(const S1SdkApi *a, S1LutTask *t)
{
    const char *path = t->native ? t->path : t->dst;
    if (!lut_open(a, t, path, 0)) {
        if (!t->native && t->mode != LUT_LIVE &&
            (!a->fs_file_exists || a->fs_file_exists(path))) return -1;
        return lut_miss(a, t, -1);
    }
    int64_t len = a->vfs_size64(t->handle);
    if (len < 0) return -2;
    if (len != S1L17_TOTAL_SIZE && len != S1L33_TOTAL_SIZE) return lut_miss(a, t, -2);
    t->length = len;
    t->stage = L_VERIFY;
    return 0;
}

/* +1 = expected object; 0 = stale/corrupt; -1 = another valid object
 * in the same short-name bucket. Do not clobber a different source. */
static int lut_matches(S1LutTask *t, const uint8_t *io)
{
    S1LCacheMeta m;
    lut_copy(&t->hdr, io, sizeof t->hdr);
    unsigned grid = lut_header_grid(&t->hdr, t->length, &m);
    if (!grid || !s1l_preview_valid(io + S1L_HEADER_SIZE)) return 0;
    if (t->mode == LUT_SAVE) {
        if (!lut_equal(t->hdr.title, t->candidate.title, sizeof t->hdr.title)) return -1;
        return lut_equal(&t->hdr, &t->candidate, sizeof t->hdr);
    }
    if (t->meta.magic) {
        if (m.magic != S1L_CACHE_MAGIC || m.name_crc != t->meta.name_crc || m.fmt != t->meta.fmt)
            return -1;
        if (m.parser_rev != t->meta.parser_rev || m.style != t->meta.style ||
            (t->meta.src_grid && m.src_grid != t->meta.src_grid) || (t->meta.src_size &&
            (m.src_size != t->meta.src_size || m.src_crc != t->meta.src_crc))) return 0;
        /* Manual build requests Fine for large sources. Warm never
         * downgrades a validated 33^3 to its 17^3 preview. */
        if (t->mode == LUT_MANUAL && m.src_grid >= 33 && grid != 33) return 0;
    }
    if (!t->prepared) t->grid = grid;
    return 1;
}

static int lut_verify_step(const S1SdkApi *a, S1LutTask *t, uint8_t *io, unsigned cap)
{
    unsigned n = t->length - t->offset;
    if (n > cap) n = cap;
    if (lut_vfs_read_dma(a, t->handle, io, n) != (int)n) return -2;
    if (!t->offset) {
        int match = lut_matches(t, io);
        if (match < 0) return -4;
        if (!match) return lut_miss(a, t, -2);
    }
    unsigned skip = t->offset ? 0 : S1L_HEADER_SIZE;
    t->crc = lut_crc32_update(t->crc, io + skip, n - skip);
    unsigned prefix = S1L_HEADER_SIZE + S1L_BEEF9_BYTES;
    unsigned start = t->offset ? 0 : prefix;
    for (unsigned i = start + 3; i < n; i += 4)
        if (io[i]) return lut_miss(a, t, -2);
    if (t->mode == LUT_SAVE) {
        if ((!t->offset && !lut_equal(io + skip, t->beef, S1L_BEEF9_BYTES)) ||
            !lut_equal((uint8_t *)t->nodes + (t->offset + start - prefix), io + start, n - start))
            return lut_miss(a, t, -3);
    } else if (!t->prepared && t->mode != LUT_WARM) {
        lut_copy((uint8_t *)t->nodes + (t->offset + start - prefix), io + start, n - start);
    }
    t->offset += n;
    if (t->offset < t->length) return 0;
    if (a->vfs_size64(t->handle) != t->length) return -2;
    if (~t->crc != t->hdr.crc32) return lut_miss(a, t, -3);
    if (lut_close(a, t)) return -2;
    return 2;
}

/* The deployed VFS has no atomic rename. Once a miss has been confirmed
 * twice, serialize the complete staged image and reopen it for a byte
 * comparison. No extra full-file buffer, even for a 33^3 Fine table. */
static int lut_commit(const S1SdkApi *a, S1LutTask *t)
{
    if (!t->prepared || t->native || !a->vfs_write64) return LUT_ERR_CACHE_WR;
    if (!lut_open(a, t, t->dst, 1)) {
        const char *dir = t->entry->drv ? "B:\\LUT\\CACHE" : "A:\\LUT\\CACHE";
        if (!a->fs_file_exists || a->fs_file_exists(t->dst) || !a->fs_mkdir ||
            a->fs_mkdir(dir) || !lut_open(a, t, t->dst, 1)) return LUT_ERR_CACHE_WR;
    }
    t->partial = 1;
    t->length = lut_length(t->grid);
    t->stage = L_WRITE;
    return 0;
}

static int lut_image_page(S1LutTask *t, uint8_t *io, unsigned n, int verify)
{
    const uint8_t *parts[] = {(const uint8_t *)&t->candidate, (const uint8_t *)t->beef,
                              (const uint8_t *)t->nodes};
    const unsigned ends[] = {S1L_HEADER_SIZE, S1L_HEADER_SIZE + S1L_BEEF9_BYTES, t->length};
    unsigned offset = t->offset;
    for (unsigned i = 0; i < 3 && n; ++i) {
        if (offset >= ends[i]) continue;
        unsigned bytes = ends[i] - offset;
        if (bytes > n) bytes = n;
        const uint8_t *p = parts[i] + (offset - (i ? ends[i-1] : 0));
        if (verify) {
            if (!lut_equal(io, p, bytes)) return 0;
        } else lut_copy(io, p, bytes);
        offset += bytes;
        io += bytes;
        n -= bytes;
    }
    return n == 0;
}

static int lut_write_step(const S1SdkApi *a, S1LutTask *t, uint8_t *io, unsigned cap)
{
    int verify = t->stage == L_READBACK;
    if (verify && !t->open &&
        (!lut_open(a, t, t->dst, 0) || a->vfs_size64(t->handle) != t->length))
        return LUT_ERR_CACHE_WR;
    unsigned n = t->length - t->offset;
    if (n > cap) n = cap;
    if (!verify && !t->offset && t->mode == LUT_MANUAL) n = S1L_HEADER_SIZE + S1L_BEEF9_BYTES;
    if ((verify && lut_vfs_read_dma(a, t->handle, io, n) != (int)n) ||
        !lut_image_page(t, io, n, verify) ||
        (!verify && lut_vfs_write_dma(a, t->handle, io, n) != (int)n))
        return LUT_ERR_CACHE_WR;
    if (verify) {
        unsigned skip = t->offset ? 0 : S1L_HEADER_SIZE;
        t->crc = lut_crc32_update(t->crc, io + skip, n - skip);
    }
    t->offset += n;
    if (t->offset < t->length) return 0;
    if (a->vfs_size64(t->handle) != t->length || lut_close(a, t)) return LUT_ERR_CACHE_WR;
    if (verify) {
        if (~t->crc != t->candidate.crc32) return LUT_ERR_CACHE_WR;
        t->partial = 0;
        t->hdr = t->candidate;
        return 1;
    }
    t->stage = L_READBACK;
    return 0;
}

static int lut_step(const S1SdkApi *a, S1LutTask *t, uint8_t *io, unsigned cap)
{
    if (!a || !t || !io || !t->nodes || cap < S1_LUT_IO_CHUNK ||
        !a->vfs_open64 || !a->vfs_close64 || !a->vfs_read64 || !a->vfs_size64) return -2;
#ifdef S1_LUT_MEDIA_BLOCKED
    if (t->mode != LUT_LIVE && t->mode != LUT_DIRECT && S1_LUT_MEDIA_BLOCKED())
        return t->partial ? LUT_ERR_CACHE_WR : -8;
#endif
    if (cap > S1_LUT_BATCH_IO) cap = S1_LUT_BATCH_IO;
    cap &= ~3u;
    switch (t->stage) {
    case L_BEGIN: return lut_start(a, t);
    case L_HASH:
    case L_PARSE: return lut_source_step(a, t, io, cap);
    case L_CHECK: return lut_check_target(a, t);
    case L_VERIFY: return lut_verify_step(a, t, io, cap);
    case L_PLANE: {
        S1LutBakeCubeJob job;
        lut_stream_job(&job, &t->stream, t->nodes, t->grid);
        lut_bake_plane(&job, t->offset);
        if (++t->offset == t->grid) {
            a->heap_free(t->stream.rgb);
            t->stream.rgb = 0;
            t->stage = L_PACK;
        }
        return 0;
    }
    case L_PACK: return lut_stage_image(t);
    case L_COMMIT: return lut_commit(a, t);
    case L_WRITE:
    case L_READBACK: return lut_write_step(a, t, io, cap);
    }
    return -2;
}
