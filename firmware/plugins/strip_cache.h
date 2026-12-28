#ifndef S1_STRIP_CACHE_H
#define S1_STRIP_CACHE_H

#include <stdint.h>

/* Strip-batched 64-byte Cortex-A7 D-Cache maintenance (auto no-op on Uncached/Host) */
static inline void s1_bake_dcache_clean_inv_nodsb(uint32_t va, uint32_t bytes) {
#ifndef S1_HOST_TEST
    uint32_t p   = va & ~63u;
    uint32_t end = (va + bytes + 63u) & ~63u;
    for (; p + 256u <= end; p += 256u) {
        uint32_t p1 = p + 64u, p2 = p + 128u, p3 = p + 192u;
        __asm__ volatile(
            "mcr p15, 0, %0, c7, c14, 1\n\t"
            "mcr p15, 0, %1, c7, c14, 1\n\t"
            "mcr p15, 0, %2, c7, c14, 1\n\t"
            "mcr p15, 0, %3, c7, c14, 1"
            :: "r"(p), "r"(p1), "r"(p2), "r"(p3) : "memory");
    }
    for (; p < end; p += 64u)
        __asm__ volatile("mcr p15, 0, %0, c7, c14, 1" :: "r"(p) : "memory");
#else
    (void)va; (void)bytes;
#endif
}

static inline void s1_bake_dcache_clean_nodsb(uint32_t va, uint32_t bytes) {
#ifndef S1_HOST_TEST
    uint32_t p   = va & ~63u;
    uint32_t end = (va + bytes + 63u) & ~63u;
    for (; p + 256u <= end; p += 256u) {
        uint32_t p1 = p + 64u, p2 = p + 128u, p3 = p + 192u;
        __asm__ volatile(
            "mcr p15, 0, %0, c7, c10, 1\n\t"
            "mcr p15, 0, %1, c7, c10, 1\n\t"
            "mcr p15, 0, %2, c7, c10, 1\n\t"
            "mcr p15, 0, %3, c7, c10, 1"
            :: "r"(p), "r"(p1), "r"(p2), "r"(p3) : "memory");
    }
    for (; p < end; p += 64u)
        __asm__ volatile("mcr p15, 0, %0, c7, c10, 1" :: "r"(p) : "memory");
#else
    (void)va; (void)bytes;
#endif
}

static inline void s1_bake_dsb(void) {
#ifndef S1_HOST_TEST
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

#endif
