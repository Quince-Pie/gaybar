#ifndef GAYBAR_PROTOCOL_MPD_H
#define GAYBAR_PROTOCOL_MPD_H
#include "module/buffer.h"
#include "value.h"

enum gb_mpd_plan : uint8_t { GB_MPD_IDLE, GB_MPD_GREETING, GB_MPD_SINGLE, GB_MPD_LIST };
enum gb_mpd_record_kind : uint8_t {
    GB_MPD_HELLO,
    GB_MPD_PAIR,
    GB_MPD_BINARY_BEGIN,
    GB_MPD_BINARY_DATA,
    GB_MPD_BINARY_END,
    GB_MPD_LIST_OK,
    GB_MPD_OK,
    GB_MPD_ACK
};
struct gb_mpd_record {
    enum gb_mpd_record_kind kind;
    uint32_t command; /* Exact zero-based command owner, or completed count on final OK. */
    uint64_t offset;  /* Original stream byte offset. */
    struct gb_bytes key, value;
    union {
        struct {
            uint32_t major, minor, patch;
        } version;
        struct {
            uint64_t size, offset;
        } binary;
        uint32_t error;
    };
};
typedef int (*gb_mpd_record_fn)(void *owner, const struct gb_mpd_record *record);
/* Parser owns only partial-line scratch. Records borrow input/scratch for the
 * callback, never beyond it. Earlier field/binary callbacks are provisional:
 * only final OK/ACK closes a response; framing failure poisons the connection.
 * Complete lines and opaque binary spans are passed without a scratch copy.
 * Consumers choose UTF-8 display recovery and retain fields they need. */
struct gb_mpd_wire {
    struct gb_buffer line;
    uint64_t offset, line_offset, binary_size, binary_offset, error_offset;
    uint32_t command, commands;
    int error;
    enum gb_mpd_plan plan;
    uint8_t state;
    bool greeted, driving;
};
void gb_mpd_wire_init(struct gb_mpd_wire *wire, uint32_t line_limit);
void gb_mpd_wire_destroy(struct gb_mpd_wire *wire);
/* A new transport generation discards parser state but reuses its scratch.
 * Caller must discard uncommitted response consumers separately. */
int gb_mpd_wire_reset(struct gb_mpd_wire *wire);
/* Register response ownership before sending. GREETING/SINGLE count is 1;
 * LIST count includes each synchronous command (an empty list is allowed).
 * Greeting is required exactly once in each transport generation. */
int gb_mpd_wire_begin(struct gb_mpd_wire *wire, enum gb_mpd_plan plan, uint32_t commands);
/* At most event_budget callbacks. 1 completes exactly one response, 0 suspends
 * for input/budget. Decoding/callback errors poison the parser; invalid calls
 * reject without advancing it. consumed is valid on every
 * return. Trailing bytes remain with the caller for its next registered plan.
 * Callback failure is terminal; callbacks must not reenter or mutate the wire. */
int gb_mpd_wire_feed(struct gb_mpd_wire *wire, struct gb_bytes bytes, uint32_t event_budget,
                     gb_mpd_record_fn callback, void *owner, uint32_t *consumed);
int gb_mpd_wire_eof(struct gb_mpd_wire *wire);
int gb_mpd_u64(struct gb_bytes bytes, uint64_t *value);
/* Append one complete LF-terminated command atomically. Names are lowercase
 * ASCII command tokens. Every argument is quoted; quotes/backslashes escape,
 * LF/NUL reject. No shell syntax. Input spans/argument array must not overlap
 * the output allocation; alias rejection precedes any mutation. */
int gb_mpd_command(struct gb_buffer *out, struct gb_bytes name, const struct gb_bytes *arguments,
                   uint32_t count);
#endif
