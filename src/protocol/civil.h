#ifndef GAYBAR_PROTOCOL_CIVIL_H
#define GAYBAR_PROTOCOL_CIVIL_H
#include "value.h"
#include "worker/wire.h"

enum : uint32_t {
    GB_CIVIL_REQUEST_MAGIC = 0x31464347,
    GB_CIVIL_REPLY_MAGIC = 0x31524347,
    GB_CIVIL_REQUEST_BYTES = 32,
    GB_CIVIL_REPLY_BYTES = 80,
    GB_CIVIL_INFO_BYTES = 32
};
enum gb_civil_operation : uint32_t {
    GB_CIVIL_INFO = 1,
    GB_CIVIL_CREATE,
    GB_CIVIL_BEGIN,
    GB_CIVIL_ADVANCE,
    GB_CIVIL_DROP
};
enum : uint32_t { GB_CIVIL_READY = 1, GB_CIVIL_CHANGE = 2 };
struct gb_civil_request {
    enum gb_civil_operation operation;
    uint64_t domain, context;
    union {
        struct {
            uint64_t format_bytes, zone_bytes;
            uint32_t output_bytes;
            struct gb_bytes pattern, locale, zone;
        } create;
        struct {
            uint64_t at, limit;
        } begin;
        struct {
            uint64_t revision;
            uint32_t work;
        } advance;
    };
};
struct gb_civil_reply {
    enum gb_civil_operation operation;
    int32_t status;
    uint64_t domain, context, revision, at;
    uint32_t metadata_origin, stage;
    int32_t library_error;
    uint32_t flags, start, end, format_domain;
    struct gb_bytes payload;
};
/* Complete structural validation; views borrow input. Failure preserves out. */
int gb_civil_request_read(struct gb_bytes bytes, struct gb_civil_request *out);
int gb_civil_reply_read(struct gb_bytes bytes, struct gb_civil_reply *out);
/* The caller establishes capacity before effects. No allocation or failure. */
void gb_civil_reply_write(uint8_t *out, const struct gb_civil_reply *reply);
#endif
