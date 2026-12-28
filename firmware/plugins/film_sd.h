/* One pinned pack; a private 4 KiB DMA staging area and one inactive
 * table only while an explicit configuration job is running. */
typedef enum { LOAD_PACK, LOAD_SELECT, RESCAN, PREPARE, SAVE_FAST, SAVE_FINE, CUSTOM, DEVELOP, SHUTTER, SH_AUTO, SH_STORE } Operation;
typedef struct {
    uint8_t block[FO_IO_BYTES];
    uint64_t handle[4];
    FoCacheIO io;
    FoServices services;
    FoPackLoad load;
    FoPack candidate;
    FoWarm warm;
    FoJob job;
    FoFrame target;
    FoCache cache;
    uint32_t *grid;
    unsigned leased, start_ms, stage, built, hits, failed;
    /* Rescan/warm and shutter-cache turns never coexist; SH_* also reuses
     * the otherwise inactive FoJob.options. Keep the PB3 size invariant. */
    union { unsigned batch, shot_rev; };
    union { unsigned depth, aux; };
    union { unsigned last_pct; int aux_result; };
    unsigned modal, wait, last_ms;
} FilmWork;
/* Constant size on ARM32 and the 64-bit replay host. In particular, an
 * inactive pack mounted behind this block has identical PB3 fragmentation
 * and diagnostic headroom on both targets. */
enum { FILM_WORK_BYTES = 6144 };
_Static_assert(sizeof(FilmWork) <= FILM_WORK_BYTES, "configuration workspace");
static FilmWork *work;
static Operation op;

static FoHeadroom headroom(void *ctx)
{
    (void)ctx;
    S1HeapStats h;
    api->heap_get_stats(&h);
    return (FoHeadroom){h.free_bytes, h.largest_free};
}

static void *reserve(void *ctx, uint32_t n, uint32_t align)
{
    (void)ctx;
    return align == FO_LINE ? f2_alloc(n) : 0;
}

static void give_back(void *ctx, void *p)
{
    (void)ctx;
    api->heap_free(p);
}

static int starts(const char *p, const char *prefix)
{
    while (*prefix)
        if (*p++ != *prefix++) return 0;
    return 1;
}

/* Only codec-generated paths, never a leaf supplied by a catalog record. */
static int valid_path(const char *p, int writing)
{
    if (!writing && starts(p, FO_PACK_PATH) && !p[sizeof(FO_PACK_PATH) - 1]) return 1;
    if (!starts(p, "LUT/CACHE33/") && !starts(p, "LUT/CACHE65/")) return 0;
    for (unsigned i = 12; i < 20; ++i)
        if (!((p[i] >= '0' && p[i] <= '9') || (p[i] >= 'A' && p[i] <= 'F'))) return 0;
    return p[20] == '.' && p[21] == 'L' && p[22] == p[9] && p[23] == p[10] && !p[24];
}

static FoResult card_open(void *ctx, const char *name, int writing, uint64_t *length)
{
    FilmWork *w = ctx;
    if (!valid_path(name, writing) || f2_stop(0)) return FO_IO_ERROR;
    char path[FO_PATH_BYTES + 3];
    path[0] = 'A' + sd.drive;
    path[1] = ':';
    path[2] = '\\';
    unsigned pos = 3;
    while (*name) {
        path[pos++] = *name == '/' ? '\\' : *name;
        ++name;
    }
    path[pos] = 0;
    int auto_write = op == SH_AUTO || op == SH_STORE;
    if (writing) {
        if (auto_write && !film_window()) return FO_BYPASS;
        if ((op != CUSTOM && op != RESCAN && op != SAVE_FINE && !auto_write) ||
            !api->vfs_write64 || !api->fs_mkdir)
            return FO_IO_ERROR;
        path[14] = 0; /* A:\LUT\CACHE33 or A:\LUT\CACHE65 */
        if (api->fs_mkdir(path) || f2_stop(0)) return FO_IO_ERROR;
        path[14] = '\\';
        /* Automatic builds never truncate an existing entry, including a
         * colliding name or a partially written file from a prior session. */
        if (auto_write && (!api->fs_file_exists || api->fs_file_exists(path) || f2_stop(0)))
            return FO_BYPASS;
    }
    unsigned disp = !writing ? S1_VFS_DISP_OPEN_EXISTING :
                    auto_write ? S1_VFS_DISP_CREATE_NEW : S1_VFS_DISP_CREATE_ALWAYS;
    if (api->vfs_open64(w->handle, path, disp, writing ? S1_VFS_MODE_WRITE_ONLY : S1_VFS_MODE_READ_ONLY))
        return !writing && api->fs_file_exists && api->fs_file_exists(path) == 0 ? FO_MISS : FO_IO_ERROR;
    int64_t n = api->vfs_size64(w->handle);
    if (n < 0 || (writing && n)) {
        api->vfs_close64(w->handle);
        return FO_IO_ERROR;
    }
    *length = (uint64_t)n;
    return FO_OK;
}

static int card_read(void *ctx, uint8_t *block, uint32_t n)
{
    FilmWork *w = ctx;
    return block == w->block && n <= FO_IO_BYTES ? f2_read(w->handle, block, n) : -1;
}

static int card_write(void *ctx, const uint8_t *block, uint32_t n)
{
    FilmWork *w = ctx;
    if (block != w->block || n > FO_IO_BYTES || f2_stop(0) ||
        ((op == SH_AUTO || op == SH_STORE) && !film_window())) return -1;
    api->dcache_clean((uint32_t)(uintptr_t)block, n);
    return api->vfs_write64(w->handle, block, n);
}

static int card_close(void *ctx)
{
    return api->vfs_close64(((FilmWork *)ctx)->handle);
}

static int start_work(Operation kind)
{
    if (!f2_begin()) return 0;
    work = reserve(0, FILM_WORK_BYTES, FO_LINE);
    if (!work) {
        s1_imaging(api)->media_release();
        __atomic_store_n(&sd.active, 0, __ATOMIC_RELEASE);
        f2_leave();
        return 0;
    }
    op = kind;
    uint8_t *p = (uint8_t *)work;
    for (unsigned i = 0; i < sizeof *work; ++i) p[i] = 0;
    work->io =
        (FoCacheIO){work, work->block, FO_IO_BYTES, card_open, card_read, card_write, card_close, f2_stop};
    /* The pack retains the allocator context until unmount, well beyond
     * the lifetime of this task. Only the short-lived VFS owns work. */
    work->services = (FoServices){0, headroom, reserve, give_back, F2_RESERVE, f2_stop, 0, &work->io};
    return 1;
}

static void discard_cache(FilmWork *w)
{
    if (w->cache.stage) {
        fo_cache_cancel(&w->cache);
        (void)fo_cache_step(&w->cache);
    }
    if (w->grid) api->heap_free(w->grid);
    w->grid = 0;
}

static void drain(FilmWork *w)
{
    if (w->load.stage) {
        fo_pack_cancel(&w->load);
        (void)fo_pack_step(&w->load);
    }
    if (w->warm.work) {
        fo_warm_cancel(&w->warm);
        (void)fo_warm_step(&w->warm);
    }
    if (w->job.active) {
        fo_ui_back(&w->job);
        (void)fo_develop_step(&w->job);
    }
    discard_cache(w);
    fo_pack_close(&w->candidate);
}
