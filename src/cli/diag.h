#ifndef GAYBAR_CLI_DIAG_H
#define GAYBAR_CLI_DIAG_H

#include "protocol/value.h"
#include <stdbool.h>
#include <stdint.h>

struct gb_ring_diagnostic;

#if defined(__GNUC__) || defined(__clang__)
#define GB_DIAG_PRINTF(fmt_idx, arg_idx) __attribute__((format(printf, fmt_idx, arg_idx)))
#else
#define GB_DIAG_PRINTF(fmt_idx, arg_idx)
#endif

/* Tracks whether a subsystem already emitted a rich diagnostic on this thread,
 * preserving fallback reporting for raw negative errnos / synthetic test codes. */
void gb_diag_reset(void);
void gb_diag_mark_emitted(void);
bool gb_diag_was_emitted(void);

GB_DIAG_PRINTF(1, 2) void gb_diag_error(const char *fmt, ...);
GB_DIAG_PRINTF(1, 2) void gb_diag_warn(const char *fmt, ...);
GB_DIAG_PRINTF(1, 2) void gb_diag_note(const char *fmt, ...);
GB_DIAG_PRINTF(1, 2) void gb_diag_tip(const char *fmt, ...);

/* Renders rustc/fd-grade source-span diagnostic with 1-based UTF-8 line:col,
 * sanitized source line gutter, ^~~~ caret underline, and optional = help: hint. */
void gb_diag_span(const char *display_path, struct gb_bytes source, uint32_t start, uint32_t end,
                  const char *headline, const char *hint);

/* Pinpoint platform refusal diagnostics (Linux 6.18 io_uring, Wayland, Vulkan). */
void gb_diag_ring_refusal(const char *context, const struct gb_ring_diagnostic *diag);
void gb_diag_wayland_refusal(const char *detail, int error);
void gb_diag_vulkan_refusal(const char *detail, int error, bool suggest_auto);

#endif
