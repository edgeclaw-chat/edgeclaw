#ifndef EDC_UTF8_H
#define EDC_UTF8_H

#include <stdbool.h>
#include <stddef.h>

static inline size_t edc_utf8_seq_len(const unsigned char *p, size_t remaining)
{
    if (remaining == 0)
        return 0;

    const unsigned char c = p[0];
    if (c < 0x80)
        return 1;

    size_t extra;
    unsigned int cp;
    if (c >= 0xC2 && c <= 0xDF)
    {
        extra = 1;
        cp = c & 0x1Fu;
    }
    else if (c >= 0xE0 && c <= 0xEF)
    {
        extra = 2;
        cp = c & 0x0Fu;
    }
    else if (c >= 0xF0 && c <= 0xF4)
    {
        extra = 3;
        cp = c & 0x07u;
    }
    else
    {
        return 0;
    }

    if (remaining < extra + 1)
        return 0; /* truncated */

    for (size_t i = 1; i <= extra; i++)
    {
        if ((p[i] & 0xC0u) != 0x80u)
            return 0;
        cp = (cp << 6) | (p[i] & 0x3Fu);
    }

    if ((extra == 2 && cp < 0x800u) || (extra == 3 && cp < 0x10000u) || cp > 0x10FFFFu ||
        (cp >= 0xD800u && cp <= 0xDFFFu))
        return 0;

    return extra + 1;
}

static inline bool edc_utf8_is_valid(const char *str, size_t len)
{
    const unsigned char *p = (const unsigned char *)str;
    size_t i = 0;
    while (i < len)
    {
        size_t n = edc_utf8_seq_len(p + i, len - i);
        if (n == 0)
            return false;
        i += n;
    }
    return true;
}

#endif /* EDC_UTF8_H */
