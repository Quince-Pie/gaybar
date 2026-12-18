#ifndef GAYBAR_IMAGE_DIRECTORY_H
#define GAYBAR_IMAGE_DIRECTORY_H
#include "media/decode.h"
#include "pixels.h"
struct gb_pixel_directory;
typedef uint64_t gb_pixel_handle;
/* Handles are local to this exact directory (the caller enforces its owner or
 * capability scope). Zero is invalid. Slot reuse advances its generation; an
 * exhausted slot is permanently retired. No handle can name replacement work.
 * Lookup is direct, with no hash/index allocation. The pool accounts for the
 * directory and simultaneous old/new slot capacity during growth. */
int gb_pixel_directory_create(struct gb_pixel_directory **out, struct gb_pixel_pool *pool);
void gb_pixel_directory_destroy(struct gb_pixel_directory **directory);
void gb_pixel_directory_set_sized_decoder(struct gb_pixel_directory *directory,
                                          gb_media_sized_decoder *decode_sized);
int gb_pixel_directory_append_theme_config(struct gb_pixel_directory *directory, uint64_t total_len,
                                           struct gb_bytes chunk);
/* Failure preserves caller outputs, all previous entries, capacity and free-list
 * order. The opaque asset must belong to this directory's pool. Transfer takes
 * one completed asset reference only on success; upload_begin reserves a new
 * incomplete asset. Both allocate a fresh handle. */
int gb_pixel_directory_put(struct gb_pixel_directory *directory, struct gb_pixel_asset *asset,
                           gb_pixel_handle *handle);
int gb_pixel_directory_begin(struct gb_pixel_directory *directory, uint64_t length,
                             gb_pixel_handle *handle);
int gb_pixel_directory_begin_encoded(struct gb_pixel_directory *directory, uint64_t length,
                                     gb_media_decoder *decode, gb_pixel_handle *handle);
int gb_pixel_directory_append(struct gb_pixel_directory *directory, gb_pixel_handle handle,
                              struct gb_bytes bytes);
/* Borrows only a completed asset until its directory entry is dropped/destroyed.
 * Acquire a reference to keep it after that boundary. Incomplete returns EAGAIN. */
int gb_pixel_directory_get(const struct gb_pixel_directory *directory, gb_pixel_handle handle,
                           struct gb_pixel_asset **out);
/* Incomplete input keeps the handle. Complete success/failure retires it;
 * success transfers the resulting asset. A failed finish preserves *out. */
int gb_pixel_directory_finish(struct gb_pixel_directory *directory, gb_pixel_handle handle,
                              struct gb_pixel_asset **out, struct gb_pixel_error *error);
int gb_pixel_directory_drop(struct gb_pixel_directory *directory, gb_pixel_handle handle);
/* Native proxy catalog. Reserves identity only, with no pixel allocation.
 * Binding a returned worker handle is one-shot. Promotion transfers a completed
 * asset reference only if both the local generation and exact remote handle
 * still match. Wrong/stale completions preserve the caller's asset ownership.
 * Dropping/draining a proxy entry does not contact its worker; the caller owns
 * that remote retirement obligation. */
int gb_pixel_directory_reserve(struct gb_pixel_directory *directory, gb_pixel_handle *handle);
int gb_pixel_directory_bind(struct gb_pixel_directory *directory, gb_pixel_handle handle,
                            gb_pixel_handle remote);
int gb_pixel_directory_remote(const struct gb_pixel_directory *directory, gb_pixel_handle handle,
                              gb_pixel_handle *remote);
int gb_pixel_directory_promote(struct gb_pixel_directory *directory, gb_pixel_handle handle,
                               gb_pixel_handle remote, struct gb_pixel_asset *asset);
/* Quiescent bounded retirement; no insertion or other mutation until complete.
 * Cursor starts at zero. Examines at most steps slots. 1 complete, 0 more.
 * A subsequent destroy of this empty directory does not repeat the slot scan. */
int gb_pixel_directory_drain(struct gb_pixel_directory *directory, uint32_t *cursor,
                             uint32_t steps);
uint32_t gb_pixel_directory_count(const struct gb_pixel_directory *directory);
#endif
