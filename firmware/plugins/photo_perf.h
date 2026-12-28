#ifndef S1_PHOTO_PERF_H
#define S1_PHOTO_PERF_H
#include "phase_a.h"

static inline int group_api(const S1SdkApi *a)
{
    return S1_IMAGE_COVERS(a, photo_fast) && s1_imaging(a)->photo_select &&
           s1_imaging(a)->photo_bind_group && s1_imaging(a)->photo_fast;
}

static inline int edit(const S1SdkApi *a, S1PhotoHandle h, int select)
{
    return select && group_api(a) ? s1_imaging(a)->photo_select(h) : s1_imaging(a)->photo_begin_edit(h);
}

static inline uint32_t now_ms(void)
{
#if defined(S1_HOST_TEST) && !(defined(S1_PHOTO_PERF_TIME_ONLY) && defined(S1_FILM_TEST_MMIO_CLOCK))
    static uint32_t tick = UINT32_MAX - 10; /* deterministic, exercises wrap */
    return tick += 7;
#else
    return *(const volatile uint32_t *)(uintptr_t)S1_VA_RTOS_TICK_MS;
#endif
}

typedef struct {
    uint32_t y, c, width, ms;
    uint16_t rows;
    uint8_t step, nv16;
#ifndef S1_PHOTO_PERF_TIME_ONLY
    int64_t delta;
#endif
} Estimate;

typedef struct {
    Estimate pending[8]; /* same capacity as the core pass tracker */
    unsigned next;
    uint32_t frames, last_ms;
#ifndef S1_PHOTO_PERF_TIME_ONLY
    int32_t avg;
#endif
} Perf;

static __attribute__((noinline)) int complete(Perf *t, const S1PhotoPass *p,
                                              uint32_t ms
#ifndef S1_PHOTO_PERF_TIME_ONLY
                                              , int64_t delta
#endif
                                              )
{
    unsigned rows = 0;
    for (unsigned i = 0; i < p->slice_count; ++i) rows += p->slices[i].h;
    Estimate *e = 0, *free_slot = 0;
    for (unsigned i = 0; i < 8; ++i) {
        Estimate *q = t->pending + i;
        if (!q->y) free_slot = q;
        if (q->y == p->y_va && q->c == p->c_va && q->width == p->w) e = q;
    }
    if (p->decimated) {
        if (!e) e = free_slot ? free_slot : &t->pending[t->next++ & 7u];
        *e = (Estimate){p->y_va, p->c_va, p->w, ms, rows, p->est_k, p->is_nv16
#ifndef S1_PHOTO_PERF_TIME_ONLY
                        , delta
#endif
        };
        return 0;
    }
    if (p->skip_step > 1) {
        if (!e || !p->is_nv16 || !e->nv16 || e->step != p->skip_step) return 0;
        /* Count unique physical rows, never the MCU-rounded estimate height.
         * Core clamps each writer (and thus its delta) before processing.
         * phase_valid has already checked disjoint remainder phases. */
        unsigned phase0 = (p->bake_h + p->skip_step - 1) / p->skip_step;
        rows += e->rows < phase0 ? e->rows : phase0;
        ms += e->ms;
#ifndef S1_PHOTO_PERF_TIME_ONLY
        delta += e->delta;
#endif
    }
    if (e) e->y = 0;
    if (!rows || rows != p->bake_h) return 0;
#ifndef S1_PHOTO_PERF_TIME_ONLY
    int n = rows * p->w;
    int avg = (int)((delta + (delta < 0 ? -n/2 : n/2)) / n);
    __atomic_store_n(&t->avg, avg, __ATOMIC_RELAXED);
#endif
    __atomic_store_n(&t->last_ms, ms, __ATOMIC_RELAXED);
    __atomic_add_fetch(&t->frames, 1, __ATOMIC_RELEASE);
    return 1;
}

#include "ui_text.h"

static inline void timing(Text *b, const Perf *t)
{
    unsigned frames = __atomic_load_n(&t->frames, __ATOMIC_ACQUIRE);
    add(b, "last_ms=");
    number(b, __atomic_load_n(&t->last_ms, __ATOMIC_RELAXED));
    add(b, "ms frames=");
    number(b, frames);
}

static inline void badge(const S1SdkApi *a, s1_sched_cb_fn show)
{
    if (a->sched_post_deferred && a->ui_show_toast)
        a->sched_post_deferred(0, show, 0);
}
#endif
