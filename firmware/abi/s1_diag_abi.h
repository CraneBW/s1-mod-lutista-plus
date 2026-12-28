#ifndef S1_DIAG_ABI_H
#define S1_DIAG_ABI_H
/* Passive v1 observations. Borrowed views are valid only inside the current
 * synchronous process callback. No control, file or peripheral operations. */
#include <stdint.h>
struct S1PhotoPass;
enum { S1_DIAG_V1 = 1, S1_DIAG_LANES = 12, S1_DIAG_WORDS = 10 };
enum { S1_DIAG_LUT = 1, S1_DIAG_FILM };
typedef struct {
    int64_t delta;
    uint32_t strips, cpu_mask, bad, reserved[11];
} S1DiagPart;
_Static_assert(sizeof(S1DiagPart) == 64, "private worker line");
typedef struct {
    S1DiagPart *parts;
    uint8_t count, engine, grain, coarse;
    uint8_t cache_hit, have_delta, have_strips, mode;
    uint8_t source1, source2, strength; /* 0xff = not observed */
} S1DiagPhoto;

typedef struct {
    uint16_t version, bytes;
    uint32_t epoch; /* CORE release-publishes. Zero means no collection. */
    void (*emit)(uint32_t epoch, uint32_t tag, const uint32_t *words);
    S1DiagPhoto *(*photo)(uint32_t epoch, const struct S1PhotoPass *pass);
} S1DiagV1;

static inline uint32_t s1_diag_epoch(const S1DiagV1 *d)
{
    return d ? __atomic_load_n(&d->epoch, __ATOMIC_RELAXED) : 0;
}
static inline S1DiagPhoto *s1_diag_photo(const S1DiagV1 *d, const struct S1PhotoPass *p)
{
    uint32_t epoch = s1_diag_epoch(d);
    return epoch ? d->photo(epoch, p) : 0;
}
#define S1_DIAG_TAG(kind, rr, valid) ((uint32_t)(kind) | ((uint32_t)(rr) << 8) | ((uint32_t)(valid) << 16))
/* Keep the operands unevaluated when OFF. emit copies, never retains. */
#define S1_OBSERVE(d, kind, rr, valid, ...)                                                                  \
    do {                                                                                                     \
        uint32_t epoch_ = s1_diag_epoch(d);                                                                  \
        if (epoch_) (d)->emit(epoch_, S1_DIAG_TAG(kind, rr, valid), (const uint32_t[]){__VA_ARGS__});        \
    } while (0)
#endif
