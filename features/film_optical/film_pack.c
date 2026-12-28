/* Wave F2: no compiled stock catalog. Mount an immutable LE image only
 * after validation. A failed load never changes the currently active pack. */
#include "film_internal.h"

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "Wave F2 direct views require a little-endian target"
#endif

/* C99 layout checks for both the offline producer and ARM consumer. */
typedef char header_layout[(sizeof(FoPackHeader) == 64 &&
    offsetof(FoPackHeader, header_crc) == 60 && sizeof(FoCommon) == 3520 &&
    offsetof(FoPackImage, films) == 3584) ? 1 : -1];
typedef char film_layout[(sizeof(FoFilm) == 1920 && sizeof(FoProfile) == 76 &&
    offsetof(FoFilm, color_crc) == 96 && offsetof(FoFilm, profile) == 220 &&
    offsetof(FoFilm, envelope) == 1808) ? 1 : -1];

unsigned fo_pack_count(const FoPack *p)
{
    return p && p->image && p->count <= FO_PACK_MAX ? p->count : 0;
}

const FoFilm *fo_pack_film(const FoPack *p, unsigned i)
{
    return i < fo_pack_count(p) ? p->image->films+i : NULL;
}

const char *fo_stock_name(const FoPack *p, unsigned i)
{
    const FoFilm *f = fo_pack_film(p, i);
    return f ? f->name : NULL;
}

const char *fo_pack_message(FoResult result)
{
    switch (result) {
    case FO_PACK_MISSING: return "请放入胶片预设包 · LUT/FILM/";
    case FO_PACK_INVALID: return "胶片预设包校验失败，请重新复制";
    case FO_PACK_VERSION: return "胶片预设包版本不兼容";
    default: return NULL;
    }
}

/* Bind a cache to color data, not display names, references or grain.
 * Runtime controls are serialized separately in the LUT header. */
uint32_t fo_pack_color_crc(const FoCommon *common, const FoFilm *f)
{
    const uint8_t *b = (const uint8_t *)f;
    uint32_t crc = fo_crc_update(UINT32_MAX, (const uint8_t *)common, offsetof(FoCommon, encode));
    crc = fo_crc_update(crc, b+100, 8); /* stable id and mono flag */
    crc = fo_crc_update(crc, b+136, offsetof(FoFilm, profile.grain)-136);
    size_t next = offsetof(FoFilm, profile.kelvin);
    return ~fo_crc_update(crc, b+next, offsetof(FoFilm, envelope)-next);
}

static int zeros(const void *v, unsigned bytes)
{
    const uint8_t *p = v;
    while (bytes--) if (*p++) return 0;
    return 1;
}

static int valid_name(const char *name)
{
    const uint8_t *s = (const uint8_t *)name;
    unsigned i = 0;
    while (i < FO_NAME_BYTES && s[i]) {
        unsigned c = s[i++];
        if (c < 32 || c == '|' || c == 127) return 0;
        if (c < 128) continue;
        if (c < 194 || c > 244) return 0;
        unsigned n = c < 224 ? 1 : c < 240 ? 2 : 3;
        if (i+n >= FO_NAME_BYTES || (c == 224 && s[i] < 160) ||
            (c == 237 && s[i] >= 160) || (c == 240 && s[i] < 144) ||
            (c == 244 && s[i] >= 144)) return 0;
        while (n--) if ((s[i++] & 192) != 128) return 0;
    }
    return i && i < FO_NAME_BYTES && zeros(s+i, FO_NAME_BYTES-i);
}

static int monotone(const uint16_t *v, unsigned n, unsigned limit)
{
    if (v[0] || v[n-1] != limit) return 0;
    for (unsigned i = 1; i < n; ++i) if (v[i] < v[i-1]) return 0;
    return 1;
}

static int common_valid(const FoCommon *c)
{
    if (c->times_ms[0] != 250 || c->times_ms[6] != 240000 ||
        c->temperatures[0] != 2500 || c->temperatures[7] != 10000 ||
        !monotone(c->linear, 256, 32768) || !monotone(c->log2_q12, 257, 4096) ||
        !monotone(c->encode, 513, 65280) || c->gaussian[0] != 16384 ||
        !zeros(c->reserved, sizeof c->reserved)) return 0;
    for (unsigned i = 1; i < 7; ++i) if (c->times_ms[i] <= c->times_ms[i-1]) return 0;
    for (unsigned i = 1; i < 8; ++i) if (c->temperatures[i] <= c->temperatures[i-1]) return 0;
    for (unsigned i = 1; i < 193; ++i) if (c->gaussian[i] > c->gaussian[i-1]) return 0;
    for (unsigned i = 0; i < 4; ++i) if (c->lab[i][3] > 3) return 0;
    if (c->bloom_mix[0]+c->bloom_mix[1]+c->bloom_mix[2] != 8 ||
        c->classic_yuv[1] > 127 || c->classic_yuv[2] > 127) return 0;
    for (unsigned i = 0; i < 3; ++i) {
        if (c->backing_rgb[i][0]+c->backing_rgb[i][1] > 256) return 0;
        if (!c->sigma[i][0] || c->sigma[i][0] > c->sigma[i][1] ||
            c->sigma[i][1] > c->sigma[i][2] || c->sigma[i][2] > 320) return 0;
        for (unsigned j = 0; j < 16; ++j)
            if (c->kernel[i][j] != fo_clip((4 << i) - (int)j, 16)) return 0;
    }
    for (unsigned j = 0; j < 64; ++j) {
        const uint16_t *a = c->cubic[j];
        if (a[0]+a[1]+a[2]+a[3] != 16384) return 0;
    }
    for (unsigned j = 0; j < FO_BANDS; ++j) {
        const uint16_t *a = c->basis[j];
        if (a[0]+a[1]+a[2] != 16384) return 0;
        for (unsigned k = 0; k < 3; ++k) if (c->dyes[k][j] > 16384) return 0;
    }
    return 1;
}

static int response_valid(const FoFilm *f)
{
    const FoProfile *p = &f->profile;
    if (p->kelvin < 2500 || p->kelvin > 10000 || p->grain > 512) return 0;
    for (unsigned i = 0; i < 3; ++i) {
        const FoCurve *c = &p->curve[i];
        if (!(c->toe < c->knee && c->knee < c->shoulder && c->shoulder < c->limit) ||
            c->gamma < 512 || c->gamma > 8192 ||
            p->shadows[i] < -4096 || p->shadows[i] > 4096 ||
            p->highlights[i] < -4096 || p->highlights[i] > 4096 ||
            !monotone(f->dlog[i], 65, 4096) || !monotone(f->print[i], 129, 65280)) return 0;
        int sum = 0, positive = 0;
        for (unsigned j = 0; j < 3; ++j) {
            if (p->sensitivity[i][j] < 0 || p->sensitivity[i][j] > 8192) return 0;
            int a = f->coupling[i][j];
            sum += a;
            if (a > 0) positive += a;
        }
        if (sum || positive > 2048) return 0;
        unsigned area = 0;
        for (unsigned k = 0; k < FO_BANDS; ++k) area += f->sense[i][k];
        if (area != 16384) return 0;
        for (unsigned k = 0; k < 8; ++k) {
            const uint16_t *a = f->folded[k][i];
            if (a[0]+a[1]+a[2] > 65535) return 0;
        }
        if (f->reciprocity[0][i] != 65536) return 0;
        for (unsigned k = 1; k < 7; ++k)
            if (!f->reciprocity[k][i] || f->reciprocity[k][i] > f->reciprocity[k-1][i]) return 0;
    }
    return 1;
}

static int references_valid(const FoPack *view, unsigned i)
{
    const FoFilm *f = view->image->films+i;
    const char *legacy = f->files[FO_REF_S1L1];
    if (!zeros(legacy, 16)) {
        for (unsigned j = 0; j < 8; ++j)
            if (!(legacy[j] >= '0' && legacy[j] <= '9') &&
                !(legacy[j] >= 'A' && legacy[j] <= 'F')) return 0;
        if (legacy[3] != 'F' || legacy[8] != '.' || legacy[9] != 'S' ||
            legacy[10] != '1' || legacy[11] != 'L' || !zeros(legacy+12, 4)) return 0;
    }
    for (unsigned k = FO_REF_S1L3; k <= FO_REF_S1L6; ++k) {
        FoLook l;
        char name[FO_PATH_BYTES];
        if (fo_look_default(&l, view, i, k != FO_REF_S1L3) != FO_OK ||
            fo_cache_path(name, &l, k == FO_REF_S1L6 ? 65 : 33) != FO_OK) return 0;
        for (unsigned j = 0; j < 12; ++j) if (f->files[k][j] != name[12+j]) return 0;
        if (!zeros(f->files[k]+12, 4)) return 0;
    }
    return 1;
}

static int record_valid(const FoPackImage *image, unsigned i)
{
    const FoFilm *f = image->films+i;
    FoPack view = {image, image->header.count, NULL, NULL};
    if (!valid_name(f->name) || (f->flags & ~FO_FILM_MONO) ||
        f->strength > 100 || f->clump > 200 || f->chroma > 200 ||
        f->clump_q8 > 128 || f->shared_quarters > 4 || f->grain_divisor < 8 ||
        f->classic_level > 3 || f->lab_level > 3 || !zeros(f->pad, sizeof f->pad) ||
        !zeros(f->reserved, sizeof f->reserved) ||
        fo_pack_color_crc(&image->common, f) != f->color_crc ||
        !response_valid(f) || !references_valid(&view, i)) return 0;
    for (unsigned j = 0; j < i; ++j) if (image->films[j].id == f->id) return 0;
    return 1;
}

static FoResult check_header(const FoPackImage *image, size_t bytes)
{
    const FoPackHeader *h = &image->header;
    if (h->magic[0] != 'S' || h->magic[1] != '1' || h->magic[2] != 'F' || h->magic[3] != '2' ||
        h->major != FO_PACK_VERSION_V1 || h->minor || h->model_revision != FO_MODEL_REV ||
        h->header_bytes != 64 || h->common_bytes != sizeof(FoCommon) ||
        h->film_bytes != sizeof(FoFilm)) return FO_PACK_VERSION;
    if (h->flags || !h->count || h->count > FO_PACK_MAX || h->file_bytes != bytes ||
        FO_PACK_BYTES(h->count) != bytes || !zeros(h->reserved, sizeof h->reserved) ||
        fo_crc32(h, 60) != h->header_crc) return FO_PACK_INVALID;
    return FO_OK;
}

FoResult fo_pack_mount(FoPack *p, const void *data, size_t bytes)
{
    if (!p) return FO_INVALID;
    if (p->image) return FO_BUSY;
    if (!data || !bytes) return FO_PACK_MISSING;
    if (((uintptr_t)data & 3) || bytes < FO_PACK_BYTES(1) || bytes > FO_PACK_BYTES(FO_PACK_MAX) ||
        (uintptr_t)data > UINTPTR_MAX - bytes || fo_overlap(p, sizeof *p, data, bytes))
        return FO_PACK_INVALID;
    const FoPackImage *image = data;
    FoResult rc = check_header(image, bytes);
    if (rc != FO_OK) return rc;
    if (fo_crc32((const uint8_t *)data+64, bytes-64) != image->header.payload_crc ||
        fo_crc32(&image->common, sizeof image->common) != image->header.common_crc ||
        !common_valid(&image->common)) return FO_PACK_INVALID;
    for (unsigned i = 0; i < image->header.count; ++i)
        if (!record_valid(image, i)) return FO_PACK_INVALID;
    *p = (FoPack){image, image->header.count, NULL, NULL};
    return FO_OK;
}

void fo_pack_close(FoPack *p)
{
    if (!p) return;
    if (p->release && p->image) p->release(p->owner, (void *)p->image);
    fo_zero(p, sizeof *p);
}

FoResult fo_pack_begin(FoPackLoad *t, FoPack *out, const FoServices *s)
{
    if (!t || !out || !s || !s->stats_fn || !s->alloc_fn || !s->free_fn) return FO_INVALID;
    if (t->stage || out->image) return FO_BUSY;
    const FoCacheIO *io = s->cache;
    if (!io) return FO_PACK_MISSING;
    if (!io->open || !io->read || !io->close || !io->block ||
        io->block_bytes < FO_IO_BYTES || ((uintptr_t)io->block & (FO_LINE-1)) ||
        (uintptr_t)io->block > UINTPTR_MAX-FO_IO_BYTES ||
        fo_overlap(io->block, FO_IO_BYTES, io, sizeof *io) ||
        fo_overlap(io->block, FO_IO_BYTES, s, sizeof *s) ||
        fo_overlap(io->block, FO_IO_BYTES, t, sizeof *t) ||
        fo_overlap(io->block, FO_IO_BYTES, out, sizeof *out) ||
        fo_overlap(t, sizeof *t, s, sizeof *s) || fo_overlap(t, sizeof *t, io, sizeof *io) ||
        fo_overlap(t, sizeof *t, out, sizeof *out)) return FO_INVALID;
    fo_zero(t, sizeof *t);
    t->out = out;
    t->services = s;
    t->stage = 1;
    t->crc = UINT32_MAX;
    return FO_OK;
}

void fo_pack_cancel(FoPackLoad *t)
{
    if (t) fo_cancel(&t->cancel);
}

static FoResult load_tick(FoPackLoad *t)
{
    const FoServices *s = t->services;
    const FoCacheIO *io = s->cache;
    if (fo_cancelled(&t->cancel) || (s->stop_fn && s->stop_fn(s->ctx)) ||
        (io->stop_fn && io->stop_fn(io->ctx))) return FO_CANCELLED;
    if (t->stage == 1) {
        uint64_t n = 0;
        FoResult rc = io->open(io->ctx, FO_PACK_PATH, 0, &n);
        if (rc != FO_OK) return rc == FO_MISS ? FO_PACK_MISSING : FO_IO_ERROR;
        t->opened = 1;
        /* Keep the full VFS length until it is in range. Once bounded,
         * the record test needs no 64-bit division runtime in Slot 7. */
        if (n > UINT32_MAX || n < FO_PACK_BYTES(1) || n > FO_PACK_BYTES(FO_PACK_MAX))
            return FO_PACK_INVALID;
        if (((uint32_t)n - FO_PACK_BYTES(0)) % (FO_PACK_BYTES(1)-FO_PACK_BYTES(0)))
            return FO_PACK_INVALID;
        FoHeadroom mem = s->stats_fn(s->ctx);
        t->size = (uint32_t)n; /* all legal package sizes are 64-byte multiples */
        if (mem.free_bytes < t->size || mem.free_bytes-t->size < s->reserve ||
            mem.largest_free < t->size) return FO_NOMEM;
        t->storage = s->alloc_fn(s->ctx, t->size, FO_LINE);
        if (!t->storage) return FO_NOMEM;
        if (((uintptr_t)t->storage & (FO_LINE-1)) ||
            (uintptr_t)t->storage > UINTPTR_MAX - t->size ||
            fo_overlap(io->block, FO_IO_BYTES, t->storage, t->size)) return FO_INVALID;
        t->stage = 2;
        return FO_MORE;
    }
    const FoPackImage *image = t->storage;
    if (t->stage == 2) {
        unsigned n = fo_min(FO_IO_BYTES, t->size-t->offset);
        if (io->read(io->ctx, io->block, n) != (int)n) return FO_IO_ERROR;
        uint8_t *dst = (uint8_t *)t->storage+t->offset;
        for (unsigned i = 0; i < n; ++i) dst[i] = io->block[i];
        unsigned skip = t->offset ? 0 : 64;
        t->crc = fo_crc_update(t->crc, dst+skip, n-skip);
        if (!t->offset) {
            FoResult rc = check_header(image, t->size);
            if (rc != FO_OK) return rc;
        }
        t->offset += n;
        if (t->offset == t->size) {
            t->opened = 0;
            if (io->close(io->ctx)) return FO_IO_ERROR;
            if (~t->crc != image->header.payload_crc ||
                fo_crc32(&image->common, sizeof image->common) != image->header.common_crc ||
                !common_valid(&image->common)) return FO_PACK_INVALID;
            t->stage = 3;
        }
        return FO_MORE;
    }
    if (!record_valid(image, t->index)) return FO_PACK_INVALID;
    if (++t->index < image->header.count) return FO_MORE;
    *t->out = (FoPack){image, t->index, s->ctx, s->free_fn};
    return FO_OK;
}

FoResult fo_pack_step(FoPackLoad *t)
{
    if (!t || !t->stage) return FO_INVALID;
    FoResult rc = load_tick(t);
    if (rc == FO_MORE) return rc;
    const FoServices *s = t->services;
    if (t->opened && s->cache->close(s->cache->ctx)) rc = FO_IO_ERROR;
    if (rc != FO_OK && t->storage) s->free_fn(s->ctx, t->storage);
    t->storage = NULL;
    t->opened = t->stage = 0;
    return rc;
}
