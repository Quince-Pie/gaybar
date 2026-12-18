#ifndef GAYBAR_APP_SCENE_RESOURCES_H
#define GAYBAR_APP_SCENE_RESOURCES_H
#include "image/pixels.h"
#include "system/epoch.h"

struct gb_scene_resources;
struct gb_scene_imports;
struct gb_pixel_transfer {
    uint64_t name;
    int fd; /* Borrowed through completion. A DROP has fd == -1. */
};
struct gb_scene_resource_stats {
    uint64_t loads, admitted_bytes, drops;
};
/* One native owner per renderer epoch. The byte ceiling covers this directory,
 * candidate relocation arrays and retained scene claims. Pixel owners and the
 * worker's independently enforced limits are accounted by their respective pools. */
int gb_scene_resources_create(struct gb_scene_resources **out, struct gb_epoch_allocator *epochs,
                              size_t budget);
size_t gb_scene_resources_bytes(const struct gb_scene_resources *resources);
struct gb_scene_resource_stats gb_scene_resources_stats(const struct gb_scene_resources *resources);
/* At most one builder at a time. Zero leaves succeed with a null plan.
 * Append in captured image-leaf order, including explicit nulls. A plan claims
 * each distinct asset once across all its leaves and representations. */
int gb_scene_imports_begin(struct gb_scene_resources *resources, uint64_t leaves,
                           struct gb_scene_imports **out);
int gb_scene_imports_append(struct gb_scene_imports *plan, struct gb_pixel_asset *asset);
/* Only a completed builder may lend its names. This is a read-only borrow for
 * the background serializer. Return it on the owner thread after thread handoff. */
const uint64_t *gb_scene_imports_names(const struct gb_scene_imports *plan, uint64_t *count);
void gb_scene_imports_encoded(struct gb_scene_imports *plan);
/* LOAD returns 1 with a command, 0 when ready, 2 when more local work remains.
 * Each step visits at most one distinct claim. DROP returns 1 with a command or
 * 0. Exactly one transfer may be outstanding across this epoch. */
int gb_scene_imports_load(struct gb_scene_imports *plan, uint32_t steps,
                          struct gb_pixel_transfer *transfer);
int gb_scene_resources_drop(struct gb_scene_resources *resources,
                            struct gb_pixel_transfer *transfer);
int gb_scene_resources_complete(struct gb_scene_resources *resources, uint64_t name, int status);
/* Release can cancel a partial builder or retire a complete plan. Progress
 * relinquishes distinct claims in bounded steps. A pending transfer keeps its
 * own asset alive until completion, including worker closure. */
void gb_scene_imports_release(struct gb_scene_imports **plan);
bool gb_scene_resources_progress(struct gb_scene_resources *resources, uint32_t steps);
/* After worker closure. Returns EBUSY while a plan or transfer is still lent. */
int gb_scene_resources_destroy(struct gb_scene_resources **resources);
#endif
