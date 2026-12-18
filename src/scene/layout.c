/*
 * Gaybar Native Layout Engine (`src/scene/layout.c`, C23)
 *
 * Portable, zero-recursion, multi-tier SIMD (AVX-512 / AVX2 / NEON / scalar)
 * implementation of the native layout architecture with sparse CSS extensions,
 * exact N/120 & binary64 scale snapping, and gaybar budget/fault compatibility.
 */

#include "layout.h"

#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdalign.h>
#include <stdckdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#if defined(__x86_64__)
#include <immintrin.h>
#elif defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#if defined(__clang__)
#define GB_LAYOUT_NOVECTOR _Pragma("clang loop vectorize(disable)")
#elif defined(__GNUC__) && __GNUC__ >= 14
#define GB_LAYOUT_NOVECTOR _Pragma("GCC novector")
#else
#define GB_LAYOUT_NOVECTOR
#endif

#define LY_INF_SP (INT32_C(17500000) * GB_LAYOUT_SP_PER_LPX)
#define LY_MAX_COORD_SP (GB_LAYOUT_MAX_COORD_LPX * GB_LAYOUT_SP_PER_LPX)
#define LY_LPX16_MAX UINT16_C(0xFFFD)
#define LY_LPX16_INF UINT16_C(0xFFFE)
#define LY_LPX16_WIDE UINT16_C(0xFFFF)
#define LY_NO_U16 UINT16_MAX
#define LY_NO_U32 UINT32_MAX
#define LY_KNOT_UNCACHED (UINT32_MAX - 1u)
#define LY_NO_RANK22 UINT32_C(0x003FFFFF)
#define LY_MAX_NODES_CAP UINT32_C(0x003FFFFE)
#define LY_WEIGHT_WIDE UINT8_C(255)
#define LY_PAD_WIDE UINT8_C(255)
#define LY_MEAS_WIDE UINT16_C(0x3FFF)
#define LY_ASC_NONE INT8_C(-1)
#define LY_ASC_WIDE INT8_C(126)
#define LY_REM_DMG_CAP 16u

enum : uint8_t {
    LY_FL_KIND_MASK = 0x07u,
    LY_FL_SPEC_VIS = 1u << 3,
    LY_FL_HAS_VAR = 1u << 4,
    LY_FL_HAS_HFW = 1u << 5,
    LY_FL_INTERACTIVE = 1u << 6,
    LY_FL_OPAQUE = 1u << 7,
};

enum : uint8_t {
    LY_META_FW_MASK = 0x07u,
    LY_META_EXPLICIT_W = 1u << 3,
    LY_META_HAS_WIDE = 1u << 4,
    LY_META_RTL = 1u << 5,
    LY_META_BAND_SHIFT = 6u,
};

enum : uint8_t {
    LY_ST_VIS = 1u << 0,
    LY_ST_VAR_SHIFT = 1u,
};

enum : uint8_t {
    LY_OPF_UNIT_CH = 1u << 0,
    LY_OPF_DRIVEN_BAND = 1u << 1,
    LY_OPF_RTL = 1u << 2,
    LY_OPF_BASELINE = 1u << 3,
    LY_OPF_LAST_JOINT = 1u << 4,
    LY_OPF_FAST_TRIBAR = 1u << 5,
    LY_OPF_SIMPLE_FIT = 1u << 6,
    LY_OPF_SMALL_BOX8 = 1u << 7,
};

enum : uint8_t {
    LY_EFL_FW_MASK = 0x07u,
    LY_EFL_EXPLICIT_W = 1u << 3,
    LY_EFL_HAS_VAR = 1u << 4,
    LY_EFL_VAR_MIN_ZERO = 1u << 5,
    LY_EFL_FIXED_ENV = 1u << 6,
    LY_EFL_FAST_OK = 1u << 7,
};

/* 16B Hot Sizing Record in integer lpx (4/CL; HAS_WIDE => wide_pool sp120) */
struct ly_hot_node {
    uint16_t min_w, pref_w, min_h, pref_h, max_w, max_h;
    uint8_t grow_enc, shrink_enc, flags, meta;
};
static_assert(sizeof(struct ly_hot_node) == 16, "struct ly_hot_node must be 16B");

/* 4B Per-Slot Fast Metadata */
struct ly_slot_fast4 {
    uint16_t val;     /* CONT: pad_l+pad_r (0..65534); TXT: glyphs */
    uint8_t aux;      /* CONT: grid_cols; TXT_CLIP: eff_adv_lpx */
    int8_t ascent_i8; /* -1=none, 0..125=lpx, 126=wide_pool */
};
static_assert(sizeof(struct ly_slot_fast4) == 4, "struct ly_slot_fast4 must be 4B");

/* 32B Per-Handle Cold Record (2/CL) */
struct ly_cold_node {
    uint32_t wide_idx;
    uint32_t var_idx;
    uint16_t spec_min_w, spec_pref_w, spec_max_w;
    uint16_t spec_min_h, spec_pref_h, spec_max_h;
    uint16_t fw_stable_w;
    int16_t priority;
    uint8_t corner_r_u8;
    uint8_t hyst_u8;
    union {
        struct {
            uint8_t pad_l, pad_r, pad_t, pad_b, gap;
            uint8_t layout_pack; /* 0..2: axis, 3..5: align_cross, 6..7: justify_main */
        } cont;
        struct {
            uint16_t text_glyphs;
            uint8_t glyph_adv_lpx;
            uint8_t line_h_lpx;
            uint16_t meas_flags; /* bit15: has_meas, bit14: wrap, 0..13: meas_idx (0x3FFF=wide) */
        } text;
    } u;
};
static_assert(sizeof(struct ly_cold_node) == 32, "struct ly_cold_node must be 32B");

/* 32B Compiled Container Micro-Op (2/CL) */
struct ly_cont_op {
    uint32_t slot;
    uint32_t subtree_end;
    uint32_t ch_off;
    uint32_t ch_pack; /* 0..23: ch_cnt, 24..26: axis, 27..29: align, 30..31: justify */
    uint32_t handle;  /* 0..23: handle, 24..31: smin_h8 */
    uint32_t pr_pack; /* 0..21: parent_rank, 22..23: kind, 24..31: op_flags */
    uint16_t knot_idx;
    uint8_t pad_l, pad_r, pad_t, pad_b, gap, grid_cols;
};
static_assert(sizeof(struct ly_cont_op) == 32, "struct ly_cont_op must be 32B");

/* 8B Hot Container Spec & Summary Stream */
struct ly_op_aux {
    uint16_t content_pref_lpx;
    uint16_t s_pref_w_lpx;
    uint16_t fw_stable_lpx;
    uint8_t s_min_w_u8;
    uint8_t eflags;
};
static_assert(sizeof(struct ly_op_aux) == 8, "struct ly_op_aux must be 8B");

struct ly_wide_env {
    int32_t hot_min_w, hot_pref_w, hot_max_w;
    int32_t hot_min_h, hot_pref_h, hot_max_h;
    int32_t spec_min_w, spec_pref_w, spec_max_w;
    int32_t spec_min_h, spec_pref_h, spec_max_h;
    int32_t fw_stable_w;
    int32_t corner_r_lpx;
    int32_t hyst_sp;
    int32_t ascent_sp;
    uint32_t grow_q8, shrink_q8;
    uint32_t meas_idx;
    int16_t pad_l, pad_r, pad_t, pad_b, gap, priority;
    uint32_t next_free;
};

struct ly_var_ext {
    int32_t main_sp[GB_LAYOUT_MAX_VARIANTS];
    int32_t cross_sp[GB_LAYOUT_MAX_VARIANTS];
    uint8_t vis_mask, variant_count, prev_variant, pad_;
    uint32_t next_free;
};

struct ly_meas_ext {
    gb_layout_measure_fn fn;
    void *ctx;
    uint32_t next_free, pad_;
};

/* Sparse demand-allocated CSS extension record (0 bytes/cycles on standard scenes) */
struct ly_css_ext {
    int32_t margin_l_sp, margin_r_sp, margin_t_sp, margin_b_sp;
    int32_t row_gap_sp, col_gap_sp;
    int32_t scroll_x_sp, scroll_y_sp;
    int32_t scroll_max_x_sp, scroll_max_y_sp;
    uint16_t css_flags;
    uint8_t align_self;    /* enum gb_layout_align; GB_LAYOUT_ALIGN_AUTO = inherit */
    uint8_t align_content; /* enum gb_layout_justify */
    uint8_t justify_ext;   /* full enum gb_layout_justify incl. AROUND/EVENLY */
    uint8_t pad_[3];
    uint32_t len_idx;  /* index into ext_state->len_pool, or LY_NO_U32 */
    uint32_t grid_idx; /* index into ext_state->grid_pool, or LY_NO_U32 */
    uint32_t next_free;
};

/* Demand-allocated sparse exact CSS lengths, intrinsic envelopes & resolved f64 outputs */
struct ly_css_len_ext {
    double val[GB_LAYOUT_SLOT_COUNT];
    uint8_t unit[GB_LAYOUT_SLOT_COUNT];
    uint8_t pad_[5];
    bool has_f64_weights;
    bool has_f64_scroll;
    double border[4]; /* T, R, B, L px */
    double grow_f64;
    double shrink_f64;
    double scroll_f64[2];
    gb_layout_measure_f64_fn measure_f64_fn;
    void *measure_f64_ctx;

    /* Sweep 1 intrinsic content (not including own padding) & firewall watermark */
    double intr_min_w, intr_pref_w, intr_max_w;
    double intr_min_h, intr_pref_h, intr_max_h;
    double intr_base_x, intr_base_y;
    double fw_stable_w_f64;
    bool has_intr_base;
    bool has_fw_f64;

    /* Sweep 2 resolved border-box, padding, margins, gaps, baseline & scroll_max */
    double res_pad[4];
    double res_mar[4];
    double res_gap[2];
    double res_x, res_y, res_w, res_h;
    double res_base_x, res_base_y;
    double scroll_max_f64[2];
    bool has_res_box;
    bool has_res_base;
    uint32_t next_free;
};

/* Demand-allocated sparse explicit multi-track grid descriptor (<= 32 tracks/axis) */
struct ly_grid_ext {
    uint16_t grid_cols;
    uint16_t grid_rows;
    uint8_t col_count;
    uint8_t row_count;
    uint8_t pad_[2];
    struct gb_layout_track cols[GB_LAYOUT_MAX_GRID_TRACKS];
    struct gb_layout_track rows[GB_LAYOUT_MAX_GRID_TRACKS];
    uint32_t next_free;
};

struct ly_hfw_f64_memo {
    uint64_t key_bits_w;
    uint64_t key_bits_pbw;
    uint64_t key_bits_pbh;
    uint32_t slot;
    uint32_t epoch;
    double out_h;
    double out_nat_h;
    double out_base_y;
    bool has_base;
};

struct ly_hfw_f64_frame {
    uint32_t u;
    uint32_t uh;
    uint32_t r;
    uint32_t ch_idx;
    uint32_t cnt;
    uint8_t mode; /* 0=VTF, 1=COL/SCROLL_COL, 2=WRAP_ROW, 3=GRID, 4=OVERLAY, 5=ROW, 6=SCROLL_ROW */
    bool unit_ch;
    bool got_base;
    bool is_wrap;
    double assigned_w;
    double parent_bw;
    double parent_bh;
    double inner_w;
    double inner_h_basis;
    double pad[4];
    double gap[2];
    double acc_h;
    double max_asc;
    double max_desc;
    double first_base_y;
    double cur_main;
    double line_h;
    double line_asc;
    double line_desc;
    uint32_t line_cnt;
    uint32_t vis_cnt;
    uint32_t pending_c;
    double pending_mt, pending_mb;
    double pending_cw;
    double pending_outer_m;
    uint8_t pending_align;
    uint32_t pending_row;
    uint32_t buf_off;
    uint32_t buf_len;
    uint32_t grid_cols;
    uint32_t grid_rows;
};

struct ly_clip_frame {
    uint32_t end_slot;
    struct gb_layout_phys_box clip;
};

struct ly_raw_alloc;
struct ly_ext_state {
    struct ly_css_len_ext *len_pool;
    uint32_t len_cap, len_used, len_free_head, active_len_count;
    struct ly_grid_ext *grid_pool;
    uint32_t grid_cap, grid_used, grid_free_head, active_grid_count;

    struct ly_hfw_f64_memo *hfw_memo;
    uint32_t hfw_memo_cap, hfw_epoch;
    struct ly_hfw_f64_frame *hfw_stk;
    uint32_t hfw_stk_cap;
    double *hfw_buf;
    uint32_t hfw_buf_cap;

    struct ly_clip_frame *clip_stk;
    uint32_t clip_stk_cap;

    double *tmp_d;
    uint32_t tmp_d_cap;
    uint32_t *tmp_u32;
    uint32_t tmp_u32_cap;
    double *track_scratch;
    uint32_t track_scratch_cap;
    uint8_t *flex_active;
    uint32_t flex_active_cap;

    double prev_req_w, prev_req_h;
    bool prev_req_valid;
    int last_solve_error;
    gb_layout_node_id last_error_node;

    void *self_raw_ptr;
    size_t self_raw_bytes;
    size_t self_bytes;
    void *len_raw_ptr;
    size_t len_raw_bytes, len_bytes;
    void *grid_raw_ptr;
    size_t grid_raw_bytes, grid_bytes;
    void *memo_raw_ptr;
    size_t memo_raw_bytes, memo_bytes;
    void *hstk_raw_ptr;
    size_t hstk_raw_bytes, hstk_bytes;
    void *hbuf_raw_ptr;
    size_t hbuf_raw_bytes, hbuf_bytes;
    void *cstk_raw_ptr;
    size_t cstk_raw_bytes, cstk_bytes;
    void *tmpd_raw_ptr;
    size_t tmpd_raw_bytes, tmpd_bytes;
    void *tmpu_raw_ptr;
    size_t tmpu_raw_bytes, tmpu_bytes;
    void *tscr_raw_ptr;
    size_t tscr_raw_bytes, tscr_bytes;
    void *fact_raw_ptr;
    size_t fact_raw_bytes, fact_bytes;
};

struct ly_knot_step {
    int32_t critical_w;
    uint16_t item_ord;
    uint8_t new_var; /* 255 = hidden */
    uint8_t real_var;
};
static_assert(sizeof(struct ly_knot_step) == 8, "struct ly_knot_step must be 8B");

struct ly_knot_plan {
    union {
        int32_t w_pref_total;
        uint32_t next_free;
    };
    int32_t elastic_room;
    int32_t no_clamp_deficit_t0;
    int32_t no_clamp_slack_grow;
    uint32_t sum_shrink_t0;
    uint32_t sum_grow_q8;
    uint32_t step_offset;
    uint32_t shed_ord_offset;
    uint32_t step_count; /* LY_NO_U32 => invalid; LY_KNOT_UNCACHED => uncached */
    uint32_t shed_count;
};
static_assert(sizeof(struct ly_knot_plan) == 40, "struct ly_knot_plan must be 40B");

struct ly_follower {
    gb_layout_node_id target_id;
    struct gb_layout_log_box cur_log;
    struct gb_layout_phys_box cur_phys;
    uint32_t tau_usec;
    bool initialized;
};
enum { LY_FOLLOWER_STRIDE = sizeof(struct ly_follower) + 2 * sizeof(uint32_t) };
static_assert(sizeof(struct ly_follower) == 48);
typedef uint32_t ly_item_ref;

struct ly_hfw_memo {
    uint32_t key;
    int32_t w_sp;
    int32_t h_sp;
};

struct ly_raw_alloc {
    void *raw;
    size_t raw_bytes;
};

struct ly_hfw_frame {
    uint32_t u;
    uint32_t r;
    uint32_t ch_idx;
    uint32_t cnt;
    uint32_t scratch_off;
    uint32_t scratch_len;
    int32_t assigned_w_sp;
    int32_t inner_w;
    int32_t pad_y;
    int32_t gap;
    int32_t row_gap;
    int32_t s_min_h, s_pref_h, s_max_h;
    int64_t acc_h;
    int32_t cur_u;
    int32_t line_h;
    uint32_t vis_or_col;
    uint32_t rows;
    int32_t pending_cw;
    int32_t pending_my;
    uint8_t mode; /* 0=VTF, 1=COL/SCROLL, 2=FLOW/WRAP_ROW, 3=GRID, 4=OVERLAY, 5=ROW */
    bool unit_ch;
};

struct gb_layout_ctx {
    /* Cache Line 0: Ultra-Hot Dispatch State (exact 64B) */
    uint32_t h_high_water;
    uint32_t s_high_water;
    uint32_t live_count;
    uint32_t max_nodes;
    uint32_t root_h;
    uint32_t num_containers;
    uint32_t ops_cap;
    uint32_t rank_words;
    uint32_t node_words;
    int32_t prev_root_w_sp;
    int32_t prev_root_h_sp;
    int32_t prev_scale_120;
    uint32_t active_hyst_count;
    uint32_t paint_dirty_count;
    uint32_t single_paint_h;
    uint32_t single_paint_s;

    /* Cache Line 1: Mode flags, scale_f64, generation epoch & SIMD tier */
    bool wide_ids;
    bool dense_uniform_gen;
    bool identity_dfs;
    bool schedule_baked;
    bool has_cold_solved;
    bool any_dirty;
    bool has_op_aux;
    bool last_op_was_follower;

    bool owns_arena;
    bool has_clip_or_scroll;
    bool prev_scale_is_f64;
    uint8_t simd_tier;
    uint16_t cur_gen_epoch;
    uint16_t max_used_gen;
    double prev_scale_f64;

    void *arena_base;
    struct ly_raw_alloc arena_raw;
    size_t arena_cap_bytes, scratch_bytes, ext_alloc_bytes;
    size_t tracked_alloc_bytes, budget_bytes;
    const struct gb_workspace_reclaimer *reclaimer;
    uint32_t free_h_head, free_s_head;
    uint32_t num_interactive, num_opaque;
    uint32_t hfw_epoch;
    bool topo_dirty_for_solve;
    bool has_visible_no_clip;

    /* 64B-Aligned DFS-Slot Hot & Unified 48B Consumer Streams */
    struct ly_hot_node *hot;
    struct gb_layout_log_box *log_box;
    struct gb_layout_node_out *slot_out;
    struct ly_slot_fast4 *slot_fast;
    uint8_t *cur_state;

    /* Compact Topology & Maps (9 isz streams) */
    uint16_t *h_gen;
    void *h_to_slot;
    void *slot_to_h;
    void *h_parent;
    void *h_first;
    void *h_last;
    void *h_next;
    void *h_child_cnt;
    void *slot_cont_rank;
    void *flat_children;

    struct ly_cold_node *cold;
    struct ly_wide_env *wide_pool;
    uint32_t wide_cap, wide_used, wide_free_head, active_wide_count, hot_wide_count;
    struct ly_var_ext *var_pool;
    uint32_t var_cap, var_used, var_free_head;
    struct ly_meas_ext *meas_pool;
    uint32_t meas_cap, meas_used, meas_free_head;
    struct ly_knot_plan *knot_pool;
    struct ly_knot_step *knot_steps;
    uint16_t *knot_shed_ord;
    uint32_t knot_cap, knot_used, knot_free_head;
    uint32_t knot_steps_cap, knot_steps_used;
    uint32_t knot_shed_cap, knot_shed_used;

    /* Lazy Sparse CSS Extensions, User Data & Iterative HFW Stack (0B when unused!) */
    uint32_t *h_css_idx;
    struct ly_css_ext *css_pool;
    uint32_t css_cap, css_used, css_free_head, active_css_count;
    uint64_t *h_user_data;
    struct ly_hfw_frame *hfw_stack;
    uint32_t hfw_stack_cap;

    /* Demand-grown overflow slabs (tracked via malloc/free wrapper) */
    struct ly_raw_alloc ext_wide_raw;
    size_t ext_wide_bytes;
    struct ly_raw_alloc ext_var_raw;
    size_t ext_var_bytes;
    struct ly_raw_alloc ext_meas_raw;
    size_t ext_meas_bytes;
    struct ly_raw_alloc ext_knot_raw;
    size_t ext_knot_bytes;
    struct ly_raw_alloc ext_ksteps_raw;
    size_t ext_ksteps_bytes;
    struct ly_raw_alloc ext_kshed_raw;
    size_t ext_kshed_bytes;
    struct ly_raw_alloc ext_tail_raw;
    size_t ext_tail_bytes;
    struct ly_raw_alloc ext_css_idx_raw;
    size_t ext_css_idx_bytes;
    struct ly_raw_alloc ext_css_pool_raw;
    size_t ext_css_pool_bytes;
    struct ly_raw_alloc ext_udata_raw;
    size_t ext_udata_bytes;
    struct ly_raw_alloc ext_hfw_stk_raw;
    size_t ext_hfw_stk_bytes;

    uint64_t *dirty_env_rank;
    uint64_t *dirty_layout_rank;
    uint64_t *paint_dirty_bits;
    uint64_t *interactive_bits;
    uint64_t *opaque_bits;

    /* Contiguous [ops | op_aux | scratch | hfw_memo] Tail Region */
    void *tail_region;
    size_t tail_region_bytes;
    struct ly_cont_op *ops;
    struct ly_op_aux *op_aux;

    uint32_t scratch_cap_nodes;
    uint32_t scratch_top;
    ly_item_ref *scratch_refs;
    int32_t *scratch_sz;
    void *scratch_ord;
    uint8_t *scratch_var;
    uint8_t *scratch_vvec;

    uint32_t pending_rem_count, damage_count, diag_total;
    struct gb_layout_diag last_diag_ev;
    struct gb_layout_frame_stats last_stats;
    struct gb_layout_damage_rect pending_rem_damage[LY_REM_DMG_CAP];
    struct gb_layout_damage_rect damage_out[GB_LAYOUT_MAX_DAMAGE_OUT];
    struct ly_follower *followers;
    uint32_t *follower_ranks, *follower_ids;
    uint32_t follower_count, follower_cap, follower_used, follower_free;
    struct ly_raw_alloc follower_raw;
    size_t follower_bytes;
    struct ly_hfw_memo *hfw_memo;
    size_t *shared_used_bytes;
    size_t *shared_peak_bytes;
    size_t *shared_budget_bytes;
    int *last_alloc_error;
    gb_layout_flex_alloc_fn flex_alloc_fn;
    void *flex_alloc_user;
    struct ly_ext_state *ext_state;
};

static inline uint32_t ly_op_cnt(const struct ly_cont_op *op)
{
    return op->ch_pack & 0x00FFFFFFu;
}
static inline uint32_t ly_op_handle(const struct ly_cont_op *op)
{
    return op->handle & 0x00FFFFFFu;
}
static inline uint8_t ly_op_smin_h8(const struct ly_cont_op *op)
{
    return (uint8_t)(op->handle >> 24u);
}
static inline enum gb_layout_axis ly_op_axis(const struct ly_cont_op *op)
{
    return (enum gb_layout_axis)((op->ch_pack >> 24u) & 7u);
}
static inline enum gb_layout_align ly_op_align(const struct ly_cont_op *op)
{
    return (enum gb_layout_align)((op->ch_pack >> 27u) & 7u);
}
static inline enum gb_layout_justify ly_op_just(const struct ly_cont_op *op)
{
    return (enum gb_layout_justify)(op->ch_pack >> 30u);
}
static inline uint32_t ly_op_prank(const struct ly_cont_op *op)
{
    uint32_t pr = op->pr_pack & LY_NO_RANK22;
    return (pr == LY_NO_RANK22) ? LY_NO_U32 : pr;
}
static inline enum gb_layout_node_kind ly_op_kind(const struct ly_cont_op *op)
{
    return (enum gb_layout_node_kind)((op->pr_pack >> 22u) & 3u);
}
static inline uint8_t ly_op_flags(const struct ly_cont_op *op)
{
    return (uint8_t)(op->pr_pack >> 24u);
}
static inline void ly_op_or_flags(struct ly_cont_op *op, uint8_t fl)
{
    op->pr_pack |= ((uint32_t)fl << 24u);
}
static inline void ly_op_bic_flags(struct ly_cont_op *op, uint8_t fl)
{
    op->pr_pack &= ~((uint32_t)fl << 24u);
}

static inline ly_item_ref ly_iref(uint32_t slot, uint8_t band)
{
    return (slot & UINT32_C(0x3FFFFFFF)) | ((uint32_t)(band & 3u) << 30u);
}
static inline uint32_t ly_iref_slot(ly_item_ref r)
{
    return r & UINT32_C(0x3FFFFFFF);
}
static inline uint8_t ly_iref_band(ly_item_ref r)
{
    return (uint8_t)(r >> 30u);
}

static inline void ly_bump_hfw_epoch(struct gb_layout_ctx *ctx)
{
    uint32_t e = (ctx->hfw_epoch + 1u) & 0x3FFFu;
    ctx->hfw_epoch = (e == 0u) ? 1u : e;
    if (ctx->ext_state != nullptr) {
        uint32_t next = ctx->ext_state->hfw_epoch + 1u;
        if (next == 0u) {
            next = 1u;
            if (ctx->ext_state->hfw_memo != nullptr) {
                memset(ctx->ext_state->hfw_memo, 0,
                       (size_t)ctx->ext_state->hfw_memo_cap * sizeof(struct ly_hfw_f64_memo));
            }
        }
        ctx->ext_state->hfw_epoch = next;
    }
}

static enum gb_layout_simd_tier ly_detect_simd_tier(void)
{
#if defined(__x86_64__)
    if (__builtin_cpu_supports("avx512f")) {
        return GB_LAYOUT_SIMD_AVX512;
    }
    if (__builtin_cpu_supports("avx2")) {
        return GB_LAYOUT_SIMD_AVX2;
    }
    return GB_LAYOUT_SIMD_SCALAR;
#elif defined(__aarch64__) && defined(__ARM_NEON)
    return GB_LAYOUT_SIMD_NEON;
#else
    return GB_LAYOUT_SIMD_SCALAR;
#endif
}

/* ========================================================================== *
 * Math, Snapping, Aligned Malloc Wrapper & Lossless Accessors                *
 * ========================================================================== */

static inline size_t ly_align64(size_t x)
{
    return (x + 63u) & ~(size_t)63u;
}
static inline size_t ly_align8(size_t x)
{
    return (x + 7u) & ~(size_t)7u;
}
static inline int32_t ly_min_i32(int32_t a, int32_t b)
{
    return (a < b) ? a : b;
}
static inline int32_t ly_max_i32(int32_t a, int32_t b)
{
    return (a > b) ? a : b;
}
static inline int32_t ly_clamp_i32(int32_t v, int32_t lo, int32_t hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}
static inline int32_t ly_sat_add_sp(int64_t a, int64_t b)
{
    int64_t s = a + b;
    return (s >= (int64_t)LY_INF_SP) ? LY_INF_SP
                                     : ((s <= -(int64_t)LY_INF_SP) ? -LY_INF_SP : (int32_t)s);
}
static inline int32_t ly_lpx_to_sp(int32_t lpx)
{
    if (lpx <= 0) {
        return 0;
    }
    int64_t sp = (int64_t)lpx * (int64_t)GB_LAYOUT_SP_PER_LPX;
    return (sp >= (int64_t)LY_INF_SP) ? LY_INF_SP : (int32_t)sp;
}
static inline int32_t ly_signed_lpx_to_sp(int32_t lpx)
{
    int64_t sp = (int64_t)lpx * (int64_t)GB_LAYOUT_SP_PER_LPX;
    if (sp >= (int64_t)LY_INF_SP) {
        return LY_INF_SP;
    }
    if (sp <= -(int64_t)LY_INF_SP) {
        return -LY_INF_SP;
    }
    return (int32_t)sp;
}
static inline uint32_t ly_div120_u32(uint32_t u)
{
    return (uint32_t)(((uint64_t)u * UINT64_C(0x88888889)) >> 38u);
}
static inline int32_t ly_floor_div120(int32_t u)
{
    return (u >= 0) ? (int32_t)ly_div120_u32((uint32_t)u)
                    : -((int32_t)ly_div120_u32((uint32_t)(-(int64_t)u + 119)));
}
static inline int32_t ly_ceil_div120(int32_t u)
{
    return (u >= 0) ? (int32_t)ly_div120_u32((uint32_t)u + 119u)
                    : -((int32_t)ly_div120_u32((uint32_t)(-(int64_t)u)));
}
static inline int32_t ly_f64_to_i32_clamped(double v)
{
    if (!isfinite(v)) {
        return 0;
    }
    if (v >= (double)INT32_MAX) {
        return INT32_MAX;
    }
    if (v <= (double)INT32_MIN) {
        return INT32_MIN;
    }
    return (int32_t)v;
}
static inline int32_t ly_snap_sp120(int32_t u, int32_t scale_120)
{
    if (__builtin_expect(((uint32_t)u + 4194304u) <= 8388608u && ((uint32_t)scale_120 - 1u) < 480u,
                         1)) {
        uint32_t num = (uint32_t)(u * scale_120) + 2016007200u;
        uint32_t q = (uint32_t)(((uint64_t)num * UINT64_C(0x91a2b3c5)) >> 45u);
        return (int32_t)q - 140000;
    }
    return gb_layout_ref_snap_sp120(u, scale_120);
}
static inline int32_t ly_snap_active(const struct gb_layout_ctx *ctx, int32_t u, int32_t scale_120)
{
    if (__builtin_expect(!ctx->prev_scale_is_f64, 1)) {
        return ly_snap_sp120(u, scale_120);
    }
    return gb_layout_ref_snap_f64(u, ctx->prev_scale_f64);
}

static inline uint32_t ly_idx_get(const void *arr, bool wide, uint32_t i)
{
    if (__builtin_expect(!wide, 1)) {
        uint16_t v = ((const uint16_t *)arr)[i];
        return (v == LY_NO_U16) ? LY_NO_U32 : (uint32_t)v;
    }
    return ((const uint32_t *)arr)[i];
}
static inline void ly_idx_set(void *arr, bool wide, uint32_t i, uint32_t val)
{
    if (__builtin_expect(!wide, 1)) {
        ((uint16_t *)arr)[i] = (val == LY_NO_U32) ? LY_NO_U16 : (uint16_t)val;
    } else {
        ((uint32_t *)arr)[i] = val;
    }
}

static inline enum gb_layout_node_kind ly_hot_kind(const struct ly_hot_node *h)
{
    return (enum gb_layout_node_kind)(h->flags & LY_FL_KIND_MASK);
}
static inline bool ly_is_container_kind(enum gb_layout_node_kind k)
{
    return (uint8_t)k <= (uint8_t)GB_LAYOUT_KIND_VIEW_THAT_FITS;
}
static inline gb_layout_node_id ly_make_handle(uint16_t gen, uint32_t h)
{
    return ((uint64_t)gen << 32u) | (uint64_t)h;
}
static inline void ly_bit_set(uint64_t *bits, uint32_t idx)
{
    bits[idx >> 6u] |= (UINT64_C(1) << (idx & 63u));
}
static inline void ly_bit_clr(uint64_t *bits, uint32_t idx)
{
    bits[idx >> 6u] &= ~(UINT64_C(1) << (idx & 63u));
}
static inline bool ly_bit_test(const uint64_t *bits, uint32_t idx)
{
    return ((bits[idx >> 6u] >> (idx & 63u)) & UINT64_C(1)) != 0u;
}

static inline void ly_record_diag(struct gb_layout_ctx *ctx, enum gb_layout_diag_code code,
                                  gb_layout_node_id id, bool repaired)
{
    if (ctx != nullptr) {
        ctx->diag_total++;
        ctx->last_diag_ev =
            (struct gb_layout_diag){.code = code, .offending_id = id, .repaired = repaired};
    }
}

static inline bool ly_check_handle(const struct gb_layout_ctx *ctx, gb_layout_node_id id,
                                   uint32_t *out_h, uint32_t *out_s)
{
    if (__builtin_expect(ctx == nullptr, 0)) {
        return false;
    }
    if (__builtin_expect(ctx->dense_uniform_gen && !ctx->wide_ids, 1)) {
        uint64_t idx = id - ((uint64_t)ctx->cur_gen_epoch << 32u);
        if (__builtin_expect(idx < (uint64_t)ctx->h_high_water, 1)) {
            uint32_t h = (uint32_t)idx;
            uint16_t s = ((const uint16_t *)ctx->h_to_slot)[h];
            if (__builtin_expect(s != LY_NO_U16, 1)) {
                if (out_h != nullptr) {
                    *out_h = h;
                }
                if (out_s != nullptr) {
                    *out_s = (uint32_t)s;
                }
                return true;
            }
        }
        return false;
    }
    if (id == GB_LAYOUT_NO_NODE) {
        return false;
    }
    uint32_t h = (uint32_t)(id & UINT64_C(0xFFFFFFFF));
    uint32_t g = (uint32_t)(id >> 32u);
    if (__builtin_expect(g == 0u || h >= ctx->h_high_water || (uint32_t)ctx->h_gen[h] != g, 0)) {
        return false;
    }
    uint32_t s = ly_idx_get(ctx->h_to_slot, ctx->wide_ids, h);
    if (__builtin_expect(s == LY_NO_U32, 0)) {
        return false;
    }
    if (out_h != nullptr) {
        *out_h = h;
    }
    if (out_s != nullptr) {
        *out_s = s;
    }
    return true;
}

static inline bool ly_resolve_mut(struct gb_layout_ctx *ctx, gb_layout_node_id id, uint32_t *out_h,
                                  uint32_t *out_s)
{
    if (__builtin_expect(!ly_check_handle(ctx, id, out_h, out_s), 0)) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_INVALID_HANDLE, id, false);
        return false;
    }
    return true;
}

static inline uint32_t ly_slot_h(const struct gb_layout_ctx *c, uint32_t s)
{
    return ly_idx_get(c->slot_to_h, c->wide_ids, s);
}
static inline uint32_t ly_slot_rank(const struct gb_layout_ctx *c, uint32_t s)
{
    return ly_idx_get(c->slot_cont_rank, c->wide_ids, s);
}
static inline uint32_t ly_fch_get(const struct gb_layout_ctx *c, uint32_t off)
{
    return __builtin_expect(!c->wide_ids, 1) ? (uint32_t)((const uint16_t *)c->flat_children)[off]
                                             : ((const uint32_t *)c->flat_children)[off];
}

static inline const struct ly_css_ext *ly_css_get_h(const struct gb_layout_ctx *c, uint32_t h)
{
    if (__builtin_expect(c->active_css_count == 0u || c->h_css_idx == nullptr, 1)) {
        return nullptr;
    }
    uint32_t ci = c->h_css_idx[h];
    return (ci != LY_NO_U32) ? &c->css_pool[ci] : nullptr;
}

static inline const struct ly_css_ext *ly_css_get_s(const struct gb_layout_ctx *c, uint32_t s)
{
    if (__builtin_expect(c->active_css_count == 0u || c->h_css_idx == nullptr, 1)) {
        return nullptr;
    }
    uint32_t ci = c->h_css_idx[ly_slot_h(c, s)];
    return (ci != LY_NO_U32) ? &c->css_pool[ci] : nullptr;
}

static inline struct ly_css_len_ext *ly_css_len_get_h(const struct gb_layout_ctx *c, uint32_t h)
{
    if (__builtin_expect(c->ext_state == nullptr || c->ext_state->active_len_count == 0u ||
                             c->h_css_idx == nullptr,
                         1)) {
        return nullptr;
    }
    uint32_t ci = c->h_css_idx[h];
    if (ci == LY_NO_U32) {
        return nullptr;
    }
    uint32_t li = c->css_pool[ci].len_idx;
    return (li != LY_NO_U32) ? &c->ext_state->len_pool[li] : nullptr;
}

static inline struct ly_css_len_ext *ly_css_len_get_s(const struct gb_layout_ctx *c, uint32_t s)
{
    if (__builtin_expect(c->ext_state == nullptr || c->ext_state->active_len_count == 0u ||
                             c->h_css_idx == nullptr,
                         1)) {
        return nullptr;
    }
    return ly_css_len_get_h(c, ly_slot_h(c, s));
}

static inline const struct ly_grid_ext *ly_grid_get_h(const struct gb_layout_ctx *c, uint32_t h)
{
    if (__builtin_expect(c->ext_state == nullptr || c->ext_state->active_grid_count == 0u ||
                             c->h_css_idx == nullptr,
                         1)) {
        return nullptr;
    }
    uint32_t ci = c->h_css_idx[h];
    if (ci == LY_NO_U32) {
        return nullptr;
    }
    uint32_t gi = c->css_pool[ci].grid_idx;
    return (gi != LY_NO_U32) ? &c->ext_state->grid_pool[gi] : nullptr;
}

static inline bool ly_has_css_ext_engine(const struct gb_layout_ctx *c)
{
    return (c->ext_state != nullptr) &&
           (c->ext_state->active_len_count > 0u || c->ext_state->active_grid_count > 0u);
}

static inline bool ly_op_needs_css_f64(const struct gb_layout_ctx *ctx, const struct ly_cont_op *op,
                                       uint32_t uh, uint32_t u, uint32_t cnt, bool unit_ch)
{
    if (__builtin_expect(ctx->ext_state == nullptr || (ctx->ext_state->active_len_count == 0u &&
                                                       ctx->ext_state->active_grid_count == 0u),
                         1)) {
        return false;
    }
    const struct ly_css_ext *ce_u = ly_css_get_h(ctx, uh);
    if (ce_u != nullptr && (ce_u->len_idx != LY_NO_U32 || ce_u->grid_idx != LY_NO_U32)) {
        return true;
    }
    for (uint32_t i = 0u; i < cnt; ++i) {
        uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
        const struct ly_css_ext *cce = ly_css_get_s(ctx, c);
        if (cce != nullptr && (cce->len_idx != LY_NO_U32 || cce->grid_idx != LY_NO_U32)) {
            return true;
        }
    }
    return false;
}

static inline int ly_alloc_err_code(const struct gb_layout_ctx *c)
{
    return (c != nullptr && c->last_alloc_error != nullptr && *c->last_alloc_error != 0)
               ? *c->last_alloc_error
               : -ENOMEM;
}

static inline int32_t ly_f64_to_sp120(double lpx)
{
    if (!isfinite(lpx)) {
        return 0;
    }
    double scaled = lpx * (double)GB_LAYOUT_SP_PER_LPX;
    if (scaled >= (double)INT32_MAX) {
        return INT32_MAX;
    }
    if (scaled <= (double)INT32_MIN) {
        return INT32_MIN;
    }
    return (int32_t)llround(scaled);
}

static inline void ly_set_solve_error(struct gb_layout_ctx *c, int err, uint32_t h)
{
    if (c->ext_state != nullptr && c->ext_state->last_solve_error == 0) {
        c->ext_state->last_solve_error = err;
        c->ext_state->last_error_node = (h != LY_NO_U32 && h < c->max_nodes)
                                            ? ly_make_handle(c->h_gen[h], h)
                                            : GB_LAYOUT_NO_NODE;
    }
}

static inline void ly_child_margins_s(const struct gb_layout_ctx *c, uint32_t s, int32_t *ml,
                                      int32_t *mr, int32_t *mt, int32_t *mb)
{
    const struct ly_css_ext *ce = ly_css_get_s(c, s);
    if (__builtin_expect(ce == nullptr, 1)) {
        *ml = 0;
        *mr = 0;
        *mt = 0;
        *mb = 0;
        return;
    }
    *ml = ce->margin_l_sp;
    *mr = ce->margin_r_sp;
    *mt = ce->margin_t_sp;
    *mb = ce->margin_b_sp;
}

static inline enum gb_layout_align ly_child_align_s(const struct gb_layout_ctx *c, uint32_t s,
                                                    enum gb_layout_align parent_align)
{
    const struct ly_css_ext *ce = ly_css_get_s(c, s);
    if (__builtin_expect(ce == nullptr || ce->align_self == (uint8_t)GB_LAYOUT_ALIGN_AUTO, 1)) {
        return parent_align;
    }
    return (enum gb_layout_align)ce->align_self;
}

static inline bool ly_should_stretch_s(const struct gb_layout_ctx *c, uint32_t s,
                                       enum gb_layout_align eff_a, bool check_h)
{
    if (eff_a != GB_LAYOUT_ALIGN_STRETCH) {
        return false;
    }
    if (__builtin_expect(c->active_css_count > 0u, 0)) {
        const struct ly_css_ext *ce = ly_css_get_s(c, s);
        if (ce != nullptr && (ce->css_flags & (check_h ? GB_LAYOUT_CSS_EXPLICIT_H
                                                       : GB_LAYOUT_CSS_EXPLICIT_W)) != 0u) {
            return false;
        }
    }
    return true;
}

static inline bool ly_sp_to_lpx16(int32_t sp, uint16_t *out_u16)
{
    if (sp < 0) {
        return false;
    }
    if (sp >= LY_INF_SP) {
        *out_u16 = LY_LPX16_INF;
        return true;
    }
    if ((uint32_t)sp > (uint32_t)LY_LPX16_MAX * (uint32_t)GB_LAYOUT_SP_PER_LPX) {
        return false;
    }
    uint32_t q = ly_div120_u32((uint32_t)sp);
    if (q * (uint32_t)GB_LAYOUT_SP_PER_LPX != (uint32_t)sp) {
        return false;
    }
    *out_u16 = (uint16_t)q;
    return true;
}

static inline int32_t ly_lpx16_to_sp(uint16_t v)
{
    return (v == LY_LPX16_INF) ? LY_INF_SP : ((int32_t)v * GB_LAYOUT_SP_PER_LPX);
}
static inline uint16_t ly_sp_clamp_lpx16(int32_t sp, bool allow_inf)
{
    if (sp <= 0) {
        return 0u;
    }
    if (allow_inf && sp >= LY_INF_SP) {
        return LY_LPX16_INF;
    }
    int32_t lpx = sp / GB_LAYOUT_SP_PER_LPX;
    return (lpx > (int32_t)LY_LPX16_MAX) ? LY_LPX16_MAX : (uint16_t)lpx;
}

/* 64B-aligned malloc/free wrapper honoring gaybar budgets & --wrap=malloc/free */
static void *ly_alloc64_raw(size_t aligned_bytes, size_t *budget_io,
                            const struct gb_workspace_reclaimer *reclaimer, size_t *tracked_io,
                            size_t *shared_used_io, size_t *shared_peak_io,
                            size_t *shared_budget_io, int *last_err_out,
                            struct ly_raw_alloc *out_raw)
{
    size_t raw_bytes = 0u;
    if (ckd_add(&raw_bytes, aligned_bytes, (size_t)64u)) {
        if (last_err_out != nullptr) {
            *last_err_out = -EOVERFLOW;
        }
        return nullptr;
    }
    if (shared_budget_io != nullptr) {
        size_t need = 0u;
        size_t cur = (shared_used_io != nullptr) ? *shared_used_io
                                                 : ((tracked_io != nullptr) ? *tracked_io : 0u);
        if (ckd_add(&need, cur, raw_bytes)) {
            if (last_err_out != nullptr) {
                *last_err_out = -EOVERFLOW;
            }
            return nullptr;
        }
        if (gb_workspace_grow(reclaimer, need, shared_budget_io) != 0) {
            if (last_err_out != nullptr) {
                *last_err_out = -ENOSPC;
            }
            return nullptr;
        }
    } else if (budget_io != nullptr && *budget_io > 0u) {
        size_t need = 0u;
        size_t cur = (tracked_io != nullptr) ? *tracked_io : 0u;
        if (ckd_add(&need, cur, raw_bytes)) {
            if (last_err_out != nullptr) {
                *last_err_out = -EOVERFLOW;
            }
            return nullptr;
        }
        if (gb_workspace_grow(reclaimer, need, budget_io) != 0) {
            if (last_err_out != nullptr) {
                *last_err_out = -ENOSPC;
            }
            return nullptr;
        }
    }
    void *raw = malloc(raw_bytes);
    if (raw == nullptr) {
        if (last_err_out != nullptr) {
            *last_err_out = -ENOMEM;
        }
        return nullptr;
    }
    if (tracked_io != nullptr) {
        *tracked_io += raw_bytes;
    }
    if (shared_used_io != nullptr) {
        *shared_used_io += raw_bytes;
        if (shared_peak_io != nullptr && *shared_used_io > *shared_peak_io) {
            *shared_peak_io = *shared_used_io;
        }
    }
    out_raw->raw = raw;
    out_raw->raw_bytes = raw_bytes;
    uint8_t *base = raw;
    size_t pad = (64u - ((uintptr_t)base & 63u)) & 63u;
    return base + pad;
}

static inline void *ly_alloc64_ctx(struct gb_layout_ctx *c, size_t aligned_bytes,
                                   struct ly_raw_alloc *out_raw)
{
    return ly_alloc64_raw(aligned_bytes, &c->budget_bytes, c->reclaimer, &c->tracked_alloc_bytes,
                          c->shared_used_bytes, c->shared_peak_bytes, c->shared_budget_bytes,
                          c->last_alloc_error, out_raw);
}

static void ly_free64_raw(struct gb_layout_ctx *ctx, struct ly_raw_alloc *raw_rec)
{
    if (raw_rec->raw != nullptr) {
        size_t sz = raw_rec->raw_bytes;
        free(raw_rec->raw);
        if (ctx != nullptr) {
            if (ctx->tracked_alloc_bytes >= sz) {
                ctx->tracked_alloc_bytes -= sz;
            }
            if (ctx->shared_used_bytes != nullptr && *ctx->shared_used_bytes >= sz) {
                *ctx->shared_used_bytes -= sz;
            }
        }
        raw_rec->raw = nullptr;
        raw_rec->raw_bytes = 0u;
    }
}

static bool ly_grow_pool_buf(struct gb_layout_ctx *c, void **pool_ptr, uint32_t *cap_ptr,
                             uint32_t used_cnt, uint32_t min_needed, uint32_t max_cap,
                             size_t elem_sz, struct ly_raw_alloc *ext_raw_ptr,
                             size_t *ext_bytes_ptr)
{
    if (!c->owns_arena || min_needed > max_cap) {
        return false;
    }
    size_t new_cap = (size_t)(*cap_ptr) * 2u;
    if (new_cap < 32u) {
        new_cap = 32u;
    }
    if (new_cap < (size_t)min_needed) {
        new_cap = (size_t)min_needed;
    }
    if (new_cap > (size_t)max_cap) {
        new_cap = (size_t)max_cap;
    }
    size_t raw_sz = 0u;
    if (ckd_mul(&raw_sz, new_cap, elem_sz)) {
        return false;
    }
    size_t alloc_sz = ly_align64(raw_sz);
    struct ly_raw_alloc nraw = {0};
    void *nbuf = ly_alloc64_ctx(c, alloc_sz, &nraw);
    if (nbuf == nullptr) {
        return false;
    }
    if (used_cnt > 0u && *pool_ptr != nullptr) {
        memcpy(nbuf, *pool_ptr, (size_t)used_cnt * elem_sz);
    }
    if (ext_raw_ptr->raw != nullptr) {
        ly_free64_raw(c, ext_raw_ptr);
        c->ext_alloc_bytes -= *ext_bytes_ptr;
    }
    *ext_raw_ptr = nraw;
    *ext_bytes_ptr = alloc_sz;
    c->ext_alloc_bytes += alloc_sz;
    *pool_ptr = nbuf;
    *cap_ptr = (uint32_t)new_cap;
    return true;
}

static uint32_t ly_ensure_wide(struct gb_layout_ctx *c, uint32_t h, uint32_t s)
{
    uint32_t widx = c->cold[h].wide_idx;
    if (widx != LY_NO_U32) {
        return widx;
    }
    if (c->wide_free_head != LY_NO_U32) {
        widx = c->wide_free_head;
        c->wide_free_head = c->wide_pool[widx].next_free;
    } else {
        if (c->wide_used >= c->wide_cap &&
            !ly_grow_pool_buf(c, (void **)&c->wide_pool, &c->wide_cap, c->wide_used,
                              c->wide_used + 1u, c->max_nodes, sizeof(struct ly_wide_env),
                              &c->ext_wide_raw, &c->ext_wide_bytes)) {
            return LY_NO_U32;
        }
        widx = c->wide_used++;
    }
    struct ly_wide_env *we = &c->wide_pool[widx];
    const struct ly_hot_node *hn = &c->hot[s];
    const struct ly_cold_node *cb = &c->cold[h];
    we->hot_min_w = ly_lpx16_to_sp(hn->min_w);
    we->hot_pref_w = ly_lpx16_to_sp(hn->pref_w);
    we->hot_max_w = ly_lpx16_to_sp(hn->max_w);
    we->hot_min_h = ly_lpx16_to_sp(hn->min_h);
    we->hot_pref_h = ly_lpx16_to_sp(hn->pref_h);
    we->hot_max_h = ly_lpx16_to_sp(hn->max_h);
    we->spec_min_w = (cb->spec_min_w <= LY_LPX16_INF) ? ly_lpx16_to_sp(cb->spec_min_w) : 0;
    we->spec_pref_w = (cb->spec_pref_w <= LY_LPX16_INF) ? ly_lpx16_to_sp(cb->spec_pref_w) : 0;
    we->spec_max_w = (cb->spec_max_w <= LY_LPX16_INF) ? ly_lpx16_to_sp(cb->spec_max_w) : LY_INF_SP;
    we->spec_min_h = (cb->spec_min_h <= LY_LPX16_INF) ? ly_lpx16_to_sp(cb->spec_min_h) : 0;
    we->spec_pref_h = (cb->spec_pref_h <= LY_LPX16_INF) ? ly_lpx16_to_sp(cb->spec_pref_h) : 0;
    we->spec_max_h = (cb->spec_max_h <= LY_LPX16_INF) ? ly_lpx16_to_sp(cb->spec_max_h) : LY_INF_SP;
    we->fw_stable_w = (cb->fw_stable_w <= LY_LPX16_INF) ? ly_lpx16_to_sp(cb->fw_stable_w) : 0;
    we->corner_r_lpx = (int32_t)cb->corner_r_u8;
    we->hyst_sp = (int32_t)cb->hyst_u8 * GB_LAYOUT_SP_PER_LPX;
    int8_t al = c->slot_fast[s].ascent_i8;
    we->ascent_sp = (al < 0) ? INT32_MIN : ((int32_t)al * GB_LAYOUT_SP_PER_LPX);
    we->grow_q8 = (uint32_t)hn->grow_enc << 4u;
    we->shrink_q8 = (uint32_t)hn->shrink_enc << 4u;
    we->meas_idx = LY_NO_U32;
    we->priority = cb->priority;
    if (ly_is_container_kind(ly_hot_kind(hn))) {
        we->pad_l = cb->u.cont.pad_l;
        we->pad_r = cb->u.cont.pad_r;
        we->pad_t = cb->u.cont.pad_t;
        we->pad_b = cb->u.cont.pad_b;
        we->gap = cb->u.cont.gap;
    } else {
        we->pad_l = we->pad_r = we->pad_t = we->pad_b = we->gap = 0;
    }
    we->next_free = LY_NO_U32;
    c->cold[h].wide_idx = widx;
    c->active_wide_count++;
    return widx;
}

static inline int32_t ly_min_w_s(const struct gb_layout_ctx *c, uint32_t s)
{
    const struct ly_hot_node *h = &c->hot[s];
    if (__builtin_expect((h->meta & LY_META_HAS_WIDE) == 0u, 1)) {
        return (int32_t)h->min_w * GB_LAYOUT_SP_PER_LPX;
    }
    uint32_t wi = c->cold[ly_slot_h(c, s)].wide_idx;
    return (wi != LY_NO_U32) ? c->wide_pool[wi].hot_min_w
                             : ((int32_t)h->min_w * GB_LAYOUT_SP_PER_LPX);
}
static inline int32_t ly_pref_w_s(const struct gb_layout_ctx *c, uint32_t s)
{
    const struct ly_hot_node *h = &c->hot[s];
    if (__builtin_expect((h->meta & LY_META_HAS_WIDE) == 0u, 1)) {
        return (int32_t)h->pref_w * GB_LAYOUT_SP_PER_LPX;
    }
    uint32_t wi = c->cold[ly_slot_h(c, s)].wide_idx;
    return (wi != LY_NO_U32) ? c->wide_pool[wi].hot_pref_w
                             : ((int32_t)h->pref_w * GB_LAYOUT_SP_PER_LPX);
}
static inline int32_t ly_max_w_s(const struct gb_layout_ctx *c, uint32_t s)
{
    const struct ly_hot_node *h = &c->hot[s];
    if (__builtin_expect((h->meta & LY_META_HAS_WIDE) == 0u, 1)) {
        return ly_lpx16_to_sp(h->max_w);
    }
    uint32_t wi = c->cold[ly_slot_h(c, s)].wide_idx;
    return (wi != LY_NO_U32) ? c->wide_pool[wi].hot_max_w : ly_lpx16_to_sp(h->max_w);
}
static inline int32_t ly_min_h_s(const struct gb_layout_ctx *c, uint32_t s)
{
    const struct ly_hot_node *h = &c->hot[s];
    if (__builtin_expect((h->meta & LY_META_HAS_WIDE) == 0u, 1)) {
        return (int32_t)h->min_h * GB_LAYOUT_SP_PER_LPX;
    }
    uint32_t wi = c->cold[ly_slot_h(c, s)].wide_idx;
    return (wi != LY_NO_U32) ? c->wide_pool[wi].hot_min_h
                             : ((int32_t)h->min_h * GB_LAYOUT_SP_PER_LPX);
}
static inline int32_t ly_pref_h_s(const struct gb_layout_ctx *c, uint32_t s)
{
    const struct ly_hot_node *h = &c->hot[s];
    if (__builtin_expect((h->meta & LY_META_HAS_WIDE) == 0u, 1)) {
        return (int32_t)h->pref_h * GB_LAYOUT_SP_PER_LPX;
    }
    uint32_t wi = c->cold[ly_slot_h(c, s)].wide_idx;
    return (wi != LY_NO_U32) ? c->wide_pool[wi].hot_pref_h
                             : ((int32_t)h->pref_h * GB_LAYOUT_SP_PER_LPX);
}
static inline int32_t ly_max_h_s(const struct gb_layout_ctx *c, uint32_t s)
{
    const struct ly_hot_node *h = &c->hot[s];
    if (__builtin_expect((h->meta & LY_META_HAS_WIDE) == 0u, 1)) {
        return ly_lpx16_to_sp(h->max_h);
    }
    uint32_t wi = c->cold[ly_slot_h(c, s)].wide_idx;
    return (wi != LY_NO_U32) ? c->wide_pool[wi].hot_max_h : ly_lpx16_to_sp(h->max_h);
}

static inline uint32_t ly_grow_q8_s(const struct gb_layout_ctx *c, uint32_t s)
{
    uint8_t g = c->hot[s].grow_enc;
    if (__builtin_expect(g < LY_WEIGHT_WIDE, 1)) {
        return (uint32_t)g << 4u;
    }
    uint32_t wi = c->cold[ly_slot_h(c, s)].wide_idx;
    return (wi != LY_NO_U32) ? c->wide_pool[wi].grow_q8 : ((uint32_t)(LY_WEIGHT_WIDE - 1u) << 4u);
}
static inline uint32_t ly_shrink_q8_s(const struct gb_layout_ctx *c, uint32_t s)
{
    uint8_t sw = c->hot[s].shrink_enc;
    if (__builtin_expect(sw < LY_WEIGHT_WIDE, 1)) {
        return (uint32_t)sw << 4u;
    }
    uint32_t wi = c->cold[ly_slot_h(c, s)].wide_idx;
    return (wi != LY_NO_U32) ? c->wide_pool[wi].shrink_q8 : ((uint32_t)(LY_WEIGHT_WIDE - 1u) << 4u);
}

static inline int32_t ly_spec_min_w_h(const struct gb_layout_ctx *c, uint32_t h)
{
    uint16_t v = c->cold[h].spec_min_w;
    if (__builtin_expect(v <= LY_LPX16_INF, 1)) {
        return ly_lpx16_to_sp(v);
    }
    uint32_t wi = c->cold[h].wide_idx;
    return (wi != LY_NO_U32) ? c->wide_pool[wi].spec_min_w
                             : ((int32_t)LY_LPX16_MAX * GB_LAYOUT_SP_PER_LPX);
}
static inline int32_t ly_spec_pref_w_h(const struct gb_layout_ctx *c, uint32_t h)
{
    uint16_t v = c->cold[h].spec_pref_w;
    if (__builtin_expect(v <= LY_LPX16_INF, 1)) {
        return ly_lpx16_to_sp(v);
    }
    uint32_t wi = c->cold[h].wide_idx;
    return (wi != LY_NO_U32) ? c->wide_pool[wi].spec_pref_w
                             : ((int32_t)LY_LPX16_MAX * GB_LAYOUT_SP_PER_LPX);
}
static inline int32_t ly_spec_max_w_h(const struct gb_layout_ctx *c, uint32_t h)
{
    uint16_t v = c->cold[h].spec_max_w;
    if (__builtin_expect(v <= LY_LPX16_INF, 1)) {
        return ly_lpx16_to_sp(v);
    }
    uint32_t wi = c->cold[h].wide_idx;
    return (wi != LY_NO_U32) ? c->wide_pool[wi].spec_max_w : LY_INF_SP;
}
static inline int32_t ly_spec_min_h_h(const struct gb_layout_ctx *c, uint32_t h)
{
    uint16_t v = c->cold[h].spec_min_h;
    if (__builtin_expect(v <= LY_LPX16_INF, 1)) {
        return ly_lpx16_to_sp(v);
    }
    uint32_t wi = c->cold[h].wide_idx;
    return (wi != LY_NO_U32) ? c->wide_pool[wi].spec_min_h
                             : ((int32_t)LY_LPX16_MAX * GB_LAYOUT_SP_PER_LPX);
}
static inline int32_t ly_spec_pref_h_h(const struct gb_layout_ctx *c, uint32_t h)
{
    uint16_t v = c->cold[h].spec_pref_h;
    if (__builtin_expect(v <= LY_LPX16_INF, 1)) {
        return ly_lpx16_to_sp(v);
    }
    uint32_t wi = c->cold[h].wide_idx;
    return (wi != LY_NO_U32) ? c->wide_pool[wi].spec_pref_h
                             : ((int32_t)LY_LPX16_MAX * GB_LAYOUT_SP_PER_LPX);
}
static inline int32_t ly_spec_max_h_h(const struct gb_layout_ctx *c, uint32_t h)
{
    uint16_t v = c->cold[h].spec_max_h;
    if (__builtin_expect(v <= LY_LPX16_INF, 1)) {
        return ly_lpx16_to_sp(v);
    }
    uint32_t wi = c->cold[h].wide_idx;
    return (wi != LY_NO_U32) ? c->wide_pool[wi].spec_max_h : LY_INF_SP;
}
static inline int32_t ly_fw_stable_h(const struct gb_layout_ctx *c, uint32_t h)
{
    uint16_t v = c->cold[h].fw_stable_w;
    if (__builtin_expect(v <= LY_LPX16_INF, 1)) {
        return ly_lpx16_to_sp(v);
    }
    uint32_t wi = c->cold[h].wide_idx;
    return (wi != LY_NO_U32) ? c->wide_pool[wi].fw_stable_w
                             : ((int32_t)LY_LPX16_MAX * GB_LAYOUT_SP_PER_LPX);
}
static inline int32_t ly_hyst_sp_h(const struct gb_layout_ctx *c, uint32_t h)
{
    uint8_t u = c->cold[h].hyst_u8;
    if (__builtin_expect(u < 255u, 1)) {
        return (int32_t)u * GB_LAYOUT_SP_PER_LPX;
    }
    uint32_t wi = c->cold[h].wide_idx;
    return (wi != LY_NO_U32) ? c->wide_pool[wi].hyst_sp : (254 * GB_LAYOUT_SP_PER_LPX);
}
static inline int32_t ly_corner_r_lpx_h(const struct gb_layout_ctx *c, uint32_t h)
{
    uint8_t u = c->cold[h].corner_r_u8;
    if (__builtin_expect(u < 255u, 1)) {
        return (int32_t)u;
    }
    uint32_t wi = c->cold[h].wide_idx;
    return (wi != LY_NO_U32) ? c->wide_pool[wi].corner_r_lpx : 254;
}
static inline int16_t ly_prio_h(const struct gb_layout_ctx *c, uint32_t h)
{
    return c->cold[h].priority;
}
static inline int32_t ly_ascent_sp_s(const struct gb_layout_ctx *c, uint32_t s)
{
    int8_t al = c->slot_fast[s].ascent_i8;
    if (__builtin_expect(al < 0, 1)) {
        return INT32_MIN;
    }
    if (__builtin_expect(al < LY_ASC_WIDE, 1)) {
        return (int32_t)al * GB_LAYOUT_SP_PER_LPX;
    }
    uint32_t wi = c->cold[ly_slot_h(c, s)].wide_idx;
    return (wi != LY_NO_U32) ? c->wide_pool[wi].ascent_sp
                             : ((int32_t)(LY_ASC_WIDE - 1) * GB_LAYOUT_SP_PER_LPX);
}

static inline void ly_set_ascent_sp(struct gb_layout_ctx *c, uint32_t h, uint32_t s, int32_t asc_sp)
{
    if (asc_sp == INT32_MIN || asc_sp <= 0) {
        c->slot_fast[s].ascent_i8 = LY_ASC_NONE;
        if (c->cold[h].wide_idx != LY_NO_U32) {
            c->wide_pool[c->cold[h].wide_idx].ascent_sp = INT32_MIN;
        }
        return;
    }
    int32_t lpx = asc_sp / GB_LAYOUT_SP_PER_LPX;
    if (lpx >= 0 && lpx < LY_ASC_WIDE && lpx * GB_LAYOUT_SP_PER_LPX == asc_sp) {
        c->slot_fast[s].ascent_i8 = (int8_t)lpx;
        if (c->cold[h].wide_idx != LY_NO_U32) {
            c->wide_pool[c->cold[h].wide_idx].ascent_sp = asc_sp;
        }
    } else {
        uint32_t widx = ly_ensure_wide(c, h, s);
        if (widx != LY_NO_U32) {
            c->wide_pool[widx].ascent_sp = asc_sp;
            c->slot_fast[s].ascent_i8 = LY_ASC_WIDE;
        } else {
            ly_record_diag(c, GB_LAYOUT_DIAG_CAPACITY_EXCEEDED, ly_make_handle(c->h_gen[h], h),
                           true);
            c->slot_fast[s].ascent_i8 =
                (lpx < 0) ? LY_ASC_NONE : (int8_t)ly_min_i32(lpx, LY_ASC_WIDE - 1);
        }
    }
}

static inline void ly_op_spacings(const struct gb_layout_ctx *c, const struct ly_cont_op *op,
                                  int32_t *pl, int32_t *pr, int32_t *pt, int32_t *pb, int32_t *gap)
{
    if (__builtin_expect(op->pad_l < LY_PAD_WIDE && op->pad_r < LY_PAD_WIDE &&
                             op->pad_t < LY_PAD_WIDE && op->pad_b < LY_PAD_WIDE &&
                             op->gap < LY_PAD_WIDE,
                         1)) {
        *pl = (int32_t)op->pad_l * GB_LAYOUT_SP_PER_LPX;
        *pr = (int32_t)op->pad_r * GB_LAYOUT_SP_PER_LPX;
        *pt = (int32_t)op->pad_t * GB_LAYOUT_SP_PER_LPX;
        *pb = (int32_t)op->pad_b * GB_LAYOUT_SP_PER_LPX;
        *gap = (int32_t)op->gap * GB_LAYOUT_SP_PER_LPX;
    } else {
        uint32_t wi = c->cold[ly_op_handle(op)].wide_idx;
        if (wi != LY_NO_U32) {
            const struct ly_wide_env *we = &c->wide_pool[wi];
            *pl = (int32_t)we->pad_l * GB_LAYOUT_SP_PER_LPX;
            *pr = (int32_t)we->pad_r * GB_LAYOUT_SP_PER_LPX;
            *pt = (int32_t)we->pad_t * GB_LAYOUT_SP_PER_LPX;
            *pb = (int32_t)we->pad_b * GB_LAYOUT_SP_PER_LPX;
            *gap = (int32_t)we->gap * GB_LAYOUT_SP_PER_LPX;
        } else {
            *pl = (int32_t)op->pad_l * GB_LAYOUT_SP_PER_LPX;
            *pr = (int32_t)op->pad_r * GB_LAYOUT_SP_PER_LPX;
            *pt = (int32_t)op->pad_t * GB_LAYOUT_SP_PER_LPX;
            *pb = (int32_t)op->pad_b * GB_LAYOUT_SP_PER_LPX;
            *gap = (int32_t)op->gap * GB_LAYOUT_SP_PER_LPX;
        }
    }
}

static inline void ly_op_gaps(const struct gb_layout_ctx *c, const struct ly_cont_op *op,
                              int32_t base_gap, int32_t *out_col_gap, int32_t *out_row_gap)
{
    const struct ly_css_ext *ce = ly_css_get_h(c, ly_op_handle(op));
    if (__builtin_expect(ce == nullptr || (ce->css_flags & GB_LAYOUT_CSS_SEPARATE_GAPS) == 0u, 1)) {
        *out_col_gap = base_gap;
        *out_row_gap = base_gap;
        return;
    }
    *out_col_gap = ce->col_gap_sp;
    *out_row_gap = ce->row_gap_sp;
}

static void ly_set_fw_stable(struct gb_layout_ctx *c, uint32_t h, uint32_t s, int32_t val_sp)
{
    uint16_t u;
    if (__builtin_expect(c->cold[h].wide_idx == LY_NO_U32 && ly_sp_to_lpx16(val_sp, &u), 1)) {
        c->cold[h].fw_stable_w = u;
        return;
    }
    uint32_t widx = ly_ensure_wide(c, h, s);
    if (widx != LY_NO_U32) {
        c->wide_pool[widx].fw_stable_w = val_sp;
        c->cold[h].fw_stable_w = ly_sp_to_lpx16(val_sp, &u) ? u : LY_LPX16_WIDE;
    } else {
        ly_record_diag(c, GB_LAYOUT_DIAG_CAPACITY_EXCEEDED, ly_make_handle(c->h_gen[h], h), true);
        c->cold[h].fw_stable_w = ly_sp_clamp_lpx16(val_sp, false);
    }
}

static void ly_set_hot_env(struct gb_layout_ctx *c, uint32_t h, uint32_t s, int32_t min_w,
                           int32_t pref_w, int32_t min_h, int32_t pref_h)
{
    struct ly_hot_node *hn = &c->hot[s];
    uint16_t umw, upw, umh, uph;
    if (__builtin_expect((hn->meta & LY_META_HAS_WIDE) == 0u && ly_sp_to_lpx16(min_w, &umw) &&
                             umw <= LY_LPX16_MAX && ly_sp_to_lpx16(pref_w, &upw) &&
                             upw <= LY_LPX16_MAX && ly_sp_to_lpx16(min_h, &umh) &&
                             umh <= LY_LPX16_MAX && ly_sp_to_lpx16(pref_h, &uph) &&
                             uph <= LY_LPX16_MAX,
                         1)) {
        hn->min_w = umw;
        hn->pref_w = upw;
        hn->min_h = umh;
        hn->pref_h = uph;
        uint32_t widx0 = c->cold[h].wide_idx;
        if (__builtin_expect(widx0 != LY_NO_U32, 0)) {
            struct ly_wide_env *we = &c->wide_pool[widx0];
            we->hot_min_w = min_w;
            we->hot_pref_w = pref_w;
            we->hot_min_h = min_h;
            we->hot_pref_h = pref_h;
        }
        return;
    }
    uint32_t widx = ly_ensure_wide(c, h, s);
    if (widx != LY_NO_U32) {
        if ((hn->meta & LY_META_HAS_WIDE) == 0u) {
            hn->meta |= LY_META_HAS_WIDE;
            c->hot_wide_count++;
        }
        struct ly_wide_env *we = &c->wide_pool[widx];
        we->hot_min_w = min_w;
        we->hot_pref_w = pref_w;
        we->hot_min_h = min_h;
        we->hot_pref_h = pref_h;
    } else {
        ly_record_diag(c, GB_LAYOUT_DIAG_CAPACITY_EXCEEDED, ly_make_handle(c->h_gen[h], h), true);
        hn->min_w = ly_sp_clamp_lpx16(min_w, false);
        hn->pref_w = ly_sp_clamp_lpx16(pref_w, false);
        hn->min_h = ly_sp_clamp_lpx16(min_h, false);
        hn->pref_h = ly_sp_clamp_lpx16(pref_h, false);
    }
}

static void ly_set_hot_max_w(struct gb_layout_ctx *c, uint32_t h, uint32_t s, int32_t max_w)
{
    struct ly_hot_node *hn = &c->hot[s];
    uint16_t u;
    if (__builtin_expect((hn->meta & LY_META_HAS_WIDE) == 0u && ly_sp_to_lpx16(max_w, &u), 1)) {
        hn->max_w = u;
        if (__builtin_expect(c->cold[h].wide_idx != LY_NO_U32, 0)) {
            c->wide_pool[c->cold[h].wide_idx].hot_max_w = max_w;
        }
        return;
    }
    uint32_t widx = ly_ensure_wide(c, h, s);
    if (widx != LY_NO_U32) {
        if ((hn->meta & LY_META_HAS_WIDE) == 0u) {
            hn->meta |= LY_META_HAS_WIDE;
            c->hot_wide_count++;
        }
        c->wide_pool[widx].hot_max_w = max_w;
    } else {
        ly_record_diag(c, GB_LAYOUT_DIAG_CAPACITY_EXCEEDED, ly_make_handle(c->h_gen[h], h), true);
        hn->max_w = ly_sp_clamp_lpx16(max_w, true);
    }
}

static void ly_set_hot_max_h(struct gb_layout_ctx *c, uint32_t h, uint32_t s, int32_t max_h)
{
    struct ly_hot_node *hn = &c->hot[s];
    uint16_t u;
    if (__builtin_expect((hn->meta & LY_META_HAS_WIDE) == 0u && ly_sp_to_lpx16(max_h, &u), 1)) {
        hn->max_h = u;
        if (__builtin_expect(c->cold[h].wide_idx != LY_NO_U32, 0)) {
            c->wide_pool[c->cold[h].wide_idx].hot_max_h = max_h;
        }
        return;
    }
    uint32_t widx = ly_ensure_wide(c, h, s);
    if (widx != LY_NO_U32) {
        if ((hn->meta & LY_META_HAS_WIDE) == 0u) {
            hn->meta |= LY_META_HAS_WIDE;
            c->hot_wide_count++;
        }
        c->wide_pool[widx].hot_max_h = max_h;
    } else {
        ly_record_diag(c, GB_LAYOUT_DIAG_CAPACITY_EXCEEDED, ly_make_handle(c->h_gen[h], h), true);
        hn->max_h = ly_sp_clamp_lpx16(max_h, true);
    }
}

static void ly_set_spec_w(struct gb_layout_ctx *c, uint32_t h, uint32_t s, int32_t min_w,
                          int32_t pref_w, int32_t max_w)
{
    uint16_t um, up, ux;
    if (__builtin_expect(c->cold[h].wide_idx == LY_NO_U32 && ly_sp_to_lpx16(min_w, &um) &&
                             ly_sp_to_lpx16(pref_w, &up) && ly_sp_to_lpx16(max_w, &ux),
                         1)) {
        c->cold[h].spec_min_w = um;
        c->cold[h].spec_pref_w = up;
        c->cold[h].spec_max_w = ux;
        return;
    }
    uint32_t widx = ly_ensure_wide(c, h, s);
    if (widx != LY_NO_U32) {
        struct ly_wide_env *we = &c->wide_pool[widx];
        we->spec_min_w = min_w;
        we->spec_pref_w = pref_w;
        we->spec_max_w = max_w;
        c->cold[h].spec_min_w = ly_sp_to_lpx16(min_w, &um) ? um : LY_LPX16_WIDE;
        c->cold[h].spec_pref_w = ly_sp_to_lpx16(pref_w, &up) ? up : LY_LPX16_WIDE;
        c->cold[h].spec_max_w = ly_sp_to_lpx16(max_w, &ux) ? ux : LY_LPX16_WIDE;
    } else {
        ly_record_diag(c, GB_LAYOUT_DIAG_CAPACITY_EXCEEDED, ly_make_handle(c->h_gen[h], h), true);
        c->cold[h].spec_min_w = ly_sp_clamp_lpx16(min_w, false);
        c->cold[h].spec_pref_w = ly_sp_clamp_lpx16(pref_w, false);
        c->cold[h].spec_max_w = ly_sp_clamp_lpx16(max_w, true);
    }
}

static void ly_set_spec_h(struct gb_layout_ctx *c, uint32_t h, uint32_t s, int32_t min_h,
                          int32_t pref_h, int32_t max_h)
{
    uint16_t um, up, ux;
    if (__builtin_expect(c->cold[h].wide_idx == LY_NO_U32 && ly_sp_to_lpx16(min_h, &um) &&
                             ly_sp_to_lpx16(pref_h, &up) && ly_sp_to_lpx16(max_h, &ux),
                         1)) {
        c->cold[h].spec_min_h = um;
        c->cold[h].spec_pref_h = up;
        c->cold[h].spec_max_h = ux;
        return;
    }
    uint32_t widx = ly_ensure_wide(c, h, s);
    if (widx != LY_NO_U32) {
        struct ly_wide_env *we = &c->wide_pool[widx];
        we->spec_min_h = min_h;
        we->spec_pref_h = pref_h;
        we->spec_max_h = max_h;
        c->cold[h].spec_min_h = ly_sp_to_lpx16(min_h, &um) ? um : LY_LPX16_WIDE;
        c->cold[h].spec_pref_h = ly_sp_to_lpx16(pref_h, &up) ? up : LY_LPX16_WIDE;
        c->cold[h].spec_max_h = ly_sp_to_lpx16(max_h, &ux) ? ux : LY_LPX16_WIDE;
    } else {
        ly_record_diag(c, GB_LAYOUT_DIAG_CAPACITY_EXCEEDED, ly_make_handle(c->h_gen[h], h), true);
        c->cold[h].spec_min_h = ly_sp_clamp_lpx16(min_h, false);
        c->cold[h].spec_pref_h = ly_sp_clamp_lpx16(pref_h, false);
        c->cold[h].spec_max_h = ly_sp_clamp_lpx16(max_h, true);
    }
}

/* ========================================================================== *
 * Single-Arena Layout, Lifecycle & Sparse Pool Allocators                    *
 * ========================================================================== */

struct ly_arena_plan {
    size_t n, isz, words, o_cap, w_cap, v_cap, m_cap, k_cap, ks_cap, ksh_cap;
    size_t tail_bytes, total_bytes;
    bool wide;
};

static struct ly_arena_plan ly_plan_arena(uint32_t max_nodes)
{
    size_t n = (max_nodes < 8u) ? 8u : (size_t)max_nodes;
    bool wide = (n > 65534u);
    size_t isz = wide ? sizeof(uint32_t) : sizeof(uint16_t);
    size_t words = (n + 63u) / 64u;
    size_t o_cap = (n * 7u) / 16u + 16u;
    size_t w_cap = (n / 32u) + 8u;
    size_t v_cap = (n / 6u) + 8u;
    size_t m_cap = (n / 32u) + 4u;
    size_t k_cap = (n / 10u) + 8u;
    if (k_cap > 65534u) {
        k_cap = 65534u;
    }
    size_t ks_cap = (n / 4u) + 16u;
    size_t ksh_cap = (n / 5u) + 16u;

    size_t tot = ly_align64(sizeof(struct gb_layout_ctx));
    tot = ly_align64(tot) + ly_align64(n * sizeof(struct ly_hot_node));
    tot = ly_align64(tot) + ly_align64(n * sizeof(struct gb_layout_log_box));
    tot = ly_align64(tot) + ly_align64(n * sizeof(struct gb_layout_node_out));
    tot += ly_align8(n * sizeof(struct ly_slot_fast4));
    tot += ly_align8(n * sizeof(uint8_t));
    tot += ly_align8(n * sizeof(uint16_t));
    tot += 9u * ly_align8(n * isz);
    tot += ly_align8(n * sizeof(struct ly_cold_node));
    tot += ly_align8(w_cap * sizeof(struct ly_wide_env));
    tot += ly_align8(v_cap * sizeof(struct ly_var_ext));
    tot += ly_align8(m_cap * sizeof(struct ly_meas_ext));
    tot += ly_align8(k_cap * sizeof(struct ly_knot_plan));
    tot += ly_align8(ks_cap * sizeof(struct ly_knot_step));
    tot += ly_align8(ksh_cap * sizeof(uint16_t));
    tot += 5u * ly_align8(words * sizeof(uint64_t));

    size_t std_tail = ly_align64(o_cap * sizeof(struct ly_cont_op)) +
                      ly_align8(o_cap * sizeof(struct ly_op_aux)) +
                      ly_align8(n * sizeof(ly_item_ref)) + ly_align8(n * sizeof(int32_t)) +
                      ly_align8(n * isz) + 2u * ly_align8(n * sizeof(uint8_t)) +
                      ly_align8(32u * sizeof(struct ly_hfw_memo)) + 64u;
    size_t min_all_cont = ly_align64(n * sizeof(struct ly_cont_op)) + 256u;
    size_t tail_bytes = ly_align64((std_tail > min_all_cont) ? std_tail : min_all_cont);

    tot = ly_align64(tot) + tail_bytes;
    return (struct ly_arena_plan){
        .n = n,
        .isz = isz,
        .words = words,
        .o_cap = o_cap,
        .w_cap = w_cap,
        .v_cap = v_cap,
        .m_cap = m_cap,
        .k_cap = k_cap,
        .ks_cap = ks_cap,
        .ksh_cap = ksh_cap,
        .tail_bytes = tail_bytes,
        .total_bytes = ly_align64(tot),
        .wide = wide,
    };
}

size_t gb_layout_arena_bytes_required(uint32_t max_nodes, uint32_t follower_slots)
{
    size_t extra, bytes;
    if (follower_slots > INT32_MAX || ckd_mul(&extra, follower_slots, LY_FOLLOWER_STRIDE) ||
        ckd_add(&bytes, ly_plan_arena(max_nodes).total_bytes, extra))
        return SIZE_MAX;
    return bytes;
}

static void *ly_carve(void *base, size_t *cur, size_t cap, size_t bytes, bool align_cl)
{
    *cur = align_cl ? ly_align64(*cur) : ly_align8(*cur);
    size_t sz = align_cl ? ly_align64(bytes) : ly_align8(bytes);
    if (*cur > cap || sz > cap - *cur) {
        return nullptr;
    }
    void *p = (void *)((uintptr_t)base + *cur);
    *cur += sz;
    return p;
}

static void ly_bind_tail_layout(struct gb_layout_ctx *c, uint32_t needed_ops)
{
    size_t isz = c->wide_ids ? sizeof(uint32_t) : sizeof(uint16_t);
    uint32_t o_alloc = (needed_ops <= c->ops_cap) ? c->ops_cap : needed_ops;
    size_t per_s = sizeof(ly_item_ref) + sizeof(int32_t) + isz + 2u;
    size_t full_need = ly_align64((size_t)o_alloc * sizeof(struct ly_cont_op)) +
                       ly_align8((size_t)o_alloc * sizeof(struct ly_op_aux)) +
                       ly_align8((size_t)c->max_nodes * sizeof(ly_item_ref)) +
                       ly_align8((size_t)c->max_nodes * sizeof(int32_t)) +
                       ly_align8((size_t)c->max_nodes * isz) +
                       2u * ly_align8((size_t)c->max_nodes * sizeof(uint8_t)) +
                       ly_align8(32u * sizeof(struct ly_hfw_memo)) + 64u;

    void *tbase = c->tail_region;
    size_t cap = c->tail_region_bytes;
    if (c->ext_tail_raw.raw != nullptr && c->ext_tail_bytes >= full_need) {
        uintptr_t p = ((uintptr_t)c->ext_tail_raw.raw + 63u) & ~(uintptr_t)63u;
        tbase = (void *)p;
        cap = c->ext_tail_bytes;
    } else if (full_need > cap && c->owns_arena) {
        size_t alloc_sz = ly_align64(full_need);
        struct ly_raw_alloc nraw = {0};
        void *nbuf = ly_alloc64_ctx(c, alloc_sz, &nraw);
        if (nbuf != nullptr) {
            if (c->ext_tail_raw.raw != nullptr) {
                ly_free64_raw(c, &c->ext_tail_raw);
                c->ext_alloc_bytes -= c->ext_tail_bytes;
            }
            c->ext_tail_raw = nraw;
            c->ext_tail_bytes = alloc_sz;
            c->ext_alloc_bytes += alloc_sz;
            tbase = nbuf;
            cap = alloc_sz;
        }
    }

    size_t cur = 0u;
    c->ops = (struct ly_cont_op *)ly_carve(tbase, &cur, cap,
                                           (size_t)o_alloc * sizeof(struct ly_cont_op), true);
    if (c->ops != nullptr &&
        cur + ly_align8((size_t)o_alloc * sizeof(struct ly_op_aux)) + 128u <= cap) {
        c->op_aux = (struct ly_op_aux *)ly_carve(tbase, &cur, cap,
                                                 (size_t)o_alloc * sizeof(struct ly_op_aux), false);
        c->has_op_aux = (c->op_aux != nullptr);
    } else {
        c->op_aux = nullptr;
        c->has_op_aux = false;
    }
    size_t scratch_start = cur;
    size_t rem = (cur < cap) ? (cap - cur) : 0u;
    size_t s_nodes = (rem > 64u) ? ((rem - 64u) / per_s) : 0u;
    if (s_nodes > c->max_nodes) {
        s_nodes = c->max_nodes;
    }
    c->scratch_cap_nodes = (uint32_t)s_nodes;
    c->scratch_refs =
        (ly_item_ref *)ly_carve(tbase, &cur, cap, s_nodes * sizeof(ly_item_ref), false);
    c->scratch_sz = (int32_t *)ly_carve(tbase, &cur, cap, s_nodes * sizeof(int32_t), false);
    c->scratch_ord = ly_carve(tbase, &cur, cap, s_nodes * isz, false);
    c->scratch_var = (uint8_t *)ly_carve(tbase, &cur, cap, s_nodes * sizeof(uint8_t), false);
    c->scratch_vvec = (uint8_t *)ly_carve(tbase, &cur, cap, s_nodes * sizeof(uint8_t), false);
    c->hfw_memo =
        (struct ly_hfw_memo *)ly_carve(tbase, &cur, cap, 32u * sizeof(struct ly_hfw_memo), false);
    if (c->hfw_memo != nullptr) {
        memset(c->hfw_memo, 0, 32u * sizeof(struct ly_hfw_memo));
    }
    c->scratch_bytes = (cap > scratch_start) ? (cap - scratch_start) : 0u;
}

void gb_layout_reset(struct gb_layout_ctx *ctx)
{
    if (ctx == nullptr) {
        return;
    }
    ctx->h_high_water = 0u;
    ctx->s_high_water = 0u;
    ctx->live_count = 0u;
    ctx->root_h = LY_NO_U32;
    ctx->free_h_head = LY_NO_U32;
    ctx->free_s_head = LY_NO_U32;
    ctx->num_containers = 0u;
    ctx->num_interactive = 0u;
    ctx->num_opaque = 0u;

    /* Advance generation epoch so all pre-reset handles are deterministically rejected
     * while preserving dense_uniform_gen & identity_dfs for post-reset builds! */
    uint16_t next_ep = (uint16_t)(ctx->max_used_gen + 1u);
    if (next_ep == 0u) {
        next_ep = 1u;
    }
    ctx->cur_gen_epoch = next_ep;
    ctx->max_used_gen = next_ep;
    ctx->dense_uniform_gen = true;

    ctx->identity_dfs = false;
    ctx->schedule_baked = false;
    ctx->topo_dirty_for_solve = false;
    ctx->has_cold_solved = false;
    ctx->any_dirty = false;
    ctx->last_op_was_follower = false;
    ctx->has_clip_or_scroll = false;
    ctx->has_visible_no_clip = false;
    ctx->prev_scale_is_f64 = false;
    ctx->prev_scale_f64 = 1.0;
    ctx->prev_root_w_sp = -1;
    ctx->prev_root_h_sp = -1;
    ctx->prev_scale_120 = -1;
    ctx->active_hyst_count = 0u;
    ctx->paint_dirty_count = 0u;
    ctx->single_paint_h = LY_NO_U32;
    ctx->single_paint_s = LY_NO_U32;

    ctx->wide_used = 0u;
    ctx->wide_free_head = LY_NO_U32;
    ctx->active_wide_count = 0u;
    ctx->hot_wide_count = 0u;
    ctx->hfw_epoch = 1u;
    ctx->var_used = 0u;
    ctx->var_free_head = LY_NO_U32;
    ctx->meas_used = 0u;
    ctx->meas_free_head = LY_NO_U32;
    ctx->knot_used = 0u;
    ctx->knot_free_head = LY_NO_U32;
    ctx->knot_steps_used = 0u;
    ctx->knot_shed_used = 0u;

    ctx->css_used = 0u;
    ctx->css_free_head = LY_NO_U32;
    ctx->active_css_count = 0u;
    if (ctx->h_css_idx != nullptr) {
        memset(ctx->h_css_idx, 0xFF, (size_t)ctx->max_nodes * sizeof(uint32_t));
    }
    if (ctx->ext_state != nullptr) {
        struct ly_ext_state *es = ctx->ext_state;
        es->len_used = 0u;
        es->len_free_head = LY_NO_U32;
        es->active_len_count = 0u;
        es->grid_used = 0u;
        es->grid_free_head = LY_NO_U32;
        es->active_grid_count = 0u;
        es->hfw_epoch = 1u;
        if (es->hfw_memo != nullptr) {
            memset(es->hfw_memo, 0, (size_t)es->hfw_memo_cap * sizeof(struct ly_hfw_f64_memo));
        }
        es->prev_req_valid = false;
        es->last_solve_error = 0;
        es->last_error_node = GB_LAYOUT_NO_NODE;
    }
    if (ctx->h_user_data != nullptr) {
        memset(ctx->h_user_data, 0, (size_t)ctx->max_nodes * sizeof(uint64_t));
    }

    memset(ctx->dirty_env_rank, 0, (size_t)ctx->node_words * sizeof(uint64_t));
    memset(ctx->dirty_layout_rank, 0, (size_t)ctx->node_words * sizeof(uint64_t));
    memset(ctx->paint_dirty_bits, 0, (size_t)ctx->node_words * sizeof(uint64_t));
    memset(ctx->interactive_bits, 0, (size_t)ctx->node_words * sizeof(uint64_t));
    memset(ctx->opaque_bits, 0, (size_t)ctx->node_words * sizeof(uint64_t));
    ly_bind_tail_layout(ctx, 0u);
    ctx->pending_rem_count = 0u;
    ctx->damage_count = 0u;
    ctx->follower_count = ctx->follower_used = 0;
    ctx->follower_free = INT32_MAX;
    ctx->scratch_top = 0u;
    ctx->diag_total = 0u;
    ctx->last_diag_ev = (struct gb_layout_diag){GB_LAYOUT_DIAG_NONE, GB_LAYOUT_NO_NODE, false};
    ctx->last_stats = (struct gb_layout_frame_stats){0};
}

struct gb_layout_ctx *gb_layout_init_in_buffer(void *aligned64_buf, size_t buf_bytes,
                                               uint32_t max_nodes)
{
    if (aligned64_buf == nullptr || ((uintptr_t)aligned64_buf & 63u) != 0u) {
        return nullptr;
    }
    if (max_nodes > LY_MAX_NODES_CAP) {
        return nullptr;
    }
    struct ly_arena_plan p = ly_plan_arena(max_nodes);
    if (buf_bytes < p.total_bytes) {
        return nullptr;
    }

    void *base = aligned64_buf;
    size_t cur = 0u;
    struct gb_layout_ctx *c =
        (struct gb_layout_ctx *)ly_carve(base, &cur, buf_bytes, sizeof(struct gb_layout_ctx), true);
    if (c == nullptr) {
        return nullptr;
    }
    memset(c, 0, sizeof(*c));
    c->arena_base = base;
    c->arena_cap_bytes = buf_bytes;
    c->wide_ids = p.wide;
    c->simd_tier = (uint8_t)ly_detect_simd_tier();
    c->max_nodes = (uint32_t)p.n;
    c->ops_cap = (uint32_t)p.o_cap;
    c->node_words = (uint32_t)p.words;
    c->rank_words = (uint32_t)p.words;
    c->wide_cap = (uint32_t)p.w_cap;
    c->var_cap = (uint32_t)p.v_cap;
    c->meas_cap = (uint32_t)p.m_cap;
    c->knot_cap = (uint32_t)p.k_cap;
    c->knot_steps_cap = (uint32_t)p.ks_cap;
    c->knot_shed_cap = (uint32_t)p.ksh_cap;

    c->hot = (struct ly_hot_node *)ly_carve(base, &cur, buf_bytes, p.n * sizeof(struct ly_hot_node),
                                            true);
    c->log_box = (struct gb_layout_log_box *)ly_carve(base, &cur, buf_bytes,
                                                      p.n * sizeof(struct gb_layout_log_box), true);
    c->slot_out = (struct gb_layout_node_out *)ly_carve(
        base, &cur, buf_bytes, p.n * sizeof(struct gb_layout_node_out), true);
    c->slot_fast = (struct ly_slot_fast4 *)ly_carve(base, &cur, buf_bytes,
                                                    p.n * sizeof(struct ly_slot_fast4), false);
    c->cur_state = (uint8_t *)ly_carve(base, &cur, buf_bytes, p.n * sizeof(uint8_t), false);
    c->h_gen = (uint16_t *)ly_carve(base, &cur, buf_bytes, p.n * sizeof(uint16_t), false);

    c->h_to_slot = ly_carve(base, &cur, buf_bytes, p.n * p.isz, false);
    c->slot_to_h = ly_carve(base, &cur, buf_bytes, p.n * p.isz, false);
    c->h_parent = ly_carve(base, &cur, buf_bytes, p.n * p.isz, false);
    c->h_first = ly_carve(base, &cur, buf_bytes, p.n * p.isz, false);
    c->h_last = ly_carve(base, &cur, buf_bytes, p.n * p.isz, false);
    c->h_next = ly_carve(base, &cur, buf_bytes, p.n * p.isz, false);
    c->h_child_cnt = ly_carve(base, &cur, buf_bytes, p.n * p.isz, false);
    c->slot_cont_rank = ly_carve(base, &cur, buf_bytes, p.n * p.isz, false);
    c->flat_children = ly_carve(base, &cur, buf_bytes, p.n * p.isz, false);

    c->cold = (struct ly_cold_node *)ly_carve(base, &cur, buf_bytes,
                                              p.n * sizeof(struct ly_cold_node), false);
    c->wide_pool = (struct ly_wide_env *)ly_carve(base, &cur, buf_bytes,
                                                  p.w_cap * sizeof(struct ly_wide_env), false);
    c->var_pool = (struct ly_var_ext *)ly_carve(base, &cur, buf_bytes,
                                                p.v_cap * sizeof(struct ly_var_ext), false);
    c->meas_pool = (struct ly_meas_ext *)ly_carve(base, &cur, buf_bytes,
                                                  p.m_cap * sizeof(struct ly_meas_ext), false);
    c->knot_pool = (struct ly_knot_plan *)ly_carve(base, &cur, buf_bytes,
                                                   p.k_cap * sizeof(struct ly_knot_plan), false);
    c->knot_steps = (struct ly_knot_step *)ly_carve(base, &cur, buf_bytes,
                                                    p.ks_cap * sizeof(struct ly_knot_step), false);
    c->knot_shed_ord =
        (uint16_t *)ly_carve(base, &cur, buf_bytes, p.ksh_cap * sizeof(uint16_t), false);

    c->dirty_env_rank =
        (uint64_t *)ly_carve(base, &cur, buf_bytes, p.words * sizeof(uint64_t), false);
    c->dirty_layout_rank =
        (uint64_t *)ly_carve(base, &cur, buf_bytes, p.words * sizeof(uint64_t), false);
    c->paint_dirty_bits =
        (uint64_t *)ly_carve(base, &cur, buf_bytes, p.words * sizeof(uint64_t), false);
    c->interactive_bits =
        (uint64_t *)ly_carve(base, &cur, buf_bytes, p.words * sizeof(uint64_t), false);
    c->opaque_bits = (uint64_t *)ly_carve(base, &cur, buf_bytes, p.words * sizeof(uint64_t), false);

    c->tail_region = ly_carve(base, &cur, buf_bytes, p.tail_bytes, true);
    if (c->tail_region == nullptr) {
        return nullptr;
    }
    c->tail_region_bytes = p.tail_bytes;
    size_t slots = (buf_bytes - p.total_bytes) / LY_FOLLOWER_STRIDE;
    c->follower_cap = slots > INT32_MAX ? INT32_MAX : (uint32_t)slots;
    c->followers = c->follower_cap ? (void *)((uint8_t *)base + p.total_bytes) : nullptr;
    if (c->follower_cap) {
        c->follower_ranks = (uint32_t *)(c->followers + c->follower_cap);
        c->follower_ids = c->follower_ranks + c->follower_cap;
    }
    gb_layout_reset(c);
    return c;
}

struct gb_layout_ctx *gb_layout_create_with_hooks(uint32_t max_nodes,
                                                  const struct gb_layout_alloc_hooks *hooks)
{
    if (max_nodes > LY_MAX_NODES_CAP) {
        return nullptr;
    }
    size_t bytes = gb_layout_arena_bytes_required(max_nodes, 0);
    size_t budget = (hooks != nullptr) ? hooks->budget_bytes : 0u;
    const struct gb_workspace_reclaimer *reclaimer =
        (hooks != nullptr) ? hooks->reclaimer : nullptr;
    size_t *shared_used = (hooks != nullptr) ? hooks->shared_used_bytes : nullptr;
    size_t *shared_peak = (hooks != nullptr) ? hooks->shared_peak_bytes : nullptr;
    size_t *shared_budget = (hooks != nullptr) ? hooks->shared_budget_bytes : nullptr;
    int *last_err = (hooks != nullptr) ? hooks->last_alloc_error : nullptr;
    size_t tracked = 0u;
    struct ly_raw_alloc arena_raw = {0};
    void *buf = ly_alloc64_raw(bytes, &budget, reclaimer, &tracked, shared_used, shared_peak,
                               shared_budget, last_err, &arena_raw);
    if (buf == nullptr) {
        return nullptr;
    }
    struct gb_layout_ctx *c = gb_layout_init_in_buffer(buf, bytes, max_nodes);
    if (c == nullptr) {
        free(arena_raw.raw);
        if (shared_used != nullptr && *shared_used >= arena_raw.raw_bytes) {
            *shared_used -= arena_raw.raw_bytes;
        }
        return nullptr;
    }
    c->owns_arena = true;
    c->arena_raw = arena_raw;
    c->budget_bytes = budget;
    c->reclaimer = reclaimer;
    c->tracked_alloc_bytes = tracked;
    c->shared_used_bytes = shared_used;
    c->shared_peak_bytes = shared_peak;
    c->shared_budget_bytes = shared_budget;
    c->last_alloc_error = last_err;
    c->flex_alloc_fn = (hooks != nullptr) ? hooks->flex_alloc_fn : nullptr;
    c->flex_alloc_user = (hooks != nullptr) ? hooks->flex_alloc_user : nullptr;
    return c;
}

void gb_layout_set_reclaimer(struct gb_layout_ctx *ctx,
                             const struct gb_workspace_reclaimer *reclaimer)
{
    if (ctx != nullptr) {
        ctx->reclaimer = reclaimer;
    }
}

struct gb_layout_ctx *gb_layout_create(uint32_t max_nodes)
{
    return gb_layout_create_with_hooks(max_nodes, nullptr);
}

void gb_layout_destroy(struct gb_layout_ctx *ctx)
{
    if (ctx == nullptr) {
        return;
    }
    ly_free64_raw(ctx, &ctx->follower_raw);
    ly_free64_raw(ctx, &ctx->ext_wide_raw);
    ly_free64_raw(ctx, &ctx->ext_var_raw);
    ly_free64_raw(ctx, &ctx->ext_meas_raw);
    ly_free64_raw(ctx, &ctx->ext_knot_raw);
    ly_free64_raw(ctx, &ctx->ext_ksteps_raw);
    ly_free64_raw(ctx, &ctx->ext_kshed_raw);
    ly_free64_raw(ctx, &ctx->ext_tail_raw);
    ly_free64_raw(ctx, &ctx->ext_css_idx_raw);
    ly_free64_raw(ctx, &ctx->ext_css_pool_raw);
    ly_free64_raw(ctx, &ctx->ext_udata_raw);
    ly_free64_raw(ctx, &ctx->ext_hfw_stk_raw);
    if (ctx->ext_state != nullptr) {
        struct ly_ext_state *es = ctx->ext_state;
        struct ly_raw_alloc tmp;
        tmp = (struct ly_raw_alloc){es->len_raw_ptr, es->len_raw_bytes};
        ly_free64_raw(ctx, &tmp);
        tmp = (struct ly_raw_alloc){es->grid_raw_ptr, es->grid_raw_bytes};
        ly_free64_raw(ctx, &tmp);
        tmp = (struct ly_raw_alloc){es->memo_raw_ptr, es->memo_raw_bytes};
        ly_free64_raw(ctx, &tmp);
        tmp = (struct ly_raw_alloc){es->hstk_raw_ptr, es->hstk_raw_bytes};
        ly_free64_raw(ctx, &tmp);
        tmp = (struct ly_raw_alloc){es->hbuf_raw_ptr, es->hbuf_raw_bytes};
        ly_free64_raw(ctx, &tmp);
        tmp = (struct ly_raw_alloc){es->cstk_raw_ptr, es->cstk_raw_bytes};
        ly_free64_raw(ctx, &tmp);
        tmp = (struct ly_raw_alloc){es->tmpd_raw_ptr, es->tmpd_raw_bytes};
        ly_free64_raw(ctx, &tmp);
        tmp = (struct ly_raw_alloc){es->tmpu_raw_ptr, es->tmpu_raw_bytes};
        ly_free64_raw(ctx, &tmp);
        tmp = (struct ly_raw_alloc){es->tscr_raw_ptr, es->tscr_raw_bytes};
        ly_free64_raw(ctx, &tmp);
        tmp = (struct ly_raw_alloc){es->fact_raw_ptr, es->fact_raw_bytes};
        ly_free64_raw(ctx, &tmp);
        tmp = (struct ly_raw_alloc){es->self_raw_ptr, es->self_raw_bytes};
        ctx->ext_state = nullptr;
        ly_free64_raw(ctx, &tmp);
    }
    if (ctx->owns_arena) {
        void *raw = ctx->arena_raw.raw;
        size_t arena_bytes = ctx->arena_raw.raw_bytes;
        size_t *shared_used = ctx->shared_used_bytes;
        free(raw);
        if (shared_used != nullptr && *shared_used >= arena_bytes) {
            *shared_used -= arena_bytes;
        }
    }
}

static uint32_t ly_alloc_var(struct gb_layout_ctx *c)
{
    uint32_t idx;
    if (c->var_free_head != LY_NO_U32) {
        idx = c->var_free_head;
        c->var_free_head = c->var_pool[idx].next_free;
    } else {
        if (c->var_used >= c->var_cap &&
            !ly_grow_pool_buf(c, (void **)&c->var_pool, &c->var_cap, c->var_used, c->var_used + 1u,
                              c->max_nodes, sizeof(struct ly_var_ext), &c->ext_var_raw,
                              &c->ext_var_bytes)) {
            return LY_NO_U32;
        }
        idx = c->var_used++;
    }
    memset(&c->var_pool[idx], 0, sizeof(struct ly_var_ext));
    c->var_pool[idx].next_free = LY_NO_U32;
    return idx;
}

static uint32_t ly_alloc_meas(struct gb_layout_ctx *c)
{
    uint32_t idx;
    if (c->meas_free_head != LY_NO_U32) {
        idx = c->meas_free_head;
        c->meas_free_head = c->meas_pool[idx].next_free;
    } else {
        if (c->meas_used >= c->meas_cap &&
            !ly_grow_pool_buf(c, (void **)&c->meas_pool, &c->meas_cap, c->meas_used,
                              c->meas_used + 1u, c->max_nodes, sizeof(struct ly_meas_ext),
                              &c->ext_meas_raw, &c->ext_meas_bytes)) {
            return LY_NO_U32;
        }
        idx = c->meas_used++;
    }
    c->meas_pool[idx] = (struct ly_meas_ext){.next_free = LY_NO_U32};
    return idx;
}

static uint32_t ly_ensure_css(struct gb_layout_ctx *c, uint32_t h)
{
    if (c->h_css_idx == nullptr) {
        if (!c->owns_arena) {
            return LY_NO_U32;
        }
        size_t bytes = ly_align64((size_t)c->max_nodes * sizeof(uint32_t));
        struct ly_raw_alloc nraw = {0};
        uint32_t *arr = (uint32_t *)ly_alloc64_ctx(c, bytes, &nraw);
        if (arr == nullptr) {
            return LY_NO_U32;
        }
        memset(arr, 0xFF, (size_t)c->max_nodes * sizeof(uint32_t));
        c->h_css_idx = arr;
        c->ext_css_idx_raw = nraw;
        c->ext_css_idx_bytes = bytes;
        c->ext_alloc_bytes += bytes;
    }
    if (c->h_css_idx[h] != LY_NO_U32) {
        return c->h_css_idx[h];
    }
    uint32_t idx;
    if (c->css_free_head != LY_NO_U32) {
        idx = c->css_free_head;
        c->css_free_head = c->css_pool[idx].next_free;
    } else {
        if (c->css_used >= c->css_cap &&
            !ly_grow_pool_buf(c, (void **)&c->css_pool, &c->css_cap, c->css_used, c->css_used + 1u,
                              c->max_nodes, sizeof(struct ly_css_ext), &c->ext_css_pool_raw,
                              &c->ext_css_pool_bytes)) {
            return LY_NO_U32;
        }
        idx = c->css_used++;
    }
    c->css_pool[idx] = (struct ly_css_ext){
        .align_self = (uint8_t)GB_LAYOUT_ALIGN_AUTO,
        .align_content = (uint8_t)GB_LAYOUT_JUSTIFY_START,
        .justify_ext = (uint8_t)GB_LAYOUT_JUSTIFY_START,
        .len_idx = LY_NO_U32,
        .grid_idx = LY_NO_U32,
        .next_free = LY_NO_U32,
    };
    c->h_css_idx[h] = idx;
    c->active_css_count++;
    return idx;
}

static struct ly_ext_state *ly_ensure_ext_state(struct gb_layout_ctx *c)
{
    if (c->ext_state != nullptr) {
        return c->ext_state;
    }
    if (!c->owns_arena) {
        return nullptr;
    }
    size_t bytes = ly_align64(sizeof(struct ly_ext_state));
    struct ly_raw_alloc nraw = {0};
    struct ly_ext_state *es = (struct ly_ext_state *)ly_alloc64_ctx(c, bytes, &nraw);
    if (es == nullptr) {
        return nullptr;
    }
    memset(es, 0, sizeof(*es));
    es->len_free_head = LY_NO_U32;
    es->grid_free_head = LY_NO_U32;
    es->hfw_epoch = 1u;
    es->last_error_node = GB_LAYOUT_NO_NODE;
    es->self_raw_ptr = nraw.raw;
    es->self_raw_bytes = nraw.raw_bytes;
    es->self_bytes = bytes;
    c->ext_alloc_bytes += bytes;
    c->ext_state = es;
    return es;
}

static bool ly_ext_grow_buf(struct gb_layout_ctx *c, void **ptr, uint32_t *cap, uint32_t used,
                            uint32_t min_need, uint32_t init_cap, uint32_t max_cap, size_t elem_sz,
                            void **raw_ptr, size_t *raw_bytes, size_t *bytes_rec)
{
    if (!c->owns_arena || min_need > max_cap) {
        return false;
    }
    size_t new_cap = (size_t)(*cap) * 2u;
    if (new_cap < (size_t)init_cap) {
        new_cap = (size_t)init_cap;
    }
    if (new_cap < (size_t)min_need) {
        new_cap = (size_t)min_need;
    }
    if (new_cap > (size_t)max_cap) {
        new_cap = (size_t)max_cap;
    }
    size_t raw_sz = 0u;
    if (ckd_mul(&raw_sz, new_cap, elem_sz)) {
        return false;
    }
    size_t alloc_sz = ly_align64(raw_sz);
    struct ly_raw_alloc nraw = {0};
    void *nbuf = ly_alloc64_ctx(c, alloc_sz, &nraw);
    if (nbuf == nullptr) {
        return false;
    }
    if (used > 0u && *ptr != nullptr) {
        memcpy(nbuf, *ptr, (size_t)used * elem_sz);
    }
    if (*raw_ptr != nullptr) {
        struct ly_raw_alloc old_raw = {*raw_ptr, *raw_bytes};
        ly_free64_raw(c, &old_raw);
        c->ext_alloc_bytes -= *bytes_rec;
    }
    *raw_ptr = nraw.raw;
    *raw_bytes = nraw.raw_bytes;
    *bytes_rec = alloc_sz;
    c->ext_alloc_bytes += alloc_sz;
    *ptr = nbuf;
    *cap = (uint32_t)new_cap;
    return true;
}

static uint32_t ly_ensure_css_len(struct gb_layout_ctx *c, uint32_t h)
{
    uint32_t ci = ly_ensure_css(c, h);
    if (ci == LY_NO_U32) {
        return LY_NO_U32;
    }
    struct ly_ext_state *es = ly_ensure_ext_state(c);
    if (es == nullptr) {
        return LY_NO_U32;
    }
    if (c->css_pool[ci].len_idx != LY_NO_U32) {
        return c->css_pool[ci].len_idx;
    }
    uint32_t idx;
    if (es->len_free_head != LY_NO_U32) {
        idx = es->len_free_head;
        es->len_free_head = es->len_pool[idx].next_free;
    } else {
        if (es->len_used >= es->len_cap &&
            !ly_ext_grow_buf(c, (void **)&es->len_pool, &es->len_cap, es->len_used,
                             es->len_used + 1u, 8u, c->max_nodes, sizeof(struct ly_css_len_ext),
                             &es->len_raw_ptr, &es->len_raw_bytes, &es->len_bytes)) {
            return LY_NO_U32;
        }
        idx = es->len_used++;
    }
    memset(&es->len_pool[idx], 0, sizeof(struct ly_css_len_ext));
    es->len_pool[idx].unit[GB_LAYOUT_SLOT_MAX_W] = (uint8_t)GB_LAYOUT_LEN_NONE;
    es->len_pool[idx].unit[GB_LAYOUT_SLOT_MAX_H] = (uint8_t)GB_LAYOUT_LEN_NONE;
    for (unsigned s = GB_LAYOUT_SLOT_PAD_T; s < GB_LAYOUT_SLOT_COUNT; ++s) {
        es->len_pool[idx].unit[s] = (uint8_t)GB_LAYOUT_LEN_PX;
    }
    es->len_pool[idx].shrink_f64 = 1.0;
    es->len_pool[idx].next_free = LY_NO_U32;
    c->css_pool[ci].len_idx = idx;
    es->active_len_count++;
    return idx;
}

static uint32_t ly_ensure_grid(struct gb_layout_ctx *c, uint32_t h)
{
    uint32_t ci = ly_ensure_css(c, h);
    if (ci == LY_NO_U32) {
        return LY_NO_U32;
    }
    struct ly_ext_state *es = ly_ensure_ext_state(c);
    if (es == nullptr) {
        return LY_NO_U32;
    }
    if (c->css_pool[ci].grid_idx != LY_NO_U32) {
        return c->css_pool[ci].grid_idx;
    }
    uint32_t idx;
    if (es->grid_free_head != LY_NO_U32) {
        idx = es->grid_free_head;
        es->grid_free_head = es->grid_pool[idx].next_free;
    } else {
        if (es->grid_used >= es->grid_cap &&
            !ly_ext_grow_buf(c, (void **)&es->grid_pool, &es->grid_cap, es->grid_used,
                             es->grid_used + 1u, 4u, c->max_nodes, sizeof(struct ly_grid_ext),
                             &es->grid_raw_ptr, &es->grid_raw_bytes, &es->grid_bytes)) {
            return LY_NO_U32;
        }
        idx = es->grid_used++;
    }
    memset(&es->grid_pool[idx], 0, sizeof(struct ly_grid_ext));
    es->grid_pool[idx].next_free = LY_NO_U32;
    c->css_pool[ci].grid_idx = idx;
    es->active_grid_count++;
    return idx;
}

static void ly_free_css_ext_for_handle(struct gb_layout_ctx *c, uint32_t h)
{
    if (c->h_css_idx == nullptr || c->h_css_idx[h] == LY_NO_U32) {
        return;
    }
    uint32_t ci = c->h_css_idx[h];
    struct ly_css_ext *ce = &c->css_pool[ci];
    if (c->ext_state != nullptr) {
        struct ly_ext_state *es = c->ext_state;
        if (ce->len_idx != LY_NO_U32) {
            uint32_t li = ce->len_idx;
            es->len_pool[li].next_free = es->len_free_head;
            es->len_free_head = li;
            ce->len_idx = LY_NO_U32;
            if (es->active_len_count > 0u) {
                es->active_len_count--;
            }
        }
        if (ce->grid_idx != LY_NO_U32) {
            uint32_t gi = ce->grid_idx;
            es->grid_pool[gi].next_free = es->grid_free_head;
            es->grid_free_head = gi;
            ce->grid_idx = LY_NO_U32;
            if (es->active_grid_count > 0u) {
                es->active_grid_count--;
            }
        }
    }
    ce->next_free = c->css_free_head;
    c->css_free_head = ci;
    c->h_css_idx[h] = LY_NO_U32;
    if (c->active_css_count > 0u) {
        c->active_css_count--;
    }
}

static double *ly_ext_ensure_tmp_d(struct gb_layout_ctx *c, uint32_t need)
{
    struct ly_ext_state *es = ly_ensure_ext_state(c);
    if (es == nullptr) {
        return nullptr;
    }
    if (need <= es->tmp_d_cap) {
        return es->tmp_d;
    }
    if (!ly_ext_grow_buf(c, (void **)&es->tmp_d, &es->tmp_d_cap, 0u, need, 16u, UINT32_MAX / 16u,
                         sizeof(double), &es->tmpd_raw_ptr, &es->tmpd_raw_bytes, &es->tmpd_bytes)) {
        return nullptr;
    }
    return es->tmp_d;
}

static uint32_t *ly_ext_ensure_tmp_u32(struct gb_layout_ctx *c, uint32_t need)
{
    struct ly_ext_state *es = ly_ensure_ext_state(c);
    if (es == nullptr) {
        return nullptr;
    }
    if (need <= es->tmp_u32_cap) {
        return es->tmp_u32;
    }
    if (!ly_ext_grow_buf(c, (void **)&es->tmp_u32, &es->tmp_u32_cap, 0u, need, 16u, UINT32_MAX / 8u,
                         sizeof(uint32_t), &es->tmpu_raw_ptr, &es->tmpu_raw_bytes,
                         &es->tmpu_bytes)) {
        return nullptr;
    }
    return es->tmp_u32;
}

static bool ly_ext_ensure_hfw_buf(struct gb_layout_ctx *c, uint32_t used, uint32_t need)
{
    struct ly_ext_state *es = ly_ensure_ext_state(c);
    if (es == nullptr) {
        return false;
    }
    if (need <= es->hfw_buf_cap) {
        return true;
    }
    return ly_ext_grow_buf(c, (void **)&es->hfw_buf, &es->hfw_buf_cap, used, need, 16u,
                           UINT32_MAX / 16u, sizeof(double), &es->hbuf_raw_ptr, &es->hbuf_raw_bytes,
                           &es->hbuf_bytes);
}

static double *ly_ext_ensure_track_scratch(struct gb_layout_ctx *c, uint32_t need)
{
    struct ly_ext_state *es = ly_ensure_ext_state(c);
    if (es == nullptr) {
        return nullptr;
    }
    if (need <= es->track_scratch_cap) {
        return es->track_scratch;
    }
    if (!ly_ext_grow_buf(c, (void **)&es->track_scratch, &es->track_scratch_cap, 0u, need, 16u,
                         UINT32_MAX / 16u, sizeof(double), &es->tscr_raw_ptr, &es->tscr_raw_bytes,
                         &es->tscr_bytes)) {
        return nullptr;
    }
    return es->track_scratch;
}

static uint8_t *ly_ext_ensure_flex_active(struct gb_layout_ctx *c, uint32_t need)
{
    struct ly_ext_state *es = ly_ensure_ext_state(c);
    if (es == nullptr) {
        return nullptr;
    }
    if (need <= es->flex_active_cap) {
        return es->flex_active;
    }
    if (!ly_ext_grow_buf(c, (void **)&es->flex_active, &es->flex_active_cap, 0u, need, 64u,
                         UINT32_MAX / 4u, sizeof(uint8_t), &es->fact_raw_ptr, &es->fact_raw_bytes,
                         &es->fact_bytes)) {
        return nullptr;
    }
    return es->flex_active;
}

static bool ly_ext_ensure_hfw_memo(struct gb_layout_ctx *c)
{
    struct ly_ext_state *es = ly_ensure_ext_state(c);
    if (es == nullptr) {
        return false;
    }
    uint32_t want = (c->max_nodes > 0u) ? c->max_nodes : 64u;
    if (es->hfw_memo != nullptr && es->hfw_memo_cap >= want) {
        return true;
    }
    if (!ly_ext_grow_buf(c, (void **)&es->hfw_memo, &es->hfw_memo_cap, 0u, want, want, c->max_nodes,
                         sizeof(struct ly_hfw_f64_memo), &es->memo_raw_ptr, &es->memo_raw_bytes,
                         &es->memo_bytes)) {
        return false;
    }
    memset(es->hfw_memo, 0, (size_t)es->hfw_memo_cap * sizeof(struct ly_hfw_f64_memo));
    return true;
}

static bool ly_ext_ensure_hfw_stk(struct gb_layout_ctx *c, struct ly_hfw_f64_frame **stk_io,
                                  uint32_t *cap_io, uint32_t sp,
                                  struct ly_hfw_f64_frame *inline_stk)
{
    uint32_t cap = *cap_io;
    if (sp < cap) {
        return true;
    }
    struct ly_ext_state *es = ly_ensure_ext_state(c);
    if (es == nullptr) {
        return false;
    }
    uint32_t max_hfw = c->max_nodes + 16u;
    uint32_t min_need = sp + 1u;
    if (min_need > max_hfw) {
        return false;
    }
    uint32_t want = cap * 2u;
    if (want > max_hfw) {
        want = max_hfw;
    }
    if (want < min_need) {
        want = min_need;
    }
    if (*stk_io == inline_stk) {
        if (es->hfw_stk_cap < min_need &&
            !ly_ext_grow_buf(c, (void **)&es->hfw_stk, &es->hfw_stk_cap, 0u, want, 32u, max_hfw,
                             sizeof(struct ly_hfw_f64_frame), &es->hstk_raw_ptr,
                             &es->hstk_raw_bytes, &es->hstk_bytes)) {
            return false;
        }
        memcpy(es->hfw_stk, inline_stk, (size_t)sp * sizeof(struct ly_hfw_f64_frame));
        *stk_io = es->hfw_stk;
        *cap_io = es->hfw_stk_cap;
        return true;
    }
    if (!ly_ext_grow_buf(c, (void **)&es->hfw_stk, &es->hfw_stk_cap, sp, min_need, 32u, max_hfw,
                         sizeof(struct ly_hfw_f64_frame), &es->hstk_raw_ptr, &es->hstk_raw_bytes,
                         &es->hstk_bytes)) {
        return false;
    }
    *stk_io = es->hfw_stk;
    *cap_io = es->hfw_stk_cap;
    return true;
}

static bool ly_ext_ensure_clip_stk(struct gb_layout_ctx *c, struct ly_clip_frame **stk_io,
                                   uint32_t *cap_io, uint32_t sp, struct ly_clip_frame *inline_stk)
{
    uint32_t cap = *cap_io;
    if (sp < cap) {
        return true;
    }
    struct ly_ext_state *es = ly_ensure_ext_state(c);
    if (es == nullptr) {
        return false;
    }
    uint32_t max_d = c->max_nodes + 16u;
    uint32_t min_need = sp + 1u;
    if (min_need > max_d) {
        return false;
    }
    uint32_t want = cap * 2u;
    if (want > max_d) {
        want = max_d;
    }
    if (want < min_need) {
        want = min_need;
    }
    if (*stk_io == inline_stk) {
        if (es->clip_stk_cap < min_need &&
            !ly_ext_grow_buf(c, (void **)&es->clip_stk, &es->clip_stk_cap, 0u, want, 32u, max_d,
                             sizeof(struct ly_clip_frame), &es->cstk_raw_ptr, &es->cstk_raw_bytes,
                             &es->cstk_bytes)) {
            return false;
        }
        memcpy(es->clip_stk, inline_stk, (size_t)sp * sizeof(struct ly_clip_frame));
        *stk_io = es->clip_stk;
        *cap_io = es->clip_stk_cap;
        return true;
    }
    if (!ly_ext_grow_buf(c, (void **)&es->clip_stk, &es->clip_stk_cap, sp, min_need, 32u, max_d,
                         sizeof(struct ly_clip_frame), &es->cstk_raw_ptr, &es->cstk_raw_bytes,
                         &es->cstk_bytes)) {
        return false;
    }
    *stk_io = es->clip_stk;
    *cap_io = es->clip_stk_cap;
    return true;
}

static bool ly_ensure_user_data(struct gb_layout_ctx *c)
{
    if (c->h_user_data != nullptr) {
        return true;
    }
    if (!c->owns_arena) {
        return false;
    }
    size_t bytes = ly_align64((size_t)c->max_nodes * sizeof(uint64_t));
    struct ly_raw_alloc nraw = {0};
    uint64_t *arr = (uint64_t *)ly_alloc64_ctx(c, bytes, &nraw);
    if (arr == nullptr) {
        return false;
    }
    memset(arr, 0, (size_t)c->max_nodes * sizeof(uint64_t));
    c->h_user_data = arr;
    c->ext_udata_raw = nraw;
    c->ext_udata_bytes = bytes;
    c->ext_alloc_bytes += bytes;
    return true;
}

static inline uint32_t ly_get_meas_idx(const struct gb_layout_ctx *c, uint32_t h)
{
    uint16_t raw = c->cold[h].u.text.meas_flags & LY_MEAS_WIDE;
    if (raw < LY_MEAS_WIDE) {
        return (uint32_t)raw;
    }
    uint32_t wi = c->cold[h].wide_idx;
    return (wi != LY_NO_U32) ? c->wide_pool[wi].meas_idx : LY_NO_U32;
}

static uint16_t ly_alloc_knot(struct gb_layout_ctx *c)
{
    uint16_t idx;
    if (c->knot_free_head != LY_NO_U32) {
        idx = (uint16_t)c->knot_free_head;
        c->knot_free_head = c->knot_pool[idx].next_free;
    } else {
        if (c->knot_used >= 65534u) {
            return LY_NO_U16;
        }
        if (c->knot_used >= c->knot_cap &&
            !ly_grow_pool_buf(c, (void **)&c->knot_pool, &c->knot_cap, c->knot_used,
                              c->knot_used + 1u, 65534u, sizeof(struct ly_knot_plan),
                              &c->ext_knot_raw, &c->ext_knot_bytes)) {
            return LY_NO_U16;
        }
        idx = (uint16_t)c->knot_used++;
    }
    c->knot_pool[idx].step_count = LY_NO_U32;
    return idx;
}

static inline void ly_invalidate_rank_knot(struct gb_layout_ctx *c, uint32_t rank)
{
    uint16_t kidx = c->ops[rank].knot_idx;
    if (kidx != LY_NO_U16) {
        c->knot_pool[kidx].step_count = LY_NO_U32;
    }
}

static inline void ly_set_prev_variant(struct gb_layout_ctx *c, struct ly_var_ext *ve, uint8_t nv)
{
    uint8_t ov = ve->prev_variant;
    if (ov != nv) {
        if (ov == 0u && nv > 0u) {
            c->active_hyst_count++;
        } else if (ov > 0u && nv == 0u && c->active_hyst_count > 0u) {
            c->active_hyst_count--;
        }
        ve->prev_variant = nv;
    }
}

static int32_t ly_apply_firewall(struct gb_layout_ctx *c, uint32_t h, uint32_t s, int32_t raw_pref,
                                 int32_t min_w, int32_t max_w, bool is_cold)
{
    int32_t clamped = ly_clamp_i32(raw_pref, min_w, max_w);
    enum gb_layout_firewall fw = (enum gb_layout_firewall)(c->hot[s].meta & LY_META_FW_MASK);
    if (is_cold || fw == GB_LAYOUT_FW_NONE || fw == GB_LAYOUT_FW_ISOLATED) {
        ly_set_fw_stable(c, h, s, clamped);
        return clamped;
    }
    int32_t stable = ly_fw_stable_h(c, h);
    if (fw == GB_LAYOUT_FW_FIXED) {
        return ly_clamp_i32(stable, min_w, max_w);
    }
    if (fw == GB_LAYOUT_FW_TABULAR) {
        if (clamped > stable) {
            stable = clamped;
            ly_set_fw_stable(c, h, s, stable);
        }
        return ly_clamp_i32(stable, min_w, max_w);
    }
    int32_t deadband = ly_hyst_sp_h(c, h);
    if (deadband <= 0) {
        deadband = 8 * GB_LAYOUT_SP_PER_LPX;
    }
    if (clamped > stable || clamped < stable - deadband) {
        stable = clamped;
        ly_set_fw_stable(c, h, s, stable);
    }
    return ly_clamp_i32(stable, min_w, max_w);
}

static void ly_measure_leaf_h(struct gb_layout_ctx *ctx, uint32_t h, uint32_t s,
                              int32_t max_avail_w_sp, int32_t max_avail_h_sp, int32_t fb_w,
                              int32_t fb_h, struct gb_layout_measure_out *out)
{
    const struct ly_cold_node *cb = &ctx->cold[h];
    enum gb_layout_node_kind kind = ly_hot_kind(&ctx->hot[s]);
    if (!ly_is_container_kind(kind) && (cb->u.text.meas_flags & 0x8000u) != 0u) {
        uint32_t midx = ly_get_meas_idx(ctx, h);
        if (midx == LY_NO_U32) {
            *out = (struct gb_layout_measure_out){.min_w_sp = 0,
                                                  .pref_w_sp = fb_w,
                                                  .min_h_sp = 0,
                                                  .pref_h_sp = fb_h,
                                                  .baseline_sp = 0};
            return;
        }
        const struct ly_meas_ext *me = &ctx->meas_pool[midx];
        struct gb_layout_measure_out mout = {
            .min_w_sp = 0,
            .pref_w_sp = -1,
            .min_h_sp = 0,
            .pref_h_sp = -1,
            .baseline_sp = 0,
        };
        gb_layout_node_id hid = ly_make_handle(ctx->h_gen[h], h);
        uint64_t udata = (ctx->h_user_data != nullptr) ? ctx->h_user_data[h] : 0u;
        me->fn(me->ctx, hid, udata, max_avail_w_sp, max_avail_h_sp, &mout);
        bool bad = mout.pref_w_sp < 0 || mout.pref_h_sp < 0 || mout.min_w_sp < 0 ||
                   mout.min_h_sp < 0 || mout.baseline_sp < 0 || mout.pref_w_sp > LY_MAX_COORD_SP ||
                   mout.pref_h_sp > LY_MAX_COORD_SP || mout.min_w_sp > LY_MAX_COORD_SP ||
                   mout.min_h_sp > LY_MAX_COORD_SP || mout.baseline_sp > LY_MAX_COORD_SP;
        if (bad) {
            ly_record_diag(ctx, GB_LAYOUT_DIAG_QUARANTINED_MEASURE, hid, true);
            mout.pref_w_sp =
                (mout.pref_w_sp < 0) ? fb_w : ly_min_i32(mout.pref_w_sp, LY_MAX_COORD_SP);
            mout.pref_h_sp =
                (mout.pref_h_sp < 0) ? fb_h : ly_min_i32(mout.pref_h_sp, LY_MAX_COORD_SP);
            mout.min_w_sp = (mout.min_w_sp < 0) ? 0 : ly_min_i32(mout.min_w_sp, LY_MAX_COORD_SP);
            mout.min_h_sp = (mout.min_h_sp < 0) ? 0 : ly_min_i32(mout.min_h_sp, LY_MAX_COORD_SP);
            mout.baseline_sp =
                (mout.baseline_sp < 0) ? 0 : ly_min_i32(mout.baseline_sp, LY_MAX_COORD_SP);
        }
        if (mout.min_w_sp > mout.pref_w_sp) {
            mout.pref_w_sp = mout.min_w_sp;
        }
        if (mout.min_h_sp > mout.pref_h_sp) {
            mout.pref_h_sp = mout.min_h_sp;
        }
        *out = mout;
        return;
    }

    if (kind != GB_LAYOUT_KIND_LEAF_TEXT ||
        (cb->u.text.text_glyphs == 0u && cb->u.text.glyph_adv_lpx == 0u)) {
        *out = (struct gb_layout_measure_out){
            .min_w_sp = 0, .pref_w_sp = fb_w, .min_h_sp = 0, .pref_h_sp = fb_h, .baseline_sp = 0};
        return;
    }

    int32_t adv_sp = ((cb->u.text.glyph_adv_lpx > 0u) ? (int32_t)cb->u.text.glyph_adv_lpx : 7) *
                     GB_LAYOUT_SP_PER_LPX;
    int32_t lh_sp =
        ((cb->u.text.line_h_lpx > 0u) ? (int32_t)cb->u.text.line_h_lpx : 16) * GB_LAYOUT_SP_PER_LPX;
    int32_t glyphs = (int32_t)cb->u.text.text_glyphs;
    if (glyphs <= 0) {
        *out = (struct gb_layout_measure_out){
            .min_w_sp = 0, .pref_w_sp = 0, .min_h_sp = 0, .pref_h_sp = lh_sp, .baseline_sp = 0};
        return;
    }
    int64_t fw64 = (int64_t)glyphs * (int64_t)adv_sp;
    int32_t full_w = (fw64 > (int64_t)LY_MAX_COORD_SP) ? LY_MAX_COORD_SP : (int32_t)fw64;
    if ((cb->u.text.meas_flags & 0x4000u) == 0u || max_avail_w_sp <= 0 ||
        full_w <= max_avail_w_sp) {
        *out = (struct gb_layout_measure_out){.min_w_sp = 0,
                                              .pref_w_sp = full_w,
                                              .min_h_sp = 0,
                                              .pref_h_sp = lh_sp,
                                              .baseline_sp = 0};
        return;
    }
    int32_t cpl = max_avail_w_sp / adv_sp;
    if (cpl < 1) {
        cpl = 1;
    }
    int32_t lines = (glyphs + cpl - 1) / cpl;
    int64_t th64 = (int64_t)lines * (int64_t)lh_sp;
    *out = (struct gb_layout_measure_out){
        .min_w_sp = 0,
        .pref_w_sp = cpl * adv_sp,
        .min_h_sp = 0,
        .pref_h_sp = (th64 > (int64_t)LY_MAX_COORD_SP) ? LY_MAX_COORD_SP : (int32_t)th64,
        .baseline_sp = 0,
    };
}

static inline void ly_mark_parent_env_dirty(struct gb_layout_ctx *ctx, uint32_t h)
{
    ctx->any_dirty = true;
    ly_bump_hfw_epoch(ctx);
    if (!ctx->schedule_baked) {
        return;
    }
    bool wide = ctx->wide_ids;
    uint32_t ph = ly_idx_get(ctx->h_parent, wide, h);
    if (ph == LY_NO_U32) {
        return;
    }
    uint32_t ps = ly_idx_get(ctx->h_to_slot, wide, ph);
    if (ps == LY_NO_U32) {
        return;
    }
    uint32_t pr = ly_slot_rank(ctx, ps);
    if (pr != LY_NO_U32) {
        ly_bit_set(ctx->dirty_env_rank, pr);
        ly_bit_set(ctx->dirty_layout_rank, pr);
        ly_invalidate_rank_knot(ctx, pr);
        uint32_t gpr = ly_op_prank(&ctx->ops[pr]);
        if (gpr != LY_NO_U32 && ly_op_kind(&ctx->ops[gpr]) == GB_LAYOUT_KIND_BAR_TRIBAND &&
            (ly_op_flags(&ctx->ops[gpr]) & LY_OPF_LAST_JOINT) != 0u) {
            ly_bit_set(ctx->dirty_env_rank, gpr);
            ly_bit_set(ctx->dirty_layout_rank, gpr);
            ly_invalidate_rank_knot(ctx, gpr);
        }
    }
}

static void ly_mark_node_env_dirty(struct gb_layout_ctx *ctx, uint32_t h, uint32_t s)
{
    ctx->any_dirty = true;
    ly_bump_hfw_epoch(ctx);
    if (!ctx->schedule_baked) {
        return;
    }
    if (ly_is_container_kind(ly_hot_kind(&ctx->hot[s]))) {
        uint32_t r = ly_slot_rank(ctx, s);
        if (r != LY_NO_U32) {
            ly_bit_set(ctx->dirty_env_rank, r);
            ly_bit_set(ctx->dirty_layout_rank, r);
            ly_invalidate_rank_knot(ctx, r);
        }
        return;
    }
    ly_mark_parent_env_dirty(ctx, h);
}

/* ========================================================================== *
 * Live Topology (`add_node`, `insert_child`, `remove_node`, `reorder`)       *
 * ========================================================================== */

static uint8_t ly_encode_weight(float w, uint32_t *out_q8, bool *out_nw, bool *out_san)
{
    if (!isfinite(w) || w < 0.0f) {
        *out_san = true;
        w = (isinf(w) && w > 0.0f) ? 65535.0f : 0.0f;
    }
    if (w == 0.0f) {
        *out_q8 = 0u;
        return 0u;
    }
    if (w > 65535.0f) {
        w = 65535.0f;
    }
    uint32_t q8 = (uint32_t)(w * 256.0f + 0.5f);
    *out_q8 = q8;
    if ((q8 & 0xFu) == 0u && (q8 >> 4u) < (uint32_t)LY_WEIGHT_WIDE) {
        return (uint8_t)(q8 >> 4u);
    }
    *out_nw = true;
    return LY_WEIGHT_WIDE;
}

static gb_layout_node_id ly_insert_internal(struct gb_layout_ctx *ctx, gb_layout_node_id parent_id,
                                            uint32_t child_index,
                                            const struct gb_layout_node_spec *spec)
{
    if (ctx == nullptr) {
        return GB_LAYOUT_NO_NODE;
    }
    if (spec == nullptr) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_SANITIZED_SPEC, GB_LAYOUT_NO_NODE, false);
        return GB_LAYOUT_NO_NODE;
    }
    bool wide = ctx->wide_ids;
    uint32_t ph = LY_NO_U32, ps = LY_NO_U32;
    if (ctx->live_count == 0u) {
        if (parent_id != GB_LAYOUT_NO_NODE) {
            ly_record_diag(ctx, GB_LAYOUT_DIAG_INVALID_HANDLE, parent_id, false);
            return GB_LAYOUT_NO_NODE;
        }
    } else {
        if (parent_id == GB_LAYOUT_NO_NODE) {
            ly_record_diag(ctx, GB_LAYOUT_DIAG_INVALID_TOPOLOGY, parent_id, false);
            return GB_LAYOUT_NO_NODE;
        }
        if (!ly_resolve_mut(ctx, parent_id, &ph, &ps)) {
            return GB_LAYOUT_NO_NODE;
        }
        if (!ly_is_container_kind(ly_hot_kind(&ctx->hot[ps]))) {
            ly_record_diag(ctx, GB_LAYOUT_DIAG_INVALID_TOPOLOGY, parent_id, false);
            return GB_LAYOUT_NO_NODE;
        }
    }

    bool h_from_free = (ctx->free_h_head != LY_NO_U32);
    uint32_t h;
    if (h_from_free) {
        h = ctx->free_h_head;
        ctx->free_h_head = ly_idx_get(ctx->h_parent, wide, h);
        ctx->dense_uniform_gen = false;
    } else {
        if (ctx->h_high_water >= ctx->max_nodes) {
            ly_record_diag(ctx, GB_LAYOUT_DIAG_CAPACITY_EXCEEDED, parent_id, false);
            return GB_LAYOUT_NO_NODE;
        }
        h = ctx->h_high_water++;
        ctx->h_gen[h] = ctx->cur_gen_epoch;
    }

    bool s_from_free = (ctx->free_s_head != LY_NO_U32);
    uint32_t s;
    if (s_from_free) {
        s = ctx->free_s_head;
        ctx->free_s_head = ly_idx_get(ctx->slot_to_h, wide, s);
    } else {
        s = ctx->s_high_water++;
    }
    ly_idx_set(ctx->h_to_slot, wide, h, s);
    ly_idx_set(ctx->slot_to_h, wide, s, h);
    ly_idx_set(ctx->slot_cont_rank, wide, s, LY_NO_U32);
    ctx->cold[h].wide_idx = LY_NO_U32;
    ctx->cold[h].var_idx = LY_NO_U32;
    if (ctx->h_css_idx != nullptr) {
        ctx->h_css_idx[h] = LY_NO_U32;
    }

    uint32_t v_idx = LY_NO_U32;
    uint32_t m_idx = LY_NO_U32;
    uint32_t css_idx = LY_NO_U32;
    gb_layout_node_id my_id = ly_make_handle(ctx->h_gen[h], h);
    bool sanitized = false;

    enum gb_layout_node_kind kind = spec->kind;
    if ((uint8_t)kind > (uint8_t)GB_LAYOUT_KIND_LEAF_TEXT) {
        kind = GB_LAYOUT_KIND_LEAF_BOX;
        sanitized = true;
    }
    enum gb_layout_band_role band = spec->band;
    if ((uint8_t)band > (uint8_t)GB_LAYOUT_BAND_END) {
        band = GB_LAYOUT_BAND_NONE;
        sanitized = true;
    }
    enum gb_layout_axis axis = spec->axis;
    if ((uint8_t)axis > (uint8_t)GB_LAYOUT_AXIS_SCROLL) {
        axis = GB_LAYOUT_AXIS_ROW;
        sanitized = true;
    }
    enum gb_layout_dir dir = spec->dir;
    if ((uint8_t)dir > (uint8_t)GB_LAYOUT_DIR_RTL) {
        dir = GB_LAYOUT_DIR_LTR;
        sanitized = true;
    }
    enum gb_layout_align align_c = spec->align_cross;
    if ((uint8_t)align_c > (uint8_t)GB_LAYOUT_ALIGN_BASELINE) {
        align_c = GB_LAYOUT_ALIGN_START;
        sanitized = true;
    }
    enum gb_layout_justify just_m = spec->justify_main;
    if ((uint8_t)just_m > (uint8_t)GB_LAYOUT_JUSTIFY_STRETCH) {
        just_m = GB_LAYOUT_JUSTIFY_START;
        sanitized = true;
    }
    enum gb_layout_firewall fw = spec->firewall;
    if ((uint8_t)fw > (uint8_t)GB_LAYOUT_FW_ISOLATED) {
        fw = GB_LAYOUT_FW_NONE;
        sanitized = true;
    }

    int16_t pl = spec->pad_l, pr = spec->pad_r, pt = spec->pad_t, pb = spec->pad_b;
    int16_t gap = spec->gap, rad = spec->corner_radius_lpx, hyst = spec->hysteresis_lpx;
    if (pl < 0 || pr < 0 || pt < 0 || pb < 0 || gap < 0 || rad < 0 || hyst < 0) {
        sanitized = true;
        if (pl < 0) {
            pl = 0;
        }
        if (pr < 0) {
            pr = 0;
        }
        if (pt < 0) {
            pt = 0;
        }
        if (pb < 0) {
            pb = 0;
        }
        if (gap < 0) {
            gap = 0;
        }
        if (rad < 0) {
            rad = 0;
        }
        if (hyst < 0) {
            hyst = 0;
        }
    }

    uint8_t gcols = spec->grid_cols;
    if (ly_is_container_kind(kind) && axis == GB_LAYOUT_AXIS_GRID && gcols == 0u) {
        gcols = 1u;
        sanitized = true;
    } else if (gcols == 0u) {
        gcols = 1u;
    }

    if (spec->min_w < 0 || spec->pref_w < 0 || spec->min_h < 0 || spec->pref_h < 0 ||
        spec->max_w < 0 || spec->max_h < 0) {
        sanitized = true;
    }
    if (spec->max_w > 0 && spec->max_w < GB_LAYOUT_UNBOUNDED_LPX && spec->min_w > spec->max_w) {
        sanitized = true;
    }
    if (spec->max_h > 0 && spec->max_h < GB_LAYOUT_UNBOUNDED_LPX && spec->min_h > spec->max_h) {
        sanitized = true;
    }

    bool exp_max_w = ((spec->css_flags & GB_LAYOUT_CSS_EXPLICIT_MAX_W) != 0u) ||
                     (spec->css_len != nullptr &&
                      spec->css_len->units[GB_LAYOUT_SLOT_MAX_W] == (uint8_t)GB_LAYOUT_LEN_PX);
    bool exp_max_h = ((spec->css_flags & GB_LAYOUT_CSS_EXPLICIT_MAX_H) != 0u) ||
                     (spec->css_len != nullptr &&
                      spec->css_len->units[GB_LAYOUT_SLOT_MAX_H] == (uint8_t)GB_LAYOUT_LEN_PX);
    int32_t max_w_sp = ((!exp_max_w && spec->max_w <= 0) || spec->max_w >= GB_LAYOUT_UNBOUNDED_LPX)
                           ? LY_INF_SP
                           : ly_lpx_to_sp(spec->max_w);
    int32_t min_w_sp = ly_clamp_i32(ly_lpx_to_sp(spec->min_w), 0, max_w_sp);
    bool explicit_w = (spec->pref_w > 0) || ((spec->css_flags & GB_LAYOUT_CSS_EXPLICIT_W) != 0u) ||
                      (spec->css_len != nullptr &&
                       spec->css_len->units[GB_LAYOUT_SLOT_WIDTH] == (uint8_t)GB_LAYOUT_LEN_PX);
    int32_t pref_w_sp = ly_clamp_i32(ly_lpx_to_sp(spec->pref_w), min_w_sp, max_w_sp);

    int32_t max_h_sp = ((!exp_max_h && spec->max_h <= 0) || spec->max_h >= GB_LAYOUT_UNBOUNDED_LPX)
                           ? LY_INF_SP
                           : ly_lpx_to_sp(spec->max_h);
    int32_t min_h_sp = ly_clamp_i32(ly_lpx_to_sp(spec->min_h), 0, max_h_sp);
    bool explicit_h = ((spec->css_flags & GB_LAYOUT_CSS_EXPLICIT_H) != 0u) ||
                      (spec->css_len != nullptr &&
                       spec->css_len->units[GB_LAYOUT_SLOT_HEIGHT] == (uint8_t)GB_LAYOUT_LEN_PX);
    int32_t pref_h_sp = ly_clamp_i32(ly_lpx_to_sp(spec->pref_h), min_h_sp, max_h_sp);

    uint32_t grow_q8 = 0u, shrink_q8 = 0u;
    bool pad_wide = ly_is_container_kind(kind) &&
                    (pl >= 255 || pr >= 255 || pt >= 255 || pb >= 255 || gap >= 255);
    bool nw_extra = (rad >= 255 || hyst >= 255 || pad_wide || spec->baseline_lpx >= LY_ASC_WIDE);
    uint8_t grow_enc = ly_encode_weight(spec->grow_weight, &grow_q8, &nw_extra, &sanitized);
    uint8_t shrink_enc = ly_encode_weight(spec->shrink_weight, &shrink_q8, &nw_extra, &sanitized);

    uint8_t vcnt = spec->variant_count;
    if (vcnt > GB_LAYOUT_MAX_VARIANTS) {
        vcnt = GB_LAYOUT_MAX_VARIANTS;
        sanitized = true;
    }

    bool var_h_diff = false;
    if (vcnt >= 2u) {
        v_idx = ly_alloc_var(ctx);
        if (v_idx == LY_NO_U32) {
            goto fail_cap;
        }
        struct ly_var_ext *ve = &ctx->var_pool[v_idx];
        ve->variant_count = vcnt;
        int32_t prev_m = INT32_MAX, first_c = -1;
        uint8_t vmask = 0u;
        for (uint8_t v = 0u; v < vcnt; ++v) {
            if (spec->variants[v].main_lpx < 0 || spec->variants[v].cross_lpx < 0) {
                sanitized = true;
            }
            int32_t msp = spec->variants[v].visible ? ly_lpx_to_sp(spec->variants[v].main_lpx) : 0;
            if (v > 0u && spec->variants[v].visible && msp > prev_m) {
                sanitized = true;
                msp = prev_m;
            }
            if (spec->variants[v].visible) {
                prev_m = msp;
                vmask |= (uint8_t)(1u << v);
            }
            int32_t csp = ly_lpx_to_sp(spec->variants[v].cross_lpx);
            if (first_c < 0) {
                first_c = csp;
            } else if (spec->variants[v].visible && csp != first_c) {
                var_h_diff = true;
            }
            ve->main_sp[v] = msp;
            ve->cross_sp[v] = csp;
        }
        ve->vis_mask = vmask;
    }

    if (spec->user_data != 0u) {
        if (!ly_ensure_user_data(ctx)) {
            goto fail_cap;
        }
        ctx->h_user_data[h] = spec->user_data;
    } else if (ctx->h_user_data != nullptr) {
        ctx->h_user_data[h] = 0u;
    }

    bool need_css_len = (spec->css_len != nullptr) || (spec->measure_f64_fn != nullptr);
    bool need_grid_ext = ly_is_container_kind(kind) && axis == GB_LAYOUT_AXIS_GRID &&
                         (spec->grid_tracks != nullptr) &&
                         (spec->grid_tracks->col_count > 0u || spec->grid_tracks->row_count > 0u ||
                          spec->grid_tracks->grid_rows > 0u || spec->grid_tracks->grid_cols > 255u);
    bool need_css = (spec->css_flags != 0u) || need_css_len || need_grid_ext ||
                    (spec->has_align_self && spec->align_self != GB_LAYOUT_ALIGN_AUTO) ||
                    (spec->align_content != GB_LAYOUT_JUSTIFY_START) ||
                    ((uint8_t)just_m > (uint8_t)GB_LAYOUT_JUSTIFY_SPACE_BETWEEN) ||
                    (ly_is_container_kind(kind) && axis == GB_LAYOUT_AXIS_SCROLL) ||
                    spec->margin_l != 0 || spec->margin_r != 0 || spec->margin_t != 0 ||
                    spec->margin_b != 0 || spec->scroll_x_sp != 0 || spec->scroll_y_sp != 0;
    if (need_css) {
        css_idx = ly_ensure_css(ctx, h);
        if (css_idx == LY_NO_U32) {
            goto fail_cap;
        }
        struct ly_css_ext *ce = &ctx->css_pool[css_idx];
        int16_t rg = (spec->row_gap < 0) ? 0 : spec->row_gap;
        int16_t cg = (spec->col_gap < 0) ? 0 : spec->col_gap;
        if (spec->row_gap < 0 || spec->col_gap < 0) {
            sanitized = true;
        }
        ce->margin_l_sp = ly_signed_lpx_to_sp(spec->margin_l);
        ce->margin_r_sp = ly_signed_lpx_to_sp(spec->margin_r);
        ce->margin_t_sp = ly_signed_lpx_to_sp(spec->margin_t);
        ce->margin_b_sp = ly_signed_lpx_to_sp(spec->margin_b);
        ce->row_gap_sp = ly_lpx_to_sp(rg);
        ce->col_gap_sp = ly_lpx_to_sp(cg);
        ce->scroll_x_sp = ly_max_i32(0, spec->scroll_x_sp);
        ce->scroll_y_sp = ly_max_i32(0, spec->scroll_y_sp);
        ce->scroll_max_x_sp = 0;
        ce->scroll_max_y_sp = 0;
        ce->css_flags = spec->css_flags;
        if (ly_is_container_kind(kind) && axis == GB_LAYOUT_AXIS_SCROLL &&
            (ce->css_flags & (GB_LAYOUT_CSS_SCROLL_X | GB_LAYOUT_CSS_SCROLL_Y)) == 0u) {
            ce->css_flags |= GB_LAYOUT_CSS_SCROLL_Y;
        }
        if (spec->has_align_self) {
            enum gb_layout_align as = spec->align_self;
            if ((uint8_t)as > (uint8_t)GB_LAYOUT_ALIGN_AUTO) {
                as = GB_LAYOUT_ALIGN_AUTO;
                sanitized = true;
            }
            ce->align_self = (uint8_t)as;
        } else {
            ce->align_self = (uint8_t)GB_LAYOUT_ALIGN_AUTO;
        }
        enum gb_layout_justify ac = spec->align_content;
        if ((uint8_t)ac > (uint8_t)GB_LAYOUT_JUSTIFY_STRETCH) {
            ac = GB_LAYOUT_JUSTIFY_START;
            sanitized = true;
        }
        ce->align_content = (uint8_t)ac;
        ce->justify_ext = (uint8_t)just_m;

        if (need_css_len) {
            uint32_t li = ly_ensure_css_len(ctx, h);
            if (li == LY_NO_U32) {
                goto fail_cap;
            }
            struct ly_css_len_ext *le = &ctx->ext_state->len_pool[li];
            if (spec->css_len != nullptr) {
                memcpy(le->val, spec->css_len->values, sizeof(le->val));
                memcpy(le->unit, spec->css_len->units, sizeof(le->unit));
                memcpy(le->border, spec->css_len->border, sizeof(le->border));
                le->grow_f64 = spec->css_len->has_f64_weights ? spec->css_len->grow_f64
                                                              : (double)spec->grow_weight;
                le->shrink_f64 = spec->css_len->has_f64_weights ? spec->css_len->shrink_f64
                                                                : (double)spec->shrink_weight;
                le->has_f64_weights = spec->css_len->has_f64_weights;
                le->has_f64_scroll = spec->css_len->has_f64_scroll;
                le->scroll_f64[0] = spec->css_len->has_f64_scroll
                                        ? spec->css_len->scroll_f64[0]
                                        : ((double)ce->scroll_x_sp / 120.0);
                le->scroll_f64[1] = spec->css_len->has_f64_scroll
                                        ? spec->css_len->scroll_f64[1]
                                        : ((double)ce->scroll_y_sp / 120.0);
            } else {
                /* Populate from basic spec fields */
                if (explicit_w) {
                    le->unit[GB_LAYOUT_SLOT_WIDTH] = (uint8_t)GB_LAYOUT_LEN_PX;
                    le->val[GB_LAYOUT_SLOT_WIDTH] = (double)spec->pref_w;
                }
                if (explicit_h) {
                    le->unit[GB_LAYOUT_SLOT_HEIGHT] = (uint8_t)GB_LAYOUT_LEN_PX;
                    le->val[GB_LAYOUT_SLOT_HEIGHT] = (double)spec->pref_h;
                }
                if (spec->min_w > 0) {
                    le->unit[GB_LAYOUT_SLOT_MIN_W] = (uint8_t)GB_LAYOUT_LEN_PX;
                    le->val[GB_LAYOUT_SLOT_MIN_W] = (double)spec->min_w;
                }
                if (spec->min_h > 0) {
                    le->unit[GB_LAYOUT_SLOT_MIN_H] = (uint8_t)GB_LAYOUT_LEN_PX;
                    le->val[GB_LAYOUT_SLOT_MIN_H] = (double)spec->min_h;
                }
                if (exp_max_w || (spec->max_w > 0 && spec->max_w < GB_LAYOUT_UNBOUNDED_LPX)) {
                    le->unit[GB_LAYOUT_SLOT_MAX_W] = (uint8_t)GB_LAYOUT_LEN_PX;
                    le->val[GB_LAYOUT_SLOT_MAX_W] = (double)spec->max_w;
                }
                if (exp_max_h || (spec->max_h > 0 && spec->max_h < GB_LAYOUT_UNBOUNDED_LPX)) {
                    le->unit[GB_LAYOUT_SLOT_MAX_H] = (uint8_t)GB_LAYOUT_LEN_PX;
                    le->val[GB_LAYOUT_SLOT_MAX_H] = (double)spec->max_h;
                }
                le->val[GB_LAYOUT_SLOT_PAD_T] = (double)pt;
                le->val[GB_LAYOUT_SLOT_PAD_R] = (double)pr;
                le->val[GB_LAYOUT_SLOT_PAD_B] = (double)pb;
                le->val[GB_LAYOUT_SLOT_PAD_L] = (double)pl;
                le->val[GB_LAYOUT_SLOT_MAR_T] = (double)spec->margin_t;
                le->val[GB_LAYOUT_SLOT_MAR_R] = (double)spec->margin_r;
                le->val[GB_LAYOUT_SLOT_MAR_B] = (double)spec->margin_b;
                le->val[GB_LAYOUT_SLOT_MAR_L] = (double)spec->margin_l;
                bool sep_g = (spec->css_flags & GB_LAYOUT_CSS_SEPARATE_GAPS) != 0u;
                le->val[GB_LAYOUT_SLOT_COL_GAP] = (double)(sep_g ? cg : gap);
                le->val[GB_LAYOUT_SLOT_ROW_GAP] = (double)(sep_g ? rg : gap);
                le->grow_f64 = (double)spec->grow_weight;
                le->shrink_f64 = (double)spec->shrink_weight;
                le->scroll_f64[0] = (double)ce->scroll_x_sp / 120.0;
                le->scroll_f64[1] = (double)ce->scroll_y_sp / 120.0;
            }
            le->measure_f64_fn = spec->measure_f64_fn;
            le->measure_f64_ctx = spec->measure_ctx;
        }
        if (need_grid_ext) {
            uint32_t gi = ly_ensure_grid(ctx, h);
            if (gi == LY_NO_U32) {
                goto fail_cap;
            }
            struct ly_grid_ext *ge = &ctx->ext_state->grid_pool[gi];
            const struct gb_layout_grid_tracks *gt = spec->grid_tracks;
            ge->grid_cols = gt->grid_cols;
            ge->grid_rows = gt->grid_rows;
            ge->col_count = (gt->col_count <= GB_LAYOUT_MAX_GRID_TRACKS)
                                ? gt->col_count
                                : (uint8_t)GB_LAYOUT_MAX_GRID_TRACKS;
            ge->row_count = (gt->row_count <= GB_LAYOUT_MAX_GRID_TRACKS)
                                ? gt->row_count
                                : (uint8_t)GB_LAYOUT_MAX_GRID_TRACKS;
            if (ge->col_count > 0u) {
                memcpy(ge->cols, gt->cols, (size_t)ge->col_count * sizeof(struct gb_layout_track));
            }
            if (ge->row_count > 0u) {
                memcpy(ge->rows, gt->rows, (size_t)ge->row_count * sizeof(struct gb_layout_track));
            }
        }
    }

    int8_t asc_i8 =
        (spec->baseline_lpx <= 0)
            ? LY_ASC_NONE
            : ((spec->baseline_lpx < LY_ASC_WIDE) ? (int8_t)spec->baseline_lpx : LY_ASC_WIDE);

    ctx->hot[s] = (struct ly_hot_node){0};
    ctx->cold[h] = (struct ly_cold_node){
        .wide_idx = LY_NO_U32,
        .var_idx = v_idx,
        .priority = spec->priority,
        .corner_r_u8 = (rad < 255) ? (uint8_t)rad : 255u,
        .hyst_u8 = (hyst < 255) ? (uint8_t)hyst : 255u,
    };

    if (ly_is_container_kind(kind)) {
        uint8_t just_2b = ((uint8_t)just_m <= 3u) ? (uint8_t)just_m : 0u;
        ctx->cold[h].u.cont.pad_l = (pl < 255) ? (uint8_t)pl : LY_PAD_WIDE;
        ctx->cold[h].u.cont.pad_r = (pr < 255) ? (uint8_t)pr : LY_PAD_WIDE;
        ctx->cold[h].u.cont.pad_t = (pt < 255) ? (uint8_t)pt : LY_PAD_WIDE;
        ctx->cold[h].u.cont.pad_b = (pb < 255) ? (uint8_t)pb : LY_PAD_WIDE;
        ctx->cold[h].u.cont.gap = (gap < 255) ? (uint8_t)gap : LY_PAD_WIDE;
        ctx->cold[h].u.cont.layout_pack =
            (uint8_t)(((uint32_t)axis & 7u) | (((uint32_t)align_c & 7u) << 3u) |
                      (((uint32_t)just_2b & 3u) << 6u));
        ctx->slot_fast[s] = (struct ly_slot_fast4){
            .val = (uint16_t)((int32_t)pl + (int32_t)pr),
            .aux = gcols,
            .ascent_i8 = asc_i8,
        };
    } else {
        uint16_t mf = spec->text_wrap ? 0x4000u : 0u;
        if (spec->measure_fn != nullptr) {
            m_idx = ly_alloc_meas(ctx);
            if (m_idx == LY_NO_U32) {
                goto fail_cap;
            }
            ctx->meas_pool[m_idx].fn = spec->measure_fn;
            ctx->meas_pool[m_idx].ctx = spec->measure_ctx;
            if (m_idx >= (uint32_t)LY_MEAS_WIDE) {
                nw_extra = true;
                mf |= (uint16_t)(0x8000u | LY_MEAS_WIDE);
            } else {
                mf |= (uint16_t)(0x8000u | m_idx);
            }
        }
        if (kind == GB_LAYOUT_KIND_LEAF_TEXT) {
            ctx->cold[h].u.text.text_glyphs = spec->text_glyphs;
            ctx->cold[h].u.text.glyph_adv_lpx = spec->glyph_adv_lpx;
            ctx->cold[h].u.text.line_h_lpx = spec->line_h_lpx;
            ctx->cold[h].u.text.meas_flags = mf;
            uint8_t eff_adv = (spec->glyph_adv_lpx > 0u) ? spec->glyph_adv_lpx : 7u;
            ctx->slot_fast[s] = (struct ly_slot_fast4){
                .val = spec->text_glyphs,
                .aux = spec->text_wrap ? 0u : eff_adv,
                .ascent_i8 = asc_i8,
            };
        } else {
            ctx->cold[h].u.text.text_glyphs = 0u;
            ctx->cold[h].u.text.glyph_adv_lpx = 0u;
            ctx->cold[h].u.text.line_h_lpx = 0u;
            ctx->cold[h].u.text.meas_flags = mf;
            ctx->slot_fast[s] = (struct ly_slot_fast4){.val = 0u, .aux = 0u, .ascent_i8 = asc_i8};
        }
    }

    uint8_t hflags = (uint8_t)((uint8_t)kind & LY_FL_KIND_MASK);
    if (spec->visible) {
        hflags |= LY_FL_SPEC_VIS;
    }
    if (vcnt >= 2u && v_idx != LY_NO_U32) {
        hflags |= LY_FL_HAS_VAR;
    }
    bool wrap_row = ly_is_container_kind(kind) && axis == GB_LAYOUT_AXIS_ROW &&
                    (spec->css_flags & GB_LAYOUT_CSS_WRAP) != 0u;
    if ((!ly_is_container_kind(kind) && spec->text_wrap) ||
        (ly_is_container_kind(kind) && axis == GB_LAYOUT_AXIS_FLOW) || wrap_row || var_h_diff) {
        hflags |= LY_FL_HAS_HFW;
    }
    if (spec->interactive) {
        hflags |= LY_FL_INTERACTIVE;
    }
    if (spec->opaque) {
        hflags |= LY_FL_OPAQUE;
    }

    uint8_t meta =
        (uint8_t)(((uint8_t)fw & LY_META_FW_MASK) | ((uint32_t)band << LY_META_BAND_SHIFT));
    if (explicit_w) {
        meta |= LY_META_EXPLICIT_W;
    }
    if (dir == GB_LAYOUT_DIR_RTL) {
        meta |= LY_META_RTL;
    }

    ctx->hot[s].flags = hflags;
    ctx->hot[s].meta = meta;
    ctx->hot[s].grow_enc = grow_enc;
    ctx->hot[s].shrink_enc = shrink_enc;

    uint16_t umw0, upw0, uxw = LY_LPX16_INF, umh0, uph0, uxh = LY_LPX16_INF;
    bool spec_w_fits = ly_sp_to_lpx16(min_w_sp, &umw0) && ly_sp_to_lpx16(pref_w_sp, &upw0) &&
                       ly_sp_to_lpx16(max_w_sp, &uxw);
    bool spec_h_fits = ly_sp_to_lpx16(min_h_sp, &umh0) && ly_sp_to_lpx16(pref_h_sp, &uph0) &&
                       ly_sp_to_lpx16(max_h_sp, &uxh);
    bool max_fits = ly_sp_to_lpx16(max_w_sp, &uxw) && ly_sp_to_lpx16(max_h_sp, &uxh);

    if (!spec_w_fits || !spec_h_fits || nw_extra) {
        uint32_t widx = ly_ensure_wide(ctx, h, s);
        if (widx == LY_NO_U32) {
            goto fail_cap;
        }
        ctx->wide_pool[widx].meas_idx = m_idx;
    }

    int32_t orig_spec_min_w = min_w_sp, orig_spec_min_h = min_h_sp;
    int32_t meas_ascent_sp = INT32_MIN;
    if (kind == GB_LAYOUT_KIND_LEAF_TEXT ||
        (kind == GB_LAYOUT_KIND_LEAF_BOX &&
         (spec->measure_fn != nullptr || spec->measure_f64_fn != nullptr))) {
        struct ly_css_len_ext *le_ins = ly_css_len_get_h(ctx, h);
        if (le_ins != nullptr && le_ins->measure_f64_fn != nullptr) {
            struct gb_layout_measure_f64_out mf = {0};
            uint64_t udata = (ctx->h_user_data != nullptr) ? ctx->h_user_data[h] : 0u;
            le_ins->measure_f64_fn(le_ins->measure_f64_ctx, my_id, udata, HUGE_VAL, HUGE_VAL, &mf);
            le_ins->intr_min_w = (isfinite(mf.min_w) && mf.min_w >= 0.0) ? mf.min_w : 0.0;
            le_ins->intr_pref_w = (isfinite(mf.pref_w) && mf.pref_w >= 0.0) ? mf.pref_w : 0.0;
            le_ins->intr_max_w = (isfinite(mf.max_w) && mf.max_w >= le_ins->intr_min_w)
                                     ? mf.max_w
                                     : le_ins->intr_pref_w;
            le_ins->intr_min_h = (isfinite(mf.min_h) && mf.min_h >= 0.0) ? mf.min_h : 0.0;
            le_ins->intr_pref_h = (isfinite(mf.pref_h) && mf.pref_h >= 0.0) ? mf.pref_h : 0.0;
            le_ins->intr_max_h = (isfinite(mf.max_h) && mf.max_h >= le_ins->intr_min_h)
                                     ? mf.max_h
                                     : le_ins->intr_pref_h;
            le_ins->intr_base_x = isfinite(mf.baseline_x) ? mf.baseline_x : 0.0;
            le_ins->intr_base_y = isfinite(mf.baseline_y) ? mf.baseline_y : 0.0;
            le_ins->has_intr_base = mf.has_baseline;
        }
        struct gb_layout_measure_out mout = {0};
        if (le_ins != nullptr && le_ins->measure_f64_fn != nullptr) {
            double pad_x = le_ins->border[1] + le_ins->border[3] +
                           ((le_ins->unit[GB_LAYOUT_SLOT_PAD_L] == GB_LAYOUT_LEN_PX)
                                ? le_ins->val[GB_LAYOUT_SLOT_PAD_L]
                                : 0.0) +
                           ((le_ins->unit[GB_LAYOUT_SLOT_PAD_R] == GB_LAYOUT_LEN_PX)
                                ? le_ins->val[GB_LAYOUT_SLOT_PAD_R]
                                : 0.0);
            double pad_y = le_ins->border[0] + le_ins->border[2] +
                           ((le_ins->unit[GB_LAYOUT_SLOT_PAD_T] == GB_LAYOUT_LEN_PX)
                                ? le_ins->val[GB_LAYOUT_SLOT_PAD_T]
                                : 0.0) +
                           ((le_ins->unit[GB_LAYOUT_SLOT_PAD_B] == GB_LAYOUT_LEN_PX)
                                ? le_ins->val[GB_LAYOUT_SLOT_PAD_B]
                                : 0.0);
            double pad_t =
                le_ins->border[0] + ((le_ins->unit[GB_LAYOUT_SLOT_PAD_T] == GB_LAYOUT_LEN_PX)
                                         ? le_ins->val[GB_LAYOUT_SLOT_PAD_T]
                                         : 0.0);
            le_ins->fw_stable_w_f64 = le_ins->intr_pref_w + pad_x;
            le_ins->has_fw_f64 = true;
            mout.min_w_sp = ly_f64_to_sp120(le_ins->intr_min_w + pad_x);
            mout.pref_w_sp = ly_f64_to_sp120(le_ins->intr_pref_w + pad_x);
            mout.min_h_sp = ly_f64_to_sp120(le_ins->intr_min_h + pad_y);
            mout.pref_h_sp = ly_f64_to_sp120(le_ins->intr_pref_h + pad_y);
            mout.baseline_sp =
                le_ins->has_intr_base ? ly_f64_to_sp120(le_ins->intr_base_y + pad_t) : 0;
        } else if (spec->measure_fn != nullptr || kind == GB_LAYOUT_KIND_LEAF_TEXT) {
            ly_measure_leaf_h(ctx, h, s, 0, 0, pref_w_sp, pref_h_sp, &mout);
        }
        if (mout.min_w_sp > min_w_sp) {
            min_w_sp = ly_clamp_i32(mout.min_w_sp, 0, max_w_sp);
        }
        if (mout.min_h_sp > min_h_sp) {
            min_h_sp = ly_clamp_i32(mout.min_h_sp, 0, max_h_sp);
        }
        int32_t tw = explicit_w ? pref_w_sp : mout.pref_w_sp;
        pref_w_sp = ly_clamp_i32(tw, min_w_sp, max_w_sp);
        int32_t th = explicit_h ? pref_h_sp : ly_max_i32(pref_h_sp, mout.pref_h_sp);
        pref_h_sp = ly_clamp_i32(th, min_h_sp, max_h_sp);
        if (spec->baseline_lpx <= 0 && mout.baseline_sp > 0) {
            meas_ascent_sp = mout.baseline_sp;
        }
    } else if (!ly_is_container_kind(kind) && vcnt >= 2u && v_idx != LY_NO_U32 && !explicit_w) {
        if (ctx->var_pool[v_idx].main_sp[0] > 0) {
            pref_w_sp = ly_clamp_i32(ctx->var_pool[v_idx].main_sp[0], min_w_sp, max_w_sp);
        }
        if (ctx->var_pool[v_idx].cross_sp[0] > 0) {
            pref_h_sp = ly_clamp_i32(ly_max_i32(pref_h_sp, ctx->var_pool[v_idx].cross_sp[0]),
                                     min_h_sp, max_h_sp);
        }
    }

    int32_t store_spec_min_w = (spec->measure_fn != nullptr || spec->measure_f64_fn != nullptr)
                                   ? orig_spec_min_w
                                   : min_w_sp;
    int32_t store_spec_min_h = (spec->measure_fn != nullptr || spec->measure_f64_fn != nullptr)
                                   ? orig_spec_min_h
                                   : min_h_sp;

    bool post_fits = ly_sp_to_lpx16(min_w_sp, &umw0) && ly_sp_to_lpx16(pref_w_sp, &upw0) &&
                     ly_sp_to_lpx16(min_h_sp, &umh0) && ly_sp_to_lpx16(pref_h_sp, &uph0);
    if (!post_fits && ctx->cold[h].wide_idx == LY_NO_U32) {
        uint32_t widx = ly_ensure_wide(ctx, h, s);
        if (widx == LY_NO_U32) {
            goto fail_cap;
        }
        ctx->wide_pool[widx].meas_idx = m_idx;
    }

    ctx->hot[s].max_w = max_fits ? uxw : LY_LPX16_WIDE;
    ctx->hot[s].max_h = max_fits ? uxh : LY_LPX16_WIDE;
    if (!max_fits) {
        ctx->hot[s].meta |= LY_META_HAS_WIDE;
        ctx->hot_wide_count++;
    }

    ly_set_spec_w(ctx, h, s, store_spec_min_w, pref_w_sp, max_w_sp);
    ly_set_spec_h(ctx, h, s, store_spec_min_h, pref_h_sp, max_h_sp);

    if (ctx->cold[h].wide_idx != LY_NO_U32) {
        struct ly_wide_env *we = &ctx->wide_pool[ctx->cold[h].wide_idx];
        we->spec_min_w = store_spec_min_w;
        we->spec_pref_w = pref_w_sp;
        we->spec_max_w = max_w_sp;
        we->spec_min_h = store_spec_min_h;
        we->spec_pref_h = pref_h_sp;
        we->spec_max_h = max_h_sp;
        we->hot_max_w = max_w_sp;
        we->hot_max_h = max_h_sp;
        we->corner_r_lpx = (int32_t)rad;
        we->hyst_sp = ly_lpx_to_sp((int32_t)hyst);
        we->ascent_sp = (spec->baseline_lpx <= 0)
                            ? INT32_MIN
                            : ((int32_t)spec->baseline_lpx * GB_LAYOUT_SP_PER_LPX);
        we->grow_q8 = grow_q8;
        we->shrink_q8 = shrink_q8;
        we->meas_idx = m_idx;
        we->pad_l = pl;
        we->pad_r = pr;
        we->pad_t = pt;
        we->pad_b = pb;
        we->gap = gap;
        we->priority = spec->priority;
    }
    if (meas_ascent_sp != INT32_MIN) {
        ly_set_ascent_sp(ctx, h, s, meas_ascent_sp);
    }

    ly_set_fw_stable(ctx, h, s, pref_w_sp);
    ly_set_hot_env(ctx, h, s, spec->visible ? min_w_sp : 0, spec->visible ? pref_w_sp : 0,
                   spec->visible ? min_h_sp : 0, spec->visible ? pref_h_sp : 0);

    ctx->log_box[s] = (struct gb_layout_log_box){0};
    ctx->slot_out[s] = (struct gb_layout_node_out){0};
    ctx->cur_state[s] = 0u;

    ly_idx_set(ctx->h_parent, wide, h, ph);
    ly_idx_set(ctx->h_first, wide, h, LY_NO_U32);
    ly_idx_set(ctx->h_last, wide, h, LY_NO_U32);
    ly_idx_set(ctx->h_next, wide, h, LY_NO_U32);
    ly_idx_set(ctx->h_child_cnt, wide, h, 0u);

    if (ph == LY_NO_U32) {
        ctx->root_h = h;
    } else {
        uint32_t cnt = ly_idx_get(ctx->h_child_cnt, wide, ph);
        if (child_index >= cnt) {
            uint32_t tail = ly_idx_get(ctx->h_last, wide, ph);
            if (tail != LY_NO_U32) {
                ly_idx_set(ctx->h_next, wide, tail, h);
            } else {
                ly_idx_set(ctx->h_first, wide, ph, h);
            }
            ly_idx_set(ctx->h_last, wide, ph, h);
        } else if (child_index == 0u) {
            uint32_t head = ly_idx_get(ctx->h_first, wide, ph);
            ly_idx_set(ctx->h_next, wide, h, head);
            if (head == LY_NO_U32) {
                ly_idx_set(ctx->h_last, wide, ph, h);
            }
            ly_idx_set(ctx->h_first, wide, ph, h);
        } else {
            uint32_t prev_c = LY_NO_U32, cur_c = ly_idx_get(ctx->h_first, wide, ph);
            for (uint32_t i = 0u; i < child_index && cur_c != LY_NO_U32; ++i) {
                prev_c = cur_c;
                cur_c = ly_idx_get(ctx->h_next, wide, cur_c);
            }
            ly_idx_set(ctx->h_next, wide, h, cur_c);
            if (prev_c != LY_NO_U32) {
                ly_idx_set(ctx->h_next, wide, prev_c, h);
            } else {
                ly_idx_set(ctx->h_first, wide, ph, h);
            }
            if (cur_c == LY_NO_U32) {
                ly_idx_set(ctx->h_last, wide, ph, h);
            }
        }
        ly_idx_set(ctx->h_child_cnt, wide, ph, cnt + 1u);
    }

    ctx->live_count++;
    ctx->schedule_baked = false;
    ctx->topo_dirty_for_solve = true;
    ctx->identity_dfs = false;
    ctx->any_dirty = true;
    if (sanitized) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_SANITIZED_SPEC, my_id, true);
    }
    return my_id;

fail_cap:
    if (v_idx != LY_NO_U32) {
        ctx->var_pool[v_idx].next_free = ctx->var_free_head;
        ctx->var_free_head = v_idx;
    }
    if (m_idx != LY_NO_U32) {
        ctx->meas_pool[m_idx].next_free = ctx->meas_free_head;
        ctx->meas_free_head = m_idx;
    }
    if (css_idx != LY_NO_U32) {
        ly_free_css_ext_for_handle(ctx, h);
    }
    if (ctx->h_user_data != nullptr) {
        ctx->h_user_data[h] = 0u;
    }
    if (ctx->cold[h].wide_idx != LY_NO_U32) {
        uint32_t wi = ctx->cold[h].wide_idx;
        ctx->wide_pool[wi].next_free = ctx->wide_free_head;
        ctx->wide_free_head = wi;
        ctx->cold[h].wide_idx = LY_NO_U32;
        if (ctx->active_wide_count > 0u) {
            ctx->active_wide_count--;
        }
    }
    ctx->hot[s] = (struct ly_hot_node){0};
    ctx->cold[h] = (struct ly_cold_node){.wide_idx = LY_NO_U32, .var_idx = LY_NO_U32};
    ly_idx_set(ctx->h_to_slot, wide, h, LY_NO_U32);
    if (s_from_free) {
        ly_idx_set(ctx->slot_to_h, wide, s, ctx->free_s_head);
        ctx->free_s_head = s;
    } else {
        ctx->s_high_water--;
    }
    if (h_from_free) {
        ly_idx_set(ctx->h_parent, wide, h, ctx->free_h_head);
        ctx->free_h_head = h;
    } else {
        ctx->h_high_water--;
    }
    ly_record_diag(ctx, GB_LAYOUT_DIAG_CAPACITY_EXCEEDED, parent_id, false);
    return GB_LAYOUT_NO_NODE;
}

gb_layout_node_id gb_layout_add_node(struct gb_layout_ctx *ctx, gb_layout_node_id parent,
                                     const struct gb_layout_node_spec *spec)
{
    return ly_insert_internal(ctx, parent, UINT32_MAX, spec);
}

gb_layout_node_id gb_layout_insert_child(struct gb_layout_ctx *ctx, gb_layout_node_id parent,
                                         uint32_t child_index,
                                         const struct gb_layout_node_spec *spec)
{
    return ly_insert_internal(ctx, parent, child_index, spec);
}

static void ly_push_rem_damage(struct gb_layout_ctx *ctx, struct gb_layout_phys_box b)
{
    int32_t w = b.x1 - b.x0, h = b.y1 - b.y0;
    if (w <= 0 || h <= 0) {
        return;
    }
    ctx->any_dirty = true;
    if (ctx->pending_rem_count < LY_REM_DMG_CAP) {
        ctx->pending_rem_damage[ctx->pending_rem_count++] =
            (struct gb_layout_damage_rect){b.x0, b.y0, w, h};
    } else {
        struct gb_layout_damage_rect *last = &ctx->pending_rem_damage[LY_REM_DMG_CAP - 1u];
        int32_t x0 = ly_min_i32(last->x, b.x0), y0 = ly_min_i32(last->y, b.y0);
        int32_t x1 = ly_max_i32(last->x + last->w, b.x1), y1 = ly_max_i32(last->y + last->h, b.y1);
        *last = (struct gb_layout_damage_rect){x0, y0, x1 - x0, y1 - y0};
    }
}

static void ly_destroy_single_node(struct gb_layout_ctx *ctx, uint32_t uh)
{
    bool wide = ctx->wide_ids;
    uint32_t us = ly_idx_get(ctx->h_to_slot, wide, uh);
    if (us != LY_NO_U32) {
        if ((ctx->hot[us].meta & LY_META_HAS_WIDE) != 0u && ctx->hot_wide_count > 0u) {
            ctx->hot_wide_count--;
        }
        if (ctx->slot_out[us].visible) {
            ly_push_rem_damage(ctx, ctx->slot_out[us].phys);
        }
        if (!ly_is_container_kind(ly_hot_kind(&ctx->hot[us])) &&
            (ctx->cold[uh].u.text.meas_flags & 0x8000u) != 0u) {
            uint32_t mi = ly_get_meas_idx(ctx, uh);
            if (mi != LY_NO_U32) {
                ctx->meas_pool[mi].next_free = ctx->meas_free_head;
                ctx->meas_free_head = mi;
            }
            ctx->cold[uh].u.text.meas_flags = 0u;
        }
        ctx->slot_out[us] = (struct gb_layout_node_out){0};
        ctx->cur_state[us] = 0u;
        ly_idx_set(ctx->slot_to_h, wide, us, ctx->free_s_head);
        ctx->free_s_head = us;
    }
    if (ctx->cold[uh].wide_idx != LY_NO_U32) {
        uint32_t wi = ctx->cold[uh].wide_idx;
        ctx->wide_pool[wi].next_free = ctx->wide_free_head;
        ctx->wide_free_head = wi;
        ctx->cold[uh].wide_idx = LY_NO_U32;
        if (ctx->active_wide_count > 0u) {
            ctx->active_wide_count--;
        }
    }
    if (ctx->cold[uh].var_idx != LY_NO_U32) {
        uint32_t vi = ctx->cold[uh].var_idx;
        if (ctx->var_pool[vi].prev_variant > 0u && ctx->active_hyst_count > 0u) {
            ctx->active_hyst_count--;
        }
        ctx->var_pool[vi].next_free = ctx->var_free_head;
        ctx->var_free_head = vi;
        ctx->cold[uh].var_idx = LY_NO_U32;
    }
    if (ctx->h_css_idx != nullptr && ctx->h_css_idx[uh] != LY_NO_U32) {
        ly_free_css_ext_for_handle(ctx, uh);
    }
    if (ctx->h_user_data != nullptr) {
        ctx->h_user_data[uh] = 0u;
    }
    ly_idx_set(ctx->h_to_slot, wide, uh, LY_NO_U32);
    ly_idx_set(ctx->h_first, wide, uh, LY_NO_U32);
    ly_idx_set(ctx->h_last, wide, uh, LY_NO_U32);
    ly_idx_set(ctx->h_next, wide, uh, LY_NO_U32);
    ly_idx_set(ctx->h_child_cnt, wide, uh, 0u);
    uint16_t ng = (uint16_t)(ctx->h_gen[uh] + 1u);
    if (ng == 0u) {
        ng = 1u;
    }
    ctx->h_gen[uh] = ng;
    if (ng > ctx->max_used_gen) {
        ctx->max_used_gen = ng;
    }
    ly_idx_set(ctx->h_parent, wide, uh, ctx->free_h_head);
    ctx->free_h_head = uh;
    if (ctx->live_count > 0u) {
        ctx->live_count--;
    }
}

bool gb_layout_remove_node(struct gb_layout_ctx *ctx, gb_layout_node_id id)
{
    uint32_t rh, rs;
    if (!ly_resolve_mut(ctx, id, &rh, &rs)) {
        return false;
    }
    bool wide = ctx->wide_ids;

    uint32_t ph = ly_idx_get(ctx->h_parent, wide, rh);
    if (ph == LY_NO_U32) {
        ctx->root_h = LY_NO_U32;
    } else {
        uint32_t pv = LY_NO_U32, cur = ly_idx_get(ctx->h_first, wide, ph);
        while (cur != LY_NO_U32 && cur != rh) {
            pv = cur;
            cur = ly_idx_get(ctx->h_next, wide, cur);
        }
        uint32_t nx = ly_idx_get(ctx->h_next, wide, rh);
        if (pv != LY_NO_U32) {
            ly_idx_set(ctx->h_next, wide, pv, nx);
        } else {
            ly_idx_set(ctx->h_first, wide, ph, nx);
        }
        if (nx == LY_NO_U32) {
            ly_idx_set(ctx->h_last, wide, ph, pv);
        }
        uint32_t cnt = ly_idx_get(ctx->h_child_cnt, wide, ph);
        if (cnt > 0u) {
            ly_idx_set(ctx->h_child_cnt, wide, ph, cnt - 1u);
        }
    }

    /* Zero-recursion, zero-scratch iterative postorder deletion (never touches tail_region) */
    ly_idx_set(ctx->h_parent, wide, rh, LY_NO_U32);
    ly_idx_set(ctx->h_next, wide, rh, LY_NO_U32);
    uint32_t cur = rh;
    while (cur != LY_NO_U32) {
        uint32_t fc = ly_idx_get(ctx->h_first, wide, cur);
        if (fc != LY_NO_U32) {
            uint32_t fc_next = ly_idx_get(ctx->h_next, wide, fc);
            ly_idx_set(ctx->h_first, wide, cur, fc_next);
            ly_idx_set(ctx->h_parent, wide, fc, cur);
            cur = fc;
            continue;
        }
        uint32_t up = ly_idx_get(ctx->h_parent, wide, cur);
        ly_destroy_single_node(ctx, cur);
        cur = up;
    }

    ctx->dense_uniform_gen = false;
    ctx->identity_dfs = false;
    ctx->schedule_baked = false;
    ctx->topo_dirty_for_solve = true;
    ctx->any_dirty = true;
    return true;
}

bool gb_layout_reorder_children(struct gb_layout_ctx *ctx, gb_layout_node_id parent_id,
                                const gb_layout_node_id *new_order, uint32_t count)
{
    uint32_t ph, ps;
    if (!ly_resolve_mut(ctx, parent_id, &ph, &ps)) {
        return false;
    }
    if (!ly_is_container_kind(ly_hot_kind(&ctx->hot[ps]))) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_INVALID_TOPOLOGY, parent_id, false);
        return false;
    }
    bool wide = ctx->wide_ids;
    if (count != ly_idx_get(ctx->h_child_cnt, wide, ph)) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_INVALID_TOPOLOGY, parent_id, false);
        return false;
    }
    if (count == 0u) {
        return true;
    }
    if (new_order == nullptr) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_INVALID_TOPOLOGY, parent_id, false);
        return false;
    }

    /* Validate all handles & parent links BEFORE mutating ANY state or touching ctx->ops! */
    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t ch;
        if (!ly_check_handle(ctx, new_order[i], &ch, nullptr)) {
            ly_record_diag(ctx, GB_LAYOUT_DIAG_INVALID_HANDLE, new_order[i], false);
            return false;
        }
        if (ly_idx_get(ctx->h_parent, wide, ch) != ph) {
            ly_record_diag(ctx, GB_LAYOUT_DIAG_INVALID_TOPOLOGY, new_order[i], false);
            return false;
        }
    }

    if (count > 64u && ctx->scratch_vvec != nullptr &&
        ctx->scratch_cap_nodes >= ctx->h_high_water) {
        /* scratch_vvec is disjoint from ctx->ops and ctx->op_aux */
        uint8_t *seen = ctx->scratch_vvec;
        for (uint32_t i = 0u; i < count; ++i) {
            seen[(uint32_t)(new_order[i] & UINT64_C(0xFFFFFFFF))] = 0u;
        }
        for (uint32_t i = 0u; i < count; ++i) {
            uint32_t ch = (uint32_t)(new_order[i] & UINT64_C(0xFFFFFFFF));
            if (seen[ch] != 0u) {
                ly_record_diag(ctx, GB_LAYOUT_DIAG_INVALID_TOPOLOGY, new_order[i], false);
                return false;
            }
            seen[ch] = 1u;
        }
    } else {
        for (uint32_t i = 0u; i < count; ++i) {
            gb_layout_node_id id_i = new_order[i];
            for (uint32_t j = i + 1u; j < count; ++j) {
                if (new_order[j] == id_i) {
                    ly_record_diag(ctx, GB_LAYOUT_DIAG_INVALID_TOPOLOGY, new_order[j], false);
                    return false;
                }
            }
        }
    }

    uint32_t first_h = (uint32_t)(new_order[0] & UINT64_C(0xFFFFFFFF));
    uint32_t last_h = (uint32_t)(new_order[count - 1u] & UINT64_C(0xFFFFFFFF));
    ly_idx_set(ctx->h_first, wide, ph, first_h);
    ly_idx_set(ctx->h_last, wide, ph, last_h);
    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t ch = (uint32_t)(new_order[i] & UINT64_C(0xFFFFFFFF));
        uint32_t nx =
            (i + 1u < count) ? (uint32_t)(new_order[i + 1u] & UINT64_C(0xFFFFFFFF)) : LY_NO_U32;
        ly_idx_set(ctx->h_next, wide, ch, nx);
    }
    ctx->identity_dfs = false;
    ctx->schedule_baked = false;
    ctx->topo_dirty_for_solve = true;
    ctx->any_dirty = true;
    return true;
}

bool gb_layout_is_node_alive(const struct gb_layout_ctx *ctx, gb_layout_node_id id)
{
    return ly_check_handle(ctx, id, nullptr, nullptr);
}

/* ========================================================================== *
 * DFS Slot Compaction & Micro-Op Tape Compiler (`ly_bake_schedule`)          *
 * ========================================================================== */

static bool ly_compute_op_envelope(struct gb_layout_ctx *restrict ctx, uint32_t r, bool is_cold);

static inline bool ly_scroll_is_horiz(const struct ly_css_ext *ce)
{
    return ce != nullptr && ((ce->css_flags & GB_LAYOUT_CSS_SCROLL_ROW) != 0u ||
                             ((ce->css_flags & GB_LAYOUT_CSS_SCROLL_X) != 0u &&
                              (ce->css_flags & GB_LAYOUT_CSS_SCROLL_Y) == 0u));
}

static inline enum gb_layout_justify ly_op_just_full(const struct gb_layout_ctx *c,
                                                     const struct ly_cont_op *op)
{
    if (__builtin_expect(c->active_css_count == 0u || c->h_css_idx == nullptr, 1)) {
        return ly_op_just(op);
    }
    uint32_t ci = c->h_css_idx[ly_op_handle(op)];
    if (ci == LY_NO_U32) {
        return ly_op_just(op);
    }
    return (enum gb_layout_justify)c->css_pool[ci].justify_ext;
}

static inline bool ly_css_triband_parent_ok(const struct ly_css_ext *ce)
{
    if (ce == nullptr) {
        return true;
    }
    return (ce->css_flags &
            ~(uint16_t)(GB_LAYOUT_ELIDE_LAST_FIRST | GB_LAYOUT_CSS_CLIP | GB_LAYOUT_CSS_EXPLICIT_W |
                        GB_LAYOUT_CSS_EXPLICIT_H | GB_LAYOUT_CSS_EXPLICIT_MAX_W |
                        GB_LAYOUT_CSS_EXPLICIT_MAX_H | GB_LAYOUT_CSS_OVERFLOW_HIDDEN_MIN |
                        GB_LAYOUT_CSS_VISIBLE_NO_CLIP | GB_LAYOUT_CSS_BORDER_CLIP)) == 0u;
}

static inline bool ly_css_triband_band_ok(const struct ly_css_ext *ce)
{
    if (ce == nullptr) {
        return true;
    }
    return (ce->css_flags &
            ~(uint16_t)(GB_LAYOUT_ELIDE_LAST_FIRST | GB_LAYOUT_CSS_CLIP | GB_LAYOUT_CSS_EXPLICIT_W |
                        GB_LAYOUT_CSS_EXPLICIT_H | GB_LAYOUT_CSS_EXPLICIT_MAX_W |
                        GB_LAYOUT_CSS_EXPLICIT_MAX_H | GB_LAYOUT_CSS_OVERFLOW_HIDDEN_MIN |
                        GB_LAYOUT_CSS_VISIBLE_NO_CLIP | GB_LAYOUT_CSS_BORDER_CLIP)) == 0u &&
           ce->margin_l_sp == 0 && ce->margin_r_sp == 0 && ce->margin_t_sp == 0 &&
           ce->margin_b_sp == 0 && ce->align_content == (uint8_t)GB_LAYOUT_JUSTIFY_START &&
           ce->justify_ext <= (uint8_t)GB_LAYOUT_JUSTIFY_SPACE_BETWEEN;
}

static inline void ly_select_triband_slots(const struct gb_layout_ctx *ctx,
                                           const struct ly_cont_op *op, uint32_t u, uint32_t cnt,
                                           bool unit_ch, int32_t band_s[3], int32_t band_r[3])
{
    band_s[0] = band_s[1] = band_s[2] = -1;
    band_r[0] = band_r[1] = band_r[2] = -1;
    /* Pass 1: assign first child claiming each explicit START / CENTER / END role */
    for (uint32_t i = 0u; i < cnt; ++i) {
        uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
        if (!ly_is_container_kind(ly_hot_kind(&ctx->hot[c]))) {
            continue;
        }
        enum gb_layout_band_role br =
            (enum gb_layout_band_role)(ctx->hot[c].meta >> LY_META_BAND_SHIFT);
        int slot_b = (br == GB_LAYOUT_BAND_START)    ? 0
                     : (br == GB_LAYOUT_BAND_CENTER) ? 1
                     : (br == GB_LAYOUT_BAND_END)    ? 2
                                                     : -1;
        if (slot_b >= 0 && band_s[slot_b] < 0) {
            band_s[slot_b] = (int32_t)c;
            band_r[slot_b] = (int32_t)ly_slot_rank(ctx, c);
        }
    }
    /* Pass 2: positional fallback for unlabeled (BAND_NONE) children in slots 0..2 */
    for (uint32_t i = 0u; i < cnt && i < 3u; ++i) {
        if (band_s[i] >= 0) {
            continue;
        }
        uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
        if (!ly_is_container_kind(ly_hot_kind(&ctx->hot[c]))) {
            band_s[i] = (int32_t)c;
            continue;
        }
        enum gb_layout_band_role br =
            (enum gb_layout_band_role)(ctx->hot[c].meta >> LY_META_BAND_SHIFT);
        if (br == GB_LAYOUT_BAND_NONE) {
            band_s[i] = (int32_t)c;
            band_r[i] = (int32_t)ly_slot_rank(ctx, c);
        }
    }
}

static bool ly_bake_schedule(struct gb_layout_ctx *ctx, bool mark_all_dirty)
{
    if (ctx == nullptr || ctx->live_count == 0u || ctx->root_h == LY_NO_U32) {
        return false;
    }
    bool wide = ctx->wide_ids;
    uint32_t hw = ctx->s_high_water;

    uint32_t est_cont = 0u;
    for (uint32_t h = 0u; h < ctx->h_high_water; ++h) {
        uint32_t s = ly_idx_get(ctx->h_to_slot, wide, h);
        if (s != LY_NO_U32 && ly_is_container_kind(ly_hot_kind(&ctx->hot[s]))) {
            est_cont++;
        }
    }
    ly_bind_tail_layout(ctx, est_cont);

    /* Zero-stack parent-pointer DFS walk (`h_first` / `h_next` / `h_parent`) */
    {
        uint32_t dcnt = 0u, ccnt = 0u;
        bool id_map = (ctx->live_count == hw);
        uint32_t cur = ctx->root_h;
        bool descending = true;
        while (cur != LY_NO_U32) {
            if (descending) {
                uint32_t os = ly_idx_get(ctx->h_to_slot, wide, cur);
                uint32_t ns = dcnt++;
                if (os != ns) {
                    id_map = false;
                }
                ly_idx_set(ctx->flat_children, wide, cur, ns); /* temp h -> new_s */
                enum gb_layout_node_kind k = ly_hot_kind(&ctx->hot[os]);
                if (ly_is_container_kind(k)) {
                    uint32_t r = ccnt++;
                    ly_idx_set(ctx->slot_cont_rank, wide, ns, r);
                    uint32_t ph = ly_idx_get(ctx->h_parent, wide, cur);
                    uint32_t pns =
                        (ph != LY_NO_U32) ? ly_idx_get(ctx->flat_children, wide, ph) : LY_NO_U32;
                    uint32_t pr = (pns != LY_NO_U32) ? ly_slot_rank(ctx, pns) : LY_NO_RANK22;
                    const struct ly_cold_node *cb = &ctx->cold[cur];
                    uint8_t lp = cb->u.cont.layout_pack;
                    uint8_t ax_u8 = (uint8_t)(lp & 7u);
                    uint8_t align_c = (uint8_t)((lp >> 3u) & 7u);
                    uint8_t opf =
                        (uint8_t)(((ctx->hot[os].meta & LY_META_RTL) != 0u ? LY_OPF_RTL : 0u) |
                                  ((align_c == (uint8_t)GB_LAYOUT_ALIGN_BASELINE) ? LY_OPF_BASELINE
                                                                                  : 0u));
                    uint8_t smin_h8 = (cb->spec_min_h <= 254u) ? (uint8_t)cb->spec_min_h : 255u;
                    uint8_t spref_h8 = (cb->spec_pref_h <= 254u) ? (uint8_t)cb->spec_pref_h : 255u;
                    ctx->ops[r] = (struct ly_cont_op){
                        .slot = ns,
                        .subtree_end = ns + 1u,
                        .ch_off = 0u,
                        .ch_pack = (ly_idx_get(ctx->h_child_cnt, wide, cur) & 0x00FFFFFFu) |
                                   ((uint32_t)lp << 24u),
                        .handle = (cur & 0x00FFFFFFu) | ((uint32_t)smin_h8 << 24u),
                        .pr_pack = (pr & LY_NO_RANK22) | (((uint32_t)k & 3u) << 22u) |
                                   ((uint32_t)opf << 24u),
                        .knot_idx = LY_NO_U16,
                        .pad_l = cb->u.cont.pad_l,
                        .pad_r = cb->u.cont.pad_r,
                        .pad_t = cb->u.cont.pad_t,
                        .pad_b = cb->u.cont.pad_b,
                        .gap = cb->u.cont.gap,
                        .grid_cols = (ax_u8 == (uint8_t)GB_LAYOUT_AXIS_GRID)
                                         ? ctx->slot_fast[os].aux
                                         : spref_h8,
                    };
                    uint32_t fc = ly_idx_get(ctx->h_first, wide, cur);
                    if (fc != LY_NO_U32) {
                        cur = fc;
                        continue;
                    }
                    ctx->ops[r].subtree_end = dcnt;
                } else {
                    ly_idx_set(ctx->slot_cont_rank, wide, ns, LY_NO_U32);
                }
            }
            if (cur == ctx->root_h) {
                break;
            }
            uint32_t nx = ly_idx_get(ctx->h_next, wide, cur);
            if (nx != LY_NO_U32) {
                cur = nx;
                descending = true;
                continue;
            }
            cur = ly_idx_get(ctx->h_parent, wide, cur);
            if (cur != LY_NO_U32) {
                uint32_t pns = ly_idx_get(ctx->flat_children, wide, cur);
                uint32_t pr = ly_slot_rank(ctx, pns);
                if (pr != LY_NO_U32) {
                    ctx->ops[pr].subtree_end = dcnt;
                }
            }
            descending = false;
        }
        if (dcnt != hw) {
            id_map = false;
        }
        if (!id_map) {
            for (uint32_t s = 0u; s < hw; ++s) {
                ly_idx_set(ctx->slot_to_h, wide, s, LY_NO_U32);
            }
            for (uint32_t h = 0u; h < ctx->h_high_water; ++h) {
                uint32_t os = ly_idx_get(ctx->h_to_slot, wide, h);
                if (os != LY_NO_U32) {
                    ly_idx_set(ctx->slot_to_h, wide, os, h);
                }
            }
            for (uint32_t ns = 0u; ns < hw; ++ns) {
                while (true) {
                    uint32_t uh = ly_idx_get(ctx->slot_to_h, wide, ns);
                    if (uh == LY_NO_U32) {
                        break;
                    }
                    uint32_t target = ly_idx_get(ctx->flat_children, wide, uh);
                    if (target == LY_NO_U32 || target == ns) {
                        break;
                    }
                    uint32_t th2 = ly_idx_get(ctx->slot_to_h, wide, target);
                    struct ly_hot_node th = ctx->hot[ns];
                    ctx->hot[ns] = ctx->hot[target];
                    ctx->hot[target] = th;
                    struct gb_layout_log_box tl = ctx->log_box[ns];
                    ctx->log_box[ns] = ctx->log_box[target];
                    ctx->log_box[target] = tl;
                    struct gb_layout_node_out to = ctx->slot_out[ns];
                    ctx->slot_out[ns] = ctx->slot_out[target];
                    ctx->slot_out[target] = to;
                    struct ly_slot_fast4 tf = ctx->slot_fast[ns];
                    ctx->slot_fast[ns] = ctx->slot_fast[target];
                    ctx->slot_fast[target] = tf;
                    uint8_t tc = ctx->cur_state[ns];
                    ctx->cur_state[ns] = ctx->cur_state[target];
                    ctx->cur_state[target] = tc;
                    ly_idx_set(ctx->slot_to_h, wide, target, uh);
                    ly_idx_set(ctx->h_to_slot, wide, uh, target);
                    ly_idx_set(ctx->slot_to_h, wide, ns, th2);
                    if (th2 != LY_NO_U32) {
                        ly_idx_set(ctx->h_to_slot, wide, th2, ns);
                    }
                }
            }
            if (ctx->paint_dirty_count == 1u && ctx->single_paint_h != LY_NO_U32) {
                ctx->single_paint_s = ly_idx_get(ctx->h_to_slot, wide, ctx->single_paint_h);
            }
        }
        ctx->num_containers = ccnt;
        ctx->s_high_water = dcnt;
        ctx->free_s_head = LY_NO_U32;
    }

    uint32_t dcnt = ctx->s_high_water, ccnt = ctx->num_containers;
    ctx->knot_used = 0u;
    ctx->knot_free_head = LY_NO_U32;
    ctx->knot_steps_used = 0u;
    ctx->knot_shed_used = 0u;

    uint32_t f_off = 0u;
    for (uint32_t r = 0u; r < ccnt; ++r) {
        struct ly_cont_op *op = &ctx->ops[r];
        uint32_t uh = ly_op_handle(op), cnt = ly_op_cnt(op);
        op->ch_off = f_off;
        bool unit_ch = (cnt > 0u);
        uint32_t idx = 0u;
        for (uint32_t ch = ly_idx_get(ctx->h_first, wide, uh); ch != LY_NO_U32;
             ch = ly_idx_get(ctx->h_next, wide, ch), ++idx) {
            uint32_t cs = ly_idx_get(ctx->h_to_slot, wide, ch);
            ly_idx_set(ctx->flat_children, wide, f_off++, cs);
            if (cs != op->slot + 1u + idx || ly_is_container_kind(ly_hot_kind(&ctx->hot[cs]))) {
                unit_ch = false;
            }
        }
        if (unit_ch) {
            ly_op_or_flags(op, LY_OPF_UNIT_CH);
        }

        /* Assign DRIVEN_BAND strictly from the parent BAR_TRIBAND selection pass to the unique
         * band_s[0..2] plain CONTAINER children it actually drives (bounding call depth <= 1
         * while allowing duplicate/extra children to run normally and supporting triband-safe
         * CSS flags such as GB_LAYOUT_ELIDE_LAST_FIRST | GB_LAYOUT_CSS_CLIP). */
        if (ly_op_kind(op) == GB_LAYOUT_KIND_BAR_TRIBAND &&
            ly_css_triband_parent_ok(ly_css_get_h(ctx, uh))) {
            int32_t band_s[3], band_r[3];
            ly_select_triband_slots(ctx, op, op->slot, cnt, unit_ch, band_s, band_r);
            bool fast_tb = (cnt >= 3u);
            for (uint32_t b = 0u; b < 3u; ++b) {
                if (band_r[b] >= 0) {
                    struct ly_cont_op *bop = &ctx->ops[band_r[b]];
                    if (ly_op_kind(bop) == GB_LAYOUT_KIND_CONTAINER &&
                        ly_op_axis(bop) == ly_op_axis(op) &&
                        ly_css_triband_band_ok(ly_css_get_h(ctx, ly_op_handle(bop)))) {
                        ly_op_or_flags(bop, LY_OPF_DRIVEN_BAND);
                    } else {
                        fast_tb = false;
                    }
                } else {
                    fast_tb = false;
                }
                if (fast_tb && band_s[b] != (int32_t)ly_fch_get(ctx, op->ch_off + b)) {
                    fast_tb = false;
                }
            }
            if (fast_tb) {
                ly_op_or_flags(op, LY_OPF_FAST_TRIBAR);
            }
        }
    }

    for (int32_t r = (int32_t)ccnt - 1; r >= 0; --r) {
        struct ly_cont_op *op = &ctx->ops[r];
        uint32_t us = op->slot, uh = ly_op_handle(op), cnt = ly_op_cnt(op);
        enum gb_layout_node_kind kind = ly_op_kind(op);
        enum gb_layout_axis ax = ly_op_axis(op);
        const struct ly_css_ext *ce_u = ly_css_get_h(ctx, uh);
        bool wrap_row = (ax == GB_LAYOUT_AXIS_ROW && ce_u != nullptr &&
                         (ce_u->css_flags & GB_LAYOUT_CSS_WRAP) != 0u);
        uint8_t hfw_or = (ax == GB_LAYOUT_AXIS_FLOW || wrap_row) ? LY_FL_HAS_HFW : 0u;
        const struct ly_cold_node *cb = &ctx->cold[uh];
        uint32_t vi = cb->var_idx;
        if ((ctx->hot[us].flags & LY_FL_HAS_VAR) != 0u && vi != LY_NO_U32 &&
            kind != GB_LAYOUT_KIND_VIEW_THAT_FITS) {
            const struct ly_var_ext *ve = &ctx->var_pool[vi];
            int32_t fc = -1;
            for (uint8_t v = 0u; v < ve->variant_count; ++v) {
                if ((ve->vis_mask & (1u << v)) == 0u) {
                    continue;
                }
                if (fc < 0) {
                    fc = ve->cross_sp[v];
                } else if (ve->cross_sp[v] != fc) {
                    hfw_or |= LY_FL_HAS_HFW;
                }
            }
        }
        int32_t first_vtf_h = -1;
        uint8_t any_grow = 0u, any_var = 0u;
        bool any_child_css = false;
        for (uint32_t i = 0u; i < cnt; ++i) {
            uint32_t cs = ly_fch_get(ctx, op->ch_off + i);
            const struct ly_hot_node *hc = &ctx->hot[cs];
            hfw_or |= (uint8_t)(hc->flags & LY_FL_HAS_HFW);
            any_grow |= hc->grow_enc;
            any_var |= (uint8_t)(hc->flags & LY_FL_HAS_VAR);
            if (ctx->active_css_count > 0u && ly_css_get_s(ctx, cs) != nullptr) {
                any_child_css = true;
            }
            if (kind == GB_LAYOUT_KIND_VIEW_THAT_FITS && (hc->flags & LY_FL_SPEC_VIS) != 0u) {
                int32_t ch_h = ly_pref_h_s(ctx, cs);
                if (first_vtf_h < 0) {
                    first_vtf_h = ch_h;
                } else if (ch_h != first_vtf_h) {
                    hfw_or |= LY_FL_HAS_HFW;
                }
            }
        }
        struct ly_hot_node *hu = &ctx->hot[us];
        hu->flags = (uint8_t)((hu->flags & ~LY_FL_HAS_HFW) | hfw_or);
        bool no_css = (ce_u == nullptr) && !any_child_css;
        if (no_css && kind == GB_LAYOUT_KIND_CONTAINER &&
            (ax == GB_LAYOUT_AXIS_ROW || ax == GB_LAYOUT_AXIS_COL) &&
            (ly_op_flags(op) & (LY_OPF_RTL | LY_OPF_BASELINE)) == 0u &&
            ly_op_just(op) == GB_LAYOUT_JUSTIFY_START) {
            if (any_grow == 0u && hfw_or == 0u) {
                ly_op_or_flags(op, LY_OPF_SIMPLE_FIT);
            }
            if (cnt <= 8u && any_var == 0u) {
                ly_op_or_flags(op, LY_OPF_SMALL_BOX8);
            }
        }

        if (ctx->has_op_aux) {
            uint8_t efl = (uint8_t)(hu->meta & LY_META_FW_MASK);
            bool exp_w = (hu->meta & LY_META_EXPLICIT_W) != 0u;
            bool has_v = (hu->flags & LY_FL_HAS_VAR) != 0u && vi != LY_NO_U32 &&
                         kind != GB_LAYOUT_KIND_VIEW_THAT_FITS;
            bool var_z = has_v && ctx->var_pool[vi].variant_count > 0u &&
                         ctx->var_pool[vi].main_sp[ctx->var_pool[vi].variant_count - 1u] == 0;
            if (exp_w) {
                efl |= LY_EFL_EXPLICIT_W;
            }
            if (has_v) {
                efl |= LY_EFL_HAS_VAR;
            }
            if (var_z) {
                efl |= LY_EFL_VAR_MIN_ZERO;
            }

            uint16_t spw_lpx = cb->spec_pref_w;
            if (!exp_w && has_v && ctx->var_pool[vi].main_sp[0] > 0) {
                int32_t m0 = ctx->var_pool[vi].main_sp[0] / GB_LAYOUT_SP_PER_LPX;
                spw_lpx = (m0 <= (int32_t)LY_LPX16_MAX) ? (uint16_t)m0 : LY_NO_U16;
            }
            bool ax_fast = (ax == GB_LAYOUT_AXIS_ROW || ax == GB_LAYOUT_AXIS_COL ||
                            ax == GB_LAYOUT_AXIS_OVERLAY ||
                            (ax == GB_LAYOUT_AXIS_GRID && cb->spec_pref_h == 0u));
            bool hyst_fast = ((hu->meta & LY_META_FW_MASK) != (uint8_t)GB_LAYOUT_FW_HYSTERESIS) ||
                             (cb->hyst_u8 < 255u);
            bool fast_ok =
                no_css && !wide && (hu->meta & LY_META_HAS_WIDE) == 0u && hyst_fast &&
                (kind == GB_LAYOUT_KIND_CONTAINER || kind == GB_LAYOUT_KIND_BAR_TRIBAND) &&
                ax_fast && (ly_op_flags(op) & LY_OPF_BASELINE) == 0u && op->pad_l < LY_PAD_WIDE &&
                op->pad_r < LY_PAD_WIDE && op->pad_t < LY_PAD_WIDE && op->pad_b < LY_PAD_WIDE &&
                op->gap < LY_PAD_WIDE && cb->spec_min_h <= 254u && cb->spec_pref_h <= 254u &&
                cb->spec_max_h <= LY_LPX16_INF && cb->fw_stable_w <= LY_LPX16_MAX &&
                spw_lpx <= LY_LPX16_MAX && (var_z || (!has_v && cb->spec_min_w <= 254u));
            if (fast_ok) {
                efl |= LY_EFL_FAST_OK;
            }

            if (no_css && !wide && (hu->meta & LY_META_HAS_WIDE) == 0u &&
                (hu->flags & LY_FL_SPEC_VIS) != 0u && kind != GB_LAYOUT_KIND_VIEW_THAT_FITS &&
                (ly_op_flags(op) & LY_OPF_BASELINE) == 0u && exp_w && !has_v &&
                cb->spec_min_h == cb->spec_max_h && cb->spec_max_h <= LY_LPX16_MAX) {
                efl |= LY_EFL_FIXED_ENV;
            }
            ctx->op_aux[r] = (struct ly_op_aux){
                .content_pref_lpx = LY_NO_U16,
                .s_pref_w_lpx = spw_lpx,
                .fw_stable_lpx = cb->fw_stable_w,
                .s_min_w_u8 =
                    var_z ? 0u : (uint8_t)((cb->spec_min_w <= 254u) ? cb->spec_min_w : 255u),
                .eflags = efl,
            };
            if (no_css && !wide && cnt == 0u && kind == GB_LAYOUT_KIND_CONTAINER &&
                (hu->meta & LY_META_FW_MASK) == (uint8_t)GB_LAYOUT_FW_NONE && !has_v &&
                (ly_op_flags(op) & LY_OPF_BASELINE) == 0u && (hu->flags & LY_FL_SPEC_VIS) != 0u) {
                (void)ly_compute_op_envelope(ctx, (uint32_t)r, true);
                ctx->op_aux[r].eflags |= LY_EFL_FIXED_ENV;
            }
        }
    }

    memset(ctx->interactive_bits, 0, (size_t)ctx->node_words * sizeof(uint64_t));
    memset(ctx->opaque_bits, 0, (size_t)ctx->node_words * sizeof(uint64_t));
    uint32_t icnt = 0u, ocnt = 0u;
    bool id_dfs = ctx->dense_uniform_gen && !wide;
    bool has_clip = false;
    bool has_vis_noclip = false;
    for (uint32_t s = 0u; s < dcnt; ++s) {
        uint8_t fl = ctx->hot[s].flags;
        if ((fl & LY_FL_INTERACTIVE) != 0u) {
            ly_bit_set(ctx->interactive_bits, s);
            icnt++;
        }
        if ((fl & LY_FL_OPAQUE) != 0u) {
            ly_bit_set(ctx->opaque_bits, s);
            ocnt++;
        }
        if (id_dfs && ((const uint16_t *)ctx->slot_to_h)[s] != s) {
            id_dfs = false;
        }
        if (ctx->active_css_count > 0u) {
            const struct ly_css_ext *ce = ly_css_get_s(ctx, s);
            if (ce != nullptr) {
                if ((ce->css_flags & (GB_LAYOUT_CSS_VISIBLE_NO_CLIP | GB_LAYOUT_CSS_BORDER_CLIP)) !=
                    0u) {
                    has_vis_noclip = true;
                    has_clip = true;
                }
                if (!has_clip) {
                    if ((ce->css_flags & GB_LAYOUT_CSS_CLIP) != 0u || ce->margin_l_sp != 0 ||
                        ce->margin_r_sp != 0 || ce->margin_t_sp != 0 || ce->margin_b_sp != 0 ||
                        ce->len_idx != LY_NO_U32) {
                        has_clip = true;
                    } else if (ly_is_container_kind(ly_hot_kind(&ctx->hot[s]))) {
                        uint32_t cr = ly_slot_rank(ctx, s);
                        if (cr != LY_NO_U32 && ly_op_axis(&ctx->ops[cr]) == GB_LAYOUT_AXIS_SCROLL) {
                            has_clip = true;
                        }
                    }
                }
            }
        }
    }

    ctx->num_interactive = icnt;
    ctx->num_opaque = ocnt;
    ctx->identity_dfs = id_dfs;
    ctx->has_clip_or_scroll = has_clip;
    ctx->has_visible_no_clip = has_vis_noclip;
    ctx->rank_words = (ccnt + 63u) / 64u;
    ctx->schedule_baked = true;
    ly_bump_hfw_epoch(ctx);

    if (mark_all_dirty) {
        for (uint32_t r = 0u; r < ccnt; ++r) {
            ly_bit_set(ctx->dirty_env_rank, r);
            ly_bit_set(ctx->dirty_layout_rank, r);
        }
        ctx->any_dirty = (ccnt > 0u) || (ctx->pending_rem_count > 0u) || ctx->topo_dirty_for_solve;
    }
    return true;
}

/* ========================================================================== *
 * Sparse Extended CSS / Multi-Track Grid / Exact-f64 Unified Engine Helpers  *
 * (Demand-allocated only: 0 bytes & 0 cycles on standard hot-path scenes)    *
 * ========================================================================== */

static inline int ly_f64_number(long double v, double *out)
{
    if (!isfinite(v) || fabsl(v) > (long double)DBL_MAX) {
        return -ERANGE;
    }
    *out = (double)v;
    return 0;
}

static inline double ly_f64_bound(double v, double lo, double hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

static inline uint64_t ly_f64_bits(double v)
{
    if (v == 0.0) {
        v = 0.0;
    }
    uint64_t b = 0u;
    memcpy(&b, &v, sizeof(b));
    return b;
}

static inline enum gb_layout_len_unit ly_css_unit_proj(const struct ly_css_len_ext *le,
                                                       enum gb_layout_len_slot slot, double basis)
{
    enum gb_layout_len_unit u = (enum gb_layout_len_unit)le->unit[slot];
    if (u == GB_LAYOUT_LEN_PERCENT && le->val[slot] != 0.0 && !isfinite(basis)) {
        if (slot == GB_LAYOUT_SLOT_WIDTH || slot == GB_LAYOUT_SLOT_HEIGHT ||
            slot == GB_LAYOUT_SLOT_BASIS) {
            return GB_LAYOUT_LEN_AUTO;
        }
        if (slot == GB_LAYOUT_SLOT_MAX_W || slot == GB_LAYOUT_SLOT_MAX_H) {
            return GB_LAYOUT_LEN_NONE;
        }
        return GB_LAYOUT_LEN_PX;
    }
    return u;
}

static int ly_css_resolve_len(const struct ly_css_len_ext *le, enum gb_layout_len_slot slot,
                              double basis, double automatic, double min_c, double max_c,
                              double *out)
{
    enum gb_layout_len_unit u = (enum gb_layout_len_unit)le->unit[slot];
    double v = le->val[slot];
    double res = 0.0;
    switch (u) {
    case GB_LAYOUT_LEN_PX:
        if (!isfinite(v)) {
            return -EINVAL;
        }
        res = v;
        break;
    case GB_LAYOUT_LEN_PERCENT:
        if (!isfinite(v) || (!isnan(basis) && basis < 0.0)) {
            return -EINVAL;
        }
        if (v == 0.0) {
            res = 0.0;
        } else if (!isfinite(basis)) {
            /* CSS projection on indefinite parent axis */
            if (slot == GB_LAYOUT_SLOT_WIDTH || slot == GB_LAYOUT_SLOT_HEIGHT ||
                slot == GB_LAYOUT_SLOT_BASIS) {
                res = automatic;
            } else if (slot == GB_LAYOUT_SLOT_MAX_W || slot == GB_LAYOUT_SLOT_MAX_H) {
                res = HUGE_VAL;
            } else {
                res = 0.0;
            }
        } else {
            long double p = (long double)v * (long double)basis / 100.0L;
            if (!isfinite(p) || fabsl(p) > (long double)DBL_MAX) {
                return -ERANGE;
            }
            res = (double)p;
            if (p != 0.0L && res == 0.0) {
                return -ERANGE;
            }
        }
        break;
    case GB_LAYOUT_LEN_AUTO:
        res = automatic;
        break;
    case GB_LAYOUT_LEN_MIN_CONTENT:
        res = min_c;
        break;
    case GB_LAYOUT_LEN_MAX_CONTENT:
        res = max_c;
        break;
    case GB_LAYOUT_LEN_NONE:
        res = HUGE_VAL;
        break;
    default:
        return -EINVAL;
    }
    if (isnan(res)) {
        return -EAGAIN;
    }
    bool is_mar = (slot >= GB_LAYOUT_SLOT_MAR_T && slot <= GB_LAYOUT_SLOT_MAR_L);
    if ((!is_mar && res < 0.0) || res == -HUGE_VAL) {
        return -EINVAL;
    }
    *out = res;
    return 0;
}

static int ly_css_resolve_spacing(const struct ly_css_len_ext *le, double basis_w, double basis_h,
                                  double pad[4], double mar[4], double gap[2])
{
    double b[2] = {basis_w, basis_h};
    for (unsigned i = 0u; i < 4u; ++i) {
        unsigned axis = (i % 2u) ? 0u : 1u;
        int r = ly_css_resolve_len(le, (enum gb_layout_len_slot)(GB_LAYOUT_SLOT_PAD_T + i), b[axis],
                                   0.0, 0.0, 0.0, &pad[i]);
        if (r != 0) {
            return r;
        }
        if (le->border[i] != 0.0) {
            if (!isfinite(le->border[i]) || le->border[i] < 0.0) {
                return -EINVAL;
            }
            r = ly_f64_number((long double)pad[i] + (long double)le->border[i], &pad[i]);
            if (r != 0) {
                return r;
            }
        }
        r = ly_css_resolve_len(le, (enum gb_layout_len_slot)(GB_LAYOUT_SLOT_MAR_T + i), b[axis],
                               0.0, 0.0, 0.0, &mar[i]);
        if (r != 0) {
            return r;
        }
    }
    int r = ly_css_resolve_len(le, GB_LAYOUT_SLOT_COL_GAP, basis_w, 0.0, 0.0, 0.0, &gap[0]);
    if (r != 0) {
        return r;
    }
    return ly_css_resolve_len(le, GB_LAYOUT_SLOT_ROW_GAP, basis_h, 0.0, 0.0, 0.0, &gap[1]);
}

static int ly_css_resolve_axis(const struct ly_css_len_ext *le, uint16_t css_flags, unsigned axis,
                               double basis, double pad_sum, double c_min, double c_pref,
                               double c_max, bool is_main, double *out_min, double *out_pref,
                               double *out_max)
{
    if (!isfinite(pad_sum) || pad_sum < 0.0 || !isfinite(c_min) || c_min < 0.0 ||
        !isfinite(c_pref) || c_pref < 0.0 || !isfinite(c_max) || c_max < c_min) {
        return -EINVAL;
    }
    double min_c = 0.0, pref_c = 0.0, max_c = 0.0;
    int r = ly_f64_number((long double)c_min + (long double)pad_sum, &min_c);
    if (r == 0) {
        r = ly_f64_number((long double)c_pref + (long double)pad_sum, &pref_c);
    }
    if (r == 0) {
        r = ly_f64_number((long double)c_max + (long double)pad_sum, &max_c);
    }
    if (r != 0) {
        return r;
    }
    enum gb_layout_len_slot sz_slot = axis ? GB_LAYOUT_SLOT_HEIGHT : GB_LAYOUT_SLOT_WIDTH;
    enum gb_layout_len_slot mn_slot = axis ? GB_LAYOUT_SLOT_MIN_H : GB_LAYOUT_SLOT_MIN_W;
    enum gb_layout_len_slot mx_slot = axis ? GB_LAYOUT_SLOT_MAX_H : GB_LAYOUT_SLOT_MAX_W;
    double pref = 0.0, mx = 0.0, mn = 0.0;
    r = ly_css_resolve_len(le, sz_slot, basis, pref_c, min_c, max_c, &pref);
    if (r == 0) {
        r = ly_css_resolve_len(le, mx_slot, basis, HUGE_VAL, min_c, max_c, &mx);
    }
    if (r != 0) {
        return r;
    }
    double auto_min = pad_sum;
    if (is_main && (css_flags & GB_LAYOUT_CSS_OVERFLOW_HIDDEN_MIN) == 0u) {
        auto_min = fmin(min_c, mx);
        if (ly_css_unit_proj(le, sz_slot, basis) != GB_LAYOUT_LEN_AUTO) {
            auto_min = fmin(auto_min, pref);
        }
    }
    r = ly_css_resolve_len(le, mn_slot, basis, auto_min, min_c, max_c, &mn);
    if (r != 0) {
        return r;
    }
    mn = fmax(mn, pad_sum);
    if (!isfinite(mn) || !isfinite(pref) || mn > mx) {
        return -EINVAL;
    }
    if (is_main && ly_css_unit_proj(le, GB_LAYOUT_SLOT_BASIS, basis) != GB_LAYOUT_LEN_AUTO) {
        r = ly_css_resolve_len(le, GB_LAYOUT_SLOT_BASIS, basis, pref, min_c, max_c, &pref);
        if (r != 0) {
            return r;
        }
        if (!isfinite(pref)) {
            return -EINVAL;
        }
    }
    *out_min = mn;
    *out_pref = pref;
    *out_max = mx;
    return 0;
}

static int ly_css_choose_size(const struct ly_css_len_ext *le, uint16_t css_flags, unsigned axis,
                              double basis, double avail, bool fill, const double pad[4],
                              const double mar[4], double c_min, double c_pref, double c_max,
                              double *out_sz)
{
    unsigned b_idx = axis ? 0u : 3u;
    unsigned a_idx = axis ? 2u : 1u;
    double pad_sum = 0.0;
    int r = ly_f64_number((long double)pad[b_idx] + (long double)pad[a_idx], &pad_sum);
    if (r != 0) {
        return r;
    }
    double mn = 0.0, pf = 0.0, mx = 0.0;
    r = ly_css_resolve_axis(le, css_flags, axis, basis, pad_sum, c_min, c_pref, c_max, false, &mn,
                            &pf, &mx);
    if (r != 0) {
        return r;
    }
    double desired = pf;
    enum gb_layout_len_slot sz_slot = axis ? GB_LAYOUT_SLOT_HEIGHT : GB_LAYOUT_SLOT_WIDTH;
    if (ly_css_unit_proj(le, sz_slot, basis) == GB_LAYOUT_LEN_AUTO && isfinite(avail) &&
        (fill || axis == 0u)) {
        long double av_net = (long double)avail - (long double)mar[b_idx] - (long double)mar[a_idx];
        double cap = 0.0;
        r = ly_f64_number(fmaxl(0.0L, av_net), &cap);
        if (r != 0) {
            return r;
        }
        if (fill) {
            desired = cap;
        } else {
            double min_c = 0.0;
            r = ly_f64_number((long double)c_min + (long double)pad_sum, &min_c);
            if (r != 0) {
                return r;
            }
            double floor_w =
                ((css_flags & GB_LAYOUT_CSS_OVERFLOW_HIDDEN_MIN) != 0u) ? pad_sum : min_c;
            desired = fmin(desired, fmax(cap, floor_w));
        }
    }
    *out_sz = ly_f64_bound(desired, mn, mx);
    return isfinite(*out_sz) ? 0 : -ERANGE;
}

static const struct ly_css_len_ext *ly_css_get_or_synth_len(const struct gb_layout_ctx *ctx,
                                                            uint32_t h, uint32_t s,
                                                            struct ly_css_len_ext *tmp)
{
    const struct ly_css_len_ext *le = ly_css_len_get_h(ctx, h);
    if (le != nullptr) {
        return le;
    }
    memset(tmp, 0, sizeof(*tmp));
    const struct ly_hot_node *hn = &ctx->hot[s];
    const struct ly_css_ext *ce = ly_css_get_h(ctx, h);
    uint16_t fl = (ce != nullptr) ? ce->css_flags : 0u;
    bool is_cont = ly_is_container_kind(ly_hot_kind(hn));

    int32_t smin_w = ly_spec_min_w_h(ctx, h), spref_w = ly_spec_pref_w_h(ctx, h),
            smax_w = ly_spec_max_w_h(ctx, h);
    int32_t smin_h = ly_spec_min_h_h(ctx, h), spref_h = ly_spec_pref_h_h(ctx, h),
            smax_h = ly_spec_max_h_h(ctx, h);
    bool exp_w = (hn->meta & LY_META_EXPLICIT_W) != 0u || (fl & GB_LAYOUT_CSS_EXPLICIT_W) != 0u;
    bool exp_h = (fl & GB_LAYOUT_CSS_EXPLICIT_H) != 0u || (!is_cont && spref_h > 0);

    tmp->unit[GB_LAYOUT_SLOT_WIDTH] = (uint8_t)(exp_w ? GB_LAYOUT_LEN_PX : GB_LAYOUT_LEN_AUTO);
    tmp->val[GB_LAYOUT_SLOT_WIDTH] = exp_w ? ((double)spref_w / 120.0) : 0.0;
    tmp->unit[GB_LAYOUT_SLOT_HEIGHT] = (uint8_t)(exp_h ? GB_LAYOUT_LEN_PX : GB_LAYOUT_LEN_AUTO);
    tmp->val[GB_LAYOUT_SLOT_HEIGHT] = exp_h ? ((double)spref_h / 120.0) : 0.0;

    tmp->unit[GB_LAYOUT_SLOT_MIN_W] =
        (uint8_t)((smin_w > 0) ? GB_LAYOUT_LEN_PX : GB_LAYOUT_LEN_AUTO);
    tmp->val[GB_LAYOUT_SLOT_MIN_W] = (double)smin_w / 120.0;
    tmp->unit[GB_LAYOUT_SLOT_MIN_H] =
        (uint8_t)((smin_h > 0) ? GB_LAYOUT_LEN_PX : GB_LAYOUT_LEN_AUTO);
    tmp->val[GB_LAYOUT_SLOT_MIN_H] = (double)smin_h / 120.0;

    bool has_mw = (smax_w < LY_INF_SP) || ((fl & GB_LAYOUT_CSS_EXPLICIT_MAX_W) != 0u);
    bool has_mh = (smax_h < LY_INF_SP) || ((fl & GB_LAYOUT_CSS_EXPLICIT_MAX_H) != 0u);
    tmp->unit[GB_LAYOUT_SLOT_MAX_W] = (uint8_t)(has_mw ? GB_LAYOUT_LEN_PX : GB_LAYOUT_LEN_NONE);
    tmp->val[GB_LAYOUT_SLOT_MAX_W] = has_mw ? ((double)smax_w / 120.0) : 0.0;
    tmp->unit[GB_LAYOUT_SLOT_MAX_H] = (uint8_t)(has_mh ? GB_LAYOUT_LEN_PX : GB_LAYOUT_LEN_NONE);
    tmp->val[GB_LAYOUT_SLOT_MAX_H] = has_mh ? ((double)smax_h / 120.0) : 0.0;
    tmp->unit[GB_LAYOUT_SLOT_BASIS] = (uint8_t)GB_LAYOUT_LEN_AUTO;

    for (unsigned k = GB_LAYOUT_SLOT_PAD_T; k < GB_LAYOUT_SLOT_COUNT; ++k) {
        tmp->unit[k] = (uint8_t)GB_LAYOUT_LEN_PX;
    }
    if (is_cont) {
        uint32_t r = ly_slot_rank(ctx, s);
        if (r != LY_NO_U32) {
            int32_t pl, pr, pt, pb, g, cg, rg;
            ly_op_spacings(ctx, &ctx->ops[r], &pl, &pr, &pt, &pb, &g);
            ly_op_gaps(ctx, &ctx->ops[r], g, &cg, &rg);
            tmp->val[GB_LAYOUT_SLOT_PAD_T] = (double)pt / 120.0;
            tmp->val[GB_LAYOUT_SLOT_PAD_R] = (double)pr / 120.0;
            tmp->val[GB_LAYOUT_SLOT_PAD_B] = (double)pb / 120.0;
            tmp->val[GB_LAYOUT_SLOT_PAD_L] = (double)pl / 120.0;
            tmp->val[GB_LAYOUT_SLOT_COL_GAP] = (double)cg / 120.0;
            tmp->val[GB_LAYOUT_SLOT_ROW_GAP] = (double)rg / 120.0;
        }
    }
    if (ce != nullptr) {
        tmp->val[GB_LAYOUT_SLOT_MAR_L] = (double)ce->margin_l_sp / 120.0;
        tmp->val[GB_LAYOUT_SLOT_MAR_R] = (double)ce->margin_r_sp / 120.0;
        tmp->val[GB_LAYOUT_SLOT_MAR_T] = (double)ce->margin_t_sp / 120.0;
        tmp->val[GB_LAYOUT_SLOT_MAR_B] = (double)ce->margin_b_sp / 120.0;
        tmp->scroll_f64[0] = (double)ce->scroll_x_sp / 120.0;
        tmp->scroll_f64[1] = (double)ce->scroll_y_sp / 120.0;
    }
    tmp->grow_f64 = (double)ly_grow_q8_s(ctx, s) / 256.0;
    tmp->shrink_f64 = (double)ly_shrink_q8_s(ctx, s) / 256.0;
    double px = tmp->val[GB_LAYOUT_SLOT_PAD_L] + tmp->val[GB_LAYOUT_SLOT_PAD_R];
    double py = tmp->val[GB_LAYOUT_SLOT_PAD_T] + tmp->val[GB_LAYOUT_SLOT_PAD_B];
    tmp->intr_min_w = fmax(0.0, (double)ly_min_w_s(ctx, s) / 120.0 - px);
    tmp->intr_pref_w = fmax(0.0, (double)ly_pref_w_s(ctx, s) / 120.0 - px);
    tmp->intr_max_w = tmp->intr_pref_w;
    tmp->intr_min_h = fmax(0.0, (double)ly_min_h_s(ctx, s) / 120.0 - py);
    tmp->intr_pref_h = fmax(0.0, (double)ly_pref_h_s(ctx, s) / 120.0 - py);
    tmp->intr_max_h = tmp->intr_pref_h;
    int32_t asc = ly_ascent_sp_s(ctx, s);
    if (asc != INT32_MIN) {
        tmp->intr_base_y = fmax(0.0, (double)asc / 120.0 - tmp->val[GB_LAYOUT_SLOT_PAD_T]);
        tmp->has_intr_base = true;
    }
    return tmp;
}

/* Built-in long-double iterative-freezing flex allocator (used if flex_alloc_fn == nullptr).
 * Uses dedicated es->flex_active if count > 64 so it never aliases or reallocates caller buffers.
 */
static int ly_css_flex_alloc(struct gb_layout_ctx *ctx, const double *min_v, const double *pref_v,
                             const double *max_v, const double *grow_v, const double *shrink_v,
                             size_t count, double available, double *out_sizes)
{
    if (count == 0u) {
        return 0;
    }
    if (!isfinite(available) || available < 0.0) {
        return -EINVAL;
    }
    if (ctx->flex_alloc_fn != nullptr) {
        return ctx->flex_alloc_fn(ctx->flex_alloc_user, min_v, pref_v, max_v, grow_v, shrink_v,
                                  count, available, out_sizes);
    }
    long double bases = 0.0L;
    for (size_t i = 0u; i < count; ++i) {
        if (!isfinite(min_v[i]) || min_v[i] < 0.0 || !isfinite(pref_v[i]) || pref_v[i] < 0.0 ||
            isnan(max_v[i]) || max_v[i] < min_v[i] || !isfinite(grow_v[i]) || grow_v[i] < 0.0 ||
            !isfinite(shrink_v[i]) || shrink_v[i] < 0.0) {
            return -EINVAL;
        }
        double b = ly_f64_bound(pref_v[i], min_v[i], max_v[i]);
        out_sizes[i] = b;
        bases += (long double)b;
    }
    long double diff = (long double)available - bases;
    if (diff == 0.0L) {
        return 0;
    }
    bool grow = (diff > 0.0L);
    long double rem = fabsl(diff);
    uint8_t active_inline[64];
    uint8_t *active = active_inline;
    if (count > 64u) {
        if (count > (size_t)(UINT32_MAX / 4u)) {
            return -ENOMEM;
        }
        active = ly_ext_ensure_flex_active(ctx, (uint32_t)count);
        if (active == nullptr) {
            return -ENOMEM;
        }
    }
    size_t act_cnt = 0u;
    for (size_t i = 0u; i < count; ++i) {
        double w = grow ? grow_v[i] : shrink_v[i];
        long double cap = grow ? ((long double)max_v[i] - (long double)out_sizes[i])
                               : ((long double)out_sizes[i] - (long double)min_v[i]);
        bool ok = (w > 0.0 && cap > 0.0L);
        active[i] = ok ? 1u : 0u;
        if (ok) {
            act_cnt++;
        }
    }
    for (size_t iter = 0u; iter < count && act_cnt > 0u && rem > 0.0L; ++iter) {
        long double wsum = 0.0L;
        for (size_t i = 0u; i < count; ++i) {
            if (active[i] != 0u) {
                wsum += (long double)(grow ? grow_v[i] : shrink_v[i]);
            }
        }
        if (wsum <= 0.0L) {
            break;
        }
        long double lambda = rem / wsum;
        bool froze = false;
        for (size_t i = 0u; i < count; ++i) {
            if (active[i] == 0u) {
                continue;
            }
            double w = grow ? grow_v[i] : shrink_v[i];
            long double cap = grow ? ((long double)max_v[i] - (long double)out_sizes[i])
                                   : ((long double)out_sizes[i] - (long double)min_v[i]);
            if (lambda * (long double)w >= cap) {
                out_sizes[i] = grow ? max_v[i] : min_v[i];
                rem = fmaxl(0.0L, rem - cap);
                active[i] = 0u;
                act_cnt--;
                froze = true;
            }
        }
        if (!froze) {
            for (size_t i = 0u; i < count; ++i) {
                if (active[i] == 0u) {
                    continue;
                }
                double w = grow ? grow_v[i] : shrink_v[i];
                long double delta = lambda * (long double)w;
                double nv = 0.0;
                int nr = ly_f64_number(grow ? ((long double)out_sizes[i] + delta)
                                            : ((long double)out_sizes[i] - delta),
                                       &nv);
                if (nr != 0) {
                    return nr;
                }
                out_sizes[i] = ly_f64_bound(nv, min_v[i], max_v[i]);
            }
            break;
        }
    }
    return 0;
}

static struct gb_layout_track ly_grid_track_spec(const struct ly_grid_ext *ge, unsigned axis,
                                                 size_t idx)
{
    if (axis == 0u) {
        if (ge != nullptr && idx < ge->col_count) {
            return ge->cols[idx];
        }
        return (struct gb_layout_track){.value = 1.0, .unit = GB_LAYOUT_TRACK_FR};
    }
    if (ge != nullptr && idx < ge->row_count) {
        return ge->rows[idx];
    }
    if (ge != nullptr && ge->grid_rows > 0u && idx < ge->grid_rows) {
        return (struct gb_layout_track){.value = 1.0, .unit = GB_LAYOUT_TRACK_FR};
    }
    return (struct gb_layout_track){.value = 0.0, .unit = GB_LAYOUT_TRACK_AUTO};
}

static int ly_grid_intrinsic_axis_f64(const struct ly_grid_ext *ge, uint16_t css_flags,
                                      unsigned axis, size_t count, double inner, double gap,
                                      const double *cmin, const double *cpref, const double *cmax,
                                      double *out_min, double *out_pref, double *out_max)
{
    if (count == 0u) {
        *out_min = *out_pref = *out_max = 0.0;
        return 0;
    }
    bool ov_vis = (css_flags & GB_LAYOUT_CSS_OVERFLOW_HIDDEN_MIN) == 0u;
    long double sum_min = 0.0L, sum_pref = 0.0L, sum_max = 0.0L;
    long double unit_pref = 0.0L, unit_max = 0.0L;
    for (size_t i = 0u; i < count; ++i) {
        struct gb_layout_track t = ly_grid_track_spec(ge, axis, i);
        if (t.unit == GB_LAYOUT_TRACK_FR && t.value > 0.0) {
            unit_pref = fmaxl(unit_pref, (long double)cpref[i] / (long double)t.value);
            unit_max = fmaxl(unit_max, (long double)cmax[i] / (long double)t.value);
        }
    }
    for (size_t i = 0u; i < count; ++i) {
        struct gb_layout_track t = ly_grid_track_spec(ge, axis, i);
        long double tmin = (long double)cmin[i];
        long double tpref = (long double)cpref[i];
        long double tmax = (long double)cmax[i];
        if (t.unit == GB_LAYOUT_TRACK_PX) {
            tmin = tpref = tmax = (long double)t.value;
        } else if (t.unit == GB_LAYOUT_TRACK_PERCENT && isfinite(inner)) {
            tmin = tpref = tmax = (long double)t.value * (long double)inner / 100.0L;
        } else if (t.unit == GB_LAYOUT_TRACK_MIN_CONTENT) {
            tmin = tpref = tmax = (long double)cmin[i];
        } else if (t.unit == GB_LAYOUT_TRACK_MAX_CONTENT) {
            tmin = tpref = tmax = (long double)cmax[i];
        } else if (t.unit == GB_LAYOUT_TRACK_FR) {
            tmin = ov_vis ? (long double)cmin[i] : 0.0L;
            tpref = fmaxl(tmin, unit_pref * (long double)t.value);
            tmax = fmaxl(tpref, unit_max * (long double)t.value);
        }
        sum_min += tmin;
        sum_pref += fmaxl(tmin, tpref);
        sum_max += fmaxl(tmin, tmax);
    }
    long double gaps = (count > 1u) ? ((long double)(count - 1u) * (long double)gap) : 0.0L;
    int r = ly_f64_number(fmaxl(0.0L, sum_min + gaps), out_min);
    if (r == 0) {
        r = ly_f64_number(fmaxl((long double)*out_min, sum_pref + gaps), out_pref);
    }
    if (r == 0) {
        r = ly_f64_number(fmaxl((long double)*out_min, sum_max + gaps), out_max);
    }
    return r;
}

static int ly_grid_resolve_tracks_f64(struct gb_layout_ctx *ctx, const struct ly_grid_ext *ge,
                                      uint16_t css_flags, unsigned axis, size_t count, double inner,
                                      double gap, enum gb_layout_justify pack, const double *cmin,
                                      const double *cpref, const double *cmax, double *sizes,
                                      double *offsets, double *natural_total)
{
    if (count == 0u) {
        if (natural_total != nullptr) {
            *natural_total = 0.0;
        }
        return 0;
    }
    bool ov_vis = (css_flags & GB_LAYOUT_CSS_OVERFLOW_HIDDEN_MIN) == 0u;
    double gap_sum = 0.0;
    int r =
        (count > 1u) ? ly_f64_number((long double)(count - 1u) * (long double)gap, &gap_sum) : 0;
    if (r != 0) {
        return r;
    }
    bool has_fr = false;
    for (size_t i = 0u; i < count; ++i) {
        if (ly_grid_track_spec(ge, axis, i).unit == GB_LAYOUT_TRACK_FR) {
            has_fr = true;
        }
    }
    /* Scratch for non-fr flex solve (inline for <= 32, dedicated es->track_scratch for > 32
     * so caller slices in es->hfw_buf or es->tmp_d are never reallocated or invalidated). */
    double st_min[32], st_pref[32], st_max[32], st_grow[32], st_shrink[32], st_out[32];
    uint8_t st_act[32];
    double *f_min = st_min, *f_pref = st_pref, *f_max = st_max, *f_grow = st_grow,
           *f_shrink = st_shrink, *f_out = st_out;
    uint8_t *f_act = st_act;
    if (count > 32u) {
        if (count > (size_t)(UINT32_MAX / 112u)) {
            return -ENOMEM;
        }
        uint32_t act_d = (uint32_t)((count + sizeof(double) - 1u) / sizeof(double));
        uint32_t need_d = (uint32_t)(count * 6u) + act_d;
        double *ts = ly_ext_ensure_track_scratch(ctx, need_d);
        if (ts == nullptr) {
            return -ENOMEM;
        }
        f_min = ts;
        f_pref = ts + count;
        f_max = ts + 2u * count;
        f_grow = ts + 3u * count;
        f_shrink = ts + 4u * count;
        f_out = ts + 5u * count;
        f_act = (uint8_t *)(void *)(ts + 6u * count);
    }
    size_t non_fr = 0u;
    for (size_t i = 0u; i < count; ++i) {
        struct gb_layout_track t = ly_grid_track_spec(ge, axis, i);
        if (t.unit == GB_LAYOUT_TRACK_FR) {
            continue;
        }
        if (t.unit == GB_LAYOUT_TRACK_PX) {
            f_min[non_fr] = f_pref[non_fr] = f_max[non_fr] = t.value;
            f_grow[non_fr] = f_shrink[non_fr] = 0.0;
        } else if (t.unit == GB_LAYOUT_TRACK_PERCENT && isfinite(inner)) {
            double px = 0.0;
            r = ly_f64_number((long double)t.value * (long double)inner / 100.0L, &px);
            if (r != 0) {
                return r;
            }
            f_min[non_fr] = f_pref[non_fr] = f_max[non_fr] = px;
            f_grow[non_fr] = f_shrink[non_fr] = 0.0;
        } else if (t.unit == GB_LAYOUT_TRACK_MIN_CONTENT) {
            f_min[non_fr] = f_pref[non_fr] = f_max[non_fr] = cmin[i];
            f_grow[non_fr] = f_shrink[non_fr] = 0.0;
        } else if (t.unit == GB_LAYOUT_TRACK_MAX_CONTENT) {
            f_min[non_fr] = f_pref[non_fr] = f_max[non_fr] = cmax[i];
            f_grow[non_fr] = f_shrink[non_fr] = 0.0;
        } else {
            bool stretch_auto = !has_fr && pack == GB_LAYOUT_JUSTIFY_STRETCH && isfinite(inner);
            double pref = isfinite(inner) ? cmax[i] : cpref[i];
            f_min[non_fr] = cmin[i];
            f_pref[non_fr] = fmax(cmin[i], pref);
            f_max[non_fr] = stretch_auto ? HUGE_VAL : fmax(cmin[i], cmax[i]);
            f_grow[non_fr] = stretch_auto ? 1.0 : 0.0;
            f_shrink[non_fr] = 1.0;
        }
        non_fr++;
    }
    double avail = isfinite(inner) ? fmax(0.0, inner - gap_sum) : 0.0;
    if (non_fr > 0u) {
        if (!isfinite(inner)) {
            for (size_t k = 0u; k < non_fr; ++k) {
                f_out[k] = ly_f64_bound(f_pref[k], f_min[k], f_max[k]);
            }
        } else {
            r = ly_css_flex_alloc(ctx, f_min, f_pref, f_max, f_grow, f_shrink, non_fr, avail,
                                  f_out);
            if (r != 0) {
                return r;
            }
        }
        size_t k = non_fr;
        for (size_t i = count; i-- > 0u;) {
            if (ly_grid_track_spec(ge, axis, i).unit != GB_LAYOUT_TRACK_FR) {
                sizes[i] = f_out[--k];
            }
        }
    }
    long double non_fr_sum = 0.0L;
    for (size_t i = 0u; i < count; ++i) {
        if (ly_grid_track_spec(ge, axis, i).unit != GB_LAYOUT_TRACK_FR) {
            non_fr_sum += (long double)sizes[i];
        }
    }
    if (has_fr) {
        if (!isfinite(inner)) {
            long double unit_fr = 0.0L;
            for (size_t i = 0u; i < count; ++i) {
                struct gb_layout_track t = ly_grid_track_spec(ge, axis, i);
                if (t.unit == GB_LAYOUT_TRACK_FR && t.value > 0.0) {
                    unit_fr = fmaxl(unit_fr, (long double)cpref[i] / (long double)t.value);
                }
            }
            for (size_t i = 0u; i < count; ++i) {
                struct gb_layout_track t = ly_grid_track_spec(ge, axis, i);
                if (t.unit != GB_LAYOUT_TRACK_FR) {
                    continue;
                }
                double fm = ov_vis ? cmin[i] : 0.0;
                r = ly_f64_number(fmaxl((long double)fm, unit_fr * (long double)t.value),
                                  &sizes[i]);
                if (r != 0) {
                    return r;
                }
            }
        } else {
            long double free_space = fmaxl(0.0L, (long double)avail - non_fr_sum);
            for (size_t i = 0u; i < count; ++i) {
                struct gb_layout_track t = ly_grid_track_spec(ge, axis, i);
                bool act = false;
                if (t.unit == GB_LAYOUT_TRACK_FR) {
                    double fm = ov_vis ? cmin[i] : 0.0;
                    if (t.value <= 0.0) {
                        sizes[i] = fm;
                        free_space = fmaxl(0.0L, free_space - (long double)fm);
                    } else {
                        act = true;
                    }
                }
                f_act[i] = act ? 1u : 0u;
            }
            for (;;) {
                long double total_weight = 0.0L;
                for (size_t i = 0u; i < count; ++i) {
                    if (f_act[i] != 0u) {
                        total_weight += (long double)ly_grid_track_spec(ge, axis, i).value;
                    }
                }
                if (total_weight <= 0.0L || free_space <= 0.0L) {
                    for (size_t i = 0u; i < count; ++i) {
                        if (f_act[i] != 0u) {
                            sizes[i] = ov_vis ? cmin[i] : 0.0;
                        }
                    }
                    break;
                }
                bool froze = false;
                for (size_t i = 0u; i < count; ++i) {
                    if (f_act[i] == 0u) {
                        continue;
                    }
                    double fm = ov_vis ? cmin[i] : 0.0;
                    long double share = free_space *
                                        (long double)ly_grid_track_spec(ge, axis, i).value /
                                        total_weight;
                    if (share < (long double)fm) {
                        sizes[i] = fm;
                        free_space = fmaxl(0.0L, free_space - (long double)fm);
                        f_act[i] = 0u;
                        froze = true;
                    }
                }
                if (!froze) {
                    for (size_t i = 0u; i < count; ++i) {
                        if (f_act[i] == 0u) {
                            continue;
                        }
                        r = ly_f64_number(free_space *
                                              (long double)ly_grid_track_spec(ge, axis, i).value /
                                              total_weight,
                                          &sizes[i]);
                        if (r != 0) {
                            return r;
                        }
                    }
                    break;
                }
            }
        }
    }
    long double used = (long double)gap_sum;
    for (size_t i = 0u; i < count; ++i) {
        used += (long double)sizes[i];
    }
    if (natural_total != nullptr) {
        r = ly_f64_number(fmaxl(0.0L, used), natural_total);
        if (r != 0) {
            return r;
        }
    }
    if (offsets != nullptr) {
        long double rem = isfinite(inner) ? fmaxl(0.0L, (long double)inner - used) : 0.0L;
        long double start = 0.0L, step = (long double)gap;
        if (rem > 0.0L) {
            switch (pack) {
            case GB_LAYOUT_JUSTIFY_END:
                start = rem;
                break;
            case GB_LAYOUT_JUSTIFY_CENTER:
                start = rem * 0.5L;
                break;
            case GB_LAYOUT_JUSTIFY_SPACE_BETWEEN:
                if (count > 1u) {
                    step += rem / (long double)(count - 1u);
                }
                break;
            case GB_LAYOUT_JUSTIFY_SPACE_AROUND:
                start = rem / (long double)(2u * count);
                step += rem / (long double)count;
                break;
            case GB_LAYOUT_JUSTIFY_SPACE_EVENLY:
                start = rem / (long double)(count + 1u);
                step += rem / (long double)(count + 1u);
                break;
            case GB_LAYOUT_JUSTIFY_START:
            case GB_LAYOUT_JUSTIFY_STRETCH:
            default:
                break;
            }
        }
        long double pos = start;
        for (size_t i = 0u; i < count; ++i) {
            r = ly_f64_number(pos, &offsets[i]);
            if (r != 0) {
                return r;
            }
            pos += (long double)sizes[i] + step;
        }
    }
    return 0;
}

static void ly_measure_leaf_f64(struct gb_layout_ctx *ctx, uint32_t h, uint32_t s, double avail_w,
                                double avail_h, struct gb_layout_measure_f64_out *out)
{
    const struct ly_css_len_ext *le = ly_css_len_get_h(ctx, h);
    if (le != nullptr && le->measure_f64_fn != nullptr) {
        struct gb_layout_measure_f64_out mf = {0};
        gb_layout_node_id hid = ly_make_handle(ctx->h_gen[h], h);
        uint64_t udata = (ctx->h_user_data != nullptr) ? ctx->h_user_data[h] : 0u;
        le->measure_f64_fn(le->measure_f64_ctx, hid, udata, avail_w, avail_h, &mf);
        double mw = (isfinite(mf.min_w) && mf.min_w >= 0.0) ? mf.min_w : 0.0;
        double pw = (isfinite(mf.pref_w) && mf.pref_w >= 0.0) ? mf.pref_w : 0.0;
        double xw = (isfinite(mf.max_w) && mf.max_w >= mw) ? mf.max_w : fmax(mw, pw);
        double mh = (isfinite(mf.min_h) && mf.min_h >= 0.0) ? mf.min_h : 0.0;
        double ph = (isfinite(mf.pref_h) && mf.pref_h >= 0.0) ? mf.pref_h : 0.0;
        double xh = (isfinite(mf.max_h) && mf.max_h >= mh) ? mf.max_h : fmax(mh, ph);
        *out = (struct gb_layout_measure_f64_out){
            .min_w = mw,
            .pref_w = pw,
            .max_w = xw,
            .min_h = mh,
            .pref_h = ph,
            .max_h = xh,
            .baseline_x = isfinite(mf.baseline_x) ? mf.baseline_x : 0.0,
            .baseline_y = isfinite(mf.baseline_y) ? mf.baseline_y : 0.0,
            .has_baseline = mf.has_baseline,
        };
        return;
    }
    enum gb_layout_node_kind kind = ly_hot_kind(&ctx->hot[s]);
    if (kind == GB_LAYOUT_KIND_LEAF_TEXT || (ctx->cold[h].u.text.meas_flags & 0x8000u) != 0u) {
        int32_t aw_sp = isfinite(avail_w) ? ly_f64_to_sp120(fmax(0.0, avail_w)) : 0;
        int32_t ah_sp = isfinite(avail_h) ? ly_f64_to_sp120(fmax(0.0, avail_h)) : 0;
        int32_t fb_w = ly_spec_pref_w_h(ctx, h), fb_h = ly_spec_pref_h_h(ctx, h);
        struct gb_layout_measure_out mout = {0};
        ly_measure_leaf_h(ctx, h, s, aw_sp, ah_sp, fb_w, fb_h, &mout);
        *out = (struct gb_layout_measure_f64_out){
            .min_w = (double)mout.min_w_sp / 120.0,
            .pref_w = (double)mout.pref_w_sp / 120.0,
            .max_w = (double)mout.pref_w_sp / 120.0,
            .min_h = (double)mout.min_h_sp / 120.0,
            .pref_h = (double)mout.pref_h_sp / 120.0,
            .max_h = (double)mout.pref_h_sp / 120.0,
            .baseline_x = 0.0,
            .baseline_y = (double)mout.baseline_sp / 120.0,
            .has_baseline = (mout.baseline_sp > 0),
        };
        return;
    }
    *out = (struct gb_layout_measure_f64_out){0};
}

static int ly_css_child_contrib(const struct gb_layout_ctx *ctx, uint32_t ch, uint32_t cs,
                                unsigned axis, unsigned parent_main, double basis_w, double basis_h,
                                const double pad[4], double *out_min, double *out_pref,
                                double *out_max, double *out_cmax)
{
    struct ly_css_len_ext tmp;
    const struct ly_css_len_ext *le = ly_css_get_or_synth_len(ctx, ch, cs, &tmp);
    const struct ly_css_ext *ce = ly_css_get_h(ctx, ch);
    uint16_t fl = (ce != nullptr) ? ce->css_flags : 0u;
    unsigned b_idx = axis ? 0u : 3u, a_idx = axis ? 2u : 1u;
    double pad_sum = 0.0;
    int r = ly_f64_number((long double)pad[b_idx] + (long double)pad[a_idx], &pad_sum);
    if (r != 0) {
        return r;
    }
    double c_min = axis ? le->intr_min_h : le->intr_min_w;
    double c_pref = axis ? le->intr_pref_h : le->intr_pref_w;
    double c_max = axis ? le->intr_max_h : le->intr_max_w;
    if (axis == 0u && le->has_fw_f64) {
        enum gb_layout_firewall fw = (enum gb_layout_firewall)(ctx->hot[cs].meta & LY_META_FW_MASK);
        if (fw == GB_LAYOUT_FW_FIXED || fw == GB_LAYOUT_FW_TABULAR ||
            fw == GB_LAYOUT_FW_HYSTERESIS) {
            c_pref = fmax(0.0, le->fw_stable_w_f64 - pad_sum);
            c_min = fmin(c_min, c_pref);
            c_max = fmax(c_max, c_pref);
        }
    }
    bool is_main = (axis == parent_main);
    double basis = axis ? basis_h : basis_w;
    r = ly_css_resolve_axis(le, fl, axis, basis, pad_sum, c_min, c_pref, c_max, is_main, out_min,
                            out_pref, out_max);
    if (r != 0) {
        return r;
    }
    if (out_cmax != nullptr) {
        enum gb_layout_len_slot sz_slot = axis ? GB_LAYOUT_SLOT_HEIGHT : GB_LAYOUT_SLOT_WIDTH;
        bool auto_sz = (ly_css_unit_proj(le, sz_slot, basis) == GB_LAYOUT_LEN_AUTO);
        bool auto_bs =
            !is_main || (ly_css_unit_proj(le, GB_LAYOUT_SLOT_BASIS, basis) == GB_LAYOUT_LEN_AUTO);
        double cm = *out_pref;
        if (auto_sz && auto_bs) {
            r = ly_f64_number((long double)c_max + (long double)pad_sum, &cm);
            if (r != 0) {
                return r;
            }
        }
        *out_cmax = ly_f64_bound(cm, *out_min, *out_max);
    }
    return 0;
}

/* Compute wrapped natural content width of a wrapping COLUMN at definite inner_h */
static int ly_eval_wrap_col_w_f64(struct gb_layout_ctx *ctx, const struct ly_cont_op *op,
                                  uint32_t u, double inner_h, double basis_w, double basis_h,
                                  double col_gap, double row_gap, double *out_w)
{
    uint32_t cnt = ly_op_cnt(op);
    bool unit_ch = (ly_op_flags(op) & LY_OPF_UNIT_CH) != 0u;
    long double total_w = 0.0L;
    uint32_t runs = 0u;
    uint32_t i = 0u;
    while (i < cnt) {
        long double run_h = 0.0L;
        double run_w = 0.0;
        uint32_t run_c = 0u;
        while (i < cnt) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                i++;
                continue;
            }
            uint32_t ch = ly_slot_h(ctx, c);
            struct ly_css_len_ext tmp;
            const struct ly_css_len_ext *cle = ly_css_get_or_synth_len(ctx, ch, c, &tmp);
            double cpad[4], cmar[4], cgap[2];
            int r = ly_css_resolve_spacing(cle, basis_w, basis_h, cpad, cmar, cgap);
            if (r != 0) {
                return r;
            }
            double mn_y = 0.0, pf_y = 0.0, mx_y = 0.0;
            r = ly_css_child_contrib(ctx, ch, c, 1u, 1u, basis_w, basis_h, cpad, &mn_y, &pf_y,
                                     &mx_y, nullptr);
            if (r != 0) {
                return r;
            }
            double mn_x = 0.0, pf_x = 0.0, mx_x = 0.0;
            r = ly_css_child_contrib(ctx, ch, c, 0u, 1u, basis_w, basis_h, cpad, &mn_x, &pf_x,
                                     &mx_x, nullptr);
            if (r != 0) {
                return r;
            }
            double ih = ly_f64_bound(pf_y, mn_y, mx_y);
            double iw = ly_f64_bound(pf_x, mn_x, mx_x);
            long double oh =
                fmaxl(0.0L, (long double)ih + (long double)cmar[0] + (long double)cmar[2]);
            double ow = 0.0;
            r = ly_f64_number(
                fmaxl(0.0L, (long double)iw + (long double)cmar[3] + (long double)cmar[1]), &ow);
            if (r != 0) {
                return r;
            }
            long double add_h = (run_c > 0u) ? ((long double)row_gap + oh) : oh;
            if (run_c > 0u && run_h + add_h > (long double)inner_h) {
                break;
            }
            run_h += add_h;
            if (ow > run_w) {
                run_w = ow;
            }
            run_c++;
            i++;
        }
        if (run_c > 0u) {
            if (runs > 0u) {
                total_w += (long double)col_gap;
            }
            total_w += (long double)run_w;
            runs++;
        }
    }
    return ly_f64_number(fmaxl(0.0L, total_w), out_w);
}

/* Iterative, zero-recursion, memoized exact-double HFW height + baseline evaluator */
static int ly_eval_hfw_f64_raw(struct gb_layout_ctx *ctx, uint32_t root_u, double root_w,
                               double root_parent_bw, double root_parent_bh, double *out_h,
                               double *out_nat_h, double *out_base_y, bool *out_has_base)
{
    struct ly_ext_state *es = ly_ensure_ext_state(ctx);
    if (es == nullptr || !ly_ext_ensure_hfw_memo(ctx)) {
        int aerr = ly_alloc_err_code(ctx);
        ly_set_solve_error(ctx, aerr, ly_slot_h(ctx, root_u));
        return aerr;
    }
    uint32_t ep = es->hfw_epoch;

    /* Collision-free per-slot memo check for root */
    {
        uint64_t kw = ly_f64_bits(root_w);
        uint64_t kpw = ly_f64_bits(root_parent_bw);
        uint64_t kph = ly_f64_bits(root_parent_bh);
        const struct ly_hfw_f64_memo *hm =
            (root_u < es->hfw_memo_cap) ? &es->hfw_memo[root_u] : nullptr;
        if (hm != nullptr && hm->epoch == ep && hm->slot == root_u && hm->key_bits_w == kw &&
            hm->key_bits_pbw == kpw && hm->key_bits_pbh == kph) {
            *out_h = hm->out_h;
            if (out_nat_h != nullptr) {
                *out_nat_h = hm->out_nat_h;
            }
            *out_base_y = hm->out_base_y;
            *out_has_base = hm->has_base;
            return 0;
        }
    }

    struct ly_hfw_f64_frame inline_stk[32];
    struct ly_hfw_f64_frame *stk = inline_stk;
    uint32_t stk_cap = 32u;
    uint32_t sp = 0u;
    uint32_t hbuf_top = 0u;

    /* Push initial node helper via iterative loop state */
    uint32_t push_u = root_u;
    double push_w = root_w, push_pbw = root_parent_bw, push_pbh = root_parent_bh;
    bool have_push = true;
    double ret_h = 0.0, ret_nat_h = 0.0, ret_base = 0.0;
    bool ret_has_base = false;

    for (;;) {
        if (have_push) {
            have_push = false;
            uint32_t pu = push_u;
            uint32_t puh = ly_slot_h(ctx, pu);
            const struct ly_hot_node *hpu = &ctx->hot[pu];
            if ((hpu->flags & LY_FL_SPEC_VIS) == 0u) {
                ret_h = 0.0;
                ret_nat_h = 0.0;
                ret_base = 0.0;
                ret_has_base = false;
                goto deliver_ret;
            }
            /* Collision-free per-slot memo lookup */
            uint64_t kw = ly_f64_bits(push_w);
            uint64_t kpw = ly_f64_bits(push_pbw);
            uint64_t kph = ly_f64_bits(push_pbh);
            uint32_t hi = pu;
            const struct ly_hfw_f64_memo *hm =
                (hi < es->hfw_memo_cap) ? &es->hfw_memo[hi] : nullptr;
            if (hm != nullptr && hm->epoch == ep && hm->slot == pu && hm->key_bits_w == kw &&
                hm->key_bits_pbw == kpw && hm->key_bits_pbh == kph) {
                ret_h = hm->out_h;
                ret_nat_h = hm->out_nat_h;
                ret_base = hm->out_base_y;
                ret_has_base = hm->has_base;
                goto deliver_ret;
            }

            struct ly_css_len_ext tmp_le;
            const struct ly_css_len_ext *le = ly_css_get_or_synth_len(ctx, puh, pu, &tmp_le);
            const struct ly_css_ext *ce = ly_css_get_h(ctx, puh);
            uint16_t fl = (ce != nullptr) ? ce->css_flags : 0u;
            double pad[4], mar[4], gap[2];
            int r = ly_css_resolve_spacing(le, push_pbw, push_pbh, pad, mar, gap);
            if (r != 0) {
                ly_set_solve_error(ctx, r, puh);
                return r;
            }
            double pad_x = 0.0, pad_y = 0.0;
            r = ly_f64_number((long double)pad[3] + (long double)pad[1], &pad_x);
            if (r == 0) {
                r = ly_f64_number((long double)pad[0] + (long double)pad[2], &pad_y);
            }
            if (r != 0) {
                ly_set_solve_error(ctx, r, puh);
                return r;
            }
            double inner_w = fmax(0.0, push_w - pad_x);
            enum gb_layout_node_kind kind = ly_hot_kind(hpu);

            if (!ly_is_container_kind(kind)) {
                struct gb_layout_measure_f64_out mf = {0};
                ly_measure_leaf_f64(ctx, puh, pu, inner_w, HUGE_VAL, &mf);
                double mn_h = 0.0, pf_h = 0.0, mx_h = 0.0;
                r = ly_css_resolve_axis(le, fl, 1u, push_pbh, pad_y, mf.min_h, mf.pref_h, mf.max_h,
                                        false, &mn_h, &pf_h, &mx_h);
                if (r != 0) {
                    ly_set_solve_error(ctx, r, puh);
                    return r;
                }
                ret_h = ly_f64_bound(pf_h, mn_h, mx_h);
                ret_nat_h = mf.pref_h;
                ret_base = pad[0] + mf.baseline_y;
                ret_has_base = mf.has_baseline;
                es->hfw_memo[hi] = (struct ly_hfw_f64_memo){
                    .key_bits_w = kw,
                    .key_bits_pbw = kpw,
                    .key_bits_pbh = kph,
                    .slot = pu,
                    .epoch = ep,
                    .out_h = ret_h,
                    .out_nat_h = ret_nat_h,
                    .out_base_y = ret_base,
                    .has_base = ret_has_base,
                };
                goto deliver_ret;
            }

            uint32_t rank = ly_slot_rank(ctx, pu);
            const struct ly_cont_op *op = &ctx->ops[rank];
            uint32_t cnt = ly_op_cnt(op);
            if (cnt == 0u) {
                double mn_h = 0.0, pf_h = 0.0, mx_h = 0.0;
                r = ly_css_resolve_axis(le, fl, 1u, push_pbh, pad_y, 0.0, 0.0, 0.0, false, &mn_h,
                                        &pf_h, &mx_h);
                if (r != 0) {
                    ly_set_solve_error(ctx, r, puh);
                    return r;
                }
                ret_h = ly_f64_bound(pf_h, mn_h, mx_h);
                ret_nat_h = 0.0;
                ret_base = pad[0];
                ret_has_base = false;
                es->hfw_memo[hi] = (struct ly_hfw_f64_memo){
                    .key_bits_w = kw,
                    .key_bits_pbw = kpw,
                    .key_bits_pbh = kph,
                    .slot = pu,
                    .epoch = ep,
                    .out_h = ret_h,
                    .out_nat_h = 0.0,
                    .out_base_y = ret_base,
                    .has_base = false,
                };
                goto deliver_ret;
            }

            /* Determine own definite inner height if independent of children */
            double own_inner_h = HUGE_VAL;
            {
                enum gb_layout_len_unit uh_u =
                    ly_css_unit_proj(le, GB_LAYOUT_SLOT_HEIGHT, push_pbh);
                enum gb_layout_len_unit umn_u =
                    ly_css_unit_proj(le, GB_LAYOUT_SLOT_MIN_H, push_pbh);
                enum gb_layout_len_unit umx_u =
                    ly_css_unit_proj(le, GB_LAYOUT_SLOT_MAX_H, push_pbh);
                if (uh_u != GB_LAYOUT_LEN_AUTO && uh_u != GB_LAYOUT_LEN_MIN_CONTENT &&
                    uh_u != GB_LAYOUT_LEN_MAX_CONTENT && umn_u != GB_LAYOUT_LEN_MIN_CONTENT &&
                    umn_u != GB_LAYOUT_LEN_MAX_CONTENT && umx_u != GB_LAYOUT_LEN_MIN_CONTENT &&
                    umx_u != GB_LAYOUT_LEN_MAX_CONTENT) {
                    double mn_h = 0.0, pf_h = 0.0, mx_h = 0.0;
                    if (ly_css_resolve_axis(le, fl, 1u, push_pbh, pad_y, 0.0, 0.0, 0.0, false,
                                            &mn_h, &pf_h, &mx_h) == 0) {
                        own_inner_h = fmax(0.0, ly_f64_bound(pf_h, mn_h, mx_h) - pad_y);
                    }
                }
            }

            if (!ly_ext_ensure_hfw_stk(ctx, &stk, &stk_cap, sp, inline_stk)) {
                int aerr = ly_alloc_err_code(ctx);
                ly_set_solve_error(ctx, aerr, puh);
                return aerr;
            }
            struct ly_hfw_f64_frame f = {
                .u = pu,
                .uh = puh,
                .r = rank,
                .ch_idx = 0u,
                .cnt = cnt,
                .unit_ch = (ly_op_flags(op) & LY_OPF_UNIT_CH) != 0u,
                .assigned_w = push_w,
                .parent_bw = push_pbw,
                .parent_bh = push_pbh,
                .inner_w = inner_w,
                .inner_h_basis = own_inner_h,
                .buf_off = hbuf_top,
                .buf_len = 0u,
            };
            memcpy(f.pad, pad, sizeof(pad));
            memcpy(f.gap, gap, sizeof(gap));

            enum gb_layout_axis ax = ly_op_axis(op);
            bool scroll_h = (ax == GB_LAYOUT_AXIS_SCROLL) && ly_scroll_is_horiz(ce);
            bool wrap_r = (ax == GB_LAYOUT_AXIS_ROW && ce != nullptr &&
                           (ce->css_flags & GB_LAYOUT_CSS_WRAP) != 0u);
            f.is_wrap = wrap_r;

            if (kind == GB_LAYOUT_KIND_VIEW_THAT_FITS) {
                uint32_t chosen = LY_NO_U32;
                for (uint32_t i = 0u; i < cnt; ++i) {
                    uint32_t c = f.unit_ch ? (pu + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
                    if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                        continue;
                    }
                    chosen = c;
                    if ((double)ly_pref_w_s(ctx, c) / 120.0 <= inner_w) {
                        break;
                    }
                }
                if (chosen == LY_NO_U32) {
                    ret_h = pad_y;
                    ret_nat_h = 0.0;
                    ret_base = pad[0];
                    ret_has_base = false;
                    goto deliver_ret;
                }
                f.mode = 0u;
                f.ch_idx = chosen;
                f.cnt = 1u;
            } else if (ax == GB_LAYOUT_AXIS_COL || (ax == GB_LAYOUT_AXIS_SCROLL && !scroll_h)) {
                f.mode = 1u;
            } else if (ax == GB_LAYOUT_AXIS_FLOW || wrap_r) {
                f.mode = 2u;
            } else if (ax == GB_LAYOUT_AXIS_GRID) {
                const struct ly_grid_ext *ge = ly_grid_get_h(ctx, puh);
                uint32_t gcols =
                    (ge != nullptr)
                        ? (ge->col_count ? (uint32_t)ge->col_count
                                         : (ge->grid_cols ? (uint32_t)ge->grid_cols : 1u))
                        : (op->grid_cols ? (uint32_t)op->grid_cols : 1u);
                uint32_t vis_n = 0u;
                for (uint32_t i = 0u; i < cnt; ++i) {
                    uint32_t c = f.unit_ch ? (pu + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
                    if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) != 0u) {
                        vis_n++;
                    }
                }
                uint32_t exp_r = (ge != nullptr) ? (ge->row_count ? (uint32_t)ge->row_count
                                                                  : (uint32_t)ge->grid_rows)
                                                 : 0u;
                uint32_t need_r = (vis_n > 0u) ? ((vis_n - 1u) / gcols + 1u) : 0u;
                uint32_t grows = (exp_r > need_r) ? exp_r : need_r;
                /* Layout in hfw_buf: [col_sizes(gcols) | row_h(grows) | row_asc(grows) |
                 * row_desc(grows)] */
                uint32_t need_buf = gcols + grows * 3u;
                uint32_t scratch_off = hbuf_top + need_buf;
                if (!ly_ext_ensure_hfw_buf(ctx, hbuf_top, scratch_off + gcols * 3u)) {
                    int aerr = ly_alloc_err_code(ctx);
                    ly_set_solve_error(ctx, aerr, puh);
                    return aerr;
                }
                for (uint32_t k = 0u; k < need_buf + gcols * 3u; ++k) {
                    es->hfw_buf[hbuf_top + k] = 0.0;
                }
                double *cmin = &es->hfw_buf[scratch_off];
                double *cpref = cmin + gcols, *cmax = cpref + gcols;
                uint32_t vi = 0u;
                for (uint32_t i = 0u; i < cnt; ++i) {
                    uint32_t c = f.unit_ch ? (pu + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
                    if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                        continue;
                    }
                    uint32_t ci = vi % gcols;
                    vi++;
                    uint32_t ch = ly_slot_h(ctx, c);
                    struct ly_css_len_ext ctmp;
                    const struct ly_css_len_ext *cle = ly_css_get_or_synth_len(ctx, ch, c, &ctmp);
                    double cpad[4], cmar[4], cgap[2];
                    r = ly_css_resolve_spacing(cle, inner_w, own_inner_h, cpad, cmar, cgap);
                    if (r != 0) {
                        ly_set_solve_error(ctx, r, ch);
                        return r;
                    }
                    double mn = 0.0, pf = 0.0, mx = 0.0, cmx = 0.0;
                    r = ly_css_child_contrib(ctx, ch, c, 0u, 0u, inner_w, own_inner_h, cpad, &mn,
                                             &pf, &mx, &cmx);
                    if (r != 0) {
                        ly_set_solve_error(ctx, r, ch);
                        return r;
                    }
                    long double mx_mar = (long double)cmar[3] + (long double)cmar[1];
                    double vmin = 0.0, vpref = 0.0, vmax = 0.0;
                    r = ly_f64_number(fmaxl(0.0L, (long double)mn + mx_mar), &vmin);
                    if (r == 0) {
                        r = ly_f64_number(
                            fmaxl(0.0L, (long double)ly_f64_bound(pf, mn, mx) + mx_mar), &vpref);
                    }
                    if (r == 0) {
                        r = ly_f64_number(fmaxl(0.0L, (long double)cmx + mx_mar), &vmax);
                    }
                    if (r != 0) {
                        ly_set_solve_error(ctx, r, ch);
                        return r;
                    }
                    cmin[ci] = fmax(cmin[ci], vmin);
                    cpref[ci] = fmax(cpref[ci], vpref);
                    cmax[ci] = fmax(cmax[ci], vmax);
                }
                double *csz = &es->hfw_buf[hbuf_top];
                r = ly_grid_resolve_tracks_f64(ctx, ge, fl, 0u, gcols, inner_w, gap[0],
                                               ly_op_just_full(ctx, op), cmin, cpref, cmax, csz,
                                               nullptr, nullptr);
                if (r != 0) {
                    ly_set_solve_error(ctx, r, puh);
                    return r;
                }
                f.mode = 3u;
                f.grid_cols = gcols;
                f.grid_rows = grows;
                f.buf_len = need_buf;
                hbuf_top += need_buf;
            } else if (ax == GB_LAYOUT_AXIS_OVERLAY) {
                f.mode = 4u;
            } else if (scroll_h) {
                f.mode = 6u;
            } else {
                /* ROW (or BAR_TRIBAND): solve child widths along inner_w using hfw_buf only */
                uint32_t scratch_off = hbuf_top + cnt;
                if (!ly_ext_ensure_hfw_buf(ctx, hbuf_top, scratch_off + cnt * 6u)) {
                    int aerr = ly_alloc_err_code(ctx);
                    ly_set_solve_error(ctx, aerr, puh);
                    return aerr;
                }
                double *ws = &es->hfw_buf[hbuf_top];
                double *fmn = &es->hfw_buf[scratch_off];
                double *fpf = fmn + cnt, *fmx = fpf + cnt, *fgr = fmx + cnt, *fsh = fgr + cnt,
                       *res_w = fsh + cnt;
                long double mar_sum = 0.0L;
                uint32_t vis_n = 0u;
                for (uint32_t i = 0u; i < cnt; ++i) {
                    uint32_t c = f.unit_ch ? (pu + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
                    if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                        ws[i] = -1.0;
                        continue;
                    }
                    uint32_t ch = ly_slot_h(ctx, c);
                    struct ly_css_len_ext ctmp;
                    const struct ly_css_len_ext *cle = ly_css_get_or_synth_len(ctx, ch, c, &ctmp);
                    double cpad[4], cmar[4], cgap[2];
                    r = ly_css_resolve_spacing(cle, inner_w, own_inner_h, cpad, cmar, cgap);
                    if (r != 0) {
                        ly_set_solve_error(ctx, r, ch);
                        return r;
                    }
                    r = ly_css_child_contrib(ctx, ch, c, 0u, 0u, inner_w, own_inner_h, cpad,
                                             &fmn[vis_n], &fpf[vis_n], &fmx[vis_n], nullptr);
                    if (r != 0) {
                        ly_set_solve_error(ctx, r, ch);
                        return r;
                    }
                    fgr[vis_n] = cle->grow_f64;
                    fsh[vis_n] = cle->shrink_f64;
                    mar_sum += (long double)cmar[3] + (long double)cmar[1];
                    vis_n++;
                }
                long double gaps_ld =
                    (vis_n > 1u) ? ((long double)(vis_n - 1u) * (long double)gap[0]) : 0.0L;
                double av_flex = 0.0;
                r = ly_f64_number(fmaxl(0.0L, (long double)inner_w - mar_sum - gaps_ld), &av_flex);
                if (r == 0) {
                    r = ly_css_flex_alloc(ctx, fmn, fpf, fmx, fgr, fsh, vis_n, av_flex, res_w);
                }
                if (r != 0) {
                    ly_set_solve_error(ctx, r, puh);
                    return r;
                }
                ws = &es->hfw_buf[hbuf_top];
                res_w = &es->hfw_buf[scratch_off + cnt * 5u];
                uint32_t k = 0u;
                for (uint32_t i = 0u; i < cnt; ++i) {
                    uint32_t c = f.unit_ch ? (pu + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
                    if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) != 0u) {
                        ws[i] = res_w[k++];
                    }
                }
                f.mode = 5u;
                f.buf_len = cnt;
                hbuf_top += cnt;
            }
            stk[sp++] = f;
        }

        /* Advance top frame on stack */
        struct ly_hfw_f64_frame *f = &stk[sp - 1u];
        const struct ly_cont_op *op = &ctx->ops[f->r];
        enum gb_layout_align align_c = ly_op_align(op);
        bool pushed = false;

        if (f->mode == 0u) {
            if (f->cnt > 0u) {
                uint32_t c = f->ch_idx;
                f->cnt = 0u;
                f->pending_c = c;
                f->pending_mt = 0.0;
                f->pending_mb = 0.0;
                push_u = c;
                push_w = f->inner_w;
                push_pbw = f->inner_w;
                push_pbh = f->inner_h_basis;
                have_push = true;
                pushed = true;
            }
        } else {
            while (f->ch_idx < f->cnt) {
                uint32_t i = f->ch_idx++;
                uint32_t c = f->unit_ch ? (f->u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
                if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                    continue;
                }
                uint32_t ch = ly_slot_h(ctx, c);
                struct ly_css_len_ext ctmp;
                const struct ly_css_len_ext *cle = ly_css_get_or_synth_len(ctx, ch, c, &ctmp);
                const struct ly_css_ext *cce = ly_css_get_h(ctx, ch);
                uint16_t cfl = (cce != nullptr) ? cce->css_flags : 0u;
                enum gb_layout_align eff_a = ly_child_align_s(ctx, c, align_c);
                double pbw = f->inner_w, pbh = f->inner_h_basis;
                double cpad[4], cmar[4], cgap[2];
                int r = ly_css_resolve_spacing(cle, pbw, pbh, cpad, cmar, cgap);
                if (r != 0) {
                    ly_set_solve_error(ctx, r, ch);
                    return r;
                }
                double cw = 0.0;
                if (f->mode == 5u) {
                    cw = es->hfw_buf[f->buf_off + i];
                } else if (f->mode == 3u) {
                    uint32_t ci = f->vis_cnt % f->grid_cols;
                    uint32_t ri = f->vis_cnt / f->grid_cols;
                    f->pending_row = ri;
                    double cell_w = es->hfw_buf[f->buf_off + ci];
                    pbw = cell_w;
                    const struct ly_grid_ext *ge = ly_grid_get_h(ctx, f->uh);
                    struct gb_layout_track rt = ly_grid_track_spec(ge, 1u, ri);
                    if (rt.unit == GB_LAYOUT_TRACK_PX) {
                        pbh = rt.value;
                    } else if (rt.unit == GB_LAYOUT_TRACK_PERCENT && isfinite(f->inner_h_basis)) {
                        r = ly_f64_number(
                            (long double)rt.value * (long double)f->inner_h_basis / 100.0L, &pbh);
                        if (r != 0) {
                            ly_set_solve_error(ctx, r, f->uh);
                            return r;
                        }
                    }
                    r = ly_css_resolve_spacing(cle, pbw, pbh, cpad, cmar, cgap);
                    if (r != 0) {
                        ly_set_solve_error(ctx, r, ch);
                        return r;
                    }
                    r = ly_css_choose_size(cle, cfl, 0u, pbw, cell_w, true, cpad, cmar,
                                           cle->intr_min_w, cle->intr_pref_w, cle->intr_max_w, &cw);
                    if (r != 0) {
                        ly_set_solve_error(ctx, r, ch);
                        return r;
                    }
                } else if (f->mode == 1u) {
                    bool fill_x = (eff_a == GB_LAYOUT_ALIGN_STRETCH) && isfinite(f->inner_w);
                    r = ly_css_choose_size(cle, cfl, 0u, pbw, f->inner_w, fill_x, cpad, cmar,
                                           cle->intr_min_w, cle->intr_pref_w, cle->intr_max_w, &cw);
                    if (r != 0) {
                        ly_set_solve_error(ctx, r, ch);
                        return r;
                    }
                } else if (f->mode == 4u) {
                    bool fill_x = (cle->grow_f64 > 0.0) && isfinite(f->inner_w);
                    r = ly_css_choose_size(cle, cfl, 0u, pbw, f->inner_w, fill_x, cpad, cmar,
                                           cle->intr_min_w, cle->intr_pref_w, cle->intr_max_w, &cw);
                    if (r != 0) {
                        ly_set_solve_error(ctx, r, ch);
                        return r;
                    }
                } else if (f->mode == 2u) {
                    double mn = 0.0, pf = 0.0, mx = 0.0;
                    r = ly_css_child_contrib(ctx, ch, c, 0u, 0u, pbw, pbh, cpad, &mn, &pf, &mx,
                                             nullptr);
                    if (r != 0) {
                        ly_set_solve_error(ctx, r, ch);
                        return r;
                    }
                    cw = ly_f64_bound(pf, mn, mx);
                    r = ly_f64_number(
                        fmaxl(0.0L, (long double)cw + (long double)cmar[3] + (long double)cmar[1]),
                        &f->pending_outer_m);
                    if (r != 0) {
                        ly_set_solve_error(ctx, r, ch);
                        return r;
                    }
                } else {
                    /* SCROLL_ROW */
                    double mn = 0.0, pf = 0.0, mx = 0.0;
                    r = ly_css_child_contrib(ctx, ch, c, 0u, 0u, pbw, pbh, cpad, &mn, &pf, &mx,
                                             nullptr);
                    if (r != 0) {
                        ly_set_solve_error(ctx, r, ch);
                        return r;
                    }
                    cw = ly_f64_bound(pf, mn, mx);
                }
                f->pending_c = c;
                f->pending_mt = cmar[0];
                f->pending_mb = cmar[2];
                f->pending_cw = cw;
                f->pending_align = (uint8_t)eff_a;
                push_u = c;
                push_w = cw;
                push_pbw = pbw;
                push_pbh = pbh;
                have_push = true;
                pushed = true;
                break;
            }
        }

        if (pushed) {
            continue;
        }

        /* Finalize top frame f */
        double nat_h = f->acc_h;
        if (f->mode == 1u) {
            if (f->vis_cnt > 1u) {
                nat_h += (double)(f->vis_cnt - 1u) * f->gap[1];
            }
        } else if (f->mode == 2u) {
            if (f->line_cnt > 0u) {
                double lh = fmax(f->line_h, f->line_asc + f->line_desc);
                nat_h += lh;
            }
        } else if (f->mode == 3u) {
            const struct ly_grid_ext *ge = ly_grid_get_h(ctx, f->uh);
            const struct ly_css_ext *ce = ly_css_get_h(ctx, f->uh);
            uint16_t fl = (ce != nullptr) ? ce->css_flags : 0u;
            double *rh = &es->hfw_buf[f->buf_off + f->grid_cols];
            double *rasc = rh + f->grid_rows;
            double *rdesc = rasc + f->grid_rows;
            for (uint32_t ri = 0u; ri < f->grid_rows; ++ri) {
                if (rasc[ri] > 0.0 || rdesc[ri] > 0.0) {
                    rh[ri] = fmax(rh[ri], rasc[ri] + rdesc[ri]);
                }
            }
            uint32_t rsz_off = f->buf_off + f->buf_len;
            if (f->grid_rows > 0u && !ly_ext_ensure_hfw_buf(ctx, rsz_off, rsz_off + f->grid_rows)) {
                int aerr = ly_alloc_err_code(ctx);
                ly_set_solve_error(ctx, aerr, f->uh);
                return aerr;
            }
            rh = &es->hfw_buf[f->buf_off + f->grid_cols];
            double *rsz = &es->hfw_buf[rsz_off];
            enum gb_layout_justify ac = (ce != nullptr) ? (enum gb_layout_justify)ce->align_content
                                                        : GB_LAYOUT_JUSTIFY_START;
            int r = ly_grid_resolve_tracks_f64(ctx, ge, fl, 1u, f->grid_rows, HUGE_VAL, f->gap[1],
                                               ac, rh, rh, rh, rsz, nullptr, &nat_h);
            if (r != 0) {
                ly_set_solve_error(ctx, r, f->uh);
                return r;
            }
        } else if (f->mode == 4u || f->mode == 5u || f->mode == 6u) {
            if (f->max_asc > 0.0 || f->max_desc > 0.0) {
                nat_h = fmax(nat_h, f->max_asc + f->max_desc);
            }
        }

        struct ly_css_len_ext tmp_le;
        const struct ly_css_len_ext *le = ly_css_get_or_synth_len(ctx, f->uh, f->u, &tmp_le);
        const struct ly_css_ext *ce = ly_css_get_h(ctx, f->uh);
        uint16_t fl = (ce != nullptr) ? ce->css_flags : 0u;
        double pad_y = f->pad[0] + f->pad[2];
        double mn_h = 0.0, pf_h = 0.0, mx_h = 0.0;
        int r = ly_css_resolve_axis(le, fl, 1u, f->parent_bh, pad_y, nat_h, nat_h, nat_h, false,
                                    &mn_h, &pf_h, &mx_h);
        if (r != 0) {
            ly_set_solve_error(ctx, r, f->uh);
            return r;
        }
        ret_h = ly_f64_bound(pf_h, mn_h, mx_h);
        ret_nat_h = nat_h;
        ret_base = f->got_base ? (f->pad[0] + f->first_base_y) : f->pad[0];
        ret_has_base = f->got_base;

        /* Store in collision-free per-slot memo & unwind hbuf */
        uint64_t kw = ly_f64_bits(f->assigned_w);
        uint64_t kpw = ly_f64_bits(f->parent_bw);
        uint64_t kph = ly_f64_bits(f->parent_bh);
        if (f->u < es->hfw_memo_cap) {
            es->hfw_memo[f->u] = (struct ly_hfw_f64_memo){
                .key_bits_w = kw,
                .key_bits_pbw = kpw,
                .key_bits_pbh = kph,
                .slot = f->u,
                .epoch = ep,
                .out_h = ret_h,
                .out_nat_h = ret_nat_h,
                .out_base_y = ret_base,
                .has_base = ret_has_base,
            };
        }
        hbuf_top = f->buf_off;
        sp--;

    deliver_ret:
        if (sp == 0u) {
            *out_h = ret_h;
            if (out_nat_h != nullptr) {
                *out_nat_h = ret_nat_h;
            }
            *out_base_y = ret_base;
            *out_has_base = ret_has_base;
            return 0;
        }
        struct ly_hfw_f64_frame *pf = &stk[sp - 1u];
        double oh = 0.0;
        int ohr = ly_f64_number(fmaxl(0.0L, (long double)ret_h + (long double)pf->pending_mt +
                                                (long double)pf->pending_mb),
                                &oh);
        if (ohr != 0) {
            ly_set_solve_error(ctx, ohr, pf->uh);
            return ohr;
        }
        if (!pf->got_base) {
            pf->got_base = true;
            pf->first_base_y = pf->pending_mt + ret_base;
        }
        switch (pf->mode) {
        case 0u:
            pf->acc_h = ret_h;
            break;
        case 1u:
            pf->acc_h += oh;
            pf->vis_cnt++;
            break;
        case 2u:
            if (pf->line_cnt > 0u &&
                pf->cur_main + pf->gap[0] + pf->pending_outer_m > pf->inner_w) {
                double lh = fmax(pf->line_h, pf->line_asc + pf->line_desc);
                pf->acc_h += lh + pf->gap[1];
                pf->cur_main = 0.0;
                pf->line_h = 0.0;
                pf->line_asc = 0.0;
                pf->line_desc = 0.0;
                pf->line_cnt = 0u;
            }
            pf->cur_main += (pf->line_cnt > 0u ? pf->gap[0] : 0.0) + pf->pending_outer_m;
            if (oh > pf->line_h) {
                pf->line_h = oh;
            }
            if (pf->pending_align == (uint8_t)GB_LAYOUT_ALIGN_BASELINE) {
                pf->line_asc = fmax(pf->line_asc, pf->pending_mt + ret_base);
                pf->line_desc = fmax(pf->line_desc, ret_h - ret_base + pf->pending_mb);
            }
            pf->line_cnt++;
            pf->vis_cnt++;
            break;
        case 3u: {
            uint32_t ri = pf->pending_row;
            if (ri < pf->grid_rows) {
                double *rh = &es->hfw_buf[pf->buf_off + pf->grid_cols];
                double *rasc = rh + pf->grid_rows;
                double *rdesc = rasc + pf->grid_rows;
                if (oh > rh[ri]) {
                    rh[ri] = oh;
                }
                if (pf->pending_align == (uint8_t)GB_LAYOUT_ALIGN_BASELINE) {
                    rasc[ri] = fmax(rasc[ri], pf->pending_mt + ret_base);
                    rdesc[ri] = fmax(rdesc[ri], ret_h - ret_base + pf->pending_mb);
                }
            }
            pf->vis_cnt++;
            break;
        }
        default:
            if (oh > pf->acc_h) {
                pf->acc_h = oh;
            }
            if (pf->pending_align == (uint8_t)GB_LAYOUT_ALIGN_BASELINE) {
                pf->max_asc = fmax(pf->max_asc, pf->pending_mt + ret_base);
                pf->max_desc = fmax(pf->max_desc, ret_h - ret_base + pf->pending_mb);
            }
            pf->vis_cnt++;
            break;
        }
    }
}

static inline int ly_eval_hfw_f64(struct gb_layout_ctx *ctx, uint32_t root_u, double root_w,
                                  double root_parent_bw, double root_parent_bh, double *out_h,
                                  double *out_base_y, bool *out_has_base)
{
    return ly_eval_hfw_f64_raw(ctx, root_u, root_w, root_parent_bw, root_parent_bh, out_h, nullptr,
                               out_base_y, out_has_base);
}

/* Sweep 1 exact-double CSS/Grid container envelope computation */
static bool ly_compute_op_envelope_css_f64(struct gb_layout_ctx *restrict ctx, uint32_t r,
                                           bool is_cold)
{
    const struct ly_cont_op *op = &ctx->ops[r];
    uint32_t u = op->slot, uh = ly_op_handle(op), cnt = ly_op_cnt(op);
    struct ly_hot_node *hu = &ctx->hot[u];
    struct ly_cold_node *cb = &ctx->cold[uh];
    const struct ly_css_ext *ce_u = ly_css_get_h(ctx, uh);
    struct ly_css_len_ext *le_u = ly_css_len_get_h(ctx, uh);
    const struct ly_grid_ext *ge_u = ly_grid_get_h(ctx, uh);
    uint16_t fl_u = (ce_u != nullptr) ? ce_u->css_flags : 0u;
    bool unit_ch = (ly_op_flags(op) & LY_OPF_UNIT_CH) != 0u;
    enum gb_layout_node_kind kind = ly_op_kind(op);
    enum gb_layout_axis ax = ly_op_axis(op);

    if (ctx->has_op_aux) {
        ctx->op_aux[r].content_pref_lpx = LY_NO_U16;
    }
    int32_t old_mw = ly_min_w_s(ctx, u), old_pw = ly_pref_w_s(ctx, u);
    int32_t old_mh = ly_min_h_s(ctx, u), old_ph = ly_pref_h_s(ctx, u);
    int32_t old_asc = ly_ascent_sp_s(ctx, u);

    if ((hu->flags & LY_FL_SPEC_VIS) == 0u) {
        if (le_u != nullptr) {
            le_u->intr_min_w = le_u->intr_pref_w = le_u->intr_max_w = 0.0;
            le_u->intr_min_h = le_u->intr_pref_h = le_u->intr_max_h = 0.0;
            le_u->has_intr_base = false;
        }
        bool chg = (old_mw | old_pw | old_mh | old_ph) != 0;
        if (chg) {
            ly_set_hot_env(ctx, uh, u, 0, 0, 0, 0);
            ly_invalidate_rank_knot(ctx, r);
        }
        return chg;
    }

    struct ly_css_len_ext tmp_u;
    const struct ly_css_len_ext *le_ro =
        (le_u != nullptr) ? le_u : ly_css_get_or_synth_len(ctx, uh, u, &tmp_u);
    double pad[4], mar[4], gap[2];
    int er = ly_css_resolve_spacing(le_ro, HUGE_VAL, HUGE_VAL, pad, mar, gap);
    if (er != 0) {
        ly_set_solve_error(ctx, er, uh);
        return false;
    }
    double pad_x = 0.0, pad_y = 0.0;
    er = ly_f64_number((long double)pad[3] + (long double)pad[1], &pad_x);
    if (er == 0) {
        er = ly_f64_number((long double)pad[0] + (long double)pad[2], &pad_y);
    }
    if (er != 0) {
        ly_set_solve_error(ctx, er, uh);
        return false;
    }

    double c_min_w = 0.0, c_pref_w = 0.0, c_max_w = 0.0;
    double c_min_h = 0.0, c_pref_h = 0.0, c_max_h = 0.0;
    double out_base_x = pad[3], out_base_y = pad[0];
    bool has_base = false;

    if (kind == GB_LAYOUT_KIND_VIEW_THAT_FITS) {
        uint32_t vi = cb->var_idx;
        if (vi == LY_NO_U32) {
            vi = ly_alloc_var(ctx);
            cb->var_idx = vi;
        }
        uint8_t vc = 0u, vmask = 0u;
        bool h_diff = false;
        double first_h = -1.0;
        for (uint32_t i = 0u; i < cnt && vc < GB_LAYOUT_MAX_VARIANTS; ++i) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                continue;
            }
            uint32_t ch = ly_slot_h(ctx, c);
            struct ly_css_len_ext ctmp;
            const struct ly_css_len_ext *cle = ly_css_get_or_synth_len(ctx, ch, c, &ctmp);
            double cpad[4], cmar[4], cgap[2];
            if (ly_css_resolve_spacing(cle, HUGE_VAL, HUGE_VAL, cpad, cmar, cgap) != 0) {
                continue;
            }
            double mnw = 0.0, pfw = 0.0, mxw = 0.0, cmw = 0.0;
            double mnh = 0.0, pfh = 0.0, mxh = 0.0, cmh = 0.0;
            (void)ly_css_child_contrib(ctx, ch, c, 0u, 0u, HUGE_VAL, HUGE_VAL, cpad, &mnw, &pfw,
                                       &mxw, &cmw);
            (void)ly_css_child_contrib(ctx, ch, c, 1u, 0u, HUGE_VAL, HUGE_VAL, cpad, &mnh, &pfh,
                                       &mxh, &cmh);
            double cw = ly_f64_bound(pfw, mnw, mxw), ch_v = ly_f64_bound(pfh, mnh, mxh);
            if (vi != LY_NO_U32) {
                ctx->var_pool[vi].main_sp[vc] = ly_f64_to_sp120(cw + pad_x);
                ctx->var_pool[vi].cross_sp[vc] = ly_f64_to_sp120(ch_v + pad_y);
                vmask |= (uint8_t)(1u << vc);
            }
            if (vc == 0u) {
                c_pref_w = cw;
                c_max_w = cmw;
                c_pref_h = ch_v;
                c_max_h = cmh;
                first_h = ch_v;
            } else if (ch_v != first_h) {
                h_diff = true;
            }
            c_min_w = mnw;
            c_min_h = mnh;
            vc++;
        }
        if (vi != LY_NO_U32) {
            ctx->var_pool[vi].variant_count = vc;
            ctx->var_pool[vi].vis_mask = vmask;
            if (vc >= 2u) {
                hu->flags |= LY_FL_HAS_VAR;
            }
        }
        if (h_diff) {
            hu->flags |= LY_FL_HAS_HFW;
        }
    } else if (cnt > 0u && ax == GB_LAYOUT_AXIS_GRID) {
        uint32_t gcols =
            (ge_u != nullptr)
                ? (ge_u->col_count ? (uint32_t)ge_u->col_count
                                   : (ge_u->grid_cols ? (uint32_t)ge_u->grid_cols : 1u))
                : (op->grid_cols ? (uint32_t)op->grid_cols : 1u);
        uint32_t vis_n = 0u;
        for (uint32_t i = 0u; i < cnt; ++i) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) != 0u) {
                vis_n++;
            }
        }
        uint32_t exp_r = (ge_u != nullptr) ? (ge_u->row_count ? (uint32_t)ge_u->row_count
                                                              : (uint32_t)ge_u->grid_rows)
                                           : 0u;
        uint32_t need_r = (vis_n > 0u) ? ((vis_n - 1u) / gcols + 1u) : 0u;
        uint32_t grows = (exp_r > need_r) ? exp_r : need_r;
        double *td = ly_ext_ensure_tmp_d(ctx, (gcols + grows) * 3u);
        if (td == nullptr) {
            ly_set_solve_error(ctx, ly_alloc_err_code(ctx), uh);
            return false;
        }
        for (uint32_t k = 0u; k < (gcols + grows) * 3u; ++k) {
            td[k] = 0.0;
        }
        double *cmin = td, *cpref = td + gcols, *cmax = td + 2u * gcols;
        double *rmin = td + 3u * gcols, *rpref = rmin + grows, *rmax = rpref + grows;
        uint32_t vi = 0u;
        for (uint32_t i = 0u; i < cnt; ++i) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                continue;
            }
            uint32_t ci = vi % gcols, ri = vi / gcols;
            vi++;
            uint32_t ch = ly_slot_h(ctx, c);
            struct ly_css_len_ext ctmp;
            const struct ly_css_len_ext *cle = ly_css_get_or_synth_len(ctx, ch, c, &ctmp);
            double cpad[4], cmar[4], cgap[2];
            er = ly_css_resolve_spacing(cle, HUGE_VAL, HUGE_VAL, cpad, cmar, cgap);
            if (er != 0) {
                ly_set_solve_error(ctx, er, ch);
                return false;
            }
            for (unsigned axis = 0u; axis < 2u; ++axis) {
                double mn = 0.0, pf = 0.0, mx = 0.0, cmx = 0.0;
                er = ly_css_child_contrib(ctx, ch, c, axis, 0u, HUGE_VAL, HUGE_VAL, cpad, &mn, &pf,
                                          &mx, &cmx);
                if (er != 0) {
                    ly_set_solve_error(ctx, er, ch);
                    return false;
                }
                unsigned b_i = axis ? 0u : 3u, a_i = axis ? 2u : 1u;
                long double mm = (long double)cmar[b_i] + (long double)cmar[a_i];
                double vmin = 0.0, vpref = 0.0, vmax = 0.0;
                er = ly_f64_number(fmaxl(0.0L, (long double)mn + mm), &vmin);
                if (er == 0) {
                    er = ly_f64_number(fmaxl(0.0L, (long double)ly_f64_bound(pf, mn, mx) + mm),
                                       &vpref);
                }
                if (er == 0) {
                    er = ly_f64_number(fmaxl(0.0L, (long double)cmx + mm), &vmax);
                }
                if (er != 0) {
                    ly_set_solve_error(ctx, er, ch);
                    return false;
                }
                if (axis == 0u) {
                    cmin[ci] = fmax(cmin[ci], vmin);
                    cpref[ci] = fmax(cpref[ci], vpref);
                    cmax[ci] = fmax(cmax[ci], vmax);
                } else if (ri < grows) {
                    rmin[ri] = fmax(rmin[ri], vmin);
                    rpref[ri] = fmax(rpref[ri], vpref);
                    rmax[ri] = fmax(rmax[ri], vmax);
                }
            }
            if (!has_base && cle->has_intr_base) {
                has_base = true;
                out_base_x = pad[3] + cmar[3] + cpad[3] + cle->intr_base_x;
                out_base_y = pad[0] + cmar[0] + cpad[0] + cle->intr_base_y;
            }
        }
        er = ly_grid_intrinsic_axis_f64(ge_u, fl_u, 0u, gcols, HUGE_VAL, gap[0], cmin, cpref, cmax,
                                        &c_min_w, &c_pref_w, &c_max_w);
        if (er == 0) {
            er = ly_grid_intrinsic_axis_f64(ge_u, fl_u, 1u, grows, HUGE_VAL, gap[1], rmin, rpref,
                                            rmax, &c_min_h, &c_pref_h, &c_max_h);
        }
        if (er != 0) {
            ly_set_solve_error(ctx, er, uh);
            return false;
        }
    } else if (cnt > 0u) {
        bool is_overlay = (ax == GB_LAYOUT_AXIS_OVERLAY);
        bool scroll_h = (ax == GB_LAYOUT_AXIS_SCROLL) && ly_scroll_is_horiz(ce_u);
        bool is_col = (ax == GB_LAYOUT_AXIS_COL) || (ax == GB_LAYOUT_AXIS_SCROLL && !scroll_h);
        unsigned main_ax = is_col ? 1u : 0u;
        bool is_wrap = (fl_u & GB_LAYOUT_CSS_WRAP) != 0u || (ax == GB_LAYOUT_AXIS_FLOW);
        enum gb_layout_align align_c = ly_op_align(op);
        long double agg[2][3] = {{0.0L, 0.0L, 0.0L}, {0.0L, 0.0L, 0.0L}};
        double max_asc = 0.0, max_desc = 0.0;
        uint32_t vis_n = 0u;
        for (uint32_t i = 0u; i < cnt; ++i) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                continue;
            }
            vis_n++;
            uint32_t ch = ly_slot_h(ctx, c);
            struct ly_css_len_ext ctmp;
            const struct ly_css_len_ext *cle = ly_css_get_or_synth_len(ctx, ch, c, &ctmp);
            double cpad[4], cmar[4], cgap[2];
            er = ly_css_resolve_spacing(cle, HUGE_VAL, HUGE_VAL, cpad, cmar, cgap);
            if (er != 0) {
                ly_set_solve_error(ctx, er, ch);
                return false;
            }
            double ch_pf_y = 0.0;
            for (unsigned axis = 0u; axis < 2u; ++axis) {
                double mn = 0.0, pf = 0.0, mx = 0.0, cmx = 0.0;
                er = ly_css_child_contrib(ctx, ch, c, axis, main_ax, HUGE_VAL, HUGE_VAL, cpad, &mn,
                                          &pf, &mx, &cmx);
                if (er != 0) {
                    ly_set_solve_error(ctx, er, ch);
                    return false;
                }
                double bpf = ly_f64_bound(pf, mn, mx);
                if (axis == 1u) {
                    ch_pf_y = bpf;
                }
                unsigned b_i = axis ? 0u : 3u, a_i = axis ? 2u : 1u;
                long double mm = (long double)cmar[b_i] + (long double)cmar[a_i];
                long double vals[3] = {(long double)mn + mm, (long double)bpf + mm,
                                       (long double)cmx + mm};
                for (unsigned p = 0u; p < 3u; ++p) {
                    if (!is_overlay && axis == main_ax && !(p == 0u && is_wrap)) {
                        agg[axis][p] += vals[p];
                    } else {
                        agg[axis][p] = fmaxl(agg[axis][p], vals[p]);
                    }
                }
            }
            enum gb_layout_align eff_a = ly_child_align_s(ctx, c, align_c);
            double cbase_y = cpad[0] + (cle->has_intr_base ? cle->intr_base_y : 0.0);
            if (!has_base && cle->has_intr_base) {
                has_base = true;
                out_base_x = pad[3] + cmar[3] + cpad[3] + cle->intr_base_x;
                out_base_y = pad[0] + cmar[0] + cbase_y;
            }
            if ((is_overlay || !is_col) && eff_a == GB_LAYOUT_ALIGN_BASELINE &&
                cle->has_intr_base) {
                max_asc = fmax(max_asc, cmar[0] + cbase_y);
                max_desc = fmax(max_desc, ch_pf_y - cbase_y + cmar[2]);
            }
        }
        if (!is_overlay && vis_n > 1u) {
            long double gtot = (long double)(vis_n - 1u) * (long double)gap[main_ax];
            if (!is_wrap) {
                agg[main_ax][0] += gtot;
            }
            agg[main_ax][1] += gtot;
            agg[main_ax][2] += gtot;
        }
        if (max_asc > 0.0 || max_desc > 0.0) {
            long double bh = (long double)max_asc + (long double)max_desc;
            agg[1][1] = fmaxl(agg[1][1], bh);
            agg[1][2] = fmaxl(agg[1][2], bh);
            out_base_y = pad[0] + max_asc;
            has_base = true;
        }
        er = ly_f64_number(fmaxl(0.0L, agg[0][0]), &c_min_w);
        if (er == 0) {
            er = ly_f64_number(fmaxl(0.0L, agg[0][1]), &c_pref_w);
        }
        if (er == 0) {
            er = ly_f64_number(fmaxl((long double)c_min_w, agg[0][2]), &c_max_w);
        }
        if (er == 0) {
            er = ly_f64_number(fmaxl(0.0L, agg[1][0]), &c_min_h);
        }
        if (er == 0) {
            er = ly_f64_number(fmaxl(0.0L, agg[1][1]), &c_pref_h);
        }
        if (er == 0) {
            er = ly_f64_number(fmaxl((long double)c_min_h, agg[1][2]), &c_max_h);
        }
        if (er != 0) {
            ly_set_solve_error(ctx, er, uh);
            return false;
        }
        /* Wrapping COLUMN with explicit own PX height computes wrapped natural width */
        if (is_col && is_wrap && le_ro->unit[GB_LAYOUT_SLOT_HEIGHT] == GB_LAYOUT_LEN_PX) {
            double mn_h = 0.0, pf_h = 0.0, mx_h = 0.0;
            if (ly_css_resolve_axis(le_ro, fl_u, 1u, HUGE_VAL, pad_y, c_min_h, c_pref_h, c_max_h,
                                    false, &mn_h, &pf_h, &mx_h) == 0) {
                double def_ih = fmax(0.0, ly_f64_bound(pf_h, mn_h, mx_h) - pad_y);
                double wrap_w = 0.0;
                if (ly_eval_wrap_col_w_f64(ctx, op, u, def_ih, HUGE_VAL, def_ih, gap[0], gap[1],
                                           &wrap_w) == 0) {
                    c_pref_w = wrap_w;
                    c_max_w = fmax(c_max_w, wrap_w);
                }
            }
        }
    }

    if (le_u != nullptr) {
        le_u->intr_min_w = c_min_w;
        le_u->intr_pref_w = c_pref_w;
        le_u->intr_max_w = fmax(c_min_w, c_max_w);
        le_u->intr_min_h = c_min_h;
        le_u->intr_pref_h = c_pref_h;
        le_u->intr_max_h = fmax(c_min_h, c_max_h);
        le_u->intr_base_x = fmax(0.0, out_base_x - pad[3]);
        le_u->intr_base_y = fmax(0.0, out_base_y - pad[0]);
        le_u->has_intr_base = has_base;
    }

    double mn_w = 0.0, pf_w = 0.0, mx_w = 0.0;
    double mn_h = 0.0, pf_h = 0.0, mx_h = 0.0;
    er = ly_css_resolve_axis(le_ro, fl_u, 0u, HUGE_VAL, pad_x, c_min_w, c_pref_w,
                             fmax(c_min_w, c_max_w), false, &mn_w, &pf_w, &mx_w);
    if (er == 0) {
        er = ly_css_resolve_axis(le_ro, fl_u, 1u, HUGE_VAL, pad_y, c_min_h, c_pref_h,
                                 fmax(c_min_h, c_max_h), false, &mn_h, &pf_h, &mx_h);
    }
    if (er != 0) {
        ly_set_solve_error(ctx, er, uh);
        return false;
    }

    double clamped_pw = ly_f64_bound(pf_w, mn_w, mx_w);
    double clamped_ph = ly_f64_bound(pf_h, mn_h, mx_h);
    int32_t new_min_w = ly_f64_to_sp120(mn_w);
    int32_t new_max_w = isfinite(mx_w) ? ly_f64_to_sp120(mx_w) : LY_INF_SP;
    int32_t raw_pw_sp = ly_f64_to_sp120(clamped_pw);

    uint32_t vi = cb->var_idx;
    if ((hu->flags & LY_FL_HAS_VAR) != 0u && vi != LY_NO_U32 &&
        ctx->var_pool[vi].variant_count > 0u) {
        int32_t sv = ctx->var_pool[vi].main_sp[ctx->var_pool[vi].variant_count - 1u];
        new_min_w = ly_clamp_i32(ly_min_i32(new_min_w, sv), 0, new_max_w);
        if (kind != GB_LAYOUT_KIND_VIEW_THAT_FITS && ctx->var_pool[vi].main_sp[0] > 0 &&
            le_ro->unit[GB_LAYOUT_SLOT_WIDTH] == GB_LAYOUT_LEN_AUTO) {
            raw_pw_sp = ctx->var_pool[vi].main_sp[0];
        }
    }
    int32_t new_pref_w = ly_apply_firewall(ctx, uh, u, raw_pw_sp, new_min_w, new_max_w, is_cold);
    if (le_u != nullptr) {
        enum gb_layout_firewall fw = (enum gb_layout_firewall)(hu->meta & LY_META_FW_MASK);
        if (is_cold || !le_u->has_fw_f64 || fw == GB_LAYOUT_FW_NONE ||
            fw == GB_LAYOUT_FW_ISOLATED) {
            le_u->fw_stable_w_f64 = clamped_pw;
            le_u->has_fw_f64 = true;
        } else if (fw == GB_LAYOUT_FW_TABULAR) {
            if (clamped_pw > le_u->fw_stable_w_f64) {
                le_u->fw_stable_w_f64 = clamped_pw;
            }
        } else if (fw == GB_LAYOUT_FW_HYSTERESIS) {
            double db = (double)ly_hyst_sp_h(ctx, uh) / 120.0;
            if (db <= 0.0) {
                db = 8.0;
            }
            if (clamped_pw > le_u->fw_stable_w_f64 || clamped_pw < le_u->fw_stable_w_f64 - db) {
                le_u->fw_stable_w_f64 = clamped_pw;
            }
        }
        le_u->fw_stable_w_f64 = ly_f64_bound(le_u->fw_stable_w_f64, mn_w, mx_w);
    }

    int32_t new_min_h = ly_f64_to_sp120(mn_h);
    int32_t new_pref_h = ly_f64_to_sp120(clamped_ph);
    int32_t out_asc = has_base ? ly_f64_to_sp120(out_base_y) : INT32_MIN;

    bool changed = (new_min_w != old_mw) || (new_pref_w != old_pw) || (new_min_h != old_mh) ||
                   (new_pref_h != old_ph) || (out_asc != old_asc);
    if (changed) {
        ly_set_hot_env(ctx, uh, u, new_min_w, new_pref_w, new_min_h, new_pref_h);
        if (out_asc != old_asc) {
            ly_set_ascent_sp(ctx, uh, u, out_asc);
        }
        ly_invalidate_rank_knot(ctx, r);
    }
    return changed;
}

/* ========================================================================== *
 * Sweep 1 (Bottom-Up): Zero-Cold Pure-`lpx` `struct ly_op_aux` Envelope Eval     *
 * ========================================================================== */

static bool ly_compute_op_envelope(struct gb_layout_ctx *restrict ctx, uint32_t r, bool is_cold)
{
    const struct ly_cont_op *op = &ctx->ops[r];
    uint32_t u = op->slot, cnt = ly_op_cnt(op);
    struct ly_hot_node *hu = &ctx->hot[u];
    uint8_t opf = ly_op_flags(op);
    bool unit_ch = (opf & LY_OPF_UNIT_CH) != 0u;
    enum gb_layout_axis ax = ly_op_axis(op);

    /* ZERO-COLD PURE-LPX PATH: touches ONLY hot + op + op_aux[r] (0 cold cache lines!) */
    if (__builtin_expect(ctx->has_op_aux && (ctx->op_aux[r].eflags & LY_EFL_FAST_OK) != 0u &&
                             (hu->flags & LY_FL_SPEC_VIS) != 0u &&
                             (hu->meta & LY_META_HAS_WIDE) == 0u,
                         1)) {
        struct ly_op_aux *aux = &ctx->op_aux[r];
        const uint16_t *fch16 = (const uint16_t *)ctx->flat_children + op->ch_off;
        int64_t smw = 0, spw = 0, smh = 0, sph = 0;
        uint32_t vis_cnt = 0u;
        bool ch_wide = false;

        if (ax == GB_LAYOUT_AXIS_ROW && unit_ch) {
            int32_t xmh = 0, xph = 0;
            const struct ly_hot_node *hc = &ctx->hot[u + 1u];
            GB_LAYOUT_NOVECTOR
            for (uint32_t i = 0u; i < cnt; ++i, ++hc) {
                if ((hc->flags & LY_FL_SPEC_VIS) == 0u) {
                    continue;
                }
                if (__builtin_expect((hc->meta & LY_META_HAS_WIDE) != 0u, 0)) {
                    ch_wide = true;
                    break;
                }
                vis_cnt++;
                smw += hc->min_w;
                spw += hc->pref_w;
                if ((int32_t)hc->min_h > xmh) {
                    xmh = (int32_t)hc->min_h;
                }
                if ((int32_t)hc->pref_h > xph) {
                    xph = (int32_t)hc->pref_h;
                }
            }
            smh = xmh;
            sph = xph;
        } else if (ax == GB_LAYOUT_AXIS_ROW) {
            int32_t xmh = 0, xph = 0;
            GB_LAYOUT_NOVECTOR
            for (uint32_t i = 0u; i < cnt; ++i) {
                const struct ly_hot_node *hc = &ctx->hot[fch16[i]];
                if ((hc->flags & LY_FL_SPEC_VIS) == 0u) {
                    continue;
                }
                if (__builtin_expect((hc->meta & LY_META_HAS_WIDE) != 0u, 0)) {
                    ch_wide = true;
                    break;
                }
                vis_cnt++;
                smw += hc->min_w;
                spw += hc->pref_w;
                if ((int32_t)hc->min_h > xmh) {
                    xmh = (int32_t)hc->min_h;
                }
                if ((int32_t)hc->pref_h > xph) {
                    xph = (int32_t)hc->pref_h;
                }
            }
            smh = xmh;
            sph = xph;
        } else if (ax == GB_LAYOUT_AXIS_COL) {
            int32_t xmw = 0, xpw = 0;
            GB_LAYOUT_NOVECTOR
            for (uint32_t i = 0u; i < cnt; ++i) {
                const struct ly_hot_node *hc =
                    &ctx->hot[unit_ch ? (u + 1u + i) : (uint32_t)fch16[i]];
                if ((hc->flags & LY_FL_SPEC_VIS) == 0u) {
                    continue;
                }
                if (__builtin_expect((hc->meta & LY_META_HAS_WIDE) != 0u, 0)) {
                    ch_wide = true;
                    break;
                }
                vis_cnt++;
                if ((int32_t)hc->min_w > xmw) {
                    xmw = (int32_t)hc->min_w;
                }
                if ((int32_t)hc->pref_w > xpw) {
                    xpw = (int32_t)hc->pref_w;
                }
                smh += hc->min_h;
                sph += hc->pref_h;
            }
            smw = xmw;
            spw = xpw;
        } else if (ax == GB_LAYOUT_AXIS_OVERLAY) {
            int32_t xmw = 0, xpw = 0, xmh = 0, xph = 0;
            GB_LAYOUT_NOVECTOR
            for (uint32_t i = 0u; i < cnt; ++i) {
                const struct ly_hot_node *hc =
                    &ctx->hot[unit_ch ? (u + 1u + i) : (uint32_t)fch16[i]];
                if ((hc->flags & LY_FL_SPEC_VIS) == 0u) {
                    continue;
                }
                if (__builtin_expect((hc->meta & LY_META_HAS_WIDE) != 0u, 0)) {
                    ch_wide = true;
                    break;
                }
                vis_cnt++;
                if ((int32_t)hc->min_w > xmw) {
                    xmw = (int32_t)hc->min_w;
                }
                if ((int32_t)hc->pref_w > xpw) {
                    xpw = (int32_t)hc->pref_w;
                }
                if ((int32_t)hc->min_h > xmh) {
                    xmh = (int32_t)hc->min_h;
                }
                if ((int32_t)hc->pref_h > xph) {
                    xph = (int32_t)hc->pref_h;
                }
            }
            smw = xmw;
            spw = xpw;
            smh = xmh;
            sph = xph;
        } else {
            uint32_t cols = (op->grid_cols > 0u) ? (uint32_t)op->grid_cols : 1u;
            int32_t xcmw = 0, xcpw = 0, rmh = 0, rph = 0;
            uint32_t col_i = 0u, rows = 0u;
            GB_LAYOUT_NOVECTOR
            for (uint32_t i = 0u; i < cnt; ++i) {
                const struct ly_hot_node *hc =
                    &ctx->hot[unit_ch ? (u + 1u + i) : (uint32_t)fch16[i]];
                if ((hc->flags & LY_FL_SPEC_VIS) == 0u) {
                    continue;
                }
                if (__builtin_expect((hc->meta & LY_META_HAS_WIDE) != 0u, 0)) {
                    ch_wide = true;
                    break;
                }
                vis_cnt++;
                if ((int32_t)hc->min_w > xcmw) {
                    xcmw = (int32_t)hc->min_w;
                }
                if ((int32_t)hc->pref_w > xcpw) {
                    xcpw = (int32_t)hc->pref_w;
                }
                if ((int32_t)hc->min_h > rmh) {
                    rmh = (int32_t)hc->min_h;
                }
                if ((int32_t)hc->pref_h > rph) {
                    rph = (int32_t)hc->pref_h;
                }
                if (++col_i == cols) {
                    smh += rmh;
                    sph += rph;
                    rmh = 0;
                    rph = 0;
                    col_i = 0u;
                    rows++;
                }
            }
            if (col_i > 0u) {
                smh += rmh;
                sph += rph;
                rows++;
            }
            int64_t cgaps = (int64_t)(cols - 1u) * (int64_t)op->gap;
            int64_t rgaps = (rows > 1u) ? (int64_t)(rows - 1u) * (int64_t)op->gap : 0;
            smw = (int64_t)cols * (int64_t)xcmw + cgaps;
            spw = (int64_t)cols * (int64_t)xcpw + cgaps;
            smh += rgaps;
            sph += rgaps;
        }

        if (__builtin_expect(!ch_wide, 1)) {
            int64_t gaps = (vis_cnt > 1u) ? (int64_t)(vis_cnt - 1u) * (int64_t)op->gap : 0;
            int64_t c_mw = (ax == GB_LAYOUT_AXIS_ROW) ? (smw + gaps) : smw;
            int64_t c_pw = (ax == GB_LAYOUT_AXIS_ROW) ? (spw + gaps) : spw;
            int64_t c_mh = (ax == GB_LAYOUT_AXIS_COL) ? (smh + gaps) : smh;
            int64_t c_ph = (ax == GB_LAYOUT_AXIS_COL) ? (sph + gaps) : sph;
            int64_t cp_m = (ax == GB_LAYOUT_AXIS_ROW) ? c_pw : c_ph;
            aux->content_pref_lpx =
                ((ax == GB_LAYOUT_AXIS_ROW || ax == GB_LAYOUT_AXIS_COL) && cp_m <= LY_LPX16_MAX)
                    ? (uint16_t)cp_m
                    : LY_NO_U16;

            int32_t px_lpx = (int32_t)op->pad_l + (int32_t)op->pad_r;
            int32_t py_lpx = (int32_t)op->pad_t + (int32_t)op->pad_b;
            uint8_t efl = aux->eflags;
            int32_t s_mw = (int32_t)aux->s_min_w_u8;
            int32_t s_xw =
                (hu->max_w == LY_LPX16_INF) ? GB_LAYOUT_UNBOUNDED_LPX : (int32_t)hu->max_w;

            int64_t tot_mw = c_mw + px_lpx;
            if (tot_mw > GB_LAYOUT_UNBOUNDED_LPX) {
                tot_mw = GB_LAYOUT_UNBOUNDED_LPX;
            }
            int32_t nmw = ((efl & LY_EFL_VAR_MIN_ZERO) != 0u)
                              ? 0
                              : (((efl & LY_EFL_EXPLICIT_W) != 0u)
                                     ? ly_clamp_i32(s_mw, 0, s_xw)
                                     : ly_clamp_i32(ly_max_i32(s_mw, (int32_t)tot_mw), 0, s_xw));

            int64_t raw_pw64 = c_pw + px_lpx;
            if (raw_pw64 > GB_LAYOUT_UNBOUNDED_LPX) {
                raw_pw64 = GB_LAYOUT_UNBOUNDED_LPX;
            }
            int32_t raw_pw = ((efl & (LY_EFL_EXPLICIT_W | LY_EFL_HAS_VAR)) != 0u)
                                 ? (int32_t)aux->s_pref_w_lpx
                                 : (int32_t)raw_pw64;

            int32_t clamped_pw = ly_clamp_i32(raw_pw, nmw, s_xw);
            enum gb_layout_firewall fw = (enum gb_layout_firewall)(efl & LY_EFL_FW_MASK);
            int32_t st = (int32_t)aux->fw_stable_lpx;
            int32_t npw;
            if (is_cold || fw == GB_LAYOUT_FW_NONE || fw == GB_LAYOUT_FW_ISOLATED) {
                npw = clamped_pw;
                st = npw;
            } else {
                if (fw == GB_LAYOUT_FW_TABULAR) {
                    if (clamped_pw > st) {
                        st = clamped_pw;
                    }
                } else if (fw == GB_LAYOUT_FW_HYSTERESIS) {
                    uint8_t hu8 = ctx->cold[ly_op_handle(op)].hyst_u8;
                    int32_t db = (hu8 > 0u) ? (int32_t)hu8 : 8;
                    if (clamped_pw > st || clamped_pw < st - db) {
                        st = clamped_pw;
                    }
                }
                npw = ly_clamp_i32(st, nmw, s_xw);
            }
            if (st <= (int32_t)LY_LPX16_MAX && aux->fw_stable_lpx != (uint16_t)st) {
                aux->fw_stable_lpx = (uint16_t)st;
                if (fw == GB_LAYOUT_FW_FIXED || fw == GB_LAYOUT_FW_TABULAR ||
                    fw == GB_LAYOUT_FW_HYSTERESIS) {
                    ctx->cold[ly_op_handle(op)].fw_stable_w = (uint16_t)st;
                }
            }

            int32_t s_mh = (int32_t)ly_op_smin_h8(op);
            int32_t s_ph = (ax == GB_LAYOUT_AXIS_GRID) ? 0 : (int32_t)op->grid_cols;
            int32_t s_xh =
                (hu->max_h == LY_LPX16_INF) ? GB_LAYOUT_UNBOUNDED_LPX : (int32_t)hu->max_h;
            int64_t tot_mh = c_mh + py_lpx, tot_ph = c_ph + py_lpx;
            if (tot_mh > GB_LAYOUT_UNBOUNDED_LPX) {
                tot_mh = GB_LAYOUT_UNBOUNDED_LPX;
            }
            if (tot_ph > GB_LAYOUT_UNBOUNDED_LPX) {
                tot_ph = GB_LAYOUT_UNBOUNDED_LPX;
            }
            int32_t nmh = ly_clamp_i32(ly_max_i32(s_mh, (int32_t)tot_mh), 0, s_xh);
            int32_t nph = ly_clamp_i32(ly_max_i32(s_ph, (int32_t)tot_ph), nmh, s_xh);

            if (__builtin_expect(((uint32_t)nmw | (uint32_t)npw | (uint32_t)nmh | (uint32_t)nph) <=
                                     LY_LPX16_MAX,
                                 1)) {
                bool chg = (hu->min_w != (uint16_t)nmw) || (hu->pref_w != (uint16_t)npw) ||
                           (hu->min_h != (uint16_t)nmh) || (hu->pref_h != (uint16_t)nph);
                if (chg) {
                    hu->min_w = (uint16_t)nmw;
                    hu->pref_w = (uint16_t)npw;
                    hu->min_h = (uint16_t)nmh;
                    hu->pref_h = (uint16_t)nph;
                    ly_invalidate_rank_knot(ctx, r);
                }
                return chg;
            }
            aux->eflags = (uint8_t)(efl & ~LY_EFL_FAST_OK);
        }
    }

    /* Full General Container Envelope Path (VTF, FLOW, SCROLL, CSS, Baselines, Wide/70K) */
    uint32_t uh = ly_op_handle(op);
    struct ly_cold_node *cb = &ctx->cold[uh];
    enum gb_layout_node_kind kind = ly_op_kind(op);
    if (__builtin_expect(ly_op_needs_css_f64(ctx, op, uh, u, cnt, unit_ch), 0)) {
        return ly_compute_op_envelope_css_f64(ctx, r, is_cold);
    }
    const struct ly_css_ext *ce_u = ly_css_get_h(ctx, uh);
    if (ctx->has_op_aux) {
        ctx->op_aux[r].content_pref_lpx = LY_NO_U16;
    }
    int32_t old_mw = ly_min_w_s(ctx, u), old_pw = ly_pref_w_s(ctx, u);
    int32_t old_mh = ly_min_h_s(ctx, u), old_ph = ly_pref_h_s(ctx, u);

    if ((hu->flags & LY_FL_SPEC_VIS) == 0u) {
        bool chg = (old_mw | old_pw | old_mh | old_ph) != 0;
        if (chg) {
            ly_set_hot_env(ctx, uh, u, 0, 0, 0, 0);
            ly_invalidate_rank_knot(ctx, r);
        }
        return chg;
    }

    int32_t pl, pr, pt, pb, gap, col_gap, row_gap;
    ly_op_spacings(ctx, op, &pl, &pr, &pt, &pb, &gap);
    ly_op_gaps(ctx, op, gap, &col_gap, &row_gap);
    int32_t pad_x = pl + pr, pad_y = pt + pb;
    int32_t c_min_w = 0, c_pref_w = 0, c_min_h = 0, c_pref_h = 0;

    int8_t base_i8 =
        (cb->wide_idx != LY_NO_U32 && ctx->wide_pool[cb->wide_idx].ascent_sp != INT32_MIN &&
         ctx->slot_fast[u].ascent_i8 == LY_ASC_WIDE)
            ? LY_ASC_WIDE
            : ctx->slot_fast[u].ascent_i8;
    int32_t spec_asc =
        (cb->wide_idx != LY_NO_U32 && base_i8 == LY_ASC_WIDE)
            ? ctx->wide_pool[cb->wide_idx].ascent_sp
            : ((base_i8 < 0) ? INT32_MIN : ((int32_t)base_i8 * GB_LAYOUT_SP_PER_LPX));
    if ((opf & LY_OPF_BASELINE) != 0u) {
        spec_asc = INT32_MIN;
    }
    int32_t out_asc = spec_asc;

    if (kind == GB_LAYOUT_KIND_VIEW_THAT_FITS) {
        uint32_t vi = cb->var_idx;
        if (vi == LY_NO_U32) {
            vi = ly_alloc_var(ctx);
            cb->var_idx = vi;
        }
        uint8_t vc = 0u, vmask = 0u;
        bool h_diff = false;
        int32_t first_h = -1;
        for (uint32_t i = 0u; i < cnt && vc < GB_LAYOUT_MAX_VARIANTS; ++i) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                continue;
            }
            int32_t cpw = ly_pref_w_s(ctx, c), cph = ly_pref_h_s(ctx, c);
            if (vi != LY_NO_U32) {
                ctx->var_pool[vi].main_sp[vc] = ly_sat_add_sp(cpw, pad_x);
                ctx->var_pool[vi].cross_sp[vc] = ly_sat_add_sp(cph, pad_y);
                vmask |= (uint8_t)(1u << vc);
            }
            if (vc == 0u) {
                c_pref_w = cpw;
                c_pref_h = cph;
                first_h = cph;
            } else if (cph != first_h) {
                h_diff = true;
            }
            c_min_w = ly_min_w_s(ctx, c);
            c_min_h = ly_min_h_s(ctx, c);
            vc++;
        }
        if (vi != LY_NO_U32) {
            ctx->var_pool[vi].variant_count = vc;
            ctx->var_pool[vi].vis_mask = vmask;
            if (vc >= 2u) {
                hu->flags |= LY_FL_HAS_VAR;
            }
        }
        if (h_diff) {
            hu->flags |= LY_FL_HAS_HFW;
        }
    } else if (cnt > 0u) {
        bool scroll_horiz = (ax == GB_LAYOUT_AXIS_SCROLL) && ly_scroll_is_horiz(ce_u);
        bool wrap_row = (ax == GB_LAYOUT_AXIS_ROW && ce_u != nullptr &&
                         (ce_u->css_flags & GB_LAYOUT_CSS_WRAP) != 0u);
        bool wrap_col = (ax == GB_LAYOUT_AXIS_COL && ce_u != nullptr &&
                         (ce_u->css_flags & GB_LAYOUT_CSS_WRAP) != 0u);
        if (ax == GB_LAYOUT_AXIS_ROW || ax == GB_LAYOUT_AXIS_FLOW || scroll_horiz) {
            int64_t smw = 0, spw = 0;
            int32_t max_mw_flow = 0, xmh = 0, xph = 0, xasc = 0, xdesc = 0;
            bool any_base = false, want_base = (opf & LY_OPF_BASELINE) != 0u;
            uint32_t vis_cnt = 0u;
            for (uint32_t i = 0u; i < cnt; ++i) {
                uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
                if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                    continue;
                }
                vis_cnt++;
                int32_t ml, mr, mt, mb;
                ly_child_margins_s(ctx, c, &ml, &mr, &mt, &mb);
                int32_t cmw = ly_min_w_s(ctx, c), cpw = ly_pref_w_s(ctx, c);
                int32_t cmh = ly_min_h_s(ctx, c), cph = ly_pref_h_s(ctx, c);
                int32_t omw = ly_max_i32(0, cmw + ml + mr);
                int32_t omh = ly_max_i32(0, cmh + mt + mb);
                int32_t oph = ly_max_i32(0, cph + mt + mb);
                smw += (int64_t)cmw + (int64_t)ml + (int64_t)mr;
                spw += (int64_t)cpw + (int64_t)ml + (int64_t)mr;
                if (omw > max_mw_flow) {
                    max_mw_flow = omw;
                }
                if (omh > xmh) {
                    xmh = omh;
                }
                if (oph > xph) {
                    xph = oph;
                }
                if (want_base) {
                    int32_t asc = ly_ascent_sp_s(ctx, c);
                    if (asc != INT32_MIN) {
                        any_base = true;
                        int32_t desc = ly_max_i32(0, cph - asc);
                        if (asc > xasc) {
                            xasc = asc;
                        }
                        if (desc > xdesc) {
                            xdesc = desc;
                        }
                    }
                }
            }
            int64_t gaps = (vis_cnt > 1u) ? (int64_t)(vis_cnt - 1u) * (int64_t)col_gap : 0;
            c_min_w = (ax == GB_LAYOUT_AXIS_FLOW || wrap_row)
                          ? max_mw_flow
                          : ly_max_i32(0, ly_sat_add_sp(smw, gaps));
            c_pref_w = ly_max_i32(0, ly_sat_add_sp(spw, gaps));
            if (any_base) {
                int32_t bsum = ly_sat_add_sp(xasc, xdesc);
                if (bsum > xph) {
                    xph = bsum;
                }
                out_asc = ly_sat_add_sp(pt, xasc);
            }
            c_min_h = xmh;
            c_pref_h = xph;
            if (ax == GB_LAYOUT_AXIS_SCROLL) {
                if (ce_u != nullptr && (ce_u->css_flags & GB_LAYOUT_CSS_SCROLL_X) != 0u) {
                    c_min_w = 0;
                }
                if (ce_u != nullptr && (ce_u->css_flags & GB_LAYOUT_CSS_SCROLL_Y) != 0u) {
                    c_min_h = 0;
                }
            }
        } else if (ax == GB_LAYOUT_AXIS_COL || ax == GB_LAYOUT_AXIS_SCROLL) {
            int32_t xmw = 0, xpw = 0, max_mh_wrap = 0;
            int64_t smh = 0, sph = 0;
            uint32_t vis_cnt = 0u;
            for (uint32_t i = 0u; i < cnt; ++i) {
                uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
                if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                    continue;
                }
                vis_cnt++;
                int32_t ml, mr, mt, mb;
                ly_child_margins_s(ctx, c, &ml, &mr, &mt, &mb);
                int32_t omw = ly_max_i32(0, ly_min_w_s(ctx, c) + ml + mr);
                int32_t opw = ly_max_i32(0, ly_pref_w_s(ctx, c) + ml + mr);
                int32_t cmh = ly_min_h_s(ctx, c), cph = ly_pref_h_s(ctx, c);
                int32_t omh = ly_max_i32(0, cmh + mt + mb);
                xmw = ly_max_i32(xmw, omw);
                xpw = ly_max_i32(xpw, opw);
                if (omh > max_mh_wrap) {
                    max_mh_wrap = omh;
                }
                smh += (int64_t)cmh + (int64_t)mt + (int64_t)mb;
                sph += (int64_t)cph + (int64_t)mt + (int64_t)mb;
            }
            int64_t gaps = (vis_cnt > 1u) ? (int64_t)(vis_cnt - 1u) * (int64_t)row_gap : 0;
            c_min_w = xmw;
            c_pref_w = xpw;
            c_min_h = wrap_col ? max_mh_wrap : ly_max_i32(0, ly_sat_add_sp(smh, gaps));
            c_pref_h = ly_max_i32(0, ly_sat_add_sp(sph, gaps));
            if (ax == GB_LAYOUT_AXIS_SCROLL) {
                if (ce_u != nullptr && (ce_u->css_flags & GB_LAYOUT_CSS_SCROLL_X) != 0u) {
                    c_min_w = 0;
                }
                if (ce_u == nullptr || (ce_u->css_flags & GB_LAYOUT_CSS_SCROLL_Y) != 0u) {
                    c_min_h = 0;
                }
            }
        } else if (ax == GB_LAYOUT_AXIS_OVERLAY) {
            for (uint32_t i = 0u; i < cnt; ++i) {
                uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
                if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                    continue;
                }
                int32_t ml, mr, mt, mb;
                ly_child_margins_s(ctx, c, &ml, &mr, &mt, &mb);
                c_min_w = ly_max_i32(c_min_w, ly_max_i32(0, ly_min_w_s(ctx, c) + ml + mr));
                c_pref_w = ly_max_i32(c_pref_w, ly_max_i32(0, ly_pref_w_s(ctx, c) + ml + mr));
                c_min_h = ly_max_i32(c_min_h, ly_max_i32(0, ly_min_h_s(ctx, c) + mt + mb));
                c_pref_h = ly_max_i32(c_pref_h, ly_max_i32(0, ly_pref_h_s(ctx, c) + mt + mb));
            }
        } else if (ax == GB_LAYOUT_AXIS_GRID) {
            uint32_t cols = (op->grid_cols > 0u) ? (uint32_t)op->grid_cols : 1u;
            int32_t xcmw = 0, xcpw = 0, rmh = 0, rph = 0;
            int64_t tmh = 0, tph = 0;
            uint32_t col_i = 0u, rows = 0u;
            for (uint32_t i = 0u; i < cnt; ++i) {
                uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
                if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                    continue;
                }
                int32_t ml, mr, mt, mb;
                ly_child_margins_s(ctx, c, &ml, &mr, &mt, &mb);
                xcmw = ly_max_i32(xcmw, ly_max_i32(0, ly_min_w_s(ctx, c) + ml + mr));
                xcpw = ly_max_i32(xcpw, ly_max_i32(0, ly_pref_w_s(ctx, c) + ml + mr));
                rmh = ly_max_i32(rmh, ly_max_i32(0, ly_min_h_s(ctx, c) + mt + mb));
                rph = ly_max_i32(rph, ly_max_i32(0, ly_pref_h_s(ctx, c) + mt + mb));
                if (++col_i == cols) {
                    tmh += rmh;
                    tph += rph;
                    rmh = 0;
                    rph = 0;
                    col_i = 0u;
                    rows++;
                }
            }
            if (col_i > 0u) {
                tmh += rmh;
                tph += rph;
                rows++;
            }
            int64_t cgaps = (int64_t)(cols - 1u) * (int64_t)col_gap;
            int64_t rgaps = (rows > 1u) ? (int64_t)(rows - 1u) * (int64_t)row_gap : 0;
            c_min_w = ly_sat_add_sp((int64_t)cols * (int64_t)xcmw, cgaps);
            c_pref_w = ly_sat_add_sp((int64_t)cols * (int64_t)xcpw, cgaps);
            c_min_h = ly_sat_add_sp(tmh, rgaps);
            c_pref_h = ly_sat_add_sp(tph, rgaps);
        }
    }

    int32_t s_min_w = ly_spec_min_w_h(ctx, uh), s_max_w = ly_spec_max_w_h(ctx, uh);
    int32_t s_min_h = ly_spec_min_h_h(ctx, uh), s_pref_h = ly_spec_pref_h_h(ctx, uh),
            s_max_h = ly_spec_max_h_h(ctx, uh);

    int32_t new_min_w =
        ly_clamp_i32(ly_max_i32(s_min_w, ly_sat_add_sp(c_min_w, pad_x)), 0, s_max_w);
    uint32_t vi = cb->var_idx;
    if ((hu->flags & LY_FL_HAS_VAR) != 0u && vi != LY_NO_U32 &&
        ctx->var_pool[vi].variant_count > 0u) {
        int32_t sv = ctx->var_pool[vi].main_sp[ctx->var_pool[vi].variant_count - 1u];
        new_min_w = ly_clamp_i32(ly_min_i32(new_min_w, sv), 0, s_max_w);
    } else if ((hu->meta & LY_META_EXPLICIT_W) != 0u) {
        new_min_w = ly_clamp_i32(s_min_w, 0, s_max_w);
    }

    int32_t raw_pref_w = ly_sat_add_sp(c_pref_w, pad_x);
    if ((hu->meta & LY_META_EXPLICIT_W) != 0u) {
        raw_pref_w = ly_spec_pref_w_h(ctx, uh);
    } else if ((hu->flags & LY_FL_HAS_VAR) != 0u && kind != GB_LAYOUT_KIND_VIEW_THAT_FITS &&
               vi != LY_NO_U32 && ctx->var_pool[vi].main_sp[0] > 0) {
        raw_pref_w = ctx->var_pool[vi].main_sp[0];
    }

    int32_t new_pref_w = ly_apply_firewall(ctx, uh, u, raw_pref_w, new_min_w, s_max_w, is_cold);
    int32_t new_min_h =
        ly_clamp_i32(ly_max_i32(s_min_h, ly_sat_add_sp(c_min_h, pad_y)), 0, s_max_h);
    int32_t raw_ph = (ce_u != nullptr && (ce_u->css_flags & GB_LAYOUT_CSS_EXPLICIT_H) != 0u)
                         ? s_pref_h
                         : ly_max_i32(s_pref_h, ly_sat_add_sp(c_pref_h, pad_y));
    int32_t new_pref_h = ly_clamp_i32(raw_ph, new_min_h, s_max_h);

    int32_t old_asc = ly_ascent_sp_s(ctx, u);
    bool changed = (new_min_w != old_mw) || (new_pref_w != old_pw) || (new_min_h != old_mh) ||
                   (new_pref_h != old_ph) || (out_asc != old_asc);
    if (changed) {
        ly_set_hot_env(ctx, uh, u, new_min_w, new_pref_w, new_min_h, new_pref_h);
        if (out_asc != old_asc) {
            ly_set_ascent_sp(ctx, uh, u, out_asc);
        }
        ly_invalidate_rank_knot(ctx, r);
    }
    return changed;
}

/* ========================================================================== *
 * Unlimited-Step PWL Knot Compiler & 1D Elastic/Shedding Solver              *
 * ========================================================================== */

static inline int32_t ly_triband_igap(const uint32_t vb[3], int32_t gap)
{
    int32_t g = 0;
    if (vb[0] > 0u && vb[1] > 0u) {
        g += gap;
    }
    if (vb[1] > 0u && vb[2] > 0u) {
        g += gap;
    }
    if (vb[1] == 0u && vb[0] > 0u && vb[2] > 0u) {
        g += gap;
    }
    return g;
}

static void ly_sort_shed_candidates(const struct gb_layout_ctx *ctx, const ly_item_ref *items,
                                    void *order, bool wide, uint32_t scnt, bool last_first)
{
    static const uint32_t GAPS[8] = {701u, 301u, 132u, 57u, 23u, 10u, 4u, 1u};
    for (uint32_t gi = (scnt <= 24u) ? 7u : 0u; gi < 8u; ++gi) {
        uint32_t g = GAPS[gi];
        if (g >= scnt) {
            continue;
        }
        for (uint32_t a = g; a < scnt; ++a) {
            uint32_t key = ly_idx_get(order, wide, a);
            int16_t kp = ly_prio_h(ctx, ly_slot_h(ctx, ly_iref_slot(items[key])));
            uint32_t b = a;
            while (b >= g) {
                uint32_t ob = ly_idx_get(order, wide, b - g);
                int16_t op = ly_prio_h(ctx, ly_slot_h(ctx, ly_iref_slot(items[ob])));
                bool in_order = last_first ? (op < kp || (op == kp && ob >= key))
                                           : (op < kp || (op == kp && ob <= key));
                if (in_order) {
                    break;
                }
                ly_idx_set(order, wide, b, ob);
                b -= g;
            }
            ly_idx_set(order, wide, b, key);
        }
    }
}

static const struct ly_knot_plan *
ly_get_or_compile_knot(struct gb_layout_ctx *ctx, uint32_t owner_rank, const ly_item_ref *items,
                       uint32_t m, const int32_t band_intra_gap[3], int32_t inter_band_gap,
                       bool is_triband, bool horiz, bool last_first, void *shed_ord,
                       uint8_t *cur_vl_scratch)
{
    if (owner_rank == LY_NO_U32 || m > 65534u) {
        return nullptr;
    }
    uint16_t kidx = ctx->ops[owner_rank].knot_idx;
    if (kidx != LY_NO_U16 && ctx->knot_pool[kidx].step_count != LY_NO_U32) {
        return &ctx->knot_pool[kidx];
    }
    if (kidx == LY_NO_U16) {
        kidx = ly_alloc_knot(ctx);
        if (kidx == LY_NO_U16) {
            return nullptr;
        }
        ctx->ops[owner_rank].knot_idx = kidx;
    }

    bool wide = ctx->wide_ids;
    struct ly_knot_plan *kp = &ctx->knot_pool[kidx];
    uint32_t vis_b[3] = {0u, 0u, 0u};
    int64_t band_pref[3] = {0, 0, 0}, elastic_room = 0;
    uint64_t sum_sw_t0 = 0u, sum_grow = 0u;
    uint32_t shed_cnt = 0u;

    for (uint32_t i = 0u; i < m; ++i) {
        uint32_t ns = ly_iref_slot(items[i]);
        const struct ly_hot_node *hn = &ctx->hot[ns];
        if ((hn->flags & LY_FL_SPEC_VIS) == 0u) {
            continue;
        }
        uint8_t b = ly_iref_band(items[i]);
        vis_b[b]++;
        int32_t p_sz = horiz ? ly_pref_w_s(ctx, ns) : ly_pref_h_s(ctx, ns);
        band_pref[b] += p_sz;

        if (!is_triband && hn->grow_enc != 0u) {
            int32_t max_c = horiz ? ly_max_w_s(ctx, ns) : ly_max_h_s(ctx, ns);
            if (p_sz < max_c) {
                sum_grow += ly_grow_q8_s(ctx, ns);
            }
        }
        if ((hn->flags & LY_FL_HAS_VAR) != 0u) {
            ly_idx_set(shed_ord, wide, shed_cnt++, i);
        } else if (hn->shrink_enc != 0u) {
            int32_t m_sz = horiz ? ly_min_w_s(ctx, ns) : ly_min_h_s(ctx, ns);
            if (p_sz > m_sz) {
                elastic_room += (p_sz - m_sz);
                sum_sw_t0 += ly_shrink_q8_s(ctx, ns);
            }
        }
    }

    for (uint8_t b = 0u; b < 3u; ++b) {
        if (vis_b[b] > 1u) {
            band_pref[b] += (int64_t)(vis_b[b] - 1u) * (int64_t)band_intra_gap[b];
        }
    }
    int32_t w_pref = ly_sat_add_sp(band_pref[0] + band_pref[1] + band_pref[2],
                                   is_triband ? ly_triband_igap(vis_b, inter_band_gap) : 0);

    int32_t no_clamp_t0 = 0;
    if (shed_cnt == 0u && sum_sw_t0 > 0u) {
        int64_t min_def = LY_INF_SP;
        for (uint32_t i = 0u; i < m; ++i) {
            uint32_t ns = ly_iref_slot(items[i]);
            if ((ctx->hot[ns].flags & LY_FL_SPEC_VIS) == 0u || ctx->hot[ns].shrink_enc == 0u) {
                continue;
            }
            uint32_t sw = ly_shrink_q8_s(ctx, ns);
            if (sw == 0u) {
                continue;
            }
            int32_t room = (horiz ? ly_pref_w_s(ctx, ns) : ly_pref_h_s(ctx, ns)) -
                           (horiz ? ly_min_w_s(ctx, ns) : ly_min_h_s(ctx, ns));
            if (room > 0) {
                int64_t d = ((int64_t)room * (int64_t)sum_sw_t0) / (int64_t)sw;
                if (d < min_def) {
                    min_def = d;
                }
            }
        }
        no_clamp_t0 =
            (min_def > (int64_t)LY_INF_SP) ? LY_INF_SP : ly_max_i32(0, (int32_t)min_def - 2);
    }

    int32_t no_clamp_grow = 0;
    if (!is_triband && sum_grow > 0u) {
        int64_t min_slk = LY_INF_SP;
        for (uint32_t i = 0u; i < m; ++i) {
            uint32_t ns = ly_iref_slot(items[i]);
            const struct ly_hot_node *hn = &ctx->hot[ns];
            if ((hn->flags & LY_FL_SPEC_VIS) == 0u || hn->grow_enc == 0u) {
                continue;
            }
            int32_t max_c = horiz ? ly_max_w_s(ctx, ns) : ly_max_h_s(ctx, ns);
            int32_t p_sz = horiz ? ly_pref_w_s(ctx, ns) : ly_pref_h_s(ctx, ns);
            if (max_c >= LY_INF_SP) {
                continue;
            }
            int32_t room = max_c - p_sz;
            uint32_t gw = ly_grow_q8_s(ctx, ns);
            if (room > 0 && gw > 0u) {
                int64_t slk = ((int64_t)room * (int64_t)sum_grow) / (int64_t)gw;
                if (slk < min_slk) {
                    min_slk = slk;
                }
            } else if (room <= 0) {
                min_slk = 0;
            }
        }
        no_clamp_grow =
            (min_slk > (int64_t)LY_INF_SP) ? LY_INF_SP : ly_max_i32(0, (int32_t)min_slk);
    }

    if (sum_grow > UINT32_MAX || sum_sw_t0 > UINT32_MAX) {
        kp->step_count = LY_NO_U32;
        return nullptr;
    }

    kp->w_pref_total = w_pref;
    kp->elastic_room = (elastic_room > (int64_t)LY_INF_SP) ? LY_INF_SP : (int32_t)elastic_room;
    kp->no_clamp_deficit_t0 = no_clamp_t0;
    kp->no_clamp_slack_grow = no_clamp_grow;
    kp->sum_shrink_t0 = (uint32_t)sum_sw_t0;
    kp->sum_grow_q8 = (uint32_t)sum_grow;
    kp->step_offset = 0u;
    kp->shed_ord_offset = 0u;
    kp->step_count = 0u;
    kp->shed_count = 0u;

    if (shed_cnt > 0u) {
        ly_sort_shed_candidates(ctx, items, shed_ord, wide, shed_cnt, last_first);
        if (ctx->knot_shed_used + shed_cnt > ctx->knot_shed_cap) {
            (void)ly_grow_pool_buf(ctx, (void **)&ctx->knot_shed_ord, &ctx->knot_shed_cap,
                                   ctx->knot_shed_used, ctx->knot_shed_used + shed_cnt,
                                   UINT32_C(0x3FFFFFFF), sizeof(uint16_t), &ctx->ext_kshed_raw,
                                   &ctx->ext_kshed_bytes);
        }
        if (ctx->knot_shed_used + shed_cnt <= ctx->knot_shed_cap) {
            kp->shed_ord_offset = ctx->knot_shed_used;
            kp->shed_count = shed_cnt;
            for (uint32_t s = 0u; s < shed_cnt; ++s) {
                ctx->knot_shed_ord[ctx->knot_shed_used++] = (uint16_t)ly_idx_get(shed_ord, wide, s);
            }
        }
        uint32_t needed = 0u;
        for (uint32_t s = 0u; s < shed_cnt; ++s) {
            uint32_t nh = ly_slot_h(ctx, ly_iref_slot(items[ly_idx_get(shed_ord, wide, s)]));
            uint32_t vi = ctx->cold[nh].var_idx;
            if (vi != LY_NO_U32 && ctx->var_pool[vi].variant_count > 1u) {
                needed += (uint32_t)(ctx->var_pool[vi].variant_count - 1u);
            }
        }
        if (needed < LY_KNOT_UNCACHED && ctx->knot_steps_used + needed > ctx->knot_steps_cap) {
            (void)ly_grow_pool_buf(ctx, (void **)&ctx->knot_steps, &ctx->knot_steps_cap,
                                   ctx->knot_steps_used, ctx->knot_steps_used + needed,
                                   UINT32_C(0x3FFFFFFF), sizeof(struct ly_knot_step),
                                   &ctx->ext_ksteps_raw, &ctx->ext_ksteps_bytes);
        }
        if (needed < LY_KNOT_UNCACHED && ctx->knot_steps_used + needed <= ctx->knot_steps_cap &&
            kp->shed_count == shed_cnt) {
            int32_t cur_pref = w_pref;
            uint32_t base_off = ctx->knot_steps_used;
            ctx->knot_steps_used += needed;
            kp->step_offset = base_off;
            struct ly_knot_step *dst = &ctx->knot_steps[base_off];
            uint32_t sk = 0u;

            for (uint32_t s = 0u; s < shed_cnt; ++s) {
                uint32_t bi = ly_idx_get(shed_ord, wide, s), ns = ly_iref_slot(items[bi]);
                const struct ly_var_ext *ve = &ctx->var_pool[ctx->cold[ly_slot_h(ctx, ns)].var_idx];
                uint8_t cv = 0u;
                while ((uint8_t)(cv + 1u) < ve->variant_count) {
                    uint8_t nv = (uint8_t)(cv + 1u);
                    if ((ve->vis_mask & (1u << nv)) == 0u) {
                        break;
                    }
                    int32_t osz = (cv == 0u) ? (horiz ? ly_pref_w_s(ctx, ns) : ly_pref_h_s(ctx, ns))
                                             : ve->main_sp[cv];
                    int32_t crit = cur_pref;
                    cur_pref -= (osz - ve->main_sp[nv]);
                    dst[sk++] = (struct ly_knot_step){
                        .critical_w = crit,
                        .item_ord = (uint16_t)bi,
                        .new_var = nv,
                        .real_var = nv,
                    };
                    cv = nv;
                }
                cur_vl_scratch[s] = cv;
            }
            for (uint32_t s = 0u; s < shed_cnt; ++s) {
                uint32_t bi = ly_idx_get(shed_ord, wide, s), ns = ly_iref_slot(items[bi]);
                const struct ly_var_ext *ve = &ctx->var_pool[ctx->cold[ly_slot_h(ctx, ns)].var_idx];
                uint8_t cv = cur_vl_scratch[s];
                if ((uint8_t)(cv + 1u) < ve->variant_count &&
                    (ve->vis_mask & (1u << (cv + 1u))) == 0u) {
                    uint8_t nv = (uint8_t)(cv + 1u);
                    int32_t osz = (cv == 0u) ? (horiz ? ly_pref_w_s(ctx, ns) : ly_pref_h_s(ctx, ns))
                                             : ve->main_sp[cv];
                    int32_t crit = cur_pref - kp->elastic_room;
                    uint8_t b = ly_iref_band(items[bi]);
                    cur_pref -= osz;
                    int32_t old_ig = is_triband ? ly_triband_igap(vis_b, inter_band_gap) : 0;
                    if (vis_b[b] > 1u) {
                        cur_pref -= band_intra_gap[b];
                    }
                    vis_b[b]--;
                    if (is_triband) {
                        cur_pref -= (old_ig - ly_triband_igap(vis_b, inter_band_gap));
                    }
                    dst[sk++] = (struct ly_knot_step){
                        .critical_w = crit,
                        .item_ord = (uint16_t)bi,
                        .new_var = 255u,
                        .real_var = nv,
                    };
                }
            }
            kp->step_count = sk;
        } else {
            kp->step_count = LY_KNOT_UNCACHED;
        }
    }
    return kp;
}

static void ly_apply_hysteresis_ratchet(struct gb_layout_ctx *restrict ctx,
                                        const ly_item_ref *items, uint32_t m, const void *shed_ord,
                                        bool ord_u16, uint32_t shed_cnt,
                                        const int32_t band_intra_gap[3], int32_t inter_band_gap,
                                        bool is_triband, bool horiz, int32_t avail_main,
                                        uint8_t *v_vec, uint8_t *out_variants)
{
    bool wide = !ord_u16 && ctx->wide_ids;
    bool check_hyst = false;
    for (uint32_t si = 0u; si < shed_cnt; ++si) {
        uint32_t bi = ly_idx_get(shed_ord, wide, si);
        uint32_t nh = ly_slot_h(ctx, ly_iref_slot(items[bi]));
        const struct ly_var_ext *ve = &ctx->var_pool[ctx->cold[nh].var_idx];
        if (ve->prev_variant > out_variants[bi] && ve->prev_variant < ve->variant_count &&
            ly_hyst_sp_h(ctx, nh) > 0) {
            check_hyst = true;
            break;
        }
    }
    if (!check_hyst) {
        return;
    }

    for (uint32_t si = 0u; si < shed_cnt; ++si) {
        uint32_t bi = ly_idx_get(shed_ord, wide, si);
        uint32_t nh = ly_slot_h(ctx, ly_iref_slot(items[bi]));
        const struct ly_var_ext *ve = &ctx->var_pool[ctx->cold[nh].var_idx];
        if (ve->prev_variant > out_variants[bi] && ve->prev_variant < ve->variant_count) {
            out_variants[bi] = ve->prev_variant;
            v_vec[bi] = ((ve->vis_mask & (1u << ve->prev_variant)) != 0u) ? ve->prev_variant : 255u;
        }
    }
    uint32_t vis_in_band[3] = {0u, 0u, 0u};
    int64_t tp64 = 0;
    for (uint32_t i = 0u; i < m; ++i) {
        uint32_t ns = ly_iref_slot(items[i]);
        if ((ctx->hot[ns].flags & LY_FL_SPEC_VIS) == 0u || v_vec[i] == 255u) {
            v_vec[i] = 255u;
            continue;
        }
        uint8_t v = v_vec[i];
        tp64 += (v == 0u) ? (horiz ? ly_pref_w_s(ctx, ns) : ly_pref_h_s(ctx, ns))
                          : ctx->var_pool[ctx->cold[ly_slot_h(ctx, ns)].var_idx].main_sp[v];
        vis_in_band[ly_iref_band(items[i])]++;
    }
    for (uint8_t b = 0u; b < 3u; ++b) {
        if (vis_in_band[b] > 1u) {
            tp64 += (int64_t)(vis_in_band[b] - 1u) * (int64_t)band_intra_gap[b];
        }
    }
    if (is_triband) {
        tp64 += ly_triband_igap(vis_in_band, inter_band_gap);
    }
    int32_t total_pref = (tp64 > (int64_t)LY_INF_SP) ? LY_INF_SP : (int32_t)tp64;

    for (int32_t si = (int32_t)shed_cnt - 1; si >= 0; --si) {
        uint32_t bi = ly_idx_get(shed_ord, wide, (uint32_t)si);
        uint32_t ns = ly_iref_slot(items[bi]), nh = ly_slot_h(ctx, ns);
        const struct ly_var_ext *ve = &ctx->var_pool[ctx->cold[nh].var_idx];
        int32_t h_sp = ly_hyst_sp_h(ctx, nh);
        while (out_variants[bi] > 0u) {
            uint8_t cv = out_variants[bi], nv = (uint8_t)(cv - 1u);
            int32_t csz = (v_vec[bi] == 255u)
                              ? 0
                              : ((cv == 0u) ? (horiz ? ly_pref_w_s(ctx, ns) : ly_pref_h_s(ctx, ns))
                                            : ve->main_sp[cv]);
            int32_t nsz = (nv == 0u) ? (horiz ? ly_pref_w_s(ctx, ns) : ly_pref_h_s(ctx, ns))
                                     : ve->main_sp[nv];
            int32_t delta = nsz - csz;
            uint8_t b = ly_iref_band(items[bi]);
            bool nv_vis = (ve->vis_mask & (1u << nv)) != 0u;
            if (v_vec[bi] == 255u && nv_vis) {
                if (vis_in_band[b] >= 1u) {
                    delta += band_intra_gap[b];
                } else if (is_triband) {
                    uint32_t nvb[3] = {vis_in_band[0], vis_in_band[1], vis_in_band[2]};
                    nvb[b] = 1u;
                    delta += ly_triband_igap(nvb, inter_band_gap) -
                             ly_triband_igap(vis_in_band, inter_band_gap);
                }
            }
            if ((int64_t)total_pref + (int64_t)delta + (int64_t)h_sp > (int64_t)avail_main) {
                break;
            }
            if (v_vec[bi] == 255u && nv_vis) {
                vis_in_band[b]++;
            }
            out_variants[bi] = nv;
            v_vec[bi] = nv_vis ? nv : 255u;
            total_pref += delta;
        }
    }
}

static void ly_solve_items_1d(struct gb_layout_ctx *restrict ctx, uint32_t owner_rank,
                              const ly_item_ref *items, uint32_t m, const int32_t band_intra_gap[3],
                              int32_t inter_band_gap, bool is_triband, bool horiz, bool last_first,
                              bool flex_overflow, int32_t avail_main, bool is_cold,
                              bool commit_hyst, int32_t *out_sizes, uint8_t *out_variants)
{
    if (m == 0u) {
        return;
    }
    bool wide = ctx->wide_ids;
    void *shed_ord = ctx->scratch_ord;

    const struct ly_knot_plan *kp = nullptr;
    if (commit_hyst && owner_rank != LY_NO_U32 && shed_ord != nullptr &&
        m <= ctx->scratch_cap_nodes) {
        uint16_t kidx = ctx->ops[owner_rank].knot_idx;
        if (kidx != LY_NO_U16 && ctx->knot_pool[kidx].step_count != LY_NO_U32) {
            kp = &ctx->knot_pool[kidx];
        } else {
            kp = ly_get_or_compile_knot(ctx, owner_rank, items, m, band_intra_gap, inter_band_gap,
                                        is_triband, horiz, last_first, shed_ord, out_variants);
        }
    }

    uint8_t *v_vec = ctx->scratch_vvec;
    uint32_t vis_in_band[3] = {0u, 0u, 0u}, shed_cnt = 0u;
    bool check_hyst_global = (!is_cold && ctx->active_hyst_count > 0u);
    bool use_knot = (kp != nullptr) && (kp->step_count < LY_KNOT_UNCACHED) &&
                    (kp->step_count == 0u || kp->shed_count > 0u);

    if (__builtin_expect(use_knot, 1)) {
        shed_cnt = kp->shed_count;
        if (!check_hyst_global && avail_main >= kp->w_pref_total &&
            (is_triband || kp->sum_grow_q8 == 0u)) {
            for (uint32_t i = 0u; i < m; ++i) {
                uint32_t ns = ly_iref_slot(items[i]);
                const struct ly_hot_node *hn = &ctx->hot[ns];
                if ((hn->flags & LY_FL_SPEC_VIS) != 0u) {
                    out_variants[i] = 0u;
                    out_sizes[i] =
                        ((hn->meta & LY_META_HAS_WIDE) == 0u)
                            ? ((int32_t)(horiz ? hn->pref_w : hn->pref_h) * GB_LAYOUT_SP_PER_LPX)
                            : (horiz ? ly_pref_w_s(ctx, ns) : ly_pref_h_s(ctx, ns));
                } else {
                    out_variants[i] = 0x80u;
                    out_sizes[i] = 0;
                }
            }
            if (commit_hyst && ctx->active_hyst_count > 0u && shed_cnt > 0u) {
                const uint16_t *pre = &ctx->knot_shed_ord[kp->shed_ord_offset];
                for (uint32_t s = 0u; s < shed_cnt; ++s) {
                    uint32_t vi = ctx->cold[ly_slot_h(ctx, ly_iref_slot(items[pre[s]]))].var_idx;
                    if (vi != LY_NO_U32) {
                        ly_set_prev_variant(ctx, &ctx->var_pool[vi], 0u);
                    }
                }
            }
            return;
        }

        memset(out_variants, 0, m);
        memset(v_vec, 0, m);
        uint32_t lo = 0u;
        if (kp->step_count > 0u && avail_main < kp->w_pref_total) {
            const struct ly_knot_step *steps = &ctx->knot_steps[kp->step_offset];
            uint32_t hi = kp->step_count;
            while (lo < hi) {
                uint32_t mid = (lo + hi) >> 1u;
                if (avail_main < steps[mid].critical_w) {
                    lo = mid + 1u;
                } else {
                    hi = mid;
                }
            }
            for (uint32_t s = 0u; s < lo; ++s) {
                uint16_t bi = steps[s].item_ord;
                out_variants[bi] = steps[s].real_var;
                v_vec[bi] = steps[s].new_var;
            }
        }
        if (check_hyst_global && shed_cnt > 0u) {
            ly_apply_hysteresis_ratchet(ctx, items, m, &ctx->knot_shed_ord[kp->shed_ord_offset],
                                        true, shed_cnt, band_intra_gap, inter_band_gap, is_triband,
                                        horiz, avail_main, v_vec, out_variants);
        }
        if (commit_hyst && shed_cnt > 0u && (lo > 0u || ctx->active_hyst_count > 0u)) {
            const uint16_t *pre = &ctx->knot_shed_ord[kp->shed_ord_offset];
            for (uint32_t s = 0u; s < shed_cnt; ++s) {
                uint16_t bi = pre[s];
                uint32_t vi = ctx->cold[ly_slot_h(ctx, ly_iref_slot(items[bi]))].var_idx;
                if (vi != LY_NO_U32) {
                    ly_set_prev_variant(ctx, &ctx->var_pool[vi], out_variants[bi]);
                }
            }
        }
    } else {
        int64_t bpref[3] = {0, 0, 0}, elastic_room = 0;
        for (uint32_t i = 0u; i < m; ++i) {
            uint32_t ns = ly_iref_slot(items[i]);
            const struct ly_hot_node *hn = &ctx->hot[ns];
            if ((hn->flags & LY_FL_SPEC_VIS) == 0u) {
                v_vec[i] = 255u;
                out_variants[i] = 0u;
                continue;
            }
            v_vec[i] = 0u;
            out_variants[i] = 0u;
            uint8_t b = ly_iref_band(items[i]);
            vis_in_band[b]++;
            int32_t psz = horiz ? ly_pref_w_s(ctx, ns) : ly_pref_h_s(ctx, ns);
            bpref[b] += psz;
            if ((hn->flags & LY_FL_HAS_VAR) != 0u && shed_ord != nullptr &&
                shed_cnt < ctx->scratch_cap_nodes) {
                ly_idx_set(shed_ord, wide, shed_cnt++, i);
            } else if ((hn->flags & LY_FL_HAS_VAR) == 0u && hn->shrink_enc != 0u) {
                int32_t msz = horiz ? ly_min_w_s(ctx, ns) : ly_min_h_s(ctx, ns);
                if (psz > msz) {
                    elastic_room += (psz - msz);
                }
            }
        }
        if (shed_cnt > 0u) {
            for (uint8_t b = 0u; b < 3u; ++b) {
                if (vis_in_band[b] > 1u) {
                    bpref[b] += (int64_t)(vis_in_band[b] - 1u) * (int64_t)band_intra_gap[b];
                }
            }
            int32_t total_pref =
                ly_sat_add_sp(bpref[0] + bpref[1] + bpref[2],
                              is_triband ? ly_triband_igap(vis_in_band, inter_band_gap) : 0);
            if (total_pref > avail_main || check_hyst_global) {
                if (kp != nullptr && kp->shed_count == shed_cnt) {
                    const uint16_t *pre = &ctx->knot_shed_ord[kp->shed_ord_offset];
                    for (uint32_t si = 0u; si < shed_cnt; ++si) {
                        ly_idx_set(shed_ord, wide, si, pre[si]);
                    }
                } else {
                    ly_sort_shed_candidates(ctx, items, shed_ord, wide, shed_cnt, last_first);
                }
            }
            if (total_pref > avail_main) {
                for (uint32_t si = 0u; si < shed_cnt && total_pref > avail_main; ++si) {
                    uint32_t bi = ly_idx_get(shed_ord, wide, si), ns = ly_iref_slot(items[bi]);
                    const struct ly_var_ext *ve =
                        &ctx->var_pool[ctx->cold[ly_slot_h(ctx, ns)].var_idx];
                    uint8_t cv = out_variants[bi];
                    while ((uint8_t)(cv + 1u) < ve->variant_count && total_pref > avail_main) {
                        uint8_t nv = (uint8_t)(cv + 1u);
                        if ((ve->vis_mask & (1u << nv)) == 0u) {
                            break;
                        }
                        int32_t osz = (cv == 0u)
                                          ? (horiz ? ly_pref_w_s(ctx, ns) : ly_pref_h_s(ctx, ns))
                                          : ve->main_sp[cv];
                        total_pref -= (osz - ve->main_sp[nv]);
                        out_variants[bi] = nv;
                        v_vec[bi] = nv;
                        cv = nv;
                    }
                }
                int32_t eroom =
                    (elastic_room > (int64_t)LY_INF_SP) ? LY_INF_SP : (int32_t)elastic_room;
                for (uint32_t si = 0u; si < shed_cnt && (total_pref - eroom) > avail_main; ++si) {
                    uint32_t bi = ly_idx_get(shed_ord, wide, si);
                    if (v_vec[bi] == 255u) {
                        continue;
                    }
                    uint32_t ns = ly_iref_slot(items[bi]);
                    const struct ly_var_ext *ve =
                        &ctx->var_pool[ctx->cold[ly_slot_h(ctx, ns)].var_idx];
                    uint8_t cv = out_variants[bi];
                    if ((uint8_t)(cv + 1u) < ve->variant_count &&
                        (ve->vis_mask & (1u << (cv + 1u))) == 0u) {
                        uint8_t nv = (uint8_t)(cv + 1u);
                        int32_t osz = (cv == 0u)
                                          ? (horiz ? ly_pref_w_s(ctx, ns) : ly_pref_h_s(ctx, ns))
                                          : ve->main_sp[cv];
                        uint8_t b = ly_iref_band(items[bi]);
                        total_pref -= osz;
                        out_variants[bi] = nv;
                        v_vec[bi] = 255u;
                        int32_t old_ig =
                            is_triband ? ly_triband_igap(vis_in_band, inter_band_gap) : 0;
                        if (vis_in_band[b] > 1u) {
                            total_pref -= band_intra_gap[b];
                        }
                        vis_in_band[b]--;
                        if (is_triband) {
                            total_pref -= (old_ig - ly_triband_igap(vis_in_band, inter_band_gap));
                        }
                    }
                }
            }
            if (check_hyst_global) {
                ly_apply_hysteresis_ratchet(ctx, items, m, shed_ord, false, shed_cnt,
                                            band_intra_gap, inter_band_gap, is_triband, horiz,
                                            avail_main, v_vec, out_variants);
            }
            if (commit_hyst) {
                for (uint32_t si = 0u; si < shed_cnt; ++si) {
                    uint32_t bi = ly_idx_get(shed_ord, wide, si);
                    uint32_t vi = ctx->cold[ly_slot_h(ctx, ly_iref_slot(items[bi]))].var_idx;
                    if (vi != LY_NO_U32) {
                        ly_set_prev_variant(ctx, &ctx->var_pool[vi], out_variants[bi]);
                    }
                }
            }
        }
    }

    int64_t sum_pref = 0, room_all = 0;
    uint64_t sum_grow = 0u;
    vis_in_band[0] = vis_in_band[1] = vis_in_band[2] = 0u;

    GB_LAYOUT_NOVECTOR
    for (uint32_t i = 0u; i < m; ++i) {
        uint32_t ns = ly_iref_slot(items[i]);
        const struct ly_hot_node *hn = &ctx->hot[ns];
        if ((hn->flags & LY_FL_SPEC_VIS) == 0u || v_vec[i] == 255u) {
            v_vec[i] = 255u;
            out_variants[i] |= 0x80u;
            out_sizes[i] = 0;
            continue;
        }
        uint8_t v = v_vec[i];
        int32_t p_sz;
        if (v == 0u) {
            if (__builtin_expect((hn->meta & LY_META_HAS_WIDE) == 0u, 1)) {
                p_sz = (int32_t)(horiz ? hn->pref_w : hn->pref_h) * GB_LAYOUT_SP_PER_LPX;
                int32_t min_c = (int32_t)(horiz ? hn->min_w : hn->min_h) * GB_LAYOUT_SP_PER_LPX;
                if (p_sz > min_c) {
                    room_all += (p_sz - min_c);
                }
            } else {
                p_sz = horiz ? ly_pref_w_s(ctx, ns) : ly_pref_h_s(ctx, ns);
                int32_t min_c = horiz ? ly_min_w_s(ctx, ns) : ly_min_h_s(ctx, ns);
                if (p_sz > min_c) {
                    room_all += (p_sz - min_c);
                }
            }
            if (!is_triband && hn->grow_enc != 0u) {
                int32_t max_c = horiz ? ly_max_w_s(ctx, ns) : ly_max_h_s(ctx, ns);
                if (p_sz < max_c) {
                    sum_grow += ly_grow_q8_s(ctx, ns);
                }
            }
        } else {
            p_sz = ctx->var_pool[ctx->cold[ly_slot_h(ctx, ns)].var_idx].main_sp[v];
        }
        out_sizes[i] = p_sz;
        sum_pref += p_sz;
        vis_in_band[ly_iref_band(items[i])]++;
    }

    int64_t total_gaps = is_triband ? ly_triband_igap(vis_in_band, inter_band_gap) : 0;
    for (uint8_t b = 0u; b < 3u; ++b) {
        if (vis_in_band[b] > 1u) {
            total_gaps += (int64_t)(vis_in_band[b] - 1u) * (int64_t)band_intra_gap[b];
        }
    }
    int64_t req_pref = sum_pref + total_gaps;

    if (!is_triband && (int64_t)avail_main > req_pref && sum_grow > 0u) {
        int64_t rem_slack = (int64_t)avail_main - req_pref;
        if (kp != nullptr && kp->no_clamp_slack_grow > 0 && rem_slack <= kp->no_clamp_slack_grow &&
            shed_cnt == 0u) {
            uint64_t rem_w = sum_grow;
            for (uint32_t i = 0u; i < m && rem_slack > 0 && rem_w > 0u; ++i) {
                if (v_vec[i] != 0u) {
                    continue;
                }
                uint32_t ns = ly_iref_slot(items[i]);
                if (ctx->hot[ns].grow_enc == 0u) {
                    continue;
                }
                int32_t max_c = horiz ? ly_max_w_s(ctx, ns) : ly_max_h_s(ctx, ns);
                if (out_sizes[i] >= max_c) {
                    continue;
                }
                uint32_t gw = ly_grow_q8_s(ctx, ns);
                int32_t share = ly_min_i32(max_c - out_sizes[i],
                                           (int32_t)((rem_slack * (int64_t)gw) / (int64_t)rem_w));
                out_sizes[i] += share;
                rem_slack -= share;
                rem_w -= gw;
            }
            return;
        }
        for (uint32_t pass = 0u; pass < m && rem_slack > 0 && sum_grow > 0u; ++pass) {
            uint64_t next_grow = 0u, rem_w = sum_grow;
            bool any_clamped = false;
            for (uint32_t i = 0u; i < m; ++i) {
                if (v_vec[i] != 0u) {
                    continue;
                }
                uint32_t ns = ly_iref_slot(items[i]);
                uint32_t gw = ly_grow_q8_s(ctx, ns);
                if (gw == 0u) {
                    continue;
                }
                int32_t max_c = horiz ? ly_max_w_s(ctx, ns) : ly_max_h_s(ctx, ns);
                if (out_sizes[i] >= max_c) {
                    continue;
                }
                int64_t share =
                    (gw == rem_w) ? rem_slack : (rem_slack * (int64_t)gw / (int64_t)rem_w);
                int64_t room = (int64_t)max_c - (int64_t)out_sizes[i];
                if (share >= room) {
                    out_sizes[i] = max_c;
                    rem_slack -= room;
                    any_clamped = true;
                } else {
                    out_sizes[i] += (int32_t)share;
                    rem_slack -= share;
                    next_grow += gw;
                }
                rem_w -= gw;
                if (rem_w == 0u) {
                    break;
                }
            }
            sum_grow = next_grow;
            if (!any_clamped) {
                break;
            }
        }
        return;
    }

    if ((int64_t)avail_main >= req_pref) {
        return;
    }
    int64_t deficit = req_pref - (int64_t)avail_main;

    if (!flex_overflow && deficit >= room_all) {
        if (room_all > 0) {
            GB_LAYOUT_NOVECTOR
            for (uint32_t i = 0u; i < m; ++i) {
                if (v_vec[i] != 0u) {
                    continue;
                }
                uint32_t ns = ly_iref_slot(items[i]);
                int32_t min_c = horiz ? ly_min_w_s(ctx, ns) : ly_min_h_s(ctx, ns);
                if (out_sizes[i] > min_c) {
                    out_sizes[i] = min_c;
                }
            }
        }
    } else if (kp != nullptr && shed_cnt == 0u && kp->no_clamp_deficit_t0 > 0 &&
               deficit <= kp->no_clamp_deficit_t0) {
        uint64_t rem_sw = kp->sum_shrink_t0;
        int64_t pass_def = deficit;
        for (uint32_t i = 0u; i < m && pass_def > 0 && rem_sw > 0u; ++i) {
            if (v_vec[i] != 0u) {
                continue;
            }
            uint32_t ns = ly_iref_slot(items[i]);
            if (ctx->hot[ns].shrink_enc == 0u) {
                continue;
            }
            uint32_t sw = ly_shrink_q8_s(ctx, ns);
            if (sw == 0u) {
                continue;
            }
            int32_t m_sz = horiz ? ly_min_w_s(ctx, ns) : ly_min_h_s(ctx, ns);
            if (out_sizes[i] <= m_sz) {
                continue;
            }
            int64_t cut = (sw == rem_sw)
                              ? pass_def
                              : ((pass_def * (int64_t)sw + (int64_t)rem_sw - 1) / (int64_t)rem_sw);
            if (cut > out_sizes[i] - m_sz) {
                cut = out_sizes[i] - m_sz;
            }
            if (cut > pass_def) {
                cut = pass_def;
            }
            out_sizes[i] -= (int32_t)cut;
            pass_def -= cut;
            rem_sw -= sw;
        }
        return;
    } else {
        int max_tier = flex_overflow ? 1 : 2;
        for (int tier = 0; tier < max_tier && deficit > 0; ++tier) {
            if (tier == 0 && kp != nullptr && kp->sum_shrink_t0 == 0u && shed_cnt == 0u) {
                continue;
            }
            for (uint32_t iter = 0u; iter < m && deficit > 0; ++iter) {
                uint64_t rem_sw = 0u;
                GB_LAYOUT_NOVECTOR
                for (uint32_t i = 0u; i < m; ++i) {
                    if (v_vec[i] != 0u) {
                        continue;
                    }
                    uint32_t ns = ly_iref_slot(items[i]);
                    int32_t min_c = horiz ? ly_min_w_s(ctx, ns) : ly_min_h_s(ctx, ns);
                    if (out_sizes[i] > min_c) {
                        rem_sw += (tier == 0) ? ly_shrink_q8_s(ctx, ns) : 256u;
                    }
                }
                if (rem_sw == 0u) {
                    break;
                }
                bool any_clamped = false;
                int64_t pass_def = deficit;
                for (uint32_t i = 0u; i < m && deficit > 0 && rem_sw > 0u; ++i) {
                    if (v_vec[i] != 0u) {
                        continue;
                    }
                    uint32_t ns = ly_iref_slot(items[i]);
                    int32_t min_c = horiz ? ly_min_w_s(ctx, ns) : ly_min_h_s(ctx, ns);
                    int32_t room = out_sizes[i] - min_c;
                    if (room <= 0) {
                        continue;
                    }
                    uint32_t sw = (tier == 0) ? ly_shrink_q8_s(ctx, ns) : 256u;
                    if (sw == 0u) {
                        continue;
                    }
                    int64_t cut =
                        (sw == rem_sw)
                            ? pass_def
                            : ((pass_def * (int64_t)sw + (int64_t)rem_sw - 1) / (int64_t)rem_sw);
                    if (cut >= room) {
                        cut = room;
                        any_clamped = true;
                    }
                    if (cut > deficit) {
                        cut = deficit;
                    }
                    out_sizes[i] -= (int32_t)cut;
                    deficit -= cut;
                    pass_def -= cut;
                    rem_sw -= sw;
                }
                if (!any_clamped) {
                    break;
                }
            }
        }
    }

    if (flex_overflow) {
        return;
    }

    int64_t cur_sum = sum_pref - room_all;
    if (deficit < room_all) {
        cur_sum = 0;
        GB_LAYOUT_NOVECTOR
        for (uint32_t i = 0u; i < m; ++i) {
            cur_sum += out_sizes[i];
        }
    }
    if (cur_sum > (int64_t)avail_main) {
        int32_t rem_av = ly_max_i32(0, avail_main);
        if (rem_av == 0) {
            memset(out_sizes, 0, (size_t)m * sizeof(int32_t));
            return;
        }
        int64_t rem_c = cur_sum;
        for (uint32_t i = 0u; i < m; ++i) {
            if (out_sizes[i] <= 0 || rem_c <= 0) {
                out_sizes[i] = 0;
                continue;
            }
            int32_t sc = (out_sizes[i] == rem_c)
                             ? rem_av
                             : (int32_t)((int64_t)rem_av * (int64_t)out_sizes[i] / rem_c);
            rem_c -= out_sizes[i];
            rem_av -= sc;
            out_sizes[i] = sc;
        }
    }
}

/* ========================================================================== *
 * Iterative Arbitrary-Depth Height-for-Width (`LY_FL_HAS_HFW`, 0 Recursion)  *
 * ========================================================================== */

static inline bool ly_hfw_try_immediate(struct gb_layout_ctx *ctx, uint32_t u,
                                        int32_t assigned_w_sp, int32_t *out_h)
{
    const struct ly_hot_node *hu = &ctx->hot[u];
    if ((hu->flags & LY_FL_SPEC_VIS) == 0u) {
        *out_h = 0;
        return true;
    }
    if ((hu->flags & LY_FL_HAS_HFW) == 0u) {
        *out_h = ly_pref_h_s(ctx, u);
        return true;
    }
    uint32_t hkey = (ctx->hfw_epoch << 18u) | (u & 0x3FFFFu);
    struct ly_hfw_memo *hm =
        (ctx->hfw_memo != nullptr) ? &ctx->hfw_memo[(u * UINT32_C(2654435761)) >> 27u] : nullptr;
    if (__builtin_expect(
            hm != nullptr && u < 0x3FFFFu && hm->key == hkey && hm->w_sp == assigned_w_sp, 1)) {
        *out_h = hm->h_sp;
        return true;
    }
    enum gb_layout_node_kind kind = ly_hot_kind(hu);
    if (!ly_is_container_kind(kind)) {
        uint32_t uh = ly_slot_h(ctx, u);
        if (kind == GB_LAYOUT_KIND_LEAF_TEXT || (ctx->cold[uh].u.text.meas_flags & 0x8000u) != 0u) {
            int32_t s_min_h = ly_spec_min_h_h(ctx, uh), s_pref_h = ly_spec_pref_h_h(ctx, uh),
                    s_max_h = ly_spec_max_h_h(ctx, uh);
            struct gb_layout_measure_out mout = {0};
            ly_measure_leaf_h(ctx, uh, u, assigned_w_sp, 0, assigned_w_sp, s_pref_h, &mout);
            int32_t res = ly_clamp_i32(ly_max_i32(s_pref_h, mout.pref_h_sp), s_min_h, s_max_h);
            if (hm != nullptr && u < 0x3FFFFu) {
                *hm = (struct ly_hfw_memo){.key = hkey, .w_sp = assigned_w_sp, .h_sp = res};
            }
            *out_h = res;
            return true;
        }
        *out_h = ly_pref_h_s(ctx, u);
        return true;
    }
    return false;
}

static inline void ly_hfw_accumulate(const struct gb_layout_ctx *ctx, struct ly_hfw_frame *f,
                                     int32_t child_h)
{
    int32_t oh = ly_max_i32(0, child_h + f->pending_my);
    switch (f->mode) {
    case 0u:
        f->acc_h = child_h;
        break;
    case 1u:
        f->acc_h += oh;
        f->vis_or_col++;
        break;
    case 2u:
        if (f->cur_u > 0 && f->cur_u + f->pending_cw > f->inner_w) {
            f->acc_h += (int64_t)f->line_h + (int64_t)f->row_gap;
            f->cur_u = 0;
            f->line_h = 0;
        }
        f->cur_u += f->pending_cw + f->gap;
        if (oh > f->line_h) {
            f->line_h = oh;
        }
        f->vis_or_col = 1u;
        break;
    case 3u: {
        const struct ly_cont_op *op = &ctx->ops[f->r];
        uint32_t cols = (op->grid_cols > 0u) ? (uint32_t)op->grid_cols : 1u;
        if (oh > f->line_h) {
            f->line_h = oh;
        }
        if (++f->vis_or_col == cols) {
            f->acc_h += f->line_h;
            f->line_h = 0;
            f->vis_or_col = 0u;
            f->rows++;
        }
        break;
    }
    default:
        if ((int64_t)oh > f->acc_h) {
            f->acc_h = oh;
        }
        break;
    }
}

static bool ly_hfw_init_frame(struct gb_layout_ctx *ctx, uint32_t u, int32_t assigned_w_sp,
                              uint32_t cur_scratch_off, struct ly_hfw_frame *out_f,
                              int32_t *out_imm_h)
{
    uint32_t r = ly_slot_rank(ctx, u);
    const struct ly_cont_op *op = &ctx->ops[r];
    uint32_t uh = ly_op_handle(op);
    int32_t s_min_h = ly_spec_min_h_h(ctx, uh), s_pref_h = ly_spec_pref_h_h(ctx, uh),
            s_max_h = ly_spec_max_h_h(ctx, uh);
    int32_t pl, pr, pt, pb, gap, col_gap, row_gap;
    ly_op_spacings(ctx, op, &pl, &pr, &pt, &pb, &gap);
    ly_op_gaps(ctx, op, gap, &col_gap, &row_gap);
    int32_t pad_x = pl + pr, pad_y = pt + pb;
    int32_t inner_w = ly_max_i32(0, assigned_w_sp - pad_x);
    uint32_t cnt = ly_op_cnt(op);
    bool unit_ch = (ly_op_flags(op) & LY_OPF_UNIT_CH) != 0u;
    enum gb_layout_node_kind kind = ly_op_kind(op);

    if (cnt == 0u) {
        *out_imm_h = ly_clamp_i32(ly_max_i32(s_pref_h, pad_y), s_min_h, s_max_h);
        return false;
    }

    struct ly_hfw_frame f = {
        .u = u,
        .r = r,
        .ch_idx = 0u,
        .cnt = cnt,
        .scratch_off = cur_scratch_off,
        .scratch_len = 0u,
        .assigned_w_sp = assigned_w_sp,
        .inner_w = inner_w,
        .pad_y = pad_y,
        .gap = col_gap,
        .row_gap = row_gap,
        .s_min_h = s_min_h,
        .s_pref_h = s_pref_h,
        .s_max_h = s_max_h,
        .acc_h = 0,
        .cur_u = 0,
        .line_h = 0,
        .vis_or_col = 0u,
        .rows = 0u,
        .pending_cw = 0,
        .pending_my = 0,
        .mode = 0u,
        .unit_ch = unit_ch,
    };

    if (kind == GB_LAYOUT_KIND_VIEW_THAT_FITS) {
        uint32_t chosen = LY_NO_U32;
        for (uint32_t i = 0u; i < cnt; ++i) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                continue;
            }
            chosen = c;
            if (ly_pref_w_s(ctx, c) <= inner_w) {
                break;
            }
        }
        if (chosen == LY_NO_U32) {
            *out_imm_h = ly_clamp_i32(ly_max_i32(s_pref_h, pad_y), s_min_h, s_max_h);
            return false;
        }
        f.mode = 0u;
        f.ch_idx = chosen;
        f.cnt = 1u;
    } else {
        enum gb_layout_axis ax = ly_op_axis(op);
        const struct ly_css_ext *ce_u = ly_css_get_h(ctx, uh);
        bool wrap_row = (ax == GB_LAYOUT_AXIS_ROW && ce_u != nullptr &&
                         (ce_u->css_flags & GB_LAYOUT_CSS_WRAP) != 0u);
        bool scroll_horiz = (ax == GB_LAYOUT_AXIS_SCROLL) && ly_scroll_is_horiz(ce_u);
        if (ax == GB_LAYOUT_AXIS_COL || (ax == GB_LAYOUT_AXIS_SCROLL && !scroll_horiz)) {
            f.mode = 1u;
        } else if (ax == GB_LAYOUT_AXIS_FLOW || wrap_row) {
            f.mode = 2u;
        } else if (ax == GB_LAYOUT_AXIS_GRID) {
            f.mode = 3u;
        } else if (ax == GB_LAYOUT_AXIS_OVERLAY) {
            f.mode = 4u;
        } else if (scroll_horiz) {
            f.mode = 6u;
        } else {
            if (cur_scratch_off + cnt > ctx->scratch_cap_nodes) {
                *out_imm_h = ly_pref_h_s(ctx, u);
                return false;
            }
            ly_item_ref *refs = &ctx->scratch_refs[cur_scratch_off];
            int32_t *sz_buf = &ctx->scratch_sz[cur_scratch_off];
            uint8_t *vr_buf = &ctx->scratch_var[cur_scratch_off];
            int64_t margin_x_sum = 0;
            for (uint32_t i = 0u; i < cnt; ++i) {
                uint32_t cs = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
                refs[i] = ly_iref(cs, 0u);
                if (ctx->active_css_count > 0u && (ctx->hot[cs].flags & LY_FL_SPEC_VIS) != 0u) {
                    int32_t ml, mr, mt, mb;
                    ly_child_margins_s(ctx, cs, &ml, &mr, &mt, &mb);
                    margin_x_sum += (int64_t)ml + (int64_t)mr;
                }
            }
            uint32_t prev_top = ctx->scratch_top;
            ctx->scratch_top = cur_scratch_off + cnt;
            int32_t bgap[3] = {col_gap, 0, 0};
            bool last_first =
                (ce_u != nullptr && (ce_u->css_flags & GB_LAYOUT_ELIDE_LAST_FIRST) != 0u);
            int64_t av_row64 = (int64_t)inner_w - margin_x_sum;
            int32_t av_row = (av_row64 <= 0)                   ? 0
                             : (av_row64 > (int64_t)LY_INF_SP) ? LY_INF_SP
                                                               : (int32_t)av_row64;
            bool flex_ov =
                (ce_u != nullptr && (ce_u->css_flags & GB_LAYOUT_CSS_FLEX_OVERFLOW) != 0u);
            ly_solve_items_1d(ctx, LY_NO_U32, refs, cnt, bgap, 0, false, true, last_first, flex_ov,
                              av_row, true, false, sz_buf, vr_buf);
            ctx->scratch_top = prev_top;
            f.mode = 5u;
            f.scratch_len = cnt;
        }
    }

    *out_f = f;
    return true;
}

static bool ly_hfw_ensure_stack(struct gb_layout_ctx *ctx, struct ly_hfw_frame **stk_io,
                                uint32_t *cap_io, uint32_t sp, struct ly_hfw_frame *inline_stk)
{
    uint32_t cap = *cap_io;
    if (sp < cap) {
        return true;
    }
    uint32_t max_hfw = ctx->max_nodes + 8u;
    uint32_t min_need = sp + 1u;
    if (min_need > max_hfw) {
        return false;
    }
    uint32_t want = cap * 2u;
    if (want > max_hfw) {
        want = max_hfw;
    }
    if (want < min_need) {
        want = min_need;
    }
    if (*stk_io == inline_stk) {
        if (ctx->hfw_stack_cap < min_need &&
            !ly_grow_pool_buf(ctx, (void **)&ctx->hfw_stack, &ctx->hfw_stack_cap, 0u, want, max_hfw,
                              sizeof(struct ly_hfw_frame), &ctx->ext_hfw_stk_raw,
                              &ctx->ext_hfw_stk_bytes)) {
            return false;
        }
        memcpy(ctx->hfw_stack, inline_stk, (size_t)sp * sizeof(struct ly_hfw_frame));
        *stk_io = ctx->hfw_stack;
        *cap_io = ctx->hfw_stack_cap;
        return true;
    }
    if (!ly_grow_pool_buf(ctx, (void **)&ctx->hfw_stack, &ctx->hfw_stack_cap, sp, min_need, max_hfw,
                          sizeof(struct ly_hfw_frame), &ctx->ext_hfw_stk_raw,
                          &ctx->ext_hfw_stk_bytes)) {
        return false;
    }
    *stk_io = ctx->hfw_stack;
    *cap_io = ctx->hfw_stack_cap;
    return true;
}

static int32_t ly_eval_hfw(struct gb_layout_ctx *ctx, uint32_t root_u, int32_t root_assigned_w_sp,
                           uint32_t init_scratch_off)
{
    int32_t imm = 0;
    if (ly_hfw_try_immediate(ctx, root_u, root_assigned_w_sp, &imm)) {
        return imm;
    }

    struct ly_hfw_frame inline_stk[64];
    struct ly_hfw_frame *stk = inline_stk;
    uint32_t cap = 64u;
    uint32_t sp = 0u;

    struct ly_hfw_frame root_f;
    if (!ly_hfw_init_frame(ctx, root_u, root_assigned_w_sp, init_scratch_off, &root_f, &imm)) {
        if (ctx->hfw_memo != nullptr && root_u < 0x3FFFFu) {
            uint32_t hkey = (ctx->hfw_epoch << 18u) | (root_u & 0x3FFFFu);
            ctx->hfw_memo[(root_u * UINT32_C(2654435761)) >> 27u] =
                (struct ly_hfw_memo){.key = hkey, .w_sp = root_assigned_w_sp, .h_sp = imm};
        }
        return imm;
    }
    stk[sp++] = root_f;

    while (sp > 0u) {
        struct ly_hfw_frame *f = &stk[sp - 1u];
        const struct ly_cont_op *op = &ctx->ops[f->r];
        bool pushed_child = false;

        if (f->mode == 0u) {
            if (f->cnt > 0u) {
                uint32_t c = f->ch_idx;
                f->cnt = 0u;
                int32_t ch_h = 0;
                if (ly_hfw_try_immediate(ctx, c, f->inner_w, &ch_h)) {
                    f->acc_h = ch_h;
                } else {
                    struct ly_hfw_frame cf;
                    if (!ly_hfw_init_frame(ctx, c, f->inner_w, f->scratch_off + f->scratch_len, &cf,
                                           &ch_h)) {
                        if (ctx->hfw_memo != nullptr && c < 0x3FFFFu) {
                            uint32_t hkey = (ctx->hfw_epoch << 18u) | (c & 0x3FFFFu);
                            ctx->hfw_memo[(c * UINT32_C(2654435761)) >> 27u] =
                                (struct ly_hfw_memo){.key = hkey, .w_sp = f->inner_w, .h_sp = ch_h};
                        }
                        f->acc_h = ch_h;
                    } else {
                        if (!ly_hfw_ensure_stack(ctx, &stk, &cap, sp, inline_stk)) {
                            ly_record_diag(
                                ctx, GB_LAYOUT_DIAG_CAPACITY_EXCEEDED,
                                ly_make_handle(ctx->h_gen[ly_slot_h(ctx, c)], ly_slot_h(ctx, c)),
                                true);
                            f->acc_h = ly_pref_h_s(ctx, c);
                            goto hfw_done_step;
                        }
                        stk[sp++] = cf;
                        pushed_child = true;
                    }
                }
            }
        } else {
            enum gb_layout_align align_c = ly_op_align(op);
            uint32_t cols = (op->grid_cols > 0u) ? (uint32_t)op->grid_cols : 1u;
            int32_t usable_grid_w =
                (f->mode == 3u) ? ly_max_i32(0, f->inner_w - (int32_t)(cols - 1u) * f->gap) : 0;

            while (f->ch_idx < f->cnt) {
                uint32_t i = f->ch_idx++;
                uint32_t c;
                int32_t cw = 0;
                int32_t ml = 0, mr = 0, mt = 0, mb = 0;

                if (f->mode == 5u) {
                    uint8_t vr = ctx->scratch_var[f->scratch_off + i];
                    if ((vr & 0x80u) != 0u) {
                        continue;
                    }
                    c = ly_iref_slot(ctx->scratch_refs[f->scratch_off + i]);
                    ly_child_margins_s(ctx, c, &ml, &mr, &mt, &mb);
                    f->pending_my = mt + mb;
                    uint8_t vk = (uint8_t)(vr & 0x7Fu);
                    if (vk > 0u && (ctx->hot[c].flags & LY_FL_HAS_VAR) != 0u &&
                        ly_hot_kind(&ctx->hot[c]) != GB_LAYOUT_KIND_VIEW_THAT_FITS) {
                        uint32_t vi = ctx->cold[ly_slot_h(ctx, c)].var_idx;
                        if (vi != LY_NO_U32) {
                            ly_hfw_accumulate(ctx, f, ctx->var_pool[vi].cross_sp[vk]);
                            continue;
                        }
                    }
                    cw = ctx->scratch_sz[f->scratch_off + i];
                } else {
                    c = f->unit_ch ? (f->u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
                    if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                        continue;
                    }
                    ly_child_margins_s(ctx, c, &ml, &mr, &mt, &mb);
                    f->pending_my = mt + mb;
                    if (f->mode == 1u || f->mode == 4u) {
                        enum gb_layout_align eff_a = ly_child_align_s(ctx, c, align_c);
                        int32_t avail_cw = ly_max_i32(0, f->inner_w - ml - mr);
                        cw = ly_should_stretch_s(ctx, c, eff_a, false)
                                 ? ly_min_i32(avail_cw, ly_max_w_s(ctx, c))
                                 : ly_min_i32(ly_pref_w_s(ctx, c), avail_cw);
                    } else if (f->mode == 2u) {
                        int32_t avail_cw = ly_max_i32(0, f->inner_w - ml - mr);
                        cw = ly_min_i32(ly_pref_w_s(ctx, c), avail_cw);
                        f->pending_cw = ly_max_i32(0, cw + ml + mr);
                    } else if (f->mode == 3u) {
                        uint32_t col_i = f->vis_or_col;
                        int32_t cell_w =
                            (int32_t)((int64_t)usable_grid_w * (int64_t)(col_i + 1u) /
                                      (int64_t)cols) -
                            (int32_t)((int64_t)usable_grid_w * (int64_t)col_i / (int64_t)cols);
                        cw = ly_max_i32(0, cell_w - ml - mr);
                    } else {
                        cw = ly_pref_w_s(ctx, c);
                    }
                }

                int32_t ch_h = 0;
                if (ly_hfw_try_immediate(ctx, c, cw, &ch_h)) {
                    ly_hfw_accumulate(ctx, f, ch_h);
                    continue;
                }
                struct ly_hfw_frame cf;
                if (!ly_hfw_init_frame(ctx, c, cw, f->scratch_off + f->scratch_len, &cf, &ch_h)) {
                    if (ctx->hfw_memo != nullptr && c < 0x3FFFFu) {
                        uint32_t hkey = (ctx->hfw_epoch << 18u) | (c & 0x3FFFFu);
                        ctx->hfw_memo[(c * UINT32_C(2654435761)) >> 27u] =
                            (struct ly_hfw_memo){.key = hkey, .w_sp = cw, .h_sp = ch_h};
                    }
                    ly_hfw_accumulate(ctx, f, ch_h);
                    continue;
                }
                if (!ly_hfw_ensure_stack(ctx, &stk, &cap, sp, inline_stk)) {
                    ly_record_diag(ctx, GB_LAYOUT_DIAG_CAPACITY_EXCEEDED,
                                   ly_make_handle(ctx->h_gen[ly_slot_h(ctx, c)], ly_slot_h(ctx, c)),
                                   true);
                    ly_hfw_accumulate(ctx, f, ly_pref_h_s(ctx, c));
                    continue;
                }
                stk[sp++] = cf;
                pushed_child = true;
                break;
            }
        }

    hfw_done_step:
        if (pushed_child) {
            continue;
        }

        /* Finalize top frame f, store in memo, pop, and feed into parent frame */
        f = &stk[sp - 1u];
        int64_t tot_h = f->acc_h;
        if (f->mode == 1u) {
            if (f->vis_or_col > 1u) {
                tot_h += (int64_t)(f->vis_or_col - 1u) * (int64_t)f->row_gap;
            }
        } else if (f->mode == 2u) {
            if (f->vis_or_col > 0u) {
                tot_h += f->line_h;
            }
        } else if (f->mode == 3u) {
            uint32_t rows = f->rows;
            if (f->vis_or_col > 0u) {
                tot_h += f->line_h;
                rows++;
            }
            if (rows > 1u) {
                tot_h += (int64_t)(rows - 1u) * (int64_t)f->row_gap;
            }
        }
        int32_t res = ly_clamp_i32(ly_max_i32(f->s_pref_h, ly_sat_add_sp(tot_h, f->pad_y)),
                                   f->s_min_h, f->s_max_h);
        if (ctx->hfw_memo != nullptr && f->u < 0x3FFFFu) {
            uint32_t hkey = (ctx->hfw_epoch << 18u) | (f->u & 0x3FFFFu);
            ctx->hfw_memo[(f->u * UINT32_C(2654435761)) >> 27u] =
                (struct ly_hfw_memo){.key = hkey, .w_sp = f->assigned_w_sp, .h_sp = res};
        }
        sp--;
        if (sp == 0u) {
            return res;
        }
        ly_hfw_accumulate(ctx, &stk[sp - 1u], res);
    }

    return 0;
}

/* ========================================================================== *
 * Multi-Tier SIMD (AVX-512 / AVX2 / NEON / Scalar) Snap & Even-Lane Shift    *
 * ========================================================================== */

static void ly_append_damage(struct gb_layout_ctx *restrict ctx, int32_t x0, int32_t y0, int32_t x1,
                             int32_t y1)
{
    int32_t w = x1 - x0, h = y1 - y0;
    if (w <= 0 || h <= 0) {
        return;
    }
    uint32_t dcnt = ctx->damage_count;
    if (dcnt > 0u) {
        const struct gb_layout_damage_rect *last = &ctx->damage_out[dcnt - 1u];
        if (x0 >= last->x && y0 >= last->y && x1 <= last->x + last->w && y1 <= last->y + last->h) {
            return;
        }
    }
    for (int32_t i = (int32_t)dcnt - 1, lo = (dcnt > 8u) ? (int32_t)(dcnt - 8u) : 0; i >= lo; --i) {
        struct gb_layout_damage_rect *r = &ctx->damage_out[i];
        int32_t rx1 = r->x + r->w, ry1 = r->y + r->h;
        if (x0 <= rx1 + 2 && x1 + 2 >= r->x && y0 <= ry1 + 2 && y1 + 2 >= r->y) {
            int32_t ux0 = ly_min_i32(r->x, x0), uy0 = ly_min_i32(r->y, y0);
            int32_t ux1 = ly_max_i32(rx1, x1), uy1 = ly_max_i32(ry1, y1);
            if ((int64_t)(ux1 - ux0) * (int64_t)(uy1 - uy0) <=
                (int64_t)r->w * (int64_t)r->h + (int64_t)w * (int64_t)h + 256) {
                *r = (struct gb_layout_damage_rect){ux0, uy0, ux1 - ux0, uy1 - uy0};
                return;
            }
        }
    }
    if (dcnt < GB_LAYOUT_MAX_DAMAGE_OUT) {
        ctx->damage_out[dcnt] = (struct gb_layout_damage_rect){x0, y0, w, h};
        ctx->damage_count = dcnt + 1u;
    } else {
        struct gb_layout_damage_rect *last = &ctx->damage_out[GB_LAYOUT_MAX_DAMAGE_OUT - 1u];
        int32_t ux0 = ly_min_i32(last->x, x0), uy0 = ly_min_i32(last->y, y0);
        int32_t ux1 = ly_max_i32(last->x + last->w, x1), uy1 = ly_max_i32(last->y + last->h, y1);
        *last = (struct gb_layout_damage_rect){ux0, uy0, ux1 - ux0, uy1 - uy0};
    }
}

static void ly_flush_pending_rem_damage(struct gb_layout_ctx *restrict ctx)
{
    for (uint32_t i = 0u; i < ctx->pending_rem_count; ++i) {
        struct gb_layout_damage_rect r = ctx->pending_rem_damage[i];
        ly_append_damage(ctx, r.x, r.y, r.x + r.w, r.y + r.h);
    }
    ctx->pending_rem_count = 0u;
}

static inline void ly_emit_diff_vs_old(struct gb_layout_ctx *restrict ctx,
                                       struct gb_layout_phys_box a, bool pv, uint8_t pvar,
                                       struct gb_layout_phys_box b, bool cv, uint8_t cvar)
{
    if (pv && cv) {
        if (a.x0 != b.x0 || a.y0 != b.y0 || a.x1 != b.x1 || a.y1 != b.y1 || pvar != cvar) {
            ly_append_damage(ctx, ly_min_i32(a.x0, b.x0), ly_min_i32(a.y0, b.y0),
                             ly_max_i32(a.x1, b.x1), ly_max_i32(a.y1, b.y1));
        }
    } else if (pv) {
        ly_append_damage(ctx, a.x0, a.y0, a.x1, a.y1);
    } else if (cv) {
        ly_append_damage(ctx, b.x0, b.y0, b.x1, b.y1);
    }
}

static inline void ly_write_slot_out(struct gb_layout_ctx *restrict ctx, uint32_t s,
                                     struct gb_layout_phys_box pb, struct gb_layout_phys_box cb,
                                     int32_t base_py, bool emit_diff)
{
    uint8_t st = ctx->cur_state[s];
    uint8_t cvar = (uint8_t)(st >> LY_ST_VAR_SHIFT);
    bool cv = (st & LY_ST_VIS) != 0u;
    if (emit_diff) {
        const struct gb_layout_node_out *old = &ctx->slot_out[s];
        ly_emit_diff_vs_old(ctx, old->phys, old->visible, old->active_variant, pb, cv, cvar);
        if (cv && old->visible &&
            (old->clip.x0 != cb.x0 || old->clip.y0 != cb.y0 || old->clip.x1 != cb.x1 ||
             old->clip.y1 != cb.y1)) {
            ly_append_damage(ctx, ly_min_i32(old->clip.x0, cb.x0), ly_min_i32(old->clip.y0, cb.y0),
                             ly_max_i32(old->clip.x1, cb.x1), ly_max_i32(old->clip.y1, cb.y1));
        }
    }
    if (!cv) {
        ctx->slot_out[s] = (struct gb_layout_node_out){.active_variant = cvar, .visible = false};
        return;
    }

    struct ly_slot_fast4 sf = ctx->slot_fast[s];
    enum gb_layout_node_kind kind = ly_hot_kind(&ctx->hot[s]);
    int64_t w_sp64 = (int64_t)ctx->log_box[s].u1 - (int64_t)ctx->log_box[s].u0;
    if (__builtin_expect(kind != GB_LAYOUT_KIND_LEAF_TEXT, 1)) {
        if (ly_is_container_kind(kind)) {
            w_sp64 -= (int64_t)sf.val * (int64_t)GB_LAYOUT_SP_PER_LPX;
        }
        uint32_t iu =
            (w_sp64 > 0) ? ((w_sp64 > (int64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)w_sp64) : 0u;
        ctx->slot_out[s] = (struct gb_layout_node_out){
            .phys = pb,
            .clip = cb,
            .baseline_py = base_py,
            .avail_content_w_lpx = (int32_t)ly_div120_u32(iu),
            .active_variant = cvar,
            .visible = true,
        };
        return;
    }

    uint32_t iu =
        (w_sp64 > 0) ? ((w_sp64 > (int64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)w_sp64) : 0u;
    uint16_t tot_g = sf.val, vis_g = tot_g;
    bool trunc = false;
    if (sf.aux != 0u && tot_g > 0u) {
        uint32_t adv_u = (uint32_t)sf.aux * (uint32_t)GB_LAYOUT_SP_PER_LPX;
        if (__builtin_expect((uint64_t)iu < (uint64_t)tot_g * (uint64_t)adv_u, 0)) {
            trunc = true;
            uint32_t fit = iu / adv_u;
            if (fit >= (uint32_t)tot_g) {
                fit = (uint32_t)tot_g - 1u;
            }
            vis_g = (uint16_t)fit;
        }
    }
    ctx->slot_out[s] = (struct gb_layout_node_out){
        .phys = pb,
        .clip = cb,
        .baseline_py = base_py,
        .avail_content_w_lpx = (int32_t)ly_div120_u32(iu),
        .visible_glyphs = vis_g,
        .active_variant = cvar,
        .visible = true,
        .truncated = trunc,
    };
}

static inline void ly_snap_and_finish_one(struct gb_layout_ctx *restrict ctx, uint32_t s,
                                          int32_t scale_120, struct gb_layout_phys_box pclip,
                                          bool emit_diff)
{
    if ((ctx->cur_state[s] & LY_ST_VIS) == 0u) {
        ly_write_slot_out(ctx, s, (struct gb_layout_phys_box){0}, (struct gb_layout_phys_box){0}, 0,
                          emit_diff);
        return;
    }
    struct gb_layout_log_box lb = ctx->log_box[s];
    int32_t x0 = ly_snap_active(ctx, lb.u0, scale_120);
    int32_t y0 = ly_snap_active(ctx, lb.v0, scale_120);
    int32_t x1 = ly_max_i32(x0, ly_snap_active(ctx, lb.u1, scale_120));
    int32_t y1 = ly_max_i32(y0, ly_snap_active(ctx, lb.v1, scale_120));
    int32_t cx0 = ly_clamp_i32(x0, pclip.x0, pclip.x1);
    int32_t cy0 = ly_clamp_i32(y0, pclip.y0, pclip.y1);
    int32_t cx1 = ly_max_i32(cx0, ly_min_i32(pclip.x1, x1));
    int32_t cy1 = ly_max_i32(cy0, ly_min_i32(pclip.y1, y1));
    int32_t asc = ly_ascent_sp_s(ctx, s);
    int32_t base_py =
        (asc != INT32_MIN) ? ly_snap_active(ctx, ly_sat_add_sp(lb.v0, asc), scale_120) : y1;
    ly_write_slot_out(ctx, s, (struct gb_layout_phys_box){x0, y0, x1, y1},
                      (struct gb_layout_phys_box){cx0, cy0, cx1, cy1}, base_py, emit_diff);
}

static inline struct gb_layout_phys_box ly_intersect_phys_clip(struct gb_layout_phys_box pb,
                                                               struct gb_layout_phys_box pclip)
{
    int32_t cx0 = ly_clamp_i32(pb.x0, pclip.x0, pclip.x1);
    int32_t cy0 = ly_clamp_i32(pb.y0, pclip.y0, pclip.y1);
    int32_t cx1 = ly_max_i32(cx0, ly_min_i32(pclip.x1, pb.x1));
    int32_t cy1 = ly_max_i32(cy0, ly_min_i32(pclip.y1, pb.y1));
    return (struct gb_layout_phys_box){cx0, cy0, cx1, cy1};
}

static inline struct gb_layout_phys_box
ly_container_own_scissor(const struct gb_layout_ctx *ctx, uint32_t s, int32_t scale_120,
                         struct gb_layout_phys_box active_clip)
{
    uint32_t h = ly_slot_h(ctx, s);
    const struct ly_css_ext *ce = ly_css_get_h(ctx, h);
    struct gb_layout_phys_box box = ctx->slot_out[s].phys;
    if (ce != nullptr && (ce->css_flags & GB_LAYOUT_CSS_BORDER_CLIP) != 0u) {
        const struct ly_css_len_ext *le = ly_css_len_get_h(ctx, h);
        if (le != nullptr && (le->border[0] > 0.0 || le->border[1] > 0.0 || le->border[2] > 0.0 ||
                              le->border[3] > 0.0)) {
            int32_t bl = ly_f64_to_sp120(le->border[3]);
            int32_t bt = ly_f64_to_sp120(le->border[0]);
            int32_t br = ly_f64_to_sp120(le->border[1]);
            int32_t bb = ly_f64_to_sp120(le->border[2]);
            struct gb_layout_log_box lb = ctx->log_box[s];
            int32_t u0 = ly_sat_add_sp(lb.u0, bl);
            int32_t v0 = ly_sat_add_sp(lb.v0, bt);
            int32_t u1 = ly_max_i32(u0, ly_sat_add_sp(lb.u1, -br));
            int32_t v1 = ly_max_i32(v0, ly_sat_add_sp(lb.v1, -bb));
            int32_t x0 = ly_snap_active(ctx, u0, scale_120);
            int32_t y0 = ly_snap_active(ctx, v0, scale_120);
            int32_t x1 = ly_max_i32(x0, ly_snap_active(ctx, u1, scale_120));
            int32_t y1 = ly_max_i32(y0, ly_snap_active(ctx, v1, scale_120));
            box = (struct gb_layout_phys_box){x0, y0, x1, y1};
        }
    }
    return ly_intersect_phys_clip(box, active_clip);
}

static inline struct gb_layout_phys_box
ly_container_child_clip_s(const struct gb_layout_ctx *ctx, uint32_t u, int32_t scale_120,
                          struct gb_layout_phys_box surf_clip)
{
    if (__builtin_expect(!ctx->has_visible_no_clip, 1)) {
        return ctx->slot_out[u].clip;
    }
    bool wide = ctx->wide_ids;
    struct gb_layout_phys_box acc = surf_clip;
    uint32_t cur_h = ly_slot_h(ctx, u);
    while (cur_h != LY_NO_U32) {
        uint32_t cur_s = ly_idx_get(ctx->h_to_slot, wide, cur_h);
        if (cur_s != LY_NO_U32) {
            const struct ly_css_ext *ce = ly_css_get_h(ctx, cur_h);
            bool no_clip = (ce != nullptr && (ce->css_flags & GB_LAYOUT_CSS_VISIBLE_NO_CLIP) != 0u);
            if (!no_clip) {
                acc = ly_container_own_scissor(ctx, cur_s, scale_120, acc);
            }
        }
        cur_h = ly_idx_get(ctx->h_parent, wide, cur_h);
    }
    return acc;
}

static inline struct gb_layout_phys_box ly_parent_clip_s(const struct gb_layout_ctx *ctx,
                                                         uint32_t s, int32_t scale_120,
                                                         struct gb_layout_phys_box fallback)
{
    bool wide = ctx->wide_ids;
    uint32_t ph = ly_idx_get(ctx->h_parent, wide, ly_slot_h(ctx, s));
    if (ph == LY_NO_U32) {
        return fallback;
    }
    uint32_t ps = ly_idx_get(ctx->h_to_slot, wide, ph);
    if (ps == LY_NO_U32) {
        return fallback;
    }
    if (__builtin_expect(!ctx->has_visible_no_clip, 1)) {
        return ctx->slot_out[ps].clip;
    }
    return ly_container_child_clip_s(ctx, ps, scale_120, fallback);
}

/* Linear DFS ancestor scissor-clip pass: runs ONLY when ctx->has_clip_or_scroll == true */
static void ly_apply_ancestor_clips_range(struct gb_layout_ctx *restrict ctx, uint32_t s0,
                                          uint32_t s1, int32_t scale_120,
                                          struct gb_layout_phys_box surf_clip, bool emit_diff)
{
    if (__builtin_expect(ctx->has_visible_no_clip, 0)) {
        struct ly_clip_frame inline_stk[64];
        struct ly_clip_frame *stk = inline_stk;
        uint32_t cap = 64u, sp = 0u;
        struct gb_layout_phys_box init_clip =
            (s0 == 0u) ? surf_clip : ly_parent_clip_s(ctx, s0, scale_120, surf_clip);
        stk[sp++] = (struct ly_clip_frame){.end_slot = s1, .clip = init_clip};

        for (uint32_t s = s0; s < s1; ++s) {
            while (sp > 1u && stk[sp - 1u].end_slot <= s) {
                sp--;
            }
            struct gb_layout_node_out *so = &ctx->slot_out[s];
            if (!so->visible) {
                continue;
            }
            struct gb_layout_phys_box active = stk[sp - 1u].clip;
            struct gb_layout_phys_box nc = ly_intersect_phys_clip(so->phys, active);
            if (nc.x0 != so->clip.x0 || nc.y0 != so->clip.y0 || nc.x1 != so->clip.x1 ||
                nc.y1 != so->clip.y1) {
                if (emit_diff) {
                    struct gb_layout_phys_box oc = so->clip;
                    if (oc.x1 > oc.x0 && oc.y1 > oc.y0) {
                        ly_append_damage(ctx, oc.x0, oc.y0, oc.x1, oc.y1);
                    }
                    if (nc.x1 > nc.x0 && nc.y1 > nc.y0) {
                        ly_append_damage(ctx, nc.x0, nc.y0, nc.x1, nc.y1);
                    }
                }
                so->clip = nc;
            }
            if (ly_is_container_kind(ly_hot_kind(&ctx->hot[s]))) {
                uint32_t h = ly_slot_h(ctx, s);
                const struct ly_css_ext *ce = ly_css_get_h(ctx, h);
                bool no_clip =
                    (ce != nullptr && (ce->css_flags & GB_LAYOUT_CSS_VISIBLE_NO_CLIP) != 0u);
                if (!no_clip) {
                    uint32_t cr = ly_slot_rank(ctx, s);
                    uint32_t end_s = (cr != LY_NO_U32) ? ctx->ops[cr].subtree_end : (s + 1u);
                    if (end_s > s + 1u) {
                        struct gb_layout_phys_box cs =
                            ly_container_own_scissor(ctx, s, scale_120, active);
                        if (ly_ext_ensure_clip_stk(ctx, &stk, &cap, sp, inline_stk)) {
                            stk[sp++] = (struct ly_clip_frame){.end_slot = end_s, .clip = cs};
                        }
                    }
                }
            }
        }
        return;
    }

    bool wide = ctx->wide_ids;
    uint32_t start = (s0 == 0u) ? 1u : s0;
    for (uint32_t s = start; s < s1; ++s) {
        struct gb_layout_node_out *so = &ctx->slot_out[s];
        if (!so->visible) {
            continue;
        }
        uint32_t h = ly_slot_h(ctx, s);
        uint32_t ph = ly_idx_get(ctx->h_parent, wide, h);
        if (ph == LY_NO_U32) {
            continue;
        }
        uint32_t ps = ly_idx_get(ctx->h_to_slot, wide, ph);
        if (ps == LY_NO_U32) {
            continue;
        }
        struct gb_layout_phys_box pclip = ctx->slot_out[ps].clip;
        struct gb_layout_phys_box nc = ly_intersect_phys_clip(so->phys, pclip);
        if (nc.x0 != so->clip.x0 || nc.y0 != so->clip.y0 || nc.x1 != so->clip.x1 ||
            nc.y1 != so->clip.y1) {
            if (emit_diff) {
                struct gb_layout_phys_box oc = so->clip;
                if (oc.x1 > oc.x0 && oc.y1 > oc.y0) {
                    ly_append_damage(ctx, oc.x0, oc.y0, oc.x1, oc.y1);
                }
                if (nc.x1 > nc.x0 && nc.y1 > nc.y0) {
                    ly_append_damage(ctx, nc.x0, nc.y0, nc.x1, nc.y1);
                }
            }
            so->clip = nc;
        }
    }
}

#if defined(__x86_64__)
__attribute__((noinline, target("avx512f"))) static void
ly_snap_all_cold_avx512(struct gb_layout_ctx *restrict ctx, int32_t scale_120,
                        struct gb_layout_phys_box surf_clip, bool emit_diff)
{
    uint32_t cnt = ctx->live_count;
    const __m512i v_4m = _mm512_set1_epi32(4194304);
    const __m512i v_8m = _mm512_set1_epi32(8388608);
    const __m512i v_sc = _mm512_set1_epi32(scale_120);
    const __m512i v_add = _mm512_set1_epi32((int32_t)2016007200u);
    const __m512i v_mag = _mm512_set1_epi32((int32_t)0x91a2b3c5u);
    const __m512i v_bias = _mm512_set1_epi32(140000);
    const __m512i v_div120 = _mm512_set1_epi32((int32_t)0x88888889u);
    const __m512i v_cmax = _mm512_set_epi32(surf_clip.y1, surf_clip.x1, surf_clip.y1, surf_clip.x1,
                                            surf_clip.y1, surf_clip.x1, surf_clip.y1, surf_clip.x1,
                                            surf_clip.y1, surf_clip.x1, surf_clip.y1, surf_clip.x1,
                                            surf_clip.y1, surf_clip.x1, surf_clip.y1, surf_clip.x1);
    const __m512i v_zero = _mm512_setzero_si512();

    uint32_t i = 0u;
    for (; i + 4u <= cnt; i += 4u) {
        uint32_t cs4;
        memcpy(&cs4, &ctx->cur_state[i], 4u);
        if (__builtin_expect((cs4 & 0x01010101u) != 0x01010101u, 0)) {
            if ((cs4 & 0x01010101u) == 0u) {
                for (uint32_t k = 0u; k < 4u; ++k) {
                    uint32_t s = i + k;
                    uint8_t cvar = (uint8_t)(ctx->cur_state[s] >> LY_ST_VAR_SHIFT);
                    struct gb_layout_node_out *so = &ctx->slot_out[s];
                    if (so->visible) {
                        if (emit_diff) {
                            ly_append_damage(ctx, so->phys.x0, so->phys.y0, so->phys.x1,
                                             so->phys.y1);
                        }
                        *so = (struct gb_layout_node_out){.active_variant = cvar, .visible = false};
                    } else if (so->active_variant != cvar) {
                        so->active_variant = cvar;
                    }
                }
                continue;
            }
            for (uint32_t k = 0u; k < 4u; ++k) {
                ly_snap_and_finish_one(ctx, i + k, scale_120, surf_clip, emit_diff);
            }
            continue;
        }
        __m512i v_u = _mm512_load_si512((const void *)&ctx->log_box[i]);
        __mmask16 wide_m = _mm512_cmpgt_epu32_mask(_mm512_add_epi32(v_u, v_4m), v_8m);
        struct ly_slot_fast4 f0 = ctx->slot_fast[i + 0u], f1 = ctx->slot_fast[i + 1u];
        struct ly_slot_fast4 f2 = ctx->slot_fast[i + 2u], f3 = ctx->slot_fast[i + 3u];
        if (__builtin_expect(wide_m != 0u || f0.ascent_i8 == LY_ASC_WIDE ||
                                 f1.ascent_i8 == LY_ASC_WIDE || f2.ascent_i8 == LY_ASC_WIDE ||
                                 f3.ascent_i8 == LY_ASC_WIDE,
                             0)) {
            for (uint32_t k = 0u; k < 4u; ++k) {
                ly_snap_and_finish_one(ctx, i + k, scale_120, surf_clip, emit_diff);
            }
            continue;
        }

        __m512i v_num = _mm512_add_epi32(_mm512_mullo_epi32(v_u, v_sc), v_add);
        __m512i v_pe = _mm512_srli_epi64(_mm512_mul_epu32(v_num, v_mag), 45u);
        __m512i v_po =
            _mm512_srli_epi64(_mm512_mul_epu32(_mm512_srli_epi64(v_num, 32u), v_mag), 13u);
        __m512i v_px = _mm512_sub_epi32(_mm512_mask_mov_epi32(v_pe, 0xAAAAu, v_po), v_bias);
        __m512i v_xy0 = _mm512_shuffle_epi32(v_px, _MM_SHUFFLE(1, 0, 1, 0));
        v_px = _mm512_max_epi32(v_px, v_xy0);

        __m512i v_cl = _mm512_max_epi32(_mm512_min_epi32(v_px, v_cmax), v_zero);
        __m512i v_cl0 = _mm512_shuffle_epi32(v_cl, _MM_SHUFFLE(1, 0, 1, 0));
        v_cl = _mm512_max_epi32(v_cl, v_cl0);

        __m512i v_u1 = _mm512_shuffle_epi32(v_u, _MM_SHUFFLE(3, 2, 3, 2));
        __m512i v_du = _mm512_max_epi32(_mm512_sub_epi32(v_u1, v_u), v_zero);
        __m512i v_wl = _mm512_srli_epi64(_mm512_mul_epu32(v_du, v_div120), 38u);

        alignas(64) struct gb_layout_phys_box p4[4], c4[4];
        alignas(64) int32_t wl4[16], bp_arr[16];
        _mm512_store_si512((void *)p4, v_px);
        _mm512_store_si512((void *)c4, v_cl);
        _mm512_store_si512((void *)wl4, v_wl);

        bool any_asc = (((uint8_t)f0.ascent_i8 & (uint8_t)f1.ascent_i8 & (uint8_t)f2.ascent_i8 &
                         (uint8_t)f3.ascent_i8 & 0x80u) == 0u);
        if (any_asc) {
            __m512i v0_ev = _mm512_srli_epi64(v_u, 32u);
            __m512i v_asc = _mm512_setr_epi32(
                (f0.ascent_i8 >= 0) ? ((int32_t)f0.ascent_i8 * GB_LAYOUT_SP_PER_LPX) : 0, 0, 0, 0,
                (f1.ascent_i8 >= 0) ? ((int32_t)f1.ascent_i8 * GB_LAYOUT_SP_PER_LPX) : 0, 0, 0, 0,
                (f2.ascent_i8 >= 0) ? ((int32_t)f2.ascent_i8 * GB_LAYOUT_SP_PER_LPX) : 0, 0, 0, 0,
                (f3.ascent_i8 >= 0) ? ((int32_t)f3.ascent_i8 * GB_LAYOUT_SP_PER_LPX) : 0, 0, 0, 0);
            __m512i v_bn =
                _mm512_add_epi32(_mm512_mullo_epi32(_mm512_add_epi32(v0_ev, v_asc), v_sc), v_add);
            __m512i v_bp =
                _mm512_sub_epi32(_mm512_srli_epi64(_mm512_mul_epu32(v_bn, v_mag), 45u), v_bias);
            _mm512_store_si512((void *)bp_arr, v_bp);
        }

        const struct ly_slot_fast4 fs[4] = {f0, f1, f2, f3};
        for (uint32_t k = 0u; k < 4u; ++k) {
            uint32_t s = i + k;
            enum gb_layout_node_kind kind = ly_hot_kind(&ctx->hot[s]);
            uint8_t cvar = (uint8_t)(ctx->cur_state[s] >> LY_ST_VAR_SHIFT);
            if (emit_diff) {
                const struct gb_layout_node_out *old = &ctx->slot_out[s];
                ly_emit_diff_vs_old(ctx, old->phys, old->visible, old->active_variant, p4[k], true,
                                    cvar);
                if (old->visible && (old->clip.x0 != c4[k].x0 || old->clip.y0 != c4[k].y0 ||
                                     old->clip.x1 != c4[k].x1 || old->clip.y1 != c4[k].y1)) {
                    ly_append_damage(
                        ctx, ly_min_i32(old->clip.x0, c4[k].x0), ly_min_i32(old->clip.y0, c4[k].y0),
                        ly_max_i32(old->clip.x1, c4[k].x1), ly_max_i32(old->clip.y1, c4[k].y1));
                }
            }
            int32_t wl = wl4[k * 4u];
            int32_t base_py = (any_asc && fs[k].ascent_i8 >= 0) ? bp_arr[k * 4u] : p4[k].y1;
            if (__builtin_expect(kind != GB_LAYOUT_KIND_LEAF_TEXT, 1)) {
                int32_t av =
                    ly_is_container_kind(kind) ? ly_max_i32(0, wl - (int32_t)fs[k].val) : wl;
                ctx->slot_out[s] = (struct gb_layout_node_out){
                    .phys = p4[k],
                    .clip = c4[k],
                    .baseline_py = base_py,
                    .avail_content_w_lpx = av,
                    .active_variant = cvar,
                    .visible = true,
                };
            } else {
                uint16_t tot_g = fs[k].val, vis_g = tot_g;
                uint8_t adv = fs[k].aux;
                bool trunc = false;
                if (adv != 0u && tot_g > 0u && wl < (int32_t)tot_g * (int32_t)adv) {
                    trunc = true;
                    vis_g = (wl > 0) ? (uint16_t)((uint32_t)wl / (uint32_t)adv) : 0u;
                }
                ctx->slot_out[s] = (struct gb_layout_node_out){
                    .phys = p4[k],
                    .clip = c4[k],
                    .baseline_py = base_py,
                    .avail_content_w_lpx = wl,
                    .visible_glyphs = vis_g,
                    .active_variant = cvar,
                    .visible = true,
                    .truncated = trunc,
                };
            }
        }
    }
    for (; i < cnt; ++i) {
        ly_snap_and_finish_one(ctx, i, scale_120, surf_clip, emit_diff);
    }
}

__attribute__((noinline, target("avx2"))) static void
ly_snap_all_cold_avx2(struct gb_layout_ctx *restrict ctx, int32_t scale_120,
                      struct gb_layout_phys_box surf_clip, bool emit_diff)
{
    uint32_t cnt = ctx->live_count;
    const __m256i v_4m = _mm256_set1_epi32(4194304);
    const __m256i v_sign = _mm256_set1_epi32((int32_t)0x80000000u);
    const __m256i v_8m_s = _mm256_set1_epi32((int32_t)(8388608u ^ 0x80000000u));
    const __m256i v_sc = _mm256_set1_epi32(scale_120);
    const __m256i v_add = _mm256_set1_epi32((int32_t)2016007200u);
    const __m256i v_mag = _mm256_set1_epi32((int32_t)0x91a2b3c5u);
    const __m256i v_bias = _mm256_set1_epi32(140000);
    const __m256i v_div120 = _mm256_set1_epi32((int32_t)0x88888889u);
    const __m256i v_cmax = _mm256_set_epi32(surf_clip.y1, surf_clip.x1, surf_clip.y1, surf_clip.x1,
                                            surf_clip.y1, surf_clip.x1, surf_clip.y1, surf_clip.x1);
    const __m256i v_zero = _mm256_setzero_si256();

    uint32_t i = 0u;
    for (; i + 2u <= cnt; i += 2u) {
        uint16_t cs2;
        memcpy(&cs2, &ctx->cur_state[i], 2u);
        if (__builtin_expect((cs2 & 0x0101u) != 0x0101u, 0)) {
            if ((cs2 & 0x0101u) == 0u) {
                for (uint32_t k = 0u; k < 2u; ++k) {
                    uint32_t s = i + k;
                    uint8_t cvar = (uint8_t)(ctx->cur_state[s] >> LY_ST_VAR_SHIFT);
                    struct gb_layout_node_out *so = &ctx->slot_out[s];
                    if (so->visible) {
                        if (emit_diff) {
                            ly_append_damage(ctx, so->phys.x0, so->phys.y0, so->phys.x1,
                                             so->phys.y1);
                        }
                        *so = (struct gb_layout_node_out){.active_variant = cvar, .visible = false};
                    } else if (so->active_variant != cvar) {
                        so->active_variant = cvar;
                    }
                }
                continue;
            }
            for (uint32_t k = 0u; k < 2u; ++k) {
                ly_snap_and_finish_one(ctx, i + k, scale_120, surf_clip, emit_diff);
            }
            continue;
        }
        __m256i v_u = _mm256_load_si256((const __m256i *)(const void *)&ctx->log_box[i]);
        __m256i v_off = _mm256_add_epi32(v_u, v_4m);
        int wide_m =
            _mm256_movemask_epi8(_mm256_cmpgt_epi32(_mm256_xor_si256(v_off, v_sign), v_8m_s));
        struct ly_slot_fast4 f0 = ctx->slot_fast[i + 0u], f1 = ctx->slot_fast[i + 1u];
        if (__builtin_expect(
                wide_m != 0 || f0.ascent_i8 == LY_ASC_WIDE || f1.ascent_i8 == LY_ASC_WIDE, 0)) {
            for (uint32_t k = 0u; k < 2u; ++k) {
                ly_snap_and_finish_one(ctx, i + k, scale_120, surf_clip, emit_diff);
            }
            continue;
        }

        __m256i v_num = _mm256_add_epi32(_mm256_mullo_epi32(v_u, v_sc), v_add);
        __m256i v_pe = _mm256_srli_epi64(_mm256_mul_epu32(v_num, v_mag), 45);
        __m256i v_po = _mm256_srli_epi64(_mm256_mul_epu32(_mm256_srli_epi64(v_num, 32), v_mag), 13);
        __m256i v_px = _mm256_sub_epi32(_mm256_blend_epi32(v_pe, v_po, 0xAA), v_bias);
        __m256i v_xy0 = _mm256_shuffle_epi32(v_px, _MM_SHUFFLE(1, 0, 1, 0));
        v_px = _mm256_max_epi32(v_px, v_xy0);

        __m256i v_cl = _mm256_max_epi32(_mm256_min_epi32(v_px, v_cmax), v_zero);
        __m256i v_cl0 = _mm256_shuffle_epi32(v_cl, _MM_SHUFFLE(1, 0, 1, 0));
        v_cl = _mm256_max_epi32(v_cl, v_cl0);

        __m256i v_u1 = _mm256_shuffle_epi32(v_u, _MM_SHUFFLE(3, 2, 3, 2));
        __m256i v_du = _mm256_max_epi32(_mm256_sub_epi32(v_u1, v_u), v_zero);
        __m256i v_wl = _mm256_srli_epi64(_mm256_mul_epu32(v_du, v_div120), 38);

        alignas(32) struct gb_layout_phys_box p2[2], c2[2];
        alignas(32) int32_t wl2[8], bp_arr[8];
        _mm256_store_si256((__m256i *)(void *)p2, v_px);
        _mm256_store_si256((__m256i *)(void *)c2, v_cl);
        _mm256_store_si256((__m256i *)(void *)wl2, v_wl);

        bool any_asc = (((uint8_t)f0.ascent_i8 & (uint8_t)f1.ascent_i8 & 0x80u) == 0u);
        if (any_asc) {
            __m256i v0_ev = _mm256_srli_epi64(v_u, 32);
            __m256i v_asc = _mm256_setr_epi32(
                (f0.ascent_i8 >= 0) ? ((int32_t)f0.ascent_i8 * GB_LAYOUT_SP_PER_LPX) : 0, 0, 0, 0,
                (f1.ascent_i8 >= 0) ? ((int32_t)f1.ascent_i8 * GB_LAYOUT_SP_PER_LPX) : 0, 0, 0, 0);
            __m256i v_bn =
                _mm256_add_epi32(_mm256_mullo_epi32(_mm256_add_epi32(v0_ev, v_asc), v_sc), v_add);
            __m256i v_bp =
                _mm256_sub_epi32(_mm256_srli_epi64(_mm256_mul_epu32(v_bn, v_mag), 45), v_bias);
            _mm256_store_si256((__m256i *)(void *)bp_arr, v_bp);
        }

        const struct ly_slot_fast4 fs[2] = {f0, f1};
        for (uint32_t k = 0u; k < 2u; ++k) {
            uint32_t s = i + k;
            enum gb_layout_node_kind kind = ly_hot_kind(&ctx->hot[s]);
            uint8_t cvar = (uint8_t)(ctx->cur_state[s] >> LY_ST_VAR_SHIFT);
            if (emit_diff) {
                const struct gb_layout_node_out *old = &ctx->slot_out[s];
                ly_emit_diff_vs_old(ctx, old->phys, old->visible, old->active_variant, p2[k], true,
                                    cvar);
                if (old->visible && (old->clip.x0 != c2[k].x0 || old->clip.y0 != c2[k].y0 ||
                                     old->clip.x1 != c2[k].x1 || old->clip.y1 != c2[k].y1)) {
                    ly_append_damage(
                        ctx, ly_min_i32(old->clip.x0, c2[k].x0), ly_min_i32(old->clip.y0, c2[k].y0),
                        ly_max_i32(old->clip.x1, c2[k].x1), ly_max_i32(old->clip.y1, c2[k].y1));
                }
            }
            int32_t wl = wl2[k * 4u];
            int32_t base_py = (any_asc && fs[k].ascent_i8 >= 0) ? bp_arr[k * 4u] : p2[k].y1;
            if (__builtin_expect(kind != GB_LAYOUT_KIND_LEAF_TEXT, 1)) {
                int32_t av =
                    ly_is_container_kind(kind) ? ly_max_i32(0, wl - (int32_t)fs[k].val) : wl;
                ctx->slot_out[s] = (struct gb_layout_node_out){
                    .phys = p2[k],
                    .clip = c2[k],
                    .baseline_py = base_py,
                    .avail_content_w_lpx = av,
                    .active_variant = cvar,
                    .visible = true,
                };
            } else {
                uint16_t tot_g = fs[k].val, vis_g = tot_g;
                uint8_t adv = fs[k].aux;
                bool trunc = false;
                if (adv != 0u && tot_g > 0u && wl < (int32_t)tot_g * (int32_t)adv) {
                    trunc = true;
                    vis_g = (wl > 0) ? (uint16_t)((uint32_t)wl / (uint32_t)adv) : 0u;
                }
                ctx->slot_out[s] = (struct gb_layout_node_out){
                    .phys = p2[k],
                    .clip = c2[k],
                    .baseline_py = base_py,
                    .avail_content_w_lpx = wl,
                    .visible_glyphs = vis_g,
                    .active_variant = cvar,
                    .visible = true,
                    .truncated = trunc,
                };
            }
        }
    }
    for (; i < cnt; ++i) {
        ly_snap_and_finish_one(ctx, i, scale_120, surf_clip, emit_diff);
    }
}
#elif defined(__aarch64__) && defined(__ARM_NEON)
static void ly_snap_all_cold_neon(struct gb_layout_ctx *restrict ctx, int32_t scale_120,
                                  struct gb_layout_phys_box surf_clip, bool emit_diff)
{
    uint32_t cnt = ctx->live_count;
    const uint32x4_t v_4m = vdupq_n_u32(4194304u);
    const uint32x4_t v_8m = vdupq_n_u32(8388608u);
    const int32x4_t v_sc = vdupq_n_s32(scale_120);
    const uint32x4_t v_add = vdupq_n_u32(2016007200u);
    const uint32x2_t v_mag2 = vdup_n_u32(0x91a2b3c5u);
    const int32x4_t v_bias = vdupq_n_s32(140000);
    const int32x4_t v_zero = vdupq_n_s32(0);
    const int32_t cmax_arr[4] = {surf_clip.x1, surf_clip.y1, surf_clip.x1, surf_clip.y1};
    const int32x4_t v_cmax = vld1q_s32(cmax_arr);

    for (uint32_t s = 0u; s < cnt; ++s) {
        if ((ctx->cur_state[s] & LY_ST_VIS) == 0u) {
            ly_write_slot_out(ctx, s, (struct gb_layout_phys_box){0},
                              (struct gb_layout_phys_box){0}, 0, emit_diff);
            continue;
        }
        int32_t u_tmp[4];
        memcpy(u_tmp, &ctx->log_box[s], sizeof(u_tmp));
        int32x4_t v_u = vld1q_s32(u_tmp);
        uint32x4_t v_off = vaddq_u32(vreinterpretq_u32_s32(v_u), v_4m);
        if (vmaxvq_u32(vcgtq_u32(v_off, v_8m)) != 0u ||
            ctx->slot_fast[s].ascent_i8 == LY_ASC_WIDE) {
            ly_snap_and_finish_one(ctx, s, scale_120, surf_clip, emit_diff);
            continue;
        }
        uint32x4_t v_num = vaddq_u32(vreinterpretq_u32_s32(vmulq_s32(v_u, v_sc)), v_add);
        uint64x2_t p_lo = vmull_u32(vget_low_u32(v_num), v_mag2);
        uint64x2_t p_hi = vmull_high_u32(v_num, vdupq_n_u32(0x91a2b3c5u));
        uint32x4_t v_q =
            vcombine_u32(vmovn_u64(vshrq_n_u64(p_lo, 45)), vmovn_u64(vshrq_n_u64(p_hi, 45)));
        int32x4_t v_px = vsubq_s32(vreinterpretq_s32_u32(v_q), v_bias);
        int32x4_t v_xy0 = vcombine_s32(vget_low_s32(v_px), vget_low_s32(v_px));
        v_px = vmaxq_s32(v_px, v_xy0);

        int32x4_t v_cl = vmaxq_s32(vminq_s32(v_px, v_cmax), v_zero);
        int32x4_t v_cl0 = vcombine_s32(vget_low_s32(v_cl), vget_low_s32(v_cl));
        v_cl = vmaxq_s32(v_cl, v_cl0);

        int32_t p_tmp[4], c_tmp[4];
        vst1q_s32(p_tmp, v_px);
        vst1q_s32(c_tmp, v_cl);
        struct gb_layout_phys_box pb, cb;
        memcpy(&pb, p_tmp, sizeof(pb));
        memcpy(&cb, c_tmp, sizeof(cb));
        int32_t asc = ly_ascent_sp_s(ctx, s);
        int32_t base_py = (asc != INT32_MIN)
                              ? ly_snap_sp120(ly_sat_add_sp(ctx->log_box[s].v0, asc), scale_120)
                              : pb.y1;
        ly_write_slot_out(ctx, s, pb, cb, base_py, emit_diff);
    }
}
#endif

static void ly_snap_all_cold(struct gb_layout_ctx *restrict ctx, int32_t scale_120,
                             struct gb_layout_phys_box surf_clip, bool emit_diff)
{
    uint32_t cnt = ctx->live_count;
    if (__builtin_expect(ctx->has_clip_or_scroll && emit_diff, 0)) {
        /* Compute each node's final ancestor-intersected clip in DFS preorder BEFORE diffing
         * against old->clip so stationary clipped subtrees never emit spurious damage. */
        if (ctx->has_visible_no_clip) {
            struct ly_clip_frame inline_stk[64];
            struct ly_clip_frame *stk = inline_stk;
            uint32_t cap = 64u, sp = 0u;
            stk[sp++] = (struct ly_clip_frame){.end_slot = cnt, .clip = surf_clip};
            for (uint32_t s = 0u; s < cnt; ++s) {
                while (sp > 1u && stk[sp - 1u].end_slot <= s) {
                    sp--;
                }
                struct gb_layout_phys_box active = stk[sp - 1u].clip;
                ly_snap_and_finish_one(ctx, s, scale_120, active, true);
                if (ctx->slot_out[s].visible && ly_is_container_kind(ly_hot_kind(&ctx->hot[s]))) {
                    uint32_t h = ly_slot_h(ctx, s);
                    const struct ly_css_ext *ce = ly_css_get_h(ctx, h);
                    bool no_clip =
                        (ce != nullptr && (ce->css_flags & GB_LAYOUT_CSS_VISIBLE_NO_CLIP) != 0u);
                    if (!no_clip) {
                        uint32_t cr = ly_slot_rank(ctx, s);
                        uint32_t end_s = (cr != LY_NO_U32) ? ctx->ops[cr].subtree_end : (s + 1u);
                        if (end_s > s + 1u) {
                            struct gb_layout_phys_box cs =
                                ly_container_own_scissor(ctx, s, scale_120, active);
                            if (ly_ext_ensure_clip_stk(ctx, &stk, &cap, sp, inline_stk)) {
                                stk[sp++] = (struct ly_clip_frame){.end_slot = end_s, .clip = cs};
                            }
                        }
                    }
                }
            }
            return;
        }
        for (uint32_t s = 0u; s < cnt; ++s) {
            struct gb_layout_phys_box pclip =
                (s == 0u) ? surf_clip : ly_parent_clip_s(ctx, s, scale_120, surf_clip);
            ly_snap_and_finish_one(ctx, s, scale_120, pclip, true);
        }
        return;
    }
    if (!ctx->prev_scale_is_f64 && ((uint32_t)scale_120 - 1u) < 480u) {
#if defined(__x86_64__)
        if (ctx->simd_tier == (uint8_t)GB_LAYOUT_SIMD_AVX512) {
            ly_snap_all_cold_avx512(ctx, scale_120, surf_clip, emit_diff);
            if (__builtin_expect(ctx->has_clip_or_scroll, 0)) {
                ly_apply_ancestor_clips_range(ctx, 0u, cnt, scale_120, surf_clip, false);
            }
            return;
        }
        if (ctx->simd_tier == (uint8_t)GB_LAYOUT_SIMD_AVX2) {
            ly_snap_all_cold_avx2(ctx, scale_120, surf_clip, emit_diff);
            if (__builtin_expect(ctx->has_clip_or_scroll, 0)) {
                ly_apply_ancestor_clips_range(ctx, 0u, cnt, scale_120, surf_clip, false);
            }
            return;
        }
#elif defined(__aarch64__) && defined(__ARM_NEON)
        if (ctx->simd_tier == (uint8_t)GB_LAYOUT_SIMD_NEON) {
            ly_snap_all_cold_neon(ctx, scale_120, surf_clip, emit_diff);
            if (__builtin_expect(ctx->has_clip_or_scroll, 0)) {
                ly_apply_ancestor_clips_range(ctx, 0u, cnt, scale_120, surf_clip, false);
            }
            return;
        }
#endif
    }
    for (uint32_t s = 0u; s < cnt; ++s) {
        ly_snap_and_finish_one(ctx, s, scale_120, surf_clip, emit_diff);
    }
    if (__builtin_expect(ctx->has_clip_or_scroll, 0)) {
        ly_apply_ancestor_clips_range(ctx, 0u, cnt, scale_120, surf_clip, false);
    }
}

static inline uint32_t ly_subtree_end_slot(const struct gb_layout_ctx *ctx, uint32_t s)
{
    if (!ly_is_container_kind(ly_hot_kind(&ctx->hot[s]))) {
        return s + 1u;
    }
    uint32_t r = ly_slot_rank(ctx, s);
    return (r != LY_NO_U32) ? ctx->ops[r].subtree_end : (s + 1u);
}

static void ly_hide_subtree(struct gb_layout_ctx *restrict ctx, uint32_t root_s, bool emit_diff,
                            uint32_t *snapped_acc)
{
    if (emit_diff && (ctx->cur_state[root_s] & LY_ST_VIS) == 0u && !ctx->slot_out[root_s].visible) {
        uint8_t var = (uint8_t)(ctx->cur_state[root_s] >> LY_ST_VAR_SHIFT);
        ctx->slot_out[root_s].active_variant = var;
        return;
    }
    uint32_t p1 = ly_subtree_end_slot(ctx, root_s);
    for (uint32_t s = root_s; s < p1; ++s) {
        uint8_t var = (uint8_t)(ctx->cur_state[s] >> LY_ST_VAR_SHIFT);
        ctx->cur_state[s] = (uint8_t)(var << LY_ST_VAR_SHIFT);
        ctx->log_box[s] = (struct gb_layout_log_box){0};
        if (emit_diff) {
            const struct gb_layout_node_out *old = &ctx->slot_out[s];
            if (old->visible) {
                ly_append_damage(ctx, old->phys.x0, old->phys.y0, old->phys.x1, old->phys.y1);
            }
            (*snapped_acc)++;
        }
        ctx->slot_out[s] = (struct gb_layout_node_out){.active_variant = var, .visible = false};
    }
}

static inline bool ly_clip_unchanged_at(const struct gb_layout_ctx *ctx, uint32_t s,
                                        struct gb_layout_phys_box pclip)
{
    if (__builtin_expect(ctx->has_visible_no_clip, 0) &&
        ly_is_container_kind(ly_hot_kind(&ctx->hot[s]))) {
        const struct ly_css_ext *ce = ly_css_get_s(ctx, s);
        if (ce != nullptr && (ce->css_flags & GB_LAYOUT_CSS_VISIBLE_NO_CLIP) != 0u) {
            return false;
        }
    }
    struct gb_layout_phys_box pb = ctx->slot_out[s].phys, cb = ctx->slot_out[s].clip;
    if (__builtin_expect(cb.x0 == pb.x0 && cb.y0 == pb.y0 && cb.x1 == pb.x1 && cb.y1 == pb.y1 &&
                             pb.x0 >= pclip.x0 && pb.y0 >= pclip.y0 && pb.x1 <= pclip.x1 &&
                             pb.y1 <= pclip.y1,
                         1)) {
        return true;
    }
    struct gb_layout_phys_box ex = ly_intersect_phys_clip(pb, pclip);
    return cb.x0 == ex.x0 && cb.y0 == ex.y0 && cb.x1 == ex.x1 && cb.y1 == ex.y1;
}

#if defined(__x86_64__)
__attribute__((noinline, target("avx512f"))) static uint32_t
ly_rigid_translate_horiz_avx512(struct gb_layout_ctx *restrict ctx, uint32_t s0, uint32_t s1,
                                int32_t du, int32_t scale_120, struct gb_layout_phys_box pclip,
                                uint32_t *snapped_acc)
{
    const __m512i v_delta =
        _mm512_setr_epi32(du, 0, du, 0, du, 0, du, 0, du, 0, du, 0, du, 0, du, 0);
    const __m512i v_4m = _mm512_set1_epi32(4194304);
    const __m512i v_8m = _mm512_set1_epi32(8388608);
    const __m512i v_sc = _mm512_set1_epi32(scale_120);
    const __m512i v_add = _mm512_set1_epi32((int32_t)2016007200u);
    const __m512i v_mag = _mm512_set1_epi32((int32_t)0x91a2b3c5u);
    const __m512i v_bias = _mm512_set1_epi32(140000);

    uint32_t i = s0;
    for (; i + 4u <= s1; i += 4u) {
        uint32_t cs4;
        memcpy(&cs4, &ctx->cur_state[i], 4u);
        if (__builtin_expect((cs4 & 0x01010101u) == 0x01010101u, 1)) {
            __m512i v_u =
                _mm512_add_epi32(_mm512_loadu_si512((const void *)&ctx->log_box[i]), v_delta);
            _mm512_storeu_si512((void *)&ctx->log_box[i], v_u);
            if (__builtin_expect(
                    (_mm512_cmpgt_epu32_mask(_mm512_add_epi32(v_u, v_4m), v_8m) & 0x5555u) == 0u,
                    1)) {
                __m512i v_num = _mm512_add_epi32(_mm512_mullo_epi32(v_u, v_sc), v_add);
                __m512i v_q = _mm512_srli_epi64(_mm512_mul_epu32(v_num, v_mag), 45u);
                __m512i v_px = _mm512_sub_epi32(v_q, v_bias);
                __m512i v_x0 = _mm512_shuffle_epi32(v_px, _MM_SHUFFLE(0, 0, 0, 0));
                v_px = _mm512_mask_max_epi32(v_px, 0x4444u, v_px, v_x0);

                alignas(64) int32_t x_arr[16];
                _mm512_store_si512((void *)x_arr, v_px);
                for (uint32_t k = 0u; k < 4u; ++k) {
                    uint32_t s = i + k;
                    struct gb_layout_node_out *so = &ctx->slot_out[s];
                    int32_t ox0 = so->phys.x0, ox1 = so->phys.x1, y0 = so->phys.y0,
                            y1 = so->phys.y1;
                    int32_t nx0 = x_arr[k * 4u], nx1 = x_arr[k * 4u + 2u];
                    so->phys.x0 = nx0;
                    so->phys.x1 = nx1;
                    struct gb_layout_phys_box oc = so->clip;
                    struct gb_layout_phys_box nc = ly_intersect_phys_clip(so->phys, pclip);
                    so->clip = nc;
                    if (nx0 != ox0 || nx1 != ox1) {
                        ly_append_damage(ctx, ly_min_i32(ox0, nx0), y0, ly_max_i32(ox1, nx1), y1);
                    } else if (oc.x0 != nc.x0 || oc.y0 != nc.y0 || oc.x1 != nc.x1 ||
                               oc.y1 != nc.y1) {
                        ly_append_damage(ctx, ly_min_i32(oc.x0, nc.x0), ly_min_i32(oc.y0, nc.y0),
                                         ly_max_i32(oc.x1, nc.x1), ly_max_i32(oc.y1, nc.y1));
                    }
                }
                *snapped_acc += 4u;
                continue;
            }
            for (uint32_t k = 0u; k < 4u; ++k) {
                ly_snap_and_finish_one(ctx, i + k, scale_120, pclip, true);
            }
            *snapped_acc += 4u;
            continue;
        }
        if ((cs4 & 0x01010101u) == 0u) {
            continue;
        }
        for (uint32_t k = 0u; k < 4u; ++k) {
            uint32_t s = i + k;
            if ((ctx->cur_state[s] & LY_ST_VIS) == 0u) {
                continue;
            }
            ctx->log_box[s].u0 += du;
            ctx->log_box[s].u1 += du;
            ly_snap_and_finish_one(ctx, s, scale_120, pclip, true);
            (*snapped_acc)++;
        }
    }
    return i;
}

__attribute__((noinline, target("avx2"))) static uint32_t
ly_rigid_translate_horiz_avx2(struct gb_layout_ctx *restrict ctx, uint32_t s0, uint32_t s1,
                              int32_t du, int32_t scale_120, struct gb_layout_phys_box pclip,
                              uint32_t *snapped_acc)
{
    const __m256i v_delta = _mm256_setr_epi32(du, 0, du, 0, du, 0, du, 0);
    const __m256i v_4m = _mm256_set1_epi32(4194304);
    const __m256i v_sign = _mm256_set1_epi32((int32_t)0x80000000u);
    const __m256i v_8m_s = _mm256_set1_epi32((int32_t)(8388608u ^ 0x80000000u));
    const __m256i v_sc = _mm256_set1_epi32(scale_120);
    const __m256i v_add = _mm256_set1_epi32((int32_t)2016007200u);
    const __m256i v_mag = _mm256_set1_epi32((int32_t)0x91a2b3c5u);
    const __m256i v_bias = _mm256_set1_epi32(140000);

    uint32_t i = s0;
    for (; i + 2u <= s1; i += 2u) {
        uint16_t cs2;
        memcpy(&cs2, &ctx->cur_state[i], 2u);
        if (__builtin_expect((cs2 & 0x0101u) == 0x0101u, 1)) {
            __m256i v_u = _mm256_add_epi32(
                _mm256_loadu_si256((const __m256i *)(const void *)&ctx->log_box[i]), v_delta);
            _mm256_storeu_si256((__m256i *)(void *)&ctx->log_box[i], v_u);
            __m256i v_off = _mm256_add_epi32(v_u, v_4m);
            int wide_m =
                _mm256_movemask_epi8(_mm256_cmpgt_epi32(_mm256_xor_si256(v_off, v_sign), v_8m_s));
            if (__builtin_expect((wide_m & 0x0F0F0F0F) == 0, 1)) {
                __m256i v_num = _mm256_add_epi32(_mm256_mullo_epi32(v_u, v_sc), v_add);
                __m256i v_q = _mm256_srli_epi64(_mm256_mul_epu32(v_num, v_mag), 45);
                __m256i v_px = _mm256_sub_epi32(v_q, v_bias);
                __m256i v_x0 = _mm256_shuffle_epi32(v_px, _MM_SHUFFLE(0, 0, 0, 0));
                __m256i v_max = _mm256_max_epi32(v_px, v_x0);
                v_px = _mm256_blend_epi32(v_px, v_max, 0x44);

                alignas(32) int32_t x_arr[8];
                _mm256_store_si256((__m256i *)(void *)x_arr, v_px);
                for (uint32_t k = 0u; k < 2u; ++k) {
                    uint32_t s = i + k;
                    struct gb_layout_node_out *so = &ctx->slot_out[s];
                    int32_t ox0 = so->phys.x0, ox1 = so->phys.x1, y0 = so->phys.y0,
                            y1 = so->phys.y1;
                    int32_t nx0 = x_arr[k * 4u], nx1 = x_arr[k * 4u + 2u];
                    so->phys.x0 = nx0;
                    so->phys.x1 = nx1;
                    struct gb_layout_phys_box oc = so->clip;
                    struct gb_layout_phys_box nc = ly_intersect_phys_clip(so->phys, pclip);
                    so->clip = nc;
                    if (nx0 != ox0 || nx1 != ox1) {
                        ly_append_damage(ctx, ly_min_i32(ox0, nx0), y0, ly_max_i32(ox1, nx1), y1);
                    } else if (oc.x0 != nc.x0 || oc.y0 != nc.y0 || oc.x1 != nc.x1 ||
                               oc.y1 != nc.y1) {
                        ly_append_damage(ctx, ly_min_i32(oc.x0, nc.x0), ly_min_i32(oc.y0, nc.y0),
                                         ly_max_i32(oc.x1, nc.x1), ly_max_i32(oc.y1, nc.y1));
                    }
                }
                *snapped_acc += 2u;
                continue;
            }
            for (uint32_t k = 0u; k < 2u; ++k) {
                ly_snap_and_finish_one(ctx, i + k, scale_120, pclip, true);
            }
            *snapped_acc += 2u;
            continue;
        }
        if ((cs2 & 0x0101u) == 0u) {
            continue;
        }
        for (uint32_t k = 0u; k < 2u; ++k) {
            uint32_t s = i + k;
            if ((ctx->cur_state[s] & LY_ST_VIS) == 0u) {
                continue;
            }
            ctx->log_box[s].u0 += du;
            ctx->log_box[s].u1 += du;
            ly_snap_and_finish_one(ctx, s, scale_120, pclip, true);
            (*snapped_acc)++;
        }
    }
    return i;
}
#endif

static void ly_sync_subtree_shift_f64(struct gb_layout_ctx *ctx, uint32_t s0, uint32_t s1,
                                      double dx, double dy);

__attribute__((noinline)) static void
ly_rigid_translate_slice_noclip(struct gb_layout_ctx *restrict ctx, uint32_t s0, uint32_t s1,
                                int32_t du, int32_t dv, int32_t scale_120,
                                struct gb_layout_phys_box pclip, uint32_t *snapped_acc)
{
    struct ly_clip_frame inline_stk[64];
    struct ly_clip_frame *stk = inline_stk;
    uint32_t cap = 64u, sp = 0u;
    stk[sp++] = (struct ly_clip_frame){.end_slot = s1, .clip = pclip};
    for (uint32_t i = s0; i < s1; ++i) {
        while (sp > 1u && stk[sp - 1u].end_slot <= i) {
            sp--;
        }
        if ((ctx->cur_state[i] & LY_ST_VIS) == 0u) {
            continue;
        }
        ctx->log_box[i].u0 = ly_sat_add_sp(ctx->log_box[i].u0, du);
        ctx->log_box[i].v0 = ly_sat_add_sp(ctx->log_box[i].v0, dv);
        ctx->log_box[i].u1 = ly_sat_add_sp(ctx->log_box[i].u1, du);
        ctx->log_box[i].v1 = ly_sat_add_sp(ctx->log_box[i].v1, dv);
        struct gb_layout_phys_box eff_pclip = stk[sp - 1u].clip;
        if (dv == 0 && ctx->slot_out[i].visible) {
            struct gb_layout_node_out *so = &ctx->slot_out[i];
            int32_t ox0 = so->phys.x0, ox1 = so->phys.x1, y0 = so->phys.y0, y1 = so->phys.y1;
            int32_t nx0 = ly_snap_active(ctx, ctx->log_box[i].u0, scale_120);
            int32_t nx1 = ly_max_i32(nx0, ly_snap_active(ctx, ctx->log_box[i].u1, scale_120));
            so->phys.x0 = nx0;
            so->phys.x1 = nx1;
            struct gb_layout_phys_box oc = so->clip;
            struct gb_layout_phys_box nc = ly_intersect_phys_clip(so->phys, eff_pclip);
            so->clip = nc;
            if (nx0 != ox0 || nx1 != ox1) {
                ly_append_damage(ctx, ly_min_i32(ox0, nx0), y0, ly_max_i32(ox1, nx1), y1);
            } else if (oc.x0 != nc.x0 || oc.y0 != nc.y0 || oc.x1 != nc.x1 || oc.y1 != nc.y1) {
                ly_append_damage(ctx, ly_min_i32(oc.x0, nc.x0), ly_min_i32(oc.y0, nc.y0),
                                 ly_max_i32(oc.x1, nc.x1), ly_max_i32(oc.y1, nc.y1));
            }
        } else {
            ly_snap_and_finish_one(ctx, i, scale_120, eff_pclip, true);
        }
        (*snapped_acc)++;
        if (ly_is_container_kind(ly_hot_kind(&ctx->hot[i]))) {
            uint32_t h = ly_slot_h(ctx, i);
            const struct ly_css_ext *ce = ly_css_get_h(ctx, h);
            bool no_clip = (ce != nullptr && (ce->css_flags & GB_LAYOUT_CSS_VISIBLE_NO_CLIP) != 0u);
            if (!no_clip) {
                uint32_t cr = ly_slot_rank(ctx, i);
                uint32_t end_s = (cr != LY_NO_U32) ? ctx->ops[cr].subtree_end : (i + 1u);
                if (end_s > i + 1u) {
                    struct gb_layout_phys_box cs =
                        ly_container_own_scissor(ctx, i, scale_120, eff_pclip);
                    if (ly_ext_ensure_clip_stk(ctx, &stk, &cap, sp, inline_stk)) {
                        stk[sp++] = (struct ly_clip_frame){.end_slot = end_s, .clip = cs};
                    }
                }
            }
        }
    }
}

static void ly_rigid_translate_slice_raw(struct gb_layout_ctx *restrict ctx, uint32_t s0,
                                         uint32_t s1, int32_t du, int32_t dv, int32_t scale_120,
                                         struct gb_layout_phys_box pclip, bool snap_now,
                                         bool sync_f64, uint32_t *snapped_acc)
{
    if (__builtin_expect(sync_f64 && ctx->ext_state != nullptr &&
                             ctx->ext_state->active_len_count > 0u && (du != 0 || dv != 0),
                         0)) {
        ly_sync_subtree_shift_f64(ctx, s0, s1, (double)du / 120.0, (double)dv / 120.0);
    }

    if (__builtin_expect(snap_now && ctx->has_visible_no_clip, 0)) {
        ly_rigid_translate_slice_noclip(ctx, s0, s1, du, dv, scale_120, pclip, snapped_acc);
        return;
    }

    uint32_t i = s0;
#if defined(__x86_64__)
    if (!ctx->has_clip_or_scroll && !ctx->prev_scale_is_f64 && snap_now && dv == 0 && du != 0 &&
        ((uint32_t)scale_120 - 1u) < 480u) {
        if (ctx->simd_tier == (uint8_t)GB_LAYOUT_SIMD_AVX512 && (s1 - s0) >= 4u) {
            i = ly_rigid_translate_horiz_avx512(ctx, s0, s1, du, scale_120, pclip, snapped_acc);
        } else if (ctx->simd_tier == (uint8_t)GB_LAYOUT_SIMD_AVX2 && (s1 - s0) >= 2u) {
            i = ly_rigid_translate_horiz_avx2(ctx, s0, s1, du, scale_120, pclip, snapped_acc);
        }
    }
#endif

    for (; i < s1; ++i) {
        if ((ctx->cur_state[i] & LY_ST_VIS) == 0u) {
            continue;
        }
        ctx->log_box[i].u0 = ly_sat_add_sp(ctx->log_box[i].u0, du);
        ctx->log_box[i].v0 = ly_sat_add_sp(ctx->log_box[i].v0, dv);
        ctx->log_box[i].u1 = ly_sat_add_sp(ctx->log_box[i].u1, du);
        ctx->log_box[i].v1 = ly_sat_add_sp(ctx->log_box[i].v1, dv);
        if (snap_now) {
            struct gb_layout_phys_box eff_pclip = pclip;
            if (__builtin_expect(ctx->has_clip_or_scroll, 0)) {
                bool wide = ctx->wide_ids;
                uint32_t ph = ly_idx_get(ctx->h_parent, wide, ly_slot_h(ctx, i));
                if (ph != LY_NO_U32) {
                    uint32_t ps = ly_idx_get(ctx->h_to_slot, wide, ph);
                    if (ps != LY_NO_U32 && ps >= s0 && ps < i) {
                        eff_pclip = ctx->slot_out[ps].clip;
                    }
                }
            }
            if (dv == 0 && ctx->slot_out[i].visible) {
                struct gb_layout_node_out *so = &ctx->slot_out[i];
                int32_t ox0 = so->phys.x0, ox1 = so->phys.x1, y0 = so->phys.y0, y1 = so->phys.y1;
                int32_t nx0 = ly_snap_active(ctx, ctx->log_box[i].u0, scale_120);
                int32_t nx1 = ly_max_i32(nx0, ly_snap_active(ctx, ctx->log_box[i].u1, scale_120));
                so->phys.x0 = nx0;
                so->phys.x1 = nx1;
                struct gb_layout_phys_box oc = so->clip;
                struct gb_layout_phys_box nc = ly_intersect_phys_clip(so->phys, eff_pclip);
                so->clip = nc;
                if (nx0 != ox0 || nx1 != ox1) {
                    ly_append_damage(ctx, ly_min_i32(ox0, nx0), y0, ly_max_i32(ox1, nx1), y1);
                } else if (oc.x0 != nc.x0 || oc.y0 != nc.y0 || oc.x1 != nc.x1 || oc.y1 != nc.y1) {
                    ly_append_damage(ctx, ly_min_i32(oc.x0, nc.x0), ly_min_i32(oc.y0, nc.y0),
                                     ly_max_i32(oc.x1, nc.x1), ly_max_i32(oc.y1, nc.y1));
                }
            } else {
                ly_snap_and_finish_one(ctx, i, scale_120, eff_pclip, true);
            }
            (*snapped_acc)++;
        }
    }
}

static inline void ly_rigid_translate_slice(struct gb_layout_ctx *restrict ctx, uint32_t s0,
                                            uint32_t s1, int32_t du, int32_t dv, int32_t scale_120,
                                            struct gb_layout_phys_box pclip, bool snap_now,
                                            uint32_t *snapped_acc)
{
    ly_rigid_translate_slice_raw(ctx, s0, s1, du, dv, scale_120, pclip, snap_now, true,
                                 snapped_acc);
}

static inline void ly_rigid_translate_subtree(struct gb_layout_ctx *restrict ctx, uint32_t root_s,
                                              int32_t du, int32_t dv, int32_t scale_120,
                                              struct gb_layout_phys_box pclip, bool snap_now,
                                              uint32_t *snapped_acc)
{
    if (du == 0 && dv == 0 && (!snap_now || ly_clip_unchanged_at(ctx, root_s, pclip))) {
        return;
    }
    ly_rigid_translate_slice(ctx, root_s, ly_subtree_end_slot(ctx, root_s), du, dv, scale_120,
                             pclip, snap_now, snapped_acc);
}

static inline void ly_place_or_coalesce_child(struct gb_layout_ctx *restrict ctx, uint32_t c,
                                              bool c_cont, uint32_t cr, uint8_t nst,
                                              struct gb_layout_log_box nb, int32_t scale_120,
                                              struct gb_layout_phys_box pclip, bool is_cold,
                                              bool snap_inline, uint32_t *sh_s0, uint32_t *sh_s1,
                                              int32_t *sh_du, int32_t *sh_dv, uint32_t *snapped_acc)
{
    if (__builtin_expect(is_cold && !snap_inline, 1)) {
        ctx->cur_state[c] = nst;
        ctx->log_box[c] = nb;
        return;
    }
    if (!is_cold && ctx->cur_state[c] == nst) {
        struct gb_layout_log_box ob = ctx->log_box[c];
        if ((ob.u1 - ob.u0) == (nb.u1 - nb.u0) && (ob.v1 - ob.v0) == (nb.v1 - nb.v0) &&
            (!c_cont || !ly_bit_test(ctx->dirty_layout_rank, cr))) {
            int32_t du = nb.u0 - ob.u0, dv = nb.v0 - ob.v0;
            if (du == 0 && dv == 0 && (!snap_inline || ly_clip_unchanged_at(ctx, c, pclip))) {
                return;
            }
            uint32_t c_end = (cr != LY_NO_U32) ? ctx->ops[cr].subtree_end : (c + 1u);
            if (*sh_s1 == c && *sh_du == du && *sh_dv == dv) {
                *sh_s1 = c_end;
            } else {
                if (*sh_s0 < *sh_s1) {
                    ly_rigid_translate_slice(ctx, *sh_s0, *sh_s1, *sh_du, *sh_dv, scale_120, pclip,
                                             snap_inline, snapped_acc);
                }
                *sh_s0 = c;
                *sh_s1 = c_end;
                *sh_du = du;
                *sh_dv = dv;
            }
            return;
        }
    }
    if (*sh_s0 < *sh_s1) {
        ly_rigid_translate_slice(ctx, *sh_s0, *sh_s1, *sh_du, *sh_dv, scale_120, pclip, snap_inline,
                                 snapped_acc);
        *sh_s0 = *sh_s1 = 0u;
    }
    ctx->cur_state[c] = nst;
    ctx->log_box[c] = nb;
    if (snap_inline) {
        ly_snap_and_finish_one(ctx, c, scale_120, pclip, true);
        (*snapped_acc)++;
    }
    if (c_cont) {
        ly_bit_set(ctx->dirty_layout_rank, cr);
    }
}

/* ========================================================================== *
 * Sweep 2 (Top-Down): Fast Paths, CSS Scroll/Wrap & Micro-Op Dispatch        *
 * ========================================================================== */

static inline void ly_distribute_justify(enum gb_layout_justify just, int32_t free_slack,
                                         uint32_t vis_cnt, int32_t *out_lead,
                                         int32_t *io_gap_budget)
{
    *out_lead = 0;
    if (free_slack <= 0 || vis_cnt == 0u) {
        return;
    }
    switch (just) {
    case GB_LAYOUT_JUSTIFY_CENTER:
        *out_lead = free_slack / 2;
        break;
    case GB_LAYOUT_JUSTIFY_END:
        *out_lead = free_slack;
        break;
    case GB_LAYOUT_JUSTIFY_SPACE_BETWEEN:
        if (vis_cnt > 1u) {
            *io_gap_budget += free_slack;
        }
        break;
    case GB_LAYOUT_JUSTIFY_SPACE_AROUND:
        if (vis_cnt == 1u) {
            *out_lead = free_slack / 2;
        } else {
            int32_t lead = (int32_t)((int64_t)free_slack / (int64_t)(2u * vis_cnt));
            *out_lead = lead;
            *io_gap_budget += free_slack - 2 * lead;
        }
        break;
    case GB_LAYOUT_JUSTIFY_SPACE_EVENLY:
        if (vis_cnt == 1u) {
            *out_lead = free_slack / 2;
        } else {
            int32_t slot = (int32_t)((int64_t)free_slack / (int64_t)(vis_cnt + 1u));
            int32_t rem = (int32_t)((int64_t)free_slack % (int64_t)(vis_cnt + 1u));
            int32_t lead = slot + ((rem > 0) ? 1 : 0);
            *out_lead = lead;
            *io_gap_budget += free_slack - lead - slot;
        }
        break;
    case GB_LAYOUT_JUSTIFY_START:
    case GB_LAYOUT_JUSTIFY_STRETCH:
    default:
        break;
    }
}

__attribute__((noinline)) static void
ly_layout_scroll_box(struct gb_layout_ctx *restrict ctx, const struct ly_cont_op *op, uint32_t u,
                     uint32_t cnt, bool unit_ch, bool rtl, enum gb_layout_align align_c,
                     int32_t iu0, int32_t iv0, int32_t avail_w, int32_t avail_h, int32_t col_gap,
                     int32_t row_gap, int32_t scale_120, struct gb_layout_phys_box pclip,
                     bool is_cold, bool snap_inline, uint32_t *snapped_acc)
{
    uint32_t uh = ly_op_handle(op);
    struct ly_css_ext *ce = (ctx->h_css_idx != nullptr && ctx->h_css_idx[uh] != LY_NO_U32)
                                ? &ctx->css_pool[ctx->h_css_idx[uh]]
                                : nullptr;
    bool horiz = ly_scroll_is_horiz(ce);
    int32_t main_gap = horiz ? col_gap : row_gap;
    int32_t avail_x = horiz ? avail_h : avail_w;

    int64_t total_main = 0;
    int32_t max_cross = 0;
    uint32_t vis_cnt = 0u;
    for (uint32_t i = 0u; i < cnt; ++i) {
        uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
        if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
            continue;
        }
        vis_cnt++;
        int32_t ml, mr, mt, mb;
        ly_child_margins_s(ctx, c, &ml, &mr, &mt, &mb);
        enum gb_layout_align eff_a = ly_child_align_s(ctx, c, align_c);
        if (horiz) {
            int32_t cw = ly_pref_w_s(ctx, c);
            int32_t av_ch = ly_max_i32(0, ly_sat_add_sp((int64_t)avail_h - (int64_t)mt, -mb));
            int32_t ch = ly_should_stretch_s(ctx, c, eff_a, true)
                             ? ly_min_i32(av_ch, ly_max_h_s(ctx, c))
                             : (((ctx->hot[c].flags & LY_FL_HAS_HFW) != 0u)
                                    ? ly_eval_hfw(ctx, c, cw, ctx->scratch_top)
                                    : ly_pref_h_s(ctx, c));
            total_main += (int64_t)cw + (int64_t)ml + (int64_t)mr;
            max_cross = ly_max_i32(max_cross, ly_max_i32(0, ly_sat_add_sp((int64_t)ch + mt, mb)));
        } else {
            int32_t av_cw = ly_max_i32(0, ly_sat_add_sp((int64_t)avail_w - (int64_t)ml, -mr));
            int32_t cw = ly_should_stretch_s(ctx, c, eff_a, false)
                             ? ly_min_i32(av_cw, ly_max_w_s(ctx, c))
                             : ly_pref_w_s(ctx, c);
            int32_t ch = ((ctx->hot[c].flags & LY_FL_HAS_HFW) != 0u)
                             ? ly_eval_hfw(ctx, c, cw, ctx->scratch_top)
                             : ly_pref_h_s(ctx, c);
            total_main += (int64_t)ch + (int64_t)mt + (int64_t)mb;
            max_cross = ly_max_i32(max_cross, ly_max_i32(0, ly_sat_add_sp((int64_t)cw + ml, mr)));
        }
    }
    if (vis_cnt > 1u) {
        total_main += (int64_t)(vis_cnt - 1u) * (int64_t)main_gap;
    }
    int32_t content_w = horiz ? ly_sat_add_sp(total_main, 0) : max_cross;
    int32_t content_h = horiz ? max_cross : ly_sat_add_sp(total_main, 0);

    int32_t eff_sx = 0, eff_sy = 0;
    if (ce != nullptr) {
        ce->scroll_max_x_sp = ((ce->css_flags & GB_LAYOUT_CSS_SCROLL_X) != 0u)
                                  ? ly_max_i32(0, content_w - avail_w)
                                  : 0;
        ce->scroll_max_y_sp = ((ce->css_flags & GB_LAYOUT_CSS_SCROLL_Y) != 0u)
                                  ? ly_max_i32(0, content_h - avail_h)
                                  : 0;
        eff_sx = ly_clamp_i32(ce->scroll_x_sp, 0, ce->scroll_max_x_sp);
        eff_sy = ly_clamp_i32(ce->scroll_y_sp, 0, ce->scroll_max_y_sp);
    }

    int64_t cur_m = 0;
    uint32_t vis_seen = 0u;
    uint32_t sh_s0 = 0u, sh_s1 = 0u;
    int32_t sh_du = 0, sh_dv = 0;
    for (uint32_t i = 0u; i < cnt; ++i) {
        uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
        const struct ly_hot_node *hc = &ctx->hot[c];
        if ((hc->flags & LY_FL_SPEC_VIS) == 0u) {
            if (sh_s0 < sh_s1) {
                ly_rigid_translate_slice(ctx, sh_s0, sh_s1, sh_du, sh_dv, scale_120, pclip,
                                         snap_inline, snapped_acc);
                sh_s0 = sh_s1 = 0u;
            }
            ctx->cur_state[c] = 0u;
            ly_hide_subtree(ctx, c, snap_inline, snapped_acc);
            continue;
        }
        int32_t ml, mr, mt, mb;
        ly_child_margins_s(ctx, c, &ml, &mr, &mt, &mb);
        enum gb_layout_align eff_a = ly_child_align_s(ctx, c, align_c);
        int32_t m0 = horiz ? ml : mt;
        int32_t m1 = horiz ? mr : mb;
        int32_t c0 = horiz ? mt : ml;
        int32_t c1 = horiz ? mb : mr;
        int32_t av_x_c = ly_max_i32(0, ly_sat_add_sp((int64_t)avail_x - (int64_t)c0, -c1));
        int32_t m_sz, c_sz;
        if (horiz) {
            m_sz = ly_pref_w_s(ctx, c);
            c_sz = (eff_a == GB_LAYOUT_ALIGN_STRETCH)
                       ? ly_min_i32(av_x_c, ly_max_h_s(ctx, c))
                       : (((hc->flags & LY_FL_HAS_HFW) != 0u)
                              ? ly_eval_hfw(ctx, c, m_sz, ctx->scratch_top)
                              : ly_pref_h_s(ctx, c));
        } else {
            c_sz = (eff_a == GB_LAYOUT_ALIGN_STRETCH) ? ly_min_i32(av_x_c, ly_max_w_s(ctx, c))
                                                      : ly_pref_w_s(ctx, c);
            m_sz = ((hc->flags & LY_FL_HAS_HFW) != 0u) ? ly_eval_hfw(ctx, c, c_sz, ctx->scratch_top)
                                                       : ly_pref_h_s(ctx, c);
        }
        int64_t ma = cur_m + (int64_t)m0;
        int64_t mb_e = ma + (int64_t)m_sz;
        vis_seen++;
        cur_m = mb_e + (int64_t)m1 + ((vis_seen < vis_cnt) ? (int64_t)main_gap : 0);

        if (rtl && horiz) {
            int64_t base_w = (int64_t)ly_max_i32(avail_w, content_w);
            int64_t ra = base_w - mb_e, rb = base_w - ma;
            ma = ra;
            mb_e = rb;
        }
        int32_t c_free = ly_max_i32(0, av_x_c - c_sz);
        int64_t c_off = (int64_t)c0 + (int64_t)((eff_a == GB_LAYOUT_ALIGN_CENTER) ? (c_free / 2)
                                                : (eff_a == GB_LAYOUT_ALIGN_END)  ? c_free
                                                                                  : 0);
        struct gb_layout_log_box nb;
        if (horiz) {
            int32_t nu0 = ly_sat_add_sp((int64_t)iu0 + ma, -(int64_t)eff_sx);
            int32_t nv0 = ly_sat_add_sp((int64_t)iv0 + c_off, -(int64_t)eff_sy);
            int32_t nu1 = ly_max_i32(nu0, ly_sat_add_sp((int64_t)iu0 + mb_e, -(int64_t)eff_sx));
            int32_t nv1 = ly_max_i32(
                nv0, ly_sat_add_sp((int64_t)iv0 + c_off + (int64_t)c_sz, -(int64_t)eff_sy));
            nb = (struct gb_layout_log_box){nu0, nv0, nu1, nv1};
        } else {
            int32_t nu0 = ly_sat_add_sp((int64_t)iu0 + c_off, -(int64_t)eff_sx);
            int32_t nv0 = ly_sat_add_sp((int64_t)iv0 + ma, -(int64_t)eff_sy);
            int32_t nu1 = ly_max_i32(
                nu0, ly_sat_add_sp((int64_t)iu0 + c_off + (int64_t)c_sz, -(int64_t)eff_sx));
            int32_t nv1 = ly_max_i32(nv0, ly_sat_add_sp((int64_t)iv0 + mb_e, -(int64_t)eff_sy));
            nb = (struct gb_layout_log_box){nu0, nv0, nu1, nv1};
        }
        bool c_cont = !unit_ch && ly_is_container_kind(ly_hot_kind(hc));
        uint32_t cr = c_cont ? ly_slot_rank(ctx, c) : LY_NO_U32;
        ly_place_or_coalesce_child(ctx, c, c_cont, cr, LY_ST_VIS, nb, scale_120, pclip, is_cold,
                                   snap_inline, &sh_s0, &sh_s1, &sh_du, &sh_dv, snapped_acc);
    }
    if (sh_s0 < sh_s1) {
        ly_rigid_translate_slice(ctx, sh_s0, sh_s1, sh_du, sh_dv, scale_120, pclip, snap_inline,
                                 snapped_acc);
    }
}

__attribute__((noinline)) static void
ly_layout_wrap_box(struct gb_layout_ctx *restrict ctx, const struct ly_cont_op *op, uint32_t u,
                   uint32_t cnt, bool unit_ch, bool horiz, bool rtl, enum gb_layout_align align_c,
                   enum gb_layout_justify just_m, enum gb_layout_justify align_content, int32_t iu0,
                   int32_t iv0, int32_t avail_w, int32_t avail_h, int32_t col_gap, int32_t row_gap,
                   int32_t scale_120, struct gb_layout_phys_box pclip, bool is_cold,
                   bool snap_inline, uint32_t *snapped_acc)
{
    int32_t avail_main = horiz ? avail_w : avail_h;
    int32_t avail_cross = horiz ? avail_h : avail_w;
    int32_t main_gap = horiz ? col_gap : row_gap;
    int32_t cross_gap = horiz ? row_gap : col_gap;

    /* Pass 1: count runs and total cross size (O(1) stack, arbitrary number of runs!) */
    uint32_t num_runs = 0u;
    int64_t total_cross = 0;
    {
        uint32_t i = 0u;
        while (i < cnt) {
            int64_t run_m = 0;
            int32_t run_x = 0;
            uint32_t run_c = 0u;
            while (i < cnt) {
                uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
                if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                    i++;
                    continue;
                }
                int32_t ml, mr, mt, mb;
                ly_child_margins_s(ctx, c, &ml, &mr, &mt, &mb);
                int64_t m_mar = horiz ? ((int64_t)ml + (int64_t)mr) : ((int64_t)mt + (int64_t)mb);
                int64_t x_mar = horiz ? ((int64_t)mt + (int64_t)mb) : ((int64_t)ml + (int64_t)mr);
                int32_t av_m_c = ly_max_i32(0, ly_sat_add_sp(horiz ? avail_w : avail_h, -m_mar));
                int32_t im = ly_min_i32(horiz ? ly_pref_w_s(ctx, c) : ly_pref_h_s(ctx, c), av_m_c);
                int64_t om = ((int64_t)im + m_mar > 0) ? ((int64_t)im + m_mar) : 0;
                int32_t ix = horiz ? (((ctx->hot[c].flags & LY_FL_HAS_HFW) != 0u)
                                          ? ly_eval_hfw(ctx, c, im, ctx->scratch_top)
                                          : ly_pref_h_s(ctx, c))
                                   : ly_pref_w_s(ctx, c);
                int32_t ox = ly_max_i32(0, ly_sat_add_sp(ix, x_mar));
                int64_t add_m = (run_c > 0u) ? ((int64_t)main_gap + om) : om;
                if (run_c > 0u && run_m + add_m > (int64_t)avail_main) {
                    break;
                }
                run_m += add_m;
                if (ox > run_x) {
                    run_x = ox;
                }
                run_c++;
                i++;
            }
            if (run_c > 0u) {
                total_cross += run_x;
                num_runs++;
            }
        }
    }
    if (num_runs == 0u) {
        for (uint32_t i = 0u; i < cnt; ++i) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            ly_hide_subtree(ctx, c, snap_inline, snapped_acc);
        }
        return;
    }

    int64_t need_cg64 = (num_runs > 1u) ? (int64_t)(num_runs - 1u) * (int64_t)cross_gap : 0;
    int32_t need_cg = (need_cg64 > (int64_t)LY_INF_SP) ? LY_INF_SP : (int32_t)need_cg64;
    int32_t tot_x_i32 = (total_cross > (int64_t)LY_INF_SP) ? LY_INF_SP : (int32_t)total_cross;
    int32_t cg_budget = ly_min_i32(need_cg, ly_max_i32(0, avail_cross - tot_x_i32));
    int32_t free_x = ly_max_i32(0, avail_cross - tot_x_i32 - cg_budget);

    int32_t cur_x = 0;
    int32_t stretch_base = 0, stretch_rem = 0;
    if (align_content == GB_LAYOUT_JUSTIFY_STRETCH) {
        stretch_base = (int32_t)((int64_t)free_x / (int64_t)num_runs);
        stretch_rem = (int32_t)((int64_t)free_x % (int64_t)num_runs);
    } else {
        ly_distribute_justify(align_content, free_x, num_runs, &cur_x, &cg_budget);
    }
    int32_t cg_base = (num_runs > 1u) ? (int32_t)((uint32_t)cg_budget / (num_runs - 1u)) : 0;
    int32_t cg_rem = (num_runs > 1u) ? (int32_t)((uint32_t)cg_budget % (num_runs - 1u)) : 0;

    /* Pass 2: emit each run applying justify_main + align_self + margins */
    uint32_t sh_s0 = 0u, sh_s1 = 0u;
    int32_t sh_du = 0, sh_dv = 0;
    uint32_t i = 0u, run_idx = 0u;
    while (i < cnt) {
        uint32_t run_start = i;
        int64_t run_m = 0;
        int32_t run_x = 0;
        uint32_t run_c = 0u;
        while (i < cnt) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                if (sh_s0 < sh_s1) {
                    ly_rigid_translate_slice(ctx, sh_s0, sh_s1, sh_du, sh_dv, scale_120, pclip,
                                             snap_inline, snapped_acc);
                    sh_s0 = sh_s1 = 0u;
                }
                ly_hide_subtree(ctx, c, snap_inline, snapped_acc);
                i++;
                continue;
            }
            int32_t ml, mr, mt, mb;
            ly_child_margins_s(ctx, c, &ml, &mr, &mt, &mb);
            int64_t m_mar = horiz ? ((int64_t)ml + (int64_t)mr) : ((int64_t)mt + (int64_t)mb);
            int64_t x_mar = horiz ? ((int64_t)mt + (int64_t)mb) : ((int64_t)ml + (int64_t)mr);
            int32_t av_m_c = ly_max_i32(0, ly_sat_add_sp(horiz ? avail_w : avail_h, -m_mar));
            int32_t im = ly_min_i32(horiz ? ly_pref_w_s(ctx, c) : ly_pref_h_s(ctx, c), av_m_c);
            int64_t om = ((int64_t)im + m_mar > 0) ? ((int64_t)im + m_mar) : 0;
            int32_t ix = horiz ? (((ctx->hot[c].flags & LY_FL_HAS_HFW) != 0u)
                                      ? ly_eval_hfw(ctx, c, im, ctx->scratch_top)
                                      : ly_pref_h_s(ctx, c))
                               : ly_pref_w_s(ctx, c);
            int32_t ox = ly_max_i32(0, ly_sat_add_sp(ix, x_mar));
            int64_t add_m = (run_c > 0u) ? ((int64_t)main_gap + om) : om;
            if (run_c > 0u && run_m + add_m > (int64_t)avail_main) {
                break;
            }
            run_m += add_m;
            if (ox > run_x) {
                run_x = ox;
            }
            run_c++;
            i++;
        }
        if (run_c == 0u) {
            break;
        }
        int32_t run_x_eff =
            ly_sat_add_sp((int64_t)run_x + stretch_base, ((int32_t)run_idx < stretch_rem) ? 1 : 0);
        if ((int64_t)cur_x + run_x_eff > (int64_t)avail_cross) {
            run_x_eff = ly_max_i32(0, avail_cross - cur_x);
        }

        int64_t run_gaps64 = (run_c > 1u) ? (int64_t)(run_c - 1u) * (int64_t)main_gap : 0;
        int32_t run_gaps = (run_gaps64 > (int64_t)LY_INF_SP) ? LY_INF_SP : (int32_t)run_gaps64;
        int32_t run_m32 = (run_m > (int64_t)LY_INF_SP) ? LY_INF_SP : (int32_t)run_m;
        int32_t free_m = ly_max_i32(0, avail_main - run_m32);
        int32_t cur_m_init = 0, mg_budget = run_gaps;
        ly_distribute_justify(just_m, free_m, run_c, &cur_m_init, &mg_budget);
        int64_t cur_m = cur_m_init;
        int32_t mg_base = (run_c > 1u) ? (int32_t)((uint32_t)mg_budget / (run_c - 1u)) : main_gap;
        int32_t mg_rem = (run_c > 1u) ? (int32_t)((uint32_t)mg_budget % (run_c - 1u)) : 0;

        uint32_t seen = 0u;
        for (uint32_t j = run_start; j < i; ++j) {
            uint32_t c = unit_ch ? (u + 1u + j) : ly_fch_get(ctx, op->ch_off + j);
            const struct ly_hot_node *hc = &ctx->hot[c];
            if ((hc->flags & LY_FL_SPEC_VIS) == 0u) {
                continue;
            }
            int32_t ml, mr, mt, mb;
            ly_child_margins_s(ctx, c, &ml, &mr, &mt, &mb);
            int32_t m0 = horiz ? ml : mt, m1 = horiz ? mr : mb;
            int32_t c0 = horiz ? mt : ml, c1 = horiz ? mb : mr;
            int32_t av_m_c =
                ly_max_i32(0, ly_sat_add_sp(horiz ? avail_w : avail_h, -((int64_t)m0 + m1)));
            int32_t im = ly_min_i32(horiz ? ly_pref_w_s(ctx, c) : ly_pref_h_s(ctx, c), av_m_c);
            int64_t ma = cur_m + (int64_t)m0;
            int64_t mb_e = ma + (int64_t)im;
            seen++;
            int32_t step_g = (seen < run_c) ? (mg_base + (((int32_t)seen <= mg_rem) ? 1 : 0)) : 0;
            cur_m = mb_e + (int64_t)m1 + (int64_t)step_g;
            if (rtl && horiz) {
                int64_t ra = (int64_t)avail_main - mb_e, rb = (int64_t)avail_main - ma;
                ma = ra;
                mb_e = rb;
            }
            enum gb_layout_align eff_a = ly_child_align_s(ctx, c, align_c);
            int32_t x_avail = ly_max_i32(0, ly_sat_add_sp(run_x_eff, -((int64_t)c0 + c1)));
            int32_t ix;
            if (eff_a == GB_LAYOUT_ALIGN_STRETCH) {
                ix = ly_min_i32(x_avail, horiz ? ly_max_h_s(ctx, c) : ly_max_w_s(ctx, c));
            } else {
                int32_t x_pref = horiz ? (((hc->flags & LY_FL_HAS_HFW) != 0u)
                                              ? ly_eval_hfw(ctx, c, im, ctx->scratch_top)
                                              : ly_pref_h_s(ctx, c))
                                       : ly_pref_w_s(ctx, c);
                ix = ly_min_i32(x_pref, x_avail);
            }
            int64_t c_off = (int64_t)cur_x + (int64_t)c0 +
                            (int64_t)((eff_a == GB_LAYOUT_ALIGN_CENTER) ? ((x_avail - ix) / 2)
                                      : (eff_a == GB_LAYOUT_ALIGN_END)  ? (x_avail - ix)
                                                                        : 0);
            struct gb_layout_log_box nb;
            if (horiz) {
                int32_t nu0 = ly_sat_add_sp(iu0, ma);
                int32_t nv0 = ly_sat_add_sp(iv0, c_off);
                int32_t nu1 = ly_max_i32(nu0, ly_sat_add_sp(iu0, mb_e));
                int32_t nv1 = ly_max_i32(nv0, ly_sat_add_sp((int64_t)iv0 + c_off, ix));
                nb = (struct gb_layout_log_box){nu0, nv0, nu1, nv1};
            } else {
                int32_t nu0 = ly_sat_add_sp(iu0, c_off);
                int32_t nv0 = ly_sat_add_sp(iv0, ma);
                int32_t nu1 = ly_max_i32(nu0, ly_sat_add_sp((int64_t)iu0 + c_off, ix));
                int32_t nv1 = ly_max_i32(nv0, ly_sat_add_sp(iv0, mb_e));
                nb = (struct gb_layout_log_box){nu0, nv0, nu1, nv1};
            }
            bool c_cont = !unit_ch && ly_is_container_kind(ly_hot_kind(hc));
            uint32_t cr = c_cont ? ly_slot_rank(ctx, c) : LY_NO_U32;
            ly_place_or_coalesce_child(ctx, c, c_cont, cr, LY_ST_VIS, nb, scale_120, pclip, is_cold,
                                       snap_inline, &sh_s0, &sh_s1, &sh_du, &sh_dv, snapped_acc);
        }
        run_idx++;
        if (run_idx < num_runs) {
            cur_x =
                ly_min_i32(avail_cross, ly_sat_add_sp((int64_t)cur_x + run_x_eff,
                                                      (int64_t)cg_base +
                                                          (((int32_t)run_idx <= cg_rem) ? 1 : 0)));
        }
    }
    if (sh_s0 < sh_s1) {
        ly_rigid_translate_slice(ctx, sh_s0, sh_s1, sh_du, sh_dv, scale_120, pclip, snap_inline,
                                 snapped_acc);
    }
}

__attribute__((noinline)) static void ly_layout_small_grow_hfw(
    struct gb_layout_ctx *restrict ctx, const struct ly_cont_op *op, uint32_t u, uint32_t cnt,
    bool unit_ch, bool horiz, enum gb_layout_align align_c, int32_t iu0, int32_t iv0,
    int32_t avail_w, int32_t avail_m, int32_t avail_x, int32_t gap, int32_t scale_120,
    struct gb_layout_phys_box pclip, bool is_cold, bool snap_inline, uint32_t *snapped_acc)
{
    const uint16_t *fch16 = (const uint16_t *)ctx->flat_children + op->ch_off;
    bool u_hfw = (ctx->hot[u].flags & LY_FL_HAS_HFW) != 0u;
    bool col_hfw = !horiz && u_hfw;
    bool row_hfw = horiz && u_hfw;
    uint32_t sh_s0 = 0u, sh_s1 = 0u;
    int32_t sh_du = 0, sh_dv = 0;

    if (avail_m <= 0 && !row_hfw) {
        GB_LAYOUT_NOVECTOR
        for (uint32_t i = 0u; i < cnt; ++i) {
            uint32_t c = unit_ch ? (u + 1u + i) : (uint32_t)fch16[i];
            const struct ly_hot_node *hc = &ctx->hot[c];
            if ((hc->flags & LY_FL_SPEC_VIS) == 0u) {
                if (sh_s0 < sh_s1) {
                    ly_rigid_translate_slice(ctx, sh_s0, sh_s1, sh_du, sh_dv, scale_120, pclip,
                                             snap_inline, snapped_acc);
                    sh_s0 = sh_s1 = 0u;
                }
                ctx->cur_state[c] = 0u;
                ly_hide_subtree(ctx, c, snap_inline, snapped_acc);
                continue;
            }
            int32_t c_sz =
                (align_c == GB_LAYOUT_ALIGN_STRETCH)
                    ? ly_min_i32(avail_x, horiz ? ly_max_h_s(ctx, c) : ly_max_w_s(ctx, c))
                    : ly_min_i32(horiz ? ly_pref_h_s(ctx, c) : ly_pref_w_s(ctx, c), avail_x);
            int32_t c_off = (align_c == GB_LAYOUT_ALIGN_CENTER) ? ((avail_x - c_sz) / 2)
                            : (align_c == GB_LAYOUT_ALIGN_END)  ? (avail_x - c_sz)
                                                                : 0;
            struct gb_layout_log_box nb =
                horiz ? (struct gb_layout_log_box){iu0, iv0 + c_off, iu0, iv0 + c_off + c_sz}
                      : (struct gb_layout_log_box){iu0 + c_off, iv0, iu0 + c_off + c_sz, iv0};
            bool c_cont = !unit_ch && ly_is_container_kind(ly_hot_kind(hc));
            uint32_t cr = c_cont ? (uint32_t)((const uint16_t *)ctx->slot_cont_rank)[c] : LY_NO_U32;
            ly_place_or_coalesce_child(ctx, c, c_cont, cr, LY_ST_VIS, nb, scale_120, pclip, is_cold,
                                       snap_inline, &sh_s0, &sh_s1, &sh_du, &sh_dv, snapped_acc);
        }
        if (sh_s0 < sh_s1) {
            ly_rigid_translate_slice(ctx, sh_s0, sh_s1, sh_du, sh_dv, scale_120, pclip, snap_inline,
                                     snapped_acc);
        }
        return;
    }

    uint32_t cs_v[8], sw_v[8], gw_v[8], vcnt = 0u, n_sw0 = 0u, last_sw0 = 0u, n_gw = 0u,
                                        last_gw = 0u;
    int32_t sz_v[8], mn_v[8], mx_v[8];
    int64_t sum_pref = 0, room_t0 = 0, room_all = 0, room_grow_all = 0;
    uint64_t sum_grow = 0u;
    GB_LAYOUT_NOVECTOR
    for (uint32_t i = 0u; i < cnt; ++i) {
        uint32_t c = unit_ch ? (u + 1u + i) : (uint32_t)fch16[i];
        const struct ly_hot_node *hc = &ctx->hot[c];
        if ((hc->flags & LY_FL_SPEC_VIS) == 0u) {
            if (sh_s0 < sh_s1) {
                ly_rigid_translate_slice(ctx, sh_s0, sh_s1, sh_du, sh_dv, scale_120, pclip,
                                         snap_inline, snapped_acc);
                sh_s0 = sh_s1 = 0u;
            }
            ctx->cur_state[c] = 0u;
            ly_hide_subtree(ctx, c, snap_inline, snapped_acc);
            continue;
        }
        int32_t p, m, mx;
        if (__builtin_expect(col_hfw && (hc->flags & LY_FL_HAS_HFW) != 0u, 0)) {
            int32_t cw = (align_c == GB_LAYOUT_ALIGN_STRETCH)
                             ? ly_min_i32(avail_w, ly_max_w_s(ctx, c))
                             : ly_min_i32(ly_pref_w_s(ctx, c), avail_w);
            p = ly_eval_hfw(ctx, c, cw, ctx->scratch_top);
            m = ly_min_i32(ly_min_h_s(ctx, c), p);
            mx = ly_max_h_s(ctx, c);
        } else if (__builtin_expect((hc->meta & LY_META_HAS_WIDE) == 0u, 1)) {
            p = (int32_t)(horiz ? hc->pref_w : hc->pref_h) * GB_LAYOUT_SP_PER_LPX;
            m = (int32_t)(horiz ? hc->min_w : hc->min_h) * GB_LAYOUT_SP_PER_LPX;
            uint16_t ux = horiz ? hc->max_w : hc->max_h;
            mx = (ux == LY_LPX16_INF) ? LY_INF_SP : ((int32_t)ux * GB_LAYOUT_SP_PER_LPX);
        } else {
            p = horiz ? ly_pref_w_s(ctx, c) : ly_pref_h_s(ctx, c);
            m = horiz ? ly_min_w_s(ctx, c) : ly_min_h_s(ctx, c);
            mx = horiz ? ly_max_w_s(ctx, c) : ly_max_h_s(ctx, c);
        }
        uint32_t w = (p > m && hc->shrink_enc != 0u) ? ly_shrink_q8_s(ctx, c) : 0u;
        uint32_t gw = (p < mx && hc->grow_enc != 0u) ? ly_grow_q8_s(ctx, c) : 0u;
        cs_v[vcnt] = c;
        sz_v[vcnt] = p;
        mn_v[vcnt] = m;
        mx_v[vcnt] = mx;
        sw_v[vcnt] = w;
        gw_v[vcnt] = gw;
        sum_pref += p;
        if (p > m) {
            room_all += (p - m);
            if (w > 0u) {
                room_t0 += (p - m);
                n_sw0++;
                last_sw0 = vcnt;
            }
        }
        if (gw > 0u) {
            int64_t gr = (mx >= LY_INF_SP) ? (int64_t)LY_INF_SP : (int64_t)(mx - p);
            room_grow_all = (room_grow_all + gr >= (int64_t)LY_INF_SP) ? (int64_t)LY_INF_SP
                                                                       : (room_grow_all + gr);
            sum_grow += gw;
            n_gw++;
            last_gw = vcnt;
        }
        vcnt++;
    }
    if (vcnt == 0u) {
        if (sh_s0 < sh_s1) {
            ly_rigid_translate_slice(ctx, sh_s0, sh_s1, sh_du, sh_dv, scale_120, pclip, snap_inline,
                                     snapped_acc);
        }
        return;
    }
    int64_t need_gaps64 = (vcnt > 1u) ? (int64_t)(vcnt - 1u) * (int64_t)gap : 0;
    int32_t need_gaps = (need_gaps64 > (int64_t)LY_INF_SP) ? LY_INF_SP : (int32_t)need_gaps64;
    int64_t req = sum_pref + need_gaps;
    if ((int64_t)avail_m > req && sum_grow > 0u) {
        int64_t rem_slack = (int64_t)avail_m - req;
        if (rem_slack >= room_grow_all) {
            for (uint32_t j = 0u; j < vcnt; ++j) {
                if (gw_v[j] > 0u) {
                    sz_v[j] = mx_v[j];
                }
            }
            sum_pref += room_grow_all;
        } else if (n_gw == 1u) {
            sz_v[last_gw] += (int32_t)rem_slack;
            sum_pref += rem_slack;
        } else {
            for (uint32_t pass = 0u; pass < vcnt && rem_slack > 0 && sum_grow > 0u; ++pass) {
                uint64_t next_grow = 0u, rem_w = sum_grow;
                bool any_clamped = false;
                for (uint32_t j = 0u; j < vcnt; ++j) {
                    uint32_t gw = gw_v[j];
                    if (gw == 0u || sz_v[j] >= mx_v[j]) {
                        continue;
                    }
                    int64_t share =
                        (gw == rem_w) ? rem_slack : ((rem_slack * (int64_t)gw) / (int64_t)rem_w);
                    int64_t room = (int64_t)mx_v[j] - (int64_t)sz_v[j];
                    if (share >= room) {
                        sz_v[j] = mx_v[j];
                        sum_pref += room;
                        rem_slack -= room;
                        any_clamped = true;
                    } else {
                        sz_v[j] += (int32_t)share;
                        sum_pref += share;
                        rem_slack -= share;
                        next_grow += gw;
                    }
                    rem_w -= gw;
                    if (rem_w == 0u) {
                        break;
                    }
                }
                sum_grow = next_grow;
                if (!any_clamped) {
                    break;
                }
            }
        }
    } else if ((int64_t)avail_m < req) {
        int64_t deficit = req - (int64_t)avail_m;
        if (deficit >= room_all) {
            for (uint32_t j = 0u; j < vcnt; ++j) {
                sz_v[j] = mn_v[j];
            }
            sum_pref -= room_all;
        } else if (n_sw0 == 1u && deficit <= room_t0) {
            sz_v[last_sw0] -= (int32_t)deficit;
            sum_pref -= deficit;
        } else {
            for (int tier = 0; tier < 2 && deficit > 0; ++tier) {
                for (uint32_t iter = 0u; iter < vcnt && deficit > 0; ++iter) {
                    uint64_t rem_sw = 0u;
                    for (uint32_t j = 0u; j < vcnt; ++j) {
                        if (sz_v[j] > mn_v[j]) {
                            rem_sw += (tier == 0) ? sw_v[j] : 256u;
                        }
                    }
                    if (rem_sw == 0u) {
                        break;
                    }
                    bool any_clamped = false;
                    int64_t pass_def = deficit;
                    for (uint32_t j = 0u; j < vcnt && deficit > 0 && rem_sw > 0u; ++j) {
                        int32_t room = sz_v[j] - mn_v[j];
                        if (room <= 0) {
                            continue;
                        }
                        uint32_t sw = (tier == 0) ? sw_v[j] : 256u;
                        if (sw == 0u) {
                            continue;
                        }
                        int64_t cut = (sw == rem_sw)
                                          ? pass_def
                                          : ((pass_def * (int64_t)sw + (int64_t)rem_sw - 1) /
                                             (int64_t)rem_sw);
                        if (cut >= room) {
                            cut = room;
                            any_clamped = true;
                        }
                        if (cut > deficit) {
                            cut = deficit;
                        }
                        sz_v[j] -= (int32_t)cut;
                        sum_pref -= cut;
                        deficit -= cut;
                        pass_def -= cut;
                        rem_sw -= sw;
                    }
                    if (!any_clamped) {
                        break;
                    }
                }
            }
        }
        if (sum_pref > (int64_t)avail_m) {
            int64_t rem_av = avail_m, rem_c = sum_pref;
            sum_pref = 0;
            for (uint32_t j = 0u; j < vcnt; ++j) {
                if (sz_v[j] <= 0 || rem_c <= 0) {
                    sz_v[j] = 0;
                    continue;
                }
                int32_t sc = (sz_v[j] == rem_c) ? (int32_t)rem_av
                                                : (int32_t)((rem_av * (int64_t)sz_v[j]) / rem_c);
                rem_c -= sz_v[j];
                rem_av -= sc;
                sz_v[j] = sc;
                sum_pref += sc;
            }
        }
    }
    int32_t tot_gap = ly_min_i32(need_gaps, ly_max_i32(0, (int32_t)((int64_t)avail_m - sum_pref)));
    bool std_gap = (tot_gap == need_gaps);
    int32_t g_bas = (!std_gap && vcnt > 1u) ? (int32_t)((uint32_t)tot_gap / (vcnt - 1u)) : gap;
    int32_t g_rem = (!std_gap && vcnt > 1u) ? (int32_t)((uint32_t)tot_gap % (vcnt - 1u)) : 0;
    int32_t cur_m = 0;
    GB_LAYOUT_NOVECTOR
    for (uint32_t j = 0u; j < vcnt; ++j) {
        uint32_t c = cs_v[j];
        const struct ly_hot_node *hc = &ctx->hot[c];
        int32_t ma = ly_min_i32(avail_m, cur_m);
        int32_t mb = ly_clamp_i32(ly_sat_add_sp(cur_m, sz_v[j]), ma, avail_m);
        int32_t c_sz;
        if (align_c == GB_LAYOUT_ALIGN_STRETCH) {
            c_sz = ly_min_i32(avail_x, horiz ? ly_max_h_s(ctx, c) : ly_max_w_s(ctx, c));
        } else if (__builtin_expect(row_hfw && (hc->flags & LY_FL_HAS_HFW) != 0u, 0)) {
            c_sz = ly_min_i32(ly_eval_hfw(ctx, c, mb - ma, ctx->scratch_top), avail_x);
        } else {
            c_sz = ly_min_i32(horiz ? ly_pref_h_s(ctx, c) : ly_pref_w_s(ctx, c), avail_x);
        }
        int32_t c_off = (align_c == GB_LAYOUT_ALIGN_CENTER) ? ((avail_x - c_sz) / 2)
                        : (align_c == GB_LAYOUT_ALIGN_END)  ? (avail_x - c_sz)
                                                            : 0;
        struct gb_layout_log_box nb =
            horiz ? (struct gb_layout_log_box){iu0 + ma, iv0 + c_off, iu0 + mb, iv0 + c_off + c_sz}
                  : (struct gb_layout_log_box){iu0 + c_off, iv0 + ma, iu0 + c_off + c_sz, iv0 + mb};
        bool c_cont = !unit_ch && ly_is_container_kind(ly_hot_kind(hc));
        uint32_t cr = c_cont ? (uint32_t)((const uint16_t *)ctx->slot_cont_rank)[c] : LY_NO_U32;
        ly_place_or_coalesce_child(ctx, c, c_cont, cr, LY_ST_VIS, nb, scale_120, pclip, is_cold,
                                   snap_inline, &sh_s0, &sh_s1, &sh_du, &sh_dv, snapped_acc);
        cur_m = (j + 1u < vcnt)
                    ? ly_sat_add_sp(mb, std_gap ? gap
                                                : (g_bas + (((int32_t)(j + 1u) <= g_rem) ? 1 : 0)))
                    : mb;
    }
    if (sh_s0 < sh_s1) {
        ly_rigid_translate_slice(ctx, sh_s0, sh_s1, sh_du, sh_dv, scale_120, pclip, snap_inline,
                                 snapped_acc);
    }
}

/* ========================================================================== *
 * Sweep 2 Unified Sparse CSS / Multi-Track Grid / Exact-f64 Placement        *
 * ========================================================================== */

static void ly_sync_subtree_shift_f64(struct gb_layout_ctx *ctx, uint32_t s0, uint32_t s1,
                                      double dx, double dy)
{
    if (ctx->ext_state == nullptr || ctx->ext_state->active_len_count == 0u) {
        return;
    }
    for (uint32_t s = s0; s < s1; ++s) {
        if ((ctx->cur_state[s] & LY_ST_VIS) == 0u) {
            continue;
        }
        struct ly_css_len_ext *le = ly_css_len_get_s(ctx, s);
        if (le != nullptr && le->has_res_box) {
            le->res_x += dx;
            le->res_y += dy;
        }
    }
}

static void ly_sync_one_f64_from_log_box(struct gb_layout_ctx *ctx, uint32_t c, double inner_w,
                                         double inner_h)
{
    if (ctx->ext_state == nullptr || ctx->ext_state->active_len_count == 0u) {
        return;
    }
    uint32_t ch = ly_slot_h(ctx, c);
    struct ly_css_len_ext *le = ly_css_len_get_h(ctx, ch);
    if (le == nullptr) {
        return;
    }
    if ((ctx->cur_state[c] & LY_ST_VIS) == 0u) {
        le->has_res_box = false;
        return;
    }
    struct gb_layout_log_box lb = ctx->log_box[c];
    le->res_x = (double)lb.u0 / 120.0;
    le->res_y = (double)lb.v0 / 120.0;
    le->res_w = fmax(0.0, (double)((int64_t)lb.u1 - (int64_t)lb.u0) / 120.0);
    le->res_h = fmax(0.0, (double)((int64_t)lb.v1 - (int64_t)lb.v0) / 120.0);
    if (ly_css_resolve_spacing(le, inner_w, inner_h, le->res_pad, le->res_mar, le->res_gap) != 0) {
        memset(le->res_pad, 0, sizeof(le->res_pad));
        memset(le->res_mar, 0, sizeof(le->res_mar));
        memset(le->res_gap, 0, sizeof(le->res_gap));
    }
    le->has_res_box = true;
    if (!ly_is_container_kind(ly_hot_kind(&ctx->hot[c]))) {
        if (le->measure_f64_fn != nullptr) {
            struct gb_layout_measure_f64_out mf = {0};
            ly_measure_leaf_f64(ctx, ch, c, fmax(0.0, le->res_w - le->res_pad[3] - le->res_pad[1]),
                                HUGE_VAL, &mf);
            le->res_base_x = le->res_pad[3] + mf.baseline_x;
            le->res_base_y = le->res_pad[0] + mf.baseline_y;
            le->has_res_base = mf.has_baseline;
        } else {
            le->res_base_x = le->res_pad[3] + le->intr_base_x;
            le->res_base_y = le->res_pad[0] + le->intr_base_y;
            le->has_res_base = le->has_intr_base;
        }
    }
}

static void ly_sync_children_f64_from_log_box(struct gb_layout_ctx *ctx,
                                              const struct ly_cont_op *op, uint32_t u, uint32_t cnt,
                                              bool unit_ch, double inner_w, double inner_h)
{
    if (ctx->ext_state == nullptr || ctx->ext_state->active_len_count == 0u) {
        return;
    }
    for (uint32_t i = 0u; i < cnt; ++i) {
        uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
        ly_sync_one_f64_from_log_box(ctx, c, inner_w, inner_h);
    }
}

static void ly_place_child_css_f64(struct gb_layout_ctx *restrict ctx, uint32_t c, double cx,
                                   double cy, double cw, double ch, const double cpad[4],
                                   const double cmar[4], const double cgap[2], double base_x,
                                   double base_y, bool has_base, int32_t scale_120,
                                   struct gb_layout_phys_box pclip, bool is_cold, bool snap_inline,
                                   uint32_t *snapped_acc)
{
    uint32_t ch_h = ly_slot_h(ctx, c);
    double ex = 0.0, ey = 0.0;
    int er = ly_f64_number((long double)cx + (long double)cw, &ex);
    if (er == 0) {
        er = ly_f64_number((long double)cy + (long double)ch, &ey);
    }
    if (er != 0) {
        ly_set_solve_error(ctx, er, ch_h);
        return;
    }
    struct ly_css_len_ext *cle = ly_css_len_get_h(ctx, ch_h);
    bool c_cont = ly_is_container_kind(ly_hot_kind(&ctx->hot[c]));
    uint32_t cr = c_cont ? ly_slot_rank(ctx, c) : LY_NO_U32;
    bool was_vis = (ctx->cur_state[c] & LY_ST_VIS) != 0u;
    bool can_skip = false;
    double dx = 0.0, dy = 0.0;
    if (!is_cold && c_cont && cr != LY_NO_U32 && was_vis && cle != nullptr && cle->has_res_box &&
        !ly_bit_test(ctx->dirty_layout_rank, cr) && cle->res_w == cw && cle->res_h == ch &&
        memcmp(cle->res_pad, cpad, 4u * sizeof(double)) == 0 &&
        memcmp(cle->res_gap, cgap, 2u * sizeof(double)) == 0) {
        dx = cx - cle->res_x;
        dy = cy - cle->res_y;
        can_skip = true;
    }

    struct gb_layout_log_box nb = {
        .u0 = ly_f64_to_sp120(cx),
        .v0 = ly_f64_to_sp120(cy),
        .u1 = ly_f64_to_sp120(ex),
        .v1 = ly_f64_to_sp120(ey),
    };
    if (nb.u1 < nb.u0) {
        nb.u1 = nb.u0;
    }
    if (nb.v1 < nb.v0) {
        nb.v1 = nb.v0;
    }
    if (cle != nullptr) {
        cle->res_x = cx;
        cle->res_y = cy;
        cle->res_w = cw;
        cle->res_h = ch;
        memcpy(cle->res_pad, cpad, 4u * sizeof(double));
        memcpy(cle->res_mar, cmar, 4u * sizeof(double));
        memcpy(cle->res_gap, cgap, 2u * sizeof(double));
        cle->res_base_x = base_x;
        cle->res_base_y = base_y;
        cle->has_res_base = has_base;
        cle->has_res_box = true;
    }
    if (has_base) {
        ly_set_ascent_sp(ctx, ch_h, c, ly_f64_to_sp120(base_y));
    }

    if (can_skip) {
        struct gb_layout_log_box ob = ctx->log_box[c];
        int32_t du = nb.u0 - ob.u0, dv = nb.v0 - ob.v0;
        if (dx != 0.0 || dy != 0.0) {
            uint32_t end_s = ctx->ops[cr].subtree_end;
            ly_sync_subtree_shift_f64(ctx, c + 1u, end_s, dx, dy);
            ly_rigid_translate_slice_raw(ctx, c, end_s, du, dv, scale_120, pclip, snap_inline,
                                         false, snapped_acc);
        } else if (snap_inline && !ly_clip_unchanged_at(ctx, c, pclip)) {
            uint32_t end_s = ctx->ops[cr].subtree_end;
            ly_rigid_translate_slice_raw(ctx, c, end_s, 0, 0, scale_120, pclip, true, false,
                                         snapped_acc);
        }
        return;
    }

    ctx->cur_state[c] = LY_ST_VIS;
    ctx->log_box[c] = nb;
    if (snap_inline) {
        ly_snap_and_finish_one(ctx, c, scale_120, pclip, true);
        (*snapped_acc)++;
    }
    if (c_cont && cr != LY_NO_U32) {
        ly_bit_set(ctx->dirty_layout_rank, cr);
    }
}

static inline void ly_distribute_justify_f64(enum gb_layout_justify just, double rem, double gap,
                                             uint32_t vis_cnt, double *out_start, double *out_step)
{
    *out_start = 0.0;
    *out_step = gap;
    if (vis_cnt == 0u) {
        return;
    }
    if (rem < 0.0) {
        if (just == GB_LAYOUT_JUSTIFY_END) {
            *out_start = rem;
        } else if (just == GB_LAYOUT_JUSTIFY_CENTER) {
            *out_start = rem * 0.5;
        }
        return;
    }
    if (rem == 0.0) {
        return;
    }
    switch (just) {
    case GB_LAYOUT_JUSTIFY_END:
        *out_start = rem;
        break;
    case GB_LAYOUT_JUSTIFY_CENTER:
        *out_start = rem * 0.5;
        break;
    case GB_LAYOUT_JUSTIFY_SPACE_BETWEEN:
        if (vis_cnt > 1u) {
            *out_step = gap + rem / (double)(vis_cnt - 1u);
        }
        break;
    case GB_LAYOUT_JUSTIFY_SPACE_AROUND:
        if (vis_cnt == 1u) {
            *out_start = rem * 0.5;
        } else {
            *out_start = rem / (double)(2u * vis_cnt);
            *out_step = gap + rem / (double)vis_cnt;
        }
        break;
    case GB_LAYOUT_JUSTIFY_SPACE_EVENLY:
        *out_start = rem / (double)(vis_cnt + 1u);
        *out_step = gap + rem / (double)(vis_cnt + 1u);
        break;
    case GB_LAYOUT_JUSTIFY_START:
    case GB_LAYOUT_JUSTIFY_STRETCH:
    default:
        break;
    }
}

__attribute__((noinline)) static void ly_layout_op_css_f64(struct gb_layout_ctx *restrict ctx,
                                                           uint32_t r, int32_t scale_120,
                                                           struct gb_layout_phys_box surf_clip,
                                                           bool is_cold, bool snap_inline,
                                                           uint32_t *snapped_acc)
{
    struct ly_cont_op *op = &ctx->ops[r];
    uint32_t u = op->slot, uh = ly_op_handle(op), cnt = ly_op_cnt(op);
    if (cnt == 0u) {
        return;
    }
    bool unit_ch = (ly_op_flags(op) & LY_OPF_UNIT_CH) != 0u;
    bool rtl = (ly_op_flags(op) & LY_OPF_RTL) != 0u;
    enum gb_layout_axis ax = ly_op_axis(op);
    enum gb_layout_align align_c = ly_op_align(op);
    enum gb_layout_justify just_m = ly_op_just_full(ctx, op);
    struct ly_css_ext *ce_u = (ctx->h_css_idx != nullptr && ctx->h_css_idx[uh] != LY_NO_U32)
                                  ? &ctx->css_pool[ctx->h_css_idx[uh]]
                                  : nullptr;
    struct ly_css_len_ext *le_u = ly_css_len_get_h(ctx, uh);
    const struct ly_grid_ext *ge_u = ly_grid_get_h(ctx, uh);
    uint16_t fl_u = (ce_u != nullptr) ? ce_u->css_flags : 0u;
    enum gb_layout_justify align_content =
        (ce_u != nullptr) ? (enum gb_layout_justify)ce_u->align_content : GB_LAYOUT_JUSTIFY_START;
    struct gb_layout_phys_box pclip =
        snap_inline ? ly_container_child_clip_s(ctx, u, scale_120, surf_clip) : surf_clip;

    /* Parent border box, resolved padding & gaps */
    double ux = 0.0, uy = 0.0, uw = 0.0, uh_d = 0.0;
    double upad[4] = {0}, ugap[2] = {0};
    if (le_u != nullptr && le_u->has_res_box) {
        ux = le_u->res_x;
        uy = le_u->res_y;
        uw = le_u->res_w;
        uh_d = le_u->res_h;
        memcpy(upad, le_u->res_pad, sizeof(upad));
        memcpy(ugap, le_u->res_gap, sizeof(ugap));
    } else {
        struct gb_layout_log_box pb = ctx->log_box[u];
        ux = (double)pb.u0 / 120.0;
        uy = (double)pb.v0 / 120.0;
        uw = (double)((int64_t)pb.u1 - (int64_t)pb.u0) / 120.0;
        uh_d = (double)((int64_t)pb.v1 - (int64_t)pb.v0) / 120.0;
        int32_t pl, pr, pt, pb_i, gp, cg, rg;
        ly_op_spacings(ctx, op, &pl, &pr, &pt, &pb_i, &gp);
        ly_op_gaps(ctx, op, gp, &cg, &rg);
        upad[0] = (double)pt / 120.0;
        upad[1] = (double)pr / 120.0;
        upad[2] = (double)pb_i / 120.0;
        upad[3] = (double)pl / 120.0;
        ugap[0] = (double)cg / 120.0;
        ugap[1] = (double)rg / 120.0;
    }
    double inner_w = fmax(0.0, uw - upad[3] - upad[1]);
    double inner_h = fmax(0.0, uh_d - upad[0] - upad[2]);
    double iu0 = ux + upad[3], iv0 = uy + upad[0];
    bool is_scroll = (ax == GB_LAYOUT_AXIS_SCROLL);

    /* Per-child working storage in ext_state->tmp_d (18 doubles/child + grid arrays) */
    uint32_t grid_cols = 0u, grid_rows = 0u;
    if (ax == GB_LAYOUT_AXIS_GRID) {
        grid_cols = (ge_u != nullptr)
                        ? (ge_u->col_count ? (uint32_t)ge_u->col_count
                                           : (ge_u->grid_cols ? (uint32_t)ge_u->grid_cols : 1u))
                        : (op->grid_cols ? (uint32_t)op->grid_cols : 1u);
        uint32_t vn = 0u;
        for (uint32_t i = 0u; i < cnt; ++i) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) != 0u) {
                vn++;
            }
        }
        uint32_t exp_r = (ge_u != nullptr) ? (ge_u->row_count ? (uint32_t)ge_u->row_count
                                                              : (uint32_t)ge_u->grid_rows)
                                           : 0u;
        uint32_t need_r = (vn > 0u) ? ((vn - 1u) / grid_cols + 1u) : 0u;
        grid_rows = (exp_r > need_r) ? exp_r : need_r;
    }

    /* Per-child working arrays reside in es->tmp_d (exclusively owned by this function;
     * ly_eval_hfw_f64 / ly_grid_resolve_tracks_f64 / ly_css_flex_alloc carve from es->hfw_buf). */
    uint32_t stride = 23u;
    uint32_t grid_extra = (ax == GB_LAYOUT_AXIS_GRID) ? (grid_cols * 5u + grid_rows * 7u) : 0u;
    uint32_t need_d = cnt * stride + grid_extra;
    double *buf = ly_ext_ensure_tmp_d(ctx, need_d);
    uint32_t *flags_u32 = ly_ext_ensure_tmp_u32(ctx, cnt);
    if (buf == nullptr || flags_u32 == nullptr) {
        ly_set_solve_error(ctx, ly_alloc_err_code(ctx), uh);
        return;
    }

    /* Layout of buf:
     * [0*cnt]:  cw        [1*cnt]:  ch        [2*cnt]:  cx        [3*cnt]:  cy
     * [4*cnt]:  pad0(T)   [5*cnt]:  pad1(R)   [6*cnt]:  pad2(B)   [7*cnt]:  pad3(L)
     * [8*cnt]:  mar0(T)   [9*cnt]:  mar1(R)   [10*cnt]: mar2(B)   [11*cnt]: mar3(L)
     * [12*cnt]: gap0(C)   [13*cnt]: gap1(R)   [14*cnt]: base_x    [15*cnt]: base_y
     * [16*cnt]: mn_m      [17*cnt]: pf_m      [18*cnt]: mx_m      [19*cnt]: gr_m
     * [20*cnt]: sh_m      [21*cnt]: out_m     [22*cnt]: nat_h
     * flags_u32[i]: bit0=vis, bit1=has_base, bit2=elidable, bits8..11=eff_align
     */
    double *a_cw = buf + 0u * cnt, *a_ch = buf + 1u * cnt;
    double *a_cx = buf + 2u * cnt, *a_cy = buf + 3u * cnt;
    double *a_p0 = buf + 4u * cnt, *a_p1 = buf + 5u * cnt, *a_p2 = buf + 6u * cnt,
           *a_p3 = buf + 7u * cnt;
    double *a_m0 = buf + 8u * cnt, *a_m1 = buf + 9u * cnt, *a_m2 = buf + 10u * cnt,
           *a_m3 = buf + 11u * cnt;
    double *a_g0 = buf + 12u * cnt, *a_g1 = buf + 13u * cnt;
    double *a_bx = buf + 14u * cnt, *a_by = buf + 15u * cnt;
    double *a_mn = buf + 16u * cnt, *a_pf = buf + 17u * cnt, *a_mx = buf + 18u * cnt;
    double *a_gr = buf + 19u * cnt, *a_sh = buf + 20u * cnt, *a_om = buf + 21u * cnt;
    double *a_nh = buf + 22u * cnt;
    memset(flags_u32, 0, (size_t)cnt * sizeof(uint32_t));

    /* ---- 1. GRID ---- */
    if (ax == GB_LAYOUT_AXIS_GRID) {
        double *gbase = buf + cnt * stride;
        double *cmin = gbase, *cpref = cmin + grid_cols, *cmax = cpref + grid_cols;
        double *csz = cmax + grid_cols, *coff = csz + grid_cols;
        double *rmin = coff + grid_cols, *rpref = rmin + grid_rows, *rmax = rpref + grid_rows;
        double *rsz = rmax + grid_rows, *roff = rsz + grid_rows;
        double *rasc = roff + grid_rows, *rdesc = rasc + grid_rows;
        for (uint32_t k = 0u; k < grid_extra; ++k) {
            gbase[k] = 0.0;
        }
        uint32_t vi = 0u;
        for (uint32_t i = 0u; i < cnt; ++i) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                ly_hide_subtree(ctx, c, snap_inline, snapped_acc);
                continue;
            }
            uint32_t ci = vi % grid_cols;
            vi++;
            uint32_t ch_h = ly_slot_h(ctx, c);
            struct ly_css_len_ext ctmp;
            const struct ly_css_len_ext *cle = ly_css_get_or_synth_len(ctx, ch_h, c, &ctmp);
            double cpad[4], cmar[4], cgap[2];
            int er = ly_css_resolve_spacing(cle, inner_w, inner_h, cpad, cmar, cgap);
            if (er != 0) {
                ly_set_solve_error(ctx, er, ch_h);
                return;
            }
            double mn = 0.0, pf = 0.0, mx = 0.0, cmx = 0.0;
            er = ly_css_child_contrib(ctx, ch_h, c, 0u, 0u, inner_w, inner_h, cpad, &mn, &pf, &mx,
                                      &cmx);
            if (er != 0) {
                ly_set_solve_error(ctx, er, ch_h);
                return;
            }
            long double mx_mar = (long double)cmar[3] + (long double)cmar[1];
            double vmin = 0.0, vpref = 0.0, vmax = 0.0;
            er = ly_f64_number(fmaxl(0.0L, (long double)mn + mx_mar), &vmin);
            if (er == 0) {
                er = ly_f64_number(fmaxl(0.0L, (long double)ly_f64_bound(pf, mn, mx) + mx_mar),
                                   &vpref);
            }
            if (er == 0) {
                er = ly_f64_number(fmaxl(0.0L, (long double)cmx + mx_mar), &vmax);
            }
            if (er != 0) {
                ly_set_solve_error(ctx, er, ch_h);
                return;
            }
            cmin[ci] = fmax(cmin[ci], vmin);
            cpref[ci] = fmax(cpref[ci], vpref);
            cmax[ci] = fmax(cmax[ci], vmax);
            enum gb_layout_align ea = ly_child_align_s(ctx, c, align_c);
            flags_u32[i] = 1u | ((uint32_t)ea << 8u);
        }
        int er = ly_grid_resolve_tracks_f64(ctx, ge_u, fl_u, 0u, grid_cols, inner_w, ugap[0],
                                            just_m, cmin, cpref, cmax, csz, coff, nullptr);
        if (er != 0) {
            ly_set_solve_error(ctx, er, uh);
            return;
        }
        /* Evaluate cells at solved column widths & gather row heights + per-row baselines */
        vi = 0u;
        for (uint32_t i = 0u; i < cnt; ++i) {
            if ((flags_u32[i] & 1u) == 0u) {
                continue;
            }
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            uint32_t ch_h = ly_slot_h(ctx, c);
            uint32_t ci = vi % grid_cols, ri = vi / grid_cols;
            vi++;
            double col_w = csz[ci];
            struct gb_layout_track rt = ly_grid_track_spec(ge_u, 1u, ri);
            double cell_bh = inner_h;
            if (rt.unit == GB_LAYOUT_TRACK_PX) {
                cell_bh = rt.value;
            } else if (rt.unit == GB_LAYOUT_TRACK_PERCENT && isfinite(inner_h)) {
                er = ly_f64_number((long double)rt.value * (long double)inner_h / 100.0L, &cell_bh);
                if (er != 0) {
                    ly_set_solve_error(ctx, er, uh);
                    return;
                }
            }
            struct ly_css_len_ext ctmp;
            const struct ly_css_len_ext *cle = ly_css_get_or_synth_len(ctx, ch_h, c, &ctmp);
            const struct ly_css_ext *cce = ly_css_get_h(ctx, ch_h);
            uint16_t cfl = (cce != nullptr) ? cce->css_flags : 0u;
            double cpad[4], cmar[4], cgap[2];
            er = ly_css_resolve_spacing(cle, col_w, cell_bh, cpad, cmar, cgap);
            if (er != 0) {
                ly_set_solve_error(ctx, er, ch_h);
                return;
            }
            double cw = 0.0;
            er = ly_css_choose_size(cle, cfl, 0u, col_w, col_w, true, cpad, cmar, cle->intr_min_w,
                                    cle->intr_pref_w, cle->intr_max_w, &cw);
            if (er != 0) {
                ly_set_solve_error(ctx, er, ch_h);
                return;
            }
            double ch_v = 0.0, ch_nat = 0.0, cby = 0.0;
            bool chb = false;
            if (!ly_is_container_kind(ly_hot_kind(&ctx->hot[c]))) {
                struct gb_layout_measure_f64_out mf = {0};
                ly_measure_leaf_f64(ctx, ch_h, c, fmax(0.0, cw - cpad[3] - cpad[1]), HUGE_VAL, &mf);
                double mn_h = 0.0, pf_h = 0.0, mx_h = 0.0;
                double pad_y = 0.0;
                er = ly_f64_number((long double)cpad[0] + (long double)cpad[2], &pad_y);
                if (er == 0) {
                    er = ly_css_resolve_axis(cle, cfl, 1u, cell_bh, pad_y, mf.min_h, mf.pref_h,
                                             mf.max_h, false, &mn_h, &pf_h, &mx_h);
                }
                if (er != 0) {
                    ly_set_solve_error(ctx, er, ch_h);
                    return;
                }
                ch_v = ly_f64_bound(pf_h, mn_h, mx_h);
                ch_nat = mf.pref_h;
                cby = cpad[0] + mf.baseline_y;
                chb = mf.has_baseline;
            } else {
                er = ly_eval_hfw_f64_raw(ctx, c, cw, col_w, cell_bh, &ch_v, &ch_nat, &cby, &chb);
                if (er != 0) {
                    return;
                }
            }
            a_cw[i] = cw;
            a_ch[i] = ch_v;
            a_nh[i] = ch_nat;
            a_p0[i] = cpad[0];
            a_p1[i] = cpad[1];
            a_p2[i] = cpad[2];
            a_p3[i] = cpad[3];
            a_m0[i] = cmar[0];
            a_m1[i] = cmar[1];
            a_m2[i] = cmar[2];
            a_m3[i] = cmar[3];
            a_g0[i] = cgap[0];
            a_g1[i] = cgap[1];
            a_bx[i] = cpad[3];
            a_by[i] = cby;
            if (chb) {
                flags_u32[i] |= 2u;
            }
            double mh = 0.0;
            er = ly_f64_number(
                fmaxl(0.0L, (long double)ch_v + (long double)cmar[0] + (long double)cmar[2]), &mh);
            if (er != 0) {
                ly_set_solve_error(ctx, er, ch_h);
                return;
            }
            if (ri < grid_rows) {
                rmin[ri] = fmax(rmin[ri], mh);
                rpref[ri] = fmax(rpref[ri], mh);
                rmax[ri] = fmax(rmax[ri], mh);
                enum gb_layout_align ea = (enum gb_layout_align)((flags_u32[i] >> 8u) & 0xFu);
                if (ea == GB_LAYOUT_ALIGN_BASELINE) {
                    rasc[ri] = fmax(rasc[ri], cmar[0] + cby);
                    rdesc[ri] = fmax(rdesc[ri], ch_v - cby + cmar[2]);
                }
            }
        }
        for (uint32_t ri = 0u; ri < grid_rows; ++ri) {
            if (rasc[ri] > 0.0 || rdesc[ri] > 0.0) {
                double bh = fmax(0.0, rasc[ri] + rdesc[ri]);
                rmin[ri] = fmax(rmin[ri], bh);
                rpref[ri] = fmax(rpref[ri], bh);
                rmax[ri] = fmax(rmax[ri], bh);
            }
        }
        er = ly_grid_resolve_tracks_f64(ctx, ge_u, fl_u, 1u, grid_rows, inner_h, ugap[1],
                                        align_content, rmin, rpref, rmax, rsz, roff, nullptr);
        if (er != 0) {
            ly_set_solve_error(ctx, er, uh);
            return;
        }
        /* Place cells with auto-height stretching, baseline alignment & RTL */
        bool got_base = false;
        double u_bx = upad[3], u_by = upad[0];
        vi = 0u;
        for (uint32_t i = 0u; i < cnt; ++i) {
            if ((flags_u32[i] & 1u) == 0u) {
                continue;
            }
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            uint32_t ch_h = ly_slot_h(ctx, c);
            uint32_t ci = vi % grid_cols, ri = vi / grid_cols;
            vi++;
            double col_w = csz[ci], row_h = (ri < grid_rows) ? rsz[ri] : 0.0;
            double row_off = (ri < grid_rows) ? roff[ri] : 0.0;
            enum gb_layout_align ea = (enum gb_layout_align)((flags_u32[i] >> 8u) & 0xFu);
            double ch_v = a_ch[i];
            {
                struct ly_css_len_ext ctmp;
                const struct ly_css_len_ext *cle = ly_css_get_or_synth_len(ctx, ch_h, c, &ctmp);
                const struct ly_css_ext *cce = ly_css_get_h(ctx, ch_h);
                uint16_t cfl = (cce != nullptr) ? cce->css_flags : 0u;
                enum gb_layout_len_unit hu = ly_css_unit_proj(cle, GB_LAYOUT_SLOT_HEIGHT, row_h);
                if (ea == GB_LAYOUT_ALIGN_STRETCH && hu == GB_LAYOUT_LEN_AUTO) {
                    double mn_h = 0.0, pf_h = 0.0, mx_h = 0.0;
                    double pad_y = a_p0[i] + a_p2[i];
                    double cmin_h = a_nh[i], cpref_h = a_nh[i], cmax_h = a_nh[i];
                    if (!ly_is_container_kind(ly_hot_kind(&ctx->hot[c]))) {
                        struct gb_layout_measure_f64_out mf = {0};
                        ly_measure_leaf_f64(ctx, ch_h, c, fmax(0.0, a_cw[i] - a_p3[i] - a_p1[i]),
                                            HUGE_VAL, &mf);
                        cmin_h = mf.min_h;
                        cpref_h = mf.pref_h;
                        cmax_h = mf.max_h;
                    }
                    double st_t = 0.0;
                    er = ly_f64_number(fmaxl(0.0L, (long double)row_h - (long double)a_m0[i] -
                                                       (long double)a_m2[i]),
                                       &st_t);
                    if (er != 0) {
                        ly_set_solve_error(ctx, er, ch_h);
                        return;
                    }
                    if (ly_css_resolve_axis(cle, cfl, 1u, row_h, pad_y, cmin_h, cpref_h, cmax_h,
                                            false, &mn_h, &pf_h, &mx_h) == 0) {
                        ch_v = ly_f64_bound(st_t, mn_h, mx_h);
                    }
                } else if (hu == GB_LAYOUT_LEN_PERCENT && isfinite(row_h)) {
                    double cmin_h = a_nh[i], cpref_h = a_nh[i], cmax_h = a_nh[i];
                    if (!ly_is_container_kind(ly_hot_kind(&ctx->hot[c]))) {
                        struct gb_layout_measure_f64_out mf = {0};
                        ly_measure_leaf_f64(ctx, ch_h, c, fmax(0.0, a_cw[i] - a_p3[i] - a_p1[i]),
                                            HUGE_VAL, &mf);
                        cmin_h = mf.min_h;
                        cpref_h = mf.pref_h;
                        cmax_h = mf.max_h;
                    }
                    double cpad_r[4] = {a_p0[i], a_p1[i], a_p2[i], a_p3[i]};
                    double cmar_r[4] = {a_m0[i], a_m1[i], a_m2[i], a_m3[i]};
                    double res_h = ch_v;
                    if (ly_css_choose_size(cle, cfl, 1u, row_h, row_h, false, cpad_r, cmar_r,
                                           cmin_h, cpref_h, cmax_h, &res_h) == 0) {
                        ch_v = res_h;
                    }
                }
            }
            double rem_y = row_h - ch_v - a_m0[i] - a_m2[i];
            double py = row_off + a_m0[i];
            if (ea == GB_LAYOUT_ALIGN_END) {
                py = row_off + a_m0[i] + rem_y;
            } else if (ea == GB_LAYOUT_ALIGN_CENTER) {
                py = row_off + a_m0[i] + rem_y * 0.5;
            } else if (ea == GB_LAYOUT_ALIGN_BASELINE && ri < grid_rows) {
                py = row_off + rasc[ri] - a_by[i];
            }
            double px = rtl ? (inner_w - coff[ci] - col_w + a_m3[i]) : (coff[ci] + a_m3[i]);
            a_cx[i] = iu0 + px;
            a_cy[i] = iv0 + py;
            a_ch[i] = ch_v;
            if (!got_base) {
                got_base = true;
                u_bx = upad[3] + px + a_bx[i];
                u_by = upad[0] + py + a_by[i];
            }
            double cpad[4] = {a_p0[i], a_p1[i], a_p2[i], a_p3[i]};
            double cmar[4] = {a_m0[i], a_m1[i], a_m2[i], a_m3[i]};
            double cgap[2] = {a_g0[i], a_g1[i]};
            ly_place_child_css_f64(ctx, c, a_cx[i], a_cy[i], a_cw[i], ch_v, cpad, cmar, cgap,
                                   a_bx[i], a_by[i], (flags_u32[i] & 2u) != 0u, scale_120, pclip,
                                   is_cold, snap_inline, snapped_acc);
        }
        if (le_u != nullptr) {
            le_u->res_base_x = u_bx;
            le_u->res_base_y = u_by;
            le_u->has_res_base = got_base;
        }
        return;
    }

    /* ---- 2. OVERLAY ---- */
    if (ax == GB_LAYOUT_AXIS_OVERLAY) {
        double max_asc = 0.0;
        for (uint32_t i = 0u; i < cnt; ++i) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                ly_hide_subtree(ctx, c, snap_inline, snapped_acc);
                continue;
            }
            uint32_t ch_h = ly_slot_h(ctx, c);
            struct ly_css_len_ext ctmp;
            const struct ly_css_len_ext *cle = ly_css_get_or_synth_len(ctx, ch_h, c, &ctmp);
            const struct ly_css_ext *cce = ly_css_get_h(ctx, ch_h);
            uint16_t cfl = (cce != nullptr) ? cce->css_flags : 0u;
            double cpad[4], cmar[4], cgap[2];
            int er = ly_css_resolve_spacing(cle, inner_w, inner_h, cpad, cmar, cgap);
            if (er != 0) {
                ly_set_solve_error(ctx, er, ch_h);
                return;
            }
            bool fill_x = (cle->grow_f64 > 0.0) && isfinite(inner_w);
            double cw = 0.0;
            er = ly_css_choose_size(cle, cfl, 0u, inner_w, inner_w, fill_x, cpad, cmar,
                                    cle->intr_min_w, cle->intr_pref_w, cle->intr_max_w, &cw);
            if (er != 0) {
                ly_set_solve_error(ctx, er, ch_h);
                return;
            }
            double ch_nat = 0.0, cmin_h = 0.0, cpref_h = 0.0, cmax_h = 0.0, cby = 0.0;
            bool chb = false;
            double pad_y = 0.0;
            er = ly_f64_number((long double)cpad[0] + (long double)cpad[2], &pad_y);
            if (er != 0) {
                ly_set_solve_error(ctx, er, ch_h);
                return;
            }
            if (!ly_is_container_kind(ly_hot_kind(&ctx->hot[c]))) {
                struct gb_layout_measure_f64_out mf = {0};
                ly_measure_leaf_f64(ctx, ch_h, c, fmax(0.0, cw - cpad[3] - cpad[1]), HUGE_VAL, &mf);
                double mn_h = 0.0, pf_h = 0.0, mx_h = 0.0;
                er = ly_css_resolve_axis(cle, cfl, 1u, inner_h, pad_y, mf.min_h, mf.pref_h,
                                         mf.max_h, false, &mn_h, &pf_h, &mx_h);
                if (er != 0) {
                    ly_set_solve_error(ctx, er, ch_h);
                    return;
                }
                ch_nat = ly_f64_bound(pf_h, mn_h, mx_h);
                cmin_h = mf.min_h;
                cpref_h = mf.pref_h;
                cmax_h = mf.max_h;
                cby = cpad[0] + mf.baseline_y;
                chb = mf.has_baseline;
            } else {
                double nh = 0.0;
                er = ly_eval_hfw_f64_raw(ctx, c, cw, inner_w, inner_h, &ch_nat, &nh, &cby, &chb);
                if (er != 0) {
                    return;
                }
                cmin_h = cpref_h = cmax_h = nh;
            }
            enum gb_layout_align ea = ly_child_align_s(ctx, c, align_c);
            double ch_v = ch_nat;
            if (ea == GB_LAYOUT_ALIGN_STRETCH && isfinite(inner_h) &&
                ly_css_unit_proj(cle, GB_LAYOUT_SLOT_HEIGHT, inner_h) == GB_LAYOUT_LEN_AUTO) {
                double mn_h = 0.0, pf_h = 0.0, mx_h = 0.0, st_t = 0.0;
                er = ly_f64_number(
                    fmaxl(0.0L, (long double)inner_h - (long double)cmar[0] - (long double)cmar[2]),
                    &st_t);
                if (er != 0) {
                    ly_set_solve_error(ctx, er, ch_h);
                    return;
                }
                if (ly_css_resolve_axis(cle, cfl, 1u, inner_h, pad_y, cmin_h, cpref_h, cmax_h,
                                        false, &mn_h, &pf_h, &mx_h) == 0) {
                    ch_v = ly_f64_bound(st_t, mn_h, mx_h);
                }
            }
            a_cw[i] = cw;
            a_ch[i] = ch_v;
            a_p0[i] = cpad[0];
            a_p1[i] = cpad[1];
            a_p2[i] = cpad[2];
            a_p3[i] = cpad[3];
            a_m0[i] = cmar[0];
            a_m1[i] = cmar[1];
            a_m2[i] = cmar[2];
            a_m3[i] = cmar[3];
            a_g0[i] = cgap[0];
            a_g1[i] = cgap[1];
            a_bx[i] = cpad[3];
            a_by[i] = cby;
            flags_u32[i] = 1u | (chb ? 2u : 0u) | ((uint32_t)ea << 8u);
            if (ea == GB_LAYOUT_ALIGN_BASELINE) {
                max_asc = fmax(max_asc, cmar[0] + cby);
            }
        }
        bool got_base = false;
        double u_bx = upad[3], u_by = upad[0];
        for (uint32_t i = 0u; i < cnt; ++i) {
            if ((flags_u32[i] & 1u) == 0u) {
                continue;
            }
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            enum gb_layout_align ea = (enum gb_layout_align)((flags_u32[i] >> 8u) & 0xFu);
            double rem_x = inner_w - a_cw[i] - a_m3[i] - a_m1[i];
            double rem_y = inner_h - a_ch[i] - a_m0[i] - a_m2[i];
            double px = a_m3[i];
            if (just_m == GB_LAYOUT_JUSTIFY_END) {
                px = a_m3[i] + rem_x;
            } else if (just_m == GB_LAYOUT_JUSTIFY_CENTER ||
                       just_m == GB_LAYOUT_JUSTIFY_SPACE_AROUND ||
                       just_m == GB_LAYOUT_JUSTIFY_SPACE_EVENLY) {
                px = a_m3[i] + rem_x * 0.5;
            }
            double py = a_m0[i];
            if (ea == GB_LAYOUT_ALIGN_END) {
                py = a_m0[i] + rem_y;
            } else if (ea == GB_LAYOUT_ALIGN_CENTER) {
                py = a_m0[i] + rem_y * 0.5;
            } else if (ea == GB_LAYOUT_ALIGN_BASELINE) {
                py = max_asc - a_by[i];
            }
            if (!got_base) {
                got_base = true;
                u_bx = upad[3] + px + a_bx[i];
                u_by = upad[0] + py + a_by[i];
            }
            double cpad[4] = {a_p0[i], a_p1[i], a_p2[i], a_p3[i]};
            double cmar[4] = {a_m0[i], a_m1[i], a_m2[i], a_m3[i]};
            double cgap[2] = {a_g0[i], a_g1[i]};
            ly_place_child_css_f64(ctx, c, iu0 + px, iv0 + py, a_cw[i], a_ch[i], cpad, cmar, cgap,
                                   a_bx[i], a_by[i], (flags_u32[i] & 2u) != 0u, scale_120, pclip,
                                   is_cold, snap_inline, snapped_acc);
        }
        if (le_u != nullptr) {
            le_u->res_base_x = u_bx;
            le_u->res_base_y = u_by;
            le_u->has_res_base = got_base;
        }
        return;
    }

    /* ---- 3. ROW / COL / WRAP_ROW / WRAP_COL / SCROLL / FLOW ---- */
    bool scroll_h = is_scroll && ly_scroll_is_horiz(ce_u);
    bool horiz = (ax == GB_LAYOUT_AXIS_ROW) || (ax == GB_LAYOUT_AXIS_FLOW) || scroll_h;
    bool is_wrap = ((fl_u & GB_LAYOUT_CSS_WRAP) != 0u || ax == GB_LAYOUT_AXIS_FLOW) && !is_scroll;
    bool is_elide = !is_scroll && !is_wrap && ((fl_u & GB_LAYOUT_ELIDE_LAST_FIRST) != 0u);
    unsigned main_ax = horiz ? 0u : 1u;
    double avail_main = horiz ? inner_w : inner_h;
    double avail_cross = horiz ? inner_h : inner_w;
    double main_gap = ugap[main_ax];
    double cross_gap = ugap[1u - main_ax];

    /* Resolve every visible child's spacing & main-axis flex item */
    uint32_t vis_cnt = 0u;
    for (uint32_t i = 0u; i < cnt; ++i) {
        uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
        if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
            ly_hide_subtree(ctx, c, snap_inline, snapped_acc);
            continue;
        }
        uint32_t ch_h = ly_slot_h(ctx, c);
        struct ly_css_len_ext ctmp;
        const struct ly_css_len_ext *cle = ly_css_get_or_synth_len(ctx, ch_h, c, &ctmp);
        const struct ly_css_ext *cce = ly_css_get_h(ctx, ch_h);
        uint16_t cfl = (cce != nullptr) ? cce->css_flags : 0u;
        enum gb_layout_align ea = ly_child_align_s(ctx, c, align_c);
        double cpad[4], cmar[4], cgap[2];
        int er = ly_css_resolve_spacing(cle, inner_w, inner_h, cpad, cmar, cgap);
        if (er != 0) {
            ly_set_solve_error(ctx, er, ch_h);
            return;
        }
        a_p0[i] = cpad[0];
        a_p1[i] = cpad[1];
        a_p2[i] = cpad[2];
        a_p3[i] = cpad[3];
        a_m0[i] = cmar[0];
        a_m1[i] = cmar[1];
        a_m2[i] = cmar[2];
        a_m3[i] = cmar[3];
        a_g0[i] = cgap[0];
        a_g1[i] = cgap[1];
        a_bx[i] = cpad[3];
        a_by[i] = cpad[0];

        if (!horiz) {
            /* COL: resolve child's cross width first, then HFW for main height */
            bool fill_x = !is_wrap && (ea == GB_LAYOUT_ALIGN_STRETCH) && isfinite(inner_w);
            double cw = 0.0;
            er = ly_css_choose_size(cle, cfl, 0u, inner_w, inner_w, fill_x, cpad, cmar,
                                    cle->intr_min_w, cle->intr_pref_w, cle->intr_max_w, &cw);
            if (er != 0) {
                ly_set_solve_error(ctx, er, ch_h);
                return;
            }
            a_cw[i] = cw;
            double pad_y = cpad[0] + cpad[2];
            bool c_is_leaf = !ly_is_container_kind(ly_hot_kind(&ctx->hot[c]));
            if (c_is_leaf) {
                struct gb_layout_measure_f64_out mf = {0};
                ly_measure_leaf_f64(ctx, ch_h, c, fmax(0.0, cw - cpad[3] - cpad[1]), HUGE_VAL, &mf);
                er = ly_css_resolve_axis(cle, cfl, 1u, inner_h, pad_y, mf.min_h, mf.pref_h,
                                         mf.max_h, true, &a_mn[i], &a_pf[i], &a_mx[i]);
                a_by[i] = cpad[0] + mf.baseline_y;
                if (mf.has_baseline) {
                    flags_u32[i] |= 2u;
                }
            } else {
                double ch_hfw = 0.0, ch_nat_c = 0.0, cby = 0.0;
                bool chb = false;
                er = ly_eval_hfw_f64_raw(ctx, c, cw, inner_w, inner_h, &ch_hfw, &ch_nat_c, &cby,
                                         &chb);
                if (er == 0) {
                    er = ly_css_resolve_axis(cle, cfl, 1u, inner_h, pad_y, ch_nat_c, ch_nat_c,
                                             ch_nat_c, true, &a_mn[i], &a_pf[i], &a_mx[i]);
                    a_nh[i] = ch_nat_c;
                    a_by[i] = cby;
                    if (chb) {
                        flags_u32[i] |= 2u;
                    }
                }
            }
        } else {
            /* ROW: resolve main width from intrinsic content */
            er = ly_css_child_contrib(ctx, ch_h, c, 0u, 0u, inner_w, inner_h, cpad, &a_mn[i],
                                      &a_pf[i], &a_mx[i], nullptr);
        }
        if (er != 0) {
            ly_set_solve_error(ctx, er, ch_h);
            return;
        }
        a_gr[i] = cle->grow_f64;
        a_sh[i] = is_scroll ? 0.0 : cle->shrink_f64;
        bool elidable = false;
        if (is_elide && (ctx->hot[c].flags & LY_FL_HAS_VAR) != 0u &&
            ly_hot_kind(&ctx->hot[c]) != GB_LAYOUT_KIND_VIEW_THAT_FITS) {
            uint32_t cvi = ctx->cold[ch_h].var_idx;
            if (cvi != LY_NO_U32) {
                const struct ly_var_ext *cve = &ctx->var_pool[cvi];
                uint8_t all_vis =
                    (cve->variant_count > 0u) ? (uint8_t)((1u << cve->variant_count) - 1u) : 0u;
                if (cve->variant_count >= 2u && (cve->vis_mask & all_vis) != all_vis) {
                    elidable = true;
                }
            }
        }
        flags_u32[i] |= 1u | (elidable ? 4u : 0u) | ((uint32_t)ea << 8u);
        vis_cnt++;
    }
    if (vis_cnt == 0u) {
        if (is_scroll && ce_u != nullptr) {
            ce_u->scroll_max_x_sp = ce_u->scroll_max_y_sp = 0;
            if (le_u != nullptr) {
                le_u->scroll_max_f64[0] = le_u->scroll_max_f64[1] = 0.0;
            }
        }
        return;
    }

    /* Priority elision (ELIDE / ELLIPSIS) for non-wrapping single-line containers */
    if (is_elide && isfinite(avail_main)) {
        for (;;) {
            long double min_tot = 0.0L;
            uint32_t rem_v = 0u;
            for (uint32_t i = 0u; i < cnt; ++i) {
                if ((flags_u32[i] & 1u) == 0u) {
                    continue;
                }
                double mm = horiz ? (a_m3[i] + a_m1[i]) : (a_m0[i] + a_m2[i]);
                min_tot += (long double)a_mn[i] + (long double)mm;
                rem_v++;
            }
            if (rem_v > 1u) {
                min_tot += (long double)(rem_v - 1u) * (long double)main_gap;
            }
            if (min_tot <= (long double)avail_main) {
                break;
            }
            /* Pick lowest-priority elidable item, tie-break last-first */
            uint32_t drop = LY_NO_U32;
            int32_t best_prio = INT32_MAX;
            for (uint32_t i = 0u; i < cnt; ++i) {
                if ((flags_u32[i] & 5u) != 5u) {
                    continue;
                }
                uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
                int32_t pr = (int32_t)ctx->cold[ly_slot_h(ctx, c)].priority;
                if (drop == LY_NO_U32 || pr <= best_prio) {
                    best_prio = pr;
                    drop = i;
                }
            }
            if (drop == LY_NO_U32) {
                break;
            }
            flags_u32[drop] &= ~1u;
            vis_cnt--;
            uint32_t dc = unit_ch ? (u + 1u + drop) : ly_fch_get(ctx, op->ch_off + drop);
            ctx->cur_state[dc] = (uint8_t)(1u << LY_ST_VAR_SHIFT);
            ly_hide_subtree(ctx, dc, snap_inline, snapped_acc);
        }
    }

    /* Break into 1 line (non-wrap) or N lines (wrap) and solve each line */
    uint32_t line_count = 0u;
    long double total_cross_ld = 0.0L;

    /* Pass 1 for wrap: count lines & total cross; for non-wrap, 1 single line */
    for (int pass = (is_wrap ? 0 : 1); pass < 2; ++pass) {
        double cur_x = 0.0, cross_step = cross_gap, stretch_add = 0.0;
        if (pass == 1 && is_wrap && line_count > 0u) {
            double used_x = 0.0;
            int uer =
                ly_f64_number(total_cross_ld + ((line_count > 1u) ? (long double)(line_count - 1u) *
                                                                        (long double)cross_gap
                                                                  : 0.0L),
                              &used_x);
            if (uer != 0) {
                ly_set_solve_error(ctx, uer, uh);
                return;
            }
            double rem_x = isfinite(avail_cross) ? (avail_cross - used_x) : 0.0;
            if (align_content == GB_LAYOUT_JUSTIFY_STRETCH && rem_x > 0.0) {
                stretch_add = rem_x / (double)line_count;
            } else {
                ly_distribute_justify_f64(align_content, rem_x, cross_gap, line_count, &cur_x,
                                          &cross_step);
            }
        }
        bool got_base = false;
        double u_bx = upad[3], u_by = upad[0];
        double scroll_max_r = 0.0, scroll_max_b = 0.0;

        uint32_t i = 0u;
        uint32_t cur_lines = 0u;
        long double pass_cross = 0.0L;
        while (i < cnt) {
            while (i < cnt && (flags_u32[i] & 1u) == 0u) {
                i++;
            }
            if (i >= cnt) {
                break;
            }
            uint32_t run_start = i, run_end = i;
            uint32_t run_vis = 0u;
            long double run_m_acc = 0.0L;
            if (!is_wrap) {
                run_end = cnt;
                run_vis = vis_cnt;
                i = cnt;
            } else {
                while (i < cnt) {
                    if ((flags_u32[i] & 1u) == 0u) {
                        i++;
                        continue;
                    }
                    double mm = horiz ? (a_m3[i] + a_m1[i]) : (a_m0[i] + a_m2[i]);
                    double bsz = ly_f64_bound(a_pf[i], a_mn[i], a_mx[i]);
                    long double om = fmaxl(0.0L, (long double)bsz + (long double)mm);
                    long double add = (run_vis > 0u) ? ((long double)main_gap + om) : om;
                    if (run_vis > 0u && isfinite(avail_main) &&
                        run_m_acc + add > (long double)avail_main) {
                        break;
                    }
                    run_m_acc += add;
                    run_vis++;
                    i++;
                    run_end = i;
                }
            }
            if (run_vis == 0u) {
                break;
            }

            /* Pack visible items in [run_start, run_end) for flex solve */
            long double mar_main_sum = 0.0L;
            long double pref_main_sum = 0.0L;
            uint32_t k = 0u;
            /* Reuse a_om[0..run_vis) as output sizes; pack mn/pf/mx/gr/sh in place? No, keep
             * index mapping: when !is_wrap & all vis, 1:1; generally use a_cx/a_cy/a_om scratch */
            double *p_mn = (pass == 0 || !is_wrap) ? a_cx : a_cx;
            (void)p_mn;
            /* Use compact stack buffers for <= 64, or temporary slice at end of hfw_buf */
            double s_mn[64], s_pf[64], s_mx[64], s_gr[64], s_sh[64], s_out[64];
            double *fmn = s_mn, *fpf = s_pf, *fmx = s_mx, *fgr = s_gr, *fsh = s_sh, *fout = s_out;
            if (run_vis > 64u) {
                if (!ly_ext_ensure_hfw_buf(ctx, 0u, run_vis * 6u)) {
                    ly_set_solve_error(ctx, ly_alloc_err_code(ctx), uh);
                    return;
                }
                fmn = ctx->ext_state->hfw_buf;
                fpf = fmn + run_vis;
                fmx = fpf + run_vis;
                fgr = fmx + run_vis;
                fsh = fgr + run_vis;
                fout = fsh + run_vis;
            }
            for (uint32_t j = run_start; j < run_end; ++j) {
                if ((flags_u32[j] & 1u) == 0u) {
                    continue;
                }
                fmn[k] = a_mn[j];
                fpf[k] = a_pf[j];
                fmx[k] = a_mx[j];
                fgr[k] = a_gr[j];
                fsh[k] = a_sh[j];
                long double mm = horiz ? ((long double)a_m3[j] + (long double)a_m1[j])
                                       : ((long double)a_m0[j] + (long double)a_m2[j]);
                mar_main_sum += mm;
                pref_main_sum += (long double)ly_f64_bound(a_pf[j], a_mn[j], a_mx[j]);
                k++;
            }
            long double gaps_ld =
                (run_vis > 1u) ? ((long double)(run_vis - 1u) * (long double)main_gap) : 0.0L;
            double avail_flex = 0.0;
            int er = ly_f64_number(
                isfinite(avail_main) ? fmaxl(0.0L, (long double)avail_main - mar_main_sum - gaps_ld)
                                     : fmaxl(0.0L, pref_main_sum),
                &avail_flex);
            if (er == 0) {
                er = ly_css_flex_alloc(ctx, fmn, fpf, fmx, fgr, fsh, run_vis, avail_flex, fout);
            }
            if (er != 0) {
                ly_set_solve_error(ctx, er, uh);
                return;
            }
            if (run_vis > 64u) {
                fout = ctx->ext_state->hfw_buf + 5u * run_vis;
            }
            long double used_main = gaps_ld + mar_main_sum;
            k = 0u;
            for (uint32_t j = run_start; j < run_end; ++j) {
                if ((flags_u32[j] & 1u) == 0u) {
                    continue;
                }
                a_om[j] = fout[k++];
                used_main += (long double)a_om[j];
            }

            /* Measure cross sizes & baselines for items on this line */
            double line_cross = 0.0, line_asc = 0.0, line_desc = 0.0;
            for (uint32_t j = run_start; j < run_end; ++j) {
                if ((flags_u32[j] & 1u) == 0u) {
                    continue;
                }
                uint32_t c = unit_ch ? (u + 1u + j) : ly_fch_get(ctx, op->ch_off + j);
                uint32_t ch_h = ly_slot_h(ctx, c);
                enum gb_layout_align ea = (enum gb_layout_align)((flags_u32[j] >> 8u) & 0xFu);
                if (horiz) {
                    a_cw[j] = a_om[j];
                    struct ly_css_len_ext ctmp;
                    const struct ly_css_len_ext *cle = ly_css_get_or_synth_len(ctx, ch_h, c, &ctmp);
                    const struct ly_css_ext *cce = ly_css_get_h(ctx, ch_h);
                    uint16_t cfl = (cce != nullptr) ? cce->css_flags : 0u;
                    double pad_y = a_p0[j] + a_p2[j];
                    double ch_nat = 0.0, cby = 0.0;
                    bool chb = false;
                    bool c_is_leaf = !ly_is_container_kind(ly_hot_kind(&ctx->hot[c]));
                    double mn_h = 0.0, pf_h = 0.0, mx_h = 0.0;
                    if (c_is_leaf) {
                        struct gb_layout_measure_f64_out mf = {0};
                        ly_measure_leaf_f64(ctx, ch_h, c, fmax(0.0, a_cw[j] - a_p3[j] - a_p1[j]),
                                            HUGE_VAL, &mf);
                        er = ly_css_resolve_axis(cle, cfl, 1u, inner_h, pad_y, mf.min_h, mf.pref_h,
                                                 mf.max_h, false, &mn_h, &pf_h, &mx_h);
                        if (er != 0) {
                            ly_set_solve_error(ctx, er, ch_h);
                            return;
                        }
                        ch_nat = ly_f64_bound(pf_h, mn_h, mx_h);
                        a_nh[j] = mf.pref_h;
                        cby = a_p0[j] + mf.baseline_y;
                        chb = mf.has_baseline;
                    } else {
                        double ch_nat_c = 0.0;
                        er = ly_eval_hfw_f64_raw(ctx, c, a_cw[j], inner_w, inner_h, &ch_nat,
                                                 &ch_nat_c, &cby, &chb);
                        if (er != 0) {
                            return;
                        }
                        er = ly_css_resolve_axis(cle, cfl, 1u, inner_h, pad_y, ch_nat_c, ch_nat_c,
                                                 ch_nat_c, false, &mn_h, &pf_h, &mx_h);
                        if (er != 0) {
                            ly_set_solve_error(ctx, er, ch_h);
                            return;
                        }
                        ch_nat = ly_f64_bound(pf_h, mn_h, mx_h);
                        a_nh[j] = ch_nat_c;
                    }
                    a_ch[j] = ch_nat;
                    a_by[j] = cby;
                    if (chb) {
                        flags_u32[j] |= 2u;
                    }
                    double ox = 0.0;
                    er = ly_f64_number(fmaxl(0.0L, (long double)ch_nat + (long double)a_m0[j] +
                                                       (long double)a_m2[j]),
                                       &ox);
                    if (er != 0) {
                        ly_set_solve_error(ctx, er, ch_h);
                        return;
                    }
                    line_cross = fmax(line_cross, ox);
                    if (ea == GB_LAYOUT_ALIGN_BASELINE) {
                        line_asc = fmax(line_asc, a_m0[j] + cby);
                        line_desc = fmax(line_desc, ch_nat - cby + a_m2[j]);
                    }
                } else {
                    a_ch[j] = a_om[j];
                    double ox = 0.0;
                    er = ly_f64_number(fmaxl(0.0L, (long double)a_cw[j] + (long double)a_m3[j] +
                                                       (long double)a_m1[j]),
                                       &ox);
                    if (er != 0) {
                        ly_set_solve_error(ctx, er, ch_h);
                        return;
                    }
                    line_cross = fmax(line_cross, ox);
                }
            }
            if (horiz && (line_asc > 0.0 || line_desc > 0.0)) {
                line_cross = fmax(line_cross, line_asc + line_desc);
            }
            if (pass == 0) {
                pass_cross += (long double)line_cross;
                cur_lines++;
                continue;
            }

            /* Pass 1: place all items on this line */
            double eff_line_x = is_wrap ? (line_cross + stretch_add) : avail_cross;
            if (!isfinite(eff_line_x)) {
                eff_line_x = line_cross;
            }
            enum gb_layout_justify eff_just = just_m;
            if (is_scroll && isfinite(avail_main) && used_main > (long double)avail_main) {
                eff_just = GB_LAYOUT_JUSTIFY_START;
            }
            double used_m_d = 0.0;
            er = ly_f64_number(used_main, &used_m_d);
            if (er != 0) {
                ly_set_solve_error(ctx, er, uh);
                return;
            }
            double rem_m = 0.0;
            if (isfinite(avail_main)) {
                er = ly_f64_number((long double)avail_main - used_main, &rem_m);
                if (er != 0) {
                    ly_set_solve_error(ctx, er, uh);
                    return;
                }
            }
            double pos_m = 0.0, step_g = main_gap;
            ly_distribute_justify_f64(eff_just, rem_m, main_gap, run_vis, &pos_m, &step_g);

            uint32_t seen = 0u;
            for (uint32_t j = run_start; j < run_end; ++j) {
                if ((flags_u32[j] & 1u) == 0u) {
                    continue;
                }
                uint32_t c = unit_ch ? (u + 1u + j) : ly_fch_get(ctx, op->ch_off + j);
                uint32_t ch_h = ly_slot_h(ctx, c);
                enum gb_layout_align ea = (enum gb_layout_align)((flags_u32[j] >> 8u) & 0xFu);
                double m0 = horiz ? a_m3[j] : a_m0[j], m1 = horiz ? a_m1[j] : a_m2[j];
                double c0 = horiz ? a_m0[j] : a_m3[j], c1 = horiz ? a_m2[j] : a_m1[j];

                double cw = a_cw[j], ch_v = a_ch[j];
                /* Cross stretch for AUTO cross-size items */
                if (ea == GB_LAYOUT_ALIGN_STRETCH) {
                    struct ly_css_len_ext ctmp;
                    const struct ly_css_len_ext *cle = ly_css_get_or_synth_len(ctx, ch_h, c, &ctmp);
                    const struct ly_css_ext *cce = ly_css_get_h(ctx, ch_h);
                    uint16_t cfl = (cce != nullptr) ? cce->css_flags : 0u;
                    unsigned x_ax = horiz ? 1u : 0u;
                    enum gb_layout_len_slot x_slot =
                        horiz ? GB_LAYOUT_SLOT_HEIGHT : GB_LAYOUT_SLOT_WIDTH;
                    double x_basis = horiz ? inner_h : inner_w;
                    if (ly_css_unit_proj(cle, x_slot, x_basis) == GB_LAYOUT_LEN_AUTO) {
                        double pad_x_c = horiz ? (a_p0[j] + a_p2[j]) : (a_p3[j] + a_p1[j]);
                        double cmn = 0.0, cpf = 0.0, cmx = 0.0;
                        if (horiz) {
                            if (!ly_is_container_kind(ly_hot_kind(&ctx->hot[c]))) {
                                struct gb_layout_measure_f64_out mf = {0};
                                ly_measure_leaf_f64(ctx, ch_h, c, fmax(0.0, cw - a_p3[j] - a_p1[j]),
                                                    HUGE_VAL, &mf);
                                cmn = mf.min_h;
                                cpf = mf.pref_h;
                                cmx = mf.max_h;
                            } else {
                                cmn = cpf = cmx = a_nh[j];
                            }
                        } else {
                            cmn = cle->intr_min_w;
                            cpf = cle->intr_pref_w;
                            cmx = cle->intr_max_w;
                        }
                        double st_t = 0.0;
                        er = ly_f64_number(fmaxl(0.0L, (long double)eff_line_x - (long double)c0 -
                                                           (long double)c1),
                                           &st_t);
                        if (er != 0) {
                            ly_set_solve_error(ctx, er, ch_h);
                            return;
                        }
                        double mn_x = 0.0, pf_x = 0.0, mx_x = 0.0;
                        if (ly_css_resolve_axis(cle, cfl, x_ax, x_basis, pad_x_c, cmn, cpf, cmx,
                                                false, &mn_x, &pf_x, &mx_x) == 0) {
                            double stretched = ly_f64_bound(st_t, mn_x, mx_x);
                            if (horiz) {
                                ch_v = stretched;
                            } else {
                                cw = stretched;
                            }
                        }
                    }
                }

                double m_sz = horiz ? cw : ch_v;
                double x_sz = horiz ? ch_v : cw;
                double ma = pos_m + m0;
                seen++;
                pos_m = ma + m_sz + m1 + ((seen < run_vis) ? step_g : 0.0);
                if (rtl && horiz) {
                    double base_w = is_scroll ? fmax(avail_main, used_m_d) : avail_main;
                    ma = base_w - (ma + m_sz);
                }
                double rem_x = eff_line_x - x_sz - c0 - c1;
                double x_pos = cur_x + c0;
                if (horiz && ea == GB_LAYOUT_ALIGN_BASELINE) {
                    x_pos = cur_x + line_asc - a_by[j];
                } else if (ea == GB_LAYOUT_ALIGN_CENTER) {
                    x_pos = cur_x + c0 + rem_x * 0.5;
                } else if (ea == GB_LAYOUT_ALIGN_END) {
                    x_pos = cur_x + c0 + rem_x;
                }

                double rel_x = horiz ? ma : x_pos;
                double rel_y = horiz ? x_pos : ma;
                a_cx[j] = rel_x;
                a_cy[j] = rel_y;
                a_cw[j] = cw;
                a_ch[j] = ch_v;
                scroll_max_r = fmax(scroll_max_r, rel_x + cw + a_m1[j]);
                scroll_max_b = fmax(scroll_max_b, rel_y + ch_v + a_m2[j]);
                if (!got_base) {
                    got_base = true;
                    u_bx = upad[3] + rel_x + a_bx[j];
                    u_by = upad[0] + rel_y + a_by[j];
                }
            }
            cur_x += eff_line_x + cross_step;
        }
        if (pass == 0) {
            line_count = cur_lines;
            total_cross_ld = pass_cross;
            continue;
        }

        /* Apply scroll offset & publish scroll_max */
        double sx = 0.0, sy = 0.0;
        if (is_scroll) {
            double max_sx = ((fl_u & GB_LAYOUT_CSS_SCROLL_X) != 0u && isfinite(inner_w))
                                ? fmax(0.0, scroll_max_r - inner_w)
                                : 0.0;
            double max_sy = ((fl_u & GB_LAYOUT_CSS_SCROLL_Y) != 0u && isfinite(inner_h))
                                ? fmax(0.0, scroll_max_b - inner_h)
                                : 0.0;
            double req_sx = (le_u != nullptr)
                                ? le_u->scroll_f64[0]
                                : (ce_u != nullptr ? ((double)ce_u->scroll_x_sp / 120.0) : 0.0);
            double req_sy = (le_u != nullptr)
                                ? le_u->scroll_f64[1]
                                : (ce_u != nullptr ? ((double)ce_u->scroll_y_sp / 120.0) : 0.0);
            sx = ly_f64_bound(req_sx, 0.0, max_sx);
            sy = ly_f64_bound(req_sy, 0.0, max_sy);
            if (ce_u != nullptr) {
                ce_u->scroll_max_x_sp = ly_f64_to_sp120(max_sx);
                ce_u->scroll_max_y_sp = ly_f64_to_sp120(max_sy);
            }
            if (le_u != nullptr) {
                le_u->scroll_max_f64[0] = max_sx;
                le_u->scroll_max_f64[1] = max_sy;
            }
        }
        for (uint32_t j = 0u; j < cnt; ++j) {
            if ((flags_u32[j] & 1u) == 0u) {
                continue;
            }
            uint32_t c = unit_ch ? (u + 1u + j) : ly_fch_get(ctx, op->ch_off + j);
            double cpad[4] = {a_p0[j], a_p1[j], a_p2[j], a_p3[j]};
            double cmar[4] = {a_m0[j], a_m1[j], a_m2[j], a_m3[j]};
            double cgap[2] = {a_g0[j], a_g1[j]};
            ly_place_child_css_f64(ctx, c, iu0 + a_cx[j] - sx, iv0 + a_cy[j] - sy, a_cw[j], a_ch[j],
                                   cpad, cmar, cgap, a_bx[j], a_by[j], (flags_u32[j] & 2u) != 0u,
                                   scale_120, pclip, is_cold, snap_inline, snapped_acc);
        }
        if (le_u != nullptr) {
            le_u->res_base_x = u_bx;
            le_u->res_base_y = u_by;
            le_u->has_res_base = got_base;
        }
    }
}

static void ly_layout_op(struct gb_layout_ctx *restrict ctx, uint32_t r, int32_t scale_120,
                         struct gb_layout_phys_box surf_clip, bool is_cold, bool snap_inline,
                         const int32_t *pre_sizes, const uint8_t *pre_vars, uint32_t *snapped_acc)
{
    struct ly_cont_op *op = &ctx->ops[r];
    uint32_t cnt = ly_op_cnt(op);
    if (cnt == 0u) {
        return;
    }

    uint32_t u = op->slot;
    uint8_t opf = ly_op_flags(op);
    bool unit_ch = (opf & LY_OPF_UNIT_CH) != 0u;
    bool rtl = (opf & LY_OPF_RTL) != 0u;
    bool wide_ids = ctx->wide_ids;
    const uint16_t *fch16 = (const uint16_t *)ctx->flat_children + op->ch_off;

    struct gb_layout_log_box pbox = ctx->log_box[u];
    struct gb_layout_phys_box pclip =
        snap_inline ? ly_container_child_clip_s(ctx, u, scale_120, surf_clip) : surf_clip;

    /* Sparse CSS / Multi-Track Grid / Exact-f64 Dispatch (0 cost when ext_state == nullptr!) */
    if (__builtin_expect(pre_sizes == nullptr && ly_op_kind(op) == GB_LAYOUT_KIND_CONTAINER &&
                             ly_op_needs_css_f64(ctx, op, ly_op_handle(op), u, cnt, unit_ch),
                         0)) {
        ly_layout_op_css_f64(ctx, r, scale_120, surf_clip, is_cold, snap_inline, snapped_acc);
        return;
    }

    int32_t pl, pr, pt, pb, gap, col_gap, row_gap;
    ly_op_spacings(ctx, op, &pl, &pr, &pt, &pb, &gap);
    ly_op_gaps(ctx, op, gap, &col_gap, &row_gap);

    int32_t box_w = (__builtin_expect(pbox.u0 >= 0, 1))
                        ? ly_max_i32(0, pbox.u1 - pbox.u0)
                        : ly_max_i32(0, ly_sat_add_sp((int64_t)pbox.u1 - (int64_t)pbox.u0, 0));
    int32_t box_h = (__builtin_expect(pbox.v0 >= 0, 1))
                        ? ly_max_i32(0, pbox.v1 - pbox.v0)
                        : ly_max_i32(0, ly_sat_add_sp((int64_t)pbox.v1 - (int64_t)pbox.v0, 0));
    const struct ly_css_ext *ce_pad =
        (ctx->active_css_count > 0u) ? ly_css_get_h(ctx, ly_op_handle(op)) : nullptr;
    bool pad_flex_ov =
        (ce_pad != nullptr && (ce_pad->css_flags & GB_LAYOUT_CSS_FLEX_OVERFLOW) != 0u);
    if (__builtin_expect(!pad_flex_ov && pl + pr > 0 && box_w < (pl + pr) * 2, 0)) {
        int32_t mref = ly_max_i32(pl + pr + 1, ly_min_w_s(ctx, u));
        if (box_w < mref) {
            pl = (int32_t)((int64_t)pl * box_w / mref);
            pr = (int32_t)((int64_t)pr * box_w / mref);
        }
    }
    if (__builtin_expect(!pad_flex_ov && pt + pb > 0 && box_h < (pt + pb) * 2, 0)) {
        int32_t mref = ly_max_i32(pt + pb + 1, ly_min_h_s(ctx, u));
        if (box_h < mref) {
            pt = (int32_t)((int64_t)pt * box_h / mref);
            pb = (int32_t)((int64_t)pb * box_h / mref);
        }
    }

    int32_t iu0 = ly_min_i32(pbox.u0 + pl, pbox.u1), iu1 = ly_max_i32(iu0, pbox.u1 - pr);
    int32_t iv0 = ly_min_i32(pbox.v0 + pt, pbox.v1), iv1 = ly_max_i32(iv0, pbox.v1 - pb);
    int32_t avail_w =
        (__builtin_expect(iu0 >= 0, 1)) ? (iu1 - iu0) : ly_sat_add_sp((int64_t)iu1 - iu0, 0);
    int32_t avail_h =
        (__builtin_expect(iv0 >= 0, 1)) ? (iv1 - iv0) : ly_sat_add_sp((int64_t)iv1 - iv0, 0);
    enum gb_layout_node_kind kind = ly_op_kind(op);
    enum gb_layout_axis ax = ly_op_axis(op);
    enum gb_layout_align align_c = ly_op_align(op);
    enum gb_layout_justify just_m = ly_op_just_full(ctx, op);

    /* ULTRA-FAST SINGLE-PASS SIMPLE_FIT & REGISTER-ONLY SMALL_BOX8 */
    if (__builtin_expect((opf & LY_OPF_SIMPLE_FIT) != 0u && pre_sizes == nullptr && !wide_ids, 1)) {
        bool horiz = (ax == GB_LAYOUT_AXIS_ROW);
        int32_t avail_m = horiz ? avail_w : avail_h;
        int32_t avail_x = horiz ? avail_h : avail_w;

        if (ctx->has_op_aux && ctx->op_aux[r].content_pref_lpx != LY_NO_U16 &&
            avail_m >= (int32_t)ctx->op_aux[r].content_pref_lpx * GB_LAYOUT_SP_PER_LPX &&
            (is_cold || ctx->active_hyst_count == 0u)) {
            int32_t cur_m = 0;
            bool any_vis = false;
            uint32_t sh_s0 = 0u, sh_s1 = 0u;
            int32_t sh_du = 0, sh_dv = 0;
            GB_LAYOUT_NOVECTOR
            for (uint32_t i = 0u; i < cnt; ++i) {
                uint32_t c = unit_ch ? (u + 1u + i) : (uint32_t)fch16[i];
                const struct ly_hot_node *hc = &ctx->hot[c];
                if ((hc->flags & LY_FL_SPEC_VIS) == 0u) {
                    if (sh_s0 < sh_s1) {
                        ly_rigid_translate_slice(ctx, sh_s0, sh_s1, sh_du, sh_dv, scale_120, pclip,
                                                 snap_inline, snapped_acc);
                        sh_s0 = sh_s1 = 0u;
                    }
                    ctx->cur_state[c] = 0u;
                    ly_hide_subtree(ctx, c, snap_inline, snapped_acc);
                    continue;
                }
                if (any_vis) {
                    cur_m += gap;
                }
                any_vis = true;
                int32_t m_sz =
                    ((hc->meta & LY_META_HAS_WIDE) == 0u)
                        ? ((int32_t)(horiz ? hc->pref_w : hc->pref_h) * GB_LAYOUT_SP_PER_LPX)
                        : (horiz ? ly_pref_w_s(ctx, c) : ly_pref_h_s(ctx, c));
                int32_t c_sz;
                if (align_c == GB_LAYOUT_ALIGN_STRETCH) {
                    c_sz = ly_min_i32(avail_x, horiz ? ly_max_h_s(ctx, c) : ly_max_w_s(ctx, c));
                } else {
                    int32_t cp =
                        ((hc->meta & LY_META_HAS_WIDE) == 0u)
                            ? ((int32_t)(horiz ? hc->pref_h : hc->pref_w) * GB_LAYOUT_SP_PER_LPX)
                            : (horiz ? ly_pref_h_s(ctx, c) : ly_pref_w_s(ctx, c));
                    c_sz = ly_min_i32(cp, avail_x);
                }
                int32_t c_off = (align_c == GB_LAYOUT_ALIGN_CENTER) ? ((avail_x - c_sz) / 2)
                                : (align_c == GB_LAYOUT_ALIGN_END)  ? (avail_x - c_sz)
                                                                    : 0;
                int32_t ma = ly_min_i32(avail_m, cur_m);
                int32_t mb = ly_clamp_i32(ly_sat_add_sp(cur_m, m_sz), ma, avail_m);
                struct gb_layout_log_box nb =
                    horiz ? (struct gb_layout_log_box){iu0 + ma, iv0 + c_off, iu0 + mb,
                                                       iv0 + c_off + c_sz}
                          : (struct gb_layout_log_box){iu0 + c_off, iv0 + ma, iu0 + c_off + c_sz,
                                                       iv0 + mb};
                bool c_cont = !unit_ch && ly_is_container_kind(ly_hot_kind(hc));
                uint32_t cr =
                    c_cont ? (uint32_t)((const uint16_t *)ctx->slot_cont_rank)[c] : LY_NO_U32;
                ly_place_or_coalesce_child(ctx, c, c_cont, cr, LY_ST_VIS, nb, scale_120, pclip,
                                           is_cold, snap_inline, &sh_s0, &sh_s1, &sh_du, &sh_dv,
                                           snapped_acc);
                cur_m = mb;
            }
            if (sh_s0 < sh_s1) {
                ly_rigid_translate_slice(ctx, sh_s0, sh_s1, sh_du, sh_dv, scale_120, pclip,
                                         snap_inline, snapped_acc);
            }
            return;
        }

        if ((opf & LY_OPF_SMALL_BOX8) != 0u) {
            uint32_t sh_s0 = 0u, sh_s1 = 0u;
            int32_t sh_du = 0, sh_dv = 0;
            if (avail_m <= 0) {
                GB_LAYOUT_NOVECTOR
                for (uint32_t i = 0u; i < cnt; ++i) {
                    uint32_t c = unit_ch ? (u + 1u + i) : (uint32_t)fch16[i];
                    const struct ly_hot_node *hc = &ctx->hot[c];
                    if ((hc->flags & LY_FL_SPEC_VIS) == 0u) {
                        if (sh_s0 < sh_s1) {
                            ly_rigid_translate_slice(ctx, sh_s0, sh_s1, sh_du, sh_dv, scale_120,
                                                     pclip, snap_inline, snapped_acc);
                            sh_s0 = sh_s1 = 0u;
                        }
                        ctx->cur_state[c] = 0u;
                        ly_hide_subtree(ctx, c, snap_inline, snapped_acc);
                        continue;
                    }
                    int32_t c_sz =
                        (align_c == GB_LAYOUT_ALIGN_STRETCH)
                            ? ly_min_i32(avail_x, horiz ? ly_max_h_s(ctx, c) : ly_max_w_s(ctx, c))
                            : ly_min_i32(horiz ? ly_pref_h_s(ctx, c) : ly_pref_w_s(ctx, c),
                                         avail_x);
                    int32_t c_off = (align_c == GB_LAYOUT_ALIGN_CENTER) ? ((avail_x - c_sz) / 2)
                                    : (align_c == GB_LAYOUT_ALIGN_END)  ? (avail_x - c_sz)
                                                                        : 0;
                    struct gb_layout_log_box nb =
                        horiz
                            ? (struct gb_layout_log_box){iu0, iv0 + c_off, iu0, iv0 + c_off + c_sz}
                            : (struct gb_layout_log_box){iu0 + c_off, iv0, iu0 + c_off + c_sz, iv0};
                    bool c_cont = !unit_ch && ly_is_container_kind(ly_hot_kind(hc));
                    uint32_t cr =
                        c_cont ? (uint32_t)((const uint16_t *)ctx->slot_cont_rank)[c] : LY_NO_U32;
                    ly_place_or_coalesce_child(ctx, c, c_cont, cr, LY_ST_VIS, nb, scale_120, pclip,
                                               is_cold, snap_inline, &sh_s0, &sh_s1, &sh_du, &sh_dv,
                                               snapped_acc);
                }
                if (sh_s0 < sh_s1) {
                    ly_rigid_translate_slice(ctx, sh_s0, sh_s1, sh_du, sh_dv, scale_120, pclip,
                                             snap_inline, snapped_acc);
                }
                return;
            }

            uint32_t cs_v[8], sw_v[8], vcnt = 0u, n_sw0 = 0u, last_sw0 = 0u;
            int32_t sz_v[8], mn_v[8];
            int64_t sum_pref = 0, room_t0 = 0, room_all = 0;
            GB_LAYOUT_NOVECTOR
            for (uint32_t i = 0u; i < cnt; ++i) {
                uint32_t c = unit_ch ? (u + 1u + i) : (uint32_t)fch16[i];
                const struct ly_hot_node *hc = &ctx->hot[c];
                if ((hc->flags & LY_FL_SPEC_VIS) == 0u) {
                    if (sh_s0 < sh_s1) {
                        ly_rigid_translate_slice(ctx, sh_s0, sh_s1, sh_du, sh_dv, scale_120, pclip,
                                                 snap_inline, snapped_acc);
                        sh_s0 = sh_s1 = 0u;
                    }
                    ctx->cur_state[c] = 0u;
                    ly_hide_subtree(ctx, c, snap_inline, snapped_acc);
                    continue;
                }
                int32_t p =
                    ((hc->meta & LY_META_HAS_WIDE) == 0u)
                        ? ((int32_t)(horiz ? hc->pref_w : hc->pref_h) * GB_LAYOUT_SP_PER_LPX)
                        : (horiz ? ly_pref_w_s(ctx, c) : ly_pref_h_s(ctx, c));
                int32_t m = ((hc->meta & LY_META_HAS_WIDE) == 0u)
                                ? ((int32_t)(horiz ? hc->min_w : hc->min_h) * GB_LAYOUT_SP_PER_LPX)
                                : (horiz ? ly_min_w_s(ctx, c) : ly_min_h_s(ctx, c));
                uint32_t w = (p > m && hc->shrink_enc != 0u) ? ly_shrink_q8_s(ctx, c) : 0u;
                cs_v[vcnt] = c;
                sz_v[vcnt] = p;
                mn_v[vcnt] = m;
                sw_v[vcnt] = w;
                sum_pref += p;
                if (p > m) {
                    room_all += (p - m);
                    if (w > 0u) {
                        room_t0 += (p - m);
                        n_sw0++;
                        last_sw0 = vcnt;
                    }
                }
                vcnt++;
            }
            if (vcnt == 0u) {
                if (sh_s0 < sh_s1) {
                    ly_rigid_translate_slice(ctx, sh_s0, sh_s1, sh_du, sh_dv, scale_120, pclip,
                                             snap_inline, snapped_acc);
                }
                return;
            }
            int64_t need_gaps64 = (vcnt > 1u) ? (int64_t)(vcnt - 1u) * (int64_t)gap : 0;
            int32_t need_gaps =
                (need_gaps64 > (int64_t)LY_INF_SP) ? LY_INF_SP : (int32_t)need_gaps64;
            int64_t req = sum_pref + need_gaps;
            if ((int64_t)avail_m < req) {
                int64_t deficit = req - (int64_t)avail_m;
                if (deficit >= room_all) {
                    for (uint32_t j = 0u; j < vcnt; ++j) {
                        sz_v[j] = mn_v[j];
                    }
                    sum_pref -= room_all;
                } else if (n_sw0 == 1u && deficit <= room_t0) {
                    sz_v[last_sw0] -= (int32_t)deficit;
                    sum_pref -= deficit;
                } else {
                    for (int tier = 0; tier < 2 && deficit > 0; ++tier) {
                        for (uint32_t iter = 0u; iter < vcnt && deficit > 0; ++iter) {
                            uint64_t rem_sw = 0u;
                            for (uint32_t j = 0u; j < vcnt; ++j) {
                                if (sz_v[j] > mn_v[j]) {
                                    rem_sw += (tier == 0) ? sw_v[j] : 256u;
                                }
                            }
                            if (rem_sw == 0u) {
                                break;
                            }
                            bool any_clamped = false;
                            int64_t pass_def = deficit;
                            for (uint32_t j = 0u; j < vcnt && deficit > 0 && rem_sw > 0u; ++j) {
                                int32_t room = sz_v[j] - mn_v[j];
                                if (room <= 0) {
                                    continue;
                                }
                                uint32_t sw = (tier == 0) ? sw_v[j] : 256u;
                                if (sw == 0u) {
                                    continue;
                                }
                                int64_t cut =
                                    (sw == rem_sw)
                                        ? pass_def
                                        : ((pass_def * (int64_t)sw + (int64_t)rem_sw - 1) /
                                           (int64_t)rem_sw);
                                if (cut >= room) {
                                    cut = room;
                                    any_clamped = true;
                                }
                                if (cut > deficit) {
                                    cut = deficit;
                                }
                                sz_v[j] -= (int32_t)cut;
                                sum_pref -= cut;
                                deficit -= cut;
                                pass_def -= cut;
                                rem_sw -= sw;
                            }
                            if (!any_clamped) {
                                break;
                            }
                        }
                    }
                }
                if (sum_pref > (int64_t)avail_m) {
                    int64_t rem_av = avail_m, rem_c = sum_pref;
                    sum_pref = 0;
                    for (uint32_t j = 0u; j < vcnt; ++j) {
                        if (sz_v[j] <= 0 || rem_c <= 0) {
                            sz_v[j] = 0;
                            continue;
                        }
                        int32_t sc = (sz_v[j] == rem_c)
                                         ? (int32_t)rem_av
                                         : (int32_t)((rem_av * (int64_t)sz_v[j]) / rem_c);
                        rem_c -= sz_v[j];
                        rem_av -= sc;
                        sz_v[j] = sc;
                        sum_pref += sc;
                    }
                }
            }
            int32_t tot_gap =
                ly_min_i32(need_gaps, ly_max_i32(0, (int32_t)((int64_t)avail_m - sum_pref)));
            bool std_gap = (tot_gap == need_gaps);
            int32_t g_bas =
                (!std_gap && vcnt > 1u) ? (int32_t)((uint32_t)tot_gap / (vcnt - 1u)) : gap;
            int32_t g_rem =
                (!std_gap && vcnt > 1u) ? (int32_t)((uint32_t)tot_gap % (vcnt - 1u)) : 0;
            int32_t cur_m = 0;
            GB_LAYOUT_NOVECTOR
            for (uint32_t j = 0u; j < vcnt; ++j) {
                uint32_t c = cs_v[j];
                const struct ly_hot_node *hc = &ctx->hot[c];
                int32_t ma = ly_min_i32(avail_m, cur_m);
                int32_t mb = ly_clamp_i32(ly_sat_add_sp(cur_m, sz_v[j]), ma, avail_m);
                int32_t c_sz =
                    (align_c == GB_LAYOUT_ALIGN_STRETCH)
                        ? ly_min_i32(avail_x, horiz ? ly_max_h_s(ctx, c) : ly_max_w_s(ctx, c))
                        : ly_min_i32(horiz ? ly_pref_h_s(ctx, c) : ly_pref_w_s(ctx, c), avail_x);
                int32_t c_off = (align_c == GB_LAYOUT_ALIGN_CENTER) ? ((avail_x - c_sz) / 2)
                                : (align_c == GB_LAYOUT_ALIGN_END)  ? (avail_x - c_sz)
                                                                    : 0;
                struct gb_layout_log_box nb =
                    horiz ? (struct gb_layout_log_box){iu0 + ma, iv0 + c_off, iu0 + mb,
                                                       iv0 + c_off + c_sz}
                          : (struct gb_layout_log_box){iu0 + c_off, iv0 + ma, iu0 + c_off + c_sz,
                                                       iv0 + mb};
                bool c_cont = !unit_ch && ly_is_container_kind(ly_hot_kind(hc));
                uint32_t cr =
                    c_cont ? (uint32_t)((const uint16_t *)ctx->slot_cont_rank)[c] : LY_NO_U32;
                ly_place_or_coalesce_child(ctx, c, c_cont, cr, LY_ST_VIS, nb, scale_120, pclip,
                                           is_cold, snap_inline, &sh_s0, &sh_s1, &sh_du, &sh_dv,
                                           snapped_acc);
                cur_m =
                    (j + 1u < vcnt)
                        ? ly_sat_add_sp(
                              mb, std_gap ? gap : (g_bas + (((int32_t)(j + 1u) <= g_rem) ? 1 : 0)))
                        : mb;
            }
            if (sh_s0 < sh_s1) {
                ly_rigid_translate_slice(ctx, sh_s0, sh_s1, sh_du, sh_dv, scale_120, pclip,
                                         snap_inline, snapped_acc);
            }
            return;
        }
    } else if (__builtin_expect(
                   (opf & LY_OPF_SMALL_BOX8) != 0u && pre_sizes == nullptr && !wide_ids, 0)) {
        bool horiz = (ax == GB_LAYOUT_AXIS_ROW);
        ly_layout_small_grow_hfw(ctx, op, u, cnt, unit_ch, horiz, align_c, iu0, iv0, avail_w,
                                 horiz ? avail_w : avail_h, horiz ? avail_h : avail_w, gap,
                                 scale_120, pclip, is_cold, snap_inline, snapped_acc);
        return;
    }

    /* 1. VIEW_THAT_FITS */
    if (__builtin_expect(kind == GB_LAYOUT_KIND_VIEW_THAT_FITS, 0)) {
        uint8_t min_ord = (uint8_t)(ctx->cur_state[u] >> LY_ST_VAR_SHIFT);
        uint32_t last_vis_i = cnt;
        for (uint32_t i = 0u; i < cnt; ++i) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) != 0u) {
                last_vis_i = i;
            }
        }
        bool chosen = false;
        uint8_t vis_ord = 0u;
        for (uint32_t i = 0u; i < cnt; ++i) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                ly_hide_subtree(ctx, c, snap_inline, snapped_acc);
                continue;
            }
            int32_t cpw = ly_pref_w_s(ctx, c);
            int32_t cph = ((ctx->hot[c].flags & LY_FL_HAS_HFW) != 0u)
                              ? ly_eval_hfw(ctx, c, avail_w, ctx->scratch_top)
                              : ly_pref_h_s(ctx, c);
            bool fits = (vis_ord >= min_ord) && (cpw <= avail_w) && (cph <= avail_h);
            if (!chosen && (fits || i == last_vis_i)) {
                chosen = true;
                struct gb_layout_log_box nb = {iu0, iv0, iu1, iv1};
                bool c_cont = ly_is_container_kind(ly_hot_kind(&ctx->hot[c]));
                uint32_t cr = c_cont ? ly_slot_rank(ctx, c) : LY_NO_U32;
                uint32_t sh0 = 0u, sh1 = 0u;
                int32_t sdu = 0, sdv = 0;
                ly_place_or_coalesce_child(ctx, c, c_cont, cr, LY_ST_VIS, nb, scale_120, pclip,
                                           is_cold, snap_inline, &sh0, &sh1, &sdu, &sdv,
                                           snapped_acc);
                if (sh0 < sh1) {
                    ly_rigid_translate_slice(ctx, sh0, sh1, sdu, sdv, scale_120, pclip, snap_inline,
                                             snapped_acc);
                }
            } else {
                ly_hide_subtree(ctx, c, snap_inline, snapped_acc);
            }
            vis_ord++;
        }
        if (__builtin_expect(ctx->ext_state != nullptr && ctx->ext_state->active_len_count > 0u,
                             0)) {
            ly_sync_children_f64_from_log_box(ctx, op, u, cnt, unit_ch, (double)avail_w / 120.0,
                                              (double)avail_h / 120.0);
        }
        return;
    }

    /* 2. BAR_TRIBAND (`START | CENTER | END`, bounded <= 1 call depth) */
    if (kind == GB_LAYOUT_KIND_BAR_TRIBAND) {
        bool horiz = (ax != GB_LAYOUT_AXIS_COL);
        int32_t W = horiz ? avail_w : avail_h;
        const struct ly_css_ext *ce_tb = ly_css_get_h(ctx, ly_op_handle(op));
        bool tb_last_first =
            (ce_tb != nullptr && (ce_tb->css_flags & GB_LAYOUT_ELIDE_LAST_FIRST) != 0u);

        int32_t band_s[3] = {-1, -1, -1}, band_r[3] = {-1, -1, -1};
        if (__builtin_expect((opf & LY_OPF_FAST_TRIBAR) != 0u && !wide_ids, 1)) {
            for (uint32_t b = 0u; b < 3u; ++b) {
                uint32_t cs = (uint32_t)fch16[b];
                band_s[b] = (int32_t)cs;
                band_r[b] = (int32_t)((const uint16_t *)ctx->slot_cont_rank)[cs];
            }
        } else {
            ly_select_triband_slots(ctx, op, u, cnt, unit_ch, band_s, band_r);
        }

        bool use_joint = ly_css_triband_parent_ok(ce_tb);
        bool any_band_hyst = false;
        int32_t q_bw[3] = {0, 0, 0};
        uint32_t q_bvis[3] = {0u, 0u, 0u}, max_mods = 0u;
        bool check_hyst = (!is_cold && ctx->active_hyst_count > 0u);

        for (uint8_t b = 0u; b < 3u; ++b) {
            if (band_s[b] < 0) {
                continue;
            }
            uint32_t bn = (uint32_t)band_s[b];
            const struct ly_hot_node *hbn = &ctx->hot[bn];
            if ((hbn->flags & LY_FL_SPEC_VIS) != 0u) {
                q_bw[b] = horiz ? ly_pref_w_s(ctx, bn) : ly_pref_h_s(ctx, bn);
                if (q_bw[b] > 0 || (band_r[b] >= 0 && ly_op_cnt(&ctx->ops[band_r[b]]) > 0u)) {
                    q_bvis[b] = 1u;
                }
            }
            if (band_r[b] < 0 || ly_op_kind(&ctx->ops[band_r[b]]) != GB_LAYOUT_KIND_CONTAINER ||
                ly_op_axis(&ctx->ops[band_r[b]]) != ax ||
                !ly_css_triband_band_ok(ly_css_get_h(ctx, ly_op_handle(&ctx->ops[band_r[b]])))) {
                use_joint = false;
                continue;
            }
            const struct ly_cont_op *bop = &ctx->ops[band_r[b]];
            uint32_t bcnt = ly_op_cnt(bop);
            max_mods += bcnt;
            if (__builtin_expect(check_hyst, 0)) {
                bool bu = (ly_op_flags(bop) & LY_OPF_UNIT_CH) != 0u;
                for (uint32_t j = 0u; j < bcnt; ++j) {
                    uint32_t mc = bu ? (bn + 1u + j) : ly_fch_get(ctx, bop->ch_off + j);
                    if ((ctx->hot[mc].flags & LY_FL_HAS_VAR) != 0u) {
                        uint32_t vi = ctx->cold[ly_slot_h(ctx, mc)].var_idx;
                        if (vi != LY_NO_U32 && ctx->var_pool[vi].prev_variant > 0u) {
                            any_band_hyst = true;
                            break;
                        }
                    }
                }
            }
        }

        int32_t q_igap = ly_triband_igap(q_bvis, gap);
        bool fast_fit = !any_band_hyst && ((int64_t)q_bw[0] + q_bw[1] + q_bw[2] + q_igap <= W);

        uint32_t saved_top = ctx->scratch_top;
        if (saved_top + max_mods > ctx->scratch_cap_nodes) {
            use_joint = false;
        }
        ly_item_ref *mod_refs = &ctx->scratch_refs[saved_top];
        int32_t *mod_sizes = &ctx->scratch_sz[saved_top];
        uint8_t *mod_vars = &ctx->scratch_var[saved_top];
        if (!fast_fit && use_joint) {
            ctx->scratch_top = saved_top + max_mods;
        }

        int32_t bw[3] = {0, 0, 0}, band_igap[3] = {0, 0, 0}, band_pad[3] = {0, 0, 0};
        uint32_t bvis[3] = {0u, 0u, 0u}, b_mstart[3] = {0u, 0u, 0u}, b_mcnt[3] = {0u, 0u, 0u},
                 total_mods = 0u;

        if (fast_fit) {
            for (uint8_t b = 0u; b < 3u; ++b) {
                bw[b] = q_bw[b];
                bvis[b] = q_bvis[b];
            }
            use_joint = false;
        } else if (use_joint) {
            for (uint8_t b = 0u; b < 3u; ++b) {
                b_mstart[b] = total_mods;
                if (band_s[b] < 0) {
                    continue;
                }
                uint32_t bn = (uint32_t)band_s[b];
                const struct ly_cont_op *bop = &ctx->ops[band_r[b]];
                int32_t bpl, bpr, bpt, bpb, bg;
                ly_op_spacings(ctx, bop, &bpl, &bpr, &bpt, &bpb, &bg);
                band_igap[b] = bg;
                band_pad[b] = horiz ? (bpl + bpr) : (bpt + bpb);
                uint32_t bcnt = ly_op_cnt(bop);
                bool bu = (ly_op_flags(bop) & LY_OPF_UNIT_CH) != 0u;
                for (uint32_t j = 0u; j < bcnt; ++j) {
                    mod_refs[total_mods++] =
                        ly_iref(bu ? (bn + 1u + j) : ly_fch_get(ctx, bop->ch_off + j), b);
                }
                b_mcnt[b] = bcnt;
            }
        }

        if (!fast_fit && use_joint && total_mods > 0u) {
            int32_t pad_sum = band_pad[0] + band_pad[1] + band_pad[2];
            ly_solve_items_1d(ctx, r, mod_refs, total_mods, band_igap, gap, true, horiz,
                              tb_last_first, false, ly_max_i32(0, W - pad_sum), is_cold, true,
                              mod_sizes, mod_vars);
            for (uint8_t b = 0u; b < 3u; ++b) {
                if (band_s[b] < 0) {
                    continue;
                }
                int64_t sum_m = 0;
                uint32_t vc = 0u;
                for (uint32_t j = 0u; j < b_mcnt[b]; ++j) {
                    uint32_t im = b_mstart[b] + j;
                    if ((mod_vars[im] & 0x80u) == 0u) {
                        vc++;
                        sum_m += mod_sizes[im];
                    }
                }
                bvis[b] = vc;
                if (vc > 0u) {
                    int64_t g64 = (vc > 1u) ? (int64_t)(vc - 1u) * (int64_t)band_igap[b] : 0;
                    bw[b] = ly_sat_add_sp(sum_m + g64, band_pad[b]);
                }
            }
        } else if (!fast_fit) {
            ly_item_ref b_refs[3];
            uint32_t bc = 0u;
            int32_t zgap[3] = {0, 0, 0}, b_sz[3] = {0, 0, 0};
            uint8_t b_vr[3] = {0, 0, 0};
            for (uint8_t b = 0u; b < 3u; ++b) {
                if (band_s[b] >= 0) {
                    b_refs[bc++] = ly_iref((uint32_t)band_s[b], b);
                }
            }
            ly_solve_items_1d(ctx, LY_NO_U32, b_refs, bc, zgap, gap, true, horiz, tb_last_first,
                              false, W, is_cold, true, b_sz, b_vr);
            for (uint32_t i = 0u; i < bc; ++i) {
                bw[ly_iref_band(b_refs[i])] = b_sz[i];
                bvis[ly_iref_band(b_refs[i])] = 1u;
            }
            use_joint = false;
        }

        if (use_joint) {
            ly_op_or_flags(op, LY_OPF_LAST_JOINT);
        } else {
            ly_op_bic_flags(op, LY_OPF_LAST_JOINT);
        }

        int32_t rem_after = ly_max_i32(0, (int32_t)((int64_t)W - ((int64_t)bw[0] + bw[1] + bw[2])));
        int32_t ngl = (bvis[0] > 0u && bvis[1] > 0u) ? gap : 0;
        int32_t ngr = (bvis[1] > 0u && bvis[2] > 0u) ? gap : 0;
        int32_t g_L = 0, g_R = 0;
        if (ngl + ngr > 0) {
            if (rem_after >= ngl + ngr) {
                g_L = ngl;
                g_R = ngr;
            } else {
                g_L = (int32_t)((int64_t)rem_after * ngl / (ngl + ngr));
                g_R = rem_after - g_L;
            }
        }
        if ((int64_t)bw[0] + g_L + bw[1] + g_R + bw[2] > (int64_t)W) {
            int64_t tot = (int64_t)bw[0] + bw[1] + bw[2];
            if (tot > 0) {
                bw[0] = (int32_t)((int64_t)W * bw[0] / tot);
                bw[1] =
                    (int32_t)((int64_t)(W - bw[0]) * bw[1] / ly_max_i32(1, (int32_t)(tot - bw[0])));
                bw[2] = ly_max_i32(0, W - bw[0] - bw[1]);
            }
        }

        int32_t lo_C = bw[0] + g_L, hi_C = ly_max_i32(lo_C, W - bw[2] - g_R - bw[1]);
        int32_t x_C = ly_clamp_i32((W - bw[1]) / 2, lo_C, hi_C);
        int32_t x_E = ly_max_i32(x_C + bw[1] + g_R, W - bw[2]);
        if (x_E + bw[2] > W) {
            bw[2] = ly_max_i32(0, W - x_E);
        }

        const int32_t starts[3] = {0, x_C, x_E};
        for (uint8_t b = 0u; b < 3u; ++b) {
            if (band_s[b] < 0) {
                continue;
            }
            uint32_t bn = (uint32_t)band_s[b];
            const struct ly_hot_node *hb = &ctx->hot[bn];
            if ((hb->flags & LY_FL_SPEC_VIS) == 0u) {
                ly_hide_subtree(ctx, bn, snap_inline, snapped_acc);
                continue;
            }
            int32_t a = starts[b], b_end = starts[b] + bw[b];
            if (rtl && horiz) {
                int32_t ma = W - b_end, mb = W - a;
                a = ma;
                b_end = mb;
            }
            int32_t cross_av = horiz ? avail_h : avail_w;
            int32_t cross_pf = horiz ? ly_pref_h_s(ctx, bn) : ly_pref_w_s(ctx, bn);
            if (horiz && (hb->flags & LY_FL_HAS_HFW) != 0u) {
                cross_pf = ly_eval_hfw(ctx, bn, b_end - a, ctx->scratch_top);
            }
            int32_t cross_mx = horiz ? ly_max_h_s(ctx, bn) : ly_max_w_s(ctx, bn);
            enum gb_layout_align eff_a = ly_child_align_s(ctx, bn, align_c);
            int32_t c_sz = (eff_a == GB_LAYOUT_ALIGN_STRETCH) ? ly_min_i32(cross_av, cross_mx)
                                                              : ly_min_i32(cross_pf, cross_av);
            int32_t c_off = (eff_a == GB_LAYOUT_ALIGN_CENTER) ? ((cross_av - c_sz) / 2)
                            : (eff_a == GB_LAYOUT_ALIGN_END)  ? (cross_av - c_sz)
                                                              : 0;

            struct gb_layout_log_box ob = ctx->log_box[bn];
            struct gb_layout_log_box nb =
                horiz ? (struct gb_layout_log_box){iu0 + a, iv0 + c_off, iu0 + b_end,
                                                   iv0 + c_off + c_sz}
                      : (struct gb_layout_log_box){iu0 + c_off, iv0 + a, iu0 + c_off + c_sz,
                                                   iv0 + b_end};

            bool bn_cont = (band_r[b] >= 0);
            bool bn_driven =
                bn_cont && ((ly_op_flags(&ctx->ops[band_r[b]]) & LY_OPF_DRIVEN_BAND) != 0u);
            bool bn_dirty = bn_cont && ly_bit_test(ctx->dirty_layout_rank, (uint32_t)band_r[b]);

            if (!is_cold && !use_joint && !bn_dirty && ctx->cur_state[bn] == LY_ST_VIS &&
                (ob.u1 - ob.u0) == (nb.u1 - nb.u0) && (ob.v1 - ob.v0) == (nb.v1 - nb.v0)) {
                if (bn_cont) {
                    ly_bit_clr(ctx->dirty_layout_rank, (uint32_t)band_r[b]);
                }
                ly_rigid_translate_subtree(ctx, bn, nb.u0 - ob.u0, nb.v0 - ob.v0, scale_120, pclip,
                                           snap_inline, snapped_acc);
                continue;
            }

            ctx->cur_state[bn] = LY_ST_VIS;
            ctx->log_box[bn] = nb;
            if (__builtin_expect(ctx->ext_state != nullptr && ctx->ext_state->active_len_count > 0u,
                                 0)) {
                ly_sync_one_f64_from_log_box(ctx, bn, (double)avail_w / 120.0,
                                             (double)avail_h / 120.0);
            }
            if (snap_inline) {
                ly_snap_and_finish_one(ctx, bn, scale_120, pclip, true);
                (*snapped_acc)++;
            }
            if (bn_driven) {
                ly_bit_clr(ctx->dirty_layout_rank, (uint32_t)band_r[b]);
                ly_layout_op(ctx, (uint32_t)band_r[b], scale_120, surf_clip, is_cold, snap_inline,
                             use_joint ? &mod_sizes[b_mstart[b]] : nullptr,
                             use_joint ? &mod_vars[b_mstart[b]] : nullptr, snapped_acc);
            } else if (bn_cont) {
                ly_bit_set(ctx->dirty_layout_rank, (uint32_t)band_r[b]);
            }
        }

        uint32_t extra_start = ((opf & LY_OPF_FAST_TRIBAR) != 0u) ? 3u : 0u;
        if (__builtin_expect(cnt > extra_start, 0)) {
            uint32_t sh0 = 0u, sh1 = 0u;
            int32_t sdu = 0, sdv = 0;
            for (uint32_t i = extra_start; i < cnt; ++i) {
                uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
                if ((int32_t)c == band_s[0] || (int32_t)c == band_s[1] || (int32_t)c == band_s[2]) {
                    continue;
                }
                if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                    if (sh0 < sh1) {
                        ly_rigid_translate_slice(ctx, sh0, sh1, sdu, sdv, scale_120, pclip,
                                                 snap_inline, snapped_acc);
                        sh0 = sh1 = 0u;
                    }
                    ly_hide_subtree(ctx, c, snap_inline, snapped_acc);
                    continue;
                }
                int32_t cw = ly_min_i32(ly_pref_w_s(ctx, c), avail_w);
                int32_t ch_h = ((ctx->hot[c].flags & LY_FL_HAS_HFW) != 0u)
                                   ? ly_min_i32(ly_eval_hfw(ctx, c, cw, ctx->scratch_top), avail_h)
                                   : ly_min_i32(ly_pref_h_s(ctx, c), avail_h);
                struct gb_layout_log_box nb = {iu0, iv0, iu0 + cw, iv0 + ch_h};
                bool c_cont = ly_is_container_kind(ly_hot_kind(&ctx->hot[c]));
                uint32_t cr = c_cont ? ly_slot_rank(ctx, c) : LY_NO_U32;
                ly_place_or_coalesce_child(ctx, c, c_cont, cr, LY_ST_VIS, nb, scale_120, pclip,
                                           is_cold, snap_inline, &sh0, &sh1, &sdu, &sdv,
                                           snapped_acc);
            }
            if (sh0 < sh1) {
                ly_rigid_translate_slice(ctx, sh0, sh1, sdu, sdv, scale_120, pclip, snap_inline,
                                         snapped_acc);
            }
            if (__builtin_expect(ctx->ext_state != nullptr && ctx->ext_state->active_len_count > 0u,
                                 0)) {
                ly_sync_children_f64_from_log_box(ctx, op, u, cnt, unit_ch, (double)avail_w / 120.0,
                                                  (double)avail_h / 120.0);
            }
        }
        ctx->scratch_top = saved_top;
        return;
    }

    /* 3. SCROLL */
    if (__builtin_expect(ax == GB_LAYOUT_AXIS_SCROLL, 0)) {
        ly_layout_scroll_box(ctx, op, u, cnt, unit_ch, rtl, align_c, iu0, iv0, avail_w, avail_h,
                             col_gap, row_gap, scale_120, pclip, is_cold, snap_inline, snapped_acc);
        return;
    }

    /* 4. OVERLAY */
    if (ax == GB_LAYOUT_AXIS_OVERLAY) {
        for (uint32_t i = 0u; i < cnt; ++i) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                ly_hide_subtree(ctx, c, snap_inline, snapped_acc);
                continue;
            }
            int32_t ml, mr, mt, mb;
            ly_child_margins_s(ctx, c, &ml, &mr, &mt, &mb);
            enum gb_layout_align eff_a = ly_child_align_s(ctx, c, align_c);
            int32_t aw_c = ly_max_i32(0, avail_w - ml - mr);
            int32_t ah_c = ly_max_i32(0, avail_h - mt - mb);
            int32_t cw = ly_should_stretch_s(ctx, c, eff_a, false)
                             ? ly_min_i32(aw_c, ly_max_w_s(ctx, c))
                             : ly_min_i32(ly_pref_w_s(ctx, c), aw_c);
            int32_t rh = ((ctx->hot[c].flags & LY_FL_HAS_HFW) != 0u)
                             ? ly_eval_hfw(ctx, c, cw, ctx->scratch_top)
                             : ly_pref_h_s(ctx, c);
            int32_t ch_h = ly_should_stretch_s(ctx, c, eff_a, true)
                               ? ly_min_i32(ah_c, ly_max_h_s(ctx, c))
                               : ly_min_i32(rh, ah_c);
            int32_t ox = ml + ((just_m == GB_LAYOUT_JUSTIFY_CENTER) ? ((aw_c - cw) / 2)
                               : (just_m == GB_LAYOUT_JUSTIFY_END)  ? (aw_c - cw)
                                                                    : 0);
            int32_t oy = mt + ((eff_a == GB_LAYOUT_ALIGN_CENTER) ? ((ah_c - ch_h) / 2)
                               : (eff_a == GB_LAYOUT_ALIGN_END)  ? (ah_c - ch_h)
                                                                 : 0);
            ctx->cur_state[c] = LY_ST_VIS;
            ctx->log_box[c] =
                (struct gb_layout_log_box){iu0 + ox, iv0 + oy, iu0 + ox + cw, iv0 + oy + ch_h};
            if (snap_inline) {
                ly_snap_and_finish_one(ctx, c, scale_120, pclip, true);
                (*snapped_acc)++;
            }
            if (ly_is_container_kind(ly_hot_kind(&ctx->hot[c]))) {
                ly_bit_set(ctx->dirty_layout_rank, ly_slot_rank(ctx, c));
            }
        }
        return;
    }

    /* 5. GRID */
    if (ax == GB_LAYOUT_AXIS_GRID) {
        uint32_t cols = (op->grid_cols > 0u) ? (uint32_t)op->grid_cols : 1u;
        int64_t cgaps = (int64_t)(cols - 1u) * (int64_t)col_gap;
        int32_t usable_w = (cgaps >= (int64_t)avail_w) ? 0 : (avail_w - (int32_t)cgaps);
        int32_t cur_v = iv0;
        uint32_t i = 0u;
        while (i < cnt) {
            uint32_t i_start = i, rc = 0u;
            int32_t row_h = 0;
            while (i < cnt && rc < cols) {
                uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
                i++;
                if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                    ly_hide_subtree(ctx, c, snap_inline, snapped_acc);
                    continue;
                }
                int32_t ml, mr, mt, mb;
                ly_child_margins_s(ctx, c, &ml, &mr, &mt, &mb);
                int32_t cell_w = (int32_t)((int64_t)usable_w * (int64_t)(rc + 1u) / (int64_t)cols) -
                                 (int32_t)((int64_t)usable_w * (int64_t)rc / (int64_t)cols);
                int32_t cw_in = ly_max_i32(0, cell_w - ml - mr);
                int32_t ch = ((ctx->hot[c].flags & LY_FL_HAS_HFW) != 0u)
                                 ? ly_eval_hfw(ctx, c, cw_in, ctx->scratch_top)
                                 : ly_pref_h_s(ctx, c);
                int32_t oh = ly_max_i32(0, ch + mt + mb);
                if (oh > row_h) {
                    row_h = oh;
                }
                rc++;
            }
            if (rc == 0u) {
                break;
            }
            if (cur_v + row_h > iv1) {
                row_h = ly_max_i32(0, iv1 - cur_v);
            }
            int32_t cur_u = iu0;
            uint32_t ci = 0u;
            for (uint32_t j = i_start; j < i; ++j) {
                uint32_t cs = unit_ch ? (u + 1u + j) : ly_fch_get(ctx, op->ch_off + j);
                if ((ctx->hot[cs].flags & LY_FL_SPEC_VIS) == 0u) {
                    continue;
                }
                int32_t ml, mr, mt, mb;
                ly_child_margins_s(ctx, cs, &ml, &mr, &mt, &mb);
                int32_t nw = (int32_t)((int64_t)usable_w * (int64_t)(ci + 1u) / (int64_t)cols) -
                             (int32_t)((int64_t)usable_w * (int64_t)ci / (int64_t)cols);
                ctx->cur_state[cs] = LY_ST_VIS;
                int32_t ua = rtl ? (iu1 - (cur_u - iu0) - nw) : cur_u;
                int32_t xa = ua + ml, xb = ly_max_i32(xa, ua + nw - mr);
                int32_t ya = cur_v + mt, yb = ly_max_i32(ya, cur_v + row_h - mb);
                ctx->log_box[cs] = (struct gb_layout_log_box){xa, ya, xb, yb};
                if (snap_inline) {
                    ly_snap_and_finish_one(ctx, cs, scale_120, pclip, true);
                    (*snapped_acc)++;
                }
                if (ly_is_container_kind(ly_hot_kind(&ctx->hot[cs]))) {
                    ly_bit_set(ctx->dirty_layout_rank, ly_slot_rank(ctx, cs));
                }
                cur_u += nw + col_gap;
                ci++;
            }
            cur_v = ly_min_i32(iv1, cur_v + row_h + row_gap);
        }
        return;
    }

    /* 6. FLOW */
    if (ax == GB_LAYOUT_AXIS_FLOW) {
        int32_t cur_u = 0, cur_v = iv0, line_h = 0;
        for (uint32_t i = 0u; i < cnt; ++i) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                ly_hide_subtree(ctx, c, snap_inline, snapped_acc);
                continue;
            }
            int32_t ml, mr, mt, mb;
            ly_child_margins_s(ctx, c, &ml, &mr, &mt, &mb);
            int32_t cw = ly_min_i32(ly_pref_w_s(ctx, c), ly_max_i32(0, avail_w - ml - mr));
            int32_t ow = ly_max_i32(0, cw + ml + mr);
            int32_t rh = ((ctx->hot[c].flags & LY_FL_HAS_HFW) != 0u)
                             ? ly_eval_hfw(ctx, c, cw, ctx->scratch_top)
                             : ly_pref_h_s(ctx, c);
            int32_t ch_h = ly_min_i32(rh, ly_max_i32(0, iv1 - cur_v - mt - mb));
            if (cur_u > 0 && cur_u + ow > avail_w) {
                cur_v = ly_min_i32(iv1, cur_v + line_h + row_gap);
                cur_u = 0;
                line_h = 0;
                ch_h = ly_min_i32(rh, ly_max_i32(0, iv1 - cur_v - mt - mb));
            }
            int32_t ua = rtl ? (iu1 - cur_u - mr - cw) : (iu0 + cur_u + ml);
            ctx->cur_state[c] = LY_ST_VIS;
            ctx->log_box[c] =
                (struct gb_layout_log_box){ua, cur_v + mt, ua + cw, cur_v + mt + ch_h};
            if (snap_inline) {
                ly_snap_and_finish_one(ctx, c, scale_120, pclip, true);
                (*snapped_acc)++;
            }
            if (ly_is_container_kind(ly_hot_kind(&ctx->hot[c]))) {
                ly_bit_set(ctx->dirty_layout_rank, ly_slot_rank(ctx, c));
            }
            cur_u += ow + col_gap;
            int32_t oh = ly_max_i32(0, ch_h + mt + mb);
            if (oh > line_h) {
                line_h = oh;
            }
        }
        return;
    }

    /* 7. CSS Wrapping ROW / COL (`GB_LAYOUT_CSS_WRAP`) */
    const struct ly_css_ext *ce_u = ly_css_get_h(ctx, ly_op_handle(op));
    if (__builtin_expect(ce_u != nullptr && (ce_u->css_flags & GB_LAYOUT_CSS_WRAP) != 0u &&
                             pre_sizes == nullptr,
                         0)) {
        ly_layout_wrap_box(ctx, op, u, cnt, unit_ch, ax == GB_LAYOUT_AXIS_ROW, rtl, align_c, just_m,
                           (enum gb_layout_justify)ce_u->align_content, iu0, iv0, avail_w, avail_h,
                           col_gap, row_gap, scale_120, pclip, is_cold, snap_inline, snapped_acc);
        return;
    }

    /* 8. General Directional ROW / COL */
    bool horiz = (ax == GB_LAYOUT_AXIS_ROW);
    int32_t eff_gap = horiz ? col_gap : row_gap;
    int32_t avail_main = horiz ? avail_w : avail_h, avail_cross = horiz ? avail_h : avail_w;
    bool last_first = (ce_u != nullptr && (ce_u->css_flags & GB_LAYOUT_ELIDE_LAST_FIRST) != 0u);
    bool flex_overflow = (ce_u != nullptr && (ce_u->css_flags & GB_LAYOUT_CSS_FLEX_OVERFLOW) != 0u);

    bool any_child_margins = false;
    int64_t sum_main_margins = 0;
    if (__builtin_expect(ctx->active_css_count > 0u, 0)) {
        for (uint32_t i = 0u; i < cnt; ++i) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            if ((ctx->hot[c].flags & LY_FL_SPEC_VIS) == 0u) {
                continue;
            }
            int32_t ml, mr, mt, mb;
            ly_child_margins_s(ctx, c, &ml, &mr, &mt, &mb);
            if ((ml | mr | mt | mb) != 0) {
                any_child_margins = true;
                sum_main_margins +=
                    horiz ? ((int64_t)ml + (int64_t)mr) : ((int64_t)mt + (int64_t)mb);
            }
        }
    }
    int64_t avail_mb64 = (int64_t)avail_main - sum_main_margins;
    int32_t avail_main_boxes = any_child_margins
                                   ? ((avail_mb64 <= 0)                   ? 0
                                      : (avail_mb64 > (int64_t)LY_INF_SP) ? LY_INF_SP
                                                                          : (int32_t)avail_mb64)
                                   : avail_main;

    uint32_t saved_row_top = ctx->scratch_top;
    bool col_has_hfw = !horiz && ((ctx->hot[u].flags & LY_FL_HAS_HFW) != 0u);
    int32_t *saved_min_h = nullptr, *saved_pref_h = nullptr;
    if (__builtin_expect(col_has_hfw, 0) && saved_row_top + cnt <= ctx->scratch_cap_nodes) {
        saved_min_h = &ctx->scratch_sz[saved_row_top];
        saved_pref_h = (int32_t *)(void *)&ctx->scratch_refs[saved_row_top];
        ctx->scratch_top = saved_row_top + cnt;
        for (uint32_t i = 0u; i < cnt; ++i) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            saved_min_h[i] = ly_min_h_s(ctx, c);
            saved_pref_h[i] = ly_pref_h_s(ctx, c);
            if ((ctx->hot[c].flags & (LY_FL_SPEC_VIS | LY_FL_HAS_HFW)) ==
                (LY_FL_SPEC_VIS | LY_FL_HAS_HFW)) {
                int32_t ml, mr, mt, mb;
                ly_child_margins_s(ctx, c, &ml, &mr, &mt, &mb);
                enum gb_layout_align eff_a = ly_child_align_s(ctx, c, align_c);
                int32_t aw_c = ly_max_i32(0, avail_w - ml - mr);
                int32_t cw = ly_should_stretch_s(ctx, c, eff_a, false)
                                 ? ly_min_i32(aw_c, ly_max_w_s(ctx, c))
                                 : ly_min_i32(ly_pref_w_s(ctx, c), aw_c);
                int32_t hh = ly_eval_hfw(ctx, c, cw, ctx->scratch_top);
                ly_set_hot_env(ctx, ly_slot_h(ctx, c), c, ly_min_w_s(ctx, c), ly_pref_w_s(ctx, c),
                               ly_min_i32(saved_min_h[i], hh), hh);
            }
        }
    }

    const int32_t *sizes = pre_sizes;
    const uint8_t *vars = pre_vars;
    bool use_direct_pref = false;
    uint32_t vis_cnt = 0u;
    int64_t sum_sz64 = 0;
    int32_t max_asc = 0;
    bool row_base = horiz && ((opf & LY_OPF_BASELINE) != 0u);

    uint32_t solve_top = ctx->scratch_top;
    if (sizes == nullptr || vars == nullptr) {
        uint32_t f_vis = 0u, f_grow = 0u, f_var = 0u;
        int64_t f_pref = 0, f_room = 0;
        int32_t f_asc = 0;
        bool f_hyst = false, check_h = (!is_cold && ctx->active_hyst_count > 0u);
        GB_LAYOUT_NOVECTOR
        for (uint32_t i = 0u; i < cnt; ++i) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            const struct ly_hot_node *hc = &ctx->hot[c];
            if ((hc->flags & LY_FL_SPEC_VIS) == 0u) {
                continue;
            }
            f_vis++;
            int32_t cp = horiz ? ly_pref_w_s(ctx, c) : ly_pref_h_s(ctx, c);
            int32_t cm = horiz ? ly_min_w_s(ctx, c) : ly_min_h_s(ctx, c);
            f_pref += cp;
            if (cp > cm) {
                f_room += (cp - cm);
            }
            f_grow |= hc->grow_enc;
            f_var |= (hc->flags & LY_FL_HAS_VAR);
            if (__builtin_expect(row_base, 0)) {
                int32_t asc = ly_ascent_sp_s(ctx, c);
                if (asc != INT32_MIN && asc > f_asc) {
                    f_asc = asc;
                }
            }
            if (__builtin_expect(check_h && (hc->flags & LY_FL_HAS_VAR) != 0u, 0)) {
                uint32_t vi = ctx->cold[ly_slot_h(ctx, c)].var_idx;
                if (vi != LY_NO_U32 && ctx->var_pool[vi].prev_variant > 0u) {
                    f_hyst = true;
                }
            }
        }
        int64_t f_gaps = (f_vis > 1u) ? (int64_t)(f_vis - 1u) * (int64_t)eff_gap : 0;
        if ((!f_hyst && !col_has_hfw &&
             ((f_grow == 0u && (int64_t)avail_main_boxes >= f_pref + f_gaps) ||
              (!flex_overflow && f_var == 0u && f_room == 0 &&
               (int64_t)avail_main_boxes >= f_pref))) ||
            solve_top + cnt > ctx->scratch_cap_nodes) {
            use_direct_pref = true;
            vis_cnt = f_vis;
            sum_sz64 = f_pref;
            max_asc = f_asc;
        } else {
            ly_item_ref *refs = &ctx->scratch_refs[solve_top];
            int32_t *sz_buf = &ctx->scratch_sz[solve_top];
            uint8_t *vr_buf = &ctx->scratch_var[solve_top];
            for (uint32_t i = 0u; i < cnt; ++i) {
                refs[i] = ly_iref(unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i), 0u);
            }
            ctx->scratch_top = solve_top + cnt;
            int32_t bgap[3] = {eff_gap, 0, 0};
            ly_solve_items_1d(ctx, (col_has_hfw || any_child_margins) ? LY_NO_U32 : r, refs, cnt,
                              bgap, 0, false, horiz, last_first, flex_overflow, avail_main_boxes,
                              is_cold, true, sz_buf, vr_buf);
            sizes = sz_buf;
            vars = vr_buf;
        }
    }

    if (__builtin_expect(saved_min_h != nullptr, 0)) {
        for (uint32_t i = 0u; i < cnt; ++i) {
            uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
            if ((ctx->hot[c].flags & LY_FL_HAS_HFW) != 0u) {
                ly_set_hot_env(ctx, ly_slot_h(ctx, c), c, ly_min_w_s(ctx, c), ly_pref_w_s(ctx, c),
                               saved_min_h[i], saved_pref_h[i]);
            }
        }
    }

    if (!use_direct_pref) {
        sum_main_margins = 0;
        GB_LAYOUT_NOVECTOR
        for (uint32_t i = 0u; i < cnt; ++i) {
            if ((vars[i] & 0x80u) != 0u) {
                continue;
            }
            vis_cnt++;
            sum_sz64 += sizes[i];
            if (__builtin_expect(any_child_margins, 0)) {
                uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
                int32_t ml, mr, mt, mb;
                ly_child_margins_s(ctx, c, &ml, &mr, &mt, &mb);
                sum_main_margins +=
                    horiz ? ((int64_t)ml + (int64_t)mr) : ((int64_t)mt + (int64_t)mb);
            }
            if (__builtin_expect(row_base, 0)) {
                uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
                int32_t asc = ly_ascent_sp_s(ctx, c);
                if (asc != INT32_MIN && asc > max_asc) {
                    max_asc = asc;
                }
            }
        }
    }

    int64_t total_items_m = sum_sz64 + sum_main_margins;
    int32_t sum_sz = (total_items_m > (int64_t)LY_INF_SP) ? LY_INF_SP
                     : (total_items_m < 0)                ? 0
                                                          : (int32_t)total_items_m;
    int32_t rem_gaps = ly_max_i32(0, avail_main - sum_sz);
    int64_t ng64 = (vis_cnt > 1u) ? (int64_t)(vis_cnt - 1u) * (int64_t)eff_gap : 0;
    int32_t need_gaps = (ng64 > (int64_t)LY_INF_SP) ? LY_INF_SP : (int32_t)ng64;
    int32_t gap_budget = flex_overflow ? need_gaps : ly_min_i32(need_gaps, rem_gaps);

    int32_t cur_main = 0;
    if (flex_overflow && (int64_t)avail_main < (int64_t)sum_sz + (int64_t)need_gaps) {
        int64_t neg_slack64 = (int64_t)avail_main - (int64_t)sum_sz - (int64_t)need_gaps;
        int32_t neg_slack = (neg_slack64 < -(int64_t)LY_INF_SP) ? -LY_INF_SP : (int32_t)neg_slack64;
        if (just_m == GB_LAYOUT_JUSTIFY_END) {
            cur_main = neg_slack;
        } else if (just_m == GB_LAYOUT_JUSTIFY_CENTER) {
            cur_main = neg_slack / 2;
        }
    } else {
        int32_t free_slack = ly_max_i32(0, avail_main - sum_sz - gap_budget);
        ly_distribute_justify(just_m, free_slack, vis_cnt, &cur_main, &gap_budget);
    }

    bool exact_gap = (gap_budget == need_gaps);
    int32_t gap_base = eff_gap, gap_rem = 0;
    if (!exact_gap && vis_cnt > 1u) {
        gap_base = (int32_t)((uint32_t)gap_budget / (vis_cnt - 1u));
        gap_rem = (int32_t)((uint32_t)gap_budget % (vis_cnt - 1u));
    }

    uint32_t sh_s0 = 0u, sh_s1 = 0u, vis_seen = 0u;
    int32_t sh_du = 0, sh_dv = 0;

    for (uint32_t i = 0u; i < cnt; ++i) {
        uint32_t c = unit_ch ? (u + 1u + i) : ly_fch_get(ctx, op->ch_off + i);
        const struct ly_hot_node *hc = &ctx->hot[c];
        uint8_t raw_v = use_direct_pref ? 0u : vars[i];
        uint8_t vk = (uint8_t)(raw_v & 0x7Fu);
        bool vis = use_direct_pref ? ((hc->flags & LY_FL_SPEC_VIS) != 0u) : ((raw_v & 0x80u) == 0u);
        if (!vis) {
            if (sh_s0 < sh_s1) {
                ly_rigid_translate_slice(ctx, sh_s0, sh_s1, sh_du, sh_dv, scale_120, pclip,
                                         snap_inline, snapped_acc);
                sh_s0 = sh_s1 = 0u;
            }
            ctx->cur_state[c] = (uint8_t)(vk << LY_ST_VAR_SHIFT);
            ly_hide_subtree(ctx, c, snap_inline, snapped_acc);
            continue;
        }

        int32_t ml = 0, mr = 0, mt = 0, mb = 0;
        if (__builtin_expect(any_child_margins, 0)) {
            ly_child_margins_s(ctx, c, &ml, &mr, &mt, &mb);
        }
        int32_t m0 = horiz ? ml : mt, m1 = horiz ? mr : mb;
        int32_t c0 = horiz ? mt : ml, c1 = horiz ? mb : mr;

        int32_t m_sz =
            use_direct_pref ? (horiz ? ly_pref_w_s(ctx, c) : ly_pref_h_s(ctx, c)) : sizes[i];
        int32_t m_a, m_b;
        if (__builtin_expect(!any_child_margins && !flex_overflow, 1)) {
            m_a = ly_min_i32(avail_main, cur_main);
            m_b = ly_clamp_i32(ly_sat_add_sp(cur_main, m_sz), m_a, avail_main);
        } else {
            m_a = ly_sat_add_sp(cur_main, m0);
            m_b = ly_sat_add_sp(m_a, m_sz);
        }
        vis_seen++;
        int32_t step_g =
            (vis_seen < vis_cnt)
                ? (exact_gap ? eff_gap : (gap_base + (((int32_t)vis_seen <= gap_rem) ? 1 : 0)))
                : 0;
        cur_main = ly_sat_add_sp((int64_t)m_b + (int64_t)m1, step_g);

        if (__builtin_expect(rtl && horiz, 0)) {
            int32_t ra = avail_main - m_b, rb = avail_main - m_a;
            m_a = ra;
            m_b = rb;
        }

        int32_t c_pref = horiz ? ly_pref_h_s(ctx, c) : ly_pref_w_s(ctx, c);
        if (__builtin_expect(vk > 0u && (hc->flags & LY_FL_HAS_VAR) != 0u &&
                                 ly_hot_kind(hc) != GB_LAYOUT_KIND_VIEW_THAT_FITS,
                             0)) {
            uint32_t vi = ctx->cold[ly_slot_h(ctx, c)].var_idx;
            if (vi != LY_NO_U32) {
                c_pref = ctx->var_pool[vi].cross_sp[vk];
            }
        } else if (__builtin_expect(horiz && (hc->flags & LY_FL_HAS_HFW) != 0u, 0)) {
            c_pref = ly_eval_hfw(ctx, c, ly_max_i32(0, m_b - m_a), ctx->scratch_top);
        }

        enum gb_layout_align eff_a = ly_child_align_s(ctx, c, align_c);
        int32_t c_avail = any_child_margins ? ly_max_i32(0, avail_cross - c0 - c1) : avail_cross;
        int32_t c_sz;
        if (ly_should_stretch_s(ctx, c, eff_a, horiz)) {
            int32_t c_max = horiz ? ly_max_h_s(ctx, c) : ly_max_w_s(ctx, c);
            int32_t c_min = horiz ? ly_min_h_s(ctx, c) : ly_min_w_s(ctx, c);
            c_sz = ly_min_i32(c_avail, c_max);
            if (flex_overflow && c_sz < c_min) {
                c_sz = c_min;
            }
        } else {
            c_sz = flex_overflow ? c_pref : ly_min_i32(c_pref, c_avail);
        }
        int32_t c_off = c0;
        if (__builtin_expect(row_base && eff_a == GB_LAYOUT_ALIGN_BASELINE, 0)) {
            int32_t asc = ly_ascent_sp_s(ctx, c);
            if (asc != INT32_MIN) {
                c_off = c0 + ly_clamp_i32(max_asc - asc, 0, ly_max_i32(0, c_avail - c_sz));
            }
        } else if (eff_a == GB_LAYOUT_ALIGN_CENTER) {
            c_off = c0 + (c_avail - c_sz) / 2;
        } else if (eff_a == GB_LAYOUT_ALIGN_END) {
            c_off = c0 + (c_avail - c_sz);
        }

        struct gb_layout_log_box nb;
        if (__builtin_expect(!any_child_margins && !flex_overflow, 1)) {
            nb = horiz ? (struct gb_layout_log_box){iu0 + m_a, iv0 + c_off, iu0 + m_b,
                                                    iv0 + c_off + c_sz}
                       : (struct gb_layout_log_box){iu0 + c_off, iv0 + m_a, iu0 + c_off + c_sz,
                                                    iv0 + m_b};
        } else if (horiz) {
            int32_t nu0 = ly_sat_add_sp(iu0, m_a);
            int32_t nv0 = ly_sat_add_sp(iv0, c_off);
            int32_t nu1 = ly_max_i32(nu0, ly_sat_add_sp(iu0, m_b));
            int32_t nv1 = ly_max_i32(nv0, ly_sat_add_sp((int64_t)iv0 + c_off, c_sz));
            nb = (struct gb_layout_log_box){nu0, nv0, nu1, nv1};
        } else {
            int32_t nu0 = ly_sat_add_sp(iu0, c_off);
            int32_t nv0 = ly_sat_add_sp(iv0, m_a);
            int32_t nu1 = ly_max_i32(nu0, ly_sat_add_sp((int64_t)iu0 + c_off, c_sz));
            int32_t nv1 = ly_max_i32(nv0, ly_sat_add_sp(iv0, m_b));
            nb = (struct gb_layout_log_box){nu0, nv0, nu1, nv1};
        }
        uint8_t nst = (uint8_t)(LY_ST_VIS | (vk << LY_ST_VAR_SHIFT));
        bool c_cont = !unit_ch && ly_is_container_kind(ly_hot_kind(hc));
        uint32_t cr = c_cont ? ly_slot_rank(ctx, c) : LY_NO_U32;
        ly_place_or_coalesce_child(ctx, c, c_cont, cr, nst, nb, scale_120, pclip, is_cold,
                                   snap_inline, &sh_s0, &sh_s1, &sh_du, &sh_dv, snapped_acc);
    }

    if (sh_s0 < sh_s1) {
        ly_rigid_translate_slice(ctx, sh_s0, sh_s1, sh_du, sh_dv, scale_120, pclip, snap_inline,
                                 snapped_acc);
    }
    if (__builtin_expect(ctx->ext_state != nullptr && ctx->ext_state->active_len_count > 0u &&
                             pre_sizes != nullptr,
                         0)) {
        ly_sync_children_f64_from_log_box(ctx, op, u, cnt, unit_ch, (double)avail_w / 120.0,
                                          (double)avail_h / 120.0);
    }
    ctx->scratch_top = saved_row_top;
}

/* ========================================================================== *
 * Cold & Incremental Solve Entry Points (`N/120`, `f64`, `gb_raster_scale`)  *
 * ========================================================================== */

static inline void ly_mark_paint_hs(struct gb_layout_ctx *ctx, uint32_t h, uint32_t s)
{
    uint32_t cnt = ctx->paint_dirty_count;
    if (cnt == 0u) {
        ctx->single_paint_h = h;
        ctx->single_paint_s = s;
        ctx->paint_dirty_count = 1u;
        return;
    }
    if (cnt == 1u) {
        if (ctx->single_paint_h == h) {
            return;
        }
        ly_bit_set(ctx->paint_dirty_bits, ctx->single_paint_h);
        ly_bit_set(ctx->paint_dirty_bits, h);
        ctx->paint_dirty_count = 2u;
        return;
    }
    if (!ly_bit_test(ctx->paint_dirty_bits, h)) {
        ly_bit_set(ctx->paint_dirty_bits, h);
        ctx->paint_dirty_count = cnt + 1u;
    }
}

static void ly_flush_paint_dirty(struct gb_layout_ctx *restrict ctx)
{
    uint32_t cnt = ctx->paint_dirty_count;
    if (cnt == 0u) {
        return;
    }
    bool wide = ctx->wide_ids;
    if (cnt == 1u) {
        uint32_t s = ly_idx_get(ctx->h_to_slot, wide, ctx->single_paint_h);
        if (s != LY_NO_U32 && ctx->slot_out[s].visible) {
            struct gb_layout_phys_box cb = ctx->slot_out[s].clip;
            ly_append_damage(ctx, cb.x0, cb.y0, cb.x1, cb.y1);
        }
        ctx->paint_dirty_count = 0u;
        return;
    }
    uint32_t hw_words = (ctx->h_high_water + 63u) / 64u;
    for (uint32_t w = 0u; w < hw_words; ++w) {
        uint64_t word = ctx->paint_dirty_bits[w];
        if (word == 0u) {
            continue;
        }
        ctx->paint_dirty_bits[w] = 0u;
        while (word != 0u) {
            uint32_t bit = (uint32_t)__builtin_ctzll(word);
            word &= word - 1u;
            uint32_t h = (w << 6u) + bit;
            uint32_t s = ly_idx_get(ctx->h_to_slot, wide, h);
            if (s != LY_NO_U32 && ctx->slot_out[s].visible) {
                struct gb_layout_phys_box cb = ctx->slot_out[s].clip;
                ly_append_damage(ctx, cb.x0, cb.y0, cb.x1, cb.y1);
            }
        }
    }
    ctx->paint_dirty_count = 0u;
}

static bool ly_resolve_root_css_f64(struct gb_layout_ctx *ctx, double req_w, double req_h,
                                    int32_t eff_scale, struct gb_layout_phys_box *out_surf_clip,
                                    bool *out_root_box_changed)
{
    uint32_t rh0 = ctx->root_h;
    struct ly_css_len_ext *le0 = ly_css_len_get_h(ctx, rh0);
    struct ly_css_len_ext tmp0;
    const struct ly_css_len_ext *le_ro =
        (le0 != nullptr) ? le0 : ly_css_get_or_synth_len(ctx, rh0, 0u, &tmp0);
    const struct ly_css_ext *ce0 = ly_css_get_h(ctx, rh0);
    uint16_t fl0 = (ce0 != nullptr) ? ce0->css_flags : 0u;
    double basis_w = isfinite(req_w) ? req_w : HUGE_VAL;
    double basis_h = isfinite(req_h) ? req_h : HUGE_VAL;

    double rpad[4], rmar[4], rgap[2];
    int er = ly_css_resolve_spacing(le_ro, basis_w, basis_h, rpad, rmar, rgap);
    if (er != 0) {
        ly_set_solve_error(ctx, er, rh0);
        return false;
    }
    double pad_x = 0.0, pad_y = 0.0;
    er = ly_f64_number((long double)rpad[3] + (long double)rpad[1], &pad_x);
    if (er == 0) {
        er = ly_f64_number((long double)rpad[0] + (long double)rpad[2], &pad_y);
    }
    if (er != 0) {
        ly_set_solve_error(ctx, er, rh0);
        return false;
    }

    double cmin_w = le_ro->intr_min_w, cpref_w = le_ro->intr_pref_w, cmax_w = le_ro->intr_max_w;
    enum gb_layout_node_kind kind0 = ly_hot_kind(&ctx->hot[0]);
    if (!isfinite(req_w) && kind0 == GB_LAYOUT_KIND_CONTAINER && ctx->num_containers > 0u &&
        ly_op_axis(&ctx->ops[0]) == GB_LAYOUT_AXIS_COL && (fl0 & GB_LAYOUT_CSS_WRAP) != 0u &&
        isfinite(req_h)) {
        double tmp_rh = 0.0;
        if (ly_css_choose_size(le_ro, fl0, 1u, basis_h, basis_h, true, rpad, rmar,
                               le_ro->intr_min_h, le_ro->intr_pref_h, le_ro->intr_max_h,
                               &tmp_rh) == 0) {
            double def_ih = fmax(0.0, tmp_rh - pad_y);
            double wrap_w = 0.0;
            if (ly_eval_wrap_col_w_f64(ctx, &ctx->ops[0], 0u, def_ih, HUGE_VAL, def_ih, rgap[0],
                                       rgap[1], &wrap_w) == 0) {
                cpref_w = wrap_w;
                cmax_w = fmax(cmax_w, wrap_w);
            }
        }
    }

    double rw = 0.0;
    er = ly_css_choose_size(le_ro, fl0, 0u, basis_w, basis_w, isfinite(req_w), rpad, rmar, cmin_w,
                            cpref_w, cmax_w, &rw);
    if (er != 0) {
        ly_set_solve_error(ctx, er, rh0);
        return false;
    }

    double rh = 0.0, rbx = rpad[3], rby = rpad[0];
    bool rhb = false;
    if (!ly_is_container_kind(kind0)) {
        struct gb_layout_measure_f64_out mf = {0};
        ly_measure_leaf_f64(ctx, rh0, 0u, fmax(0.0, rw - pad_x), HUGE_VAL, &mf);
        er = ly_css_choose_size(le_ro, fl0, 1u, basis_h, basis_h, isfinite(req_h), rpad, rmar,
                                mf.min_h, mf.pref_h, mf.max_h, &rh);
        if (er != 0) {
            ly_set_solve_error(ctx, er, rh0);
            return false;
        }
        rbx = rpad[3] + mf.baseline_x;
        rby = rpad[0] + mf.baseline_y;
        rhb = mf.has_baseline;
    } else {
        enum gb_layout_len_unit uh_u = ly_css_unit_proj(le_ro, GB_LAYOUT_SLOT_HEIGHT, basis_h);
        enum gb_layout_len_unit umn_u = ly_css_unit_proj(le_ro, GB_LAYOUT_SLOT_MIN_H, basis_h);
        enum gb_layout_len_unit umx_u = ly_css_unit_proj(le_ro, GB_LAYOUT_SLOT_MAX_H, basis_h);
        bool need_hfw = !isfinite(req_h) || uh_u != GB_LAYOUT_LEN_AUTO ||
                        umn_u == GB_LAYOUT_LEN_MIN_CONTENT || umn_u == GB_LAYOUT_LEN_MAX_CONTENT ||
                        umx_u == GB_LAYOUT_LEN_MIN_CONTENT || umx_u == GB_LAYOUT_LEN_MAX_CONTENT;
        if (need_hfw) {
            double hfw_h = 0.0, nat_h = 0.0;
            er = ly_eval_hfw_f64_raw(ctx, 0u, rw, basis_w, basis_h, &hfw_h, &nat_h, &rby, &rhb);
            if (er != 0) {
                return false;
            }
            er = ly_css_choose_size(le_ro, fl0, 1u, basis_h, basis_h, isfinite(req_h), rpad, rmar,
                                    nat_h, nat_h, nat_h, &rh);
        } else {
            er = ly_css_choose_size(le_ro, fl0, 1u, basis_h, basis_h, true, rpad, rmar,
                                    le_ro->intr_min_h, le_ro->intr_pref_h, le_ro->intr_max_h, &rh);
        }
        if (er != 0) {
            ly_set_solve_error(ctx, er, rh0);
            return false;
        }
    }

    double rx = rmar[3], ry = rmar[0];
    double ex = 0.0, ey = 0.0;
    er = ly_f64_number((long double)rx + (long double)rw, &ex);
    if (er == 0) {
        er = ly_f64_number((long double)ry + (long double)rh, &ey);
    }
    if (er != 0) {
        ly_set_solve_error(ctx, er, rh0);
        return false;
    }

    struct gb_layout_log_box nlb = {
        .u0 = ly_f64_to_sp120(rx),
        .v0 = ly_f64_to_sp120(ry),
        .u1 = ly_f64_to_sp120(ex),
        .v1 = ly_f64_to_sp120(ey),
    };
    if (nlb.u1 < nlb.u0) {
        nlb.u1 = nlb.u0;
    }
    if (nlb.v1 < nlb.v0) {
        nlb.v1 = nlb.v0;
    }

    bool changed = (ctx->log_box[0].u0 != nlb.u0 || ctx->log_box[0].v0 != nlb.v0 ||
                    ctx->log_box[0].u1 != nlb.u1 || ctx->log_box[0].v1 != nlb.v1);
    if (le0 != nullptr) {
        if (!le0->has_res_box || le0->res_x != rx || le0->res_y != ry || le0->res_w != rw ||
            le0->res_h != rh || memcmp(le0->res_pad, rpad, sizeof(rpad)) != 0 ||
            memcmp(le0->res_gap, rgap, sizeof(rgap)) != 0) {
            changed = true;
        }
        le0->res_x = rx;
        le0->res_y = ry;
        le0->res_w = rw;
        le0->res_h = rh;
        memcpy(le0->res_pad, rpad, sizeof(rpad));
        memcpy(le0->res_mar, rmar, sizeof(rmar));
        memcpy(le0->res_gap, rgap, sizeof(rgap));
        le0->res_base_x = rbx;
        le0->res_base_y = rby;
        le0->has_res_base = rhb;
        le0->has_res_box = true;
    }
    if (rhb) {
        ly_set_ascent_sp(ctx, rh0, 0u, ly_f64_to_sp120(rby));
    }
    ctx->log_box[0] = nlb;
    if (out_root_box_changed != nullptr) {
        *out_root_box_changed = changed;
    }

    double vp_w = isfinite(req_w) ? fmax(0.0, req_w) : fmax(0.0, ex);
    double vp_h = isfinite(req_h) ? fmax(0.0, req_h) : fmax(0.0, ey);
    int32_t px_W = ly_max_i32(0, ly_snap_active(ctx, ly_f64_to_sp120(vp_w), eff_scale));
    int32_t px_H = ly_max_i32(0, ly_snap_active(ctx, ly_f64_to_sp120(vp_h), eff_scale));
    *out_surf_clip = (struct gb_layout_phys_box){0, 0, px_W, px_H};
    return true;
}

static bool ly_solve_cold_impl(struct gb_layout_ctx *ctx, int32_t root_w_lpx, int32_t root_h_lpx,
                               int32_t scale_120, bool is_f64, double scale_f64);
static bool ly_solve_incremental_impl(struct gb_layout_ctx *ctx, int32_t root_w_lpx,
                                      int32_t root_h_lpx, int32_t scale_120, bool is_f64,
                                      double scale_f64);

static bool ly_can_fast_ex_delegate(const struct gb_layout_ctx *ctx, double req_w, double req_h)
{
    if (ly_has_css_ext_engine(ctx)) {
        return false;
    }
    if (!isfinite(req_w) || !isfinite(req_h) || req_w < 0.0 || req_h < 0.0 ||
        req_w > (double)GB_LAYOUT_MAX_COORD_LPX || req_h > (double)GB_LAYOUT_MAX_COORD_LPX ||
        floor(req_w) != req_w || floor(req_h) != req_h) {
        return false;
    }
    uint32_t rh0 = ctx->root_h;
    if (rh0 == LY_NO_U32) {
        return true;
    }
    const struct ly_css_ext *ce0 = ly_css_get_h(ctx, rh0);
    if (ce0 != nullptr && (ce0->margin_l_sp != 0 || ce0->margin_r_sp != 0 ||
                           ce0->margin_t_sp != 0 || ce0->margin_b_sp != 0)) {
        return false;
    }
    int32_t rw_sp = ly_lpx_to_sp((int32_t)req_w);
    int32_t rh_sp = ly_lpx_to_sp((int32_t)req_h);
    int32_t mn_w = ly_spec_min_w_h(ctx, rh0), mx_w = ly_spec_max_w_h(ctx, rh0);
    int32_t mn_h = ly_spec_min_h_h(ctx, rh0), mx_h = ly_spec_max_h_h(ctx, rh0);
    if (rw_sp < mn_w || rw_sp > mx_w || rh_sp < mn_h || rh_sp > mx_h) {
        return false;
    }
    uint16_t fl0 = (ce0 != nullptr) ? ce0->css_flags : 0u;
    if ((fl0 & GB_LAYOUT_CSS_EXPLICIT_W) != 0u && ly_spec_pref_w_h(ctx, rh0) != rw_sp) {
        return false;
    }
    if ((fl0 & GB_LAYOUT_CSS_EXPLICIT_H) != 0u && ly_spec_pref_h_h(ctx, rh0) != rh_sp) {
        return false;
    }
    return true;
}

static bool ly_solve_cold_ex_impl(struct gb_layout_ctx *ctx, double req_w, double req_h,
                                  int32_t scale_120, bool is_f64, double scale_f64)
{
    if (ctx == nullptr) {
        return false;
    }
    if (ctx->live_count == 0u || ctx->root_h == LY_NO_U32) {
        ctx->damage_count = 0u;
        ly_flush_pending_rem_damage(ctx);
        ctx->any_dirty = false;
        ctx->topo_dirty_for_solve = false;
        ctx->last_op_was_follower = false;
        return true;
    }
    if (__builtin_expect(ly_can_fast_ex_delegate(ctx, req_w, req_h), 1)) {
        return ly_solve_cold_impl(ctx, (int32_t)req_w, (int32_t)req_h, scale_120, is_f64,
                                  scale_f64);
    }
    struct ly_ext_state *es = ly_ensure_ext_state(ctx);
    if (es == nullptr) {
        return false;
    }
    es->last_solve_error = 0;
    es->last_error_node = GB_LAYOUT_NO_NODE;

    if (!ctx->schedule_baked && !ly_bake_schedule(ctx, false)) {
        ctx->has_cold_solved = false;
        es->prev_req_valid = false;
        return false;
    }
    ctx->topo_dirty_for_solve = false;
    ly_bump_hfw_epoch(ctx);

    int32_t eff_scale = (scale_120 > 0) ? scale_120 : GB_LAYOUT_SCALE_1X;
    double eff_f64 = (isfinite(scale_f64) && scale_f64 > 0.0) ? scale_f64 : 1.0;
    ctx->prev_scale_is_f64 = is_f64;
    ctx->prev_scale_f64 = eff_f64;

    if (ctx->active_hyst_count > 0u) {
        for (uint32_t v = 0u; v < ctx->var_used; ++v) {
            ctx->var_pool[v].prev_variant = 0u;
        }
        ctx->active_hyst_count = 0u;
    }

    uint32_t nc = ctx->num_containers;
    for (int32_t r = (int32_t)nc - 1; r >= 0; --r) {
        (void)ly_compute_op_envelope(ctx, (uint32_t)r, true);
        if (es->last_solve_error != 0) {
            ctx->has_cold_solved = false;
            es->prev_req_valid = false;
            return false;
        }
    }

    struct gb_layout_phys_box surf_clip = {0, 0, 0, 0};
    bool had_prev_root = ctx->has_cold_solved && ctx->slot_out[0].visible;
    struct gb_layout_phys_box prev_root_phys = ctx->slot_out[0].phys;

    ctx->damage_count = 0u;
    uint32_t dummy_snap = 0u;
    if ((ctx->hot[0].flags & LY_FL_SPEC_VIS) == 0u) {
        ly_hide_subtree(ctx, 0u, false, &dummy_snap);
    } else {
        ctx->cur_state[0] = LY_ST_VIS;
        if (!ly_resolve_root_css_f64(ctx, req_w, req_h, eff_scale, &surf_clip, nullptr)) {
            ctx->has_cold_solved = false;
            es->prev_req_valid = false;
            return false;
        }
        for (uint32_t r = 0u; r < nc; ++r) {
            const struct ly_cont_op *op = &ctx->ops[r];
            if ((ly_op_flags(op) & LY_OPF_DRIVEN_BAND) != 0u) {
                continue;
            }
            if ((ctx->cur_state[op->slot] & LY_ST_VIS) == 0u) {
                continue;
            }
            ly_layout_op(ctx, r, eff_scale, surf_clip, true, false, nullptr, nullptr, &dummy_snap);
            if (es->last_solve_error != 0) {
                ctx->has_cold_solved = false;
                es->prev_req_valid = false;
                return false;
            }
        }
        ly_snap_all_cold(ctx, eff_scale, surf_clip, false);
    }

    if (ctx->slot_out[0].visible) {
        struct gb_layout_phys_box r0 = ctx->slot_out[0].phys;
        if (had_prev_root) {
            r0 = (struct gb_layout_phys_box){
                ly_min_i32(r0.x0, prev_root_phys.x0), ly_min_i32(r0.y0, prev_root_phys.y0),
                ly_max_i32(r0.x1, prev_root_phys.x1), ly_max_i32(r0.y1, prev_root_phys.y1)};
        }
        ly_append_damage(ctx, r0.x0, r0.y0, r0.x1, r0.y1);
    } else if (had_prev_root) {
        ly_append_damage(ctx, prev_root_phys.x0, prev_root_phys.y0, prev_root_phys.x1,
                         prev_root_phys.y1);
    }
    if (__builtin_expect(ctx->pending_rem_count > 0u, 0)) {
        ly_flush_pending_rem_damage(ctx);
    }

    if (ctx->any_dirty) {
        memset(ctx->dirty_env_rank, 0, (size_t)ctx->rank_words * sizeof(uint64_t));
        memset(ctx->dirty_layout_rank, 0, (size_t)ctx->rank_words * sizeof(uint64_t));
        ctx->any_dirty = false;
    }
    ly_flush_paint_dirty(ctx);

    ctx->has_cold_solved = true;
    ctx->last_op_was_follower = false;
    ctx->prev_root_w_sp = isfinite(req_w) ? ly_f64_to_sp120(req_w) : INT32_MIN;
    ctx->prev_root_h_sp = isfinite(req_h) ? ly_f64_to_sp120(req_h) : INT32_MIN;
    ctx->prev_scale_120 = eff_scale;
    es->prev_req_w = req_w;
    es->prev_req_h = req_h;
    es->prev_req_valid = true;
    ctx->last_stats = (struct gb_layout_frame_stats){
        .dirty_ancestors_visited = nc,
        .containers_solved = nc,
        .subtrees_skipped = 0u,
        .nodes_snapped = ctx->live_count,
        .damage_rects_emitted = ctx->damage_count,
    };
    return true;
}

static bool ly_solve_incremental_ex_impl(struct gb_layout_ctx *ctx, double req_w, double req_h,
                                         int32_t scale_120, bool is_f64, double scale_f64)
{
    if (__builtin_expect(ctx == nullptr, 0)) {
        return false;
    }
    if (__builtin_expect(ctx->live_count == 0u || ctx->root_h == LY_NO_U32, 0)) {
        ctx->damage_count = 0u;
        ly_flush_pending_rem_damage(ctx);
        ctx->any_dirty = false;
        ctx->topo_dirty_for_solve = false;
        ctx->last_op_was_follower = false;
        return true;
    }
    if (__builtin_expect(ly_can_fast_ex_delegate(ctx, req_w, req_h), 1)) {
        return ly_solve_incremental_impl(ctx, (int32_t)req_w, (int32_t)req_h, scale_120, is_f64,
                                         scale_f64);
    }
    struct ly_ext_state *es = ly_ensure_ext_state(ctx);
    if (es == nullptr) {
        ctx->has_cold_solved = false;
        return false;
    }
    if (__builtin_expect(!ctx->has_cold_solved || !es->prev_req_valid || es->last_solve_error != 0,
                         0)) {
        return ly_solve_cold_ex_impl(ctx, req_w, req_h, scale_120, is_f64, scale_f64);
    }

    int32_t eff_scale = (__builtin_expect(scale_120 > 0, 1)) ? scale_120 : GB_LAYOUT_SCALE_1X;
    double eff_f64 = (isfinite(scale_f64) && scale_f64 > 0.0) ? scale_f64 : 1.0;
    bool scale_changed = is_f64 ? (!ctx->prev_scale_is_f64 || eff_f64 != ctx->prev_scale_f64)
                                : (ctx->prev_scale_is_f64 || eff_scale != ctx->prev_scale_120);
    bool same_w =
        es->prev_req_valid && (isnan(req_w) ? isnan(es->prev_req_w) : (req_w == es->prev_req_w));
    bool same_h =
        es->prev_req_valid && (isnan(req_h) ? isnan(es->prev_req_h) : (req_h == es->prev_req_h));

    /* ULTRA-FAST PATH 0: Firewall-contained tick even on %/Grid scenes! */
    if (__builtin_expect(!ctx->any_dirty && same_w && same_h && !scale_changed, 1)) {
        es->last_solve_error = 0;
        es->last_error_node = GB_LAYOUT_NO_NODE;
        ctx->damage_count = 0u;
        uint32_t pc = ctx->paint_dirty_count;
        if (pc == 1u) {
            uint32_t s = ctx->single_paint_s;
            if (ctx->slot_out[s].visible) {
                struct gb_layout_phys_box cb = ctx->slot_out[s].clip;
                int32_t dw = cb.x1 - cb.x0, dh = cb.y1 - cb.y0;
                if (dw > 0 && dh > 0) {
                    ctx->damage_out[0] = (struct gb_layout_damage_rect){cb.x0, cb.y0, dw, dh};
                    ctx->damage_count = 1u;
                }
            }
            ctx->paint_dirty_count = 0u;
        } else if (pc > 1u) {
            ly_flush_paint_dirty(ctx);
        }
        ctx->last_op_was_follower = false;
        ctx->last_stats = (struct gb_layout_frame_stats){
            .subtrees_skipped = ctx->num_containers,
            .damage_rects_emitted = ctx->damage_count,
            .firewall_contained = true,
        };
        return true;
    }

    es->last_solve_error = 0;
    es->last_error_node = GB_LAYOUT_NO_NODE;

    bool topo_rebuilt = ctx->topo_dirty_for_solve;
    if (__builtin_expect(!ctx->schedule_baked, 0)) {
        if (!ly_bake_schedule(ctx, true)) {
            ctx->has_cold_solved = false;
            es->prev_req_valid = false;
            return false;
        }
        topo_rebuilt = true;
    }
    ctx->topo_dirty_for_solve = false;

    bool size_changed = !same_w || !same_h;
    bool root_vis_changed =
        ((ctx->hot[0].flags & LY_FL_SPEC_VIS) != 0u) != ((ctx->cur_state[0] & LY_ST_VIS) != 0u);
    ctx->prev_scale_is_f64 = is_f64;
    ctx->prev_scale_f64 = eff_f64;

    uint64_t any_env = 0u, any_lay = 0u;
    for (uint32_t w = 0u; w < ctx->rank_words; ++w) {
        any_env |= ctx->dirty_env_rank[w];
        any_lay |= ctx->dirty_layout_rank[w];
    }

    uint32_t env_visited = 0u;
    if (any_env != 0u) {
        ly_bump_hfw_epoch(ctx);
        for (int32_t w = (int32_t)ctx->rank_words - 1; w >= 0; --w) {
            uint64_t word = ctx->dirty_env_rank[w];
            while (word != 0u) {
                uint32_t bit = 63u - (uint32_t)__builtin_clzll(word);
                word &= ~(UINT64_C(1) << bit);
                uint32_t r = ((uint32_t)w << 6u) + bit;
                if (r >= ctx->num_containers) {
                    continue;
                }
                env_visited++;
                bool env_chg = ly_compute_op_envelope(ctx, r, false);
                if (es->last_solve_error != 0) {
                    ctx->has_cold_solved = false;
                    es->prev_req_valid = false;
                    return false;
                }
                ly_bit_set(ctx->dirty_layout_rank, r);
                uint32_t pr = ly_op_prank(&ctx->ops[r]);
                if (pr != LY_NO_U32) {
                    bool joint_p = ((ly_op_flags(&ctx->ops[r]) & LY_OPF_DRIVEN_BAND) != 0u) &&
                                   ((ly_op_flags(&ctx->ops[pr]) & LY_OPF_LAST_JOINT) != 0u);
                    if (env_chg || joint_p) {
                        ly_bit_set(ctx->dirty_layout_rank, pr);
                        ly_invalidate_rank_knot(ctx, pr);
                        if (env_chg && !(ctx->has_op_aux &&
                                         (ctx->op_aux[pr].eflags & LY_EFL_FIXED_ENV) != 0u)) {
                            ly_bit_set(ctx->dirty_env_rank, pr);
                            if ((int32_t)(pr >> 6u) == w) {
                                word |= (UINT64_C(1) << (pr & 63u));
                            }
                        }
                    }
                }
            }
            ctx->dirty_env_rank[w] = 0u;
        }
    }

    ctx->damage_count = 0u;
    ly_flush_pending_rem_damage(ctx);

    struct gb_layout_phys_box surf_clip = {0, 0, 0, 0};
    {
        double vp_w =
            isfinite(req_w) ? fmax(0.0, req_w) : fmax(0.0, (double)ctx->log_box[0].u1 / 120.0);
        double vp_h =
            isfinite(req_h) ? fmax(0.0, req_h) : fmax(0.0, (double)ctx->log_box[0].v1 / 120.0);
        surf_clip = (struct gb_layout_phys_box){
            0, 0, ly_max_i32(0, ly_snap_active(ctx, ly_f64_to_sp120(vp_w), eff_scale)),
            ly_max_i32(0, ly_snap_active(ctx, ly_f64_to_sp120(vp_h), eff_scale))};
    }

    if (scale_changed && !size_changed && !topo_rebuilt && !root_vis_changed && env_visited == 0u &&
        any_lay == 0u) {
        ly_snap_all_cold(ctx, eff_scale, surf_clip, true);
        ly_flush_paint_dirty(ctx);
        ctx->prev_scale_120 = eff_scale;
        ctx->any_dirty = false;
        ctx->last_op_was_follower = false;
        ctx->last_stats = (struct gb_layout_frame_stats){
            .subtrees_skipped = ctx->num_containers,
            .nodes_snapped = ctx->live_count,
            .damage_rects_emitted = ctx->damage_count,
        };
        return true;
    }

    uint32_t snapped_cnt = 0u;
    bool root_box_changed = false;
    if (size_changed || scale_changed || topo_rebuilt || root_vis_changed || env_visited > 0u ||
        ctx->num_containers == 0u) {
        if ((ctx->hot[0].flags & LY_FL_SPEC_VIS) == 0u) {
            ly_hide_subtree(ctx, 0u, true, &snapped_cnt);
            memset(ctx->dirty_layout_rank, 0, (size_t)ctx->rank_words * sizeof(uint64_t));
            ly_flush_paint_dirty(ctx);
            ctx->prev_root_w_sp = isfinite(req_w) ? ly_f64_to_sp120(req_w) : INT32_MIN;
            ctx->prev_root_h_sp = isfinite(req_h) ? ly_f64_to_sp120(req_h) : INT32_MIN;
            ctx->prev_scale_120 = eff_scale;
            es->prev_req_w = req_w;
            es->prev_req_h = req_h;
            es->prev_req_valid = true;
            ctx->any_dirty = false;
            ctx->last_op_was_follower = false;
            ctx->last_stats = (struct gb_layout_frame_stats){
                .dirty_ancestors_visited = env_visited,
                .nodes_snapped = snapped_cnt,
                .damage_rects_emitted = ctx->damage_count,
            };
            return true;
        }
        ctx->cur_state[0] = LY_ST_VIS;
        if (!ly_resolve_root_css_f64(ctx, req_w, req_h, eff_scale, &surf_clip, &root_box_changed)) {
            ctx->has_cold_solved = false;
            es->prev_req_valid = false;
            return false;
        }
        if ((size_changed || root_box_changed || root_vis_changed) && ctx->num_containers > 0u &&
            ctx->ops[0].slot == 0u) {
            ly_bit_set(ctx->dirty_layout_rank, 0u);
        }

        if (!scale_changed && !topo_rebuilt) {
            if (size_changed || root_box_changed || root_vis_changed) {
                ly_snap_and_finish_one(ctx, 0u, eff_scale, surf_clip, true);
                snapped_cnt++;
            }
        } else {
            uint32_t solved = 0u;
            for (uint32_t w = 0u; w < ctx->rank_words; ++w) {
                uint64_t word = ctx->dirty_layout_rank[w];
                while (word != 0u) {
                    uint32_t bit = (uint32_t)__builtin_ctzll(word);
                    word &= ~(UINT64_C(1) << bit);
                    ctx->dirty_layout_rank[w] &= ~(UINT64_C(1) << bit);
                    uint32_t r = (w << 6u) + bit;
                    if (r >= ctx->num_containers) {
                        continue;
                    }
                    const struct ly_cont_op *op = &ctx->ops[r];
                    if ((ctx->cur_state[op->slot] & LY_ST_VIS) == 0u) {
                        continue;
                    }
                    if ((ly_op_flags(op) & LY_OPF_DRIVEN_BAND) != 0u &&
                        ly_bit_test(ctx->dirty_layout_rank, ly_op_prank(op))) {
                        continue;
                    }
                    ly_layout_op(ctx, r, eff_scale, surf_clip, false, false, nullptr, nullptr,
                                 &snapped_cnt);
                    if (es->last_solve_error != 0) {
                        ctx->has_cold_solved = false;
                        es->prev_req_valid = false;
                        return false;
                    }
                    solved++;
                    word = (bit < 63u) ? (ctx->dirty_layout_rank[w] & (~UINT64_C(0) << (bit + 1u)))
                                       : 0u;
                }
                ctx->dirty_layout_rank[w] = 0u;
            }
            ly_snap_all_cold(ctx, eff_scale, surf_clip, true);
            ly_flush_paint_dirty(ctx);
            ctx->prev_root_w_sp = isfinite(req_w) ? ly_f64_to_sp120(req_w) : INT32_MIN;
            ctx->prev_root_h_sp = isfinite(req_h) ? ly_f64_to_sp120(req_h) : INT32_MIN;
            ctx->prev_scale_120 = eff_scale;
            es->prev_req_w = req_w;
            es->prev_req_h = req_h;
            es->prev_req_valid = true;
            ctx->any_dirty = false;
            ctx->last_op_was_follower = false;
            ctx->last_stats = (struct gb_layout_frame_stats){
                .dirty_ancestors_visited = env_visited,
                .containers_solved = solved,
                .subtrees_skipped =
                    (ctx->num_containers > solved) ? (ctx->num_containers - solved) : 0u,
                .nodes_snapped = ctx->live_count,
                .damage_rects_emitted = ctx->damage_count,
            };
            return true;
        }
    }

    bool contained = !ly_bit_test(ctx->dirty_layout_rank, 0u);
    uint32_t solved_cnt = 0u;
    for (uint32_t w = 0u; w < ctx->rank_words; ++w) {
        uint64_t word = ctx->dirty_layout_rank[w];
        while (word != 0u) {
            uint32_t bit = (uint32_t)__builtin_ctzll(word);
            word &= ~(UINT64_C(1) << bit);
            ctx->dirty_layout_rank[w] &= ~(UINT64_C(1) << bit);
            uint32_t r = (w << 6u) + bit;
            if (r >= ctx->num_containers) {
                continue;
            }
            const struct ly_cont_op *op = &ctx->ops[r];
            if ((ctx->cur_state[op->slot] & LY_ST_VIS) == 0u) {
                continue;
            }
            ly_layout_op(ctx, r, eff_scale, surf_clip, false, true, nullptr, nullptr, &snapped_cnt);
            if (es->last_solve_error != 0) {
                ctx->has_cold_solved = false;
                es->prev_req_valid = false;
                return false;
            }
            solved_cnt++;
            word = (bit < 63u) ? (ctx->dirty_layout_rank[w] & (~UINT64_C(0) << (bit + 1u))) : 0u;
        }
        ctx->dirty_layout_rank[w] = 0u;
    }

    ly_flush_paint_dirty(ctx);
    ctx->prev_root_w_sp = isfinite(req_w) ? ly_f64_to_sp120(req_w) : INT32_MIN;
    ctx->prev_root_h_sp = isfinite(req_h) ? ly_f64_to_sp120(req_h) : INT32_MIN;
    ctx->prev_scale_120 = eff_scale;
    es->prev_req_w = req_w;
    es->prev_req_h = req_h;
    es->prev_req_valid = true;
    ctx->any_dirty = false;
    ctx->last_op_was_follower = false;
    ctx->last_stats = (struct gb_layout_frame_stats){
        .dirty_ancestors_visited = env_visited,
        .containers_solved = solved_cnt,
        .subtrees_skipped =
            (ctx->num_containers > solved_cnt) ? (ctx->num_containers - solved_cnt) : 0u,
        .nodes_snapped = snapped_cnt,
        .damage_rects_emitted = ctx->damage_count,
        .firewall_contained = contained && !size_changed && !root_box_changed && !root_vis_changed,
    };
    return true;
}

static bool ly_solve_cold_impl(struct gb_layout_ctx *ctx, int32_t root_w_lpx, int32_t root_h_lpx,
                               int32_t scale_120, bool is_f64, double scale_f64)
{
    if (ctx == nullptr) {
        return false;
    }
    if (__builtin_expect(ly_has_css_ext_engine(ctx), 0)) {
        return ly_solve_cold_ex_impl(ctx, (double)root_w_lpx, (double)root_h_lpx, scale_120, is_f64,
                                     scale_f64);
    }
    if (ctx->live_count == 0u || ctx->root_h == LY_NO_U32) {
        ctx->damage_count = 0u;
        ly_flush_pending_rem_damage(ctx);
        ctx->any_dirty = false;
        ctx->topo_dirty_for_solve = false;
        ctx->last_op_was_follower = false;
        return true;
    }
    if (!ctx->schedule_baked && !ly_bake_schedule(ctx, false)) {
        ctx->has_cold_solved = false;
        return false;
    }
    ctx->topo_dirty_for_solve = false;
    ly_bump_hfw_epoch(ctx);

    int32_t eff_scale = (scale_120 > 0) ? scale_120 : GB_LAYOUT_SCALE_1X;
    double eff_f64 = (isfinite(scale_f64) && scale_f64 > 0.0) ? scale_f64 : 1.0;
    ctx->prev_scale_is_f64 = is_f64;
    ctx->prev_scale_f64 = eff_f64;
    int32_t root_w_sp = ly_lpx_to_sp(root_w_lpx), root_h_sp = ly_lpx_to_sp(root_h_lpx);

    if (ctx->active_hyst_count > 0u) {
        for (uint32_t v = 0u; v < ctx->var_used; ++v) {
            ctx->var_pool[v].prev_variant = 0u;
        }
        ctx->active_hyst_count = 0u;
    }

    uint32_t nc = ctx->num_containers;
    if (__builtin_expect(ctx->has_op_aux, 1)) {
        for (int32_t r = (int32_t)nc - 1; r >= 0; --r) {
            if (ly_op_cnt(&ctx->ops[r]) == 0u && (ctx->op_aux[r].eflags & LY_EFL_FIXED_ENV) != 0u) {
                continue;
            }
            (void)ly_compute_op_envelope(ctx, (uint32_t)r, true);
        }
    } else {
        for (int32_t r = (int32_t)nc - 1; r >= 0; --r) {
            (void)ly_compute_op_envelope(ctx, (uint32_t)r, true);
        }
    }

    int32_t px_W = ly_snap_active(ctx, root_w_sp, eff_scale);
    int32_t px_H = ly_snap_active(ctx, root_h_sp, eff_scale);
    struct gb_layout_phys_box surf_clip = {0, 0, ly_max_i32(0, px_W), ly_max_i32(0, px_H)};
    bool had_prev_root = ctx->has_cold_solved && ctx->slot_out[0].visible;
    struct gb_layout_phys_box prev_root_phys = ctx->slot_out[0].phys;

    ctx->damage_count = 0u;
    uint32_t dummy_snap = 0u;
    if ((ctx->hot[0].flags & LY_FL_SPEC_VIS) == 0u) {
        ly_hide_subtree(ctx, 0u, false, &dummy_snap);
    } else {
        ctx->cur_state[0] = LY_ST_VIS;
        ctx->log_box[0] = (struct gb_layout_log_box){0, 0, root_w_sp, root_h_sp};
        for (uint32_t r = 0u; r < nc; ++r) {
            const struct ly_cont_op *op = &ctx->ops[r];
            if ((ly_op_flags(op) & LY_OPF_DRIVEN_BAND) != 0u) {
                continue;
            }
            if ((ctx->cur_state[op->slot] & LY_ST_VIS) == 0u) {
                continue;
            }
            ly_layout_op(ctx, r, eff_scale, surf_clip, true, false, nullptr, nullptr, &dummy_snap);
        }
        ly_snap_all_cold(ctx, eff_scale, surf_clip, false);
    }
    if (ctx->slot_out[0].visible) {
        struct gb_layout_phys_box r0 = ctx->slot_out[0].phys;
        if (had_prev_root) {
            r0 = (struct gb_layout_phys_box){
                ly_min_i32(r0.x0, prev_root_phys.x0), ly_min_i32(r0.y0, prev_root_phys.y0),
                ly_max_i32(r0.x1, prev_root_phys.x1), ly_max_i32(r0.y1, prev_root_phys.y1)};
        }
        ly_append_damage(ctx, r0.x0, r0.y0, r0.x1, r0.y1);
    } else if (had_prev_root) {
        ly_append_damage(ctx, prev_root_phys.x0, prev_root_phys.y0, prev_root_phys.x1,
                         prev_root_phys.y1);
    }
    if (__builtin_expect(ctx->pending_rem_count > 0u, 0)) {
        ly_flush_pending_rem_damage(ctx);
    }

    if (ctx->any_dirty) {
        memset(ctx->dirty_env_rank, 0, (size_t)ctx->rank_words * sizeof(uint64_t));
        memset(ctx->dirty_layout_rank, 0, (size_t)ctx->rank_words * sizeof(uint64_t));
        ctx->any_dirty = false;
    }
    ly_flush_paint_dirty(ctx);

    ctx->has_cold_solved = true;
    ctx->last_op_was_follower = false;
    ctx->prev_root_w_sp = root_w_sp;
    ctx->prev_root_h_sp = root_h_sp;
    ctx->prev_scale_120 = eff_scale;
    ctx->last_stats = (struct gb_layout_frame_stats){
        .dirty_ancestors_visited = nc,
        .containers_solved = nc,
        .subtrees_skipped = 0u,
        .nodes_snapped = ctx->live_count,
        .damage_rects_emitted = ctx->damage_count,
    };
    return true;
}

static bool ly_solve_incremental_impl(struct gb_layout_ctx *ctx, int32_t root_w_lpx,
                                      int32_t root_h_lpx, int32_t scale_120, bool is_f64,
                                      double scale_f64)
{
    if (__builtin_expect(ctx == nullptr, 0)) {
        return false;
    }
    if (__builtin_expect(ctx->live_count == 0u || ctx->root_h == LY_NO_U32, 0)) {
        ctx->damage_count = 0u;
        ly_flush_pending_rem_damage(ctx);
        ctx->any_dirty = false;
        ctx->topo_dirty_for_solve = false;
        ctx->last_op_was_follower = false;
        return true;
    }
    if (__builtin_expect(!ctx->has_cold_solved ||
                             (ctx->ext_state != nullptr && ctx->ext_state->last_solve_error != 0),
                         0)) {
        return ly_solve_cold_impl(ctx, root_w_lpx, root_h_lpx, scale_120, is_f64, scale_f64);
    }

    int32_t eff_scale = (__builtin_expect(scale_120 > 0, 1)) ? scale_120 : GB_LAYOUT_SCALE_1X;
    double eff_f64 = (isfinite(scale_f64) && scale_f64 > 0.0) ? scale_f64 : 1.0;
    int32_t root_w_sp = ly_lpx_to_sp(root_w_lpx), root_h_sp = ly_lpx_to_sp(root_h_lpx);
    bool scale_changed = is_f64 ? (!ctx->prev_scale_is_f64 || eff_f64 != ctx->prev_scale_f64)
                                : (ctx->prev_scale_is_f64 || eff_scale != ctx->prev_scale_120);

    /* ULTRA-FAST PATH 0: Firewall-contained tick (~14 instructions!) */
    if (__builtin_expect(!ctx->any_dirty && root_w_sp == ctx->prev_root_w_sp &&
                             root_h_sp == ctx->prev_root_h_sp && !scale_changed,
                         1)) {
        ctx->damage_count = 0u;
        uint32_t pc = ctx->paint_dirty_count;
        if (pc == 1u) {
            uint32_t s = ctx->single_paint_s;
            if (ctx->slot_out[s].visible) {
                struct gb_layout_phys_box cb = ctx->slot_out[s].clip;
                int32_t dw = cb.x1 - cb.x0, dh = cb.y1 - cb.y0;
                if (dw > 0 && dh > 0) {
                    ctx->damage_out[0] = (struct gb_layout_damage_rect){cb.x0, cb.y0, dw, dh};
                    ctx->damage_count = 1u;
                }
            }
            ctx->paint_dirty_count = 0u;
        } else if (pc > 1u) {
            ly_flush_paint_dirty(ctx);
        }
        ctx->last_op_was_follower = false;
        ctx->last_stats = (struct gb_layout_frame_stats){
            .subtrees_skipped = ctx->num_containers,
            .damage_rects_emitted = ctx->damage_count,
            .firewall_contained = true,
        };
        return true;
    }

    if (__builtin_expect(ly_has_css_ext_engine(ctx), 0)) {
        return ly_solve_incremental_ex_impl(ctx, (double)root_w_lpx, (double)root_h_lpx, scale_120,
                                            is_f64, scale_f64);
    }

    bool topo_rebuilt = ctx->topo_dirty_for_solve;
    if (__builtin_expect(!ctx->schedule_baked, 0)) {
        if (!ly_bake_schedule(ctx, true)) {
            ctx->has_cold_solved = false;
            return false;
        }
        topo_rebuilt = true;
    }
    ctx->topo_dirty_for_solve = false;

    bool size_changed = (root_w_sp != ctx->prev_root_w_sp) || (root_h_sp != ctx->prev_root_h_sp);
    bool root_vis_changed =
        ((ctx->hot[0].flags & LY_FL_SPEC_VIS) != 0u) != ((ctx->cur_state[0] & LY_ST_VIS) != 0u);
    ctx->prev_scale_is_f64 = is_f64;
    ctx->prev_scale_f64 = eff_f64;

    uint64_t any_env = 0u, any_lay = 0u;
    for (uint32_t w = 0u; w < ctx->rank_words; ++w) {
        any_env |= ctx->dirty_env_rank[w];
        any_lay |= ctx->dirty_layout_rank[w];
    }

    uint32_t env_visited = 0u;
    if (any_env != 0u) {
        ly_bump_hfw_epoch(ctx);
        for (int32_t w = (int32_t)ctx->rank_words - 1; w >= 0; --w) {
            uint64_t word = ctx->dirty_env_rank[w];
            while (word != 0u) {
                uint32_t bit = 63u - (uint32_t)__builtin_clzll(word);
                word &= ~(UINT64_C(1) << bit);
                uint32_t r = ((uint32_t)w << 6u) + bit;
                if (r >= ctx->num_containers) {
                    continue;
                }
                env_visited++;
                bool env_chg = ly_compute_op_envelope(ctx, r, false);
                ly_bit_set(ctx->dirty_layout_rank, r);
                uint32_t pr = ly_op_prank(&ctx->ops[r]);
                if (pr != LY_NO_U32) {
                    bool joint_p = ((ly_op_flags(&ctx->ops[r]) & LY_OPF_DRIVEN_BAND) != 0u) &&
                                   ((ly_op_flags(&ctx->ops[pr]) & LY_OPF_LAST_JOINT) != 0u);
                    if (env_chg || joint_p) {
                        ly_bit_set(ctx->dirty_layout_rank, pr);
                        ly_invalidate_rank_knot(ctx, pr);
                        if (env_chg && !(ctx->has_op_aux &&
                                         (ctx->op_aux[pr].eflags & LY_EFL_FIXED_ENV) != 0u)) {
                            ly_bit_set(ctx->dirty_env_rank, pr);
                            if ((int32_t)(pr >> 6u) == w) {
                                word |= (UINT64_C(1) << (pr & 63u));
                            }
                        }
                    }
                }
            }
            ctx->dirty_env_rank[w] = 0u;
        }
    }

    int32_t px_W = ly_snap_active(ctx, root_w_sp, eff_scale);
    int32_t px_H = ly_snap_active(ctx, root_h_sp, eff_scale);
    struct gb_layout_phys_box surf_clip = {0, 0, ly_max_i32(0, px_W), ly_max_i32(0, px_H)};

    ctx->damage_count = 0u;
    ly_flush_pending_rem_damage(ctx);

    if (scale_changed && !size_changed && !topo_rebuilt && !root_vis_changed && env_visited == 0u &&
        any_lay == 0u) {
        ly_snap_all_cold(ctx, eff_scale, surf_clip, true);
        ly_flush_paint_dirty(ctx);
        ctx->prev_scale_120 = eff_scale;
        ctx->any_dirty = false;
        ctx->last_op_was_follower = false;
        ctx->last_stats = (struct gb_layout_frame_stats){
            .subtrees_skipped = ctx->num_containers,
            .nodes_snapped = ctx->live_count,
            .damage_rects_emitted = ctx->damage_count,
        };
        return true;
    }

    uint32_t snapped_cnt = 0u;
    if (size_changed || scale_changed || topo_rebuilt || root_vis_changed) {
        if ((ctx->hot[0].flags & LY_FL_SPEC_VIS) == 0u) {
            ly_hide_subtree(ctx, 0u, true, &snapped_cnt);
            memset(ctx->dirty_layout_rank, 0, (size_t)ctx->rank_words * sizeof(uint64_t));
            ly_flush_paint_dirty(ctx);
            ctx->prev_root_w_sp = root_w_sp;
            ctx->prev_root_h_sp = root_h_sp;
            ctx->prev_scale_120 = eff_scale;
            ctx->any_dirty = false;
            ctx->last_op_was_follower = false;
            ctx->last_stats = (struct gb_layout_frame_stats){
                .dirty_ancestors_visited = env_visited,
                .nodes_snapped = snapped_cnt,
                .damage_rects_emitted = ctx->damage_count,
            };
            return true;
        }
        ctx->cur_state[0] = LY_ST_VIS;
        ctx->log_box[0] = (struct gb_layout_log_box){0, 0, root_w_sp, root_h_sp};
        if (ctx->num_containers > 0u && ctx->ops[0].slot == 0u) {
            ly_bit_set(ctx->dirty_layout_rank, 0u);
        }

        if (!scale_changed && !topo_rebuilt) {
            ly_snap_and_finish_one(ctx, 0u, eff_scale, surf_clip, true);
            snapped_cnt++;
        } else {
            uint32_t solved = 0u;
            for (uint32_t w = 0u; w < ctx->rank_words; ++w) {
                uint64_t word = ctx->dirty_layout_rank[w];
                while (word != 0u) {
                    uint32_t bit = (uint32_t)__builtin_ctzll(word);
                    word &= ~(UINT64_C(1) << bit);
                    ctx->dirty_layout_rank[w] &= ~(UINT64_C(1) << bit);
                    uint32_t r = (w << 6u) + bit;
                    if (r >= ctx->num_containers) {
                        continue;
                    }
                    const struct ly_cont_op *op = &ctx->ops[r];
                    if ((ctx->cur_state[op->slot] & LY_ST_VIS) == 0u) {
                        continue;
                    }
                    if ((ly_op_flags(op) & LY_OPF_DRIVEN_BAND) != 0u &&
                        ly_bit_test(ctx->dirty_layout_rank, ly_op_prank(op))) {
                        continue;
                    }
                    ly_layout_op(ctx, r, eff_scale, surf_clip, false, false, nullptr, nullptr,
                                 &snapped_cnt);
                    solved++;
                    word = (bit < 63u) ? (ctx->dirty_layout_rank[w] & (~UINT64_C(0) << (bit + 1u)))
                                       : 0u;
                }
                ctx->dirty_layout_rank[w] = 0u;
            }
            ly_snap_all_cold(ctx, eff_scale, surf_clip, true);
            ly_flush_paint_dirty(ctx);
            ctx->prev_root_w_sp = root_w_sp;
            ctx->prev_root_h_sp = root_h_sp;
            ctx->prev_scale_120 = eff_scale;
            ctx->any_dirty = false;
            ctx->last_op_was_follower = false;
            ctx->last_stats = (struct gb_layout_frame_stats){
                .dirty_ancestors_visited = env_visited,
                .containers_solved = solved,
                .subtrees_skipped =
                    (ctx->num_containers > solved) ? (ctx->num_containers - solved) : 0u,
                .nodes_snapped = ctx->live_count,
                .damage_rects_emitted = ctx->damage_count,
            };
            return true;
        }
    }

    bool contained = !ly_bit_test(ctx->dirty_layout_rank, 0u);
    uint32_t solved_cnt = 0u;
    for (uint32_t w = 0u; w < ctx->rank_words; ++w) {
        uint64_t word = ctx->dirty_layout_rank[w];
        while (word != 0u) {
            uint32_t bit = (uint32_t)__builtin_ctzll(word);
            word &= ~(UINT64_C(1) << bit);
            ctx->dirty_layout_rank[w] &= ~(UINT64_C(1) << bit);
            uint32_t r = (w << 6u) + bit;
            if (r >= ctx->num_containers) {
                continue;
            }
            const struct ly_cont_op *op = &ctx->ops[r];
            if ((ctx->cur_state[op->slot] & LY_ST_VIS) == 0u) {
                continue;
            }
            ly_layout_op(ctx, r, eff_scale, surf_clip, false, true, nullptr, nullptr, &snapped_cnt);
            solved_cnt++;
            word = (bit < 63u) ? (ctx->dirty_layout_rank[w] & (~UINT64_C(0) << (bit + 1u))) : 0u;
        }
        ctx->dirty_layout_rank[w] = 0u;
    }

    ly_flush_paint_dirty(ctx);
    ctx->prev_root_w_sp = root_w_sp;
    ctx->prev_root_h_sp = root_h_sp;
    ctx->prev_scale_120 = eff_scale;
    ctx->any_dirty = false;
    ctx->last_op_was_follower = false;
    ctx->last_stats = (struct gb_layout_frame_stats){
        .dirty_ancestors_visited = env_visited,
        .containers_solved = solved_cnt,
        .subtrees_skipped =
            (ctx->num_containers > solved_cnt) ? (ctx->num_containers - solved_cnt) : 0u,
        .nodes_snapped = snapped_cnt,
        .damage_rects_emitted = ctx->damage_count,
        .firewall_contained = contained && !size_changed && !root_vis_changed,
    };
    return true;
}

bool gb_layout_solve_cold(struct gb_layout_ctx *ctx, int32_t root_w_lpx, int32_t root_h_lpx,
                          int32_t scale_120)
{
    return ly_solve_cold_impl(ctx, root_w_lpx, root_h_lpx, scale_120, false, 1.0);
}

bool gb_layout_solve_incremental(struct gb_layout_ctx *ctx, int32_t root_w_lpx, int32_t root_h_lpx,
                                 int32_t scale_120)
{
    return ly_solve_incremental_impl(ctx, root_w_lpx, root_h_lpx, scale_120, false, 1.0);
}

bool gb_layout_solve_cold_f64(struct gb_layout_ctx *ctx, int32_t root_w_lpx, int32_t root_h_lpx,
                              double scale_f64)
{
    return ly_solve_cold_impl(ctx, root_w_lpx, root_h_lpx, GB_LAYOUT_SCALE_1X, true, scale_f64);
}

bool gb_layout_solve_incremental_f64(struct gb_layout_ctx *ctx, int32_t root_w_lpx,
                                     int32_t root_h_lpx, double scale_f64)
{
    return ly_solve_incremental_impl(ctx, root_w_lpx, root_h_lpx, GB_LAYOUT_SCALE_1X, true,
                                     scale_f64);
}

bool gb_layout_solve_cold_scale(struct gb_layout_ctx *ctx, int32_t root_w_lpx, int32_t root_h_lpx,
                                gb_raster_scale scale)
{
    if (!gb_scale_valid(scale)) {
        return gb_layout_solve_cold(ctx, root_w_lpx, root_h_lpx, GB_LAYOUT_SCALE_1X);
    }
    if ((scale & gb_scale_tag) == 0u && scale <= (uint64_t)INT32_MAX) {
        return gb_layout_solve_cold(ctx, root_w_lpx, root_h_lpx, (int32_t)scale);
    }
    return gb_layout_solve_cold_f64(ctx, root_w_lpx, root_h_lpx, gb_scale_factor(scale));
}

bool gb_layout_solve_incremental_scale(struct gb_layout_ctx *ctx, int32_t root_w_lpx,
                                       int32_t root_h_lpx, gb_raster_scale scale)
{
    if (!gb_scale_valid(scale)) {
        return gb_layout_solve_incremental(ctx, root_w_lpx, root_h_lpx, GB_LAYOUT_SCALE_1X);
    }
    if ((scale & gb_scale_tag) == 0u && scale <= (uint64_t)INT32_MAX) {
        return gb_layout_solve_incremental(ctx, root_w_lpx, root_h_lpx, (int32_t)scale);
    }
    return gb_layout_solve_incremental_f64(ctx, root_w_lpx, root_h_lpx, gb_scale_factor(scale));
}

bool gb_layout_solve_cold_ex(struct gb_layout_ctx *ctx, double root_w, double root_h,
                             gb_raster_scale scale)
{
    if (!gb_scale_valid(scale)) {
        return ly_solve_cold_ex_impl(ctx, root_w, root_h, GB_LAYOUT_SCALE_1X, false, 1.0);
    }
    if ((scale & gb_scale_tag) == 0u && scale <= (uint64_t)INT32_MAX) {
        return ly_solve_cold_ex_impl(ctx, root_w, root_h, (int32_t)scale, false, 1.0);
    }
    return ly_solve_cold_ex_impl(ctx, root_w, root_h, GB_LAYOUT_SCALE_1X, true,
                                 gb_scale_factor(scale));
}

bool gb_layout_solve_incremental_ex(struct gb_layout_ctx *ctx, double root_w, double root_h,
                                    gb_raster_scale scale)
{
    if (!gb_scale_valid(scale)) {
        return ly_solve_incremental_ex_impl(ctx, root_w, root_h, GB_LAYOUT_SCALE_1X, false, 1.0);
    }
    if ((scale & gb_scale_tag) == 0u && scale <= (uint64_t)INT32_MAX) {
        return ly_solve_incremental_ex_impl(ctx, root_w, root_h, (int32_t)scale, false, 1.0);
    }
    return ly_solve_incremental_ex_impl(ctx, root_w, root_h, GB_LAYOUT_SCALE_1X, true,
                                        gb_scale_factor(scale));
}

/* ========================================================================== *
 * O(1) Incremental Property Mutators                                         *
 * ========================================================================== */

bool gb_layout_mark_paint_dirty(struct gb_layout_ctx *ctx, gb_layout_node_id id)
{
    uint32_t h, s;
    if (!ly_resolve_mut(ctx, id, &h, &s)) {
        return false;
    }
    ly_mark_paint_hs(ctx, h, s);
    return true;
}

bool gb_layout_set_pref_width_lpx(struct gb_layout_ctx *ctx, gb_layout_node_id id,
                                  int32_t new_pref_w_lpx, bool adjust_first_variant)
{
    uint32_t h, s;
    if (!ly_resolve_mut(ctx, id, &h, &s)) {
        return false;
    }
    if (__builtin_expect(new_pref_w_lpx < 0, 0)) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_SANITIZED_SPEC, id, true);
        new_pref_w_lpx = 0;
    }

    struct ly_hot_node *hn = &ctx->hot[s];
    struct ly_cold_node *cb = &ctx->cold[h];
    bool is_cont = ly_is_container_kind(ly_hot_kind(hn));

    struct ly_css_len_ext *le_pw = ly_css_len_get_h(ctx, h);
    if (__builtin_expect(le_pw != nullptr, 0)) {
        le_pw->unit[GB_LAYOUT_SLOT_WIDTH] = (uint8_t)GB_LAYOUT_LEN_PX;
        le_pw->val[GB_LAYOUT_SLOT_WIDTH] = (double)new_pref_w_lpx;
        if (le_pw->unit[GB_LAYOUT_SLOT_MAX_W] == GB_LAYOUT_LEN_PX &&
            (double)new_pref_w_lpx > le_pw->val[GB_LAYOUT_SLOT_MAX_W]) {
            le_pw->val[GB_LAYOUT_SLOT_MAX_W] = (double)new_pref_w_lpx;
        }
        enum gb_layout_firewall fw_pw = (enum gb_layout_firewall)(hn->meta & LY_META_FW_MASK);
        if (fw_pw == GB_LAYOUT_FW_NONE || fw_pw == GB_LAYOUT_FW_ISOLATED || !le_pw->has_fw_f64 ||
            (fw_pw == GB_LAYOUT_FW_TABULAR && (double)new_pref_w_lpx > le_pw->fw_stable_w_f64)) {
            le_pw->fw_stable_w_f64 = (double)new_pref_w_lpx;
            le_pw->has_fw_f64 = true;
        }
    }

    if (__builtin_expect(le_pw == nullptr && is_cont && ctx->schedule_baked &&
                             (hn->meta & LY_META_HAS_WIDE) == 0u && cb->wide_idx == LY_NO_U32 &&
                             (hn->flags & LY_FL_SPEC_VIS) != 0u &&
                             new_pref_w_lpx <= (int32_t)LY_LPX16_MAX &&
                             ly_hot_kind(hn) != GB_LAYOUT_KIND_VIEW_THAT_FITS,
                         1)) {
        uint16_t nlpx = (uint16_t)new_pref_w_lpx;
        cb->spec_pref_w = nlpx;
        hn->meta |= LY_META_EXPLICIT_W;
        if (hn->max_w != LY_LPX16_INF && nlpx > hn->max_w) {
            hn->max_w = nlpx;
        }
        if (cb->spec_max_w != LY_LPX16_INF && nlpx > cb->spec_max_w) {
            cb->spec_max_w = nlpx;
        }
        uint32_t vi = cb->var_idx;
        if (adjust_first_variant && (hn->flags & LY_FL_HAS_VAR) != 0u && vi != LY_NO_U32) {
            ctx->var_pool[vi].main_sp[0] = (int32_t)nlpx * GB_LAYOUT_SP_PER_LPX;
        }
        int32_t s_xw = (cb->spec_max_w == LY_LPX16_INF)
                           ? (int32_t)LY_LPX16_MAX
                           : ly_max_i32((int32_t)cb->spec_max_w, new_pref_w_lpx);
        int32_t nmw =
            ((hn->flags & LY_FL_HAS_VAR) != 0u && vi != LY_NO_U32 &&
             ctx->var_pool[vi].variant_count > 0u)
                ? ly_min_i32((int32_t)hn->min_w,
                             ctx->var_pool[vi].main_sp[ctx->var_pool[vi].variant_count - 1u] /
                                 GB_LAYOUT_SP_PER_LPX)
                : ly_clamp_i32((int32_t)cb->spec_min_w, 0, s_xw);
        enum gb_layout_firewall fw = (enum gb_layout_firewall)(hn->meta & LY_META_FW_MASK);
        int32_t npw = new_pref_w_lpx;
        if (fw == GB_LAYOUT_FW_NONE || fw == GB_LAYOUT_FW_ISOLATED) {
            npw = ly_clamp_i32(new_pref_w_lpx, nmw, s_xw);
            cb->fw_stable_w = (uint16_t)npw;
        } else {
            npw =
                ly_apply_firewall(ctx, h, s, new_pref_w_lpx * GB_LAYOUT_SP_PER_LPX,
                                  nmw * GB_LAYOUT_SP_PER_LPX, s_xw * GB_LAYOUT_SP_PER_LPX, false) /
                GB_LAYOUT_SP_PER_LPX;
        }
        ly_mark_paint_hs(ctx, h, s);
        uint32_t r = ly_slot_rank(ctx, s);
        if (r != LY_NO_U32) {
            if (ctx->has_op_aux) {
                ctx->op_aux[r].s_pref_w_lpx = nlpx;
                ctx->op_aux[r].eflags |= LY_EFL_EXPLICIT_W;
                if (ly_op_cnt(&ctx->ops[r]) == 0u) {
                    ctx->op_aux[r].eflags &= (uint8_t)~LY_EFL_FIXED_ENV;
                }
                if (cb->fw_stable_w <= LY_LPX16_MAX) {
                    ctx->op_aux[r].fw_stable_lpx = cb->fw_stable_w;
                }
            }
            ly_bit_set(ctx->dirty_layout_rank, r);
            ctx->any_dirty = true;
        }
        if (hn->min_w != (uint16_t)nmw || hn->pref_w != (uint16_t)npw || adjust_first_variant) {
            hn->min_w = (uint16_t)nmw;
            hn->pref_w = (uint16_t)npw;
            if (r != LY_NO_U32) {
                ly_invalidate_rank_knot(ctx, r);
            }
            ly_mark_parent_env_dirty(ctx, h);
        }
        return true;
    }

    int32_t w_sp = ly_lpx_to_sp(new_pref_w_lpx);
    int32_t smin = ly_spec_min_w_h(ctx, h), smax = ly_spec_max_w_h(ctx, h);
    int32_t hmin = is_cont ? ly_min_w_s(ctx, s) : ly_min_i32(smin, w_sp);
    int32_t hmax = ly_max_i32(smax, w_sp);

    ly_set_spec_w(ctx, h, s, smin, w_sp, hmax);
    hn->meta |= LY_META_EXPLICIT_W;
    uint32_t vi = cb->var_idx;
    if (adjust_first_variant && (hn->flags & LY_FL_HAS_VAR) != 0u && vi != LY_NO_U32) {
        ctx->var_pool[vi].main_sp[0] = w_sp;
    }
    ly_mark_paint_hs(ctx, h, s);

    if (is_cont) {
        if (ctx->schedule_baked && ctx->has_op_aux) {
            uint32_t r = ly_slot_rank(ctx, s);
            if (r != LY_NO_U32) {
                ctx->op_aux[r].eflags &= (uint8_t)~(LY_EFL_FAST_OK | LY_EFL_FIXED_ENV);
            }
        }
        ly_set_hot_max_w(ctx, h, s, hmax);
        ly_mark_node_env_dirty(ctx, h, s);
        return true;
    }

    int32_t stable = ly_fw_stable_h(ctx, h);
    int32_t new_exp = ly_apply_firewall(ctx, h, s, w_sp, hmin, ly_max_i32(hmax, stable), false);
    hmax = ly_max_i32(hmax, new_exp);
    ly_set_hot_max_w(ctx, h, s, hmax);

    bool vis = (hn->flags & LY_FL_SPEC_VIS) != 0u;
    int32_t eff_min = vis ? hmin : 0, eff_pref = vis ? new_exp : 0;
    if (eff_pref != ly_pref_w_s(ctx, s) || eff_min != ly_min_w_s(ctx, s)) {
        ly_set_hot_env(ctx, h, s, eff_min, eff_pref, ly_min_h_s(ctx, s), ly_pref_h_s(ctx, s));
        ly_mark_node_env_dirty(ctx, h, s);
    }
    return true;
}

bool gb_layout_set_pref_height_lpx(struct gb_layout_ctx *ctx, gb_layout_node_id id,
                                   int32_t new_pref_h_lpx)
{
    uint32_t h, s;
    if (!ly_resolve_mut(ctx, id, &h, &s)) {
        return false;
    }
    if (new_pref_h_lpx < 0) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_SANITIZED_SPEC, id, true);
        new_pref_h_lpx = 0;
    }
    int32_t h_sp = ly_lpx_to_sp(new_pref_h_lpx);
    int32_t smin = ly_spec_min_h_h(ctx, h), smax = ly_spec_max_h_h(ctx, h);
    int32_t hmax = ly_max_i32(smax, h_sp);
    int32_t hmin = ly_min_i32(smin, h_sp);
    ly_set_spec_h(ctx, h, s, hmin, h_sp, hmax);
    ly_set_hot_max_h(ctx, h, s, hmax);
    struct ly_css_len_ext *le_ph = ly_css_len_get_h(ctx, h);
    if (__builtin_expect(le_ph != nullptr, 0)) {
        le_ph->unit[GB_LAYOUT_SLOT_HEIGHT] = (uint8_t)GB_LAYOUT_LEN_PX;
        le_ph->val[GB_LAYOUT_SLOT_HEIGHT] = (double)new_pref_h_lpx;
        if (le_ph->unit[GB_LAYOUT_SLOT_MAX_H] == GB_LAYOUT_LEN_PX &&
            (double)new_pref_h_lpx > le_ph->val[GB_LAYOUT_SLOT_MAX_H]) {
            le_ph->val[GB_LAYOUT_SLOT_MAX_H] = (double)new_pref_h_lpx;
        }
    }
    ly_mark_paint_hs(ctx, h, s);

    struct ly_hot_node *hn = &ctx->hot[s];
    if (ly_is_container_kind(ly_hot_kind(hn))) {
        if (ctx->schedule_baked && ctx->has_op_aux) {
            uint32_t r = ly_slot_rank(ctx, s);
            if (r != LY_NO_U32) {
                ctx->op_aux[r].eflags &= (uint8_t)~(LY_EFL_FAST_OK | LY_EFL_FIXED_ENV);
            }
        }
        ly_mark_node_env_dirty(ctx, h, s);
    } else {
        bool vis = (hn->flags & LY_FL_SPEC_VIS) != 0u;
        int32_t eff_mh = vis ? hmin : 0, eff_ph = vis ? h_sp : 0;
        if (eff_mh != ly_min_h_s(ctx, s) || eff_ph != ly_pref_h_s(ctx, s)) {
            ly_set_hot_env(ctx, h, s, ly_min_w_s(ctx, s), ly_pref_w_s(ctx, s), eff_mh, eff_ph);
            ly_mark_node_env_dirty(ctx, h, s);
        }
    }
    return true;
}

bool gb_layout_set_bounds_lpx(struct gb_layout_ctx *ctx, gb_layout_node_id id, int32_t min_w,
                              int32_t pref_w, int32_t max_w, int32_t min_h, int32_t pref_h,
                              int32_t max_h)
{
    uint32_t h, s;
    if (!ly_resolve_mut(ctx, id, &h, &s)) {
        return false;
    }
    bool san = (min_w < 0 || pref_w < 0 || max_w < 0 || min_h < 0 || pref_h < 0 || max_h < 0);
    if (max_w > 0 && max_w < GB_LAYOUT_UNBOUNDED_LPX && min_w > max_w) {
        san = true;
    }
    if (max_h > 0 && max_h < GB_LAYOUT_UNBOUNDED_LPX && min_h > max_h) {
        san = true;
    }
    int32_t xw = (max_w <= 0 || max_w >= GB_LAYOUT_UNBOUNDED_LPX) ? LY_INF_SP : ly_lpx_to_sp(max_w);
    int32_t mw = ly_clamp_i32(ly_lpx_to_sp(min_w), 0, xw);
    int32_t pw = ly_clamp_i32(ly_lpx_to_sp(pref_w), mw, xw);
    int32_t xh = (max_h <= 0 || max_h >= GB_LAYOUT_UNBOUNDED_LPX) ? LY_INF_SP : ly_lpx_to_sp(max_h);
    int32_t mh = ly_clamp_i32(ly_lpx_to_sp(min_h), 0, xh);
    int32_t ph = ly_clamp_i32(ly_lpx_to_sp(pref_h), mh, xh);

    struct ly_hot_node *hn = &ctx->hot[s];
    if (pref_w > 0) {
        hn->meta |= LY_META_EXPLICIT_W;
    } else {
        hn->meta &= (uint8_t)~LY_META_EXPLICIT_W;
    }
    ly_set_spec_w(ctx, h, s, mw, pw, xw);
    ly_set_spec_h(ctx, h, s, mh, ph, xh);
    ly_set_hot_max_w(ctx, h, s, xw);
    ly_set_hot_max_h(ctx, h, s, xh);
    struct ly_css_len_ext *le_b = ly_css_len_get_h(ctx, h);
    if (__builtin_expect(le_b != nullptr, 0)) {
        le_b->unit[GB_LAYOUT_SLOT_MIN_W] =
            (uint8_t)((min_w > 0) ? GB_LAYOUT_LEN_PX : GB_LAYOUT_LEN_AUTO);
        le_b->val[GB_LAYOUT_SLOT_MIN_W] = (double)ly_max_i32(0, min_w);
        le_b->unit[GB_LAYOUT_SLOT_WIDTH] =
            (uint8_t)((pref_w > 0) ? GB_LAYOUT_LEN_PX : GB_LAYOUT_LEN_AUTO);
        le_b->val[GB_LAYOUT_SLOT_WIDTH] = (double)ly_max_i32(0, pref_w);
        bool has_mxw = (max_w > 0 && max_w < GB_LAYOUT_UNBOUNDED_LPX);
        le_b->unit[GB_LAYOUT_SLOT_MAX_W] =
            (uint8_t)(has_mxw ? GB_LAYOUT_LEN_PX : GB_LAYOUT_LEN_NONE);
        le_b->val[GB_LAYOUT_SLOT_MAX_W] = has_mxw ? (double)max_w : 0.0;
        le_b->unit[GB_LAYOUT_SLOT_MIN_H] =
            (uint8_t)((min_h > 0) ? GB_LAYOUT_LEN_PX : GB_LAYOUT_LEN_AUTO);
        le_b->val[GB_LAYOUT_SLOT_MIN_H] = (double)ly_max_i32(0, min_h);
        le_b->unit[GB_LAYOUT_SLOT_HEIGHT] =
            (uint8_t)((pref_h > 0) ? GB_LAYOUT_LEN_PX : GB_LAYOUT_LEN_AUTO);
        le_b->val[GB_LAYOUT_SLOT_HEIGHT] = (double)ly_max_i32(0, pref_h);
        bool has_mxh = (max_h > 0 && max_h < GB_LAYOUT_UNBOUNDED_LPX);
        le_b->unit[GB_LAYOUT_SLOT_MAX_H] =
            (uint8_t)(has_mxh ? GB_LAYOUT_LEN_PX : GB_LAYOUT_LEN_NONE);
        le_b->val[GB_LAYOUT_SLOT_MAX_H] = has_mxh ? (double)max_h : 0.0;
    }
    ly_mark_paint_hs(ctx, h, s);

    if (ly_is_container_kind(ly_hot_kind(hn))) {
        if (ctx->schedule_baked && ctx->has_op_aux) {
            uint32_t r = ly_slot_rank(ctx, s);
            if (r != LY_NO_U32) {
                ctx->op_aux[r].eflags &= (uint8_t)~(LY_EFL_FAST_OK | LY_EFL_FIXED_ENV);
            }
        }
    } else {
        int32_t eff_pw = ly_apply_firewall(ctx, h, s, pw, mw, xw, false);
        bool vis = (hn->flags & LY_FL_SPEC_VIS) != 0u;
        ly_set_hot_env(ctx, h, s, vis ? mw : 0, vis ? eff_pw : 0, vis ? mh : 0, vis ? ph : 0);
    }
    ly_mark_node_env_dirty(ctx, h, s);
    if (san) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_SANITIZED_SPEC, id, true);
    }
    return true;
}

bool gb_layout_set_spacings(struct gb_layout_ctx *ctx, gb_layout_node_id id, int16_t pad_l,
                            int16_t pad_r, int16_t pad_t, int16_t pad_b, int16_t gap)
{
    uint32_t h, s;
    if (!ly_resolve_mut(ctx, id, &h, &s)) {
        return false;
    }
    if (!ly_is_container_kind(ly_hot_kind(&ctx->hot[s]))) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_INVALID_TOPOLOGY, id, false);
        return false;
    }
    bool san = (pad_l < 0 || pad_r < 0 || pad_t < 0 || pad_b < 0 || gap < 0);
    if (pad_l < 0) {
        pad_l = 0;
    }
    if (pad_r < 0) {
        pad_r = 0;
    }
    if (pad_t < 0) {
        pad_t = 0;
    }
    if (pad_b < 0) {
        pad_b = 0;
    }
    if (gap < 0) {
        gap = 0;
    }
    bool any_wide = (pad_l >= 255 || pad_r >= 255 || pad_t >= 255 || pad_b >= 255 || gap >= 255);
    if (any_wide || ctx->cold[h].wide_idx != LY_NO_U32) {
        uint32_t wi = ly_ensure_wide(ctx, h, s);
        if (wi != LY_NO_U32) {
            ctx->wide_pool[wi].pad_l = pad_l;
            ctx->wide_pool[wi].pad_r = pad_r;
            ctx->wide_pool[wi].pad_t = pad_t;
            ctx->wide_pool[wi].pad_b = pad_b;
            ctx->wide_pool[wi].gap = gap;
        }
    }
    struct ly_cold_node *cb = &ctx->cold[h];
    cb->u.cont.pad_l = (pad_l < 255) ? (uint8_t)pad_l : LY_PAD_WIDE;
    cb->u.cont.pad_r = (pad_r < 255) ? (uint8_t)pad_r : LY_PAD_WIDE;
    cb->u.cont.pad_t = (pad_t < 255) ? (uint8_t)pad_t : LY_PAD_WIDE;
    cb->u.cont.pad_b = (pad_b < 255) ? (uint8_t)pad_b : LY_PAD_WIDE;
    cb->u.cont.gap = (gap < 255) ? (uint8_t)gap : LY_PAD_WIDE;
    ctx->slot_fast[s].val = (uint16_t)((int32_t)pad_l + (int32_t)pad_r);

    if (ctx->schedule_baked) {
        uint32_t r = ly_slot_rank(ctx, s);
        if (r != LY_NO_U32) {
            ctx->ops[r].pad_l = cb->u.cont.pad_l;
            ctx->ops[r].pad_r = cb->u.cont.pad_r;
            ctx->ops[r].pad_t = cb->u.cont.pad_t;
            ctx->ops[r].pad_b = cb->u.cont.pad_b;
            ctx->ops[r].gap = cb->u.cont.gap;
            if (ctx->has_op_aux) {
                ctx->op_aux[r].eflags &= (uint8_t)~LY_EFL_FIXED_ENV;
                if (any_wide) {
                    ctx->op_aux[r].eflags &= (uint8_t)~LY_EFL_FAST_OK;
                }
            }
        }
    }
    struct ly_css_len_ext *le_sp = ly_css_len_get_h(ctx, h);
    if (__builtin_expect(le_sp != nullptr, 0)) {
        le_sp->unit[GB_LAYOUT_SLOT_PAD_L] = (uint8_t)GB_LAYOUT_LEN_PX;
        le_sp->unit[GB_LAYOUT_SLOT_PAD_R] = (uint8_t)GB_LAYOUT_LEN_PX;
        le_sp->unit[GB_LAYOUT_SLOT_PAD_T] = (uint8_t)GB_LAYOUT_LEN_PX;
        le_sp->unit[GB_LAYOUT_SLOT_PAD_B] = (uint8_t)GB_LAYOUT_LEN_PX;
        le_sp->unit[GB_LAYOUT_SLOT_COL_GAP] = (uint8_t)GB_LAYOUT_LEN_PX;
        le_sp->unit[GB_LAYOUT_SLOT_ROW_GAP] = (uint8_t)GB_LAYOUT_LEN_PX;
        le_sp->val[GB_LAYOUT_SLOT_PAD_L] = (double)pad_l;
        le_sp->val[GB_LAYOUT_SLOT_PAD_R] = (double)pad_r;
        le_sp->val[GB_LAYOUT_SLOT_PAD_T] = (double)pad_t;
        le_sp->val[GB_LAYOUT_SLOT_PAD_B] = (double)pad_b;
        memset(le_sp->border, 0, sizeof(le_sp->border));
        le_sp->val[GB_LAYOUT_SLOT_COL_GAP] = (double)gap;
        le_sp->val[GB_LAYOUT_SLOT_ROW_GAP] = (double)gap;
    }
    ly_mark_paint_hs(ctx, h, s);
    ly_mark_node_env_dirty(ctx, h, s);
    if (san) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_SANITIZED_SPEC, id, true);
    }
    return true;
}

bool gb_layout_set_css_lengths(struct gb_layout_ctx *ctx, gb_layout_node_id id,
                               const struct gb_layout_css_lengths *css_len, uint16_t css_flags)
{
    uint32_t h, s;
    if (css_len == nullptr || !ly_resolve_mut(ctx, id, &h, &s)) {
        return false;
    }
    bool was_new = (ctx->h_css_idx == nullptr || ctx->h_css_idx[h] == LY_NO_U32 ||
                    ctx->css_pool[ctx->h_css_idx[h]].len_idx == LY_NO_U32);
    uint32_t li = ly_ensure_css_len(ctx, h);
    if (li == LY_NO_U32) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_CAPACITY_EXCEEDED, id, false);
        return false;
    }
    struct ly_css_len_ext *le = &ctx->ext_state->len_pool[li];
    bool is_cont = ly_is_container_kind(ly_hot_kind(&ctx->hot[s]));
    if (was_new && !is_cont) {
        enum gb_layout_node_kind kind = ly_hot_kind(&ctx->hot[s]);
        if (kind == GB_LAYOUT_KIND_LEAF_TEXT || (ctx->cold[h].u.text.meas_flags & 0x8000u) != 0u) {
            struct gb_layout_measure_f64_out mf = {0};
            ly_measure_leaf_f64(ctx, h, s, HUGE_VAL, HUGE_VAL, &mf);
            le->intr_min_w = mf.min_w;
            le->intr_pref_w = mf.pref_w;
            le->intr_max_w = mf.max_w;
            le->intr_min_h = mf.min_h;
            le->intr_pref_h = mf.pref_h;
            le->intr_max_h = mf.max_h;
            le->intr_base_x = mf.baseline_x;
            le->intr_base_y = mf.baseline_y;
            le->has_intr_base = mf.has_baseline;
        } else {
            le->intr_min_w = (double)ly_min_w_s(ctx, s) / 120.0;
            le->intr_pref_w = (double)ly_pref_w_s(ctx, s) / 120.0;
            le->intr_max_w = le->intr_pref_w;
            le->intr_min_h = (double)ly_min_h_s(ctx, s) / 120.0;
            le->intr_pref_h = (double)ly_pref_h_s(ctx, s) / 120.0;
            le->intr_max_h = le->intr_pref_h;
            int32_t asc = ly_ascent_sp_s(ctx, s);
            if (asc != INT32_MIN) {
                le->intr_base_y = (double)asc / 120.0;
                le->has_intr_base = true;
            }
        }
        enum gb_layout_firewall fw = (enum gb_layout_firewall)(ctx->hot[s].meta & LY_META_FW_MASK);
        if (fw == GB_LAYOUT_FW_FIXED || fw == GB_LAYOUT_FW_TABULAR ||
            fw == GB_LAYOUT_FW_HYSTERESIS) {
            le->fw_stable_w_f64 = (double)ly_fw_stable_h(ctx, h) / 120.0;
            le->has_fw_f64 = true;
        }
    }
    memcpy(le->val, css_len->values, sizeof(le->val));
    memcpy(le->unit, css_len->units, sizeof(le->unit));
    memcpy(le->border, css_len->border, sizeof(le->border));
    le->has_f64_weights = css_len->has_f64_weights;
    if (css_len->has_f64_weights) {
        le->grow_f64 =
            (isfinite(css_len->grow_f64) && css_len->grow_f64 >= 0.0) ? css_len->grow_f64 : 0.0;
        le->shrink_f64 = (isfinite(css_len->shrink_f64) && css_len->shrink_f64 >= 0.0)
                             ? css_len->shrink_f64
                             : 0.0;
        uint32_t gq8 = 0u, sq8 = 0u;
        bool gnw = false, snw = false, gsan = false, ssan = false;
        ctx->hot[s].grow_enc = ly_encode_weight((float)le->grow_f64, &gq8, &gnw, &gsan);
        ctx->hot[s].shrink_enc = ly_encode_weight((float)le->shrink_f64, &sq8, &snw, &ssan);
        if (gnw || snw || ctx->cold[h].wide_idx != LY_NO_U32) {
            uint32_t wi = ly_ensure_wide(ctx, h, s);
            if (wi != LY_NO_U32) {
                ctx->wide_pool[wi].grow_q8 = gq8;
                ctx->wide_pool[wi].shrink_q8 = sq8;
            }
        }
    } else {
        le->grow_f64 = (double)ly_grow_q8_s(ctx, s) / 256.0;
        le->shrink_f64 = (double)ly_shrink_q8_s(ctx, s) / 256.0;
    }
    uint32_t ci = ctx->h_css_idx[h];
    le->has_f64_scroll = css_len->has_f64_scroll;
    if (css_len->has_f64_scroll) {
        le->scroll_f64[0] = (isfinite(css_len->scroll_f64[0]) && css_len->scroll_f64[0] >= 0.0)
                                ? css_len->scroll_f64[0]
                                : 0.0;
        le->scroll_f64[1] = (isfinite(css_len->scroll_f64[1]) && css_len->scroll_f64[1] >= 0.0)
                                ? css_len->scroll_f64[1]
                                : 0.0;
        if (ci != LY_NO_U32) {
            ctx->css_pool[ci].scroll_x_sp = ly_f64_to_sp120(le->scroll_f64[0]);
            ctx->css_pool[ci].scroll_y_sp = ly_f64_to_sp120(le->scroll_f64[1]);
        }
    } else if (ci != LY_NO_U32) {
        le->scroll_f64[0] = (double)ctx->css_pool[ci].scroll_x_sp / 120.0;
        le->scroll_f64[1] = (double)ctx->css_pool[ci].scroll_y_sp / 120.0;
    }
    uint16_t eff_flags = css_flags;
    if (is_cont &&
        (enum gb_layout_axis)(ctx->cold[h].u.cont.layout_pack & 7u) == GB_LAYOUT_AXIS_SCROLL &&
        (eff_flags & (GB_LAYOUT_CSS_SCROLL_X | GB_LAYOUT_CSS_SCROLL_Y)) == 0u) {
        eff_flags |= GB_LAYOUT_CSS_SCROLL_Y;
    }
    if (ci != LY_NO_U32) {
        struct ly_css_ext *ce = &ctx->css_pool[ci];
        ce->css_flags = eff_flags;
        ce->margin_t_sp = (le->unit[GB_LAYOUT_SLOT_MAR_T] == GB_LAYOUT_LEN_PX)
                              ? ly_f64_to_sp120(le->val[GB_LAYOUT_SLOT_MAR_T])
                              : 0;
        ce->margin_r_sp = (le->unit[GB_LAYOUT_SLOT_MAR_R] == GB_LAYOUT_LEN_PX)
                              ? ly_f64_to_sp120(le->val[GB_LAYOUT_SLOT_MAR_R])
                              : 0;
        ce->margin_b_sp = (le->unit[GB_LAYOUT_SLOT_MAR_B] == GB_LAYOUT_LEN_PX)
                              ? ly_f64_to_sp120(le->val[GB_LAYOUT_SLOT_MAR_B])
                              : 0;
        ce->margin_l_sp = (le->unit[GB_LAYOUT_SLOT_MAR_L] == GB_LAYOUT_LEN_PX)
                              ? ly_f64_to_sp120(le->val[GB_LAYOUT_SLOT_MAR_L])
                              : 0;
        if (le->unit[GB_LAYOUT_SLOT_COL_GAP] == GB_LAYOUT_LEN_PX &&
            le->val[GB_LAYOUT_SLOT_COL_GAP] >= 0.0) {
            ce->col_gap_sp = ly_f64_to_sp120(le->val[GB_LAYOUT_SLOT_COL_GAP]);
        }
        if (le->unit[GB_LAYOUT_SLOT_ROW_GAP] == GB_LAYOUT_LEN_PX &&
            le->val[GB_LAYOUT_SLOT_ROW_GAP] >= 0.0) {
            ce->row_gap_sp = ly_f64_to_sp120(le->val[GB_LAYOUT_SLOT_ROW_GAP]);
        }
        if ((eff_flags & (GB_LAYOUT_CSS_VISIBLE_NO_CLIP | GB_LAYOUT_CSS_BORDER_CLIP)) != 0u) {
            ctx->has_visible_no_clip = true;
        }
    }
    ctx->has_clip_or_scroll = true;
    if (le->unit[GB_LAYOUT_SLOT_WIDTH] == GB_LAYOUT_LEN_PX) {
        ctx->hot[s].meta |= LY_META_EXPLICIT_W;
    } else {
        ctx->hot[s].meta &= (uint8_t)~LY_META_EXPLICIT_W;
    }
    if (is_cont &&
        (enum gb_layout_axis)(ctx->cold[h].u.cont.layout_pack & 7u) == GB_LAYOUT_AXIS_ROW &&
        (eff_flags & GB_LAYOUT_CSS_WRAP) != 0u) {
        bool wide = ctx->wide_ids;
        uint32_t ah = h;
        while (ah != LY_NO_U32) {
            uint32_t as = ly_idx_get(ctx->h_to_slot, wide, ah);
            if (as != LY_NO_U32) {
                ctx->hot[as].flags |= LY_FL_HAS_HFW;
            }
            ah = ly_idx_get(ctx->h_parent, wide, ah);
        }
    }
    if (ctx->schedule_baked) {
        if (is_cont) {
            uint32_t r = ly_slot_rank(ctx, s);
            if (r != LY_NO_U32) {
                ly_op_bic_flags(&ctx->ops[r], LY_OPF_SIMPLE_FIT | LY_OPF_SMALL_BOX8);
                if (ctx->has_op_aux) {
                    ctx->op_aux[r].eflags &= (uint8_t)~(LY_EFL_FAST_OK | LY_EFL_FIXED_ENV);
                }
                ly_invalidate_rank_knot(ctx, r);
            }
        }
        bool wide = ctx->wide_ids;
        uint32_t ph = ly_idx_get(ctx->h_parent, wide, h);
        if (ph != LY_NO_U32) {
            uint32_t ps = ly_idx_get(ctx->h_to_slot, wide, ph);
            if (ps != LY_NO_U32) {
                uint32_t pr = ly_slot_rank(ctx, ps);
                if (pr != LY_NO_U32) {
                    ly_op_bic_flags(&ctx->ops[pr], LY_OPF_SIMPLE_FIT | LY_OPF_SMALL_BOX8);
                    if (ctx->has_op_aux) {
                        ctx->op_aux[pr].eflags &= (uint8_t)~(LY_EFL_FAST_OK | LY_EFL_FIXED_ENV);
                    }
                    ly_bit_set(ctx->dirty_env_rank, pr);
                    ly_bit_set(ctx->dirty_layout_rank, pr);
                    ly_invalidate_rank_knot(ctx, pr);
                }
            }
        }
    }
    ly_mark_paint_hs(ctx, h, s);
    ly_mark_node_env_dirty(ctx, h, s);
    return true;
}

bool gb_layout_set_flags(struct gb_layout_ctx *ctx, gb_layout_node_id id, bool visible,
                         bool interactive, bool opaque)
{
    uint32_t h, s;
    if (!ly_resolve_mut(ctx, id, &h, &s)) {
        return false;
    }
    uint8_t fl = ctx->hot[s].flags;
    bool cur_i = (fl & LY_FL_INTERACTIVE) != 0u;
    bool cur_o = (fl & LY_FL_OPAQUE) != 0u;
    if (cur_i != interactive) {
        if (interactive) {
            ctx->hot[s].flags |= LY_FL_INTERACTIVE;
            if (ctx->schedule_baked) {
                ly_bit_set(ctx->interactive_bits, s);
                ctx->num_interactive++;
            }
        } else {
            ctx->hot[s].flags &= (uint8_t)~LY_FL_INTERACTIVE;
            if (ctx->schedule_baked) {
                ly_bit_clr(ctx->interactive_bits, s);
                if (ctx->num_interactive > 0u) {
                    ctx->num_interactive--;
                }
            }
        }
    }
    if (cur_o != opaque) {
        if (opaque) {
            ctx->hot[s].flags |= LY_FL_OPAQUE;
            if (ctx->schedule_baked) {
                ly_bit_set(ctx->opaque_bits, s);
                ctx->num_opaque++;
            }
        } else {
            ctx->hot[s].flags &= (uint8_t)~LY_FL_OPAQUE;
            if (ctx->schedule_baked) {
                ly_bit_clr(ctx->opaque_bits, s);
                if (ctx->num_opaque > 0u) {
                    ctx->num_opaque--;
                }
            }
        }
        ly_mark_paint_hs(ctx, h, s);
    }
    return gb_layout_set_visible(ctx, id, visible);
}

bool gb_layout_set_corner_radius(struct gb_layout_ctx *ctx, gb_layout_node_id id,
                                 int16_t corner_radius_lpx)
{
    uint32_t h, s;
    if (!ly_resolve_mut(ctx, id, &h, &s)) {
        return false;
    }
    if (corner_radius_lpx < 0) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_SANITIZED_SPEC, id, true);
        corner_radius_lpx = 0;
    }
    if (corner_radius_lpx >= 255 || ctx->cold[h].wide_idx != LY_NO_U32) {
        uint32_t wi = ly_ensure_wide(ctx, h, s);
        if (wi != LY_NO_U32) {
            ctx->wide_pool[wi].corner_r_lpx = (int32_t)corner_radius_lpx;
        }
    }
    ctx->cold[h].corner_r_u8 = (corner_radius_lpx < 255) ? (uint8_t)corner_radius_lpx : 255u;
    ly_mark_paint_hs(ctx, h, s);
    return true;
}

bool gb_layout_set_scroll_sp120(struct gb_layout_ctx *ctx, gb_layout_node_id id,
                                int32_t scroll_x_sp, int32_t scroll_y_sp)
{
    uint32_t h, s;
    if (!ly_resolve_mut(ctx, id, &h, &s)) {
        return false;
    }
    if (!ly_is_container_kind(ly_hot_kind(&ctx->hot[s]))) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_INVALID_TOPOLOGY, id, false);
        return false;
    }
    int32_t sx = ly_max_i32(0, scroll_x_sp);
    int32_t sy = ly_max_i32(0, scroll_y_sp);
    uint32_t ci = ly_ensure_css(ctx, h);
    if (ci == LY_NO_U32) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_CAPACITY_EXCEEDED, id, false);
        return false;
    }
    struct ly_css_ext *ce = &ctx->css_pool[ci];
    struct ly_css_len_ext *le_sc = ly_css_len_get_h(ctx, h);
    bool le_chg = false;
    if (__builtin_expect(le_sc != nullptr, 0)) {
        double dsx = (double)sx / 120.0, dsy = (double)sy / 120.0;
        if (le_sc->scroll_f64[0] != dsx || le_sc->scroll_f64[1] != dsy) {
            le_sc->scroll_f64[0] = dsx;
            le_sc->scroll_f64[1] = dsy;
            le_chg = true;
        }
    }
    if (ce->scroll_x_sp == sx && ce->scroll_y_sp == sy && !le_chg) {
        return true;
    }
    ce->scroll_x_sp = sx;
    ce->scroll_y_sp = sy;
    ctx->any_dirty = true;
    if (ctx->schedule_baked) {
        uint32_t r = ly_slot_rank(ctx, s);
        if (r != LY_NO_U32) {
            ly_bit_set(ctx->dirty_layout_rank, r);
        }
    }
    return true;
}

bool gb_layout_set_text_metrics(struct gb_layout_ctx *ctx, gb_layout_node_id id, uint16_t glyphs,
                                int32_t new_pref_w_lpx)
{
    uint32_t h, s;
    if (!ly_resolve_mut(ctx, id, &h, &s)) {
        return false;
    }
    if (__builtin_expect(new_pref_w_lpx < 0, 0)) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_SANITIZED_SPEC, id, true);
        new_pref_w_lpx = 0;
    }

    struct ly_hot_node *hn = &ctx->hot[s];
    struct ly_cold_node *cb = &ctx->cold[h];
    bool is_txt = (ly_hot_kind(hn) == GB_LAYOUT_KIND_LEAF_TEXT);
    struct ly_css_len_ext *le_tm = ly_css_len_get_h(ctx, h);
    if (__builtin_expect(le_tm != nullptr, 0)) {
        double nw = (double)new_pref_w_lpx;
        enum gb_layout_firewall fw_tm = (enum gb_layout_firewall)(hn->meta & LY_META_FW_MASK);
        double old_eff = le_tm->has_fw_f64 ? le_tm->fw_stable_w_f64 : le_tm->intr_pref_w;
        le_tm->intr_pref_w = nw;
        le_tm->intr_max_w = fmax(le_tm->intr_min_w, nw);
        if (fw_tm == GB_LAYOUT_FW_NONE || fw_tm == GB_LAYOUT_FW_ISOLATED || !le_tm->has_fw_f64) {
            le_tm->fw_stable_w_f64 = nw;
            le_tm->has_fw_f64 = true;
        } else if (fw_tm == GB_LAYOUT_FW_TABULAR && nw > le_tm->fw_stable_w_f64) {
            le_tm->fw_stable_w_f64 = nw;
        }
        if (le_tm->fw_stable_w_f64 == old_eff &&
            (fw_tm == GB_LAYOUT_FW_TABULAR || fw_tm == GB_LAYOUT_FW_FIXED)) {
            if (is_txt) {
                cb->u.text.text_glyphs = glyphs;
                ctx->slot_fast[s].val = glyphs;
            }
            ly_mark_paint_hs(ctx, h, s);
            return true;
        }
    }

    /* ULTRA-FAST PATH A: Unchanged glyph count & width (10 ins!) */
    if (__builtin_expect(le_tm == nullptr && is_txt && cb->u.text.text_glyphs == glyphs &&
                             ((cb->wide_idx == LY_NO_U32)
                                  ? ((int32_t)cb->spec_pref_w == new_pref_w_lpx)
                                  : (ly_spec_pref_w_h(ctx, h) == ly_lpx_to_sp(new_pref_w_lpx))),
                         1)) {
        ly_mark_paint_hs(ctx, h, s);
        return true;
    }

    /* ULTRA-FAST PATH B: Firewall-absorbed TABULAR/FIXED text wiggle (16 ins!) */
    if (__builtin_expect(le_tm == nullptr && is_txt && (hn->meta & LY_META_HAS_WIDE) == 0u &&
                             cb->wide_idx == LY_NO_U32 &&
                             (hn->flags & (LY_FL_SPEC_VIS | LY_FL_HAS_HFW)) == LY_FL_SPEC_VIS &&
                             new_pref_w_lpx <= (int32_t)LY_LPX16_MAX,
                         1)) {
        enum gb_layout_firewall fw = (enum gb_layout_firewall)(hn->meta & LY_META_FW_MASK);
        uint16_t stab = cb->fw_stable_w;
        if ((fw == GB_LAYOUT_FW_TABULAR && new_pref_w_lpx <= (int32_t)stab) ||
            (fw == GB_LAYOUT_FW_FIXED && stab == hn->pref_w)) {
            cb->u.text.text_glyphs = glyphs;
            cb->spec_pref_w = (uint16_t)new_pref_w_lpx;
            ctx->slot_fast[s].val = glyphs;
            if (ctx->has_cold_solved && ctx->slot_out[s].visible) {
                uint8_t adv = ctx->slot_fast[s].aux;
                int32_t box_w = ctx->log_box[s].u1 - ctx->log_box[s].u0;
                uint32_t iu = (box_w > 0) ? (uint32_t)box_w : 0u;
                uint32_t adv_u = (uint32_t)adv * (uint32_t)GB_LAYOUT_SP_PER_LPX;
                if (__builtin_expect(adv == 0u || glyphs == 0u ||
                                         (uint64_t)iu >= (uint64_t)glyphs * (uint64_t)adv_u,
                                     1)) {
                    ctx->slot_out[s].visible_glyphs = glyphs;
                    ctx->slot_out[s].truncated = false;
                } else {
                    uint32_t fit = iu / adv_u;
                    if (fit >= (uint32_t)glyphs) {
                        fit = (uint32_t)glyphs - 1u;
                    }
                    ctx->slot_out[s].visible_glyphs = (uint16_t)fit;
                    ctx->slot_out[s].truncated = true;
                }
            }
            ly_mark_paint_hs(ctx, h, s);
            return true;
        }
    }

    int32_t w_sp = ly_lpx_to_sp(new_pref_w_lpx);
    if (is_txt) {
        cb->u.text.text_glyphs = glyphs;
        ctx->slot_fast[s].val = glyphs;
    }

    int32_t smin = ly_spec_min_w_h(ctx, h), smax = ly_spec_max_w_h(ctx, h);
    enum gb_layout_firewall fw = (enum gb_layout_firewall)(hn->meta & LY_META_FW_MASK);
    int32_t stable = ly_fw_stable_h(ctx, h);
    int32_t hmin =
        (fw == GB_LAYOUT_FW_TABULAR || fw == GB_LAYOUT_FW_FIXED) ? smin : ly_min_i32(smin, w_sp);
    int32_t hmax = ly_max_i32(smax, w_sp);
    ly_set_spec_w(ctx, h, s, smin, w_sp, smax);
    ly_mark_paint_hs(ctx, h, s);

    int32_t new_exp = ly_apply_firewall(ctx, h, s, w_sp, hmin, ly_max_i32(hmax, stable), false);
    hmax = ly_max_i32(hmax, new_exp);
    ly_set_hot_max_w(ctx, h, s, hmax);

    bool vis = (hn->flags & LY_FL_SPEC_VIS) != 0u;
    int32_t eff_min = vis ? hmin : 0, eff_pref = vis ? new_exp : 0;
    if (eff_pref != ly_pref_w_s(ctx, s) || eff_min != ly_min_w_s(ctx, s)) {
        ly_set_hot_env(ctx, h, s, eff_min, eff_pref, ly_min_h_s(ctx, s), ly_pref_h_s(ctx, s));
        ly_mark_node_env_dirty(ctx, h, s);
    } else {
        if (ctx->has_cold_solved && is_txt && ctx->slot_out[s].visible) {
            ly_write_slot_out(ctx, s, ctx->slot_out[s].phys, ctx->slot_out[s].clip,
                              ctx->slot_out[s].baseline_py, false);
        }
        if (vis && (hn->flags & LY_FL_HAS_HFW) != 0u) {
            ly_mark_node_env_dirty(ctx, h, s);
        }
    }
    return true;
}

bool gb_layout_invalidate_measure(struct gb_layout_ctx *ctx, gb_layout_node_id id)
{
    uint32_t h, s;
    if (!ly_resolve_mut(ctx, id, &h, &s)) {
        return false;
    }
    ly_bump_hfw_epoch(ctx);
    ly_mark_paint_hs(ctx, h, s);
    struct ly_hot_node *hn = &ctx->hot[s];
    enum gb_layout_node_kind kind = ly_hot_kind(hn);
    struct ly_css_len_ext *le_inv = ly_css_len_get_h(ctx, h);
    if (__builtin_expect(le_inv != nullptr && le_inv->measure_f64_fn != nullptr &&
                             !ly_is_container_kind(kind),
                         0)) {
        struct gb_layout_measure_f64_out mf = {0};
        ly_measure_leaf_f64(ctx, h, s, HUGE_VAL, HUGE_VAL, &mf);
        double pad_x = le_inv->border[1] + le_inv->border[3] +
                       ((le_inv->unit[GB_LAYOUT_SLOT_PAD_L] == GB_LAYOUT_LEN_PX)
                            ? le_inv->val[GB_LAYOUT_SLOT_PAD_L]
                            : 0.0) +
                       ((le_inv->unit[GB_LAYOUT_SLOT_PAD_R] == GB_LAYOUT_LEN_PX)
                            ? le_inv->val[GB_LAYOUT_SLOT_PAD_R]
                            : 0.0);
        double pad_y = le_inv->border[0] + le_inv->border[2] +
                       ((le_inv->unit[GB_LAYOUT_SLOT_PAD_T] == GB_LAYOUT_LEN_PX)
                            ? le_inv->val[GB_LAYOUT_SLOT_PAD_T]
                            : 0.0) +
                       ((le_inv->unit[GB_LAYOUT_SLOT_PAD_B] == GB_LAYOUT_LEN_PX)
                            ? le_inv->val[GB_LAYOUT_SLOT_PAD_B]
                            : 0.0);
        double old_mw = le_inv->intr_min_w, old_pw = le_inv->intr_pref_w,
               old_xw = le_inv->intr_max_w;
        double old_mh = le_inv->intr_min_h, old_ph = le_inv->intr_pref_h,
               old_xh = le_inv->intr_max_h;
        double old_bx = le_inv->intr_base_x, old_by = le_inv->intr_base_y;
        bool old_hb = le_inv->has_intr_base;
        double old_fw = le_inv->has_fw_f64 ? le_inv->fw_stable_w_f64 : (old_pw + pad_x);

        le_inv->intr_min_w = mf.min_w;
        le_inv->intr_pref_w = mf.pref_w;
        le_inv->intr_max_w = mf.max_w;
        le_inv->intr_min_h = mf.min_h;
        le_inv->intr_pref_h = mf.pref_h;
        le_inv->intr_max_h = mf.max_h;
        le_inv->intr_base_x = mf.baseline_x;
        le_inv->intr_base_y = mf.baseline_y;
        le_inv->has_intr_base = mf.has_baseline;

        enum gb_layout_firewall fw = (enum gb_layout_firewall)(hn->meta & LY_META_FW_MASK);
        double raw_w = mf.pref_w + pad_x;
        bool fw_absorbed = false;
        if (fw == GB_LAYOUT_FW_FIXED && le_inv->has_fw_f64) {
            fw_absorbed = true;
        } else if (fw == GB_LAYOUT_FW_TABULAR && le_inv->has_fw_f64) {
            if (raw_w <= le_inv->fw_stable_w_f64) {
                fw_absorbed = true;
            } else {
                le_inv->fw_stable_w_f64 = raw_w;
            }
        } else if (fw == GB_LAYOUT_FW_HYSTERESIS && le_inv->has_fw_f64) {
            int32_t h_sp =
                (ctx->cold[h].hyst_u8 == LY_PAD_WIDE && ctx->cold[h].wide_idx != LY_NO_U32)
                    ? ctx->wide_pool[ctx->cold[h].wide_idx].hyst_sp
                    : ((int32_t)ctx->cold[h].hyst_u8 * GB_LAYOUT_SP_PER_LPX);
            double h_lpx = (double)h_sp / 120.0;
            if (raw_w > le_inv->fw_stable_w_f64 || raw_w + h_lpx < le_inv->fw_stable_w_f64) {
                le_inv->fw_stable_w_f64 = raw_w;
            } else {
                fw_absorbed = true;
            }
        } else {
            le_inv->fw_stable_w_f64 = raw_w;
            le_inv->has_fw_f64 = true;
        }

        int32_t smin_w = ly_spec_min_w_h(ctx, h), smax_w = ly_spec_max_w_h(ctx, h);
        int32_t smin_h = ly_spec_min_h_h(ctx, h), smax_h = ly_spec_max_h_h(ctx, h);
        int32_t nmw =
            ly_clamp_i32(ly_max_i32(smin_w, ly_f64_to_sp120(mf.min_w + pad_x)), 0, smax_w);
        int32_t npw = ly_clamp_i32(ly_f64_to_sp120(le_inv->fw_stable_w_f64), nmw, smax_w);
        int32_t nmh =
            ly_clamp_i32(ly_max_i32(smin_h, ly_f64_to_sp120(mf.min_h + pad_y)), 0, smax_h);
        int32_t nph = ly_clamp_i32(ly_f64_to_sp120(mf.pref_h + pad_y), nmh, smax_h);
        bool vis = (hn->flags & LY_FL_SPEC_VIS) != 0u;
        ly_set_hot_env(ctx, h, s, vis ? nmw : 0, vis ? npw : 0, vis ? nmh : 0, vis ? nph : 0);
        if (mf.has_baseline) {
            double pad_t =
                le_inv->border[0] + ((le_inv->unit[GB_LAYOUT_SLOT_PAD_T] == GB_LAYOUT_LEN_PX)
                                         ? le_inv->val[GB_LAYOUT_SLOT_PAD_T]
                                         : 0.0);
            ly_set_ascent_sp(ctx, h, s, ly_f64_to_sp120(mf.baseline_y + pad_t));
        }

        bool h_chg =
            (mf.min_h != old_mh || mf.pref_h != old_ph || mf.max_h != old_xh ||
             mf.baseline_x != old_bx || mf.baseline_y != old_by || mf.has_baseline != old_hb);
        bool w_chg = !fw_absorbed && (mf.min_w != old_mw || mf.pref_w != old_pw ||
                                      mf.max_w != old_xw || le_inv->fw_stable_w_f64 != old_fw);
        if (w_chg || h_chg || (vis && (hn->flags & LY_FL_HAS_HFW) != 0u)) {
            ly_mark_node_env_dirty(ctx, h, s);
        }
        return true;
    }
    if (!ly_is_container_kind(kind) &&
        (kind == GB_LAYOUT_KIND_LEAF_TEXT || (ctx->cold[h].u.text.meas_flags & 0x8000u) != 0u)) {
        int32_t old_mw = ly_min_w_s(ctx, s), old_pw = ly_pref_w_s(ctx, s);
        int32_t old_mh = ly_min_h_s(ctx, s), old_ph = ly_pref_h_s(ctx, s);
        int32_t old_asc = ly_ascent_sp_s(ctx, s);
        int32_t smin_w = ly_spec_min_w_h(ctx, h), smax_w = ly_spec_max_w_h(ctx, h);
        int32_t smin_h = ly_spec_min_h_h(ctx, h), spref_h = ly_spec_pref_h_h(ctx, h),
                smax_h = ly_spec_max_h_h(ctx, h);
        int32_t fb_w = ly_spec_pref_w_h(ctx, h);
        struct gb_layout_measure_out mout = {0};
        ly_measure_leaf_h(ctx, h, s, 0, 0, fb_w, spref_h, &mout);
        enum gb_layout_firewall fw = (enum gb_layout_firewall)(hn->meta & LY_META_FW_MASK);
        int32_t nmw = (fw == GB_LAYOUT_FW_FIXED)
                          ? ly_clamp_i32(smin_w, 0, smax_w)
                          : ly_clamp_i32(ly_max_i32(smin_w, mout.min_w_sp), 0, smax_w);
        int32_t raw_pw = ((hn->meta & LY_META_EXPLICIT_W) != 0u) ? fb_w : mout.pref_w_sp;
        int32_t npw = ly_apply_firewall(ctx, h, s, raw_pw, nmw, smax_w, false);
        if (fw != GB_LAYOUT_FW_NONE && fw != GB_LAYOUT_FW_ISOLATED && npw == old_pw &&
            old_mw <= npw && nmw <= old_mw) {
            nmw = old_mw;
        }
        int32_t nmh = ly_clamp_i32(ly_max_i32(smin_h, mout.min_h_sp), 0, smax_h);
        int32_t nph = ly_clamp_i32(ly_max_i32(spref_h, mout.pref_h_sp), nmh, smax_h);
        bool asc_changed = false;
        if (mout.baseline_sp > 0 && mout.baseline_sp != old_asc) {
            ly_set_ascent_sp(ctx, h, s, mout.baseline_sp);
            asc_changed = true;
        }
        bool vis = (hn->flags & LY_FL_SPEC_VIS) != 0u;
        int32_t emw = vis ? nmw : 0, epw = vis ? npw : 0;
        int32_t emh = vis ? nmh : 0, eph = vis ? nph : 0;
        bool env_changed = (emw != old_mw) || (epw != old_pw) || (emh != old_mh) || (eph != old_ph);
        if (env_changed) {
            ly_set_hot_env(ctx, h, s, emw, epw, emh, eph);
        }
        if (env_changed || asc_changed || (vis && (hn->flags & LY_FL_HAS_HFW) != 0u)) {
            ly_mark_node_env_dirty(ctx, h, s);
        }
        return true;
    }
    ly_mark_node_env_dirty(ctx, h, s);
    return true;
}

bool gb_layout_set_visible(struct gb_layout_ctx *ctx, gb_layout_node_id id, bool visible)
{
    uint32_t h, s;
    if (!ly_resolve_mut(ctx, id, &h, &s)) {
        return false;
    }
    bool cur = (ctx->hot[s].flags & LY_FL_SPEC_VIS) != 0u;
    if (cur == visible) {
        return true;
    }
    if (visible) {
        ctx->hot[s].flags |= LY_FL_SPEC_VIS;
    } else {
        ctx->hot[s].flags &= (uint8_t)~LY_FL_SPEC_VIS;
    }
    ly_mark_paint_hs(ctx, h, s);

    if (ly_is_container_kind(ly_hot_kind(&ctx->hot[s]))) {
        if (ctx->schedule_baked && ctx->has_op_aux) {
            uint32_t r = ly_slot_rank(ctx, s);
            if (r != LY_NO_U32) {
                ctx->op_aux[r].eflags &= (uint8_t)~LY_EFL_FIXED_ENV;
            }
        }
        ly_mark_node_env_dirty(ctx, h, s);
    } else {
        int32_t smin = ly_spec_min_w_h(ctx, h), spref = ly_spec_pref_w_h(ctx, h),
                smax = ly_spec_max_w_h(ctx, h);
        enum gb_layout_firewall fw = (enum gb_layout_firewall)(ctx->hot[s].meta & LY_META_FW_MASK);
        int32_t hmin = (fw == GB_LAYOUT_FW_TABULAR || fw == GB_LAYOUT_FW_FIXED)
                           ? smin
                           : ly_min_i32(smin, spref);
        int32_t spw =
            ly_clamp_i32(ly_fw_stable_h(ctx, h), hmin, ly_max_i32(smax, ly_fw_stable_h(ctx, h)));
        int32_t hmax = ly_max_i32(ly_max_i32(smax, spref), spw);
        ly_set_hot_max_w(ctx, h, s, hmax);

        int32_t smh = ly_spec_min_h_h(ctx, h), sph = ly_spec_pref_h_h(ctx, h),
                sxh = ly_spec_max_h_h(ctx, h);
        if (ly_hot_kind(&ctx->hot[s]) == GB_LAYOUT_KIND_LEAF_TEXT ||
            (ctx->cold[h].u.text.meas_flags & 0x8000u) != 0u) {
            struct gb_layout_measure_out mout = {0};
            ly_measure_leaf_h(ctx, h, s, 0, 0, spref, sph, &mout);
            sph = ly_clamp_i32(ly_max_i32(sph, mout.pref_h_sp), smh, sxh);
        } else if ((ctx->hot[s].flags & LY_FL_HAS_VAR) != 0u && ctx->cold[h].var_idx != LY_NO_U32) {
            sph = ly_clamp_i32(ly_max_i32(sph, ctx->var_pool[ctx->cold[h].var_idx].cross_sp[0]),
                               smh, sxh);
        }
        ly_set_hot_env(ctx, h, s, visible ? hmin : 0, visible ? spw : 0, visible ? smh : 0,
                       visible ? sph : 0);
        ly_mark_node_env_dirty(ctx, h, s);
    }
    return true;
}

bool gb_layout_reset_firewall_state(struct gb_layout_ctx *ctx, gb_layout_node_id id)
{
    uint32_t h, s;
    if (!ly_resolve_mut(ctx, id, &h, &s)) {
        return false;
    }
    int32_t smin = ly_spec_min_w_h(ctx, h), spref = ly_spec_pref_w_h(ctx, h),
            smax = ly_spec_max_w_h(ctx, h);
    bool is_cont = ly_is_container_kind(ly_hot_kind(&ctx->hot[s]));
    int32_t hmin = is_cont ? ly_min_w_s(ctx, s) : ly_min_i32(smin, spref);
    int32_t hmax = is_cont ? ly_max_w_s(ctx, s) : ly_max_i32(smax, spref);
    int32_t clamped = ly_clamp_i32(spref, hmin, hmax);

    ly_set_fw_stable(ctx, h, s, clamped);
    struct ly_css_len_ext *le_fw = ly_css_len_get_h(ctx, h);
    if (__builtin_expect(le_fw != nullptr, 0)) {
        le_fw->has_fw_f64 = false;
    }
    if (is_cont && ctx->schedule_baked && ctx->has_op_aux) {
        uint32_t r = ly_slot_rank(ctx, s);
        if (r != LY_NO_U32) {
            if (ctx->cold[h].fw_stable_w <= LY_LPX16_MAX) {
                ctx->op_aux[r].fw_stable_lpx = ctx->cold[h].fw_stable_w;
            } else {
                ctx->op_aux[r].eflags &= (uint8_t)~LY_EFL_FAST_OK;
            }
        }
    }
    uint32_t vi = ctx->cold[h].var_idx;
    if (vi != LY_NO_U32) {
        ly_set_prev_variant(ctx, &ctx->var_pool[vi], 0u);
    }

    if (!is_cont) {
        bool vis = (ctx->hot[s].flags & LY_FL_SPEC_VIS) != 0u;
        ly_set_hot_max_w(ctx, h, s, hmax);
        ly_set_hot_env(ctx, h, s, vis ? hmin : 0, vis ? clamped : 0, ly_min_h_s(ctx, s),
                       ly_pref_h_s(ctx, s));
    }
    ly_mark_node_env_dirty(ctx, h, s);
    return true;
}

bool gb_layout_set_user_data(struct gb_layout_ctx *ctx, gb_layout_node_id id, uint64_t user_data)
{
    uint32_t h, s;
    if (!ly_resolve_mut(ctx, id, &h, &s)) {
        return false;
    }
    if (user_data == 0u && ctx->h_user_data == nullptr) {
        return true;
    }
    if (!ly_ensure_user_data(ctx)) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_CAPACITY_EXCEEDED, id, false);
        return false;
    }
    ctx->h_user_data[h] = user_data;
    return true;
}

bool gb_layout_get_user_data(const struct gb_layout_ctx *ctx, gb_layout_node_id id,
                             uint64_t *out_user_data)
{
    uint32_t h;
    if (out_user_data == nullptr || !ly_check_handle(ctx, id, &h, nullptr)) {
        return false;
    }
    *out_user_data = (ctx->h_user_data != nullptr) ? ctx->h_user_data[h] : 0u;
    return true;
}

/* ========================================================================== *
 * Active-Mask (`ctz`) O(1) Subpixel Follower Layer                           *
 * ========================================================================== */

static struct gb_layout_phys_box ly_snap_follower_box(const struct gb_layout_ctx *ctx,
                                                      struct gb_layout_log_box lb, int32_t sc,
                                                      bool is_f64, double sf64,
                                                      struct gb_layout_phys_box surf)
{
    int32_t x0 = is_f64 ? gb_layout_ref_snap_f64(lb.u0, sf64) : ly_snap_sp120(lb.u0, sc);
    int32_t y0 = is_f64 ? gb_layout_ref_snap_f64(lb.v0, sf64) : ly_snap_sp120(lb.v0, sc);
    int32_t x1 =
        ly_max_i32(x0, is_f64 ? gb_layout_ref_snap_f64(lb.u1, sf64) : ly_snap_sp120(lb.u1, sc));
    int32_t y1 =
        ly_max_i32(y0, is_f64 ? gb_layout_ref_snap_f64(lb.v1, sf64) : ly_snap_sp120(lb.v1, sc));
    (void)ctx;
    int32_t cx0 = ly_max_i32(surf.x0, x0), cy0 = ly_max_i32(surf.y0, y0);
    return (struct gb_layout_phys_box){cx0, cy0, ly_max_i32(cx0, ly_min_i32(surf.x1, x1)),
                                       ly_max_i32(cy0, ly_min_i32(surf.y1, y1))};
}

bool gb_layout_reserve_followers(struct gb_layout_ctx *ctx, uint32_t slots)
{
    if (!ctx || slots > INT32_MAX)
        return false;
    if (slots <= ctx->follower_cap)
        return true;
    if (!ctx->owns_arena)
        return false;
    uint32_t cap = ctx->follower_cap > INT32_MAX / 2 ? INT32_MAX : 2 * ctx->follower_cap;
    if (cap < slots)
        cap = slots;
    struct ly_raw_alloc storage = {};
    size_t bytes = ly_align64((size_t)cap * LY_FOLLOWER_STRIDE);
    struct ly_follower *rows = ly_alloc64_ctx(ctx, bytes, &storage);
    if (!rows && cap != slots) {
        cap = slots;
        bytes = ly_align64((size_t)cap * LY_FOLLOWER_STRIDE);
        rows = ly_alloc64_ctx(ctx, bytes, &storage);
    }
    if (!rows)
        return false;
    uint32_t *ranks = (uint32_t *)(rows + cap), *ids = ranks + cap;
    if (ctx->follower_count) {
        memcpy(rows, ctx->followers, (size_t)ctx->follower_count * sizeof(*rows));
        memcpy(ids, ctx->follower_ids, (size_t)ctx->follower_count * sizeof(*ids));
    }
    if (ctx->follower_used)
        memcpy(ranks, ctx->follower_ranks, (size_t)ctx->follower_used * sizeof(*ranks));
    ly_free64_raw(ctx, &ctx->follower_raw);
    ctx->ext_alloc_bytes = ctx->ext_alloc_bytes - ctx->follower_bytes + bytes;
    ctx->follower_raw = storage;
    ctx->follower_bytes = bytes;
    ctx->follower_cap = cap;
    ctx->followers = rows;
    ctx->follower_ids = ids;
    ctx->follower_ranks = ranks;
    return true;
}
/* A released handle stores a tagged link. Active ranks index the tightly
 * packed simulation rows; removing one moves at most the last active row. */
static bool live_follower(const struct gb_layout_ctx *ctx, int32_t id)
{
    return ctx && id >= 0 && (uint32_t)id < ctx->follower_used &&
           ctx->follower_ranks[id] < ctx->follower_count;
}
int32_t gb_layout_attach_follower_at(struct gb_layout_ctx *ctx, gb_layout_node_id target_id,
                                     uint32_t tau_usec, const struct gb_layout_log_box *origin)
{
    uint32_t th, ts;
    if (!ly_resolve_mut(ctx, target_id, &th, &ts)) {
        return -1;
    }
    if (!gb_layout_reserve_followers(ctx, ctx->follower_count + 1)) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_CAPACITY_EXCEEDED, target_id, false);
        return -1;
    }
    uint32_t f = ctx->follower_free;
    if (f == INT32_MAX)
        f = ctx->follower_used++;
    else
        ctx->follower_free = ctx->follower_ranks[f] & INT32_MAX;
    int32_t sc = (ctx->prev_scale_120 > 0) ? ctx->prev_scale_120 : GB_LAYOUT_SCALE_1X;
    bool is_f64 = ctx->prev_scale_is_f64;
    double sf64 = ctx->prev_scale_f64;
    struct gb_layout_phys_box surf = {
        0, 0, ly_max_i32(0, ly_snap_active(ctx, ly_max_i32(0, ctx->prev_root_w_sp), sc)),
        ly_max_i32(0, ly_snap_active(ctx, ly_max_i32(0, ctx->prev_root_h_sp), sc))};
    bool init = ctx->has_cold_solved && ((ctx->cur_state[ts] & LY_ST_VIS) != 0u);
    struct gb_layout_log_box lb = origin ? *origin
                                  : init ? ctx->log_box[ts]
                                         : (struct gb_layout_log_box){0};
    init |= origin != nullptr;
    uint32_t rank = ctx->follower_count++;
    ctx->follower_ranks[f] = rank;
    ctx->follower_ids[rank] = f;
    ctx->followers[rank] = (struct ly_follower){
        .target_id = target_id,
        .cur_log = lb,
        .cur_phys = init ? ly_snap_follower_box(ctx, lb, sc, is_f64, sf64, surf)
                         : (struct gb_layout_phys_box){0},
        .tau_usec = tau_usec,
        .initialized = init,
    };
    return (int32_t)f;
}

int32_t gb_layout_attach_follower(struct gb_layout_ctx *ctx, gb_layout_node_id target, uint32_t tau)
{
    return gb_layout_attach_follower_at(ctx, target, tau, nullptr);
}
bool gb_layout_set_follower_tau(struct gb_layout_ctx *ctx, int32_t fid, uint32_t tau)
{
    if (!live_follower(ctx, fid))
        return false;
    ctx->followers[ctx->follower_ranks[fid]].tau_usec = tau;
    return true;
}
bool gb_layout_retach_follower(struct gb_layout_ctx *ctx, int32_t fid,
                               gb_layout_node_id new_target_id)
{
    if (!live_follower(ctx, fid)) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_INVALID_HANDLE, new_target_id, false);
        return false;
    }
    if (!ly_resolve_mut(ctx, new_target_id, nullptr, nullptr)) {
        return false;
    }
    ctx->followers[ctx->follower_ranks[fid]].target_id = new_target_id;
    return true;
}

bool gb_layout_detach_follower(struct gb_layout_ctx *ctx, int32_t fid)
{
    if (!live_follower(ctx, fid)) {
        ly_record_diag(ctx, GB_LAYOUT_DIAG_INVALID_HANDLE, GB_LAYOUT_NO_NODE, false);
        return false;
    }
    struct ly_follower *fl = &ctx->followers[ctx->follower_ranks[fid]];
    if (fl->initialized && fl->cur_phys.x1 > fl->cur_phys.x0 && fl->cur_phys.y1 > fl->cur_phys.y0) {
        ly_push_rem_damage(ctx, fl->cur_phys);
        if (ctx->last_op_was_follower) {
            ly_append_damage(ctx, fl->cur_phys.x0, fl->cur_phys.y0, fl->cur_phys.x1,
                             fl->cur_phys.y1);
        }
    }
    uint32_t last = --ctx->follower_count, rank = ctx->follower_ranks[fid];
    if (rank != last) {
        uint32_t moved = ctx->follower_ids[last];
        ctx->followers[rank] = ctx->followers[last];
        ctx->follower_ids[rank] = moved;
        ctx->follower_ranks[moved] = rank;
    }
    ctx->follower_ranks[fid] = UINT32_C(0x80000000) | ctx->follower_free;
    ctx->follower_free = (uint32_t)fid;
    return true;
}

static inline int32_t ly_step_edge(int32_t cur, int32_t tgt, uint32_t dt, uint32_t tau)
{
    if (cur == tgt || dt == 0u) {
        return cur;
    }
    if (tau == 0u) {
        return tgt;
    }
    int64_t diff = (int64_t)tgt - (int64_t)cur;
    int64_t step = (diff * (int64_t)dt) / ((int64_t)tau + (int64_t)dt);
    if (step == 0) {
        step = (diff > 0) ? 1 : -1;
    }
    return (int32_t)((int64_t)cur + step);
}

static bool ly_step_followers_impl(struct gb_layout_ctx *ctx, uint32_t dt_usec, int32_t scale_120,
                                   bool is_f64, double scale_f64)
{
    if (ctx == nullptr) {
        return false;
    }
    if (ctx->last_op_was_follower) {
        ctx->damage_count = 0u;
    }
    ctx->last_op_was_follower = true;

    if (ctx->follower_count == 0u) {
        ctx->last_stats = (struct gb_layout_frame_stats){
            .subtrees_skipped = ctx->num_containers,
            .damage_rects_emitted = ctx->damage_count,
            .firewall_contained = true,
        };
        return true;
    }

    int32_t sc = (scale_120 > 0)
                     ? scale_120
                     : ((ctx->prev_scale_120 > 0) ? ctx->prev_scale_120 : GB_LAYOUT_SCALE_1X);
    double sf64 = (isfinite(scale_f64) && scale_f64 > 0.0) ? scale_f64 : 1.0;
    int32_t rw = ly_max_i32(0, ctx->prev_root_w_sp);
    int32_t rh = ly_max_i32(0, ctx->prev_root_h_sp);
    struct gb_layout_phys_box surf = {
        0, 0, ly_max_i32(0, is_f64 ? gb_layout_ref_snap_f64(rw, sf64) : ly_snap_sp120(rw, sc)),
        ly_max_i32(0, is_f64 ? gb_layout_ref_snap_f64(rh, sf64) : ly_snap_sp120(rh, sc))};
    uint32_t snapped_f = 0u;

    for (uint32_t rank = 0; rank < ctx->follower_count; ++rank) {
        struct ly_follower *fl = ctx->followers + rank;
        uint32_t ts;
        if (!ly_check_handle(ctx, fl->target_id, nullptr, &ts) ||
            (ctx->cur_state[ts] & LY_ST_VIS) == 0u) {
            if (fl->initialized && fl->cur_phys.x1 > fl->cur_phys.x0 &&
                fl->cur_phys.y1 > fl->cur_phys.y0) {
                ly_append_damage(ctx, fl->cur_phys.x0, fl->cur_phys.y0, fl->cur_phys.x1,
                                 fl->cur_phys.y1);
            }
            fl->cur_phys = (struct gb_layout_phys_box){0};
            fl->initialized = false;
            continue;
        }
        struct gb_layout_log_box tgt = ctx->log_box[ts];
        if (!fl->initialized || fl->tau_usec == 0u) {
            fl->cur_log = tgt;
            fl->initialized = true;
        } else {
            fl->cur_log.u0 = ly_step_edge(fl->cur_log.u0, tgt.u0, dt_usec, fl->tau_usec);
            fl->cur_log.v0 = ly_step_edge(fl->cur_log.v0, tgt.v0, dt_usec, fl->tau_usec);
            fl->cur_log.u1 = ly_step_edge(fl->cur_log.u1, tgt.u1, dt_usec, fl->tau_usec);
            fl->cur_log.v1 = ly_step_edge(fl->cur_log.v1, tgt.v1, dt_usec, fl->tau_usec);
        }
        struct gb_layout_phys_box old_p = fl->cur_phys;
        struct gb_layout_phys_box new_p =
            ly_snap_follower_box(ctx, fl->cur_log, sc, is_f64, sf64, surf);
        fl->cur_phys = new_p;
        snapped_f++;
        if (old_p.x0 != new_p.x0 || old_p.y0 != new_p.y0 || old_p.x1 != new_p.x1 ||
            old_p.y1 != new_p.y1) {
            bool on = (old_p.x1 > old_p.x0 && old_p.y1 > old_p.y0);
            bool nn = (new_p.x1 > new_p.x0 && new_p.y1 > new_p.y0);
            if (on && nn) {
                ly_append_damage(ctx, ly_min_i32(old_p.x0, new_p.x0),
                                 ly_min_i32(old_p.y0, new_p.y0), ly_max_i32(old_p.x1, new_p.x1),
                                 ly_max_i32(old_p.y1, new_p.y1));
            } else if (on) {
                ly_append_damage(ctx, old_p.x0, old_p.y0, old_p.x1, old_p.y1);
            } else if (nn) {
                ly_append_damage(ctx, new_p.x0, new_p.y0, new_p.x1, new_p.y1);
            }
        }
    }

    ctx->last_stats = (struct gb_layout_frame_stats){
        .subtrees_skipped = ctx->num_containers,
        .nodes_snapped = snapped_f,
        .damage_rects_emitted = ctx->damage_count,
        .firewall_contained = true,
    };
    return true;
}

bool gb_layout_step_followers(struct gb_layout_ctx *ctx, uint32_t dt_usec, int32_t scale_120)
{
    return ly_step_followers_impl(ctx, dt_usec, scale_120, false, 1.0);
}

bool gb_layout_step_followers_f64(struct gb_layout_ctx *ctx, uint32_t dt_usec, double scale_f64)
{
    return ly_step_followers_impl(ctx, dt_usec, GB_LAYOUT_SCALE_1X, true, scale_f64);
}

bool gb_layout_step_followers_scale(struct gb_layout_ctx *ctx, uint32_t dt_usec,
                                    gb_raster_scale scale)
{
    if (!gb_scale_valid(scale)) {
        return gb_layout_step_followers(ctx, dt_usec, GB_LAYOUT_SCALE_1X);
    }
    if ((scale & gb_scale_tag) == 0u && scale <= (uint64_t)INT32_MAX) {
        return gb_layout_step_followers(ctx, dt_usec, (int32_t)scale);
    }
    return gb_layout_step_followers_f64(ctx, dt_usec, gb_scale_factor(scale));
}

bool gb_layout_get_follower_phys(const struct gb_layout_ctx *ctx, int32_t fid,
                                 struct gb_layout_phys_box *out_phys)
{
    if (!out_phys || !live_follower(ctx, fid)) {
        return false;
    }
    *out_phys = ctx->followers[ctx->follower_ranks[fid]].cur_phys;
    return true;
}

bool gb_layout_get_follower_log_box(const struct gb_layout_ctx *ctx, int32_t fid,
                                    struct gb_layout_log_box *out_log)
{
    if (!out_log || !live_follower(ctx, fid) ||
        !ctx->followers[ctx->follower_ranks[fid]].initialized) {
        return false;
    }
    *out_log = ctx->followers[ctx->follower_ranks[fid]].cur_log;
    return true;
}

bool gb_layout_followers_animating(const struct gb_layout_ctx *ctx)
{
    if (ctx == nullptr) {
        return false;
    }
    for (uint32_t rank = 0; rank < ctx->follower_count; ++rank) {
        const struct ly_follower *fl = ctx->followers + rank;
        uint32_t ts;
        if (!ly_check_handle(ctx, fl->target_id, nullptr, &ts) ||
            (ctx->cur_state[ts] & LY_ST_VIS) == 0u) {
            if (fl->initialized && fl->cur_phys.x1 > fl->cur_phys.x0 &&
                fl->cur_phys.y1 > fl->cur_phys.y0) {
                return true;
            }
            continue;
        }
        if (!fl->initialized) {
            return true;
        }
        struct gb_layout_log_box tgt = ctx->log_box[ts];
        if (fl->cur_log.u0 != tgt.u0 || fl->cur_log.v0 != tgt.v0 || fl->cur_log.u1 != tgt.u1 ||
            fl->cur_log.v1 != tgt.v1) {
            return true;
        }
    }
    return false;
}

/* ========================================================================== *
 * Multi-Tier SIMD Consumer Queries, Dual Wayland Regions & Introspection     *
 * ========================================================================== */

uint32_t gb_layout_live_node_count(const struct gb_layout_ctx *ctx)
{
    return (ctx != nullptr) ? ctx->live_count : 0u;
}

bool gb_layout_query_node(const struct gb_layout_ctx *ctx, gb_layout_node_id id,
                          struct gb_layout_node_out *out)
{
    uint32_t s;
    if (!ly_check_handle(ctx, id, nullptr, &s) || out == nullptr) {
        return false;
    }
    *out = ctx->slot_out[s];
    return true;
}

#if defined(__x86_64__)
__attribute__((noinline, target("avx512f"))) static bool
ly_query_batch_identity_avx512(const struct gb_layout_ctx *ctx, const gb_layout_node_id *ids,
                               struct gb_layout_node_out *outs, size_t count)
{
    const uint64_t gep = (uint64_t)ctx->cur_gen_epoch << 32u;
    __m512i v_exp = _mm512_setr_epi64(
        (long long)(gep + 0u), (long long)(gep + 1u), (long long)(gep + 2u), (long long)(gep + 3u),
        (long long)(gep + 4u), (long long)(gep + 5u), (long long)(gep + 6u), (long long)(gep + 7u));
    const __m512i v_step = _mm512_set1_epi64(8);
    size_t k = 0u;
    for (; k + 8u <= count; k += 8u) {
        if (_mm512_cmpneq_epi64_mask(_mm512_loadu_si512((const void *)&ids[k]), v_exp) != 0u) {
            return false;
        }
        v_exp = _mm512_add_epi64(v_exp, v_step);
    }
    for (; k < count; ++k) {
        if (ids[k] != (gep | (uint64_t)k)) {
            return false;
        }
    }
    memcpy(outs, ctx->slot_out, count * sizeof(struct gb_layout_node_out));
    return true;
}

__attribute__((noinline, target("avx2"))) static bool
ly_query_batch_identity_avx2(const struct gb_layout_ctx *ctx, const gb_layout_node_id *ids,
                             struct gb_layout_node_out *outs, size_t count)
{
    const uint64_t gep = (uint64_t)ctx->cur_gen_epoch << 32u;
    __m256i v_exp = _mm256_setr_epi64x((long long)(gep + 0u), (long long)(gep + 1u),
                                       (long long)(gep + 2u), (long long)(gep + 3u));
    const __m256i v_step = _mm256_set1_epi64x(4);
    size_t k = 0u;
    for (; k + 4u <= count; k += 4u) {
        __m256i v_in = _mm256_loadu_si256((const __m256i *)(const void *)&ids[k]);
        if (_mm256_movemask_epi8(_mm256_cmpeq_epi64(v_in, v_exp)) != -1) {
            return false;
        }
        v_exp = _mm256_add_epi64(v_exp, v_step);
    }
    for (; k < count; ++k) {
        if (ids[k] != (gep | (uint64_t)k)) {
            return false;
        }
    }
    memcpy(outs, ctx->slot_out, count * sizeof(struct gb_layout_node_out));
    return true;
}
#endif

void gb_layout_query_nodes_batch(const struct gb_layout_ctx *ctx, const gb_layout_node_id *ids,
                                 struct gb_layout_node_out *outs, size_t count)
{
    if (ctx == nullptr || ids == nullptr || outs == nullptr || count == 0u) {
        return;
    }

    if (__builtin_expect(
            ctx->identity_dfs && ctx->has_cold_solved && count <= (size_t)ctx->live_count, 1)) {
#if defined(__x86_64__)
        if (ctx->simd_tier == (uint8_t)GB_LAYOUT_SIMD_AVX512 &&
            ly_query_batch_identity_avx512(ctx, ids, outs, count)) {
            return;
        }
        if (ctx->simd_tier == (uint8_t)GB_LAYOUT_SIMD_AVX2 &&
            ly_query_batch_identity_avx2(ctx, ids, outs, count)) {
            return;
        }
#endif
        const uint64_t gep = (uint64_t)ctx->cur_gen_epoch << 32u;
        bool seq_ok = true;
        for (size_t k = 0u; k < count; ++k) {
            if (ids[k] != (gep | (uint64_t)k)) {
                seq_ok = false;
                break;
            }
        }
        if (seq_ok) {
            memcpy(outs, ctx->slot_out, count * sizeof(struct gb_layout_node_out));
            return;
        }
    }

    const struct gb_layout_node_out *restrict sout = ctx->slot_out;
    if (__builtin_expect(ctx->dense_uniform_gen && !ctx->wide_ids && ctx->has_cold_solved, 1)) {
        const uint16_t *restrict h2s = (const uint16_t *)ctx->h_to_slot;
        const uint64_t hhw = (uint64_t)ctx->h_high_water;
        const uint64_t gep = (uint64_t)ctx->cur_gen_epoch << 32u;
        for (size_t i = 0u; i < count; ++i) {
            uint64_t idx = ids[i] - gep;
            if (__builtin_expect(idx < hhw, 1)) {
                uint16_t s = h2s[idx];
                if (__builtin_expect(s != LY_NO_U16, 1)) {
                    outs[i] = sout[s];
                    continue;
                }
            }
            outs[i] = (struct gb_layout_node_out){0};
        }
        return;
    }

    const uint32_t hhw = ctx->h_high_water;
    const uint16_t *restrict hgen = ctx->h_gen;
    if (!ctx->wide_ids) {
        const uint16_t *restrict h2s = (const uint16_t *)ctx->h_to_slot;
        for (size_t i = 0u; i < count; ++i) {
            gb_layout_node_id id = ids[i];
            uint32_t h = (uint32_t)id, g = (uint32_t)(id >> 32u);
            if (__builtin_expect(h >= hhw || g == 0u || (uint32_t)hgen[h] != g, 0)) {
                outs[i] = (struct gb_layout_node_out){0};
                continue;
            }
            uint16_t s = h2s[h];
            outs[i] = (s != LY_NO_U16) ? sout[s] : (struct gb_layout_node_out){0};
        }
        return;
    }

    const uint32_t *restrict h2s = (const uint32_t *)ctx->h_to_slot;
    for (size_t i = 0u; i < count; ++i) {
        gb_layout_node_id id = ids[i];
        uint32_t h = (uint32_t)id, g = (uint32_t)(id >> 32u);
        if (__builtin_expect(h >= hhw || g == 0u || (uint32_t)hgen[h] != g, 0)) {
            outs[i] = (struct gb_layout_node_out){0};
            continue;
        }
        uint32_t s = h2s[h];
        outs[i] = (s != LY_NO_U32) ? sout[s] : (struct gb_layout_node_out){0};
    }
}

bool gb_layout_query_log_box(const struct gb_layout_ctx *ctx, gb_layout_node_id id,
                             struct gb_layout_log_box *out_box)
{
    uint32_t s;
    if (out_box == nullptr || !ly_check_handle(ctx, id, nullptr, &s) || !ctx->has_cold_solved) {
        return false;
    }
    *out_box = ctx->log_box[s];
    return true;
}

bool gb_layout_query_intrinsic_size(struct gb_layout_ctx *ctx, gb_layout_node_id id,
                                    int32_t avail_w_lpx, struct gb_layout_intrinsic_size *out_size)
{
    uint32_t h, s;
    if (ctx == nullptr || out_size == nullptr || !ly_check_handle(ctx, id, &h, &s)) {
        return false;
    }
    if (!ctx->schedule_baked) {
        if (!ly_bake_schedule(ctx, ctx->has_cold_solved)) {
            return false;
        }
        /* Re-resolve slot after DFS compaction */
        if (!ly_check_handle(ctx, id, &h, &s)) {
            return false;
        }
    }
    if (!ctx->has_cold_solved) {
        ly_bump_hfw_epoch(ctx);
        for (int32_t r = (int32_t)ctx->num_containers - 1; r >= 0; --r) {
            (void)ly_compute_op_envelope(ctx, (uint32_t)r, true);
        }
    } else if (ctx->any_dirty) {
        uint64_t any_env = 0u;
        for (uint32_t w = 0u; w < ctx->rank_words; ++w) {
            any_env |= ctx->dirty_env_rank[w];
        }
        if (any_env != 0u) {
            ly_bump_hfw_epoch(ctx);
            for (int32_t w = (int32_t)ctx->rank_words - 1; w >= 0; --w) {
                uint64_t word = ctx->dirty_env_rank[w];
                while (word != 0u) {
                    uint32_t bit = 63u - (uint32_t)__builtin_clzll(word);
                    word &= ~(UINT64_C(1) << bit);
                    uint32_t r = ((uint32_t)w << 6u) + bit;
                    if (r >= ctx->num_containers) {
                        continue;
                    }
                    bool env_chg = ly_compute_op_envelope(ctx, r, false);
                    ly_bit_set(ctx->dirty_layout_rank, r);
                    uint32_t pr = ly_op_prank(&ctx->ops[r]);
                    if (pr != LY_NO_U32) {
                        bool joint_p = ((ly_op_flags(&ctx->ops[r]) & LY_OPF_DRIVEN_BAND) != 0u) &&
                                       ((ly_op_flags(&ctx->ops[pr]) & LY_OPF_LAST_JOINT) != 0u);
                        if (env_chg || joint_p) {
                            ly_bit_set(ctx->dirty_layout_rank, pr);
                            ly_invalidate_rank_knot(ctx, pr);
                            if (env_chg && !(ctx->has_op_aux &&
                                             (ctx->op_aux[pr].eflags & LY_EFL_FIXED_ENV) != 0u)) {
                                ly_bit_set(ctx->dirty_env_rank, pr);
                                if ((int32_t)(pr >> 6u) == w) {
                                    word |= (UINT64_C(1) << (pr & 63u));
                                }
                            }
                        }
                    }
                }
                ctx->dirty_env_rank[w] = 0u;
            }
        }
    }

    int32_t min_w = ly_min_w_s(ctx, s);
    int32_t pref_w = ly_pref_w_s(ctx, s);
    int32_t min_h = ly_min_h_s(ctx, s);
    int32_t pref_h = ly_pref_h_s(ctx, s);
    int32_t eval_w = (avail_w_lpx > 0) ? ly_lpx_to_sp(avail_w_lpx) : pref_w;
    int32_t hfw_h = pref_h;
    if (__builtin_expect(ly_has_css_ext_engine(ctx), 0)) {
        double ew_d = (avail_w_lpx > 0) ? (double)avail_w_lpx : ((double)pref_w / 120.0);
        double hh = 0.0, hb = 0.0;
        bool hhb = false;
        if (ly_eval_hfw_f64(ctx, s, ew_d, HUGE_VAL, HUGE_VAL, &hh, &hb, &hhb) == 0) {
            hfw_h = ly_f64_to_sp120(hh);
        }
    } else if ((ctx->hot[s].flags & LY_FL_HAS_HFW) != 0u) {
        hfw_h = ly_eval_hfw(ctx, s, eval_w, 0u);
    }
    *out_size = (struct gb_layout_intrinsic_size){
        .min_w_sp = min_w,
        .pref_w_sp = pref_w,
        .min_h_sp = min_h,
        .pref_h_sp = pref_h,
        .hfw_h_sp = hfw_h,
    };
    return true;
}

bool gb_layout_query_f64_box(const struct gb_layout_ctx *ctx, gb_layout_node_id id,
                             struct gb_layout_f64_box *out_box)
{
    uint32_t h, s;
    if (out_box == nullptr || !ly_check_handle(ctx, id, &h, &s) || !ctx->has_cold_solved) {
        return false;
    }
    bool vis = (ctx->cur_state[s] & LY_ST_VIS) != 0u;
    if (!vis) {
        *out_box = (struct gb_layout_f64_box){0};
        return true;
    }
    const struct ly_css_len_ext *le = ly_css_len_get_h(ctx, h);
    if (le != nullptr && le->has_res_box) {
        *out_box = (struct gb_layout_f64_box){
            .x = le->res_x,
            .y = le->res_y,
            .width = le->res_w,
            .height = le->res_h,
            .padding = {le->res_pad[0], le->res_pad[1], le->res_pad[2], le->res_pad[3]},
            .baseline_x = le->res_base_x,
            .baseline_y = le->res_base_y,
            .has_baseline = le->has_res_base,
            .visible = true,
        };
        return true;
    }
    struct gb_layout_log_box lb = ctx->log_box[s];
    struct gb_layout_f64_box fb = {
        .x = (double)lb.u0 / 120.0,
        .y = (double)lb.v0 / 120.0,
        .width = fmax(0.0, (double)((int64_t)lb.u1 - (int64_t)lb.u0) / 120.0),
        .height = fmax(0.0, (double)((int64_t)lb.v1 - (int64_t)lb.v0) / 120.0),
        .visible = true,
    };
    if (ly_is_container_kind(ly_hot_kind(&ctx->hot[s]))) {
        uint32_t r = ly_slot_rank(ctx, s);
        if (r != LY_NO_U32) {
            int32_t pl, pr, pt, pb, gp;
            ly_op_spacings(ctx, &ctx->ops[r], &pl, &pr, &pt, &pb, &gp);
            fb.padding[0] = (double)pt / 120.0;
            fb.padding[1] = (double)pr / 120.0;
            fb.padding[2] = (double)pb / 120.0;
            fb.padding[3] = (double)pl / 120.0;
        }
    }
    int32_t asc = ly_ascent_sp_s(ctx, s);
    if (asc != INT32_MIN) {
        fb.baseline_y = (double)asc / 120.0;
        fb.has_baseline = true;
    }
    *out_box = fb;
    return true;
}

bool gb_layout_query_scroll_f64(const struct gb_layout_ctx *ctx, gb_layout_node_id id,
                                double out_scroll_max[2])
{
    uint32_t h;
    if (out_scroll_max == nullptr || !ly_check_handle(ctx, id, &h, nullptr)) {
        return false;
    }
    const struct ly_css_len_ext *le = ly_css_len_get_h(ctx, h);
    if (le != nullptr) {
        out_scroll_max[0] = le->scroll_max_f64[0];
        out_scroll_max[1] = le->scroll_max_f64[1];
        return true;
    }
    const struct ly_css_ext *ce = ly_css_get_h(ctx, h);
    if (ce != nullptr) {
        out_scroll_max[0] = (double)ce->scroll_max_x_sp / 120.0;
        out_scroll_max[1] = (double)ce->scroll_max_y_sp / 120.0;
        return true;
    }
    out_scroll_max[0] = 0.0;
    out_scroll_max[1] = 0.0;
    return true;
}

int gb_layout_last_solve_error(const struct gb_layout_ctx *ctx, gb_layout_node_id *out_node)
{
    if (ctx == nullptr || ctx->ext_state == nullptr) {
        if (out_node != nullptr) {
            *out_node = GB_LAYOUT_NO_NODE;
        }
        return 0;
    }
    if (out_node != nullptr) {
        *out_node = ctx->ext_state->last_error_node;
    }
    return ctx->ext_state->last_solve_error;
}

bool gb_layout_query_scroll(const struct gb_layout_ctx *ctx, gb_layout_node_id id,
                            struct gb_layout_scroll_state *out_scroll)
{
    uint32_t h;
    if (out_scroll == nullptr || !ly_check_handle(ctx, id, &h, nullptr)) {
        return false;
    }
    const struct ly_css_ext *ce = ly_css_get_h(ctx, h);
    if (ce == nullptr) {
        *out_scroll = (struct gb_layout_scroll_state){0};
        return true;
    }
    *out_scroll = (struct gb_layout_scroll_state){
        .scroll_x_sp = ce->scroll_x_sp,
        .scroll_y_sp = ce->scroll_y_sp,
        .scroll_max_x_sp = ce->scroll_max_x_sp,
        .scroll_max_y_sp = ce->scroll_max_y_sp,
    };
    return true;
}

bool gb_layout_is_identity_dfs(const struct gb_layout_ctx *ctx)
{
    return (ctx != nullptr) && ctx->identity_dfs && ctx->has_cold_solved;
}

const struct gb_layout_node_out *gb_layout_slot_outs(const struct gb_layout_ctx *ctx)
{
    return (ctx != nullptr && ctx->has_cold_solved) ? ctx->slot_out : nullptr;
}

size_t gb_layout_read_damage_rects(const struct gb_layout_ctx *ctx,
                                   struct gb_layout_damage_rect *out_rects, size_t max_rects)
{
    if (ctx == nullptr) {
        return 0u;
    }
    size_t n = (size_t)ctx->damage_count;
    if (out_rects != nullptr && max_rects > 0u) {
        size_t copy_n = (n < max_rects) ? n : max_rects;
        if (copy_n == 1u) {
            out_rects[0] = ctx->damage_out[0];
        } else if (copy_n > 1u) {
            memcpy(out_rects, ctx->damage_out, copy_n * sizeof(struct gb_layout_damage_rect));
        }
        return copy_n;
    }
    return n;
}

static inline struct gb_layout_logical_rect ly_outset_rect(struct gb_layout_log_box lb)
{
    int32_t x0 = ly_floor_div120(lb.u0), y0 = ly_floor_div120(lb.v0);
    int32_t x1 = (lb.u1 > lb.u0) ? ly_ceil_div120(lb.u1) : x0;
    int32_t y1 = (lb.v1 > lb.v0) ? ly_ceil_div120(lb.v1) : y0;
    return (struct gb_layout_logical_rect){x0, y0, ly_max_i32(0, x1 - x0), ly_max_i32(0, y1 - y0)};
}

static inline struct gb_layout_log_box ly_intersect_log_box(struct gb_layout_log_box a,
                                                            struct gb_layout_log_box b)
{
    int32_t u0 = ly_max_i32(a.u0, b.u0), v0 = ly_max_i32(a.v0, b.v0);
    int32_t u1 = ly_max_i32(u0, ly_min_i32(a.u1, b.u1));
    int32_t v1 = ly_max_i32(v0, ly_min_i32(a.v1, b.v1));
    return (struct gb_layout_log_box){u0, v0, u1, v1};
}

static struct gb_layout_log_box ly_clipped_log_box_s(const struct gb_layout_ctx *ctx, uint32_t s)
{
    struct gb_layout_log_box b = ly_intersect_log_box(ctx->log_box[s], ctx->log_box[0]);
    if (!ctx->has_clip_or_scroll) {
        return b;
    }
    bool wide = ctx->wide_ids;
    uint32_t ph = ly_idx_get(ctx->h_parent, wide, ly_slot_h(ctx, s));
    while (ph != LY_NO_U32) {
        uint32_t ps = ly_idx_get(ctx->h_to_slot, wide, ph);
        if (ps == LY_NO_U32) {
            break;
        }
        const struct ly_css_ext *ce_p = ly_css_get_h(ctx, ph);
        if (ce_p == nullptr || (ce_p->css_flags & GB_LAYOUT_CSS_VISIBLE_NO_CLIP) == 0u) {
            b = ly_intersect_log_box(b, ctx->log_box[ps]);
        }
        ph = ly_idx_get(ctx->h_parent, wide, ph);
    }
    return b;
}

bool gb_layout_get_anchor_rect_lpx(const struct gb_layout_ctx *ctx, gb_layout_node_id id,
                                   struct gb_layout_logical_rect *out_rect)
{
    uint32_t s;
    if (!ly_check_handle(ctx, id, nullptr, &s) || out_rect == nullptr ||
        !ctx->slot_out[s].visible) {
        return false;
    }
    *out_rect = ly_outset_rect(ly_clipped_log_box_s(ctx, s));
    return true;
}

size_t gb_layout_extract_input_region_sp120(const struct gb_layout_ctx *ctx,
                                            struct gb_layout_log_box *out_rects, size_t max_rects)
{
    if (ctx == nullptr || !ctx->has_cold_solved || ctx->live_count == 0u ||
        !ctx->slot_out[0].visible) {
        return 0u;
    }
    size_t emitted = 0u;
    if (ctx->num_interactive > 0u) {
        uint32_t lwords = (ctx->live_count + 63u) / 64u;
        for (uint32_t w = 0u; w < lwords; ++w) {
            uint64_t word = ctx->interactive_bits[w];
            while (word != 0u) {
                uint32_t bit = (uint32_t)__builtin_ctzll(word);
                word &= word - 1u;
                uint32_t s = (w << 6u) + bit;
                if (s >= ctx->live_count || !ctx->slot_out[s].visible) {
                    continue;
                }
                struct gb_layout_log_box lb = ly_clipped_log_box_s(ctx, s);
                if (lb.u1 > lb.u0 && lb.v1 > lb.v0) {
                    if (out_rects != nullptr && emitted < max_rects) {
                        out_rects[emitted] = lb;
                    }
                    emitted++;
                }
            }
        }
        return emitted;
    }
    if (ly_hot_kind(&ctx->hot[0]) == GB_LAYOUT_KIND_BAR_TRIBAND) {
        bool wide = ctx->wide_ids;
        for (uint32_t ch = ly_idx_get(ctx->h_first, wide, ctx->root_h); ch != LY_NO_U32;
             ch = ly_idx_get(ctx->h_next, wide, ch)) {
            uint32_t cs = ly_idx_get(ctx->h_to_slot, wide, ch);
            if (cs == LY_NO_U32 || !ctx->slot_out[cs].visible) {
                continue;
            }
            struct gb_layout_log_box lb = ly_clipped_log_box_s(ctx, cs);
            if (lb.u1 > lb.u0 && lb.v1 > lb.v0) {
                if (out_rects != nullptr && emitted < max_rects) {
                    out_rects[emitted] = lb;
                }
                emitted++;
            }
        }
        return emitted;
    }
    struct gb_layout_log_box lb = ctx->log_box[0];
    if (lb.u1 <= lb.u0 || lb.v1 <= lb.v0) {
        return 0u;
    }
    if (out_rects != nullptr && max_rects > 0u) {
        out_rects[0] = lb;
    }
    return 1u;
}

size_t gb_layout_extract_input_region_lpx(const struct gb_layout_ctx *ctx,
                                          struct gb_layout_logical_rect *out_rects,
                                          size_t max_rects)
{
    if (ctx == nullptr || !ctx->has_cold_solved || ctx->live_count == 0u ||
        !ctx->slot_out[0].visible) {
        return 0u;
    }
    size_t emitted = 0u;
    if (ctx->num_interactive > 0u) {
        uint32_t lwords = (ctx->live_count + 63u) / 64u;
        for (uint32_t w = 0u; w < lwords; ++w) {
            uint64_t word = ctx->interactive_bits[w];
            while (word != 0u) {
                uint32_t bit = (uint32_t)__builtin_ctzll(word);
                word &= word - 1u;
                uint32_t s = (w << 6u) + bit;
                if (s >= ctx->live_count || !ctx->slot_out[s].visible) {
                    continue;
                }
                struct gb_layout_log_box lb = ly_clipped_log_box_s(ctx, s);
                if (lb.u1 <= lb.u0 || lb.v1 <= lb.v0) {
                    continue;
                }
                struct gb_layout_logical_rect lr = ly_outset_rect(lb);
                if (lr.w > 0 && lr.h > 0) {
                    if (out_rects != nullptr && emitted < max_rects) {
                        out_rects[emitted] = lr;
                    }
                    emitted++;
                }
            }
        }
        return emitted;
    }
    if (ly_hot_kind(&ctx->hot[0]) == GB_LAYOUT_KIND_BAR_TRIBAND) {
        bool wide = ctx->wide_ids;
        for (uint32_t ch = ly_idx_get(ctx->h_first, wide, ctx->root_h); ch != LY_NO_U32;
             ch = ly_idx_get(ctx->h_next, wide, ch)) {
            uint32_t cs = ly_idx_get(ctx->h_to_slot, wide, ch);
            if (cs == LY_NO_U32 || !ctx->slot_out[cs].visible) {
                continue;
            }
            struct gb_layout_log_box lb = ly_clipped_log_box_s(ctx, cs);
            if (lb.u1 <= lb.u0 || lb.v1 <= lb.v0) {
                continue;
            }
            struct gb_layout_logical_rect lr = ly_outset_rect(lb);
            if (lr.w > 0 && lr.h > 0) {
                if (out_rects != nullptr && emitted < max_rects) {
                    out_rects[emitted] = lr;
                }
                emitted++;
            }
        }
        return emitted;
    }
    struct gb_layout_logical_rect lr = ly_outset_rect(ctx->log_box[0]);
    if (lr.w <= 0 || lr.h <= 0) {
        return 0u;
    }
    if (out_rects != nullptr && max_rects > 0u) {
        out_rects[0] = lr;
    }
    return 1u;
}

size_t gb_layout_extract_opaque_region_sp120(const struct gb_layout_ctx *ctx,
                                             struct gb_layout_log_box *out_rects, size_t max_rects)
{
    if (ctx == nullptr || !ctx->has_cold_solved || ctx->num_opaque == 0u) {
        return 0u;
    }
    size_t emitted = 0u;
    uint32_t lwords = (ctx->live_count + 63u) / 64u;
    for (uint32_t w = 0u; w < lwords; ++w) {
        uint64_t word = ctx->opaque_bits[w];
        while (word != 0u) {
            uint32_t bit = (uint32_t)__builtin_ctzll(word);
            word &= word - 1u;
            uint32_t s = (w << 6u) + bit;
            if (s >= ctx->live_count || !ctx->slot_out[s].visible) {
                continue;
            }
            struct gb_layout_phys_box cl = ctx->slot_out[s].clip;
            if (cl.x1 <= cl.x0 || cl.y1 <= cl.y0) {
                continue;
            }
            struct gb_layout_log_box lb = ly_clipped_log_box_s(ctx, s);
            int32_t r_sp =
                ly_max_i32(0, ly_corner_r_lpx_h(ctx, ly_slot_h(ctx, s))) * GB_LAYOUT_SP_PER_LPX;
            int32_t u0_in = ly_sat_add_sp(lb.u0, r_sp), v0_in = ly_sat_add_sp(lb.v0, r_sp);
            int32_t u1_in = ly_sat_add_sp(lb.u1, -r_sp), v1_in = ly_sat_add_sp(lb.v1, -r_sp);
            if (u1_in > u0_in && v1_in > v0_in) {
                if (out_rects != nullptr && emitted < max_rects) {
                    out_rects[emitted] = (struct gb_layout_log_box){u0_in, v0_in, u1_in, v1_in};
                }
                emitted++;
            }
        }
    }
    return emitted;
}

size_t gb_layout_extract_opaque_region_lpx(const struct gb_layout_ctx *ctx,
                                           struct gb_layout_logical_rect *out_rects,
                                           size_t max_rects)
{
    if (ctx == nullptr || !ctx->has_cold_solved || ctx->num_opaque == 0u) {
        return 0u;
    }
    int32_t sc = (ctx->prev_scale_120 > 0) ? ctx->prev_scale_120 : GB_LAYOUT_SCALE_1X;
    size_t emitted = 0u;
    uint32_t lwords = (ctx->live_count + 63u) / 64u;
    for (uint32_t w = 0u; w < lwords; ++w) {
        uint64_t word = ctx->opaque_bits[w];
        while (word != 0u) {
            uint32_t bit = (uint32_t)__builtin_ctzll(word);
            word &= word - 1u;
            uint32_t s = (w << 6u) + bit;
            if (s >= ctx->live_count || !ctx->slot_out[s].visible) {
                continue;
            }
            struct gb_layout_phys_box cl = ctx->slot_out[s].clip;
            if (cl.x1 <= cl.x0 || cl.y1 <= cl.y0) {
                continue;
            }
            struct gb_layout_log_box lb = ly_clipped_log_box_s(ctx, s);
            int32_t r_sp =
                ly_max_i32(0, ly_corner_r_lpx_h(ctx, ly_slot_h(ctx, s))) * GB_LAYOUT_SP_PER_LPX;
            int32_t u0_in = ly_sat_add_sp(lb.u0, r_sp), v0_in = ly_sat_add_sp(lb.v0, r_sp);
            int32_t u1_in = ly_sat_add_sp(lb.u1, -r_sp), v1_in = ly_sat_add_sp(lb.v1, -r_sp);
            if (u1_in <= u0_in || v1_in <= v0_in) {
                continue;
            }
            int32_t lx0 = ly_ceil_div120(u0_in), ly0 = ly_ceil_div120(v0_in);
            int32_t lx1 = ly_floor_div120(u1_in), ly1 = ly_floor_div120(v1_in);
            while (lx0 < lx1 && ly_snap_active(ctx, ly_lpx_to_sp(lx0), sc) < cl.x0) {
                lx0++;
            }
            while (ly0 < ly1 && ly_snap_active(ctx, ly_lpx_to_sp(ly0), sc) < cl.y0) {
                ly0++;
            }
            while (lx1 > lx0 && ly_snap_active(ctx, ly_lpx_to_sp(lx1), sc) > cl.x1) {
                lx1--;
            }
            while (ly1 > ly0 && ly_snap_active(ctx, ly_lpx_to_sp(ly1), sc) > cl.y1) {
                ly1--;
            }
            if (lx1 > lx0 && ly1 > ly0) {
                if (out_rects != nullptr && emitted < max_rects) {
                    out_rects[emitted] =
                        (struct gb_layout_logical_rect){lx0, ly0, lx1 - lx0, ly1 - ly0};
                }
                emitted++;
            }
        }
    }
    return emitted;
}

gb_layout_node_id gb_layout_hit_test_px(struct gb_layout_ctx *ctx, int32_t px_x, int32_t px_y)
{
    if (ctx == nullptr || !ctx->has_cold_solved || ctx->num_interactive == 0u) {
        return GB_LAYOUT_NO_NODE;
    }
    if (!ctx->schedule_baked && !ly_bake_schedule(ctx, ctx->has_cold_solved)) {
        return GB_LAYOUT_NO_NODE;
    }
    uint32_t lwords = (ctx->live_count + 63u) / 64u;
    for (int32_t w = (int32_t)lwords - 1; w >= 0; --w) {
        uint64_t word = ctx->interactive_bits[w];
        while (word != 0u) {
            uint32_t bit = 63u - (uint32_t)__builtin_clzll(word);
            word &= ~(UINT64_C(1) << bit);
            uint32_t s = ((uint32_t)w << 6u) + bit;
            if (s >= ctx->live_count || !ctx->slot_out[s].visible) {
                continue;
            }
            struct gb_layout_phys_box b = ctx->slot_out[s].clip;
            if (px_x >= b.x0 && px_x < b.x1 && px_y >= b.y0 && px_y < b.y1) {
                uint32_t h = ly_slot_h(ctx, s);
                return ly_make_handle(ctx->h_gen[h], h);
            }
        }
    }
    return GB_LAYOUT_NO_NODE;
}

gb_layout_node_id gb_layout_hit_test_wl_fixed(struct gb_layout_ctx *ctx, int32_t wl_fixed_x,
                                              int32_t wl_fixed_y)
{
    if (ctx == nullptr) {
        return GB_LAYOUT_NO_NODE;
    }
    if (ctx->prev_scale_is_f64) {
        double s = ctx->prev_scale_f64;
        int32_t px = ly_f64_to_i32_clamped(floor(((double)wl_fixed_x * s) / 256.0 + 0.5));
        int32_t py = ly_f64_to_i32_clamped(floor(((double)wl_fixed_y * s) / 256.0 + 0.5));
        return gb_layout_hit_test_px(ctx, px, py);
    }
    int32_t sc = (ctx->prev_scale_120 > 0) ? ctx->prev_scale_120 : GB_LAYOUT_SCALE_1X;
    return gb_layout_hit_test_px(ctx, gb_layout_ref_wl_fixed_to_phys_px(wl_fixed_x, sc),
                                 gb_layout_ref_wl_fixed_to_phys_px(wl_fixed_y, sc));
}

uint32_t gb_layout_diag_count(const struct gb_layout_ctx *ctx)
{
    return (ctx != nullptr) ? ctx->diag_total : 0u;
}

struct gb_layout_diag gb_layout_last_diag(const struct gb_layout_ctx *ctx)
{
    return (ctx != nullptr)
               ? ctx->last_diag_ev
               : (struct gb_layout_diag){GB_LAYOUT_DIAG_NONE, GB_LAYOUT_NO_NODE, false};
}

void gb_layout_query_memory(const struct gb_layout_ctx *ctx,
                            struct gb_layout_memory_stats *out_stats)
{
    if (out_stats == nullptr) {
        return;
    }
    memset(out_stats, 0, sizeof(*out_stats));
    out_stats->sizeof_node_hot = sizeof(struct ly_hot_node);
    out_stats->sizeof_node_cold = sizeof(struct ly_cold_node);
    if (ctx == nullptr) {
        out_stats->sizeof_node_total =
            sizeof(struct ly_hot_node) + sizeof(struct gb_layout_log_box) +
            sizeof(struct gb_layout_node_out) + sizeof(struct ly_cold_node);
        return;
    }
    size_t n = (size_t)ctx->live_count, nc = (size_t)ctx->num_containers;
    size_t isz = ctx->wide_ids ? sizeof(uint32_t) : sizeof(uint16_t);
    size_t sparse =
        (size_t)ctx->active_wide_count * sizeof(struct ly_wide_env) +
        (size_t)ctx->var_used * sizeof(struct ly_var_ext) +
        (size_t)ctx->meas_used * sizeof(struct ly_meas_ext) +
        (size_t)ctx->knot_used * sizeof(struct ly_knot_plan) +
        (size_t)ctx->knot_steps_used * sizeof(struct ly_knot_step) +
        (size_t)ctx->knot_shed_used * sizeof(uint16_t) +
        (size_t)ctx->active_css_count * sizeof(struct ly_css_ext) +
        ((ctx->ext_state != nullptr)
             ? ((size_t)ctx->ext_state->active_len_count * sizeof(struct ly_css_len_ext) +
                (size_t)ctx->ext_state->active_grid_count * sizeof(struct ly_grid_ext))
             : 0u);
    size_t core = sizeof(struct ly_hot_node) + sizeof(struct gb_layout_log_box) +
                  sizeof(struct gb_layout_node_out) + sizeof(struct ly_slot_fast4) + 1u + 2u +
                  9u * isz + sizeof(struct ly_cold_node);
    size_t op_bytes = sizeof(struct ly_cont_op) + (ctx->has_op_aux ? sizeof(struct ly_op_aux) : 0u);
    size_t payload = n * core + nc * op_bytes + sparse;
    size_t peak = ctx->arena_cap_bytes + ctx->ext_alloc_bytes;
    size_t scratch = (ctx->scratch_bytes <= peak) ? ctx->scratch_bytes : peak;

    out_stats->sizeof_node_total = (n > 0u) ? (payload / n) : core;
    out_stats->payload_bytes = payload;
    out_stats->retained_arena_bytes = peak - scratch;
    out_stats->scratch_arena_bytes = scratch;
    out_stats->peak_total_bytes = peak;
    out_stats->tracked_alloc_bytes = ctx->tracked_alloc_bytes;

    size_t hot_ws = n * (sizeof(struct ly_hot_node) + sizeof(struct gb_layout_log_box) +
                         sizeof(struct gb_layout_node_out) + sizeof(struct ly_slot_fast4) + 1u) +
                    nc * op_bytes + (size_t)ctx->hot_wide_count * sizeof(struct ly_wide_env);
    out_stats->hot_working_bytes = hot_ws;
    out_stats->hot_cache_lines = (hot_ws + 63u) / 64u;
    out_stats->widened_nodes = ctx->hot_wide_count;
}

struct gb_layout_frame_stats gb_layout_last_frame_stats(const struct gb_layout_ctx *ctx)
{
    return (ctx != nullptr) ? ctx->last_stats : (struct gb_layout_frame_stats){0};
}

enum gb_layout_simd_tier gb_layout_simd_tier(const struct gb_layout_ctx *ctx)
{
    return (ctx != nullptr) ? (enum gb_layout_simd_tier)ctx->simd_tier : ly_detect_simd_tier();
}

bool gb_layout_set_simd_tier(struct gb_layout_ctx *ctx, enum gb_layout_simd_tier tier)
{
    if (ctx == nullptr) {
        return false;
    }
    if (tier == GB_LAYOUT_SIMD_SCALAR) {
        ctx->simd_tier = (uint8_t)GB_LAYOUT_SIMD_SCALAR;
        return true;
    }
#if defined(__x86_64__)
    if (tier == GB_LAYOUT_SIMD_AVX512 && __builtin_cpu_supports("avx512f")) {
        ctx->simd_tier = (uint8_t)GB_LAYOUT_SIMD_AVX512;
        return true;
    }
    if (tier == GB_LAYOUT_SIMD_AVX2 && __builtin_cpu_supports("avx2")) {
        ctx->simd_tier = (uint8_t)GB_LAYOUT_SIMD_AVX2;
        return true;
    }
#elif defined(__aarch64__) && defined(__ARM_NEON)
    if (tier == GB_LAYOUT_SIMD_NEON) {
        ctx->simd_tier = (uint8_t)GB_LAYOUT_SIMD_NEON;
        return true;
    }
#endif
    return false;
}
