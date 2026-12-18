#include "diag.h"
#include "color.h"
#include "config/export.h"
#include "config/kdl_space.h"
#include "reactor/ring.h"
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static thread_local bool diag_emitted = false;

void gb_diag_reset(void)
{
    diag_emitted = false;
}

void gb_diag_mark_emitted(void)
{
    diag_emitted = true;
}

bool gb_diag_was_emitted(void)
{
    return diag_emitted;
}

static void vprint_tagged(const char *tag, const char *ansi_tag, const char *fmt, va_list ap)
{
    bool color = gb_cli_use_color(stderr);
    fprintf(stderr, "%s%s:%s ", ansi_tag, tag, gb_ansi_reset(color));
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
}

void gb_diag_error(const char *fmt, ...)
{
    diag_emitted = true;
    bool color = gb_cli_use_color(stderr);
    va_list ap;
    va_start(ap);
    vprint_tagged("error", gb_ansi_err(color), fmt, ap);
    va_end(ap);
}

void gb_diag_warn(const char *fmt, ...)
{
    bool color = gb_cli_use_color(stderr);
    va_list ap;
    va_start(ap);
    vprint_tagged("warning", gb_ansi_warn(color), fmt, ap);
    va_end(ap);
}

void gb_diag_note(const char *fmt, ...)
{
    bool color = gb_cli_use_color(stderr);
    va_list ap;
    va_start(ap);
    vprint_tagged("note", gb_ansi_note(color), fmt, ap);
    va_end(ap);
}

void gb_diag_tip(const char *fmt, ...)
{
    bool color = gb_cli_use_color(stderr);
    fprintf(stderr, "  %stip:%s ", gb_ansi_tip(color), gb_ansi_reset(color));
    va_list ap;
    va_start(ap);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static unsigned decimal_digits(uint32_t v)
{
    unsigned d = 1;
    while (v >= 10u) {
        v /= 10u;
        ++d;
    }
    return d;
}

void gb_diag_span(const char *display_path, struct gb_bytes source, uint32_t start, uint32_t end,
                  const char *headline, const char *hint)
{
    diag_emitted = true;
    bool color = gb_cli_use_color(stderr);
    bool tty = gb_cli_is_tty(stderr);
    const char *shown_path = (display_path && *display_path) ? display_path : "<config>";
    const char *msg = (headline && *headline) ? headline : "invalid configuration declaration";

    fprintf(stderr, "%serror:%s %s%s%s\n", gb_ansi_err(color), gb_ansi_reset(color),
            gb_ansi_bold(color), msg, gb_ansi_reset(color));

    struct gb_source_span span = {};
    if (!source.data || !source.length || gb_source_locate(source, start, end, &span) < 0) {
        fprintf(stderr, "  %s-->%s ", gb_ansi_note(color), gb_ansi_reset(color));
        gb_term_cstr_sanitized(stderr, shown_path, tty);
        if (start || end)
            fprintf(stderr, ":%u-%u", start, end);
        fputc('\n', stderr);
        if (hint && *hint)
            fprintf(stderr, "   %s=%s %shelp:%s %s\n", gb_ansi_note(color), gb_ansi_reset(color),
                    gb_ansi_bold(color), gb_ansi_reset(color), hint);
        return;
    }

    unsigned width = decimal_digits(span.start.line);
    if (width < 2u)
        width = 2u;

    fprintf(stderr, "%*s%s-->%s ", (int)width, "", gb_ansi_note(color), gb_ansi_reset(color));
    gb_term_cstr_sanitized(stderr, shown_path, tty);
    fprintf(stderr, ":%u:%u\n", span.start.line, span.start.column);

    /* Locate full start line [line_begin, line_end) in source. */
    uint32_t line_begin = span.start.line_start;
    uint32_t line_end = line_begin;
    while (line_end < source.length &&
           !gb_kdl_newline(source.data + line_end, source.length - line_end))
        ++line_end;

    fprintf(stderr, "%*s %s|%s\n", (int)width, "", gb_ansi_note(color), gb_ansi_reset(color));
    fprintf(stderr, "%s%*u |%s ", gb_ansi_note(color), (int)width, span.start.line,
            gb_ansi_reset(color));

    /* Print sanitized source line while computing visual column positions (expanding tabs). */
    uint32_t vis_col = 0, caret_start = 0, caret_end = 0;
    uint32_t clamped_start = span.start.offset < line_begin ? line_begin : span.start.offset;
    if (clamped_start > line_end)
        clamped_start = line_end;
    uint32_t clamped_end = span.end.offset > line_end ? line_end : span.end.offset;
    if (clamped_end < clamped_start)
        clamped_end = clamped_start;

    for (uint32_t i = line_begin; i < line_end;) {
        if (i == clamped_start)
            caret_start = vis_col;
        if (i == clamped_end)
            caret_end = vis_col;
        uint8_t b = source.data[i];
        if (b == '\t') {
            fputs("    ", stderr);
            vis_col += 4u;
            ++i;
        } else {
            uint32_t seq_start = i++;
            while (i < line_end && (source.data[i] & 0xc0u) == 0x80u)
                ++i;
            gb_term_write_sanitized(stderr,
                                    (struct gb_bytes){source.data + seq_start, i - seq_start}, tty);
            ++vis_col;
        }
    }
    if (clamped_start == line_end)
        caret_start = vis_col;
    if (clamped_end == line_end)
        caret_end = vis_col;
    fputc('\n', stderr);

    uint32_t caret_len = caret_end > caret_start ? (caret_end - caret_start) : 1u;
    if (caret_len > 120u)
        caret_len = 120u;
    fprintf(stderr, "%*s %s|%s %*s%s^", (int)width, "", gb_ansi_note(color), gb_ansi_reset(color),
            (int)caret_start, "", gb_ansi_err(color));
    for (uint32_t k = 1; k < caret_len; ++k)
        fputc('~', stderr);
    fprintf(stderr, "%s\n", gb_ansi_reset(color));

    if (hint && *hint) {
        fprintf(stderr, "%*s %s=%s %shelp:%s %s\n", (int)width, "", gb_ansi_note(color),
                gb_ansi_reset(color), gb_ansi_bold(color), gb_ansi_reset(color), hint);
    }
}

void gb_diag_ring_refusal(const char *context, const struct gb_ring_diagnostic *diag)
{
    const char *where = (context && *context) ? context : "io_uring reactor";
    if (!diag) {
        gb_diag_error("%s: failed to initialize Linux 6.18 io_uring reactor", where);
        return;
    }
    char detail[256];
    (void)gb_ring_format_diagnostic(diag, detail, sizeof(detail));
    gb_diag_error("%s: %s", where, detail[0] ? detail : "io_uring initialization failed");
    if (diag->stage == GB_RING_PLATFORM) {
        gb_diag_tip(
            "boot a Linux 6.18+ kernel; Gaybar intentionally excludes legacy epoll/liburing "
            "fallbacks");
    } else if (diag->stage == GB_RING_SETUP &&
               (diag->error == -EPERM || diag->error == -EACCES || diag->error == -ENOSYS)) {
        gb_diag_tip("verify 'sysctl kernel.io_uring_disabled' is 0 and your container/sandbox "
                    "seccomp profile permits io_uring_setup(2)");
    }
}

void gb_diag_wayland_refusal(const char *detail, int error)
{
    if (detail && *detail) {
        gb_diag_error("Wayland compositor check failed: %s", detail);
    } else if (error == -ENOENT || error == -ECONNREFUSED) {
        const char *disp = getenv("WAYLAND_DISPLAY");
        gb_diag_error("cannot connect to Wayland display '%s': %s (%d)",
                      (disp && *disp) ? disp : "wayland-0", strerror(-error), error);
        gb_diag_tip("run inside an active Wayland session (check $WAYLAND_DISPLAY and "
                    "$XDG_RUNTIME_DIR)");
        return;
    } else {
        gb_diag_error("Wayland protocol requirement refused: %s (%d)",
                      (error < 0 && error >= -4095) ? strerror(-error) : "protocol error", error);
    }
    gb_diag_tip("Gaybar requires a Wayland layer-shell compositor (zwlr_layer_shell_v1 >= v4, "
                "wp_viewporter, wp_fractional_scale_manager_v1)");
}

void gb_diag_vulkan_refusal(const char *detail, int error, bool suggest_auto)
{
    if (detail && *detail) {
        gb_diag_error("Skia Graphite Vulkan renderer refused: %s", detail);
    } else {
        gb_diag_error("Skia Graphite Vulkan renderer unavailable: %s (%d)",
                      (error < 0 && error >= -4095) ? strerror(-error) : "GPU initialization error",
                      error);
    }
    if (suggest_auto) {
        gb_diag_tip("set 'renderer = \"auto\"' in [runtime] or pass '--software-sdr' to render "
                    "with Software F16");
    }
}
