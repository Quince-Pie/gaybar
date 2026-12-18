#ifndef GAYBAR_CONFIG_KDL_READER_H
#define GAYBAR_CONFIG_KDL_READER_H
#include "schema.h"

/* Event data borrow the source or the reader's decoding arena through the complete
 * read. A discarded node, entry or block is syntax checked without emitting events.
 * A receiver can reject the candidate without publishing a partial configuration. */
enum gb_kdl_event { GB_KDL_NODE, GB_KDL_ARG, GB_KDL_PROP, GB_KDL_CHILDREN, GB_KDL_END, GB_KDL_EOF };
struct gb_kdl_entry {
    struct gb_bytes name, annotation;
    struct gb_config_value value;
    bool big_integer;
};
struct gb_kdl_memory {
    size_t used, limit;
};
int gb_kdl_resize(struct gb_kdl_memory *memory, void **data, size_t old, size_t bytes);
int gb_kdl_grow(struct gb_kdl_memory *memory, void **data, uint32_t *capacity, uint32_t need,
                size_t stride);
typedef int (*gb_kdl_receiver)(void *, enum gb_kdl_event, const struct gb_kdl_entry *);
int gb_kdl_read(struct gb_bytes source, struct gb_kdl_memory *memory, gb_kdl_receiver receive,
                void *context, struct gb_schema_error *error);
#endif
