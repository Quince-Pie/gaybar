#ifndef GAYBAR_PROTOCOL_CONFIGURATION_H
#define GAYBAR_PROTOCOL_CONFIGURATION_H
#include "value.h"

enum : uint32_t {
    GB_CONFIG_NODE_BYTES = 24,
    GB_CONFIG_MAGIC = 0x31434247, /* GBC1 */
    GB_CONFIG_VERSION = 0x00010000 | GB_CONFIG_NODE_BYTES,
    GB_CONFIG_HEADER = 32,
    GB_CONFIG_NODE = GB_CONFIG_NODE_BYTES,
    GB_CONFIG_NONE = UINT32_MAX
};
enum gb_config_kind : uint8_t {
    GB_CONFIG_STRING = 1,
    GB_CONFIG_I64,
    GB_CONFIG_F64,
    GB_CONFIG_BOOL,
    GB_CONFIG_DATE,
    GB_CONFIG_TIME,
    GB_CONFIG_DATETIME,
    GB_CONFIG_OFFSET_DATETIME,
    GB_CONFIG_U64,
    GB_CONFIG_NULL,
    GB_CONFIG_TABLE = 16,
    GB_CONFIG_ARRAY
};
struct gb_config {
    struct gb_bytes image;
    uint32_t count, keys, text, origin_limit;
};
struct gb_config_value {
    struct gb_bytes key;
    union {
        uint64_t bits;
        struct gb_bytes text;
        struct {
            uint32_t first, count;
        } children;
    };
    uint32_t start, end;
    enum gb_config_kind kind;
};
struct gb_config_error {
    int error;
    uint32_t offset, node;
};
struct gb_config_selection {
    struct gb_config source;
    uint32_t root, length, count, key_bytes, text_bytes, origin_limit;
};
/* Select a subtree of an already prepared image. Each depth occupies one
 * contiguous source interval; selection therefore needs constant auxiliary
 * storage, even for wide or deep trees. The prepared selection borrows the
 * immutable source. Do not modify its fields between prepare and write. */
[[nodiscard]] int gb_config_select(const struct gb_config *source, uint32_t root,
                                   struct gb_config_selection *selection);
/* Copies only selected data, omitting the root key and all unrelated bytes.
 * Output must be disjoint from source and selection metadata. Failure before writing preserves
 * output; selection/source must retain their prepared invariant throughout the call. */
[[nodiscard]] int gb_config_write_selection(const struct gb_config_selection *selection,
                                            uint8_t *output, uint32_t capacity);

/* Complete allocation-free structural, Unicode, scalar and date validation.
 * Failure preserves *view. Success borrows immutable bytes until the consumer
 * stops using the view; getters rely on that invariant. No recursive parsing,
 * traversal, parent table or per-node allocation is needed. */
[[nodiscard]] int gb_config_open(struct gb_config *view, struct gb_bytes image,
                                 struct gb_config_error *error);
[[nodiscard]] int gb_config_get(const struct gb_config *view, uint32_t id,
                                struct gb_config_value *value);
[[nodiscard]] int gb_config_child(const struct gb_config *view, uint32_t parent, uint32_t ordinal,
                                  uint32_t *id);
[[nodiscard]] int gb_config_find(const struct gb_config *view, uint32_t parent, struct gb_bytes key,
                                 uint32_t *id);
/* Accepts u64 or a nonnegative i64 without rounding or narrowing. */
[[nodiscard]] int gb_config_u64(const struct gb_config *view, uint32_t id, uint64_t *value);
/* Integer nanoseconds or an exact decimal string with ns/us/ms/s/min/h/d.
 * Fractional nanoseconds and overflow are rejected, never rounded. Precision
 * has no fixed digit limit; d means exactly 86400 seconds, not a calendar day. */
[[nodiscard]] int gb_config_duration_ns(const struct gb_config *view, uint32_t id, uint64_t *value);
/* Integer bytes or exact decimal B/kB/MB/GB/TB/PB/EB and KiB/MiB/GiB/TiB/PiB/EiB.
 * Fractional bytes and overflow fail without changing value. */
[[nodiscard]] int gb_config_size_bytes(const struct gb_config *view, uint32_t id, uint64_t *value);

/* Standalone exact decimal size/duration parsers for CLI & KDL strings.
 * Require an explicit unit suffix (case-insensitive CLI aliases k/kb/kib/m/mb/mib/
 * g/gb/gib/t/tb/tib and ns/us/ms/s/m/min/h/d accepted when allow_case_aliases is true). */
[[nodiscard]] int gb_parse_size_bytes(struct gb_bytes text, bool allow_case_aliases,
                                      uint64_t *value);
[[nodiscard]] int gb_parse_duration_ns(struct gb_bytes text, bool allow_case_aliases,
                                       uint64_t *value);

/* Checked native/programmatic encoder. Nodes already use the documented
 * sibling-contiguous order. Validates before writing: invalid data/capacity
 * leaves output and *length unchanged. Output may not overlap the nodes or
 * any input span. Numeric bits use memcpy for native i64/f64 values. */
[[nodiscard]] int gb_config_encode(uint8_t *output, uint32_t capacity,
                                   const struct gb_config_value *nodes, uint32_t count,
                                   uint32_t origin_limit, uint32_t *length,
                                   struct gb_config_error *error);
/* Generic one-field native configuration, e.g. a diagnostic command option. */
[[nodiscard]] int gb_config_encode_u64(uint8_t *output, uint32_t capacity, struct gb_bytes key,
                                       uint64_t value, uint32_t *length);
#endif
