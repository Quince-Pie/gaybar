#ifndef GAYBAR_IMAGE_PIXELS_PRIVATE_H
#define GAYBAR_IMAGE_PIXELS_PRIVATE_H
#include "pixels.h"
/* Directory metadata shares the image pool, including overlap during growth.
 * Successful allocation retains the pool; release returns both obligations. */
void *gb_pixel_pool_allocate(struct gb_pixel_pool *pool, size_t bytes, int *error);
void gb_pixel_pool_deallocate(struct gb_pixel_pool *pool, void *memory, size_t bytes);
bool gb_pixel_asset_in_pool(const struct gb_pixel_asset *asset, const struct gb_pixel_pool *pool);
/* Private single-representation decode target. Finish only after the decoder
 * reports success. All descriptor and mapping ownership stays with the upload. */
int gb_pixel_upload_plane(struct gb_pixel_pool *pool, uint32_t width, uint32_t height,
                          enum gb_pixel_order order, struct gb_pixel_asset **upload, void **pixels);
int gb_pixel_file_room(struct gb_pixel_pool *pool, uint64_t length, size_t *charge);
#endif
