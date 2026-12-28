#include "fixture.h"
#ifdef FO_QEMU
extern void test_write(const char *, unsigned);
extern __attribute__((noreturn)) void test_exit(int);
void *memcpy(void *dst, const void *src, size_t n)
{
    copy(dst, src, n);
    return dst;
}
void *memset(void *dst, int c, size_t n)
{
    fill(dst, c, n);
    return dst;
}
#else
#include <stdio.h>
#include <stdlib.h>
#endif

const FoPack *test_pack(void)
{
    static FoPack active;
    if (!active.image) REQUIRE(fo_pack_mount(&active, test_image, sizeof test_image) == FO_OK);
    return &active;
}

Heap heap;
Card card;
uint8_t file_data[FO_STOCKS][LUT_FILE(65)];
uint32_t nodes[FO_NODE_COUNT(65)] ALIGNED;
static uint8_t workspace[MAX_WORK+128] ALIGNED;
static uint8_t block[FO_IO_BYTES] ALIGNED;

void print(const char *s)
{
#ifdef FO_QEMU
    unsigned n = 0;
    while (s[n]) ++n;
    test_write(s, n);
#else
    fputs(s, stdout);
#endif
}

void number(uint32_t x)
{
    char buf[12], *end = buf + sizeof buf;
    *--end = 0;
    do { *--end = (char)('0' + x%10); x /= 10; } while (x);
    print(end);
}

void test_fail(const char *file, int line, const char *expression)
{
    print("FAIL "); print(file); print(":"); number((uint32_t)line);
    print(" "); print(expression); print("\n");
#ifdef FO_QEMU
    test_exit(1);
#else
    exit(1);
#endif
}

void signature(const char *name, uint32_t x)
{
    char buf[9];
    for (int i = 7; i >= 0; --i, x >>= 4) buf[i] = "0123456789abcdef"[x&15];
    buf[8] = 0;
    print(name); print(" "); print(buf); print("\n");
}

void copy(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
}

void fill(void *dst, int value, size_t n)
{
    uint8_t *d = dst;
    for (size_t i = 0; i < n; ++i) d[i] = (uint8_t)value;
}

int same(const void *a, const void *b, size_t n)
{
    const uint8_t *p = a, *q = b;
    while (n--) if (*p++ != *q++) return 0;
    return 1;
}

int equal(const char *a, const char *b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

uint32_t fast_hash(const void *data, size_t n)
{
    const uint8_t *p = data;
    uint32_t x = 2166136261u;
    while (n--) x = (x ^ *p++) * 16777619u;
    return x;
}

uint32_t frame_hash(const FoFrame *f)
{
    return fast_hash(f->y.data, f->y.bytes) ^ fast_hash(f->uv.data, f->uv.bytes);
}

FoFrame frame(uint8_t *y, uint8_t *uv, unsigned w, unsigned h, unsigned pitch, FoFormat fmt)
{
    FoFrame f = {
        {y, pitch, pitch*h, 0}, {uv, pitch, pitch*(fmt == FO_NV16 ? h : h/2), 0},
        w, h, 0, 1, fmt, NULL, NULL
    };
    REQUIRE(fo_frame_valid(&f));
    return f;
}

void pattern(const FoFrame *f)
{
    uint32_t state = 7;
    for (unsigned i = 0; i < f->y.bytes; ++i) {
        state = state * 1664525u + 1013904223u;
        f->y.data[i] = (uint8_t)(state >> 24);
    }
    for (unsigned i = 0; i < f->uv.bytes; ++i) {
        state = state * 1664525u + 1013904223u;
        f->uv.data[i] = (uint8_t)(state >> 24);
    }
}

void reverse_strips(uint32_t count, FoWorker fn, void *arg)
{
    while (count) {
        --count;
        fn(arg, count, count+1, count%3);
    }
}

void reset_heap(uint32_t budget, uint32_t largest)
{
    REQUIRE(!heap.in_use);
    fill(&heap, 0, sizeof heap);
    heap.budget = budget;
    heap.biggest = largest;
}

static FoHeadroom stats(void *ctx)
{
    Heap *h = ctx;
    return (FoHeadroom){h->budget, h->biggest};
}

static void *allocate(void *ctx, uint32_t bytes, uint32_t align)
{
    Heap *h = ctx;
    REQUIRE(align == 64 && !(bytes&63) && bytes <= MAX_WORK && !h->in_use);
    REQUIRE(bytes <= h->budget && bytes <= h->biggest);
    ++h->requests;
    h->last_request = bytes;
    if (h->fail_once) { h->fail_once = 0; return NULL; }
    h->in_use = 1;
    fill(workspace, 93, 64);
    fill(workspace + bytes + 64, 93, 64);
    fill(workspace + 64, 0, bytes);
    return workspace + 64 + h->misalign;
}

static void release(void *ctx, void *ptr)
{
    Heap *h = ctx;
    REQUIRE(h->in_use && ptr == workspace + 64 + h->misalign);
    for (unsigned i = 0; i < 64; ++i) {
        REQUIRE(workspace[i] == 93);
        REQUIRE(workspace[h->last_request + 64 + i] == 93);
    }
    h->in_use = 0;
    ++h->frees;
}

static int stop(void *ctx)
{
    Heap *h = ctx;
    return ++h->polls == h->stop_at;
}

FoServices services = {&heap, stats, allocate, release, 0, stop, reverse_strips, NULL};

void reset_card(void)
{
    REQUIRE(!card.opened);
    fill(&card, 0, sizeof card);
}

static FoResult card_open(void *ctx, const char *path, int write, uint64_t *length)
{
    Card *c = ctx;
    REQUIRE(!c->opened);
    if (c->fail_open) return FO_IO_ERROR;
    unsigned i = 0;
    while (i < c->files && !equal(c->path[i], path)) ++i;
    if (i == c->files) {
        if (!write) return FO_MISS;
        REQUIRE(i < FO_STOCKS);
        for (unsigned j = 0; j < FO_PATH_BYTES; ++j) {
            c->path[i][j] = path[j];
            if (!path[j]) break;
        }
        ++c->files;
    }
    c->offset = 0;
    c->opened = 1;
    c->writing = (unsigned)write;
    c->which = i;
    if (write) {
        ++c->write_opens;
        c->length[i] = 0;
    } else {
        ++c->read_opens;
        *length = c->length[i];
    }
    return FO_OK;
}

static int card_close(void *ctx)
{
    Card *c = ctx;
    REQUIRE(c->opened);
    c->opened = 0;
    if (c->writing && c->corrupt_output) file_data[c->which][70] ^= 1;
    ++c->closes;
    return c->fail_close ? -1 : 0;
}

static int card_read(void *ctx, uint8_t *p, uint32_t n)
{
    Card *c = ctx;
    REQUIRE(c->opened && !c->writing && n <= FO_IO_BYTES && c->offset+n <= c->length[c->which]);
    copy(p, file_data[c->which] + c->offset, n);
    c->offset += n;
    ++c->reads;
    return (int)n - c->short_read;
}

static int card_write(void *ctx, const uint8_t *p, uint32_t n)
{
    Card *c = ctx;
    REQUIRE(c->opened && c->writing && n <= FO_IO_BYTES && c->offset+n <= LUT_FILE(65));
    copy(file_data[c->which] + c->offset, p, n);
    c->offset += n;
    c->length[c->which] = c->offset;
    ++c->writes;
    return (int)n - c->short_write;
}

static int card_stop(void *ctx)
{
    Card *c = ctx;
    return ++c->polls == c->stop_at;
}

FoCacheIO storage = {&card, block, sizeof block, card_open, card_read, card_write,
                     card_close, card_stop};

void bake(FoBaker *b, const FoLook *l, unsigned edge)
{
    REQUIRE(fo_baker_init(b, l, edge, nodes, sizeof nodes) == FO_OK);
    FoResult rc;
    do {
        unsigned was = b->index;
        rc = fo_baker_step(b);
        REQUIRE(b->index > was && b->index - was <= FO_BAKE_CHUNK);
    } while (rc == FO_MORE);
    REQUIRE(rc == FO_OK && b->index == FO_NODE_COUNT(edge));
}

FoResult cache_run(FoCache *c)
{
    FoResult rc;
    unsigned steps = 0;
    do {
        unsigned pct = c->progress, baked = c->baked_nodes;
        unsigned calls = card.read_opens + card.write_opens + card.reads + card.writes;
        rc = fo_cache_step(c);
        REQUIRE(c->progress >= pct && c->progress <= 100);
        REQUIRE(c->baked_nodes - baked <= FO_BAKE_CHUNK);
        REQUIRE(card.read_opens + card.write_opens + card.reads + card.writes - calls <= 1);
        REQUIRE(++steps < 20000);
    } while (rc == FO_MORE);
    REQUIRE(!card.opened);
    if (rc == FO_OK) REQUIRE(c->progress == 100);
    return rc;
}

FoResult develop_run(FoJob *j)
{
    FoResult rc;
    unsigned steps = 0;
    do {
        unsigned pct = j->percent, baked = j->baked_nodes;
        FoPhase phase = j->phase;
        rc = fo_develop_step(j);
        REQUIRE(j->percent >= pct && j->percent <= 100 && j->phase >= phase);
        REQUIRE(j->baked_nodes - baked <= FO_BAKE_CHUNK);
        REQUIRE(++steps < 20000);
    } while (rc == FO_MORE);
    REQUIRE(!j->active && !j->work && !heap.in_use && !card.opened);
    if (rc == FO_OK) REQUIRE(j->phase == FO_ENCODE_DONE && j->percent == 100);
    return rc;
}
