#ifndef GAYBAR_APP_ENCODER_H
#define GAYBAR_APP_ENCODER_H
#include "reactor/reactor.h"
#include "scene/presentation.h"
#include "scene_resources.h"
struct gb_image_encoder;
struct gb_encoded_scene {
    uint64_t scene, revision;
    int fd, error;
    struct gb_scene_image_error diagnostic;
    struct gb_presentation_snapshot *snapshot; /* Owned; returned even on failure. */
    struct gb_scene_imports *imports;          /* Owned. Release after the scene's last use. */
};
/* One bounded in-flight encoding job. Captured inputs are immutable; all
 * reference-count operations stay on the reactor owner thread. The worker only
 * borrows the snapshot and returns a sealed FD. Completion uses raw io_uring
 * READ on eventfd. Partial startup returns an owner to stop/drain/destroy. */
int gb_image_encoder_start(struct gb_image_encoder **out, struct gb_reactor *reactor,
                           uint64_t epoch);
int gb_image_encoder_submit(struct gb_image_encoder *encoder, uint64_t scene,
                            struct gb_presentation_snapshot *snapshot, size_t budget,
                            struct gb_scene_resources *resources, struct gb_bytes elements);
/* Attempt synchronous inline GSP2 patch encoding from active_snapshot to
 * snapshot, bypassing the background pthread and GSI4 memfd pipeline.
 * Reuses caller-owned *buf / *capacity (growing up to max_bytes on -ENOSPC).
 * Returns 0 on success (*out_length holds valid GSP2 bytes), -EXDEV if not
 * patch-eligible, -ENOSPC if the patch exceeds max_bytes, or < 0 on error. */
int gb_image_encoder_try_patch(uint64_t scene,
                               const struct gb_presentation_snapshot *active_snapshot,
                               const struct gb_presentation_snapshot *snapshot, uint32_t max_bytes,
                               uint8_t **buf, uint32_t *capacity, uint32_t *out_length);
int gb_image_encoder_progress(struct gb_image_encoder *encoder);
int gb_image_encoder_take(struct gb_image_encoder *encoder, struct gb_encoded_scene *result);
bool gb_image_encoder_busy(const struct gb_image_encoder *encoder);
bool gb_image_encoder_closed(const struct gb_image_encoder *encoder);
void gb_image_encoder_stop(struct gb_image_encoder *encoder);
int gb_image_encoder_destroy(struct gb_image_encoder **encoder);
#endif
