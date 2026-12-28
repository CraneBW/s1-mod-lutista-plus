/* End-to-end integration test. This executable links ONLY the runtime
 * archive (no reference object, fixture or compiled test pack). */
#define _POSIX_C_SOURCE 200809L
#include "film_develop_ui.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *root;
    FILE *file;
    uint32_t used, peak;
    struct { void *ptr; uint32_t bytes; } live[2];
} Owner;

static FoHeadroom stats(void *opaque)
{
    Owner *o = opaque;
    uint32_t free_bytes = 2*1024*1024 - o->used;
    return (FoHeadroom){free_bytes, free_bytes};
}

static void *alloc_block(void *opaque, uint32_t size, uint32_t align)
{
    Owner *o = opaque;
    unsigned i = o->live[0].ptr ? 1 : 0;
    assert(!o->live[i].ptr && align == 64 && size <= stats(o).free_bytes);
    assert(!posix_memalign(&o->live[i].ptr, align, size));
    o->live[i].bytes = size;
    o->used += size;
    if (o->peak < o->used) o->peak = o->used;
    return o->live[i].ptr;
}

static void free_block(void *opaque, void *ptr)
{
    Owner *o = opaque;
    unsigned i = o->live[0].ptr == ptr ? 0 : 1;
    assert(ptr && o->live[i].ptr == ptr);
    o->used -= o->live[i].bytes;
    o->live[i].ptr = NULL;
    free(ptr);
}

static FoResult open_file(void *opaque, const char *path, int write, uint64_t *len)
{
    Owner *o = opaque;
    char file[1024];
    assert(!o->file && !write && snprintf(file, sizeof file, "%s/%s", o->root, path) < (int)sizeof file);
    o->file = fopen(file, "rb");
    if (!o->file) return FO_MISS;
    assert(!fseek(o->file, 0, SEEK_END));
    *len = (uint64_t)ftell(o->file);
    rewind(o->file);
    return FO_OK;
}

static int get(void *opaque, uint8_t *data, uint32_t n)
{
    return (int)fread(data, 1, n, ((Owner *)opaque)->file);
}

static int close_file(void *opaque)
{
    Owner *o = opaque;
    assert(o->file);
    int rc = fclose(o->file);
    o->file = NULL;
    return rc;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    static uint8_t block[4096] __attribute__((aligned(64)));
    static uint8_t y[80*42], uv[sizeof y];
    Owner owner = {.root=argv[1]};
    FoCacheIO io = {&owner, block, sizeof block, open_file, get, NULL, close_file, NULL};
    FoServices svc = {&owner, stats, alloc_block, free_block, 32768, NULL, NULL, &io};
    FoPackLoad load = {0};
    FoPack pack = {0};
    FoOptions opt;
    assert(fo_options_default(&opt, &pack) == FO_PACK_MISSING && !opt.enabled);
    assert(fo_pack_begin(&load, &pack, &svc) == FO_OK);
    FoResult rc;
    do { rc = fo_pack_step(&load); } while (rc == FO_MORE);
    assert(rc == FO_OK && !owner.file && owner.used == pack.image->header.file_bytes);
    assert(fo_options_default(&opt, &pack) == FO_OK && !opt.enabled);
    assert(fo_ui_enable(&opt, 1, 0) && !fo_ui_enable(&opt, 1, 1));
    FoFrame frame = {{y, 80, sizeof y, 0}, {uv, 80, sizeof uv, 0}, 80, 42, 0, 1, FO_NV16, NULL, NULL};
    uint32_t observed = 0;
    FoOverlay view;
    for (unsigned i = 0; i < fo_pack_count(&pack); ++i) {
        assert(fo_ui_adjust(&opt, FO_MENU_PRESET, (int)i) == FO_OK);
        for (unsigned mode = 0; mode < 2; ++mode) {
            assert(fo_ui_adjust(&opt, FO_MENU_PRECISION, (int)mode) == FO_OK);
            for (unsigned p = 0; p < sizeof y; ++p) { y[p] = (uint8_t)(p*11); uv[p] = 0; }
            FoJob job = {0};
            assert(fo_develop_begin(&job, &opt, FO_DARKROOM_DEVELOP, &frame, &svc) == FO_OK);
            do {
                assert(job.phase != FO_SPECTRAL_BAKE);
                rc = fo_develop_step(&job);
            } while (rc == FO_MORE);
            assert(rc == FO_OK && job.cache_hit && !job.baked_nodes && !owner.file);
            assert(owner.used == pack.image->header.file_bytes);
            fo_ui_snapshot(&view, &job, 2400);
            assert(!strcmp(view.stock_name, fo_stock_name(&pack, i)));
            ++observed;
        }
    }
    assert(observed == 2*pack.count);
    fo_pack_close(&pack);
    assert(!owner.used && !fo_pack_count(&pack) && view.stock_name[0]);
    printf("PASS external SD package: %u direct spectral hits, 0 rebuilt nodes, peak %u B, live 0 B\n",
           observed, owner.peak);
    return 0;
}
