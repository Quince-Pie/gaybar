#ifndef GAYBAR_PROTOCOL_UTF8_H
#define GAYBAR_PROTOCOL_UTF8_H
#include <stdint.h>
#include <string.h>

/* Strict Unicode scalar, including overlong/surrogate/range rejection. A bad
 * sequence consumes no bytes. Portable in both native and Wasm readers. */
static inline uint32_t gb_utf8_scalar(const uint8_t *p, uint32_t left)
{
    uint32_t c = p[0], n, minimum;
    if (c < 0x80)
        return 1;
    if (c >= 0xc2 && c <= 0xdf) {
        c &= 31;
        n = 2;
        minimum = 0x80;
    } else if (c >= 0xe0 && c <= 0xef) {
        c &= 15;
        n = 3;
        minimum = 0x800;
    } else if (c >= 0xf0 && c <= 0xf4) {
        c &= 7;
        n = 4;
        minimum = 0x10000;
    } else
        return 0;
    if (n > left)
        return 0;
    for (uint32_t i = 1; i < n; ++i) {
        if ((p[i] & 0xc0) != 0x80)
            return 0;
        c = c << 6 | (p[i] & 63);
    }
    return c < minimum || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff) ? 0 : n;
}
static inline bool gb_utf8_ascii16(const uint8_t *p, uint32_t left)
{
    if (left < 16)
        return false;
    uint64_t first, second;
    memcpy(&first, p, sizeof(first));
    memcpy(&second, p + 8, sizeof(second));
    return !((first | second) & UINT64_C(0x8080808080808080));
}
static inline uint32_t gb_utf8_portable_prefix(const uint8_t *p, uint32_t size)
{
    uint32_t i = 0;
    while (i < size) {
        if (gb_utf8_ascii16(p + i, size - i)) {
            i += 16;
            continue;
        }
        uint32_t n = gb_utf8_scalar(p + i, size - i);
        if (!n)
            break;
        i += n;
    }
    return i;
}
/* At an invalid offset, consume the maximal prefix that could begin a valid
 * scalar (Unicode D93b), or one byte. Caller establishes left > 0 and invalidity. */
static inline uint32_t gb_utf8_invalid_subpart(const uint8_t *p, uint32_t left)
{
    uint8_t c = p[0];
    uint32_t width = c >= 0xc2 && c <= 0xdf   ? 2u
                     : c >= 0xe0 && c <= 0xef ? 3u
                     : c >= 0xf0 && c <= 0xf4 ? 4u
                                              : 1u;
    uint32_t n = 1;
    while (n < width && n < left) {
        uint8_t b = p[n];
        if (b < 0x80 || b > 0xbf ||
            (n == 1 && ((c == 0xe0 && b < 0xa0) || (c == 0xed && b > 0x9f) ||
                        (c == 0xf0 && b < 0x90) || (c == 0xf4 && b > 0x8f))))
            break;
        ++n;
    }
    return n;
}
#endif
