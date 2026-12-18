#ifndef GAYBAR_GPU_POINTS_H
#define GAYBAR_GPU_POINTS_H
#include <stdint.h>
#include <sys/types.h>
struct gb_gpu_points {
    int drm, event;
    uint32_t acquire, release, bridge;
    uint64_t point;
};
int gb_gpu_points_open(struct gb_gpu_points *points, dev_t render_node);
void gb_gpu_points_close(struct gb_gpu_points *points);
int gb_gpu_points_export(struct gb_gpu_points *points, bool acquire, int *fd);
int gb_gpu_points_ready(struct gb_gpu_points *points);
int gb_gpu_points_previous(struct gb_gpu_points *points, int *sync_file);
int gb_gpu_points_release_event(struct gb_gpu_points *points, uint64_t point, int *event);
/* After publishing a real GPU fence, the binary bridge retains that exact
 * fence until previous() imports the next compositor release. */
int gb_gpu_points_completion(struct gb_gpu_points *points, int *sync_file);
/* Zero is successful completion, one is pending, negative is failure.
 * Optional timestamps are advisory; arbitrary fence-set widths stay valid. */
int gb_gpu_sync_status(int fd, uint64_t *timestamp);
int gb_gpu_points_publish(struct gb_gpu_points *points, int sync_file, uint64_t sequence,
                          bool notify_both);
int gb_gpu_points_arm_timeline(struct gb_gpu_points *points, uint64_t sequence, bool notify_both);
int gb_gpu_points_acquire_status(struct gb_gpu_points *points, uint64_t *timestamp);
#endif
