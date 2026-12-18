#ifndef GAYBAR_SCENE_HIT_H
#define GAYBAR_SCENE_HIT_H
#include "paint.h"
#ifdef __cplusplus
extern "C" {
#endif
struct gb_hit_image;
enum gb_hit_index { GB_HIT_LINEAR, GB_HIT_ORDERED };
struct gb_hit_context {
    uint64_t scene, geometry, sources, boxes;
    double width, height;
};
int gb_hit_image_required(const struct gb_paint_frame *paint, enum gb_hit_index strategy,
                          size_t *bytes);
/* Same-host sealed artifact. Captures the producer-resolved HIT records in
 * reverse paint order. The optional balanced index groups contiguous paint ranges;
 * both strategies have identical half-open rectangle/topmost-source semantics.
 * No allocation or tree construction occurs during a query. Budget charges
 * page-rounded mapping and image metadata, excluding source owners, allocator
 * internals and fixed O(log SIZE_MAX) construction/query control storage.
 * Failure preserves out_fd. Caller retains paint throughout preparation. */
int gb_hit_image_prepare(int *out_fd, const struct gb_paint_frame *paint, uint64_t geometry,
                         enum gb_hit_index strategy, size_t budget);
/* Expected context binds the result to the requested render and view snapshot.
 * Complete bounds, source indexes and every index aggregate are validated before
 * publication. Borrows fd only during this call; a mapping retains its file.
 * out holds null or an owned image; success releases/replaces that ownership.
 * Failure preserves *out. The result can outlive all producer/renderer state. */
int gb_hit_image_map(struct gb_hit_image **out, int fd, const struct gb_hit_context *expected,
                     size_t budget);
/* Reuse a previous admission when the pinned sealed inode and context match.
 * out must contain null or a live owned reference on entry. */
int gb_hit_image_refresh(struct gb_hit_image **out, int fd, const struct gb_hit_context *expected,
                         size_t budget);
void gb_hit_image_acquire(struct gb_hit_image *image);
void gb_hit_image_release(struct gb_hit_image *image);
size_t gb_hit_image_allocation(const struct gb_hit_image *image);
/* Sparse, visible material boxes in paint order. Source indexes belong to the
 * captured presentation. Noninteractive material-only frames omit input planes. */
const struct gb_material_box *gb_hit_image_materials(const struct gb_hit_image *image,
                                                     uint32_t *count);
bool gb_hit_image_material_only(const struct gb_hit_image *image);
uint64_t gb_hit_image_count(const struct gb_hit_image *image);
/* 1 found (writes source), 0 miss (unchanged source), negative invalid query.
 * Source is the original view/layout source index, never a box ordinal. */
int gb_hit_image_query(const struct gb_hit_image *image, double x, double y, uint64_t *source);
/* Locate returns a physical box index. Target lookup preserves unclipped border
 * coordinates, resolved padding and hidden state, including empty or hidden
 * boxes which cannot be selected by a pointer query. Ancestor/reference box
 * ownership comes from the captured presentation's prepared box topology. */
int gb_hit_image_locate(const struct gb_hit_image *image, double x, double y, uint64_t *box);
struct gb_hit_target {
    uint64_t source;
    struct gb_geometry_box geometry;
};
int gb_hit_image_target(const struct gb_hit_image *image, uint64_t box, struct gb_hit_target *out);
struct gb_hit_scroll {
    uint64_t box, source;
    double max_x, max_y;
    uint32_t axes, pad;
};
uint64_t gb_hit_image_scroll_count(const struct gb_hit_image *image);
/* 1 = scrollable (populates *out), 0 = not scrollable, <0 = invalid args. */
int gb_hit_image_scroll(const struct gb_hit_image *image, uint64_t box, struct gb_hit_scroll *out);
int gb_hit_image_source_scroll(const struct gb_hit_image *image, uint64_t source,
                               struct gb_hit_scroll *out);
#ifdef __cplusplus
}
#endif
#endif
