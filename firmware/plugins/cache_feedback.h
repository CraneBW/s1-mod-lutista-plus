#ifndef S1_CACHE_FEEDBACK_H
#define S1_CACHE_FEEDBACK_H
#include "ui_text.h"

/* The LUT and film jobs can run consecutively. Keep both summaries in
 * the same language and count only closed, validated outputs as built. */
static inline void cache_summary(Text *b, unsigned built, unsigned hits, unsigned failed, int cancelled)
{
    if (cancelled) add(b, "已取消  ");
    add(b, "新建 ");
    number(b, built);
    add(b, "  命中 ");
    number(b, hits);
    add(b, "  失败 ");
    number(b, failed);
    add(b, cancelled ? "|Cancelled. Warmed " : "|Warmed ");
    number(b, built);
    add(b, ", Skipped ");
    number(b, hits);
    add(b, ", Failed ");
    number(b, failed);
}

#endif
