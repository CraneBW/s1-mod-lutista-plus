/* One definition per freestanding image for compiler-emitted copies. */
#ifndef S1_MEMORY_H
#define S1_MEMORY_H
#include <stdint.h>
#include <stddef.h>
#ifndef S1_HOST_TEST
void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
    return dst;
}
void *memset(void *dst, int c, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = (uint8_t)c;
    return dst;
}
#endif

#endif
