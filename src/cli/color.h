#ifndef GAYBAR_CLI_COLOR_H
#define GAYBAR_CLI_COLOR_H

#include "protocol/value.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

enum gb_color_when : uint8_t {
    GB_COLOR_WHEN_AUTO = 0,
    GB_COLOR_WHEN_ALWAYS = 1,
    GB_COLOR_WHEN_NEVER = 2
};

void gb_cli_set_color_when(enum gb_color_when when);
enum gb_color_when gb_cli_get_color_when(void);
bool gb_cli_parse_color_when(const char *text, enum gb_color_when *out);
/* Pre-scans raw argv for --color / --no-color before full option parsing so
 * parse diagnostics themselves honor the user's requested color policy. */
void gb_cli_detect_color_argv(int argc, char *const *argv);
bool gb_cli_use_color(FILE *stream);
bool gb_cli_is_tty(FILE *stream);

/* Escapes C0/C1/DEL, CR forgery, OSC/CSI sequences, and Trojan-Source bidi or
 * zero-width format characters when writing untrusted bytes to a TTY; passes
 * raw bytes untouched on pipes/files. */
void gb_term_write_sanitized(FILE *stream, struct gb_bytes text, bool is_tty);
void gb_term_cstr_sanitized(FILE *stream, const char *text, bool is_tty);

static inline const char *gb_ansi_err(bool color)
{
    return color ? "\x1b[1;31m" : "";
}
static inline const char *gb_ansi_warn(bool color)
{
    return color ? "\x1b[1;33m" : "";
}
static inline const char *gb_ansi_note(bool color)
{
    return color ? "\x1b[1;36m" : "";
}
static inline const char *gb_ansi_tip(bool color)
{
    return color ? "\x1b[1;32m" : "";
}
static inline const char *gb_ansi_bold(bool color)
{
    return color ? "\x1b[1m" : "";
}
static inline const char *gb_ansi_dim(bool color)
{
    return color ? "\x1b[2m" : "";
}
static inline const char *gb_ansi_reset(bool color)
{
    return color ? "\x1b[0m" : "";
}

#endif
