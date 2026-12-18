#ifndef GAYBAR_PROTOCOL_ACTION_H
#define GAYBAR_PROTOCOL_ACTION_H
#include "configuration.h"

/* Prepared action image: name length u32, UTF-8 name bytes, GBC1 arguments.
 * Preparation establishes the complete immutable view. It carries no native
 * authority; the provider interprets the name and arguments. */
struct gb_action {
    struct gb_bytes image, name;
    struct gb_config arguments;
};
enum gb_action_outcome : uint32_t {
    GB_ACTION_SUCCEEDED = 1,
    GB_ACTION_FAILED,      /* Provider/server reported failure; not rollback. */
    GB_ACTION_NOT_SENT,    /* No external request was submitted. */
    GB_ACTION_UNKNOWN,     /* May have executed; must not be replayed blindly. */
    GB_ACTION_SUPERSEDED,  /* Replaced while still unsent. */
    GB_ACTION_NOT_EXECUTED /* Submitted protocol bytes, but execution was prevented or ruled out. */
};
struct gb_action_result {
    enum gb_action_outcome outcome;
    int status;      /* Zero on success, negative wire errno otherwise. */
    uint64_t detail; /* Provider-defined, e.g. an MPD ACK code. */
};
enum : uint32_t { GB_ACTION_RESULT_BYTES = 16 };
/* Failure preserves output. Views borrow the supplied immutable bytes; open
 * rejects overlap between its output view and the image that view would borrow. */
[[nodiscard]] int gb_action_open(struct gb_action *action, struct gb_bytes image);
[[nodiscard]] int gb_action_result_read(struct gb_action_result *result, struct gb_bytes image);
bool gb_action_result_valid(const struct gb_action_result *result);
void gb_action_result_write(uint8_t *output, const struct gb_action_result *result);
#endif
