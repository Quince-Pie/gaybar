#ifndef GAYBAR_WALLPAPER_PROTOCOL_H
#define GAYBAR_WALLPAPER_PROTOCOL_H

#include "gpu/vulkan.h"
#include "material/material_boundary.h"
#include "source/content.h"
#include "wallpaper/image.h"
#include "wallpaper/renderer.h"
#include "wallpaper/transition.h"
#include "worker/wire.h"
#include <stddef.h>
#include <stdint.h>

enum gb_wall_gpu_op : uint32_t {
    GB_WALL_OP_INIT_DEVICE = 0x31495747u,        /* GWI1 */
    GB_WALL_OP_UPLOAD_FEEDBACK = 0x31465747u,    /* GWF1 */
    GB_WALL_OP_CREATE_OUTPUT = 0x314f5747u,      /* GWO1 */
    GB_WALL_OP_RESIZE_OUTPUT = 0x315a5747u,      /* GWZ1 */
    GB_WALL_OP_DROP_OUTPUT = 0x31445747u,        /* GWD1 */
    GB_WALL_OP_ALLOCATE_SLOT = 0x31415747u,      /* GWA1 */
    GB_WALL_OP_REJECT_SLOT = 0x314a5747u,        /* GWJ1 */
    GB_WALL_OP_CONFIRM_SLOT = 0x31435747u,       /* GWC1 */
    GB_WALL_OP_EXPORT_SYNC = 0x31535747u,        /* GWS1 */
    GB_WALL_OP_DROP_SLOT = 0x31585747u,          /* GWX1 */
    GB_WALL_OP_LOAD_WARM_MATERIAL = 0x314d5747u, /* GWM1 */
    GB_WALL_OP_STAGE_CURRENT = 0x31555747u,      /* GWU1 */
    GB_WALL_OP_PREPARE_STATIC = 0x31505747u,     /* GWP1 */
    GB_WALL_OP_PRESENT_STATIC = 0x33505747u,     /* GWP3 */
    GB_WALL_OP_PREPARE_TRANSITION = 0x33545747u, /* GWT3 */
    GB_WALL_OP_RENDER_STEP = 0x31525747u,        /* GWR1 */
    GB_WALL_OP_PROMOTE = 0x32505747u,            /* GWP2 */
    GB_WALL_OP_ABORT_TRANSITION = 0x31425747u,   /* GWB1 */
};

enum gb_wall_step_flags : uint32_t {
    GB_WALL_STEP_PLAIN_INCOMING = 1u << 0,
    GB_WALL_STEP_FIRST_BOOT = 1u << 1,
    GB_WALL_STEP_WRITE_PREVIEW = 1u << 2,
};

struct gb_wall_req_init_device {
    uint32_t op;
    uint32_t selector_bytes;
    char selector[256];
};
static_assert(sizeof(struct gb_wall_req_init_device) == 264);

struct gb_wall_req_feedback_prefix {
    uint32_t op;
    uint32_t reserved;
    uint64_t output_id;
    uint64_t generation;
};
static_assert(sizeof(struct gb_wall_req_feedback_prefix) == 24);

struct gb_wall_req_output {
    uint32_t op;
    uint32_t flags; /* bit 0: explicit_sync, bit 1: preview_readback */
    uint64_t output_id;
    uint32_t width;
    uint32_t height;
    double scale;
};
static_assert(sizeof(struct gb_wall_req_output) == 32);

struct gb_wall_req_slot {
    uint32_t op;
    uint32_t slot;
    uint64_t output_id;
    uint32_t sync_kind;
    uint32_t reserved;
};
static_assert(sizeof(struct gb_wall_req_slot) == 24);

struct gb_wall_req_material {
    uint32_t op;
    uint32_t requested_mask;
    uint32_t reload_cache;
    uint32_t reserved;
};
static_assert(sizeof(struct gb_wall_req_material) == 16);

struct gb_wall_req_image {
    uint32_t op;
    uint32_t slot;
    uint64_t output_id;
    uint64_t byte_size;
    int32_t width;
    int32_t height;
};
static_assert(sizeof(struct gb_wall_req_image) == 32);

struct gb_wall_req_transition {
    uint32_t op;
    uint8_t flags; /* current image, dark, active, color tint */
    uint8_t style, motion, reserved;
    uint64_t output_id;
    uint64_t byte_size;
    int32_t width;
    int32_t height;
    double scale;
    double origin[2];
    double direction[2];
    float tint_amount;
    uint8_t tint_srgb[4];
    uint64_t duration_ns;
};
static_assert(sizeof(struct gb_wall_req_transition) == 88);

struct gb_wall_req_render_step {
    uint32_t op;
    uint32_t slot;
    uint64_t output_id;
    uint32_t step_flags;
    uint32_t preview_frame_index;
    double progress;
    double scene_time;
    struct wm_backdrop_rect crop;
    uint32_t crop_slot, reserved;
};
static_assert(sizeof(struct gb_wall_req_render_step) == 64);

enum gb_wall_reply_kind : uint32_t {
    GB_WALL_REPLY_NONE = 0,
    GB_WALL_REPLY_DEVICE = 1,
    GB_WALL_REPLY_CANDIDATE = 2,
    GB_WALL_REPLY_MATERIAL = 3,
    GB_WALL_REPLY_STEP = 4,
};

struct gb_wall_gpu_reply {
    int32_t status;
    uint32_t op;
    uint32_t kind;
    uint32_t flags; /* bit 0: explicit_sync, bit 1: has_cache_file, bit 2: validation_active, bit 3:
                       noop */
    uint32_t selected_index;
    uint32_t max_image_dimension;
    uint32_t missing_material_mask;
    uint32_t ready_material_mask;
    uint32_t frame_status;
    int32_t damage[4];
    uint32_t pad0;
    uint64_t acquire_point;
    uint64_t release_point;
    uint64_t revision;
    uint64_t validation_errors;
    struct gb_gpu_image_info image;
};
static_assert(sizeof(struct gb_wall_gpu_reply) % 8 == 0);

enum : uint32_t {
    GB_WALL_REPLY_FLAG_EXPLICIT_SYNC = 1u << 0,
    GB_WALL_REPLY_FLAG_HAS_CACHE_FILE = 1u << 1,
    GB_WALL_REPLY_FLAG_VALIDATION = 1u << 2,
    GB_WALL_REPLY_FLAG_NOOP = 1u << 3,
    GB_WALL_REPLY_FLAG_CROP_DMABUF = 1u << 4,
    GB_WALL_GPU_MAX_INPUT = 65536u,
    GB_WALL_GPU_REPLY_WIRE = 4u + (uint32_t)sizeof(struct gb_wall_gpu_reply),
};

/* Ephemeral cache-miss image decode & plan resolution protocol (GB_WORKER_FILE_PREPARER) */
enum : uint32_t {
    GB_WALL_DECODE_MAGIC = 0x31445747u,        /* GWD1 */
    GB_WALL_PLAN_REQ_MAGIC = 0x4c505747u,      /* GWPL */
    GB_WALL_RESOLVED_PLAN_MAGIC = 0x32525747u, /* GWR2 */
    GB_WALL_PREP_MAX_INPUT = 4u * 1024u * 1024u,
};

struct gb_wall_plan_req {
    uint32_t magic;
    uint32_t raw_plan_bytes;
};
static_assert(sizeof(struct gb_wall_plan_req) == 8);

struct gb_wall_resolved_header {
    uint32_t magic;
    uint32_t total_bytes;
    uint32_t device_bytes;
    uint32_t output_count;
};
static_assert(sizeof(struct gb_wall_resolved_header) == 16);

struct gb_wall_resolved_output {
    uint64_t interval_ns;
    uint64_t duration_ns;
    uint32_t name_bytes;
    uint32_t item_count;
    uint8_t tint_srgb[4];
    uint8_t tint_present;
    uint8_t style;
    uint8_t appearance;
    uint8_t motion;
    uint8_t flags; /* bit 0: randomize, bit 1: gamemode, bit 2: transition_on */
    uint8_t pad[3];
    float tint_amount;
};
static_assert(sizeof(struct gb_wall_resolved_output) == 40);

struct gb_wall_resolved_item {
    uint64_t device;
    uint64_t inode;
    uint32_t path_bytes;
    uint8_t fit;
    uint8_t crop;
    uint8_t pad[2];
};
static_assert(sizeof(struct gb_wall_resolved_item) == 24);

struct gb_wall_decode_req {
    uint32_t magic;
    uint32_t width;
    uint32_t height;
    uint8_t fit;
    uint8_t crop;
    uint8_t pad[2];
};
static_assert(sizeof(struct gb_wall_decode_req) == 16);

struct gb_wall_decode_reply {
    int32_t status;
    uint32_t width;
    uint32_t height;
    uint8_t fit;
    uint8_t crop;
    uint8_t cache_backed;
    uint8_t cache_hit;
    struct gb_content_id captured;
    char error[128];
};
static_assert(sizeof(struct gb_wall_decode_reply) == 184);

enum : uint32_t {
    GB_WALL_DECODE_REPLY_WIRE = 4u + (uint32_t)sizeof(struct gb_wall_decode_reply),
};

#endif
