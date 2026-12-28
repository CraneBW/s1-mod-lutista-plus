#include "film_internal.h"

static void copy_options(FoOptions *to, const FoOptions *from)
{
    const uint8_t *src = (const uint8_t *)from;
    uint8_t *dst = (uint8_t *)to;
    for (size_t i = 0; i < sizeof *to; ++i) dst[i] = src[i];
}

FoResult fo_options_select(FoOptions *o, const FoPack *pack, unsigned index)
{
    if (!o) return FO_INVALID;
    const FoFilm *film = fo_pack_film(pack, index);
    if (!film) return fo_pack_count(pack) ? FO_INVALID : FO_PACK_MISSING;
    FoResult rc = fo_look_default(&o->look, pack, index, o->enabled);
    if (rc != FO_OK) return rc;
    o->diffusion = fo_classic_diffusion_preset(pack, (FoRadius)film->classic_level);
    o->lab = fo_lab_diffusion_preset(pack, (FoRadius)film->lab_level);
    o->grain = (FoGrain){film->seed, film->strength, film->clump, film->chroma};
    return FO_OK;
}

FoResult fo_options_default(FoOptions *o, const FoPack *pack)
{
    if (!o) return FO_INVALID;
    fo_zero(o, sizeof *o);  /* deliberately NOT restored from persistent settings */
    o->edge = 65;
    o->lanes = FO_WORKERS;
    return fo_options_select(o, pack, 0);
}

static FoResult finish(FoJob *j, FoResult status)
{
    if (j->cache.stage) {
        fo_cache_cancel(&j->cache);
        (void)fo_cache_step(&j->cache);
    }
    if (j->work) j->services->free_fn(j->services->ctx, j->work);
    j->work = NULL;
    j->cache.baker.nodes = NULL;
    j->pass.nodes = NULL;
    j->halo.sum = NULL;
    j->halo.energy = j->halo.psf = j->halo.scratch = NULL;
    j->halo.curve_space = NULL;
    j->halo.expanded = NULL;
    j->result = status;
    if (status == FO_OK) {
        j->percent = 100;
        j->phase = FO_ENCODE_DONE;
    }
    __atomic_store_n(&j->active, 0u, __ATOMIC_RELEASE);
    return status;
}

/* Color and spatial passes do not overlap in time. Reuse the LUT allocation
 * for the rolling ring. Reduce parallelism before sacrificing precision. */
static FoResult acquire(FoJob *j)
{
    const FoServices *s = j->services;
    FoOptions *o = &j->options;
    for (unsigned n = o->edge; n >= 17; n = (n+1) >> 1) {
        FoHeadroom mem = s->stats_fn(s->ctx);
        if (mem.free_bytes <= s->reserve) break;
        uint32_t budget = fo_min(mem.largest_free, mem.free_bytes - s->reserve);
        uint32_t prev = 0;
        /* First try every nominal wave width. Only a headroom-limited
         * fallback may increase the reduction pitch of the three PSFs. */
        for (unsigned attempt = 0; attempt < 2*o->lanes; ++attempt) {
            unsigned k = o->lanes - attempt % o->lanes;
            FoLabDiffusion lab = o->lab;
            if (attempt >= o->lanes) {
                if (n == 65 || lab.compact) break;
                lab.compact = 1;
            }
            uint32_t ring = (uint32_t)fo_lab_halo_bytes(j->frame, lab, k);
            uint32_t need = fo_align(ring > FO_LUT_BYTES(n) ? ring : FO_LUT_BYTES(n));
            if (need > budget || need == prev) continue;
            prev = need;
            /* The full 65-cube normally covers both phases. At 33 prefer
             * space for the exact encode curve when the reserve allows.
             * A rejected larger request must not lower precision or lanes. */
            uint32_t fast = fo_align(fo_lab_preferred(j->frame, ring));
            void *work = NULL;
            if (n >= 33 && fast > need && fast <= budget) {
                work = s->alloc_fn(s->ctx, fast, FO_LINE);
                if (work) need = fast;
            }
            if (!work) work = s->alloc_fn(s->ctx, need, FO_LINE);
            if (!work) continue;  /* competing allocation, or record limit */
            j->work = work;
            if (((uintptr_t)work & (FO_LINE-1)) || (uintptr_t)work > UINTPTR_MAX - need ||
                fo_overlap(work, need, j, sizeof *j) ||
                fo_frame_overlaps(j->frame, work, need)) return FO_INVALID;
            j->bytes = need;
            o->lab = lab;
            j->edge = n;
            j->lanes = k;
            return n == o->edge ? FO_OK : n == 33 ? FO_FALLBACK_33 : FO_FALLBACK_17;
        }
    }
    return FO_NOMEM;
}

static FoResult cold(FoJob *j)
{
    j->phase = FO_SPECTRAL_BAKE;
    return fo_baker_init(&j->cache.baker, &j->options.look, j->edge, j->work, j->bytes);
}

FoResult fo_develop_begin(FoJob *j, const FoOptions *o, FoTrigger trigger,
                          const FoFrame *f, const FoServices *s)
{
    if (!j || !o || (unsigned)trigger > FO_BURST) return FO_INVALID;
    /* No frame access, cache probe, task, allocation or change to a running
     * job from the regular capture path, even while the switch is ON. */
    if (!o->enabled || trigger != FO_DARKROOM_DEVELOP) return FO_BYPASS;
    if (__atomic_load_n(&j->active, __ATOMIC_ACQUIRE)) return FO_BUSY;
    if (!fo_pack_count(o->look.pack)) return FO_PACK_MISSING;
    if (o->lab.pack != o->look.pack || o->enabled != 1 || (o->edge != 65 && o->edge != 33) ||
        !o->lanes || o->lanes > FO_WORKERS || !fo_lab_diffusion_valid(o->lab) ||
        o->grain.strength > 100 || o->grain.chroma > 200 || o->grain.clump > 200 ||
        !fo_frame_valid(f) || f->row_step != 1 || f->row0 ||
        fo_frame_overlaps(f, o->look.pack->image, FO_PACK_BYTES(o->look.pack->count)) ||
        fo_frame_overlaps(f, j, sizeof *j) || !s || !s->stats_fn || !s->alloc_fn || !s->free_fn ||
        fo_frame_overlaps(f, s, sizeof *s) || fo_overlap(j, sizeof *j, s, sizeof *s) ||
        (s->cache && (fo_frame_overlaps(f, s->cache, sizeof *s->cache) ||
                      fo_overlap(j, sizeof *j, s->cache, sizeof *s->cache) ||
                      fo_frame_overlaps(f, s->cache->block, FO_IO_BYTES) ||
                      fo_overlap(j, sizeof *j, s->cache->block, FO_IO_BYTES)))) return FO_INVALID;
    FoOptions options;
    copy_options(&options, o);
    options.look.spectral = 1;
    if (!fo_look_valid(&options.look)) return FO_INVALID;
    if (fo_mono(fo_film(&options.look))) options.lab.halation = 0;
    fo_zero(j, sizeof *j);
    copy_options(&j->options, &options);
    j->frame = f;
    j->services = s;
    if (s->stop_fn && s->stop_fn(s->ctx)) return finish(j, FO_CANCELLED);
    j->resolution = acquire(j);
    if (j->resolution < 0) return finish(j, j->resolution);
    FoResult rc;
    if (s->cache && j->edge != 17) {
        j->phase = FO_CACHE_READ;
        rc = fo_cache_begin(&j->cache, FO_LOAD_ONLY, s->cache, &j->options.look,
                            j->edge, j->work, j->bytes);
    } else {
        rc = cold(j);
    }
    if (rc != FO_OK) return finish(j, rc);
    j->result = FO_MORE;
    __atomic_store_n(&j->active, 1u, __ATOMIC_RELEASE);
    return j->resolution;
}

void fo_develop_cancel(FoJob *j)
{
    if (j) fo_cancel(&j->cancel);
}

static FoResult apply_color(FoJob *j)
{
    FoResult rc = fo_lut_plan(&j->pass, j->frame, j->work, j->edge, j->bytes);
    if (rc != FO_OK) return finish(j, rc);
    /* The density coupling is folded into every node. Apply it once here,
     * not again in the spatial passes. This stage is also required on hits. */
    j->phase = FO_DYE_CROSSTALK;
    j->percent = 25;
    return FO_MORE;
}

static int strips(FoJob *j, unsigned low, unsigned high)
{
    FoPass *p = &j->pass;
    unsigned n = fo_min(j->lanes, p->count - p->first);
    fo_dispatch(j->services->strips, n, fo_strip_worker, p);
    p->first += n;
    j->percent = low + (high-low) * p->first / p->count;
    return p->first == p->count;
}

FoResult fo_develop_step(FoJob *j)
{
    if (!j || !__atomic_load_n(&j->active, __ATOMIC_ACQUIRE)) return FO_INVALID;
    const FoServices *s = j->services;
    if (fo_cancelled(&j->cancel) || (s->stop_fn && s->stop_fn(s->ctx)))
        return finish(j, FO_CANCELLED);
    FoResult rc;
    switch (j->phase) {
    case FO_CACHE_READ:
        rc = fo_cache_step(&j->cache);
        if (rc == FO_OK) {
            j->cache_hit = 1;
            return apply_color(j);
        }
        if (rc == FO_BAD_CACHE || rc == FO_MISS) {
            rc = cold(j);
            if (rc != FO_OK) return finish(j, rc);
            j->percent = 4;
        } else if (rc != FO_MORE) {
            return finish(j, rc);
        } else j->percent = j->cache.progress * 4 / 100;
        break;
    case FO_SPECTRAL_BAKE: {
        rc = fo_baker_step(&j->cache.baker);
        if (rc < 0) return finish(j, rc);
        j->baked_nodes = j->cache.baker.index;
        unsigned start = s->cache && j->edge != 17 ? 4 : 0;
        j->percent = start + (25-start) * j->baked_nodes / FO_NODE_COUNT(j->edge);
        if (rc == FO_OK) return apply_color(j);
        break;
    }
    case FO_DYE_CROSSTALK:
        j->applied = 1;
        if (strips(j, 25, 55)) {
            rc = fo_lab_halo_init(&j->halo, j->frame, j->options.lab,
                              j->lanes, j->work, j->bytes);
            if (rc != FO_OK) return finish(j, rc);
            j->phase = FO_HALATION;
        }
        break;
    case FO_HALATION:
        rc = fo_lab_halo_step(&j->halo, s->strips);
        if (rc < 0) return finish(j, rc);
        j->percent = 55 + j->halo.progress / 4;
        if (rc == FO_OK) {
            rc = fo_grain_plan(&j->pass, j->frame, j->options.look.pack,
                               j->options.look.preset, j->options.grain);
            if (rc != FO_OK) return finish(j, rc);
            j->phase = FO_GRAIN;
        }
        break;
    case FO_GRAIN:
        if (!j->options.grain.strength || strips(j, 80, 99))
            return finish(j, fo_cancelled(&j->cancel) ? FO_CANCELLED : FO_OK);
        break;
    default: return finish(j, FO_INVALID);
    }
    return FO_MORE;
}
