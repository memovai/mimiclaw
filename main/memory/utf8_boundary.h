#pragma once

#include <stddef.h>

/* A byte budget may split the final code point of an otherwise valid string. */
static inline size_t utf8_complete_prefix(const char *text, size_t len)
{
    if (!len) return 0;
    size_t start = len - 1;
    while (start && ((unsigned char)text[start] & 0xc0) == 0x80) --start;
    unsigned char lead = text[start];
    size_t width = lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    return len - start < width ? start : len;
}
