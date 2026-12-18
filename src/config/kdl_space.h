#ifndef GAYBAR_CONFIG_KDL_SPACE_H
#define GAYBAR_CONFIG_KDL_SPACE_H
#include <stdint.h>

/* KDL 2, "Newline". Return the byte width, treating CRLF as one line ending. */
static inline unsigned gb_kdl_newline(const uint8_t *s, uint32_t n)
{
    if (!n)
        return 0;
    if (*s == '\r')
        return 1u + (n > 1 && s[1] == '\n');
    if (*s == '\n' || *s == '\v' || *s == '\f')
        return 1;
    if (*s == 0xc2 && n >= 2 && s[1] == 0x85)
        return 2;
    if (*s == 0xe2 && n >= 3 && s[1] == 0x80 && (s[2] == 0xa8 || s[2] == 0xa9))
        return 3;
    return 0;
}
static inline unsigned gb_kdl_space(const uint8_t *s, uint32_t n)
{
    if (!n)
        return 0;
    if (*s == ' ' || *s == '\t')
        return 1;
    if (*s == 0xc2 && n >= 2 && s[1] == 0xa0)
        return 2;
    if (n < 3)
        return 0;
    if ((*s == 0xe1 && s[1] == 0x9a && s[2] == 0x80) ||
        (*s == 0xe2 && ((s[1] == 0x80 && ((s[2] >= 0x80 && s[2] <= 0x8a) || s[2] == 0xaf)) ||
                        (s[1] == 0x81 && s[2] == 0x9f))) ||
        (*s == 0xe3 && s[1] == 0x80 && s[2] == 0x80))
        return 3;
    return 0;
}
#endif
