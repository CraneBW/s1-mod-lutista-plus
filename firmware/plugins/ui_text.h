#ifndef S1_UI_TEXT_H
#define S1_UI_TEXT_H
#include <stdint.h>

/* Bounded, libc-free formatters for the UI and remote tree. */
typedef struct { char *p; unsigned left; } Text;

static inline void add(Text *b, const char *s)
{
    while (*s && b->left > 1) {
        *b->p++ = *s++;
        --b->left;
    }
    if (b->left) *b->p = 0;
}

static inline void number(Text *b, uint32_t value)
{
    char digits[11];
    char *p = digits + 10;
    *p = 0;
    do { *--p = '0' + value % 10; } while ((value /= 10));
    add(b, p);
}

#endif
