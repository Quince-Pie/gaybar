#ifndef GAYBAR_WALLPAPER_PLAN_H
#define GAYBAR_WALLPAPER_PLAN_H

#include "material/material_boundary.h"
#include "protocol/value.h"
#include "source/content.h"
#include "wallpaper/image.h"
#include "wallpaper/rng.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

struct gb_wall_source_id {
    dev_t device;
    ino_t inode;
};

struct gb_wall_item {
    char *filename;
    struct gb_wall_source_id source;
    enum gb_image_fit fit;
    enum gb_image_crop crop;
    uint64_t cached_size;
    int64_t mtime_sec;
    int64_t ctime_sec;
    uint32_t mtime_nsec;
    uint32_t ctime_nsec;
    struct gb_content_id cached_id;
    bool has_cached_id;
};

struct gb_wall_output_plan {
    char *output_name;
    struct gb_wall_item *items;
    size_t item_count, item_cap;
    uint64_t interval_ns, duration_ns;
    struct wm_tint tint;
    float tint_amount;
    uint8_t style, appearance, motion;
    bool randomize, gamemode, transition_on;
};

struct gb_wall_plan {
    char *device;
    struct gb_wall_output_plan *outputs;
    size_t output_count;
};

/* Producer APIs (linked into gaybar-wallpaper-decode where full codec/SVG probes live) */
[[nodiscard]] int gb_wall_plan_resolve(struct gb_bytes raw_plan, int dir_fd, bool allow_missing,
                                       struct gb_wall_plan **out);
[[nodiscard]] int gb_wall_preflight(struct gb_bytes raw_plan, int dir_fd, bool allow_missing);
[[nodiscard]] int gb_wall_plan_serialize_sealed(const struct gb_wall_plan *plan, int *out_fd);

/* Consumer APIs (pure C23, zero codec dependencies, linked into gaybar) */
[[nodiscard]] int gb_wall_plan_deserialize_fd(int fd, struct gb_wall_plan **out);
void gb_wall_plan_destroy(struct gb_wall_plan **plan);

const struct gb_wall_output_plan *gb_wall_plan_match_output(const struct gb_wall_plan *plan,
                                                            const char *output_name);
struct gb_wall_output_plan *gb_wall_plan_match_output_mut(struct gb_wall_plan *plan,
                                                          const char *output_name);
size_t gb_wall_plan_retain_occurrence(const struct gb_wall_item *old_items, size_t old_count,
                                      size_t old_index, const struct gb_wall_output_plan *next_out,
                                      struct gb_wall_rng *rng);
int gb_wall_receive_status(int fd);

#endif
