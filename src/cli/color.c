#include "color.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static thread_local enum gb_color_when active_color_when = GB_COLOR_WHEN_AUTO;

void gb_cli_set_color_when(enum gb_color_when when)
{
    active_color_when = when;
}

enum gb_color_when gb_cli_get_color_when(void)
{
    return active_color_when;
}

bool gb_cli_parse_color_when(const char *text, enum gb_color_when *out)
{
    if (!text || !out)
        return false;
    if (!strcmp(text, "auto")) {
        *out = GB_COLOR_WHEN_AUTO;
        return true;
    }
    if (!strcmp(text, "always")) {
        *out = GB_COLOR_WHEN_ALWAYS;
        return true;
    }
    if (!strcmp(text, "never")) {
        *out = GB_COLOR_WHEN_NEVER;
        return true;
    }
    return false;
}

void gb_cli_detect_color_argv(int argc, char *const *argv)
{
    active_color_when = GB_COLOR_WHEN_AUTO;
    if (!argv)
        return;
    for (int i = 1; i < argc && argv[i]; ++i) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--"))
            break;
        if (!strcmp(arg, "--no-color")) {
            active_color_when = GB_COLOR_WHEN_NEVER;
        } else if (!strncmp(arg, "--color=", 8)) {
            enum gb_color_when parsed;
            if (gb_cli_parse_color_when(arg + 8, &parsed))
                active_color_when = parsed;
        } else if (!strcmp(arg, "--color") && i + 1 < argc && argv[i + 1]) {
            enum gb_color_when parsed;
            if (gb_cli_parse_color_when(argv[i + 1], &parsed))
                active_color_when = parsed;
            ++i;
        }
    }
}

bool gb_cli_is_tty(FILE *stream)
{
    if (!stream)
        return false;
    int fd = fileno(stream);
    return fd >= 0 && isatty(fd) == 1;
}

bool gb_cli_use_color(FILE *stream)
{
    switch (active_color_when) {
    case GB_COLOR_WHEN_ALWAYS:
        return true;
    case GB_COLOR_WHEN_NEVER:
        return false;
    case GB_COLOR_WHEN_AUTO:
        break;
    }
    /* Match fd & https://no-color.org/: non-empty NO_COLOR disables color. */
    const char *no_color = getenv("NO_COLOR");
    if (no_color && *no_color)
        return false;
    const char *force = getenv("CLICOLOR_FORCE");
    if (force && *force && strcmp(force, "0") != 0)
        return true;
    const char *clicolor = getenv("CLICOLOR");
    if (clicolor && !strcmp(clicolor, "0"))
        return false;
    const char *term = getenv("TERM");
    if (!term || !*term || !strcmp(term, "dumb"))
        return false;
    return gb_cli_is_tty(stream);
}

static bool cp_needs_escape(uint32_t cp)
{
    if (cp == '\t')
        return false;
    if (cp < 0x20u || (cp >= 0x7fu && cp <= 0x9fu))
        return true;
    return cp == 0x00adu || cp == 0x180eu || (cp >= 0x200bu && cp <= 0x200fu) ||
           (cp >= 0x202au && cp <= 0x202eu) || (cp >= 0x2060u && cp <= 0x206fu) || cp == 0xfeffu ||
           (cp >= 0xfff9u && cp <= 0xfffbu) || (cp >= 0xe0000u && cp <= 0xe007fu);
}

static uint32_t decode_utf8_step(const uint8_t *p, uint32_t rem, uint32_t *out_cp)
{
    uint8_t b0 = p[0];
    if (b0 < 0x80u) {
        *out_cp = b0;
        return 1;
    }
    if ((b0 & 0xe0u) == 0xc0u && rem >= 2 && (p[1] & 0xc0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(b0 & 0x1fu) << 6) | (uint32_t)(p[1] & 0x3fu);
        if (cp >= 0x80u) {
            *out_cp = cp;
            return 2;
        }
    } else if ((b0 & 0xf0u) == 0xe0u && rem >= 3 && (p[1] & 0xc0u) == 0x80u &&
               (p[2] & 0xc0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(b0 & 0x0fu) << 12) | ((uint32_t)(p[1] & 0x3fu) << 6) |
                      (uint32_t)(p[2] & 0x3fu);
        if (cp >= 0x800u && (cp < 0xd800u || cp > 0xdfffu)) {
            *out_cp = cp;
            return 3;
        }
    } else if ((b0 & 0xf8u) == 0xf0u && rem >= 4 && (p[1] & 0xc0u) == 0x80u &&
               (p[2] & 0xc0u) == 0x80u && (p[3] & 0xc0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(b0 & 0x07u) << 18) | ((uint32_t)(p[1] & 0x3fu) << 12) |
                      ((uint32_t)(p[2] & 0x3fu) << 6) | (uint32_t)(p[3] & 0x3fu);
        if (cp >= 0x10000u && cp <= 0x10ffffu) {
            *out_cp = cp;
            return 4;
        }
    }
    *out_cp = UINT32_MAX;
    return 1;
}

void gb_term_write_sanitized(FILE *stream, struct gb_bytes text, bool is_tty)
{
    if (!stream || !text.length || !text.data)
        return;
    if (!is_tty) {
        (void)fwrite(text.data, 1, text.length, stream);
        return;
    }
    uint32_t i = 0;
    while (i < text.length) {
        uint32_t cp = 0;
        uint32_t adv = decode_utf8_step(text.data + i, text.length - i, &cp);
        if (cp == UINT32_MAX) {
            fprintf(stream, "\\x%02X", (unsigned)text.data[i]);
        } else if (cp_needs_escape(cp)) {
            if (cp <= 0x7fu)
                fprintf(stream, "\\x%02X", (unsigned)cp);
            else
                fprintf(stream, "\\u{%04X}", (unsigned)cp);
        } else {
            (void)fwrite(text.data + i, 1, adv, stream);
        }
        i += adv;
    }
}

void gb_term_cstr_sanitized(FILE *stream, const char *text, bool is_tty)
{
    if (!text)
        return;
    gb_term_write_sanitized(
        stream, (struct gb_bytes){(const uint8_t *)text, (uint32_t)strlen(text)}, is_tty);
}
