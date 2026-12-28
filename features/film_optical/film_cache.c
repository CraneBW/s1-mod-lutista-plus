/* Strict, byte-serialized S1L3 / S1L6. This component never enumerates
 * files, chooses a drive, or calls a filesystem directly. */
#include "film_internal.h"

enum {
    READ_OPEN = 1, READ_HEADER, READ_NODES, BAKE, WRITE_OPEN, WRITE_HEADER,
    WRITE_NODES, STAGED_CRC
};

uint32_t fo_crc_update(uint32_t state, const uint8_t *p, size_t n)
{
    static const uint32_t nibble[16] = {
        0, 0x1db71064, 0x3b6e20c8, 0x26d930ac, 0x76dc4190, 0x6b6b51f4,
        0x4db26158, 0x5005713c, 0xedb88320, 0xf00f9344, 0xd6d6a3e8,
        0xcb61b38c, 0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c
    };
    /* Four bytes per loop reduce branch overhead when reading a 65³ grid. */
#if defined(__arm__) && defined(__GNUC__) && __GNUC__ >= 8
#pragma GCC unroll 4
#endif
    while (n--) {
        state ^= *p++;
        state = (state >> 4) ^ nibble[state & 15];
        state = (state >> 4) ^ nibble[state & 15];
    }
    return state;
}

uint32_t fo_crc32(const void *data, size_t bytes)
{
    return ~fo_crc_update(UINT32_MAX, (const uint8_t *)data, bytes);
}

static void put(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static uint32_t get(const uint8_t *p)
{
    /* Only called at four-byte offsets in the validated FO_LINE buffer. */
#if defined(__GNUC__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint32_t value;
    __builtin_memcpy(&value, __builtin_assume_aligned(p, 4), 4);
    return value;
#else
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
#endif
}

/* The filename is only an index. Never accept it in place of full metadata. */
static uint32_t header(uint8_t *h, const FoLook *l, unsigned n, uint32_t payload_crc)
{
    unsigned major = n == 33 ? 3 : 6;
    fo_zero(h, FO_HEADER_BYTES);
    h[0] = 'S'; h[1] = '1'; h[2] = 'L'; h[3] = (uint8_t)('0' + major);
    h[4] = (uint8_t)major;
    h[6] = FO_HEADER_BYTES;
    put(h + 8, FO_HEADER_BYTES + FO_LUT_BYTES(n));
    put(h + 12, FO_LUT_BYTES(n));
    put(h + 16, FO_NODE_COUNT(n));
    h[20] = (uint8_t)n;
    h[21] = 4;
    h[22] = n == 65 ? 2 : 1; /* 2 adds fractional Y:2, Cb:3, Cr:3 */
    put(h + 24, FO_MODEL_REV);
    h[28] = (uint8_t)l->preset;
    h[29] = (uint8_t)l->strength;
    h[30] = (uint8_t)l->ev10;
    h[31] = (uint8_t)l->contrast;
    h[32] = (uint8_t)l->saturation;
    h[33] = (uint8_t)l->warmth;
    h[34] = (uint8_t)l->tint;
    h[35] = (uint8_t)l->roll;
    h[36] = (uint8_t)l->lift;
    h[37] = (uint8_t)l->spectral;
    h[38] = (uint8_t)l->dir;
    put(h + 40, l->kelvin);
    put(h + 44, l->shutter_us);
    put(h + 48, fo_film(l)->color_crc);
    uint32_t key = fo_crc32(h, 52);
    put(h + 52, key);
    put(h + 56, payload_crc);
    put(h + 60, fo_crc32(h, 60));
    return key;
}

static FoResult cache_index(char path[FO_PATH_BYTES], const FoLook *l, unsigned n,
                            FoGridIdentity *identity)
{
    if (l && !fo_pack_count(l->pack)) return FO_PACK_MISSING;
    if (!path || !fo_look_valid(l) || !(n == 33 || (n == 65 && l->spectral)))
        return FO_INVALID;
    uint8_t h[FO_HEADER_BYTES];
    uint32_t id = header(h, l, n, 0);
    if (identity) for (unsigned i = 0; i < sizeof *identity; ++i)
        ((uint8_t *)identity)[i] = h[28+i];
    const char *pattern = n == 33 ? "LUT/CACHE33/00000000.L33" : "LUT/CACHE65/00000000.L65";
    for (unsigned i = 0; i <= 24; ++i) path[i] = pattern[i];
    for (unsigned i = 0; i < 8; ++i, id >>= 4)
        path[19-i] = "0123456789ABCDEF"[id & 15];
    return FO_OK;
}

FoResult fo_cache_path(char path[FO_PATH_BYTES], const FoLook *l, unsigned n)
{
    return cache_index(path, l, n, 0);
}

static FoResult prepare(FoCache *t, const FoLook *look, unsigned n,
                        uint32_t *nodes, size_t capacity)
{
    if (cache_index(t->path, look, n, &t->identity) != FO_OK ||
        capacity < FO_LUT_BYTES(n) || ((uintptr_t)nodes & 3) ||
        (uintptr_t)nodes > UINTPTR_MAX - FO_LUT_BYTES(n))
        return FO_INVALID;
    /* A hit does not even need to prepare exposure or spectral matrices. */
    t->baker.look = *look;
    t->baker.edge = n;
    t->baker.nodes = nodes;
    t->baker.index = 0;
    t->stage = READ_OPEN;
    t->verify = 0;
    t->offset = 0;
    t->result = FO_MORE;
    return FO_OK;
}

FoResult fo_cache_begin(FoCache *t, FoCacheMode mode, const FoCacheIO *io,
                        const FoLook *l, unsigned n, uint32_t *inactive, size_t capacity)
{
    if (l && !fo_pack_count(l->pack)) return FO_PACK_MISSING;
    if (!t || !io || !fo_look_valid(l) || !inactive || !fo_edge(n) ||
        !io->block || ((uintptr_t)io->block & (FO_LINE-1)) || io->block_bytes < FO_IO_BYTES ||
        (uintptr_t)io->block > UINTPTR_MAX - FO_IO_BYTES ||
        !io->open || !io->read || !io->close || (mode != FO_LOAD_ONLY && mode != FO_ENSURE_RAM && !io->write) ||
        (mode < FO_LOAD_ONLY || mode > FO_PERSIST_NEW) ||
        fo_overlap(io, sizeof *io, inactive, FO_LUT_BYTES(n)) ||
        fo_overlap(l->pack->image, FO_PACK_BYTES(l->pack->count), inactive, FO_LUT_BYTES(n)) ||
        fo_overlap(l->pack->image, FO_PACK_BYTES(l->pack->count), io->block, FO_IO_BYTES) ||
        fo_overlap(io, sizeof *io, t, sizeof *t) ||
        fo_overlap(io, sizeof *io, io->block, FO_IO_BYTES) ||
        fo_overlap(io->block, FO_IO_BYTES, inactive, FO_LUT_BYTES(n)) ||
        fo_overlap(t, sizeof *t, inactive, FO_LUT_BYTES(n)) ||
        fo_overlap(t, sizeof *t, io->block, FO_IO_BYTES)) return FO_INVALID;
    if (t->stage) return FO_BUSY;
    FoLook recipe = *l;
    if (mode == FO_RESCAN_ALL) fo_look_default(&recipe, l->pack, 0, l->spectral);
    fo_zero(t, sizeof *t);
    t->io = io;
    t->mode = mode;
    t->result = FO_INVALID;
    FoResult rc = prepare(t, &recipe, n, inactive, capacity);
    if (rc == FO_OK && mode == FO_PERSIST_NEW) {
        t->stage = STAGED_CRC;
        t->crc = UINT32_MAX;
    }
    return rc;
}

void fo_cache_cancel(FoCache *t)
{
    if (t) fo_cancel(&t->cancel);
}

static FoResult close_file(FoCache *t)
{
    if (!t->opened) return FO_OK;
    t->opened = 0;
    return t->io->close(t->io->ctx) == 0 ? FO_OK : FO_IO_ERROR;
}

static FoResult miss(FoCache *t, FoResult cause)
{
    if (close_file(t) != FO_OK) return FO_IO_ERROR;
    if (t->verify) return FO_BAD_CACHE;
    if (t->mode == FO_LOAD_ONLY) return cause;
    FoBaker *b = &t->baker;
    if (fo_baker_init(b, &b->look, b->edge, b->nodes, FO_LUT_BYTES(b->edge)) != FO_OK)
        return FO_INVALID;
    if (t->mode == FO_ENSURE_NEW && cause != FO_MISS) t->mode = FO_ENSURE_RAM;
    t->stage = BAKE;
    t->crc = UINT32_MAX;
    t->offset = 0;
    return FO_MORE;
}

static FoResult complete_file(FoCache *t)
{
    if (close_file(t) != FO_OK) return FO_IO_ERROR;
    if (t->verify) ++t->built;
    else ++t->hits;
    unsigned done = t->built + t->hits;
    if (t->mode != FO_RESCAN_ALL || done == t->baker.look.pack->count) return FO_OK;
    FoLook recipe;
    fo_look_default(&recipe, t->baker.look.pack, done, t->baker.look.spectral);
    unsigned n = t->baker.edge;
    return prepare(t, &recipe, n, t->baker.nodes, FO_LUT_BYTES(n)) == FO_OK ?
           FO_MORE : FO_INVALID;
}

static void serialize(uint8_t *buf, const uint32_t *nodes, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; i += 4) {
#if defined(__GNUC__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        uint32_t value = nodes[i >> 2];
        __builtin_memcpy(__builtin_assume_aligned(buf + i, 4), &value, 4);
#else
        put(buf + i, nodes[i >> 2]);
#endif
    }
}

static FoResult tick(FoCache *t)
{
    const FoCacheIO *io = t->io;
    uint8_t *buf = io->block;
    FoBaker *b = &t->baker;
    unsigned bytes = FO_LUT_BYTES(b->edge);
    unsigned n = fo_min(FO_IO_BYTES, bytes - t->offset);
    if (fo_cancelled(&t->cancel) || (io->stop_fn && io->stop_fn(io->ctx)))
        return FO_CANCELLED;
    switch (t->stage) {
    case READ_OPEN:
    case WRITE_OPEN: {
        uint64_t length = 0;
        int writing = t->stage == WRITE_OPEN;
        FoResult rc = io->open(io->ctx, t->path, writing, &length);
        if (rc == FO_MISS && !writing) {
            t->was_missing = 1;
            return miss(t, FO_MISS);
        }
        if (writing && (t->mode == FO_ENSURE_NEW || t->mode == FO_PERSIST_NEW) && rc == FO_BYPASS)
            return FO_OK;
        if (rc != FO_OK) return FO_IO_ERROR;
        t->opened = 1;
        t->offset = 0;
        if (!writing && length != FO_HEADER_BYTES + bytes) return miss(t, FO_BAD_CACHE);
        t->stage = writing ? WRITE_HEADER : READ_HEADER;
        return FO_MORE;
    }
    case READ_HEADER: {
        uint8_t expected[FO_HEADER_BYTES];
        if (io->read(io->ctx, buf, FO_HEADER_BYTES) != FO_HEADER_BYTES) return FO_IO_ERROR;
        t->expected = get(buf + 56);
        header(expected, &b->look, b->edge, t->expected);
        for (unsigned i = 0; i < FO_HEADER_BYTES; ++i)
            if (buf[i] != expected[i]) return miss(t, FO_BAD_CACHE);
        t->crc = UINT32_MAX;
        t->stage = READ_NODES;
        return FO_MORE;
    }
    case READ_NODES:
        if (io->read(io->ctx, buf, n) != (int)n) return FO_IO_ERROR;
        t->crc = fo_crc_update(t->crc, buf, n);
        for (unsigned i = 0; i < n; i += 4) {
            uint32_t v = get(buf + i);
            unsigned k = (t->offset + i) >> 2;
            unsigned sub = v >> 24;
            if ((sub && (b->edge != 65 ||
                ((v&255) == 255 && (sub&3)) ||
                (((v>>8)&255) == 255 && (sub&28)) ||
                (((v>>16)&255) == 255 && (sub&224)))) ||
                (t->verify && v != b->nodes[k])) return miss(t, FO_BAD_CACHE);
            if (!t->verify) b->nodes[k] = v;
        }
        t->offset += n;
        if (t->offset < bytes) return FO_MORE;
        if (~t->crc != t->expected) return miss(t, FO_BAD_CACHE);
        return complete_file(t);
    case BAKE: {
        unsigned before = b->index;
        FoResult rc = fo_baker_step(b);
        if (rc < 0) return rc;
        unsigned chunk = b->index - before;
        t->baked_nodes += chunk;
        serialize(buf, b->nodes + before, chunk * 4);
        t->crc = fo_crc_update(t->crc, buf, chunk * 4);
        if (rc == FO_OK) {
            if (t->mode == FO_ENSURE_RAM) return FO_OK;
            t->stage = WRITE_OPEN;
        }
        return FO_MORE;
    }
    case STAGED_CRC:
        serialize(buf, b->nodes + (t->offset >> 2), n);
        t->crc = fo_crc_update(t->crc, buf, n);
        t->offset += n;
        if (t->offset == bytes) {
            t->offset = 0;
            t->stage = WRITE_OPEN;
        }
        return FO_MORE;
    case WRITE_HEADER:
        header(buf, &b->look, b->edge, ~t->crc);
        if (io->write(io->ctx, buf, FO_HEADER_BYTES) != FO_HEADER_BYTES) return FO_IO_ERROR;
        t->stage = WRITE_NODES;
        return FO_MORE;
    case WRITE_NODES:
        serialize(buf, b->nodes + (t->offset >> 2), n);
        if (io->write(io->ctx, buf, n) != (int)n) return FO_IO_ERROR;
        t->offset += n;
        if (t->offset == bytes) {
            if (close_file(t) != FO_OK) return FO_IO_ERROR;
            t->stage = READ_OPEN;
            t->verify = 1;
            t->offset = 0;
        }
        return FO_MORE;
    default: return FO_INVALID;
    }
}

FoResult fo_cache_step(FoCache *t)
{
    if (!t) return FO_INVALID;
    if (!t->stage) return t->io ? t->result : FO_INVALID;
    FoResult rc = tick(t);
    if (rc != FO_MORE) {
        if (close_file(t) != FO_OK) rc = FO_IO_ERROR;
        t->stage = 0;
        if (rc == FO_OK) t->progress = 100;
    } else {
        unsigned bytes = FO_LUT_BYTES(t->baker.edge);
        unsigned pct = t->offset * 100 / bytes;
        if (t->mode != FO_LOAD_ONLY) {
            if (t->verify) pct = 80 + pct / 5;
            else if (t->stage == BAKE) pct = 20 + t->baker.index * 160 / bytes;
            else if (t->stage == STAGED_CRC) pct = 20 + pct * 2 / 5;
            else if (t->stage >= WRITE_OPEN) pct = 60 + pct / 5;
            else pct /= 5;
        }
        unsigned total = t->mode == FO_RESCAN_ALL ? t->baker.look.pack->count : 1;
        t->progress = ((t->hits + t->built) * 100 + pct) / total;
    }
    t->result = rc;
    return rc;
}

/* PB3 staging for an explicit scan/custom build. No fallback to another
 * cache format: skipping the requested directory is better than guessing. */
FoResult fo_warm_begin(FoWarm *w, FoCacheTrigger event, const FoServices *s,
                       const FoLook *look, unsigned edge)
{
    if ((unsigned)event > FO_BUILD_CUSTOM) return FO_INVALID;
    if (event != FO_RESCAN_LUTS && event != FO_BUILD_CUSTOM) return FO_BYPASS;
    if (look && !fo_pack_count(look->pack)) return FO_PACK_MISSING;
    if (!w || !s || !s->cache || !s->stats_fn || !s->alloc_fn || !s->free_fn ||
        !fo_look_valid(look) || (edge != 33 && !(edge == 65 && look->spectral)))
        return FO_INVALID;
    if (w->work) return FO_BUSY;
    if (s->stop_fn && s->stop_fn(s->ctx)) return FO_CANCELLED;
    unsigned bytes = fo_align(FO_LUT_BYTES(edge));
    FoHeadroom mem = s->stats_fn(s->ctx);
    if (mem.free_bytes < bytes || mem.free_bytes - bytes < s->reserve ||
        mem.largest_free < bytes) return FO_NOMEM;
    void *work = s->alloc_fn(s->ctx, bytes, FO_LINE);
    if (!work) return FO_NOMEM;
    FoCacheMode mode = event == FO_RESCAN_LUTS ? FO_RESCAN_ALL : FO_ENSURE_ONE;
    FoResult rc = FO_INVALID;
    if (!((uintptr_t)work & (FO_LINE-1)) && !fo_overlap(w, sizeof *w, work, bytes))
        rc = fo_cache_begin(&w->task, mode, s->cache, look, edge, work, bytes);
    if (rc != FO_OK) s->free_fn(s->ctx, work);
    else {
        w->services = s;
        w->work = work;
    }
    return rc;
}

FoResult fo_warm_step(FoWarm *w)
{
    if (!w || !w->work) return FO_INVALID;
    const FoServices *s = w->services;
    if (s->stop_fn && s->stop_fn(s->ctx)) fo_cache_cancel(&w->task);
    FoResult rc = fo_cache_step(&w->task);
    if (rc != FO_MORE) {
        s->free_fn(s->ctx, w->work);
        w->work = NULL;
        w->task.baker.nodes = NULL;
    }
    return rc;
}

void fo_warm_cancel(FoWarm *w)
{
    if (w) fo_cache_cancel(&w->task);
}
