#include "geometry.h"
#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdalign.h>
#include <stdbit.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

struct memory {
    size_t references, used, budget, peak;
    const struct gb_workspace_reclaimer *reclaimer;
};
struct slab {
    alignas(max_align_t) struct slab *next;
    size_t capacity, used;
};
struct arena {
    struct slab *first, *current;
};
struct mark {
    struct slab *slab;
    size_t used;
};
static_assert(sizeof(uintptr_t) <= sizeof(uint64_t));

struct layout_src_entry {
    uint64_t source_id;
    uint32_t dup_idx;
    uint8_t state; /* 0 = empty, 1 = occupied, 2 = tombstone */
    gb_layout_node_id layout_id;
    uint64_t box_idx;
    uint64_t gen;
};
struct layout_leaf_meas {
    struct gb_geometry_measurement unconstrained;
    bool has_unconstrained;
};
struct layout_hfw_entry {
    uint64_t node;
    double avail_w;
    struct gb_geometry_measurement meas;
};
struct layout_hfw_req {
    uint64_t node;
    double avail_w;
};
struct layout_grid_saved {
    uint64_t box_idx;
    struct gb_layout_grid_tracks tracks;
};
struct layout_follower_bind {
    union {
        uint64_t target;
        uint32_t next_free;
    };
    uint32_t tau_usec;
    int32_t layout_fid;
    bool active, by_box;
};
enum layout_phase : uint8_t {
    LAYOUT_PHASE_VALIDATE = 0,
    LAYOUT_PHASE_MEASURE = 1,
    LAYOUT_PHASE_RECONCILE_SOLVE = 2,
    LAYOUT_PHASE_HFW_QUERY = 3,
    LAYOUT_PHASE_MATERIALIZE = 4
};
struct gb_geometry_frame {
    struct memory *memory;
    struct gb_layout_input input;
    struct gb_geometry_record *boxes;
    double (*padding)[4];
    struct gb_geometry_scroll *scrolls;
    struct gb_layout_phys_box *phys, *clip;
    struct gb_layout_log_box *sp120;
    int32_t *baseline_py;
    uint8_t *active_variant;
    struct gb_layout_damage_rect *damage;
    size_t damage_count;
    size_t references, padding_count, padding_capacity, scroll_count, scroll_capacity;
    double viewport[2];
    gb_raster_scale scale;
    bool has_phys, damage_valid;
};
struct gb_geometry_state {
    struct memory *memory;
    struct gb_layout_input input;
    struct arena scratch;
    struct gb_geometry_frame *current, *candidate;
    struct gb_geometry_query pending;
    struct gb_geometry_error error;
    uint64_t serial, queries, hits;
    bool busy, waiting;
    /* Persistent unified layout engine & reconciliation state */
    struct gb_layout_ctx *layout;
    uint32_t layout_cap;
    int layout_last_alloc_err;
    struct layout_src_entry *src_map;
    size_t src_map_cap, src_map_used, src_map_live;
    uint64_t reconcile_gen;
    gb_layout_node_id *box_to_layout;
    struct gb_layout_node_spec *prev_specs;
    struct gb_layout_css_lengths *prev_css_lens;
    size_t prev_css_cap;
    struct layout_leaf_meas *prev_leaf_meas;
    size_t prev_count, prev_cap;
    struct layout_grid_saved *prev_grids;
    size_t prev_grid_count, prev_grid_cap;
    struct layout_leaf_meas *leaf_meas;
    size_t leaf_meas_cap;
    struct layout_hfw_entry *hfw_cache;
    size_t hfw_count, hfw_cap;
    struct layout_hfw_req *hfw_pending;
    size_t hfw_pending_count, hfw_pending_cap, hfw_pending_at;
    uint8_t hfw_rounds;
    struct layout_follower_bind *followers;
    uint32_t follower_count, follower_cap, follower_free;
    struct gb_layout_frame_stats last_layout_stats;
    uint64_t layout_meas_cursor;
    enum layout_phase layout_phase;
    bool layout_has_solved, layout_needs_rebuild;
    bool layout_reconciled_in_pass, input_changed_in_pass;
    double req_viewport[2];
    gb_raster_scale req_scale;
};

/* ========================================================================== *
 * Tracked Memory & Scratch Arena                                             *
 * ========================================================================== */

static int allocate(struct memory *m, size_t bytes, void **out)
{
    size_t required;
    if (ckd_add(&required, m->used, bytes))
        return -EOVERFLOW;
    if (required > m->budget) {
        int gr = gb_workspace_grow(m->reclaimer, required, &m->budget);
        if (gr)
            return gr;
    }
    void *p = malloc(bytes ? bytes : 1);
    if (!p)
        return -ENOMEM;
    m->used = required;
    if (m->used > m->peak)
        m->peak = m->used;
    *out = p;
    return 0;
}

static void release(struct memory *m, void *p, size_t bytes)
{
    if (!p)
        return;
    free(p);
    m->used -= bytes;
}

static void memory_acquire(struct memory *m)
{
    if (m->references == SIZE_MAX)
        abort();
    ++m->references;
}

static void memory_release(struct memory *m)
{
    if (!--m->references)
        free(m);
}

static void arena_clear(struct memory *m, struct arena *a)
{
    for (struct slab *s = a->first, *next; s; s = next) {
        next = s->next;
        release(m, s, sizeof(*s) + s->capacity);
    }
    a->first = a->current = nullptr;
}

static void arena_reset(struct arena *a)
{
    for (struct slab *s = a->first; s; s = s->next)
        s->used = 0;
    a->current = a->first;
}

static struct mark arena_mark(const struct arena *a)
{
    return (struct mark){a->current, a->current ? a->current->used : 0};
}

static void arena_rewind(struct arena *a, struct mark mark)
{
    if (!mark.slab) {
        arena_reset(a);
        return;
    }
    mark.slab->used = mark.used;
    for (struct slab *s = mark.slab->next; s; s = s->next)
        s->used = 0;
    a->current = mark.slab;
}

static void trim_tail(struct memory *m, struct arena *a)
{
    struct slab **link = a->current ? &a->current->next : &a->first;
    while (*link) {
        struct slab *dead = *link;
        if (dead->used) {
            link = &dead->next;
            continue;
        }
        *link = dead->next;
        release(m, dead, sizeof(*dead) + dead->capacity);
    }
}

static int arena_take(struct gb_geometry_state *s, struct arena *a, size_t bytes, void **out)
{
    size_t align = alignof(max_align_t);
    size_t size = bytes ? bytes : 1;
    if (size > SIZE_MAX - align)
        return -EOVERFLOW;
    size = (size + align - 1) & ~(align - 1);
    struct slab *slab = a->current;
    while (slab && slab->capacity - slab->used < size) {
        if (!slab->next)
            break;
        slab = slab->next;
    }
    if (!slab || slab->capacity - slab->used < size) {
        size_t cap = slab && slab->capacity <= SIZE_MAX / 2 ? slab->capacity * 2 : 16384;
        if (cap < size)
            cap = size;
        size_t total;
        if (ckd_add(&total, sizeof(*slab), cap))
            return -EOVERFLOW;
        if (total > s->memory->budget - s->memory->used) {
            trim_tail(s->memory, &s->scratch);
            cap = size;
            if (ckd_add(&total, sizeof(*slab), cap))
                return -EOVERFLOW;
        }
        struct slab *fresh;
        int r = allocate(s->memory, total, (void **)&fresh);
        if (r)
            return r;
        fresh->next = nullptr;
        fresh->capacity = cap;
        fresh->used = 0;
        if (slab)
            slab->next = fresh;
        else
            a->first = fresh;
        slab = fresh;
    }
    a->current = slab;
    void *p = (uint8_t *)(slab + 1) + slab->used;
    slab->used += size;
    memset(p, 0, bytes);
    *out = p;
    return 0;
}

/* ========================================================================== *
 * Coordinate, Frame & Exact Flex Helpers                                     *
 * ========================================================================== */

static inline int32_t d_to_sp120(double lpx)
{
    if (!isfinite(lpx))
        return 0;
    double scaled = lpx * 120.0;
    if (scaled >= (double)INT32_MAX)
        return INT32_MAX;
    if (scaled <= (double)INT32_MIN)
        return INT32_MIN;
    return (int32_t)llround(scaled);
}

static inline int32_t snap_sp120_scale(int32_t u_sp, gb_raster_scale scale)
{
    if (!gb_scale_valid(scale))
        return gb_layout_ref_snap_sp120(u_sp, GB_LAYOUT_SCALE_1X);
    if ((scale & gb_scale_tag) == 0u && scale <= (uint64_t)INT32_MAX)
        return gb_layout_ref_snap_sp120(u_sp, (int32_t)scale);
    return gb_layout_ref_snap_f64(u_sp, gb_scale_factor(scale));
}

static inline uint64_t input_source_at(const struct gb_layout_input *in, uint64_t i)
{
    return in->wide ? ((const uint64_t *)in->sources)[i] : ((const uint32_t *)in->sources)[i];
}

static int32_t d_clamp_lpx_i32(double v, int32_t lo, int32_t hi)
{
    if (!isfinite(v))
        return lo;
    double r = nearbyint(v);
    if (r <= (double)lo)
        return lo;
    if (r >= (double)hi)
        return hi;
    return (int32_t)r;
}

static int geometry_flex_alloc_cb(void *user, const double *min_v, const double *pref_v,
                                  const double *max_v, const double *grow_v, const double *shrink_v,
                                  size_t count, double available, double *out_sizes)
{
    if (count == 0u)
        return 0;
    struct memory *m = (struct memory *)user;
    struct gb_flex_item items_st[64];
    struct gb_flex_scratch scr_st[64];
    items_st[0] = (struct gb_flex_item){0};
    struct gb_flex_item *items = items_st;
    struct gb_flex_scratch *scr = scr_st;
    size_t bi = 0, bs = 0;
    if (count > 64u) {
        if (!m)
            return -EINVAL;
        if (ckd_mul(&bi, count, sizeof(*items)) || ckd_mul(&bs, count, sizeof(*scr)))
            return -EOVERFLOW;
        void *pi = nullptr, *ps = nullptr;
        int ar = allocate(m, bi, &pi);
        if (!ar)
            ar = allocate(m, bs, &ps);
        if (ar) {
            release(m, pi, bi);
            release(m, ps, bs);
            return ar;
        }
        items = pi;
        scr = ps;
    }
    for (size_t i = 0; i < count; ++i) {
        items[i] = (struct gb_flex_item){
            .minimum = min_v[i],
            .preferred = pref_v[i],
            .maximum = max_v[i],
            .grow = grow_v[i],
            .shrink = shrink_v[i],
        };
    }
    struct gb_flex_result res = {0};
    int r = gb_flex_allocate(items, count, available, scr, out_sizes, &res);
    if (count > 64u) {
        release(m, items, bi);
        release(m, scr, bs);
    }
    return r;
}

static void frame_release_phys(struct gb_geometry_frame *f)
{
    struct memory *m = f->memory;
    size_t n = (size_t)f->input.count;
    release(m, f->phys, n * sizeof(*f->phys));
    release(m, f->clip, n * sizeof(*f->clip));
    release(m, f->sp120, n * sizeof(*f->sp120));
    release(m, f->baseline_py, n * sizeof(*f->baseline_py));
    release(m, f->active_variant, n * sizeof(*f->active_variant));
    release(m, f->damage, f->damage_count * sizeof(*f->damage));
    f->phys = nullptr;
    f->clip = nullptr;
    f->sp120 = nullptr;
    f->baseline_py = nullptr;
    f->active_variant = nullptr;
    f->damage = nullptr;
    f->damage_count = 0;
}

static int frame_alloc_phys(struct gb_geometry_frame *f)
{
    struct memory *m = f->memory;
    size_t n = (size_t)f->input.count;
    size_t b_phys, b_log, b_base;
    if (ckd_mul(&b_phys, n, sizeof(*f->phys)) || ckd_mul(&b_log, n, sizeof(*f->sp120)) ||
        ckd_mul(&b_base, n, sizeof(*f->baseline_py)))
        return -EOVERFLOW;
    int r = allocate(m, b_phys, (void **)&f->phys);
    if (!r)
        r = allocate(m, b_phys, (void **)&f->clip);
    if (!r)
        r = allocate(m, b_log, (void **)&f->sp120);
    if (!r)
        r = allocate(m, b_base, (void **)&f->baseline_py);
    if (!r)
        r = allocate(m, n * sizeof(*f->active_variant), (void **)&f->active_variant);
    if (r) {
        frame_release_phys(f);
        return r;
    }
    memset(f->phys, 0, b_phys);
    memset(f->clip, 0, b_phys);
    memset(f->sp120, 0, b_log);
    for (size_t i = 0; i < n; ++i)
        f->baseline_py[i] = INT32_MIN;
    memset(f->active_variant, 0, n * sizeof(*f->active_variant));
    return 0;
}

static inline bool layout_state_ready(const struct gb_geometry_state *s)
{
    return s && s->layout && s->layout_has_solved && !s->layout_needs_rebuild &&
           s->prev_count == (size_t)s->input.count;
}

/* ========================================================================== *
 * Source-ID Open-Addressing Table & Style-to-Layout Translation              *
 * ========================================================================== */

static uint64_t hash_source_key(uint64_t source_id, uint32_t dup_idx)
{
    uint64_t h = source_id ^ ((uint64_t)dup_idx * UINT64_C(0x9E3779B97F4A7C15));
    h ^= h >> 30u;
    h *= UINT64_C(0xBF58476D1CE4E5B9);
    h ^= h >> 27u;
    h *= UINT64_C(0x94D049BB133111EB);
    h ^= h >> 31u;
    return h;
}

static struct layout_src_entry *src_map_find(const struct gb_geometry_state *s, uint64_t source_id,
                                             uint32_t dup_idx)
{
    if (!s->src_map || !s->src_map_cap)
        return nullptr;
    size_t mask = s->src_map_cap - 1u;
    size_t idx = (size_t)hash_source_key(source_id, dup_idx) & mask;
    for (;;) {
        struct layout_src_entry *e = &s->src_map[idx];
        if (e->state == 0u)
            return nullptr;
        if (e->state == 1u && e->source_id == source_id && e->dup_idx == dup_idx)
            return e;
        idx = (idx + 1u) & mask;
    }
}

static int src_map_rehash(struct gb_geometry_state *s, size_t new_cap)
{
    size_t bytes;
    if (ckd_mul(&bytes, new_cap, sizeof(*s->src_map)))
        return -EOVERFLOW;
    struct layout_src_entry *tab;
    int r = allocate(s->memory, bytes, (void **)&tab);
    if (r)
        return r;
    memset(tab, 0, bytes);
    size_t mask = new_cap - 1u;
    size_t live = 0;
    for (size_t i = 0; i < s->src_map_cap; ++i) {
        if (s->src_map[i].state != 1u)
            continue;
        size_t pos = (size_t)hash_source_key(s->src_map[i].source_id, s->src_map[i].dup_idx) & mask;
        while (tab[pos].state != 0u)
            pos = (pos + 1u) & mask;
        tab[pos] = s->src_map[i];
        ++live;
    }
    release(s->memory, s->src_map, s->src_map_cap * sizeof(*s->src_map));
    s->src_map = tab;
    s->src_map_cap = new_cap;
    s->src_map_used = live;
    s->src_map_live = live;
    return 0;
}

static int src_map_ensure(struct gb_geometry_state *s, size_t min_entries)
{
    size_t need = min_entries > s->src_map_live ? min_entries : s->src_map_live;
    if (s->src_map_cap && (s->src_map_used + (need - s->src_map_live)) * 10u < s->src_map_cap * 7u)
        return 0;
    size_t cap = s->src_map_cap ? s->src_map_cap : 16u;
    while (cap * 6u < (need + 4u) * 10u) {
        if (cap > SIZE_MAX / 2u)
            return -EOVERFLOW;
        cap *= 2u;
    }
    return src_map_rehash(s, cap);
}

static struct layout_src_entry *src_map_upsert(struct gb_geometry_state *s, uint64_t source_id,
                                               uint32_t dup_idx)
{
    size_t mask = s->src_map_cap - 1u;
    size_t idx = (size_t)hash_source_key(source_id, dup_idx) & mask;
    size_t first_tomb = SIZE_MAX;
    for (;;) {
        struct layout_src_entry *e = &s->src_map[idx];
        if (e->state == 0u) {
            size_t dst = (first_tomb != SIZE_MAX) ? first_tomb : idx;
            struct layout_src_entry *out = &s->src_map[dst];
            if (out->state == 0u)
                ++s->src_map_used;
            ++s->src_map_live;
            *out = (struct layout_src_entry){.source_id = source_id,
                                             .dup_idx = dup_idx,
                                             .state = 1u,
                                             .layout_id = GB_LAYOUT_NO_NODE};
            return out;
        }
        if (e->state == 2u) {
            if (first_tomb == SIZE_MAX)
                first_tomb = idx;
        } else if (e->source_id == source_id && e->dup_idx == dup_idx) {
            return e;
        }
        idx = (idx + 1u) & mask;
    }
}

static void src_map_clear(struct gb_geometry_state *s)
{
    if (s->src_map && s->src_map_cap)
        memset(s->src_map, 0, s->src_map_cap * sizeof(*s->src_map));
    s->src_map_used = 0;
    s->src_map_live = 0;
}

static void layout_destroy_owned(struct gb_geometry_state *s)
{
    if (s->layout) {
        gb_layout_destroy(s->layout);
        s->layout = nullptr;
        s->layout_cap = 0;
    }
    for (int32_t f = 0; (uint32_t)f < s->follower_count; ++f)
        s->followers[f].layout_fid = -1;
    s->layout_has_solved = false;
    s->layout_needs_rebuild = false;
    src_map_clear(s);
    s->prev_count = 0;
    s->prev_grid_count = 0;
}

static enum gb_layout_align map_align_to_layout(enum gb_flow_align a)
{
    switch (a) {
    case GB_FLOW_START:
        return GB_LAYOUT_ALIGN_START;
    case GB_FLOW_CENTER:
        return GB_LAYOUT_ALIGN_CENTER;
    case GB_FLOW_END:
        return GB_LAYOUT_ALIGN_END;
    case GB_FLOW_STRETCH:
        return GB_LAYOUT_ALIGN_STRETCH;
    case GB_FLOW_BASELINE:
        return GB_LAYOUT_ALIGN_BASELINE;
    }
    return GB_LAYOUT_ALIGN_START;
}

static enum gb_layout_justify map_pack_to_layout(enum gb_flow_pack p)
{
    switch (p) {
    case GB_FLOW_PACK_START:
        return GB_LAYOUT_JUSTIFY_START;
    case GB_FLOW_PACK_CENTER:
        return GB_LAYOUT_JUSTIFY_CENTER;
    case GB_FLOW_PACK_END:
        return GB_LAYOUT_JUSTIFY_END;
    case GB_FLOW_PACK_BETWEEN:
        return GB_LAYOUT_JUSTIFY_SPACE_BETWEEN;
    case GB_FLOW_PACK_AROUND:
        return GB_LAYOUT_JUSTIFY_SPACE_AROUND;
    case GB_FLOW_PACK_EVENLY:
        return GB_LAYOUT_JUSTIFY_SPACE_EVENLY;
    case GB_FLOW_PACK_STRETCH:
        return GB_LAYOUT_JUSTIFY_STRETCH;
    }
    return GB_LAYOUT_JUSTIFY_START;
}

static enum gb_layout_firewall map_fw_to_layout(uint8_t fw)
{
    switch (fw) {
    case GB_BOX_FIREWALL_FIXED:
        return GB_LAYOUT_FW_FIXED;
    case GB_BOX_FIREWALL_TABULAR:
        return GB_LAYOUT_FW_TABULAR;
    case GB_BOX_FIREWALL_HYSTERESIS:
        return GB_LAYOUT_FW_HYSTERESIS;
    default:
        return GB_LAYOUT_FW_NONE;
    }
}

static enum gb_layout_len_unit map_len_unit(enum gb_box_unit u)
{
    switch (u) {
    case GB_BOX_AUTO:
        return GB_LAYOUT_LEN_AUTO;
    case GB_BOX_PX:
        return GB_LAYOUT_LEN_PX;
    case GB_BOX_PERCENT:
        return GB_LAYOUT_LEN_PERCENT;
    case GB_BOX_MIN_CONTENT:
        return GB_LAYOUT_LEN_MIN_CONTENT;
    case GB_BOX_MAX_CONTENT:
        return GB_LAYOUT_LEN_MAX_CONTENT;
    case GB_BOX_NONE:
        return GB_LAYOUT_LEN_NONE;
    }
    return GB_LAYOUT_LEN_AUTO;
}

static enum gb_layout_track_unit map_track_unit(uint32_t u)
{
    switch ((enum gb_grid_unit)u) {
    case GB_GRID_AUTO:
        return GB_LAYOUT_TRACK_AUTO;
    case GB_GRID_PX:
        return GB_LAYOUT_TRACK_PX;
    case GB_GRID_PERCENT:
        return GB_LAYOUT_TRACK_PERCENT;
    case GB_GRID_FR:
        return GB_LAYOUT_TRACK_FR;
    case GB_GRID_MIN_CONTENT:
        return GB_LAYOUT_TRACK_MIN_CONTENT;
    case GB_GRID_MAX_CONTENT:
        return GB_LAYOUT_TRACK_MAX_CONTENT;
    }
    return GB_LAYOUT_TRACK_AUTO;
}

static void build_grid_tracks(const struct gb_box_ext *ext, struct gb_layout_grid_tracks *out)
{
    memset(out, 0, sizeof(*out));
    out->grid_cols = (uint16_t)(ext->grid_cols > UINT16_MAX ? UINT16_MAX : ext->grid_cols);
    out->grid_rows = (uint16_t)(ext->grid_rows > UINT16_MAX ? UINT16_MAX : ext->grid_rows);
    out->col_count =
        (uint8_t)(ext->col_count > GB_LAYOUT_MAX_GRID_TRACKS ? GB_LAYOUT_MAX_GRID_TRACKS
                                                             : ext->col_count);
    out->row_count =
        (uint8_t)(ext->row_count > GB_LAYOUT_MAX_GRID_TRACKS ? GB_LAYOUT_MAX_GRID_TRACKS
                                                             : ext->row_count);
    for (uint8_t k = 0; k < out->col_count; ++k) {
        out->cols[k] = (struct gb_layout_track){
            .value = ext->cols[k].value,
            .unit = map_track_unit(ext->cols[k].unit),
        };
    }
    for (uint8_t k = 0; k < out->row_count; ++k) {
        out->rows[k] = (struct gb_layout_track){
            .value = ext->rows[k].value,
            .unit = map_track_unit(ext->rows[k].unit),
        };
    }
}

static const struct gb_layout_grid_tracks *find_prev_grid(const struct gb_geometry_state *s,
                                                          uint64_t old_box_idx)
{
    for (size_t k = 0; k < s->prev_grid_count; ++k) {
        if (s->prev_grids[k].box_idx == old_box_idx)
            return &s->prev_grids[k].tracks;
    }
    return nullptr;
}

static void layout_measure_f64_cb(void *user_ctx, gb_layout_node_id node_id, uint64_t user_data,
                                  double avail_w_lpx, double avail_h_lpx,
                                  struct gb_layout_measure_f64_out *out)
{
    (void)node_id;
    (void)avail_h_lpx;
    struct gb_geometry_state *s = (struct gb_geometry_state *)user_ctx;
    if (!s || !out || user_data >= s->input.count || user_data >= s->leaf_meas_cap ||
        !s->leaf_meas[user_data].has_unconstrained) {
        if (out)
            *out = (struct gb_layout_measure_f64_out){0};
        return;
    }
    const struct gb_geometry_measurement *m = &s->leaf_meas[user_data].unconstrained;
    if (isfinite(avail_w_lpx) && avail_w_lpx >= 0.0 && avail_w_lpx < m->content[0].preferred &&
        m->content[0].minimum < m->content[0].preferred) {
        bool found = false;
        for (size_t k = 0; k < s->hfw_count; ++k) {
            if (s->hfw_cache[k].node == user_data && s->hfw_cache[k].avail_w == avail_w_lpx) {
                m = &s->hfw_cache[k].meas;
                found = true;
                if (s->hits != UINT64_MAX)
                    ++s->hits;
                break;
            }
        }
        if (!found && s->busy) {
            bool dup = false;
            for (size_t k = 0; k < s->hfw_pending_count; ++k) {
                if (s->hfw_pending[k].node == user_data &&
                    s->hfw_pending[k].avail_w == avail_w_lpx) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                if (s->hfw_pending_count == s->hfw_pending_cap) {
                    size_t next = s->hfw_pending_cap ? s->hfw_pending_cap * 2u : 8u;
                    size_t nbytes;
                    void *p = nullptr;
                    int ar = ckd_mul(&nbytes, next, sizeof(*s->hfw_pending))
                                 ? -EOVERFLOW
                                 : allocate(s->memory, nbytes, &p);
                    if (ar == 0) {
                        if (s->hfw_pending_count)
                            memcpy(p, s->hfw_pending,
                                   s->hfw_pending_count * sizeof(*s->hfw_pending));
                        release(s->memory, s->hfw_pending,
                                s->hfw_pending_cap * sizeof(*s->hfw_pending));
                        s->hfw_pending = p;
                        s->hfw_pending_cap = next;
                    } else if (!s->layout_last_alloc_err) {
                        s->layout_last_alloc_err = ar;
                    }
                }
                if (s->hfw_pending_count < s->hfw_pending_cap)
                    s->hfw_pending[s->hfw_pending_count++] =
                        (struct layout_hfw_req){user_data, avail_w_lpx};
            }
        }
    } else if (s->hits != UINT64_MAX) {
        ++s->hits;
    }

    *out = (struct gb_layout_measure_f64_out){
        .min_w = m->content[0].minimum,
        .pref_w = m->content[0].preferred,
        .max_w = m->content[0].maximum,
        .min_h = m->content[1].minimum,
        .pref_h = m->content[1].preferred,
        .max_h = m->content[1].maximum,
        .baseline_x = m->baseline[0],
        .baseline_y = m->baseline[1],
        .has_baseline = (m->baseline[1] > 0.0 || m->baseline[0] > 0.0),
    };
}

static bool d_is_exact_int_range(double v, double lo, double hi)
{
    return isfinite(v) && v >= lo && v <= hi && floor(v) == v;
}

static bool d_is_exact_weight16(double w)
{
    return isfinite(w) && w >= 0.0 && w <= 15.0 && floor(w * 16.0) == w * 16.0;
}

static bool node_needs_f64_ext(const struct gb_geometry_state *s, uint64_t i,
                               const struct gb_layout_node *node, bool is_leaf)
{
    const struct gb_box_style *st = node->style;
    const struct gb_box_ext *ext = gb_box_style_ext(st);
    if (node->kind == GB_VIEW_GRID || node->kind == GB_VIEW_SCROLL ||
        node->kind == GB_VIEW_OVERLAY || st->overflow == GB_BOX_SCROLL ||
        (st->flags & GB_BOX_WRAP) != 0)
        return true;
    for (unsigned k = 0; k < 4; ++k) {
        if (ext->border[k] != 0.0)
            return true;
    }
    if (ext->scroll[0] != 0.0 || ext->scroll[1] != 0.0)
        return true;
    if (!d_is_exact_weight16(st->grow) || !d_is_exact_weight16(st->shrink))
        return true;
    for (unsigned slot = 0; slot < GB_LAYOUT_SLOT_COUNT; ++slot) {
        struct gb_box_length len = gb_box_length_get(st, (enum gb_box_length_slot)slot);
        if (slot == GB_BOX_BASIS) {
            if (len.unit != GB_BOX_AUTO)
                return true;
            continue;
        }
        if (len.unit == GB_BOX_AUTO || len.unit == GB_BOX_NONE)
            continue;
        if (len.unit != GB_BOX_PX)
            return true;
        if ((slot == GB_BOX_WIDTH || slot == GB_BOX_HEIGHT || slot == GB_BOX_MAX_WIDTH ||
             slot == GB_BOX_MAX_HEIGHT) &&
            len.value == 0.0)
            return true;
        double lo = (slot >= GB_BOX_MARGIN_TOP && slot <= GB_BOX_MARGIN_LEFT) ? -32000.0 : 0.0;
        if (!d_is_exact_int_range(len.value, lo, 32000.0))
            return true;
    }
    if (is_leaf && i < s->leaf_meas_cap && s->leaf_meas[i].has_unconstrained) {
        const struct gb_geometry_measurement *m = &s->leaf_meas[i].unconstrained;
        if (!d_is_exact_int_range(m->content[0].minimum, 0.0, 32000.0) ||
            !d_is_exact_int_range(m->content[0].preferred, 0.0, 32000.0) ||
            !d_is_exact_int_range(m->content[0].maximum, 0.0, 32000.0) ||
            !d_is_exact_int_range(m->content[1].minimum, 0.0, 32000.0) ||
            !d_is_exact_int_range(m->content[1].preferred, 0.0, 32000.0) ||
            !d_is_exact_int_range(m->content[1].maximum, 0.0, 32000.0) ||
            !d_is_exact_int_range(m->baseline[1], 0.0, 32000.0) || m->baseline[0] != 0.0)
            return true;
        if (m->content[0].maximum != m->content[0].preferred ||
            m->content[1].maximum != m->content[1].preferred ||
            m->content[1].minimum != m->content[1].preferred)
            return true;
        struct gb_box_length lw = gb_box_length_get(st, GB_BOX_WIDTH);
        struct gb_box_length lh = gb_box_length_get(st, GB_BOX_HEIGHT);
        if ((lw.unit == GB_BOX_PX && lw.value < m->content[0].minimum) ||
            (lh.unit == GB_BOX_PX && lh.value < m->content[1].minimum))
            return true;
        if (m->content[0].minimum < m->content[0].preferred) {
            if (!(lw.unit == GB_BOX_PX && lw.value >= m->content[0].preferred))
                return true;
        }
    }
    return false;
}

static void layout_measure_sp_cb(void *user_ctx, gb_layout_node_id node_id, uint64_t user_data,
                                 int32_t avail_w_sp, int32_t avail_h_sp,
                                 struct gb_layout_measure_out *out)
{
    (void)node_id;
    (void)avail_w_sp;
    (void)avail_h_sp;
    struct gb_geometry_state *s = (struct gb_geometry_state *)user_ctx;
    if (!s || !out || user_data >= s->input.count || user_data >= s->leaf_meas_cap ||
        !s->leaf_meas[user_data].has_unconstrained) {
        if (out)
            *out = (struct gb_layout_measure_out){0};
        return;
    }
    if (s->hits != UINT64_MAX)
        ++s->hits;
    struct gb_layout_node ln;
    double pad_x = 0.0, pad_y = 0.0, pad_t = 0.0;
    if (gb_layout_input_node(&s->input, user_data, &ln) == 0) {
        const struct gb_box_style *st = ln.style;
        const struct gb_box_ext *ext = gb_box_style_ext(st);
        struct gb_box_length lpt = gb_box_length_get(st, GB_BOX_PADDING_TOP);
        struct gb_box_length lpr = gb_box_length_get(st, GB_BOX_PADDING_RIGHT);
        struct gb_box_length lpb = gb_box_length_get(st, GB_BOX_PADDING_BOTTOM);
        struct gb_box_length lpl = gb_box_length_get(st, GB_BOX_PADDING_LEFT);
        pad_t = (lpt.unit == GB_BOX_PX ? lpt.value : 0.0) + ext->border[0];
        pad_x = (lpl.unit == GB_BOX_PX ? lpl.value : 0.0) + ext->border[3] +
                (lpr.unit == GB_BOX_PX ? lpr.value : 0.0) + ext->border[1];
        pad_y = pad_t + (lpb.unit == GB_BOX_PX ? lpb.value : 0.0) + ext->border[2];
    }
    const struct gb_geometry_measurement *m = &s->leaf_meas[user_data].unconstrained;
    *out = (struct gb_layout_measure_out){
        .min_w_sp = d_to_sp120(m->content[0].minimum + pad_x),
        .pref_w_sp = d_to_sp120(m->content[0].preferred + pad_x),
        .min_h_sp = d_to_sp120(m->content[1].minimum + pad_y),
        .pref_h_sp = d_to_sp120(m->content[1].preferred + pad_y),
        .baseline_sp = (m->baseline[1] > 0.0) ? d_to_sp120(m->baseline[1] + pad_t) : 0,
    };
}

static void layout_build_spec(struct gb_geometry_state *s, uint64_t i, uint32_t child_ordinal,
                              uint32_t parent_child_count, const struct gb_layout_node *node,
                              const struct gb_layout_node *parent_node,
                              const struct gb_layout_node *grandparent_node,
                              struct gb_layout_node_spec *spec,
                              struct gb_layout_css_lengths *css_len)
{
    memset(spec, 0, sizeof(*spec));
    const struct gb_box_style *st = node->style;
    const struct gb_box_ext *ext = gb_box_style_ext(st);
    bool is_leaf = (!node->children && node->kind >= GB_VIEW_TEXT);

    if (css_len != nullptr) {
        memset(css_len, 0, sizeof(*css_len));
        /* Populate lossless CSS lengths + border + f64 weights & scroll */
        for (unsigned slot = 0; slot < GB_LAYOUT_SLOT_COUNT; ++slot) {
            struct gb_box_length len = gb_box_length_get(st, (enum gb_box_length_slot)slot);
            css_len->values[slot] = len.value;
            css_len->units[slot] = (uint8_t)map_len_unit(len.unit);
        }
        memcpy(css_len->border, ext->border, sizeof(css_len->border));
        css_len->grow_f64 = st->grow;
        css_len->shrink_f64 = st->shrink;
        css_len->has_f64_weights = true;
        css_len->scroll_f64[0] = ext->scroll[0];
        css_len->scroll_f64[1] = ext->scroll[1];
        css_len->has_f64_scroll = true;
        spec->css_len = css_len;
    }

    if (node->kind == GB_VIEW_TRIBAND) {
        spec->kind = GB_LAYOUT_KIND_BAR_TRIBAND;
        spec->axis = GB_LAYOUT_AXIS_ROW;
    } else if (node->kind == GB_VIEW_FITS) {
        spec->kind = GB_LAYOUT_KIND_VIEW_THAT_FITS;
        spec->axis = GB_LAYOUT_AXIS_ROW;
    } else if (is_leaf) {
        spec->kind =
            (node->kind == GB_VIEW_TEXT) ? GB_LAYOUT_KIND_LEAF_TEXT : GB_LAYOUT_KIND_LEAF_BOX;
        spec->axis = GB_LAYOUT_AXIS_ROW;
        if (css_len != nullptr) {
            spec->measure_f64_fn = layout_measure_f64_cb;
        } else {
            spec->measure_fn = layout_measure_sp_cb;
        }
        spec->measure_ctx = s;
        if (node->kind == GB_VIEW_TEXT && i < s->leaf_meas_cap &&
            s->leaf_meas[i].has_unconstrained &&
            s->leaf_meas[i].unconstrained.content[0].minimum <
                s->leaf_meas[i].unconstrained.content[0].preferred &&
            st->overflow != GB_BOX_ELLIPSIS && st->overflow != GB_BOX_SCROLL) {
            spec->text_wrap = true;
        }
    } else {
        spec->kind = GB_LAYOUT_KIND_CONTAINER;
        switch (node->kind) {
        case GB_VIEW_COLUMN:
            spec->axis =
                (st->overflow == GB_BOX_SCROLL) ? GB_LAYOUT_AXIS_SCROLL : GB_LAYOUT_AXIS_COL;
            if (st->overflow == GB_BOX_SCROLL)
                spec->css_flags |= (GB_LAYOUT_CSS_SCROLL_X | GB_LAYOUT_CSS_SCROLL_Y);
            break;
        case GB_VIEW_OVERLAY:
            spec->axis = GB_LAYOUT_AXIS_OVERLAY;
            break;
        case GB_VIEW_SCROLL:
            spec->axis = GB_LAYOUT_AXIS_SCROLL;
            spec->css_flags |= (GB_LAYOUT_CSS_SCROLL_X | GB_LAYOUT_CSS_SCROLL_Y);
            break;
        case GB_VIEW_GRID: {
            spec->axis = GB_LAYOUT_AXIS_GRID;
            uint32_t gc = ext->col_count ? ext->col_count : ext->grid_cols;
            spec->grid_cols = (uint8_t)(gc ? (gc > 255u ? 255u : gc) : 1u);
            break;
        }
        default:
            spec->axis =
                (st->overflow == GB_BOX_SCROLL) ? GB_LAYOUT_AXIS_SCROLL : GB_LAYOUT_AXIS_ROW;
            if (st->overflow == GB_BOX_SCROLL)
                spec->css_flags |=
                    (GB_LAYOUT_CSS_SCROLL_X | GB_LAYOUT_CSS_SCROLL_Y | GB_LAYOUT_CSS_SCROLL_ROW);
            break;
        }
    }

    /* Assign START / CENTER / END band role for direct children of BAR_TRIBAND */
    bool parent_is_triband = false;
    if (parent_node && parent_node->kind == GB_VIEW_TRIBAND) {
        parent_is_triband = true;
        if (parent_child_count == 1u)
            spec->band = GB_LAYOUT_BAND_CENTER;
        else if (parent_child_count == 2u)
            spec->band = (child_ordinal == 0u) ? GB_LAYOUT_BAND_START : GB_LAYOUT_BAND_END;
        else if (child_ordinal == 0u)
            spec->band = GB_LAYOUT_BAND_START;
        else if (child_ordinal == 1u)
            spec->band = GB_LAYOUT_BAND_CENTER;
        else
            spec->band = GB_LAYOUT_BAND_END;
    }

    spec->dir = GB_LAYOUT_DIR_LTR;
    spec->align_cross = map_align_to_layout(st->align);
    spec->justify_main = map_pack_to_layout(st->justify);
    bool uses_2d_tracks = ((st->flags & GB_BOX_WRAP) != 0) || (node->kind == GB_VIEW_GRID);
    spec->align_content =
        uses_2d_tracks ? map_pack_to_layout(st->align_content) : GB_LAYOUT_JUSTIFY_START;
    if (st->align_self != GB_BOX_ALIGN_AUTO) {
        spec->has_align_self = true;
        spec->align_self = map_align_to_layout((enum gb_flow_align)st->align_self);
    }
    spec->firewall = map_fw_to_layout(st->firewall);
    spec->visible = true;
    spec->interactive = true;
    spec->opaque = false;

    struct gb_box_length lpt = gb_box_length_get(st, GB_BOX_PADDING_TOP);
    struct gb_box_length lpr = gb_box_length_get(st, GB_BOX_PADDING_RIGHT);
    struct gb_box_length lpb = gb_box_length_get(st, GB_BOX_PADDING_BOTTOM);
    struct gb_box_length lpl = gb_box_length_get(st, GB_BOX_PADDING_LEFT);
    double pad_t = (lpt.unit == GB_BOX_PX ? lpt.value : 0.0) + ext->border[0];
    double pad_r = (lpr.unit == GB_BOX_PX ? lpr.value : 0.0) + ext->border[1];
    double pad_b = (lpb.unit == GB_BOX_PX ? lpb.value : 0.0) + ext->border[2];
    double pad_l = (lpl.unit == GB_BOX_PX ? lpl.value : 0.0) + ext->border[3];
    spec->pad_t = (int16_t)d_clamp_lpx_i32(pad_t, 0, INT16_MAX);
    spec->pad_r = (int16_t)d_clamp_lpx_i32(pad_r, 0, INT16_MAX);
    spec->pad_b = (int16_t)d_clamp_lpx_i32(pad_b, 0, INT16_MAX);
    spec->pad_l = (int16_t)d_clamp_lpx_i32(pad_l, 0, INT16_MAX);

    struct gb_box_length lmt = gb_box_length_get(st, GB_BOX_MARGIN_TOP);
    struct gb_box_length lmr = gb_box_length_get(st, GB_BOX_MARGIN_RIGHT);
    struct gb_box_length lmb = gb_box_length_get(st, GB_BOX_MARGIN_BOTTOM);
    struct gb_box_length lml = gb_box_length_get(st, GB_BOX_MARGIN_LEFT);
    spec->margin_t =
        (int16_t)d_clamp_lpx_i32(lmt.unit == GB_BOX_PX ? lmt.value : 0.0, INT16_MIN, INT16_MAX);
    spec->margin_r =
        (int16_t)d_clamp_lpx_i32(lmr.unit == GB_BOX_PX ? lmr.value : 0.0, INT16_MIN, INT16_MAX);
    spec->margin_b =
        (int16_t)d_clamp_lpx_i32(lmb.unit == GB_BOX_PX ? lmb.value : 0.0, INT16_MIN, INT16_MAX);
    spec->margin_l =
        (int16_t)d_clamp_lpx_i32(lml.unit == GB_BOX_PX ? lml.value : 0.0, INT16_MIN, INT16_MAX);

    struct gb_box_length lcg = gb_box_length_get(st, GB_BOX_COLUMN_GAP);
    struct gb_box_length lrg = gb_box_length_get(st, GB_BOX_ROW_GAP);
    int16_t cgap = (int16_t)d_clamp_lpx_i32(lcg.unit == GB_BOX_PX ? lcg.value : 0.0, 0, INT16_MAX);
    int16_t rgap = (int16_t)d_clamp_lpx_i32(lrg.unit == GB_BOX_PX ? lrg.value : 0.0, 0, INT16_MAX);
    bool col_like = (node->kind == GB_VIEW_COLUMN || node->kind == GB_VIEW_SCROLL);
    spec->gap = col_like ? rgap : cgap;
    if (uses_2d_tracks && cgap != rgap) {
        spec->col_gap = cgap;
        spec->row_gap = rgap;
        spec->css_flags |= GB_LAYOUT_CSS_SEPARATE_GAPS;
    }

    if (st->flags & GB_BOX_WRAP)
        spec->css_flags |= GB_LAYOUT_CSS_WRAP;

    bool clips = (node->kind == GB_VIEW_SCROLL || st->overflow == GB_BOX_CLIP ||
                  st->overflow == GB_BOX_SCROLL || st->overflow == GB_BOX_ELLIPSIS);
    if (clips) {
        spec->css_flags |= GB_LAYOUT_CSS_CLIP;
        if (!is_leaf && (pad_t > 0.0 || pad_r > 0.0 || pad_b > 0.0 || pad_l > 0.0))
            spec->css_flags |= GB_LAYOUT_CSS_BORDER_CLIP;
    } else if (!is_leaf) {
        spec->css_flags |= GB_LAYOUT_CSS_VISIBLE_NO_CLIP;
    }

    if (node->kind == GB_VIEW_SCROLL || st->overflow != GB_BOX_VISIBLE)
        spec->css_flags |= GB_LAYOUT_CSS_OVERFLOW_HIDDEN_MIN;
    if (st->overflow == GB_BOX_ELLIPSIS)
        spec->css_flags |= GB_LAYOUT_CSS_ELLIPSIS;
    if (spec->kind == GB_LAYOUT_KIND_CONTAINER && st->overflow == GB_BOX_ELIDE)
        spec->css_flags |= GB_LAYOUT_ELIDE_LAST_FIRST;
    if (spec->kind == GB_LAYOUT_KIND_CONTAINER &&
        (spec->axis == GB_LAYOUT_AXIS_ROW || spec->axis == GB_LAYOUT_AXIS_COL) &&
        !(spec->css_flags & (GB_LAYOUT_ELIDE_LAST_FIRST | GB_LAYOUT_CSS_WRAP)) &&
        !parent_is_triband)
        spec->css_flags |= GB_LAYOUT_CSS_FLEX_OVERFLOW;

    struct gb_box_length lw = gb_box_length_get(st, GB_BOX_WIDTH);
    struct gb_box_length lh = gb_box_length_get(st, GB_BOX_HEIGHT);
    struct gb_box_length lminw = gb_box_length_get(st, GB_BOX_MIN_WIDTH);
    struct gb_box_length lminh = gb_box_length_get(st, GB_BOX_MIN_HEIGHT);
    struct gb_box_length lmaxw = gb_box_length_get(st, GB_BOX_MAX_WIDTH);
    struct gb_box_length lmaxh = gb_box_length_get(st, GB_BOX_MAX_HEIGHT);

    if (lw.unit == GB_BOX_PX)
        spec->css_flags |= GB_LAYOUT_CSS_EXPLICIT_W;
    if (lh.unit == GB_BOX_PX)
        spec->css_flags |= GB_LAYOUT_CSS_EXPLICIT_H;
    if (lmaxw.unit == GB_BOX_PX)
        spec->css_flags |= GB_LAYOUT_CSS_EXPLICIT_MAX_W;
    if (lmaxh.unit == GB_BOX_PX)
        spec->css_flags |= GB_LAYOUT_CSS_EXPLICIT_MAX_H;

    spec->pref_w =
        (lw.unit == GB_BOX_PX) ? d_clamp_lpx_i32(lw.value, 0, GB_LAYOUT_MAX_COORD_LPX) : 0;
    spec->pref_h =
        (lh.unit == GB_BOX_PX) ? d_clamp_lpx_i32(lh.value, 0, GB_LAYOUT_MAX_COORD_LPX) : 0;
    spec->min_w =
        (lminw.unit == GB_BOX_PX) ? d_clamp_lpx_i32(lminw.value, 0, GB_LAYOUT_MAX_COORD_LPX) : 0;
    spec->min_h =
        (lminh.unit == GB_BOX_PX) ? d_clamp_lpx_i32(lminh.value, 0, GB_LAYOUT_MAX_COORD_LPX) : 0;
    spec->max_w = (lmaxw.unit == GB_BOX_PX)
                      ? d_clamp_lpx_i32(lmaxw.value, 0, GB_LAYOUT_MAX_COORD_LPX)
                      : GB_LAYOUT_UNBOUNDED_LPX;
    spec->max_h = (lmaxh.unit == GB_BOX_PX)
                      ? d_clamp_lpx_i32(lmaxh.value, 0, GB_LAYOUT_MAX_COORD_LPX)
                      : GB_LAYOUT_UNBOUNDED_LPX;

    spec->grow_weight = (float)st->grow;
    spec->shrink_weight = (float)st->shrink;
    spec->priority = (int16_t)(st->priority < INT16_MIN   ? INT16_MIN
                               : st->priority > INT16_MAX ? INT16_MAX
                                                          : st->priority);
    spec->hysteresis_lpx = (int16_t)d_clamp_lpx_i32(st->hysteresis, 0, INT16_MAX);
    spec->scroll_x_sp = d_to_sp120(ext->scroll[0]);
    spec->scroll_y_sp = d_to_sp120(ext->scroll[1]);
    spec->user_data = i;

    /* Elidable items inside BAR_TRIBAND bands or overflow=elide containers get 2 variants */
    bool parent_elides = false;
    if (parent_node) {
        bool parent_is_fits = (parent_node->kind == GB_VIEW_FITS);
        bool parent_is_triband_band =
            (grandparent_node && grandparent_node->kind == GB_VIEW_TRIBAND);
        if (!parent_is_fits &&
            (parent_node->style->overflow == GB_BOX_ELIDE || parent_is_triband_band))
            parent_elides = true;
    }
    if (parent_elides && (st->flags & GB_BOX_ELIDABLE) &&
        spec->kind != GB_LAYOUT_KIND_VIEW_THAT_FITS) {
        spec->variant_count = 2u;
        spec->variants[0] =
            (struct gb_layout_variant_step){.main_lpx = 0, .cross_lpx = 0, .visible = true};
        spec->variants[1] =
            (struct gb_layout_variant_step){.main_lpx = 0, .cross_lpx = 0, .visible = false};
    }
}

static bool layout_spec_structural_eq(const struct gb_layout_node_spec *a,
                                      const struct gb_layout_node_spec *b, bool has_css_lens)
{
    uint16_t mask = has_css_lens
                        ? (uint16_t)~(GB_LAYOUT_CSS_EXPLICIT_W | GB_LAYOUT_CSS_EXPLICIT_H |
                                      GB_LAYOUT_CSS_EXPLICIT_MAX_W | GB_LAYOUT_CSS_EXPLICIT_MAX_H)
                        : UINT16_MAX;
    if (a->kind != b->kind || a->band != b->band || a->axis != b->axis || a->dir != b->dir ||
        a->align_cross != b->align_cross || a->justify_main != b->justify_main ||
        a->firewall != b->firewall || a->grid_cols != b->grid_cols ||
        a->baseline_lpx != b->baseline_lpx || a->priority != b->priority ||
        a->hysteresis_lpx != b->hysteresis_lpx || a->variant_count != b->variant_count ||
        a->text_wrap != b->text_wrap || (a->css_flags & mask) != (b->css_flags & mask) ||
        a->has_align_self != b->has_align_self ||
        (a->has_align_self && a->align_self != b->align_self) ||
        a->align_content != b->align_content || a->row_gap != b->row_gap ||
        a->col_gap != b->col_gap || a->measure_fn != b->measure_fn ||
        a->measure_f64_fn != b->measure_f64_fn)
        return false;
    if (!has_css_lens &&
        (a->grow_weight != b->grow_weight || a->shrink_weight != b->shrink_weight ||
         a->margin_l != b->margin_l || a->margin_r != b->margin_r || a->margin_t != b->margin_t ||
         a->margin_b != b->margin_b))
        return false;
    for (uint8_t k = 0; k < a->variant_count; ++k) {
        if (a->variants[k].main_lpx != b->variants[k].main_lpx ||
            a->variants[k].cross_lpx != b->variants[k].cross_lpx ||
            a->variants[k].visible != b->variants[k].visible)
            return false;
    }
    return true;
}

static bool same_leaf_measurement(const struct layout_leaf_meas *a,
                                  const struct layout_leaf_meas *b)
{
    if (a->has_unconstrained != b->has_unconstrained)
        return false;
    if (!a->has_unconstrained)
        return true;
    return memcmp(&a->unconstrained, &b->unconstrained, sizeof(a->unconstrained)) == 0;
}

static int ensure_prev_buffers(struct gb_geometry_state *s, size_t n)
{
    if (n <= s->prev_cap)
        return 0;
    size_t cap = s->prev_cap ? s->prev_cap : n;
    while (cap < n) {
        if (cap > SIZE_MAX / 2u)
            return -EOVERFLOW;
        cap *= 2u;
    }
    size_t b_ids, b_specs, b_meas;
    if (ckd_mul(&b_ids, cap, sizeof(*s->box_to_layout)) ||
        ckd_mul(&b_specs, cap, sizeof(*s->prev_specs)) ||
        ckd_mul(&b_meas, cap, sizeof(*s->prev_leaf_meas)))
        return -EOVERFLOW;
    gb_layout_node_id *n_ids = nullptr;
    struct gb_layout_node_spec *n_specs = nullptr;
    struct layout_leaf_meas *n_meas = nullptr;
    int r = allocate(s->memory, b_ids, (void **)&n_ids);
    if (!r)
        r = allocate(s->memory, b_specs, (void **)&n_specs);
    if (!r)
        r = allocate(s->memory, b_meas, (void **)&n_meas);
    if (r) {
        release(s->memory, n_ids, b_ids);
        release(s->memory, n_specs, b_specs);
        release(s->memory, n_meas, b_meas);
        return r;
    }
    if (s->prev_count) {
        memcpy(n_ids, s->box_to_layout, s->prev_count * sizeof(*n_ids));
        memcpy(n_specs, s->prev_specs, s->prev_count * sizeof(*n_specs));
        memcpy(n_meas, s->prev_leaf_meas, s->prev_count * sizeof(*n_meas));
    }
    release(s->memory, s->box_to_layout, s->prev_cap * sizeof(*s->box_to_layout));
    release(s->memory, s->prev_specs, s->prev_cap * sizeof(*s->prev_specs));
    release(s->memory, s->prev_leaf_meas, s->prev_cap * sizeof(*s->prev_leaf_meas));
    s->box_to_layout = n_ids;
    s->prev_specs = n_specs;
    s->prev_leaf_meas = n_meas;
    s->prev_cap = cap;
    return 0;
}

static int ensure_prev_css_lens(struct gb_geometry_state *s, size_t n)
{
    if (n <= s->prev_css_cap)
        return 0;
    size_t cap = s->prev_css_cap ? s->prev_css_cap : n;
    while (cap < n) {
        if (cap > SIZE_MAX / 2u)
            return -EOVERFLOW;
        cap *= 2u;
    }
    size_t bytes;
    if (ckd_mul(&bytes, cap, sizeof(*s->prev_css_lens)))
        return -EOVERFLOW;
    void *p = nullptr;
    int r = allocate(s->memory, bytes, &p);
    if (r)
        return r;
    memset(p, 0, bytes);
    if (s->prev_count && s->prev_css_lens) {
        size_t copy_n = s->prev_count < s->prev_css_cap ? s->prev_count : s->prev_css_cap;
        memcpy(p, s->prev_css_lens, copy_n * sizeof(*s->prev_css_lens));
    }
    release(s->memory, s->prev_css_lens, s->prev_css_cap * sizeof(*s->prev_css_lens));
    s->prev_css_lens = p;
    s->prev_css_cap = cap;
    return 0;
}

static int ensure_prev_grids(struct gb_geometry_state *s, size_t need)
{
    if (need <= s->prev_grid_cap)
        return 0;
    size_t cap = s->prev_grid_cap ? s->prev_grid_cap : need;
    while (cap < need) {
        if (cap > SIZE_MAX / 2u)
            return -EOVERFLOW;
        cap *= 2u;
    }
    size_t bytes;
    if (ckd_mul(&bytes, cap, sizeof(*s->prev_grids)))
        return -EOVERFLOW;
    void *p = nullptr;
    int r = allocate(s->memory, bytes, &p);
    if (r)
        return r;
    if (s->prev_grid_count)
        memcpy(p, s->prev_grids, s->prev_grid_count * sizeof(*s->prev_grids));
    release(s->memory, s->prev_grids, s->prev_grid_cap * sizeof(*s->prev_grids));
    s->prev_grids = p;
    s->prev_grid_cap = cap;
    return 0;
}

static int ensure_leaf_meas(struct gb_geometry_state *s, size_t n)
{
    if (n <= s->leaf_meas_cap)
        return 0;
    size_t cap = s->leaf_meas_cap ? s->leaf_meas_cap : n;
    while (cap < n) {
        if (cap > SIZE_MAX / 2u)
            return -EOVERFLOW;
        cap *= 2u;
    }
    size_t bytes;
    if (ckd_mul(&bytes, cap, sizeof(*s->leaf_meas)))
        return -EOVERFLOW;
    void *p = nullptr;
    int r = allocate(s->memory, bytes, &p);
    if (r)
        return r;
    memset(p, 0, bytes);
    release(s->memory, s->leaf_meas, s->leaf_meas_cap * sizeof(*s->leaf_meas));
    s->leaf_meas = p;
    s->leaf_meas_cap = cap;
    return 0;
}

static int ensure_layout_ctx(struct gb_geometry_state *s, uint32_t min_nodes)
{
    uint32_t need = (min_nodes < 16u) ? 16u : min_nodes;
    if (s->layout && s->layout_cap >= need)
        return 0;
    uint32_t cap = s->layout_cap ? s->layout_cap : 16u;
    while (cap < need) {
        if (cap >= UINT32_C(0x001FFFFF)) {
            cap = need;
            break;
        }
        cap *= 2u;
    }
    struct gb_layout_alloc_hooks hooks = {
        .budget_bytes = s->memory->budget,
        .reclaimer = s->memory->reclaimer,
        .shared_used_bytes = &s->memory->used,
        .shared_peak_bytes = &s->memory->peak,
        .shared_budget_bytes = &s->memory->budget,
        .last_alloc_error = &s->layout_last_alloc_err,
        .flex_alloc_fn = geometry_flex_alloc_cb,
        .flex_alloc_user = s->memory,
    };
    s->layout_last_alloc_err = 0;
    struct gb_layout_ctx *fresh = gb_layout_create_with_hooks(cap, &hooks);
    if (!fresh) {
        int err = s->layout_last_alloc_err ? s->layout_last_alloc_err : -ENOMEM;
        if (err == -ENOSPC && s->layout) {
            layout_destroy_owned(s);
            s->layout_last_alloc_err = 0;
            fresh = gb_layout_create_with_hooks(cap, &hooks);
            if (!fresh)
                return s->layout_last_alloc_err ? s->layout_last_alloc_err : -ENOMEM;
        } else {
            return err;
        }
    }
    if (s->layout)
        layout_destroy_owned(s);
    s->layout = fresh;
    s->layout_cap = cap;
    s->layout_has_solved = false;
    s->layout_needs_rebuild = true;
    return 0;
}

static gb_layout_node_id follower_layout_target(const struct gb_geometry_state *s, uint64_t target,
                                                bool by_box)
{
    gb_layout_node_id id = GB_LAYOUT_NO_NODE;
    if (by_box) {
        if (target < s->prev_count)
            id = s->box_to_layout[target];
    } else {
        const struct layout_src_entry *e = src_map_find(s, target, 0);
        if (e)
            id = e->layout_id;
    }
    return id != GB_LAYOUT_NO_NODE && gb_layout_is_node_alive(s->layout, id) ? id
                                                                             : GB_LAYOUT_NO_NODE;
}

static void layout_rebind_followers_after_rebuild(struct gb_geometry_state *s)
{
    for (int32_t f = 0; (uint32_t)f < s->follower_count; ++f) {
        s->followers[f].layout_fid = -1;
        if (!s->followers[f].active)
            continue;
        gb_layout_node_id id =
            follower_layout_target(s, s->followers[f].target, s->followers[f].by_box);
        if (id != GB_LAYOUT_NO_NODE) {
            s->followers[f].layout_fid =
                gb_layout_attach_follower(s->layout, id, s->followers[f].tau_usec);
        }
    }
}

static int map_layout_solve_error(struct gb_geometry_state *s)
{
    gb_layout_node_id err_id = GB_LAYOUT_NO_NODE;
    int err = gb_layout_last_solve_error(s->layout, &err_id);
    if (err == 0)
        err = s->layout_last_alloc_err ? s->layout_last_alloc_err : -ENOMEM;
    uint64_t node_idx = UINT64_MAX;
    uint64_t node_src = UINT64_MAX;
    if (err_id != GB_LAYOUT_NO_NODE) {
        uint64_t ud = UINT64_MAX;
        if (gb_layout_get_user_data(s->layout, err_id, &ud) && ud < s->input.count) {
            node_idx = ud;
            node_src = input_source_at(&s->input, ud);
        }
    }
    s->error = (struct gb_geometry_error){err, node_idx, node_src};
    return err;
}

static void resolve_frame_viewport(struct gb_geometry_state *s, struct gb_geometry_frame *f,
                                   double req_w, double req_h)
{
    double vw = req_w, vh = req_h;
    if (!isfinite(vw) || !isfinite(vh)) {
        struct gb_layout_f64_box rb = {0};
        if (s->prev_count > 0 && gb_layout_query_f64_box(s->layout, s->box_to_layout[0], &rb) &&
            rb.visible) {
            if (!isfinite(vw))
                vw = fmax(0.0, isfinite(rb.x + rb.width) ? (rb.x + rb.width) : 0.0);
            if (!isfinite(vh))
                vh = fmax(0.0, isfinite(rb.y + rb.height) ? (rb.y + rb.height) : 0.0);
        } else {
            if (!isfinite(vw))
                vw = 0.0;
            if (!isfinite(vh))
                vh = 0.0;
        }
    }
    f->viewport[0] = vw;
    f->viewport[1] = vh;
}

static int layout_reconcile_and_solve(struct gb_geometry_state *s)
{
    size_t n = (size_t)s->input.count;
    if (n == 0 || n > UINT32_C(0x003FFFFE))
        return -EOVERFLOW;

    int r = ensure_prev_buffers(s, n);
    if (r)
        return r;
    r = src_map_ensure(s, n + s->prev_count);
    if (r)
        return r;

    struct mark scratch_mark = arena_mark(&s->scratch);
    struct gb_layout_node_spec *new_specs = nullptr;
    struct gb_layout_css_lengths *new_css_lens = nullptr;
    gb_layout_node_id *new_ids = nullptr;
    uint32_t *child_ord = nullptr;
    uint32_t *parent_seen = nullptr;
    uint32_t *dup_idx_arr = nullptr;
    uint8_t *retained = nullptr;
    uint8_t *needs_reorder = nullptr;
    uint64_t *last_old_child = nullptr;

    size_t b_specs, b_ids, b_u32, b_u64;
    if (ckd_mul(&b_specs, n, sizeof(*new_specs)) || ckd_mul(&b_ids, n, sizeof(*new_ids)) ||
        ckd_mul(&b_u32, n, sizeof(uint32_t)) || ckd_mul(&b_u64, n, sizeof(uint64_t)))
        return -EOVERFLOW;

    if ((r = arena_take(s, &s->scratch, b_specs, (void **)&new_specs)) ||
        (r = arena_take(s, &s->scratch, b_ids, (void **)&new_ids)) ||
        (r = arena_take(s, &s->scratch, b_u32, (void **)&child_ord)) ||
        (r = arena_take(s, &s->scratch, b_u32, (void **)&parent_seen)) ||
        (r = arena_take(s, &s->scratch, b_u32, (void **)&dup_idx_arr)) ||
        (r = arena_take(s, &s->scratch, n, (void **)&retained)) ||
        (r = arena_take(s, &s->scratch, n, (void **)&needs_reorder)) ||
        (r = arena_take(s, &s->scratch, b_u64, (void **)&last_old_child))) {
        arena_rewind(&s->scratch, scratch_mark);
        return r;
    }

    /* Demand-detect whether this scene's nodes require sparse CSS/Grid/f64 extended storage
     * (0 ext_state / 0 css_len allocations on standard integer-px bar/popup scenes!).
     * Note: solve-time viewport (including NAN / fractional) is handled directly by
     * gb_layout_solve_*_ex without disturbing retained node specs or firewall watermarks. */
    bool had_prev_css_lens = (s->prev_css_lens != nullptr);
    bool scene_needs_f64 = (had_prev_css_lens || s->hfw_count > 0);
    for (size_t i = 0; !scene_needs_f64 && i < n; ++i) {
        struct gb_layout_node ln;
        if (gb_layout_input_node(&s->input, i, &ln) != 0) {
            arena_rewind(&s->scratch, scratch_mark);
            return -EPROTO;
        }
        bool is_leaf = (!ln.children && ln.kind >= GB_VIEW_TEXT);
        if (node_needs_f64_ext(s, i, &ln, is_leaf))
            scene_needs_f64 = true;
    }
    if (scene_needs_f64) {
        size_t b_css;
        if (ckd_mul(&b_css, n, sizeof(*new_css_lens)) ||
            (r = arena_take(s, &s->scratch, b_css, (void **)&new_css_lens)) ||
            (r = ensure_prev_css_lens(s, n))) {
            arena_rewind(&s->scratch, scratch_mark);
            return r ? r : -EOVERFLOW;
        }
    }

    size_t grid_cnt = 0;
    for (size_t i = 0; i < n; ++i) {
        struct gb_layout_node ln, pn, gpn;
        const struct gb_layout_node *pptr = nullptr, *gpptr = nullptr;
        uint32_t ord = 0, pcnt = 0;
        if (gb_layout_input_node(&s->input, i, &ln) != 0) {
            arena_rewind(&s->scratch, scratch_mark);
            return -EPROTO;
        }
        if (ln.parent != UINT64_MAX) {
            if (gb_layout_input_node(&s->input, ln.parent, &pn) != 0) {
                arena_rewind(&s->scratch, scratch_mark);
                return -EPROTO;
            }
            pptr = &pn;
            ord = parent_seen[ln.parent]++;
            child_ord[i] = ord;
            pcnt = (uint32_t)pn.children;
            if (pn.parent != UINT64_MAX && gb_layout_input_node(&s->input, pn.parent, &gpn) == 0)
                gpptr = &gpn;
        }
        layout_build_spec(s, i, ord, pcnt, &ln, pptr, gpptr, &new_specs[i],
                          new_css_lens ? &new_css_lens[i] : nullptr);
        if (ln.kind == GB_VIEW_GRID)
            ++grid_cnt;
        new_ids[i] = GB_LAYOUT_NO_NODE;
    }

    /* Sparse grid track descriptors (0 bytes allocated for non-grid scenes) */
    struct layout_grid_saved *new_grids = nullptr;
    if (grid_cnt > 0) {
        size_t b_grids;
        if (ckd_mul(&b_grids, grid_cnt, sizeof(*new_grids)) ||
            (r = arena_take(s, &s->scratch, b_grids, (void **)&new_grids))) {
            arena_rewind(&s->scratch, scratch_mark);
            return r ? r : -EOVERFLOW;
        }
        size_t gi = 0;
        for (size_t i = 0; i < n; ++i) {
            struct gb_layout_node ln;
            gb_layout_input_node(&s->input, i, &ln);
            if (ln.kind == GB_VIEW_GRID) {
                new_grids[gi].box_idx = i;
                build_grid_tracks(gb_box_style_ext(ln.style), &new_grids[gi].tracks);
                new_specs[i].grid_tracks = &new_grids[gi].tracks;
                ++gi;
            }
        }
        r = ensure_prev_grids(s, grid_cnt);
        if (r) {
            arena_rewind(&s->scratch, scratch_mark);
            return r;
        }
    }

    /* Compute per-node dup_idx for identical source_ids within this revision */
    {
        size_t dcap = 16u;
        while (dcap * 6u < (n + 4u) * 10u)
            dcap *= 2u;
        struct dup_slot {
            uint64_t src;
            uint32_t cnt;
            uint8_t used;
        } *dtab = nullptr;
        size_t dbytes;
        if (ckd_mul(&dbytes, dcap, sizeof(*dtab)) ||
            (r = arena_take(s, &s->scratch, dbytes, (void **)&dtab))) {
            arena_rewind(&s->scratch, scratch_mark);
            return r ? r : -EOVERFLOW;
        }
        size_t dmask = dcap - 1u;
        for (size_t i = 0; i < n; ++i) {
            uint64_t src = input_source_at(&s->input, i);
            size_t pos = (size_t)hash_source_key(src, 0u) & dmask;
            while (dtab[pos].used && dtab[pos].src != src)
                pos = (pos + 1u) & dmask;
            if (!dtab[pos].used) {
                dtab[pos].used = 1u;
                dtab[pos].src = src;
                dtab[pos].cnt = 1u;
                dup_idx_arr[i] = 0u;
            } else {
                dup_idx_arr[i] = dtab[pos].cnt++;
            }
        }
    }

    bool do_live_reconcile = (s->layout != nullptr && s->layout_has_solved &&
                              !s->layout_needs_rebuild && s->prev_count > 0 && n <= s->layout_cap);
    if (do_live_reconcile) {
        uint64_t root_src = input_source_at(&s->input, 0);
        struct layout_src_entry *re = src_map_find(s, root_src, dup_idx_arr[0]);
        bool grid_ok = true;
        if (new_specs[0].grid_tracks != nullptr) {
            const struct gb_layout_grid_tracks *pg = find_prev_grid(s, 0);
            grid_ok = (pg != nullptr && memcmp(pg, new_specs[0].grid_tracks, sizeof(*pg)) == 0);
        }
        if (!re || re->box_idx != 0 || !gb_layout_is_node_alive(s->layout, re->layout_id) ||
            !layout_spec_structural_eq(&s->prev_specs[0], &new_specs[0], new_css_lens != nullptr) ||
            !grid_ok) {
            do_live_reconcile = false;
        }
    }

    if (!do_live_reconcile) {
        r = ensure_layout_ctx(s, (uint32_t)n);
        if (r) {
            arena_rewind(&s->scratch, scratch_mark);
            return r;
        }
        s->layout_reconciled_in_pass = true;
        gb_layout_reset(s->layout);
        for (int32_t f = 0; (uint32_t)f < s->follower_count; ++f)
            s->followers[f].layout_fid = -1;
        src_map_clear(s);
        ++s->reconcile_gen;
        s->layout_last_alloc_err = 0;
        for (size_t i = 0; i < n; ++i) {
            struct gb_layout_node ln;
            gb_layout_input_node(&s->input, i, &ln);
            gb_layout_node_id pid =
                (ln.parent == UINT64_MAX) ? GB_LAYOUT_NO_NODE : new_ids[ln.parent];
            gb_layout_node_id aid = gb_layout_add_node(s->layout, pid, &new_specs[i]);
            if (aid == GB_LAYOUT_NO_NODE) {
                int err = s->layout_last_alloc_err ? s->layout_last_alloc_err : -ENOMEM;
                s->layout_has_solved = false;
                s->layout_needs_rebuild = true;
                arena_rewind(&s->scratch, scratch_mark);
                return err;
            }
            new_ids[i] = aid;
            struct layout_src_entry *e =
                src_map_upsert(s, input_source_at(&s->input, i), dup_idx_arr[i]);
            e->layout_id = aid;
            e->box_idx = i;
            e->gen = s->reconcile_gen;
        }
        memcpy(s->box_to_layout, new_ids, n * sizeof(*new_ids));
        memcpy(s->prev_specs, new_specs, n * sizeof(*new_specs));
        if (new_css_lens && s->prev_css_lens)
            memcpy(s->prev_css_lens, new_css_lens, n * sizeof(*new_css_lens));
        for (size_t i = 0; i < n; ++i) {
            struct gb_layout_node ln;
            gb_layout_input_node(&s->input, i, &ln);
            s->prev_specs[i].user_data =
                (ln.parent == UINT64_MAX) ? GB_LAYOUT_NO_NODE : new_ids[ln.parent];
            s->prev_specs[i].css_len = nullptr;
            s->prev_specs[i].grid_tracks = nullptr;
        }
        memcpy(s->prev_leaf_meas, s->leaf_meas, n * sizeof(*s->prev_leaf_meas));
        s->prev_count = n;
        if (grid_cnt > 0)
            memcpy(s->prev_grids, new_grids, grid_cnt * sizeof(*new_grids));
        s->prev_grid_count = grid_cnt;

        s->layout_last_alloc_err = 0;
        if (!gb_layout_solve_cold_ex(s->layout, s->req_viewport[0], s->req_viewport[1],
                                     s->req_scale) ||
            s->layout_last_alloc_err != 0) {
            int err = map_layout_solve_error(s);
            s->layout_has_solved = false;
            s->layout_needs_rebuild = true;
            arena_rewind(&s->scratch, scratch_mark);
            return err;
        }
        resolve_frame_viewport(s, s->candidate, s->req_viewport[0], s->req_viewport[1]);
        s->layout_has_solved = true;
        s->layout_needs_rebuild = false;
        if (s->follower_count && !gb_layout_reserve_followers(s->layout, s->follower_count)) {
            s->layout_needs_rebuild = true;
            arena_rewind(&s->scratch, scratch_mark);
            return s->layout_last_alloc_err ? s->layout_last_alloc_err : -ENOSPC;
        }
        layout_rebind_followers_after_rebuild(s);
        arena_rewind(&s->scratch, scratch_mark);
        return 0;
    }

    /* Live cross-revision reconciliation path: preserve sibling firewall watermarks,
     * hysteresis variants, knot plans, and active followers across ALL scenes! */
    ++s->reconcile_gen;
    for (size_t i = 0; i < n; ++i)
        last_old_child[i] = 0;

    /* Pass A: mark retained nodes in preorder */
    for (size_t i = 0; i < n; ++i) {
        uint64_t src = input_source_at(&s->input, i);
        struct gb_layout_node ln;
        gb_layout_input_node(&s->input, i, &ln);
        struct layout_src_entry *e = src_map_find(s, src, dup_idx_arr[i]);
        if (e && e->box_idx < s->prev_count && gb_layout_is_node_alive(s->layout, e->layout_id) &&
            layout_spec_structural_eq(&s->prev_specs[e->box_idx], &new_specs[i],
                                      new_css_lens != nullptr)) {
            bool grid_ok = true;
            if (new_specs[i].grid_tracks != nullptr) {
                const struct gb_layout_grid_tracks *pg = find_prev_grid(s, e->box_idx);
                grid_ok = (pg != nullptr && memcmp(pg, new_specs[i].grid_tracks, sizeof(*pg)) == 0);
            }
            bool parent_ok =
                grid_ok &&
                ((i == 0) || (retained[ln.parent] && e->gen != s->reconcile_gen &&
                              s->prev_specs[e->box_idx].user_data == new_ids[ln.parent]));
            if (parent_ok) {
                retained[i] = 1u;
                new_ids[i] = e->layout_id;
                e->gen = s->reconcile_gen;
                if (i > 0) {
                    if (e->box_idx + 1u <= last_old_child[ln.parent])
                        needs_reorder[ln.parent] = 1u;
                    else
                        last_old_child[ln.parent] = e->box_idx + 1u;
                }
            }
        }
    }

    /* Pass B: remove stale/unretained nodes */
    s->layout_reconciled_in_pass = true;
    for (size_t k = 0; k < s->src_map_cap; ++k) {
        struct layout_src_entry *e = &s->src_map[k];
        if (e->state != 1u || e->gen == s->reconcile_gen)
            continue;
        if (gb_layout_is_node_alive(s->layout, e->layout_id))
            (void)gb_layout_remove_node(s->layout, e->layout_id);
        e->state = 2u;
        e->layout_id = GB_LAYOUT_NO_NODE;
        --s->src_map_live;
    }

    /* Pass C: update retained nodes in-place and insert newly added/changed nodes in preorder */
    s->layout_last_alloc_err = 0;
    for (size_t i = 0; i < n; ++i) {
        struct gb_layout_node ln;
        gb_layout_input_node(&s->input, i, &ln);
        if (retained[i]) {
            struct layout_src_entry *e =
                src_map_find(s, input_source_at(&s->input, i), dup_idx_arr[i]);
            uint64_t old_idx = e->box_idx;
            const struct gb_layout_node_spec *os = &s->prev_specs[old_idx];
            const struct gb_layout_node_spec *ns = &new_specs[i];
            gb_layout_node_id aid = new_ids[i];
            bool is_meas_leaf = (ns->measure_f64_fn != nullptr || ns->measure_fn != nullptr);
            bool need_re_measure = false;

            bool ok = gb_layout_set_user_data(s->layout, aid, i);
            bool bounds_changed =
                (os->min_w != ns->min_w || os->max_w != ns->max_w || os->min_h != ns->min_h ||
                 os->max_h != ns->max_h ||
                 (os->pref_w != ns->pref_w && (ns->pref_w == 0 || is_meas_leaf)) ||
                 (os->pref_h != ns->pref_h && (ns->pref_h == 0 || is_meas_leaf)));
            if (ok && bounds_changed) {
                ok = gb_layout_set_bounds_lpx(s->layout, aid, ns->min_w, ns->pref_w, ns->max_w,
                                              ns->min_h, ns->pref_h, ns->max_h);
                if (is_meas_leaf)
                    need_re_measure = true;
            } else if (ok) {
                if (os->pref_w != ns->pref_w)
                    ok = gb_layout_set_pref_width_lpx(s->layout, aid, ns->pref_w, false);
                if (ok && os->pref_h != ns->pref_h)
                    ok = gb_layout_set_pref_height_lpx(s->layout, aid, ns->pref_h);
            }
            bool spacings_changed =
                (os->pad_l != ns->pad_l || os->pad_r != ns->pad_r || os->pad_t != ns->pad_t ||
                 os->pad_b != ns->pad_b || os->gap != ns->gap);
            if (ok && spacings_changed) {
                if (is_meas_leaf)
                    need_re_measure = true;
                else
                    ok = gb_layout_set_spacings(s->layout, aid, ns->pad_l, ns->pad_r, ns->pad_t,
                                                ns->pad_b, ns->gap);
            }
            if (ok && os->visible != ns->visible)
                ok = gb_layout_set_visible(s->layout, aid, ns->visible);
            bool scroll_changed =
                (os->scroll_x_sp != ns->scroll_x_sp || os->scroll_y_sp != ns->scroll_y_sp);
            if (ok && scroll_changed)
                ok = gb_layout_set_scroll_sp120(s->layout, aid, ns->scroll_x_sp, ns->scroll_y_sp);
            if (ok && new_css_lens && s->prev_css_lens &&
                (!had_prev_css_lens || bounds_changed || spacings_changed || scroll_changed ||
                 os->css_flags != ns->css_flags ||
                 memcmp(&s->prev_css_lens[old_idx], &new_css_lens[i], sizeof(new_css_lens[i])) !=
                     0)) {
                ok = gb_layout_set_css_lengths(s->layout, aid, &new_css_lens[i], ns->css_flags);
            }
            if (ok && (need_re_measure ||
                       !same_leaf_measurement(&s->prev_leaf_meas[old_idx], &s->leaf_meas[i])))
                ok = gb_layout_invalidate_measure(s->layout, aid);
            if (!ok || s->layout_last_alloc_err != 0) {
                int err = s->layout_last_alloc_err ? s->layout_last_alloc_err : -ENOMEM;
                s->layout_has_solved = false;
                s->layout_needs_rebuild = true;
                arena_rewind(&s->scratch, scratch_mark);
                return err;
            }
            e->box_idx = i;
        } else {
            gb_layout_node_id pid =
                (ln.parent == UINT64_MAX) ? GB_LAYOUT_NO_NODE : new_ids[ln.parent];
            gb_layout_node_id aid =
                gb_layout_insert_child(s->layout, pid, UINT32_MAX, &new_specs[i]);
            if (aid == GB_LAYOUT_NO_NODE || s->layout_last_alloc_err != 0) {
                int err = s->layout_last_alloc_err ? s->layout_last_alloc_err : -ENOMEM;
                s->layout_has_solved = false;
                s->layout_needs_rebuild = true;
                arena_rewind(&s->scratch, scratch_mark);
                return err;
            }
            new_ids[i] = aid;
            if (ln.parent != UINT64_MAX && retained[ln.parent])
                needs_reorder[ln.parent] = 1u;
            struct layout_src_entry *e =
                src_map_upsert(s, input_source_at(&s->input, i), dup_idx_arr[i]);
            e->layout_id = aid;
            e->box_idx = i;
            e->gen = s->reconcile_gen;
        }
    }

    /* Pass D: reorder children of any retained parent whose child order changed */
    for (size_t i = 0; i < n; ++i) {
        if (!needs_reorder[i])
            continue;
        struct gb_layout_node pn;
        gb_layout_input_node(&s->input, i, &pn);
        if (pn.children <= 1u)
            continue;
        struct mark rmark = arena_mark(&s->scratch);
        gb_layout_node_id *order = nullptr;
        size_t obytes;
        if (ckd_mul(&obytes, (size_t)pn.children, sizeof(*order)) ||
            (r = arena_take(s, &s->scratch, obytes, (void **)&order))) {
            s->layout_has_solved = false;
            s->layout_needs_rebuild = true;
            arena_rewind(&s->scratch, scratch_mark);
            return r ? r : -EOVERFLOW;
        }
        struct gb_layout_children cur;
        gb_layout_input_children(&s->input, i, &pn, &cur);
        uint32_t k = 0;
        uint64_t ch;
        while ((ch = gb_layout_input_next(&s->input, &cur)) != UINT64_MAX)
            order[k++] = new_ids[ch];
        if (!gb_layout_reorder_children(s->layout, new_ids[i], order, k) ||
            s->layout_last_alloc_err != 0) {
            int err = s->layout_last_alloc_err ? s->layout_last_alloc_err : -ENOMEM;
            s->layout_has_solved = false;
            s->layout_needs_rebuild = true;
            arena_rewind(&s->scratch, scratch_mark);
            return err;
        }
        arena_rewind(&s->scratch, rmark);
    }

    memcpy(s->box_to_layout, new_ids, n * sizeof(*new_ids));
    memcpy(s->prev_specs, new_specs, n * sizeof(*new_specs));
    if (new_css_lens && s->prev_css_lens)
        memcpy(s->prev_css_lens, new_css_lens, n * sizeof(*new_css_lens));
    for (size_t i = 0; i < n; ++i) {
        struct gb_layout_node ln;
        gb_layout_input_node(&s->input, i, &ln);
        s->prev_specs[i].user_data =
            (ln.parent == UINT64_MAX) ? GB_LAYOUT_NO_NODE : new_ids[ln.parent];
        s->prev_specs[i].css_len = nullptr;
        s->prev_specs[i].grid_tracks = nullptr;
    }
    memcpy(s->prev_leaf_meas, s->leaf_meas, n * sizeof(*s->prev_leaf_meas));
    s->prev_count = n;
    if (grid_cnt > 0)
        memcpy(s->prev_grids, new_grids, grid_cnt * sizeof(*new_grids));
    s->prev_grid_count = grid_cnt;

    s->layout_last_alloc_err = 0;
    if (!gb_layout_solve_incremental_ex(s->layout, s->req_viewport[0], s->req_viewport[1],
                                        s->req_scale) ||
        s->layout_last_alloc_err != 0) {
        int err = map_layout_solve_error(s);
        s->layout_has_solved = false;
        s->layout_needs_rebuild = true;
        arena_rewind(&s->scratch, scratch_mark);
        return err;
    }
    resolve_frame_viewport(s, s->candidate, s->req_viewport[0], s->req_viewport[1]);

    for (int32_t f = 0; (uint32_t)f < s->follower_count; ++f) {
        if (!s->followers[f].active)
            continue;
        gb_layout_node_id id =
            follower_layout_target(s, s->followers[f].target, s->followers[f].by_box);
        if (id != GB_LAYOUT_NO_NODE) {
            if (s->followers[f].layout_fid >= 0) {
                if (!gb_layout_retach_follower(s->layout, s->followers[f].layout_fid, id)) {
                    (void)gb_layout_detach_follower(s->layout, s->followers[f].layout_fid);
                    s->followers[f].layout_fid =
                        gb_layout_attach_follower(s->layout, id, s->followers[f].tau_usec);
                }
            } else {
                s->followers[f].layout_fid =
                    gb_layout_attach_follower(s->layout, id, s->followers[f].tau_usec);
            }
        } else if (s->followers[f].layout_fid >= 0) {
            (void)gb_layout_detach_follower(s->layout, s->followers[f].layout_fid);
            s->followers[f].layout_fid = -1;
        }
    }
    arena_rewind(&s->scratch, scratch_mark);
    return 0;
}

/* ========================================================================== *
 * Frame Creation & Materialization                                           *
 * ========================================================================== */

void gb_geometry_frame_acquire(struct gb_geometry_frame *f)
{
    if (f) {
        if (f->references == SIZE_MAX)
            abort();
        ++f->references;
    }
}

void gb_geometry_frame_release(struct gb_geometry_frame *f)
{
    if (!f || --f->references)
        return;
    struct memory *m = f->memory;
    f->input.release(f->input.owner);
    frame_release_phys(f);
    release(m, f->boxes, (size_t)f->input.count * sizeof(*f->boxes));
    release(m, f->padding, f->padding_capacity * sizeof(*f->padding));
    release(m, f->scrolls, f->scroll_capacity * sizeof(*f->scrolls));
    release(m, f, sizeof(*f));
    memory_release(m);
}

static int frame_create_for(struct gb_geometry_state *s, const struct gb_layout_input *in,
                            gb_raster_scale scale)
{
    size_t bytes;
    if (ckd_mul(&bytes, in->count, sizeof(struct gb_geometry_record)))
        return -EOVERFLOW;
    struct gb_geometry_frame *f;
    int r = allocate(s->memory, sizeof(*f), (void **)&f);
    if (r)
        return r;
    *f = (struct gb_geometry_frame){
        .memory = s->memory, .input = *in, .references = 1, .scale = scale};
    memory_acquire(f->memory);
    f->input.acquire(f->input.owner);
    r = allocate(s->memory, bytes, (void **)&f->boxes);
    if (r) {
        gb_geometry_frame_release(f);
        return r;
    }
    memset(f->boxes, 0, bytes);
    s->candidate = f;
    return 0;
}

static int frame_create(struct gb_geometry_state *s, gb_raster_scale scale)
{
    return frame_create_for(s, &s->input, scale);
}

static int append_padding(struct gb_geometry_frame *f, const double padding[4], uint64_t *meta)
{
    bool any = false;
    for (unsigned i = 0; i < 4; ++i)
        any |= padding[i] != 0;
    *meta = 0;
    if (!any)
        return 0;
    if (f->padding_count == f->padding_capacity) {
        size_t next = f->padding_capacity && f->padding_capacity <= SIZE_MAX / 2
                          ? f->padding_capacity * 2
                          : 8;
        if (next <= f->padding_count)
            return -EOVERFLOW;
        size_t bytes;
        if (ckd_mul(&bytes, next, sizeof(*f->padding)))
            return -EOVERFLOW;
        if (bytes > f->memory->budget - f->memory->used) {
            next = f->padding_count + 1;
            if (ckd_mul(&bytes, next, sizeof(*f->padding)))
                return -EOVERFLOW;
        }
        void *p;
        int r = allocate(f->memory, bytes, &p);
        if (r)
            return r;
        if (f->padding_count)
            memcpy(p, f->padding, f->padding_count * sizeof(*f->padding));
        release(f->memory, f->padding, f->padding_capacity * sizeof(*f->padding));
        f->padding = p;
        f->padding_capacity = next;
    }
    memcpy(f->padding[f->padding_count++], padding, sizeof(*f->padding));
    *meta = (uint64_t)f->padding_count << 1;
    return 0;
}

static int append_scroll(struct gb_geometry_frame *f, uint64_t node, uint32_t axes,
                         const double scroll_max[2])
{
    if (!axes)
        return 0;
    if (f->scroll_count == f->scroll_capacity) {
        size_t next =
            f->scroll_capacity && f->scroll_capacity <= SIZE_MAX / 2 ? f->scroll_capacity * 2 : 4;
        if (next <= f->scroll_count)
            return -EOVERFLOW;
        size_t bytes;
        if (ckd_mul(&bytes, next, sizeof(*f->scrolls)))
            return -EOVERFLOW;
        if (bytes > f->memory->budget - f->memory->used) {
            next = f->scroll_count + 1;
            if (ckd_mul(&bytes, next, sizeof(*f->scrolls)))
                return -EOVERFLOW;
        }
        void *p;
        int r = allocate(f->memory, bytes, &p);
        if (r)
            return r;
        if (f->scroll_count)
            memcpy(p, f->scrolls, f->scroll_count * sizeof(*f->scrolls));
        release(f->memory, f->scrolls, f->scroll_capacity * sizeof(*f->scrolls));
        f->scrolls = p;
        f->scroll_capacity = next;
    }
    f->scrolls[f->scroll_count++] = (struct gb_geometry_scroll){
        .node = node, .max_x = scroll_max[0], .max_y = scroll_max[1], .axes = axes};
    return 0;
}

static int layout_materialize_frame(struct gb_geometry_state *s, struct gb_geometry_frame *f)
{
    size_t n = (size_t)f->input.count;
    int r = frame_alloc_phys(f);
    if (r)
        return r;

    size_t dmg_n = gb_layout_read_damage_rects(s->layout, nullptr, 0u);
    if (dmg_n > 0u) {
        size_t dbytes;
        if (ckd_mul(&dbytes, dmg_n, sizeof(*f->damage)))
            return -EOVERFLOW;
        r = allocate(f->memory, dbytes, (void **)&f->damage);
        if (r)
            return r;
        f->damage_count = gb_layout_read_damage_rects(s->layout, f->damage, dmg_n);
    }

    for (size_t i = 0; i < n; ++i) {
        gb_layout_node_id aid = s->box_to_layout[i];
        struct gb_layout_node_out out = {0};
        struct gb_layout_log_box lb = {0};
        struct gb_layout_f64_box fb = {0};
        (void)gb_layout_query_node(s->layout, aid, &out);
        (void)gb_layout_query_log_box(s->layout, aid, &lb);
        (void)gb_layout_query_f64_box(s->layout, aid, &fb);
        f->phys[i] = out.phys;
        f->clip[i] = out.clip;
        f->sp120[i] = lb;
        f->active_variant[i] = out.active_variant;

        if (!out.visible || !fb.visible) {
            f->boxes[i] = (struct gb_geometry_record){0, 0, 0, 0, GB_GEOMETRY_HIDDEN};
            f->baseline_py[i] = INT32_MIN;
            continue;
        }
        struct gb_geometry_record *rec = &f->boxes[i];
        rec->x = fb.x;
        rec->y = fb.y;
        rec->width = fb.width;
        rec->height = fb.height;

        struct gb_layout_node ln;
        r = gb_layout_input_node(&f->input, i, &ln);
        if (r)
            return r;
        if (!s->prev_css_lens && !ln.children && ln.kind >= GB_VIEW_TEXT) {
            const struct gb_box_style *st = ln.style;
            const struct gb_box_ext *ext = gb_box_style_ext(st);
            struct gb_box_length lpt = gb_box_length_get(st, GB_BOX_PADDING_TOP);
            struct gb_box_length lpr = gb_box_length_get(st, GB_BOX_PADDING_RIGHT);
            struct gb_box_length lpb = gb_box_length_get(st, GB_BOX_PADDING_BOTTOM);
            struct gb_box_length lpl = gb_box_length_get(st, GB_BOX_PADDING_LEFT);
            fb.padding[0] = (lpt.unit == GB_BOX_PX ? lpt.value : 0.0) + ext->border[0];
            fb.padding[1] = (lpr.unit == GB_BOX_PX ? lpr.value : 0.0) + ext->border[1];
            fb.padding[2] = (lpb.unit == GB_BOX_PX ? lpb.value : 0.0) + ext->border[2];
            fb.padding[3] = (lpl.unit == GB_BOX_PX ? lpl.value : 0.0) + ext->border[3];
        }
        r = append_padding(f, fb.padding, &rec->meta);
        if (r)
            return r;

        if (fb.has_baseline && isfinite(fb.y + fb.baseline_y)) {
            f->baseline_py[i] = snap_sp120_scale(d_to_sp120(fb.y + fb.baseline_y), f->scale);
        } else {
            f->baseline_py[i] = INT32_MIN;
        }

        if (ln.kind == GB_VIEW_SCROLL || ln.style->overflow == GB_BOX_SCROLL) {
            double smax[2] = {0.0, 0.0};
            (void)gb_layout_query_scroll_f64(s->layout, aid, smax);
            r = append_scroll(f, i, GB_SCROLL_AXIS_X | GB_SCROLL_AXIS_Y, smax);
            if (r)
                return r;
        }
    }

    for (size_t i = 0; i < n; ++i) {
        if (f->boxes[i].meta & GB_GEOMETRY_HIDDEN)
            continue;
        struct gb_layout_node ln;
        if (gb_layout_input_node(&f->input, i, &ln) == 0 && ln.kind == GB_VIEW_FITS &&
            ln.children > 0) {
            struct gb_layout_children cur;
            gb_layout_input_children(&f->input, i, &ln, &cur);
            uint8_t ord = 0;
            uint64_t ch;
            while ((ch = gb_layout_input_next(&f->input, &cur)) != UINT64_MAX) {
                if (!(f->boxes[ch].meta & GB_GEOMETRY_HIDDEN)) {
                    f->active_variant[i] = ord;
                    break;
                }
                if (ord < UINT8_MAX)
                    ++ord;
            }
        }
    }

    s->last_layout_stats = gb_layout_last_frame_stats(s->layout);
    f->has_phys = true;
    f->damage_valid = true;
    return 0;
}

static int layout_step(struct gb_geometry_state *s)
{
    switch (s->layout_phase) {
    case LAYOUT_PHASE_VALIDATE: {
        for (uint64_t i = 0; i < s->input.count; ++i) {
            struct gb_layout_node ln;
            int r = gb_layout_input_node(&s->input, i, &ln);
            if (r) {
                s->error = (struct gb_geometry_error){r, i, UINT64_MAX};
                return r;
            }
            if ((i > 0 && ln.kind == GB_VIEW_POPUP) || ln.kind > GB_VIEW_PROVIDER) {
                s->error = (struct gb_geometry_error){-ENOTSUP, i, ln.source};
                return -ENOTSUP;
            }
            if (ln.kind == GB_VIEW_TRIBAND && ln.children > 3u) {
                s->error = (struct gb_geometry_error){-EINVAL, i, ln.source};
                return -EINVAL;
            }
        }
        s->layout_phase = LAYOUT_PHASE_MEASURE;
        return 0;
    }
    case LAYOUT_PHASE_MEASURE: {
        while (s->layout_meas_cursor < s->input.count) {
            uint64_t idx = s->layout_meas_cursor;
            struct gb_layout_node ln;
            int r = gb_layout_input_node(&s->input, idx, &ln);
            if (r) {
                s->error = (struct gb_geometry_error){r, idx, UINT64_MAX};
                return r;
            }
            if (!ln.children && ln.kind >= GB_VIEW_TEXT && !s->leaf_meas[idx].has_unconstrained) {
                if (s->serial == UINT64_MAX)
                    return -EOVERFLOW;
                s->pending =
                    (struct gb_geometry_query){s, ++s->serial, idx, ln.source, HUGE_VAL, HUGE_VAL};
                s->waiting = true;
                if (s->queries != UINT64_MAX)
                    ++s->queries;
                return 0;
            }
            ++s->layout_meas_cursor;
        }
        s->layout_phase = LAYOUT_PHASE_RECONCILE_SOLVE;
        return 0;
    }
    case LAYOUT_PHASE_RECONCILE_SOLVE: {
        s->hfw_pending_count = 0;
        s->hfw_pending_at = 0;
        int r = layout_reconcile_and_solve(s);
        if (r)
            return r;
        if (s->hfw_pending_count > 0 && s->hfw_rounds < 8u) {
            ++s->hfw_rounds;
            s->layout_phase = LAYOUT_PHASE_HFW_QUERY;
            return 0;
        }
        s->layout_phase = LAYOUT_PHASE_MATERIALIZE;
        return 0;
    }
    case LAYOUT_PHASE_HFW_QUERY: {
        if (s->hfw_pending_at < s->hfw_pending_count) {
            struct layout_hfw_req req = s->hfw_pending[s->hfw_pending_at];
            struct gb_layout_node ln;
            int r = gb_layout_input_node(&s->input, req.node, &ln);
            if (r)
                return r;
            if (s->serial == UINT64_MAX)
                return -EOVERFLOW;
            s->pending = (struct gb_geometry_query){s,         ++s->serial, req.node,
                                                    ln.source, req.avail_w, HUGE_VAL};
            s->waiting = true;
            if (s->queries != UINT64_MAX)
                ++s->queries;
            return 0;
        }
        /* Invalidate affected leaves and their ancestor chains so Sweep 2 re-evaluates HFW
         * without disturbing unrelated sibling firewall watermarks or hysteresis ratchets. */
        for (size_t k = 0; k < s->hfw_pending_count; ++k) {
            uint64_t nid = s->hfw_pending[k].node;
            while (nid < s->prev_count) {
                gb_layout_invalidate_measure(s->layout, s->box_to_layout[nid]);
                struct gb_layout_node ln;
                if (gb_layout_input_node(&s->input, nid, &ln) != 0 || ln.parent == UINT64_MAX)
                    break;
                nid = ln.parent;
            }
        }
        s->hfw_pending_count = 0;
        s->hfw_pending_at = 0;
        s->layout_last_alloc_err = 0;
        if (!gb_layout_solve_incremental_ex(s->layout, s->req_viewport[0], s->req_viewport[1],
                                            s->req_scale) ||
            s->layout_last_alloc_err != 0) {
            int err = map_layout_solve_error(s);
            s->layout_has_solved = false;
            s->layout_needs_rebuild = true;
            return err;
        }
        resolve_frame_viewport(s, s->candidate, s->req_viewport[0], s->req_viewport[1]);
        if (s->hfw_pending_count > 0 && s->hfw_rounds < 8u) {
            ++s->hfw_rounds;
            return 0;
        }
        s->layout_phase = LAYOUT_PHASE_MATERIALIZE;
        return 0;
    }
    case LAYOUT_PHASE_MATERIALIZE: {
        int r = layout_materialize_frame(s, s->candidate);
        if (r)
            return r;
        struct gb_geometry_frame *old = s->current;
        s->current = s->candidate;
        s->candidate = nullptr;
        s->busy = false;
        s->layout_reconciled_in_pass = s->input_changed_in_pass = false;
        gb_geometry_frame_release(old);
        return 2;
    }
    }
    return -EPROTO;
}

/* ========================================================================== *
 * Public Geometry Lifecycle, Coroutine & Patch APIs                          *
 * ========================================================================== */

int gb_geometry_state_create(struct gb_geometry_state **out, const struct gb_layout_input *input,
                             size_t budget)
{
    if (!out || !input || !input->count || !input->sources || !input->parents || !input->offsets ||
        (!input->children && (input->implicit || input->count > 1)) || !input->profiles ||
        !input->kinds || !input->owner || !input->style || !input->acquire || !input->release)
        return -EINVAL;
    if (budget < sizeof(struct gb_geometry_state) + sizeof(struct memory))
        return -ENOSPC;
    struct memory *m = malloc(sizeof(*m));
    if (!m)
        return -ENOMEM;
    *m = (struct memory){.references = 1, .used = sizeof(*m), .budget = budget, .peak = sizeof(*m)};
    struct gb_geometry_state *s;
    int r = allocate(m, sizeof(*s), (void **)&s);
    if (r) {
        memory_release(m);
        return r;
    }
    *s = (struct gb_geometry_state){.memory = m, .input = *input, .follower_free = UINT32_MAX};
    s->input.acquire(s->input.owner);
    *out = s;
    return 0;
}

int gb_geometry_begin(struct gb_geometry_state *s, const struct gb_layout_input *new_input,
                      double width, double height, gb_raster_scale scale)
{
    if (!s || !gb_scale_canonical(scale))
        return -EINVAL;
    if ((!isnan(width) && (!isfinite(width) || width < 0)) ||
        (!isnan(height) && (!isfinite(height) || height < 0)))
        return -EINVAL;
    if (s->busy)
        return -EBUSY;
    if (new_input) {
        if (!new_input->count || !new_input->sources || !new_input->parents ||
            !new_input->offsets ||
            (!new_input->children && (new_input->implicit || new_input->count > 1)) ||
            !new_input->profiles || !new_input->kinds || !new_input->owner || !new_input->style ||
            !new_input->acquire || !new_input->release)
            return -EINVAL;
    }

    const struct gb_layout_input *eff_in = new_input ? new_input : &s->input;
    /* Pre-check hard structural contract violations that must fail synchronously at begin */
    for (uint64_t i = 0; i < eff_in->count; ++i) {
        struct gb_layout_node ln;
        if (gb_layout_input_node(eff_in, i, &ln) != 0)
            break;
        if (ln.kind == GB_VIEW_TRIBAND && ln.children > 3u) {
            s->error = (struct gb_geometry_error){-EINVAL, i, ln.source};
            return -EINVAL;
        }
    }

    /* Stage all pre-busy allocations BEFORE mutating s->input or retained layout state,
     * so OOM / -ENOSPC leaves prior committed frames and retained state completely intact. */
    s->memory->peak = s->memory->used;
    int r = frame_create_for(s, eff_in, scale);
    if (r == -ENOSPC) {
        arena_clear(s->memory, &s->scratch);
        r = frame_create_for(s, eff_in, scale);
    }
    if (r) {
        s->error.error = r;
        return r;
    }

    r = ensure_leaf_meas(s, (size_t)eff_in->count);
    if (r == -ENOSPC) {
        arena_clear(s->memory, &s->scratch);
        r = ensure_leaf_meas(s, (size_t)eff_in->count);
    }
    if (r) {
        gb_geometry_frame_release(s->candidate);
        s->candidate = nullptr;
        s->error.error = r;
        return r;
    }

    if (new_input) {
        new_input->acquire(new_input->owner);
        s->input.release(s->input.owner);
        s->input = *new_input;
    }

    arena_reset(&s->scratch);
    s->waiting = false;
    s->layout_reconciled_in_pass = false;
    s->input_changed_in_pass = (new_input != nullptr);
    s->queries = s->hits = 0;
    s->hfw_count = s->hfw_pending_count = s->hfw_pending_at = 0;
    s->hfw_rounds = 0;
    s->layout_meas_cursor = 0;
    s->req_viewport[0] = width;
    s->req_viewport[1] = height;
    s->req_scale = scale;
    s->error = (struct gb_geometry_error){0, UINT64_MAX, UINT64_MAX};
    s->candidate->viewport[0] = width;
    s->candidate->viewport[1] = height;
    for (size_t i = 0; i < (size_t)s->input.count; ++i)
        s->leaf_meas[i].has_unconstrained = false;
    s->layout_phase = LAYOUT_PHASE_VALIDATE;
    s->busy = true;
    return 0;
}

int gb_geometry_progress(struct gb_geometry_state *s, uint32_t steps,
                         struct gb_geometry_query *query)
{
    if (!s || !query)
        return -EINVAL;
    if (!s->busy)
        return s->error.error ? s->error.error : s->current ? 2 : -ENOENT;
    if (s->waiting) {
        *query = s->pending;
        return 1;
    }
    while (steps--) {
        int r = layout_step(s);
        if (r < 0) {
            if (!s->error.error)
                s->error = (struct gb_geometry_error){r, UINT64_MAX, UINT64_MAX};
            gb_geometry_cancel(s);
            return r;
        }
        if (r == 2)
            return 2;
        if (s->waiting) {
            *query = s->pending;
            return 1;
        }
    }
    return 0;
}

static bool matches(const struct gb_geometry_state *s, const struct gb_geometry_query *q)
{
    return s && q && s->busy && s->waiting && q->owner == s && q->serial == s->pending.serial &&
           q->node == s->pending.node && q->source == s->pending.source &&
           q->width == s->pending.width && q->height == s->pending.height;
}

int gb_geometry_answer(struct gb_geometry_state *s, const struct gb_geometry_query *query,
                       const struct gb_geometry_measurement *measurement)
{
    if (!matches(s, query) || !measurement)
        return -EINVAL;
    for (unsigned axis = 0; axis < 2; ++axis) {
        const struct gb_box_content *c = &measurement->content[axis];
        if (!isfinite(c->minimum) || c->minimum < 0 || !isfinite(c->preferred) ||
            c->preferred < 0 || !isfinite(c->maximum) || c->maximum < c->minimum ||
            !isfinite(measurement->baseline[axis])) {
            s->error = (struct gb_geometry_error){-ERANGE, s->pending.node, s->pending.source};
            gb_geometry_cancel(s);
            return -ERANGE;
        }
    }
    if (s->layout_phase == LAYOUT_PHASE_MEASURE) {
        s->leaf_meas[s->pending.node].unconstrained = *measurement;
        s->leaf_meas[s->pending.node].has_unconstrained = true;
        s->layout_meas_cursor = s->pending.node + 1u;
    } else if (s->layout_phase == LAYOUT_PHASE_HFW_QUERY) {
        struct layout_hfw_req req = s->hfw_pending[s->hfw_pending_at];
        if (s->hfw_count == s->hfw_cap) {
            size_t next = s->hfw_cap ? s->hfw_cap * 2u : 8u;
            size_t bytes;
            if (ckd_mul(&bytes, next, sizeof(*s->hfw_cache))) {
                s->error =
                    (struct gb_geometry_error){-EOVERFLOW, s->pending.node, s->pending.source};
                gb_geometry_cancel(s);
                return -EOVERFLOW;
            }
            void *p = nullptr;
            int r = allocate(s->memory, bytes, &p);
            if (r) {
                s->error = (struct gb_geometry_error){r, s->pending.node, s->pending.source};
                gb_geometry_cancel(s);
                return r;
            }
            if (s->hfw_count)
                memcpy(p, s->hfw_cache, s->hfw_count * sizeof(*s->hfw_cache));
            release(s->memory, s->hfw_cache, s->hfw_cap * sizeof(*s->hfw_cache));
            s->hfw_cache = p;
            s->hfw_cap = next;
        }
        s->hfw_cache[s->hfw_count++] =
            (struct layout_hfw_entry){req.node, req.avail_w, *measurement};
        ++s->hfw_pending_at;
    }
    s->waiting = false;
    return 0;
}

int gb_geometry_reject(struct gb_geometry_state *s, const struct gb_geometry_query *query,
                       int error)
{
    if (!matches(s, query) || error >= 0)
        return -EINVAL;
    s->error = (struct gb_geometry_error){error, s->pending.node, s->pending.source};
    gb_geometry_cancel(s);
    return error;
}

void gb_geometry_cancel(struct gb_geometry_state *s)
{
    if (!s || !s->busy)
        return;
    if (!s->error.error)
        s->error = (struct gb_geometry_error){-ECANCELED, UINT64_MAX, UINT64_MAX};
    if (s->layout_reconciled_in_pass || s->input_changed_in_pass) {
        s->layout_has_solved = false;
        s->layout_needs_rebuild = true;
    } else if (layout_state_ready(s) && s->prev_count <= s->leaf_meas_cap) {
        memcpy(s->leaf_meas, s->prev_leaf_meas, s->prev_count * sizeof(*s->leaf_meas));
    }
    s->busy = s->waiting = false;
    s->layout_reconciled_in_pass = s->input_changed_in_pass = false;
    s->hfw_pending_count = s->hfw_pending_at = 0;
    gb_geometry_frame_release(s->candidate);
    s->candidate = nullptr;
    arena_reset(&s->scratch);
}

void gb_geometry_state_destroy(struct gb_geometry_state **out)
{
    if (!out || !*out)
        return;
    struct gb_geometry_state *s = *out;
    struct memory *m = s->memory;
    gb_geometry_cancel(s);
    layout_destroy_owned(s);
    release(m, s->followers, (size_t)s->follower_cap * sizeof(*s->followers));
    release(m, s->src_map, s->src_map_cap * sizeof(*s->src_map));
    release(m, s->box_to_layout, s->prev_cap * sizeof(*s->box_to_layout));
    release(m, s->prev_specs, s->prev_cap * sizeof(*s->prev_specs));
    release(m, s->prev_css_lens, s->prev_css_cap * sizeof(*s->prev_css_lens));
    release(m, s->prev_leaf_meas, s->prev_cap * sizeof(*s->prev_leaf_meas));
    release(m, s->prev_grids, s->prev_grid_cap * sizeof(*s->prev_grids));
    release(m, s->leaf_meas, s->leaf_meas_cap * sizeof(*s->leaf_meas));
    release(m, s->hfw_cache, s->hfw_cap * sizeof(*s->hfw_cache));
    release(m, s->hfw_pending, s->hfw_pending_cap * sizeof(*s->hfw_pending));
    gb_geometry_frame_release(s->current);
    arena_clear(m, &s->scratch);
    s->input.release(s->input.owner);
    release(m, s, sizeof(*s));
    memory_release(m);
    *out = nullptr;
}

struct gb_geometry_error gb_geometry_state_error(const struct gb_geometry_state *s)
{
    return s ? s->error : (struct gb_geometry_error){-EINVAL, UINT64_MAX, UINT64_MAX};
}

size_t gb_geometry_allocation(const struct gb_geometry_state *s)
{
    return s ? s->memory->used : 0;
}

int gb_geometry_set_budget(struct gb_geometry_state *s, size_t budget)
{
    if (!s)
        return -EINVAL;
    if (s->busy)
        return -EBUSY;
    if (budget < s->memory->used)
        return -ENOSPC;
    s->memory->budget = budget;
    return 0;
}

int gb_geometry_set_reclaimer(struct gb_geometry_state *s,
                              const struct gb_workspace_reclaimer *reclaimer)
{
    if (!s || (reclaimer && !reclaimer->reserve))
        return -EINVAL;
    if (s->busy)
        return -EBUSY;
    s->memory->reclaimer = reclaimer;
    gb_layout_set_reclaimer(s->layout, reclaimer);
    return 0;
}

size_t gb_geometry_frame_allocation(const struct gb_geometry_frame *frame)
{
    return frame ? frame->memory->used : 0;
}

bool gb_geometry_owns_frame(const struct gb_geometry_state *state,
                            const struct gb_geometry_frame *frame)
{
    return state && frame && state->memory == frame->memory;
}

size_t gb_geometry_peak_allocation(const struct gb_geometry_state *s)
{
    return s ? s->memory->peak : 0;
}

uint64_t gb_geometry_queries(const struct gb_geometry_state *s)
{
    return s ? s->queries : 0;
}

uint64_t gb_geometry_cache_hits(const struct gb_geometry_state *s)
{
    return s ? s->hits : 0;
}

struct gb_geometry_frame *gb_geometry_snapshot(struct gb_geometry_state *s)
{
    if (!s)
        return nullptr;
    gb_geometry_frame_acquire(s->current);
    return s->current;
}

uint64_t gb_geometry_frame_count(const struct gb_geometry_frame *f)
{
    return f ? f->input.count : 0;
}

void gb_geometry_frame_viewport(const struct gb_geometry_frame *f, double extent[2])
{
    extent[0] = f ? f->viewport[0] : 0;
    extent[1] = f ? f->viewport[1] : 0;
}

struct gb_geometry_storage gb_geometry_frame_storage(const struct gb_geometry_frame *f)
{
    return f ? (struct gb_geometry_storage){f->boxes, f->padding, f->input.count, f->padding_count}
             : (struct gb_geometry_storage){};
}

bool gb_geometry_frame_same_coordinates(const struct gb_geometry_frame *a,
                                        const struct gb_geometry_frame *b)
{
    if (a == b)
        return a != nullptr;
    if (!a || !b || a->input.count != b->input.count || a->input.wide != b->input.wide ||
        a->padding_count != b->padding_count || a->scroll_count != b->scroll_count ||
        memcmp(a->viewport, b->viewport, sizeof(a->viewport)))
        return false;
    return !memcmp(a->boxes, b->boxes, (size_t)a->input.count * sizeof(*a->boxes)) &&
           !memcmp(a->input.sources, b->input.sources,
                   (size_t)a->input.count * (a->input.wide ? 8u : 4u)) &&
           (!a->padding_count ||
            !memcmp(a->padding, b->padding, a->padding_count * sizeof(*a->padding))) &&
           (!a->scroll_count ||
            !memcmp(a->scrolls, b->scrolls, a->scroll_count * sizeof(*a->scrolls)));
}

const struct gb_layout_input *gb_geometry_frame_input(const struct gb_geometry_frame *f)
{
    return f ? &f->input : nullptr;
}

int gb_geometry_frame_box(const struct gb_geometry_frame *f, uint64_t node,
                          struct gb_geometry_box *out)
{
    if (!f || !out || node >= f->input.count)
        return -EINVAL;
    const struct gb_geometry_record *box = &f->boxes[node];
    struct gb_geometry_box result = {.x = box->x,
                                     .y = box->y,
                                     .width = box->width,
                                     .height = box->height,
                                     .flags = box->meta & GB_GEOMETRY_HIDDEN};
    uint64_t padding = box->meta >> 1;
    if (padding) {
        if (padding > f->padding_count)
            return -EPROTO;
        memcpy(result.padding, f->padding[padding - 1], sizeof(result.padding));
    }
    *out = result;
    return 0;
}

uint64_t gb_geometry_frame_scroll_count(const struct gb_geometry_frame *f)
{
    return f ? f->scroll_count : 0;
}

const struct gb_geometry_scroll *gb_geometry_frame_scrolls(const struct gb_geometry_frame *f)
{
    return f ? f->scrolls : nullptr;
}

int gb_geometry_frame_scroll(const struct gb_geometry_frame *f, uint64_t node,
                             struct gb_geometry_scroll *out)
{
    if (!f || !out || node >= f->input.count)
        return -EINVAL;
    size_t low = 0, high = f->scroll_count;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (f->scrolls[mid].node < node)
            low = mid + 1;
        else
            high = mid;
    }
    if (low < f->scroll_count && f->scrolls[low].node == node) {
        *out = f->scrolls[low];
        return 1;
    }
    return 0;
}

int gb_geometry_measure_intrinsic(struct gb_geometry_state *s, uint64_t node, double avail_w,
                                  struct gb_layout_intrinsic_size *out_size)
{
    if (!s || !out_size || node >= s->input.count)
        return -EINVAL;
    if (s->busy)
        return -EBUSY;
    if (!layout_state_ready(s) || node >= s->prev_count)
        return -ENOENT;
    int32_t aw = (isnan(avail_w) || avail_w <= 0.0)
                     ? 0
                     : d_clamp_lpx_i32(avail_w, 0, GB_LAYOUT_MAX_COORD_LPX);
    return gb_layout_query_intrinsic_size(s->layout, s->box_to_layout[node], aw, out_size)
               ? 0
               : -ENOENT;
}

bool gb_geometry_state_find_source(const struct gb_geometry_state *s, uint64_t source_id,
                                   uint64_t *out_box_idx, gb_layout_node_id *out_layout_id)
{
    if (!layout_state_ready(s))
        return false;
    struct layout_src_entry *e = src_map_find(s, source_id, 0u);
    if (!e || e->layout_id == GB_LAYOUT_NO_NODE ||
        !gb_layout_is_node_alive(s->layout, e->layout_id))
        return false;
    if (out_box_idx)
        *out_box_idx = e->box_idx;
    if (out_layout_id)
        *out_layout_id = e->layout_id;
    return true;
}

int gb_geometry_patch_paint_dirty(struct gb_geometry_state *s, uint64_t source_id)
{
    if (!s)
        return -EINVAL;
    if (s->busy)
        return -EBUSY;
    gb_layout_node_id aid;
    if (!gb_geometry_state_find_source(s, source_id, nullptr, &aid))
        return -ENOENT;
    return gb_layout_mark_paint_dirty(s->layout, aid) ? 0 : -ENOENT;
}

int gb_geometry_patch_leaf_invalidate(struct gb_geometry_state *s, uint64_t source_id,
                                      const struct gb_geometry_measurement *measurement)
{
    if (!s)
        return -EINVAL;
    if (s->busy)
        return -EBUSY;
    uint64_t bidx;
    gb_layout_node_id aid;
    if (!gb_geometry_state_find_source(s, source_id, &bidx, &aid))
        return -ENOENT;
    if (measurement) {
        for (unsigned axis = 0; axis < 2; ++axis) {
            const struct gb_box_content *c = &measurement->content[axis];
            if (!isfinite(c->minimum) || c->minimum < 0 || !isfinite(c->preferred) ||
                c->preferred < 0 || !isfinite(c->maximum) || c->maximum < c->minimum ||
                !isfinite(measurement->baseline[axis]))
                return -ERANGE;
        }
        if (bidx < s->leaf_meas_cap) {
            s->leaf_meas[bidx].unconstrained = *measurement;
            s->leaf_meas[bidx].has_unconstrained = true;
        }
        if (bidx < s->prev_count) {
            s->prev_leaf_meas[bidx].unconstrained = *measurement;
            s->prev_leaf_meas[bidx].has_unconstrained = true;
        }
        size_t w = 0;
        for (size_t k = 0; k < s->hfw_count; ++k) {
            if (s->hfw_cache[k].node != bidx)
                s->hfw_cache[w++] = s->hfw_cache[k];
        }
        s->hfw_count = w;
    } else if (bidx < s->leaf_meas_cap) {
        s->leaf_meas[bidx].has_unconstrained = false;
    }
    return gb_layout_invalidate_measure(s->layout, aid) ? 0 : -ENOENT;
}

int gb_geometry_patch_text_metrics(struct gb_geometry_state *s, uint64_t source_id, uint16_t glyphs,
                                   int32_t pref_w_lpx)
{
    if (!s || pref_w_lpx < 0)
        return -EINVAL;
    if (s->busy)
        return -EBUSY;
    uint64_t bidx;
    gb_layout_node_id aid;
    if (!gb_geometry_state_find_source(s, source_id, &bidx, &aid))
        return -ENOENT;
    if (!gb_layout_set_text_metrics(s->layout, aid, glyphs, pref_w_lpx))
        return -ENOENT;
    if (bidx < s->prev_count)
        s->prev_specs[bidx].pref_w = pref_w_lpx;
    return 0;
}

int gb_geometry_patch_pref_size(struct gb_geometry_state *s, uint64_t source_id, int32_t pref_w_lpx,
                                int32_t pref_h_lpx, bool adjust_first_variant)
{
    if (!s)
        return -EINVAL;
    if (s->busy)
        return -EBUSY;
    uint64_t bidx;
    gb_layout_node_id aid;
    if (!gb_geometry_state_find_source(s, source_id, &bidx, &aid))
        return -ENOENT;
    s->layout_last_alloc_err = 0;
    if (pref_w_lpx >= 0) {
        if (!gb_layout_set_pref_width_lpx(s->layout, aid, pref_w_lpx, adjust_first_variant) ||
            s->layout_last_alloc_err != 0)
            return s->layout_last_alloc_err ? s->layout_last_alloc_err : -ENOENT;
        if (bidx < s->prev_count) {
            s->prev_specs[bidx].pref_w = pref_w_lpx;
            if (s->prev_css_lens && bidx < s->prev_css_cap) {
                s->prev_css_lens[bidx].units[GB_LAYOUT_SLOT_WIDTH] = (uint8_t)GB_LAYOUT_LEN_PX;
                s->prev_css_lens[bidx].values[GB_LAYOUT_SLOT_WIDTH] = (double)pref_w_lpx;
            }
        }
    }
    if (pref_h_lpx >= 0) {
        if (!gb_layout_set_pref_height_lpx(s->layout, aid, pref_h_lpx) ||
            s->layout_last_alloc_err != 0)
            return s->layout_last_alloc_err ? s->layout_last_alloc_err : -ENOENT;
        if (bidx < s->prev_count) {
            s->prev_specs[bidx].pref_h = pref_h_lpx;
            if (s->prev_css_lens && bidx < s->prev_css_cap) {
                s->prev_css_lens[bidx].units[GB_LAYOUT_SLOT_HEIGHT] = (uint8_t)GB_LAYOUT_LEN_PX;
                s->prev_css_lens[bidx].values[GB_LAYOUT_SLOT_HEIGHT] = (double)pref_h_lpx;
            }
        }
    }
    return 0;
}

int gb_geometry_patch_scroll(struct gb_geometry_state *s, uint64_t source_id, double scroll_x,
                             double scroll_y)
{
    if (!s || !isfinite(scroll_x) || scroll_x < 0.0 || !isfinite(scroll_y) || scroll_y < 0.0)
        return -EINVAL;
    if (s->busy)
        return -EBUSY;
    uint64_t bidx;
    gb_layout_node_id aid;
    if (!gb_geometry_state_find_source(s, source_id, &bidx, &aid))
        return -ENOENT;
    int32_t sx = d_to_sp120(scroll_x), sy = d_to_sp120(scroll_y);
    s->layout_last_alloc_err = 0;
    if (!gb_layout_set_scroll_sp120(s->layout, aid, sx, sy) || s->layout_last_alloc_err != 0)
        return s->layout_last_alloc_err ? s->layout_last_alloc_err : -ENOENT;
    if (bidx < s->prev_count) {
        s->prev_specs[bidx].scroll_x_sp = sx;
        s->prev_specs[bidx].scroll_y_sp = sy;
        if (s->prev_css_lens && bidx < s->prev_css_cap) {
            s->prev_css_lens[bidx].scroll_f64[0] = scroll_x;
            s->prev_css_lens[bidx].scroll_f64[1] = scroll_y;
        }
    }
    return 0;
}

int gb_geometry_patch_visible(struct gb_geometry_state *s, uint64_t source_id, bool visible)
{
    if (!s)
        return -EINVAL;
    if (s->busy)
        return -EBUSY;
    uint64_t bidx;
    gb_layout_node_id aid;
    if (!gb_geometry_state_find_source(s, source_id, &bidx, &aid))
        return -ENOENT;
    if (!gb_layout_set_visible(s->layout, aid, visible))
        return -ENOENT;
    if (bidx < s->prev_count)
        s->prev_specs[bidx].visible = visible;
    return 0;
}

int gb_geometry_commit_patches(struct gb_geometry_state *s, double width, double height,
                               gb_raster_scale scale)
{
    if (!s || !gb_scale_canonical(scale) || (!isnan(width) && (!isfinite(width) || width < 0.0)) ||
        (!isnan(height) && (!isfinite(height) || height < 0.0)))
        return -EINVAL;
    if (s->busy)
        return -EBUSY;
    if (!layout_state_ready(s))
        return -ENOENT;

    s->memory->peak = s->memory->used;
    int r = frame_create(s, scale);
    if (r == -ENOSPC) {
        arena_clear(s->memory, &s->scratch);
        r = frame_create(s, scale);
    }
    if (r) {
        s->error.error = r;
        return r;
    }
    s->layout_last_alloc_err = 0;
    if (!gb_layout_solve_incremental_ex(s->layout, width, height, scale) ||
        s->layout_last_alloc_err != 0) {
        r = map_layout_solve_error(s);
        gb_geometry_frame_release(s->candidate);
        s->candidate = nullptr;
        return r;
    }
    resolve_frame_viewport(s, s->candidate, width, height);
    r = layout_materialize_frame(s, s->candidate);
    if (r) {
        gb_geometry_frame_release(s->candidate);
        s->candidate = nullptr;
        s->error.error = r;
        return r;
    }
    struct gb_geometry_frame *old = s->current;
    s->current = s->candidate;
    s->candidate = nullptr;
    gb_geometry_frame_release(old);
    return 0;
}

struct gb_layout_frame_stats gb_geometry_state_last_stats(const struct gb_geometry_state *s)
{
    return s ? s->last_layout_stats : (struct gb_layout_frame_stats){0};
}

int gb_geometry_reserve_followers(struct gb_geometry_state *s, uint32_t count)
{
    if (!s || !s->layout || count > INT32_MAX)
        return -EINVAL;
    if (count <= s->follower_cap) {
        if (gb_layout_reserve_followers(s->layout, count))
            return 0;
        return s->layout_last_alloc_err ? s->layout_last_alloc_err : -ENOSPC;
    }
    uint32_t cap = s->follower_cap > INT32_MAX / 2 ? INT32_MAX : 2 * s->follower_cap;
    if (cap < count)
        cap = count;
    struct layout_follower_bind *rows;
    int r = allocate(s->memory, (size_t)cap * sizeof(*rows), (void **)&rows);
    if (r && cap > count) {
        cap = count;
        r = allocate(s->memory, (size_t)cap * sizeof(*rows), (void **)&rows);
    }
    if (r)
        return r;
    if (!gb_layout_reserve_followers(s->layout, count)) {
        release(s->memory, rows, (size_t)cap * sizeof(*rows));
        if (cap > count) {
            cap = count;
            r = allocate(s->memory, (size_t)cap * sizeof(*rows), (void **)&rows);
            if (r)
                return r;
            if (!gb_layout_reserve_followers(s->layout, count)) {
                release(s->memory, rows, (size_t)cap * sizeof(*rows));
                return s->layout_last_alloc_err ? s->layout_last_alloc_err : -ENOSPC;
            }
        } else
            return s->layout_last_alloc_err ? s->layout_last_alloc_err : -ENOSPC;
    }
    if (s->follower_count)
        memcpy(rows, s->followers, (size_t)s->follower_count * sizeof(*rows));
    release(s->memory, s->followers, (size_t)s->follower_cap * sizeof(*rows));
    s->followers = rows;
    s->follower_cap = cap;
    return 0;
}
static int32_t attach_follower(struct gb_geometry_state *s, uint64_t target, uint32_t tau_usec,
                               bool by_box, const struct gb_layout_log_box *origin)
{
    if (!s || s->busy || !layout_state_ready(s))
        return -1;
    uint32_t ext_id = s->follower_free == UINT32_MAX ? s->follower_count : s->follower_free;
    gb_layout_node_id aid = follower_layout_target(s, target, by_box);
    if (aid == GB_LAYOUT_NO_NODE)
        return -1;
    if (ext_id == s->follower_count && gb_geometry_reserve_followers(s, ext_id + 1))
        return -1;
    int32_t afid = gb_layout_attach_follower_at(s->layout, aid, tau_usec, origin);
    if (afid < 0)
        return -1;
    if (ext_id == s->follower_count)
        ++s->follower_count;
    else
        s->follower_free = s->followers[ext_id].next_free;
    s->followers[ext_id] = (struct layout_follower_bind){.target = target,
                                                         .by_box = by_box,
                                                         .tau_usec = tau_usec,
                                                         .layout_fid = afid,
                                                         .active = true};
    return (int32_t)ext_id;
}

int32_t gb_geometry_attach_follower(struct gb_geometry_state *s, uint64_t target, uint32_t tau)
{
    return attach_follower(s, target, tau, false, nullptr);
}

int32_t gb_geometry_attach_box_follower(struct gb_geometry_state *s, uint64_t target, uint32_t tau,
                                        const struct gb_layout_log_box *origin)
{
    return attach_follower(s, target, tau, true, origin);
}

static int retarget_follower(struct gb_geometry_state *s, int32_t follower_id, uint64_t target,
                             bool by_box)
{
    if (!s || follower_id < 0 || (uint32_t)follower_id >= s->follower_count ||
        !s->followers[follower_id].active)
        return -EINVAL;
    if (s->busy)
        return -EBUSY;
    if (!layout_state_ready(s))
        return -ENOENT;
    gb_layout_node_id aid = follower_layout_target(s, target, by_box);
    if (aid == GB_LAYOUT_NO_NODE)
        return -ENOENT;
    if (s->followers[follower_id].layout_fid >= 0) {
        if (!gb_layout_retach_follower(s->layout, s->followers[follower_id].layout_fid, aid)) {
            (void)gb_layout_detach_follower(s->layout, s->followers[follower_id].layout_fid);
            s->followers[follower_id].layout_fid =
                gb_layout_attach_follower(s->layout, aid, s->followers[follower_id].tau_usec);
            if (s->followers[follower_id].layout_fid < 0)
                return -ENOENT;
        }
    } else {
        s->followers[follower_id].layout_fid =
            gb_layout_attach_follower(s->layout, aid, s->followers[follower_id].tau_usec);
        if (s->followers[follower_id].layout_fid < 0)
            return -ENOENT;
    }
    s->followers[follower_id].target = target;
    s->followers[follower_id].by_box = by_box;
    return 0;
}

int gb_geometry_retarget_follower(struct gb_geometry_state *s, int32_t id, uint64_t target)
{
    return retarget_follower(s, id, target, false);
}

int gb_geometry_set_box_follower(struct gb_geometry_state *s, int32_t id, uint64_t target,
                                 uint32_t tau)
{
    int r = retarget_follower(s, id, target, true);
    if (r)
        return r;
    struct layout_follower_bind *f = s->followers + id;
    f->tau_usec = tau;
    return gb_layout_set_follower_tau(s->layout, f->layout_fid, tau) ? 0 : -ENOENT;
}
int gb_geometry_detach_follower(struct gb_geometry_state *s, int32_t follower_id)
{
    if (!s || follower_id < 0 || (uint32_t)follower_id >= s->follower_count ||
        !s->followers[follower_id].active)
        return -EINVAL;
    if (s->busy)
        return -EBUSY;
    if (s->layout && s->followers[follower_id].layout_fid >= 0)
        (void)gb_layout_detach_follower(s->layout, s->followers[follower_id].layout_fid);
    s->followers[follower_id] =
        (struct layout_follower_bind){.layout_fid = -1, .next_free = s->follower_free};
    s->follower_free = (uint32_t)follower_id;
    return 0;
}

int gb_geometry_step_followers(struct gb_geometry_state *s, uint32_t dt_usec, gb_raster_scale scale,
                               struct gb_layout_damage_rect *out_damage, size_t max_damage,
                               size_t *out_count)
{
    if (!s || !gb_scale_canonical(scale))
        return -EINVAL;
    if (s->busy)
        return -EBUSY;
    if (!layout_state_ready(s))
        return -ENOENT;
    if (!gb_layout_step_followers_scale(s->layout, dt_usec, scale))
        return -EINVAL;
    s->last_layout_stats = gb_layout_last_frame_stats(s->layout);
    size_t cnt = gb_layout_read_damage_rects(s->layout, out_damage, max_damage);
    if (out_count)
        *out_count = cnt;
    return 0;
}

bool gb_geometry_followers_animating(const struct gb_geometry_state *s)
{
    return layout_state_ready(s) && gb_layout_followers_animating(s->layout);
}

bool gb_geometry_get_follower_boxes(const struct gb_geometry_state *s, int32_t follower_id,
                                    struct gb_layout_log_box *out_sp120,
                                    struct gb_layout_phys_box *out_phys)
{
    if (!layout_state_ready(s) || follower_id < 0 || (uint32_t)follower_id >= s->follower_count ||
        !s->followers[follower_id].active || s->followers[follower_id].layout_fid < 0)
        return false;
    int32_t afid = s->followers[follower_id].layout_fid;
    struct gb_layout_log_box lb = {0};
    struct gb_layout_phys_box pb = {0};
    if (!gb_layout_get_follower_log_box(s->layout, afid, &lb))
        return false;
    if (!gb_layout_get_follower_phys(s->layout, afid, &pb))
        return false;
    if (out_sp120)
        *out_sp120 = lb;
    if (out_phys)
        *out_phys = pb;
    return true;
}

bool gb_geometry_frame_has_phys(const struct gb_geometry_frame *f)
{
    return f && f->has_phys;
}

gb_raster_scale gb_geometry_frame_scale(const struct gb_geometry_frame *f)
{
    return f ? f->scale : 0;
}

struct gb_layout_phys_box gb_geometry_frame_phys(const struct gb_geometry_frame *f, uint64_t node)
{
    return (f && f->phys && node < f->input.count) ? f->phys[node] : (struct gb_layout_phys_box){0};
}

struct gb_layout_phys_box gb_geometry_frame_clip(const struct gb_geometry_frame *f, uint64_t node)
{
    return (f && f->clip && node < f->input.count) ? f->clip[node] : (struct gb_layout_phys_box){0};
}

int32_t gb_geometry_frame_baseline_py(const struct gb_geometry_frame *f, uint64_t node)
{
    return (f && f->baseline_py && node < f->input.count) ? f->baseline_py[node] : INT32_MIN;
}

struct gb_layout_log_box gb_geometry_frame_sp120(const struct gb_geometry_frame *f, uint64_t node)
{
    return (f && f->sp120 && node < f->input.count) ? f->sp120[node]
                                                    : (struct gb_layout_log_box){0};
}

const struct gb_layout_damage_rect *gb_geometry_frame_damage(const struct gb_geometry_frame *f,
                                                             size_t *count, bool *valid)
{
    if (count)
        *count = f ? f->damage_count : 0;
    if (valid)
        *valid = f && f->damage_valid;
    return (f && f->damage_count) ? f->damage : nullptr;
}

uint8_t gb_geometry_frame_active_variant(const struct gb_geometry_frame *f, uint64_t node)
{
    return (f && f->active_variant && node < f->input.count) ? f->active_variant[node] : 0u;
}

bool gb_geometry_frame_sp120_by_source(const struct gb_geometry_frame *f, uint64_t source_id,
                                       struct gb_layout_log_box *out_box)
{
    if (!f || !out_box || !f->sp120)
        return false;
    for (uint64_t i = 0; i < f->input.count; ++i) {
        if (input_source_at(&f->input, i) == source_id) {
            if (f->boxes[i].meta & GB_GEOMETRY_HIDDEN)
                return false;
            *out_box = f->sp120[i];
            return true;
        }
    }
    return false;
}
