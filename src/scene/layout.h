#ifndef GAYBAR_SCENE_LAYOUT_H
#define GAYBAR_SCENE_LAYOUT_H

/*
 * Gaybar Native Layout Engine (`gb_layout_*`, C23)
 *
 * Zero-allocation lpx/sp120 demand algebra, compiled micro-op tape & PWL knot
 * schedules, incremental layout firewalls, iterative arbitrary-depth HFW DAG,
 * exact N/120 cumulative shared-edge snapping (runtime AVX-512 / AVX2 / NEON /
 * scalar + binary64 scale fallback), O(1) sp120 subpixel followers, dual
 * Wayland input/opaque region extraction, and sparse CSS extensions.
 */

#include "budget.h"
#include "protocol/scale.h"

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GB_LAYOUT_SP_PER_LPX 120
#define GB_LAYOUT_SCALE_1X 120
#define GB_LAYOUT_MAX_VARIANTS 4
#define GB_LAYOUT_MAX_DAMAGE_OUT 128
#define GB_LAYOUT_NO_NODE UINT64_MAX
#define GB_LAYOUT_UNBOUNDED_LPX INT32_C(10000000)
#define GB_LAYOUT_MAX_COORD_LPX INT32_C(8000000)
#define GB_LAYOUT_BASELINE_NONE 0
#define GB_LAYOUT_MAX_GRID_TRACKS 32u

typedef uint64_t gb_layout_node_id;

enum gb_layout_node_kind : uint8_t {
    GB_LAYOUT_KIND_CONTAINER = 0,
    GB_LAYOUT_KIND_BAR_TRIBAND = 1,
    GB_LAYOUT_KIND_VIEW_THAT_FITS = 2,
    GB_LAYOUT_KIND_LEAF_BOX = 3,
    GB_LAYOUT_KIND_LEAF_TEXT = 4,
};

enum gb_layout_band_role : uint8_t {
    GB_LAYOUT_BAND_NONE = 0,
    GB_LAYOUT_BAND_START = 1,
    GB_LAYOUT_BAND_CENTER = 2,
    GB_LAYOUT_BAND_END = 3,
};

enum gb_layout_axis : uint8_t {
    GB_LAYOUT_AXIS_ROW = 0,
    GB_LAYOUT_AXIS_COL = 1,
    GB_LAYOUT_AXIS_OVERLAY = 2,
    GB_LAYOUT_AXIS_GRID = 3,
    GB_LAYOUT_AXIS_FLOW = 4,
    GB_LAYOUT_AXIS_SCROLL = 5,
};

enum gb_layout_dir : uint8_t {
    GB_LAYOUT_DIR_LTR = 0,
    GB_LAYOUT_DIR_RTL = 1,
};

enum gb_layout_align : uint8_t {
    GB_LAYOUT_ALIGN_START = 0,
    GB_LAYOUT_ALIGN_CENTER = 1,
    GB_LAYOUT_ALIGN_END = 2,
    GB_LAYOUT_ALIGN_STRETCH = 3,
    GB_LAYOUT_ALIGN_BASELINE = 4,
    GB_LAYOUT_ALIGN_AUTO = 5,
};

enum gb_layout_justify : uint8_t {
    GB_LAYOUT_JUSTIFY_START = 0,
    GB_LAYOUT_JUSTIFY_CENTER = 1,
    GB_LAYOUT_JUSTIFY_END = 2,
    GB_LAYOUT_JUSTIFY_SPACE_BETWEEN = 3,
    GB_LAYOUT_JUSTIFY_SPACE_AROUND = 4,
    GB_LAYOUT_JUSTIFY_SPACE_EVENLY = 5,
    GB_LAYOUT_JUSTIFY_STRETCH = 6,
};

enum gb_layout_firewall : uint8_t {
    GB_LAYOUT_FW_NONE = 0,
    GB_LAYOUT_FW_FIXED = 1,
    GB_LAYOUT_FW_TABULAR = 2,
    GB_LAYOUT_FW_HYSTERESIS = 3,
    GB_LAYOUT_FW_ISOLATED = 4,
};

enum gb_layout_diag_code : uint8_t {
    GB_LAYOUT_DIAG_NONE = 0,
    GB_LAYOUT_DIAG_INVALID_HANDLE = 1,
    GB_LAYOUT_DIAG_INVALID_TOPOLOGY = 2,
    GB_LAYOUT_DIAG_SANITIZED_SPEC = 3,
    GB_LAYOUT_DIAG_QUARANTINED_MEASURE = 4,
    GB_LAYOUT_DIAG_CAPACITY_EXCEEDED = 5,
};

enum gb_layout_simd_tier : uint8_t {
    GB_LAYOUT_SIMD_SCALAR = 0,
    GB_LAYOUT_SIMD_AVX2 = 1,
    GB_LAYOUT_SIMD_AVX512 = 2,
    GB_LAYOUT_SIMD_NEON = 3,
};

enum : uint16_t {
    GB_LAYOUT_CSS_NONE = 0u,
    GB_LAYOUT_CSS_WRAP = 1u << 0,
    GB_LAYOUT_CSS_CLIP = 1u << 1,
    GB_LAYOUT_ELIDE_LAST_FIRST = 1u << 2,
    GB_LAYOUT_CSS_SEPARATE_GAPS = 1u << 3,
    GB_LAYOUT_CSS_SCROLL_X = 1u << 4,
    GB_LAYOUT_CSS_SCROLL_Y = 1u << 5,
    GB_LAYOUT_CSS_FLEX_OVERFLOW = 1u << 6,
    GB_LAYOUT_CSS_SCROLL_ROW = 1u << 7,
    GB_LAYOUT_CSS_EXPLICIT_W = 1u << 8,
    GB_LAYOUT_CSS_EXPLICIT_H = 1u << 9,
    GB_LAYOUT_CSS_EXPLICIT_MAX_W = 1u << 10,
    GB_LAYOUT_CSS_EXPLICIT_MAX_H = 1u << 11,
    GB_LAYOUT_CSS_OVERFLOW_HIDDEN_MIN = 1u << 12,
    GB_LAYOUT_CSS_VISIBLE_NO_CLIP = 1u << 13,
    GB_LAYOUT_CSS_BORDER_CLIP = 1u << 14,
    GB_LAYOUT_CSS_ELLIPSIS = 1u << 15,
};

enum gb_layout_len_unit : uint8_t {
    GB_LAYOUT_LEN_AUTO = 0,
    GB_LAYOUT_LEN_PX = 1,
    GB_LAYOUT_LEN_PERCENT = 2,
    GB_LAYOUT_LEN_MIN_CONTENT = 3,
    GB_LAYOUT_LEN_MAX_CONTENT = 4,
    GB_LAYOUT_LEN_NONE = 5,
};

enum gb_layout_len_slot : uint8_t {
    GB_LAYOUT_SLOT_WIDTH = 0,
    GB_LAYOUT_SLOT_HEIGHT = 1,
    GB_LAYOUT_SLOT_MIN_W = 2,
    GB_LAYOUT_SLOT_MIN_H = 3,
    GB_LAYOUT_SLOT_MAX_W = 4,
    GB_LAYOUT_SLOT_MAX_H = 5,
    GB_LAYOUT_SLOT_BASIS = 6,
    GB_LAYOUT_SLOT_PAD_T = 7,
    GB_LAYOUT_SLOT_PAD_R = 8,
    GB_LAYOUT_SLOT_PAD_B = 9,
    GB_LAYOUT_SLOT_PAD_L = 10,
    GB_LAYOUT_SLOT_MAR_T = 11,
    GB_LAYOUT_SLOT_MAR_R = 12,
    GB_LAYOUT_SLOT_MAR_B = 13,
    GB_LAYOUT_SLOT_MAR_L = 14,
    GB_LAYOUT_SLOT_COL_GAP = 15,
    GB_LAYOUT_SLOT_ROW_GAP = 16,
    GB_LAYOUT_SLOT_COUNT = 17,
};

struct gb_layout_css_lengths {
    double values[GB_LAYOUT_SLOT_COUNT];
    uint8_t units[GB_LAYOUT_SLOT_COUNT]; /* enum gb_layout_len_unit */
    double border[4];                    /* T, R, B, L px */
    double grow_f64;
    double shrink_f64;
    double scroll_f64[2];
    bool has_f64_weights;
    bool has_f64_scroll;
};

enum gb_layout_track_unit : uint8_t {
    GB_LAYOUT_TRACK_AUTO = 0,
    GB_LAYOUT_TRACK_PX = 1,
    GB_LAYOUT_TRACK_PERCENT = 2,
    GB_LAYOUT_TRACK_FR = 3,
    GB_LAYOUT_TRACK_MIN_CONTENT = 4,
    GB_LAYOUT_TRACK_MAX_CONTENT = 5,
};

struct gb_layout_track {
    double value;
    enum gb_layout_track_unit unit;
};

struct gb_layout_grid_tracks {
    uint16_t grid_cols;
    uint16_t grid_rows;
    uint8_t col_count;
    uint8_t row_count;
    struct gb_layout_track cols[GB_LAYOUT_MAX_GRID_TRACKS];
    struct gb_layout_track rows[GB_LAYOUT_MAX_GRID_TRACKS];
};

struct gb_layout_variant_step {
    int32_t main_lpx;
    int32_t cross_lpx;
    bool visible;
};

struct gb_layout_measure_out {
    int32_t min_w_sp;
    int32_t pref_w_sp;
    int32_t min_h_sp;
    int32_t pref_h_sp;
    int32_t baseline_sp;
};

struct gb_layout_measure_f64_out {
    double min_w;
    double pref_w;
    double max_w;
    double min_h;
    double pref_h;
    double max_h;
    double baseline_x;
    double baseline_y;
    bool has_baseline;
};

typedef void (*gb_layout_measure_fn)(void *user_ctx, gb_layout_node_id node_id, uint64_t user_data,
                                     int32_t avail_w_sp120, int32_t avail_h_sp120,
                                     struct gb_layout_measure_out *out);

typedef void (*gb_layout_measure_f64_fn)(void *user_ctx, gb_layout_node_id node_id,
                                         uint64_t user_data, double avail_w_lpx, double avail_h_lpx,
                                         struct gb_layout_measure_f64_out *out);

typedef int (*gb_layout_flex_alloc_fn)(void *user, const double *min_v, const double *pref_v,
                                       const double *max_v, const double *grow_v,
                                       const double *shrink_v, size_t count, double available,
                                       double *out_sizes);

struct gb_layout_alloc_hooks {
    size_t budget_bytes;                            /* 0 = unlimited */
    const struct gb_workspace_reclaimer *reclaimer; /* optional quota growth callback */
    /* Optional shared owner accounting (zero-initialized when unused). */
    size_t *shared_used_bytes;
    size_t *shared_peak_bytes;
    size_t *shared_budget_bytes;
    int *last_alloc_error;
    /* Optional exact IEEE-754 double flex solver helper (nullptr = built-in long double solver). */
    gb_layout_flex_alloc_fn flex_alloc_fn;
    void *flex_alloc_user;
};

struct gb_layout_node_spec {
    enum gb_layout_node_kind kind;
    enum gb_layout_band_role band;
    enum gb_layout_axis axis;
    enum gb_layout_dir dir;
    enum gb_layout_align align_cross;
    enum gb_layout_justify justify_main;
    enum gb_layout_firewall firewall;
    uint8_t grid_cols;
    bool visible;
    bool interactive;
    bool opaque;

    int16_t pad_l;
    int16_t pad_r;
    int16_t pad_t;
    int16_t pad_b;
    int16_t gap;
    int16_t corner_radius_lpx;

    int32_t min_w;
    int32_t pref_w;
    int32_t max_w;
    int32_t min_h;
    int32_t pref_h;
    int32_t max_h;

    float grow_weight;
    float shrink_weight;
    int16_t baseline_lpx;

    int16_t priority;
    int16_t hysteresis_lpx;
    uint8_t variant_count;
    struct gb_layout_variant_step variants[GB_LAYOUT_MAX_VARIANTS];

    uint16_t text_glyphs;
    uint8_t glyph_adv_lpx;
    uint8_t line_h_lpx;
    bool text_tabular;
    bool text_wrap;
    gb_layout_measure_fn measure_fn;
    void *measure_ctx;

    /* Optional sparse CSS & scene extensions (0 cost when left zero-initialized) */
    uint16_t css_flags;
    enum gb_layout_align align_self; /* 0 (START) only overrides if has_align_self is true */
    bool has_align_self;
    enum gb_layout_justify align_content;
    int16_t row_gap;
    int16_t col_gap;
    int16_t margin_l;
    int16_t margin_r;
    int16_t margin_t;
    int16_t margin_b;
    int32_t scroll_x_sp;
    int32_t scroll_y_sp;
    uint64_t user_data;

    /* Optional sparse extended CSS lengths, explicit multi-track grid & exact f64 measure
     * (nullptr = 0 allocation & 0 hot-path cost on standard scenes) */
    const struct gb_layout_css_lengths *css_len;
    const struct gb_layout_grid_tracks *grid_tracks;
    gb_layout_measure_f64_fn measure_f64_fn;
};

struct gb_layout_log_box {
    int32_t u0;
    int32_t v0;
    int32_t u1;
    int32_t v1;
};
static_assert(sizeof(struct gb_layout_log_box) == 16, "struct gb_layout_log_box must be 16B");

struct gb_layout_phys_box {
    int32_t x0;
    int32_t y0;
    int32_t x1;
    int32_t y1;
};
static_assert(sizeof(struct gb_layout_phys_box) == 16, "struct gb_layout_phys_box must be 16B");

struct gb_layout_damage_rect {
    int32_t x;
    int32_t y;
    int32_t w;
    int32_t h;
};

struct gb_layout_logical_rect {
    int32_t x;
    int32_t y;
    int32_t w;
    int32_t h;
};

struct gb_layout_node_out {
    struct gb_layout_phys_box phys;
    struct gb_layout_phys_box clip;
    int32_t baseline_py;
    int32_t avail_content_w_lpx;
    uint16_t visible_glyphs;
    uint8_t active_variant;
    bool visible;
    bool truncated;
};
static_assert(sizeof(struct gb_layout_node_out) == 48, "struct gb_layout_node_out must be 48B");

struct gb_layout_intrinsic_size {
    int32_t min_w_sp;
    int32_t pref_w_sp;
    int32_t min_h_sp;
    int32_t pref_h_sp;
    int32_t hfw_h_sp;
};

struct gb_layout_scroll_state {
    int32_t scroll_x_sp;
    int32_t scroll_y_sp;
    int32_t scroll_max_x_sp;
    int32_t scroll_max_y_sp;
};

struct gb_layout_f64_box {
    double x;
    double y;
    double width;
    double height;
    double padding[4]; /* T, R, B, L resolved (incl. border) */
    double baseline_x;
    double baseline_y;
    bool has_baseline;
    bool visible;
};

struct gb_layout_diag {
    enum gb_layout_diag_code code;
    gb_layout_node_id offending_id;
    bool repaired;
};

struct gb_layout_memory_stats {
    size_t sizeof_node_hot;
    size_t sizeof_node_cold;
    size_t sizeof_node_total;
    size_t payload_bytes;
    size_t retained_arena_bytes;
    size_t scratch_arena_bytes;
    size_t peak_total_bytes;
    size_t tracked_alloc_bytes;
    size_t hot_working_bytes;
    size_t hot_cache_lines;
    uint32_t widened_nodes;
};

struct gb_layout_frame_stats {
    uint32_t dirty_ancestors_visited;
    uint32_t containers_solved;
    uint32_t subtrees_skipped;
    uint32_t nodes_snapped;
    uint32_t damage_rects_emitted;
    bool firewall_contained;
};

struct gb_layout_ctx;

/* Exact mathematical floor((u_sp * s + 7200) / 14400) across full int32 domain */
static inline int32_t gb_layout_ref_snap_sp120(int32_t u_sp, int32_t scale_120)
{
    int32_t s = (scale_120 > 0) ? scale_120 : GB_LAYOUT_SCALE_1X;
    int64_t num = (int64_t)u_sp * (int64_t)s + INT64_C(7200);
    int64_t q = num / INT64_C(14400);
    int64_t r = num % INT64_C(14400);
    if (r < 0) {
        q -= 1;
    }
    if (q >= (int64_t)INT32_MAX) {
        return INT32_MAX;
    }
    if (q <= (int64_t)INT32_MIN) {
        return INT32_MIN;
    }
    return (int32_t)q;
}

static inline int32_t gb_layout_ref_snap_f64(int32_t u_sp, double scale_f64)
{
    double s = (isfinite(scale_f64) && scale_f64 > 0.0) ? scale_f64 : 1.0;
    double px = floor(((double)u_sp * s) / 120.0 + 0.5);
    if (px >= (double)INT32_MAX) {
        return INT32_MAX;
    }
    if (px <= (double)INT32_MIN) {
        return INT32_MIN;
    }
    return (int32_t)px;
}

static inline int32_t gb_layout_ref_wl_fixed_to_phys_px(int32_t wl_fixed_val, int32_t scale_120)
{
    int32_t s = (scale_120 > 0) ? scale_120 : GB_LAYOUT_SCALE_1X;
    int64_t num = (int64_t)wl_fixed_val * (int64_t)s + INT64_C(15360);
    int64_t q = num / INT64_C(30720);
    int64_t r = num % INT64_C(30720);
    if (r < 0) {
        q -= 1;
    }
    if (q >= (int64_t)INT32_MAX) {
        return INT32_MAX;
    }
    if (q <= (int64_t)INT32_MIN) {
        return INT32_MIN;
    }
    return (int32_t)q;
}

/* Lifecycle */
size_t gb_layout_arena_bytes_required(uint32_t max_nodes, uint32_t follower_slots);
struct gb_layout_ctx *gb_layout_init_in_buffer(void *aligned64_buf, size_t buf_bytes,
                                               uint32_t max_nodes);
struct gb_layout_ctx *gb_layout_create(uint32_t max_nodes);
struct gb_layout_ctx *gb_layout_create_with_hooks(uint32_t max_nodes,
                                                  const struct gb_layout_alloc_hooks *hooks);
void gb_layout_set_reclaimer(struct gb_layout_ctx *ctx,
                             const struct gb_workspace_reclaimer *reclaimer);
void gb_layout_destroy(struct gb_layout_ctx *ctx);
void gb_layout_reset(struct gb_layout_ctx *ctx);

/* Live Topology */
gb_layout_node_id gb_layout_add_node(struct gb_layout_ctx *ctx, gb_layout_node_id parent,
                                     const struct gb_layout_node_spec *spec);
gb_layout_node_id gb_layout_insert_child(struct gb_layout_ctx *ctx, gb_layout_node_id parent,
                                         uint32_t child_index,
                                         const struct gb_layout_node_spec *spec);
bool gb_layout_remove_node(struct gb_layout_ctx *ctx, gb_layout_node_id id);
bool gb_layout_reorder_children(struct gb_layout_ctx *ctx, gb_layout_node_id parent,
                                const gb_layout_node_id *new_order, uint32_t count);
bool gb_layout_is_node_alive(const struct gb_layout_ctx *ctx, gb_layout_node_id id);

/* Incremental Property Mutators */
bool gb_layout_mark_paint_dirty(struct gb_layout_ctx *ctx, gb_layout_node_id id);
bool gb_layout_set_pref_width_lpx(struct gb_layout_ctx *ctx, gb_layout_node_id id,
                                  int32_t new_pref_w_lpx, bool adjust_first_variant);
bool gb_layout_set_pref_height_lpx(struct gb_layout_ctx *ctx, gb_layout_node_id id,
                                   int32_t new_pref_h_lpx);
bool gb_layout_set_bounds_lpx(struct gb_layout_ctx *ctx, gb_layout_node_id id, int32_t min_w,
                              int32_t pref_w, int32_t max_w, int32_t min_h, int32_t pref_h,
                              int32_t max_h);
bool gb_layout_set_spacings(struct gb_layout_ctx *ctx, gb_layout_node_id id, int16_t pad_l,
                            int16_t pad_r, int16_t pad_t, int16_t pad_b, int16_t gap);
bool gb_layout_set_flags(struct gb_layout_ctx *ctx, gb_layout_node_id id, bool visible,
                         bool interactive, bool opaque);
bool gb_layout_set_corner_radius(struct gb_layout_ctx *ctx, gb_layout_node_id id,
                                 int16_t corner_radius_lpx);
bool gb_layout_set_scroll_sp120(struct gb_layout_ctx *ctx, gb_layout_node_id id,
                                int32_t scroll_x_sp, int32_t scroll_y_sp);
bool gb_layout_set_text_metrics(struct gb_layout_ctx *ctx, gb_layout_node_id id, uint16_t glyphs,
                                int32_t new_pref_w_lpx);
bool gb_layout_invalidate_measure(struct gb_layout_ctx *ctx, gb_layout_node_id id);
bool gb_layout_set_visible(struct gb_layout_ctx *ctx, gb_layout_node_id id, bool visible);
bool gb_layout_reset_firewall_state(struct gb_layout_ctx *ctx, gb_layout_node_id id);
bool gb_layout_set_user_data(struct gb_layout_ctx *ctx, gb_layout_node_id id, uint64_t user_data);
bool gb_layout_get_user_data(const struct gb_layout_ctx *ctx, gb_layout_node_id id,
                             uint64_t *out_user_data);
bool gb_layout_set_css_lengths(struct gb_layout_ctx *ctx, gb_layout_node_id id,
                               const struct gb_layout_css_lengths *css_len, uint16_t css_flags);

/* Layout Solve (exact N/120, binary64 override, and gb_raster_scale dispatch) */
bool gb_layout_solve_cold(struct gb_layout_ctx *ctx, int32_t root_w_lpx, int32_t root_h_lpx,
                          int32_t scale_120);
bool gb_layout_solve_incremental(struct gb_layout_ctx *ctx, int32_t root_w_lpx, int32_t root_h_lpx,
                                 int32_t scale_120);
bool gb_layout_solve_cold_f64(struct gb_layout_ctx *ctx, int32_t root_w_lpx, int32_t root_h_lpx,
                              double scale_f64);
bool gb_layout_solve_incremental_f64(struct gb_layout_ctx *ctx, int32_t root_w_lpx,
                                     int32_t root_h_lpx, double scale_f64);
bool gb_layout_solve_cold_scale(struct gb_layout_ctx *ctx, int32_t root_w_lpx, int32_t root_h_lpx,
                                gb_raster_scale scale);
bool gb_layout_solve_incremental_scale(struct gb_layout_ctx *ctx, int32_t root_w_lpx,
                                       int32_t root_h_lpx, gb_raster_scale scale);
bool gb_layout_solve_cold_ex(struct gb_layout_ctx *ctx, double root_w_lpx, double root_h_lpx,
                             gb_raster_scale scale);
bool gb_layout_solve_incremental_ex(struct gb_layout_ctx *ctx, double root_w_lpx, double root_h_lpx,
                                    gb_raster_scale scale);

/* O(1) Subpixel Follower Layer */
bool gb_layout_reserve_followers(struct gb_layout_ctx *ctx, uint32_t slots);
int32_t gb_layout_attach_follower_at(struct gb_layout_ctx *ctx, gb_layout_node_id target,
                                     uint32_t tau_usec, const struct gb_layout_log_box *origin);
int32_t gb_layout_attach_follower(struct gb_layout_ctx *ctx, gb_layout_node_id target_id,
                                  uint32_t tau_usec);
bool gb_layout_set_follower_tau(struct gb_layout_ctx *ctx, int32_t fid, uint32_t tau);
bool gb_layout_retach_follower(struct gb_layout_ctx *ctx, int32_t follower_id,
                               gb_layout_node_id new_target_id);
bool gb_layout_detach_follower(struct gb_layout_ctx *ctx, int32_t follower_id);
bool gb_layout_step_followers(struct gb_layout_ctx *ctx, uint32_t dt_usec, int32_t scale_120);
bool gb_layout_step_followers_f64(struct gb_layout_ctx *ctx, uint32_t dt_usec, double scale_f64);
bool gb_layout_step_followers_scale(struct gb_layout_ctx *ctx, uint32_t dt_usec,
                                    gb_raster_scale scale);
bool gb_layout_get_follower_phys(const struct gb_layout_ctx *ctx, int32_t follower_id,
                                 struct gb_layout_phys_box *out_phys);
bool gb_layout_get_follower_log_box(const struct gb_layout_ctx *ctx, int32_t follower_id,
                                    struct gb_layout_log_box *out_log);
bool gb_layout_followers_animating(const struct gb_layout_ctx *ctx);

/* Consumer Queries & Dual Wayland Regions */
uint32_t gb_layout_live_node_count(const struct gb_layout_ctx *ctx);
bool gb_layout_query_node(const struct gb_layout_ctx *ctx, gb_layout_node_id id,
                          struct gb_layout_node_out *out);
void gb_layout_query_nodes_batch(const struct gb_layout_ctx *ctx, const gb_layout_node_id *ids,
                                 struct gb_layout_node_out *outs, size_t count);
bool gb_layout_query_log_box(const struct gb_layout_ctx *ctx, gb_layout_node_id id,
                             struct gb_layout_log_box *out_box);
bool gb_layout_query_intrinsic_size(struct gb_layout_ctx *ctx, gb_layout_node_id id,
                                    int32_t avail_w_lpx, struct gb_layout_intrinsic_size *out_size);
bool gb_layout_query_scroll(const struct gb_layout_ctx *ctx, gb_layout_node_id id,
                            struct gb_layout_scroll_state *out_scroll);
bool gb_layout_query_f64_box(const struct gb_layout_ctx *ctx, gb_layout_node_id id,
                             struct gb_layout_f64_box *out_box);
bool gb_layout_query_scroll_f64(const struct gb_layout_ctx *ctx, gb_layout_node_id id,
                                double out_max[2]);
int gb_layout_last_solve_error(const struct gb_layout_ctx *ctx, gb_layout_node_id *out_node);
bool gb_layout_is_identity_dfs(const struct gb_layout_ctx *ctx);
const struct gb_layout_node_out *gb_layout_slot_outs(const struct gb_layout_ctx *ctx);

size_t gb_layout_read_damage_rects(const struct gb_layout_ctx *ctx,
                                   struct gb_layout_damage_rect *out_rects, size_t max_rects);
size_t gb_layout_extract_input_region_lpx(const struct gb_layout_ctx *ctx,
                                          struct gb_layout_logical_rect *out_rects,
                                          size_t max_rects);
size_t gb_layout_extract_opaque_region_lpx(const struct gb_layout_ctx *ctx,
                                           struct gb_layout_logical_rect *out_rects,
                                           size_t max_rects);
size_t gb_layout_extract_input_region_sp120(const struct gb_layout_ctx *ctx,
                                            struct gb_layout_log_box *out_rects, size_t max_rects);
size_t gb_layout_extract_opaque_region_sp120(const struct gb_layout_ctx *ctx,
                                             struct gb_layout_log_box *out_rects, size_t max_rects);
bool gb_layout_get_anchor_rect_lpx(const struct gb_layout_ctx *ctx, gb_layout_node_id id,
                                   struct gb_layout_logical_rect *out_rect);
gb_layout_node_id gb_layout_hit_test_px(struct gb_layout_ctx *ctx, int32_t px_x, int32_t px_y);
gb_layout_node_id gb_layout_hit_test_wl_fixed(struct gb_layout_ctx *ctx, int32_t wl_fixed_x,
                                              int32_t wl_fixed_y);

/* Diagnostics, Memory, Stats & SIMD Introspection */
uint32_t gb_layout_diag_count(const struct gb_layout_ctx *ctx);
struct gb_layout_diag gb_layout_last_diag(const struct gb_layout_ctx *ctx);
void gb_layout_query_memory(const struct gb_layout_ctx *ctx,
                            struct gb_layout_memory_stats *out_stats);
struct gb_layout_frame_stats gb_layout_last_frame_stats(const struct gb_layout_ctx *ctx);
enum gb_layout_simd_tier gb_layout_simd_tier(const struct gb_layout_ctx *ctx);
bool gb_layout_set_simd_tier(struct gb_layout_ctx *ctx, enum gb_layout_simd_tier tier);

#ifdef __cplusplus
}
#endif

#endif /* GAYBAR_SCENE_LAYOUT_H */
