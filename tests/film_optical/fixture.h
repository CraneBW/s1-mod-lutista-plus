#ifndef FILM_TEST_FIXTURE_H
#define FILM_TEST_FIXTURE_H

#include "film_optical.h"
#include "cli/film_reference.h"
#include "film_develop_ui.h"

#define ALIGNED __attribute__((aligned(64)))
#define ARRAY_LEN(x) (sizeof(x) / sizeof((x)[0]))
#define REQUIRE(cond) do { if (!(cond)) test_fail(__FILE__, __LINE__, #cond); } while (0)
#define ROUND64(n) (((n)+63u)&~63u)
#define LUT_FILE(edge) (FO_HEADER_BYTES + FO_LUT_BYTES(edge))
#define MAX_WORK ROUND64(FO_LUT_BYTES(65))

typedef struct {
    uint32_t budget, biggest, requests, last_request, frees, polls, stop_at;
    int in_use, misalign, fail_once;
} Heap;

typedef struct {
    unsigned files, opened, writing, which, offset, length[FO_STOCKS];
    unsigned reads, writes, read_opens, write_opens, closes, polls, stop_at;
    int corrupt_output, short_read, short_write, fail_close, fail_open;
    char path[FO_STOCKS][FO_PATH_BYTES];
} Card;

extern const uint8_t test_image[FO_PACK_BYTES(FO_STOCKS)];
const FoPack *test_pack(void);
extern Heap heap;
extern Card card;
extern FoCacheIO storage;
extern FoServices services;
extern uint8_t file_data[FO_STOCKS][LUT_FILE(65)];
extern uint32_t nodes[FO_NODE_COUNT(65)];

__attribute__((noreturn)) void test_fail(const char *file, int line, const char *expression);
void print(const char *s);
void number(uint32_t x);
void signature(const char *name, uint32_t hash);
void fill(void *dst, int value, size_t n);
void copy(void *dst, const void *src, size_t n);
int same(const void *a, const void *b, size_t n);
int equal(const char *a, const char *b);
uint32_t fast_hash(const void *data, size_t n);
uint32_t frame_hash(const FoFrame *f);
FoFrame frame(uint8_t *y, uint8_t *uv, unsigned w, unsigned h, unsigned pitch, FoFormat fmt);
void pattern(const FoFrame *f);
void reverse_strips(uint32_t count, FoWorker worker, void *job);
void reset_heap(uint32_t budget, uint32_t largest);
void reset_card(void);
void bake(FoBaker *b, const FoLook *l, unsigned edge);
FoResult cache_run(FoCache *c);
FoResult develop_run(FoJob *j);
#endif
