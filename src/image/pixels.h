#ifndef GAYBAR_IMAGE_PIXELS_H
#define GAYBAR_IMAGE_PIXELS_H
#include "protocol/pixels.h"
#ifdef __cplusplus
extern "C" {
#endif

struct gb_pixel_pool;
struct gb_pixel_asset;
struct gb_pixel_pool_usage {
    size_t bytes, peak, limit;
    uint32_t files, file_limit;
};
/* One owner thread; explicit handoff is required before a different thread
 * changes leases. An immutable acquired asset can be read by other threads.
 * The pool survives its caller's release while uploads/assets retain it.
 * Charges include owner objects and page-rounded file mappings, excluding
 * kernel bookkeeping and allocator internals. Files have a separate bound. */
int gb_pixel_pool_create(struct gb_pixel_pool **out, size_t bytes, uint32_t files);
void gb_pixel_pool_release(struct gb_pixel_pool *pool);
struct gb_pixel_pool_usage gb_pixel_pool_usage(const struct gb_pixel_pool *pool);
/* Aggregate owners can reduce the next operation's ceiling after reserving
 * their other storage. Existing leases are never evicted; too small a limit
 * fails without change. This does not change the descriptor bound. */
int gb_pixel_pool_set_limit(struct gb_pixel_pool *pool, size_t bytes);
/* One borrowed observer, called when accounted bytes/files change. It only
 * enqueues owner work and must not reenter this pool. Registration notifies
 * immediately; detach before destroying its context, including when assets
 * outlive their producer. Reference-count-only changes do not notify. */
int gb_pixel_pool_observe(struct gb_pixel_pool *pool, void (*notify)(void *), void *context);
/* Reserve the complete upload before accepting bytes. The private memfd is
 * never exported writable. Each append copies at most its supplied span; an
 * overflow/empty append preserves the prior prefix. No arbitrary chunk size
 * or representation-count limit is introduced. */
int gb_pixel_upload_begin(struct gb_pixel_pool *pool, uint64_t length, struct gb_pixel_asset **out);
int gb_pixel_upload_append(struct gb_pixel_asset *upload, struct gb_bytes bytes);
void gb_pixel_upload_abort(struct gb_pixel_asset **upload);
/* Runs off the reactor: complete directory validation precedes sealing. The
 * uploader normalizes ARGB->RGBA while copying chunks; the matched two-pass
 * control performs that conversion here instead. Incomplete input returns EINPROGRESS without
 * consuming the upload. Once complete, success or failure consumes it; failure
 * preserves *out. The returned immutable asset retains its sealed FD/mapping. */
int gb_pixel_upload_finish(struct gb_pixel_asset **upload, struct gb_pixel_asset **out,
                           struct gb_pixel_error *error);
/* Full validation for transferred descriptors. Borrow fd for this call only.
 * The receiver retains its own CLOEXEC descriptor and read-only mapping.
 * Only canonical RGBA artifacts are accepted. Success preserves byte identity. */
int gb_pixel_asset_map(struct gb_pixel_pool *pool, int fd, struct gb_pixel_asset **out,
                       struct gb_pixel_error *error);
/* Native adoption boundary for the installed pixel preparation worker only.
 * Seals alone are not provenance. Checks file/header geometry in constant work
 * and adopts the producer's complete directory invariant. Never use for an
 * arbitrary descriptor; renderer-facing files use the full validator above. */
int gb_pixel_asset_map_trusted(struct gb_pixel_pool *pool, int fd, struct gb_pixel_asset **out,
                               struct gb_pixel_error *error);
void gb_pixel_asset_acquire(struct gb_pixel_asset *asset);
void gb_pixel_asset_release(struct gb_pixel_asset *asset);
const struct gb_pixel_family *gb_pixel_asset_family(const struct gb_pixel_asset *asset);
int gb_pixel_asset_fd(const struct gb_pixel_asset *asset);
size_t gb_pixel_asset_allocation(const struct gb_pixel_asset *asset);
#ifdef __cplusplus
}
#endif
#endif
