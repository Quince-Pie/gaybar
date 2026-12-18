#ifndef GAYBAR_WORKER_CHANNEL_H
#define GAYBAR_WORKER_CHANNEL_H

#include "runtime.h"
#include "wire.h"
#include <sys/types.h>

[[nodiscard]] int gb_child_receive(void *bytes, size_t size);
/* Native resource-aware blocking receive, linked only by native consumers.
 * A non-null descriptor allows at most one FD anywhere in this exact span;
 * success transfers it (or -1). Failure closes every installed FD and leaves
 * *descriptor=-1. A null descriptor rejects ancillary rights. Call for headers
 * and bodies so unexpected rights cannot be silently discarded. */
[[nodiscard]] int gb_child_receive_resource(void *bytes, size_t size, int *descriptor);
[[nodiscard]] int gb_child_reply(struct gb_worker_header *header, const uint8_t *output,
                                 uint32_t length, const struct gb_wasm_error *error);
/* RESOURCE is a successful reply from a native preparation service. The
 * descriptor is borrowed for this blocking send, never consumed by the helper. */
[[nodiscard]] int gb_child_reply_resource(struct gb_worker_header *header, const uint8_t *output,
                                          uint32_t length, int descriptor);
[[nodiscard]] int gb_child_hello(pid_t parent, struct gb_worker_header *header,
                                 struct gb_wasm_limits *limits, enum gb_worker_image *image,
                                 bool *source_receipt);
/* Bootstrap extends the prefix with one preparation budget, three renderer
 * budgets or three Wasm native-policy words. Wasm children require the exact Wasm bootstrap and
 * never accept a native renderer or preparation role. */
[[nodiscard]] int gb_child_bootstrap(pid_t parent, struct gb_worker_header *header,
                                     uint8_t prefix[GB_WORKER_LIMIT_BYTES],
                                     struct gb_native_limits *native);
[[nodiscard]] int gb_child_source(int fd, uint8_t **bytes, size_t *size);
[[nodiscard]] int gb_child_parent(int argc, char **argv, pid_t *parent);

#endif
