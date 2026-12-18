#ifndef GAYBAR_GPU_CAPTURE_H
#define GAYBAR_GPU_CAPTURE_H
#include <stddef.h>
#include <stdint.h>
struct gb_gpu_capture_pool;
struct gb_gpu_capture;
struct gb_gpu_batch;
struct gb_gpu_piece;
struct gb_gpu_piece_view {
    const uint8_t *bytes;
    uint32_t length;
    int table_fd;
};
int gb_gpu_capture_pool_create(struct gb_gpu_capture_pool **out, size_t budget);
void gb_gpu_capture_pool_release(struct gb_gpu_capture_pool *pool);
size_t gb_gpu_capture_pool_bytes(const struct gb_gpu_capture_pool *pool);
int gb_gpu_capture_create(struct gb_gpu_capture **out, struct gb_gpu_capture_pool *pool,
                          uint32_t packet_bytes);
void gb_gpu_capture_destroy(struct gb_gpu_capture **capture);
/* Reactor side. Own the received FD on all paths. No table pages or GPU
 * driver state are touched here. Only the preparing owner reads the table.
 * Records are packed as events arrive, with independent FD lifetimes for
 * replacements and as many bounded packets as the aggregate budget admits. */
void gb_gpu_capture_table(struct gb_gpu_capture *c, int fd, uint32_t bytes);
void gb_gpu_capture_event(struct gb_gpu_capture *c, uint32_t kind, const void *data, size_t bytes);
void gb_gpu_capture_done(struct gb_gpu_capture *c);
uint64_t gb_gpu_capture_generation(const struct gb_gpu_capture *c);
int gb_gpu_capture_error(const struct gb_gpu_capture *c);
struct gb_gpu_batch *gb_gpu_capture_latest(const struct gb_gpu_capture *c);
void gb_gpu_batch_release(struct gb_gpu_batch *batch);
const struct gb_gpu_piece *gb_gpu_batch_first(const struct gb_gpu_batch *batch);
const struct gb_gpu_piece *gb_gpu_piece_next(const struct gb_gpu_piece *piece);
struct gb_gpu_piece_view gb_gpu_piece_view(const struct gb_gpu_piece *piece);
#endif
