#ifndef GAYBAR_CIVIL_FORMAT_H
#define GAYBAR_CIVIL_FORMAT_H
#include "pattern.h"
struct gb_civil_formatter;
struct gb_civil_calendar;
struct gb_civil_zone_names;
struct gb_civil_instant {
    int64_t seconds;
    uint32_t nanoseconds; /* 0..999999999, including when seconds is negative. */
};
struct gb_civil_options {
    struct gb_bytes pattern, locale, timezone;
    size_t allocation_bytes;
    uint32_t output_bytes;
};
enum gb_civil_error_domain : uint32_t {
    GB_CIVIL_ARGUMENT,
    GB_CIVIL_PATTERN,
    GB_CIVIL_LOCALE,
    GB_CIVIL_ZONE,
    GB_CIVIL_INSTANT,
    GB_CIVIL_RESOURCE,
    GB_CIVIL_LIBRARY
};
struct gb_civil_error {
    int error, library_error;
    enum gb_civil_error_domain domain;
    uint32_t start, end;
};
struct gb_civil_result {
    struct gb_bytes text;
    struct gb_civil_instant instant;
    uint64_t revision;
};
/* Explicit BCP-47 locale and IANA/ICU fixed-offset zone; no process-global
 * locale/TZ mutation. Output must initially be null. Owned buffer capacities
 * are bounded; ICU allocations, allocator bookkeeping and transient realloc
 * copies are excluded. The enclosing execution domain must bound those too. */
int gb_civil_formatter_create(struct gb_civil_formatter **out,
                              const struct gb_civil_options *options, struct gb_civil_error *error);
/* One owner thread. A successful result borrows bytes through the next
 * successful render or destroy. Failed rendering preserves the prior result.
 * Calendar fields use exact integral milliseconds; S refines them with the
 * original nanoseconds. Instants outside the backend's exact range fail. */
int gb_civil_formatter_render(struct gb_civil_formatter *formatter, struct gb_civil_instant instant,
                              struct gb_civil_result *result, struct gb_civil_error *error);
/* Compare complete formatted bytes with the last successful render without
 * publishing, copying its baseline, expiring its borrow or advancing revision.
 * Full validation and output limits still apply. At least one successful render
 * is required. Failure preserves equal and the published result. */
int gb_civil_formatter_compare(struct gb_civil_formatter *formatter,
                               struct gb_civil_instant instant, bool *equal,
                               struct gb_civil_error *error);
void gb_civil_formatter_destroy(struct gb_civil_formatter **formatter);
size_t gb_civil_formatter_allocation(const struct gb_civil_formatter *formatter);
/* Prepared canonical identity and requested locale preferences. Borrowed;
 * successful formatter construction stores a trailing NUL beyond length. */
struct gb_bytes gb_civil_formatter_zone(const struct gb_civil_formatter *formatter);
struct gb_bytes gb_civil_formatter_locale(const struct gb_civil_formatter *formatter);
/* Prepare intrinsic calendar-boundary work from this exact formatter's
 * calendar and pattern. The result owns independent state and survives the
 * formatter. See calendar.h: zone-name changes and text equality are separate
 * dependencies, so this alone is not a visible-change deadline. */
int gb_civil_formatter_calendar(struct gb_civil_formatter *formatter,
                                struct gb_civil_calendar **out, struct gb_civil_error *error);
/* Immutable compiled facts, borrowed through formatter destruction. */
const struct gb_civil_pattern *
gb_civil_formatter_pattern(const struct gb_civil_formatter *formatter);
/* Zone-name dependencies from this exact formatter. Callers can omit this
 * component when the prepared picture has neither z nor v. The returned
 * context owns its data independently; budget covers its owned capacities. */
int gb_civil_formatter_zone_names(struct gb_civil_formatter *formatter,
                                  struct gb_civil_zone_names **out, size_t budget,
                                  struct gb_civil_error *error);

enum : uint32_t {
    GB_CIVIL_GRID_MAGIC = 0x314c4347,
    GB_CIVIL_GRID_HEADER_BYTES = 40,
    GB_CIVIL_GRID_CELL_BYTES = 16,
    GB_CIVIL_GRID_CELLS = 42,
    GB_CIVIL_GRID_MIN_BYTES =
        GB_CIVIL_GRID_HEADER_BYTES + GB_CIVIL_GRID_CELLS * GB_CIVIL_GRID_CELL_BYTES
};
enum : uint8_t {
    GB_CIVIL_CELL_IN_MONTH = 1u << 0,
    GB_CIVIL_CELL_IS_TODAY = 1u << 1,
    GB_CIVIL_CELL_IS_WEEKEND = 1u << 2
};
struct gb_civil_month_grid;
struct gb_civil_month_grid_options {
    struct gb_bytes locale, timezone, header_pattern, date_pattern;
    size_t allocation_bytes;
    uint32_t output_bytes;
    uint8_t first_day_icu; /* 0 = locale default, 1 = Sunday .. 7 = Saturday. */
};
int gb_civil_month_grid_create(struct gb_civil_month_grid **out,
                               const struct gb_civil_month_grid_options *options,
                               struct gb_civil_error *error);
void gb_civil_month_grid_destroy(struct gb_civil_month_grid **grid);
int gb_civil_month_grid_begin(struct gb_civil_month_grid *grid, uint64_t at, int32_t month_offset,
                              struct gb_civil_result *out, struct gb_civil_error *error);
int gb_civil_month_grid_advance(struct gb_civil_month_grid *grid, uint32_t work, uint64_t *next_at,
                                bool *change, struct gb_civil_error *error);
#endif
