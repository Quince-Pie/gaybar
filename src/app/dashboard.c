#include "dashboard.h"
#include "broker/model_pacing.h"
#include "cli/diag.h"
#include "config/prepared.h"
#include "image/service.h"
#include "reactor/syscalls.h"
#include "worker/wire.h"
#include <errno.h>
#include <fcntl.h>
#include <freebsd/tree.h>
#include <linux/openat2.h>
#include <math.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

struct watch;
struct observation {
    struct gb_scope_lease lease;
    struct gb_dashboard_view *view;
    struct watch *watch;
    struct observation *previous, *next;
    struct gb_model_subscription subscription;
    struct gb_pacing_capture capture;
};
struct widget_obs {
    struct widget_obs *next;
    RB_ENTRY(widget_obs) link;
    uint32_t provider;
    struct gb_bytes table, resolved_table;
    bool default_table, ack_pending, has_cursor, retry_projection;
    struct gb_provider_cursor cursor;
    struct gb_model *console;
    uint64_t *nodes;
    size_t node_count, node_capacity;
    struct observation obs;
    struct gb_model *last_model, *captured_model;
    uint64_t last_epoch, captured_epoch;
    int reported;
};
RB_HEAD(widget_index, widget_obs);
struct scroll_offset {
    uint64_t node;
    double x, y;
};
struct follower_override {
    uint64_t follower_view, target_view;
};
enum static_img_state : uint8_t {
    SIMG_PENDING,
    SIMG_BEGIN_SENT,
    SIMG_APPENDING,
    SIMG_FINISH_SENT,
    SIMG_READY,
    SIMG_FAILED
};
struct static_image_entry {
    struct static_image_entry *next;
    const struct gb_declarations *declarations;
    uint32_t def_id;
    uint8_t *upload_bytes;
    uint32_t upload_len, upload_sent;
    gb_pixel_handle remote_handle;
    struct gb_pixel_asset *asset;
    enum static_img_state state;
};
struct tracked_instance {
    RB_ENTRY(tracked_instance) link;
    uint64_t instance, revision, published_ns, failures, restarts;
    uint32_t provider;
    enum gb_provider_scope scope;
    int error, reported_error;
    bool initialized, retiring, closed, ever_failed;
};
struct watch {
    RB_ENTRY(watch) link;
    uint64_t instance;
    struct observation *first;
    int reported;
    bool initialized;
};
RB_HEAD(watches, watch);
RB_HEAD(tracked_instances, tracked_instance);
struct gb_dashboard_generation {
    struct gb_dashboard_generation *next, **back;
    struct gb_scope_catalog *providers;
    struct gb_declarations *declarations;
    struct gb_view_program *program;
    struct gb_view_source_info *sources;
    struct gb_scope_lease *eager;
    size_t eager_count, eager_capacity;
    int admission_result;
    uint32_t admission_source;
    bool check_admission;
    size_t references;
    uint32_t source_count;
};
struct gb_dashboard {
    struct gb_reactor *reactor;
    struct gb_services *services;
    struct gb_scopes *scopes;
    struct gb_scope_budget budget;
    struct gb_pacing pacing;
    struct gb_dashboard_generation *active, *candidate, *generations;
    struct gb_epoch_allocator *epochs;
    struct gb_text_budget *texts;
    struct gb_dashboard_options options;
    struct watches watches;
    struct tracked_instances tracked;
    uint64_t *seat_contexts;
    size_t seat_count, seat_capacity;
    uint64_t default_seat;
    struct gb_pixel_pool *pixel_pool;
    struct gb_pixel_service *pixel_service;
    struct static_image_entry *static_images, *active_static_image;
    struct gb_dashboard_view *views;
    void (*action_notify)(void *, uint64_t);
    void *action_owner;
    uint64_t clipboard_seq;
    char config_path[4096], candidate_config_path[4096];
    bool stopping, pixel_stopping;
};
struct gb_dashboard_view {
    struct gb_dashboard_view *next;
    struct gb_dashboard *dashboard;
    struct gb_dashboard_generation *generation;
    uint64_t context, seat_context;
    struct gb_view_row root_row;
    struct gb_view_state *state;
    struct gb_style_engine *styles;
    struct gb_style_sheet *sheet;
    struct gb_box_tree *tree;
    struct gb_presentation_state *text, *candidate;
    const struct gb_box_tree *text_tree;
    const struct gb_view_topology *observation_topology;
    struct gb_view_snapshot *pending;
    struct gb_view_input *inputs;
    /* After begin retains its models, the same storage holds packed u32
     * acknowledgment indices, produced during the required reference release. */
    uint32_t acknowledgment_count, acknowledgment_cursor;
    struct gb_pacing_output output;
    struct observation *observations;
    struct widget_obs *widgets;
    struct widget_index widgets_by_table;
    struct scroll_offset *scrolls;
    uint32_t scroll_count, scroll_capacity;
    struct follower_override *followers;
    uint32_t follower_count, follower_capacity;
    uint64_t hovered_identity, active_identity;
    struct gb_style_error error;
    void (*notify)(void *);
    void *owner;
    bool dirty, building_view, building_text, acknowledging, static_images_dirty, scrolls_dirty,
        followers_dirty, pointer_dirty;
};
static int watch_order(const struct watch *a, const struct watch *b)
{
    return (a->instance > b->instance) - (a->instance < b->instance);
}
static int tracked_order(const struct tracked_instance *a, const struct tracked_instance *b)
{
    return (a->instance > b->instance) - (a->instance < b->instance);
}
RB_GENERATE_STATIC(watches, watch, link, watch_order)
RB_GENERATE_STATIC(tracked_instances, tracked_instance, link, tracked_order)
static int widget_order(const struct widget_obs *a, const struct widget_obs *b)
{
    if (a->provider != b->provider)
        return a->provider < b->provider ? -1 : 1;
    if (a->default_table != b->default_table)
        return a->default_table ? -1 : 1;
    if (a->table.length != b->table.length)
        return a->table.length < b->table.length ? -1 : 1;
    return memcmp(a->table.data, b->table.data, a->table.length);
}
RB_GENERATE_STATIC(widget_index, widget_obs, link, widget_order)
static void changed(struct gb_dashboard_view *view)
{
    view->dirty = true;
    if (view->notify)
        view->notify(view->owner);
}
static int ensure_default_seat(struct gb_dashboard *d, uint64_t *out)
{
    if (d->default_seat) {
        *out = d->default_seat;
        return 0;
    }
    int r = gb_scopes_context_open(d->scopes, GB_SCOPE_SEAT, &d->default_seat);
    if (!r)
        *out = d->default_seat;
    return r;
}
static int attach_provider_lease(struct gb_dashboard_view *view, uint32_t provider,
                                 struct observation *o)
{
    struct gb_dashboard *d = view->dashboard;
    struct gb_dashboard_generation *g = view->generation;
    enum gb_provider_scope pscope = gb_declarations_provider(g->declarations, provider)->scope;
    uint64_t seat_ctx = view->seat_context;
    if (pscope == GB_SCOPE_SEAT && !seat_ctx) {
        if (d->seat_count)
            seat_ctx = d->seat_contexts[0];
        else {
            int sr = ensure_default_seat(d, &seat_ctx);
            if (sr)
                return sr;
        }
    }
    int r = gb_scopes_acquire_from(
        d->scopes, g->providers, provider,
        (struct gb_scope_contexts){.output = view->context, .seat = seat_ctx}, &o->lease);
    if (r)
        return r;
    struct watch key = {.instance = o->lease.instance};
    struct watch *watch = RB_FIND(watches, &d->watches, &key);
    if (!watch) {
        watch = calloc(1, sizeof(*watch));
        if (!watch) {
            int released = gb_scopes_release(&o->lease);
            return released ? released : -ENOMEM;
        }
        watch->instance = key.instance;
        struct gb_configured_status status;
        if (!gb_scopes_instance_status(&o->lease, &status))
            watch->initialized = status.initialized;
        if (RB_INSERT(watches, &d->watches, watch))
            abort();
    }
    o->view = view;
    g->check_admission = true;
    o->watch = watch;
    o->next = watch->first;
    if (o->next)
        o->next->previous = o;
    watch->first = o;
    return 0;
}
static int attach(struct gb_dashboard_view *view, uint32_t slot)
{
    return attach_provider_lease(view, view->generation->sources[slot].provider,
                                 &view->observations[slot]);
}
static int detach(struct gb_dashboard *d, struct observation *o)
{
    if (!o->lease.registry)
        return 0;
    o->view->generation->check_admission = true;
    int r = gb_model_subscription_release(&o->subscription);
    if (r)
        return r;
    struct watch *watch = o->watch;
    if (o->previous)
        o->previous->next = o->next;
    else
        watch->first = o->next;
    if (o->next)
        o->next->previous = o->previous;
    r = gb_scopes_release(&o->lease);
    *o = (struct observation){0};
    if (!watch->first) {
        RB_REMOVE(watches, &d->watches, watch);
        free(watch);
    }
    return r;
}
static void release_generation(struct gb_dashboard_generation *g)
{
    if (!g || --g->references)
        return;
    *g->back = g->next;
    if (g->next)
        g->next->back = g->back;
    for (size_t i = 0; i < g->eager_count; ++i)
        if (gb_scopes_release(&g->eager[i]))
            abort();
    free(g->eager);
    gb_scope_catalog_release(&g->providers);
    gb_view_program_release(g->program);
    free(g->sources);
    free(g);
}
static int make_generation(struct gb_dashboard *d, struct gb_declarations *decl,
                           struct gb_dashboard_generation **out)
{
    struct gb_dashboard_generation *g = calloc(1, sizeof(*g));
    if (!g)
        return -ENOMEM;
    int r = gb_view_program_create(&g->program, decl, d->options.registry_bytes, nullptr);
    if (!r) {
        g->source_count = gb_view_program_sources(g->program);
        size_t bytes;
        if (ckd_mul(&bytes, g->source_count, sizeof(*g->sources)))
            r = -EOVERFLOW;
        else if (bytes && !(g->sources = malloc(bytes)))
            r = -ENOMEM;
    }
    for (uint32_t i = 0; !r && i < g->source_count; ++i)
        r = gb_view_program_source(g->program, i, &g->sources[i]);
    if (r) {
        gb_view_program_release(g->program);
        free(g->sources);
        free(g);
        return r;
    }
    g->references = 1;
    g->check_admission = true;
    g->declarations = decl;
    g->back = &d->generations;
    g->next = d->generations;
    if (g->next)
        g->next->back = &g->next;
    d->generations = *out = g;
    return 0;
}
int gb_dashboard_start(struct gb_dashboard **out, struct gb_reactor *reactor,
                       struct gb_declarations *declarations, struct gb_epoch_allocator *epochs,
                       const struct gb_dashboard_options *options)
{
    if (!out || !reactor || !declarations || !epochs || !options ||
        options->modules.publication_ops || options->modules.pacing)
        return -EINVAL;
    *out = nullptr;
    struct gb_dashboard *d = calloc(1, sizeof(*d));
    if (!d)
        return -ENOMEM;
    *d = (struct gb_dashboard){.reactor = reactor, .epochs = epochs, .options = *options};
    RB_INIT(&d->watches);
    RB_INIT(&d->tracked);
    uint64_t pacing_epoch;
    int r = gb_epoch_reserve(epochs, 1, &pacing_epoch);
    if (!r)
        r = gb_pacing_init(&d->pacing, pacing_epoch);
    if (!r)
        r = gb_services_create(&d->services, reactor);
    if (!r)
        r = make_generation(d, declarations, &d->active);
    if (!r)
        r = gb_text_budget_create(&d->texts, options->text_bytes);
    if (!r) {
        const struct gb_decl_runtime *rt = gb_declarations_runtime(declarations);
        gb_scope_budget_init(&d->budget, options->module_budget);
        struct gb_scopes_options scopes = {
            .backend = options->modules,
            .user_cache = options->user_cache,
            .epochs = epochs,
            .budget = &d->budget,
            .metadata_bytes = options->registry_bytes,
            .starting_limit = options->starting_limit,
            .admission_timeout_ns = options->timeout_ns,
            .share_worker_group = rt->share_worker_group,
            .restart = {.max_attempts = rt->restart.max_attempts,
                        .disabled = rt->restart.disabled,
                        .restart_uninitialized = rt->restart.restart_uninitialized,
                        .initial_backoff_ns = rt->restart.initial_backoff_ns,
                        .max_backoff_ns = rt->restart.max_backoff_ns,
                        .window_ns = rt->restart.window_ns}};
        scopes.backend.epochs = epochs;
        scopes.backend.pacing = &d->pacing;
        scopes.backend.pacing_bytes = options->registry_bytes;
        r = gb_scopes_create(&d->scopes, reactor, d->services, declarations, &scopes);
    }
    if (r) {
        if (d->scopes)
            abort(); /* Constructor does not start backends or publish a failed registry. */
        if (d->services) {
            int destroyed = gb_services_destroy(&d->services);
            if (destroyed)
                abort();
        }
        release_generation(d->active);
        gb_text_budget_release(d->texts);
        if (d->pacing.owner && gb_pacing_finish(&d->pacing))
            abort();
        free(d);
        return r;
    }
    d->active->providers = gb_scopes_current(d->scopes);
    gb_scope_catalog_acquire(d->active->providers);
    *out = d;
    return 0;
}
void gb_dashboard_set_config_paths(struct gb_dashboard *d, const char *active_path,
                                   const char *candidate_path)
{
    if (!d)
        return;
    snprintf(d->config_path, sizeof(d->config_path), "%s", active_path ? active_path : "");
    snprintf(d->candidate_config_path, sizeof(d->candidate_config_path), "%s",
             candidate_path ? candidate_path : "");
}
int gb_dashboard_set_config_directory(struct gb_dashboard *d, int directory)
{
    if (!d)
        return -EINVAL;
    if (d->stopping)
        return -ESHUTDOWN;
    int r = gb_scopes_set_config_directory(d->scopes, directory);
    if (!r)
        d->options.modules.config_directory = directory;
    return r;
}
static bool bytes_contains_cstr(struct gb_bytes hay, const char *needle)
{
    size_t n = strlen(needle);
    if (!n || hay.length < n)
        return false;
    for (size_t i = 0; i + n <= hay.length; ++i)
        if (!memcmp(hay.data + i, needle, n))
            return true;
    return false;
}
int gb_dashboard_stage(struct gb_dashboard *d, struct gb_declarations *decl,
                       const struct gb_file_scan *files)
{
    if (!d || !decl || d->candidate || d->stopping)
        return !d || !decl ? -EINVAL : d->stopping ? -ESHUTDOWN : -EBUSY;
    struct gb_dashboard_generation *g = nullptr;
    int r = make_generation(d, decl, &g);
    if (r)
        return r;
    r = gb_scopes_stage(d->scopes, decl, files, &g->providers);
    if (r) {
        release_generation(g);
        return r;
    }
    gb_scope_catalog_acquire(g->providers);
    d->candidate = g;
    return 0;
}
bool gb_dashboard_stage_unchanged(struct gb_dashboard *d)
{
    return d && gb_scopes_stage_unchanged(d->scopes);
}
int gb_dashboard_publish(struct gb_dashboard *d, struct gb_scope_change *change)
{
    if (!d || !d->candidate)
        return -EINVAL;
    int r = gb_scopes_publish(d->scopes, d->candidate->providers, change);
    if (!r) {
        struct gb_dashboard_generation *old = d->active;
        d->active = d->candidate;
        d->candidate = nullptr;
        for (size_t i = 0; i < d->active->eager_count; ++i)
            if (gb_scopes_release(&d->active->eager[i]))
                abort();
        free(d->active->eager);
        d->active->eager = nullptr;
        d->active->eager_count = d->active->eager_capacity = 0;
        release_generation(old);
    }
    return r;
}
int gb_dashboard_discard(struct gb_dashboard *d)
{
    if (!d || !d->candidate)
        return 0;
    int r = gb_scopes_discard(d->scopes, d->candidate->providers);
    if (!r) {
        release_generation(d->candidate);
        d->candidate = nullptr;
    }
    return r;
}
static inline int reserve_eager(struct gb_dashboard *d, size_t count)
{
    struct gb_dashboard_generation *g = d->candidate;
    size_t total;
    if (ckd_add(&total, g->eager_count, count))
        return -EOVERFLOW;
    if (total > g->eager_capacity) {
        size_t max_cap = d->options.registry_bytes / sizeof(*g->eager);
        size_t capacity = g->eager_capacity <= SIZE_MAX / 2 ? g->eager_capacity * 2 : total;
        if (capacity < total || capacity > max_cap)
            capacity = total;
        if (capacity > max_cap)
            return -ENOSPC;
        size_t alloc_bytes;
        if (ckd_mul(&alloc_bytes, capacity, sizeof(*g->eager)))
            return -EOVERFLOW;
        struct gb_scope_lease *leases = realloc(g->eager, alloc_bytes);
        if (!leases)
            return -ENOMEM;
        g->eager = leases;
        g->eager_capacity = capacity;
    }
    return 0;
}
int gb_dashboard_stage_residents(struct gb_dashboard *d)
{
    d->candidate->check_admission = true;
    struct gb_scope_lease lease = {};
    uint64_t cursor = 0;
    int r;
    while ((r = gb_scopes_stage_resident(d->scopes, &cursor, &lease)) > 0) {
        r = reserve_eager(d, 1);
        if (r) {
            if (gb_scopes_release(&lease))
                abort();
            return r;
        }
        d->candidate->eager[d->candidate->eager_count++] = lease;
        lease = (struct gb_scope_lease){};
    }
    return r;
}
int gb_dashboard_stage_context(struct gb_dashboard *d, uint64_t id)
{
    if (!d || !d->candidate)
        return -EINVAL;
    struct gb_dashboard_generation *g = d->candidate;
    g->check_admission = true;
    const uint32_t *ids;
    uint32_t count;
    int r = gb_declarations_provider_bucket(g->declarations, id ? GB_SCOPE_OUTPUT : GB_SCOPE_GLOBAL,
                                            GB_START_EAGER, &ids, &count);
    if (r || (count && (r = reserve_eager(d, count))))
        return r;
    for (uint32_t i = 0; i < count; ++i) {
        struct gb_scope_lease lease = {};
        r = gb_scopes_acquire_from(d->scopes, g->providers, ids[i],
                                   (struct gb_scope_contexts){.output = id}, &lease);
        if (r)
            return r;
        g->eager[g->eager_count++] = lease;
    }
    if (!id) {
        const uint32_t *seat_ids = nullptr;
        uint32_t seat_provider_count = 0;
        bool bucket_queried = false;
        for (size_t s = 0; !r && s <= d->seat_count; ++s) {
            uint64_t seat_id = s < d->seat_count ? d->seat_contexts[s] : d->default_seat;
            if (!seat_id)
                continue;
            if (!bucket_queried) {
                r = gb_declarations_provider_bucket(g->declarations, GB_SCOPE_SEAT, GB_START_EAGER,
                                                    &seat_ids, &seat_provider_count);
                bucket_queried = true;
                if (r || !seat_provider_count)
                    break;
            }
            r = reserve_eager(d, seat_provider_count);
            for (uint32_t i = 0; !r && i < seat_provider_count; ++i) {
                struct gb_scope_lease lease = {};
                r = gb_scopes_acquire_from(d->scopes, g->providers, seat_ids[i],
                                           (struct gb_scope_contexts){.seat = seat_id}, &lease);
                if (!r)
                    g->eager[g->eager_count++] = lease;
            }
        }
    }
    return r;
}
void gb_dashboard_reset_stage_contexts(struct gb_dashboard *d)
{
    struct gb_dashboard_generation *g = d->candidate;
    g->check_admission = true;
    while (g->eager_count)
        if (gb_scopes_release(&g->eager[--g->eager_count]))
            abort();
}
static int admission(const struct gb_scope_catalog *catalog, const struct gb_scope_lease *lease,
                     uint32_t *source)
{
    struct gb_configured_status s;
    int r = gb_scopes_instance_status(lease, &s);
    if (r)
        return r;
    if (s.error || s.closing || s.closed) {
        *source = s.error_source;
        return s.error ? s.error : -ESHUTDOWN;
    }
    return s.initialized && !gb_scopes_stage_matches(catalog, lease) ? 2 : s.initialized;
}
bool gb_dashboard_view_continues(const struct gb_dashboard_view *v,
                                 const struct gb_declarations *active)
{
    return v && v->dashboard->active->declarations == active &&
           gb_scope_catalog_same_lineage(v->generation->providers, v->dashboard->active->providers);
}
int gb_dashboard_view_admission(const struct gb_dashboard_view *v, uint32_t *source)
{
    if (!v || !source || v->generation != v->dashboard->candidate)
        return -EINVAL;
    const struct gb_dashboard_generation *g = v->generation;
    bool ready = true;
    for (uint32_t i = 0; i < g->source_count; ++i) {
        const struct gb_scope_lease *l = &v->observations[i].lease;
        if (!l->registry)
            continue;
        int r = admission(g->providers, l, source);
        if (r < 0 || r == 2)
            return r;
        ready &= r != 0;
    }
    for (const struct widget_obs *wb = v->widgets; wb; wb = wb->next) {
        if (!wb->obs.lease.registry)
            continue;
        int r = admission(g->providers, &wb->obs.lease, source);
        if (r < 0 || r == 2)
            return r;
        ready &= r != 0;
    }
    return ready;
}
static int candidate_ready(struct gb_dashboard *d, uint32_t *source)
{
    if (!d || !d->candidate || !source)
        return -EINVAL;
    struct gb_dashboard_generation *g = d->candidate;
    bool ready = true;
    for (size_t i = 0; i < g->eager_count; ++i) {
        int r = admission(g->providers, &g->eager[i], source);
        if (r < 0 || r == 2)
            return r;
        ready &= r != 0;
    }
    for (struct gb_dashboard_view *v = d->views; v; v = v->next) {
        if (v->generation != g)
            continue;
        int r = gb_dashboard_view_admission(v, source);
        if (r < 0 || r == 2)
            return r;
        ready &= r != 0;
    }
    return ready;
}
int gb_dashboard_candidate_ready(struct gb_dashboard *d, uint32_t *source)
{
    if (!d || !d->candidate || !source)
        return -EINVAL;
    struct gb_dashboard_generation *g = d->candidate;
    if (g->check_admission) {
        g->admission_source = GB_SCHEMA_NONE;
        g->admission_result = candidate_ready(d, &g->admission_source);
        g->check_admission = false;
    }
    *source = g->admission_source;
    return g->admission_result;
}
int gb_dashboard_output_open(struct gb_dashboard *d, uint64_t *context)
{
    return !d ? -EINVAL : gb_scopes_context_open(d->scopes, GB_SCOPE_OUTPUT, context);
}
int gb_dashboard_seat_open(struct gb_dashboard *d, uint64_t *context)
{
    if (!d || !context)
        return -EINVAL;
    *context = 0;
    if (d->seat_count == d->seat_capacity) {
        size_t cap = d->seat_capacity ? d->seat_capacity * 2 : 4;
        if (cap <= d->seat_capacity)
            return -EOVERFLOW;
        uint64_t *grown = reallocarray(d->seat_contexts, cap, sizeof(*grown));
        if (!grown)
            return -ENOMEM;
        d->seat_contexts = grown;
        d->seat_capacity = cap;
    }
    uint64_t id = 0;
    int r = gb_scopes_context_open(d->scopes, GB_SCOPE_SEAT, &id);
    if (!r) {
        d->seat_contexts[d->seat_count++] = id;
        *context = id;
    }
    return r;
}
int gb_dashboard_seat_close(struct gb_dashboard *d, uint64_t context)
{
    if (!d || !context)
        return -EINVAL;
    for (size_t i = 0; i < d->seat_count; ++i) {
        if (d->seat_contexts[i] == context) {
            memmove(d->seat_contexts + i, d->seat_contexts + i + 1,
                    (d->seat_count - i - 1) * sizeof(*d->seat_contexts));
            --d->seat_count;
            break;
        }
    }
    return gb_scopes_context_close(d->scopes, context);
}
int gb_dashboard_observe_actions(struct gb_dashboard *d, void (*notify)(void *, uint64_t),
                                 void *owner)
{
    if (!d)
        return -EINVAL;
    if (notify && d->action_notify)
        return -EALREADY;
    d->action_notify = notify;
    d->action_owner = owner;
    return 0;
}
int gb_dashboard_action_submit(struct gb_dashboard *d, const struct gb_view_snapshot *snapshot,
                               uint64_t node, uint32_t action_id, const struct gb_action *image,
                               struct gb_scope_action *out)
{
    if (!d || !snapshot)
        return -EINVAL;
    const struct gb_view_program *program_owner = gb_view_snapshot_program(snapshot);
    struct gb_dashboard_generation *g = d->active;
    if (g->program != program_owner) {
        for (g = d->generations; g && g->program != program_owner; g = g->next) {
        }
        if (!g || g == d->candidate)
            return -ESTALE;
    }
    if (d->stopping)
        return -ESHUTDOWN;
    struct gb_decl_action_program program;
    uint32_t target;
    const uint32_t *sources;
    uint64_t row;
    int r = gb_view_snapshot_action(snapshot, node, action_id, &program, &target, &sources, &row);
    if (r)
        return r;
    if (target == GB_SCHEMA_NONE)
        return -ENOTSUP;
    const struct gb_decl_action *action = gb_declarations_action(g->declarations, action_id);
    uint64_t epoch = gb_view_snapshot_source_owner(snapshot, target);
    if (!epoch)
        return -EAGAIN;
    return gb_scopes_action_submit_from(d->scopes, g->providers, action->provider, epoch, image,
                                        out);
}
int gb_dashboard_action_next(struct gb_dashboard *d, uint64_t instance,
                             struct gb_action_handle *handle, struct gb_action_result *result)
{
    return d ? gb_scopes_action_next(d->scopes, instance, handle, result) : -EINVAL;
}
int gb_dashboard_output_close(struct gb_dashboard *d, uint64_t context)
{
    return !d ? -EINVAL : gb_scopes_context_close(d->scopes, context);
}
static int view_create_in(struct gb_dashboard_view **out, struct gb_dashboard *d, uint64_t context,
                          uint64_t seat_context, const struct gb_output_effective *effective,
                          struct gb_dashboard_generation *generation, struct gb_view_row row,
                          bool popup, void (*notify)(void *), void *owner)
{
    if (!out || !d || !context || !effective || d->stopping)
        return -EINVAL;
    if (effective->owner != generation->declarations)
        return -EXDEV;
    *out = nullptr;
    struct gb_dashboard_view *v = calloc(1, sizeof(*v));
    if (!v)
        return -ENOMEM;
    *v = (struct gb_dashboard_view){.dashboard = d,
                                    .generation = generation,
                                    .context = context,
                                    .seat_context = seat_context,
                                    .root_row = row,
                                    .notify = notify,
                                    .owner = owner,
                                    .dirty = true};
    size_t bytes;
    int r = 0;
    if (ckd_mul(&bytes, v->generation->source_count, sizeof(*v->inputs)))
        r = -EOVERFLOW;
    else if (bytes && !(v->inputs = calloc(1, bytes)))
        r = -ENOMEM;
    if (!r && ckd_mul(&bytes, v->generation->source_count, sizeof(*v->observations)))
        r = -EOVERFLOW;
    else if (!r && bytes && !(v->observations = calloc(1, bytes)))
        r = -ENOMEM;
    uint32_t *base = nullptr;
    if (!r && ckd_mul(&bytes, effective->style_count, sizeof(*base)))
        r = -EOVERFLOW;
    else if (!r && bytes && !(base = malloc(bytes)))
        r = -ENOMEM;
    for (uint32_t i = 0; !r && i < effective->style_count; ++i)
        base[i] = effective->styles[i].source;
    if (!r)
        r = gb_style_engine_create(&v->styles, generation->declarations, base,
                                   effective->style_count, d->options.view_bytes);
    free(base);
    if (!r)
        r = popup ? gb_view_state_create_popup(&v->state, generation->program, effective->view,
                                               d->epochs, d->options.view_bytes, row)
                  : gb_view_state_create(&v->state, generation->program, effective->view, d->epochs,
                                         d->options.view_bytes);
    if (!r)
        r = gb_pacing_output_init(&v->output, &d->pacing);
    if (!r && row.owner)
        r = attach(v, row.source);
    if (r) {
        if (v->output.registry) {
            int closed = gb_pacing_output_close(&v->output);
            if (!closed)
                closed = gb_pacing_output_finish(&v->output);
            if (closed)
                abort();
        }
        gb_view_state_destroy(&v->state);
        gb_style_engine_destroy(&v->styles);
        free(v->observations);
        free(v->inputs);
        free(v);
        return r;
    }
    ++generation->references;
    v->next = d->views;
    d->views = v;
    *out = v;
    return 0;
}
int gb_dashboard_view_create(struct gb_dashboard_view **out, struct gb_dashboard *d,
                             uint64_t context, const struct gb_output_effective *effective,
                             void (*notify)(void *), void *owner)
{
    if (!d || !effective)
        return -EINVAL;
    struct gb_dashboard_generation *generation =
        d->candidate && effective->owner == d->candidate->declarations ? d->candidate : d->active;
    uint64_t seat_ctx = d->seat_count ? d->seat_contexts[0] : 0;
    return view_create_in(out, d, context, seat_ctx, effective, generation, (struct gb_view_row){},
                          false, notify, owner);
}
int gb_dashboard_view_set_seat(struct gb_dashboard_view *v, uint64_t seat_context)
{
    if (!v)
        return -EINVAL;
    if (v->seat_context == seat_context)
        return 0;
    gb_view_topology_release(v->observation_topology);
    v->observation_topology = nullptr;
    v->seat_context = seat_context;
    struct gb_dashboard *d = v->dashboard;
    const struct gb_declarations *decl = v->generation->declarations;
    bool rebound = false;
    for (uint32_t i = 0; i < v->generation->source_count; ++i) {
        if (v->observations[i].lease.registry &&
            gb_declarations_provider(decl, v->generation->sources[i].provider)->scope ==
                GB_SCOPE_SEAT) {
            int r = detach(d, &v->observations[i]);
            if (r)
                return r;
            rebound = true;
        }
    }
    for (struct widget_obs *wb = v->widgets; wb; wb = wb->next) {
        if (wb->obs.lease.registry &&
            gb_declarations_provider(decl, wb->provider)->scope == GB_SCOPE_SEAT) {
            int r = detach(d, &wb->obs);
            if (r)
                return r;
            gb_model_release(wb->last_model);
            wb->last_model = nullptr;
            wb->last_epoch = 0;
            rebound = true;
        }
    }
    if (rebound)
        changed(v);
    return 0;
}
uint64_t gb_dashboard_view_seat(const struct gb_dashboard_view *v)
{
    return v ? v->seat_context : 0;
}
int gb_dashboard_popup_view_create(struct gb_dashboard_view **out, struct gb_dashboard_view *parent,
                                   const struct gb_output_effective *e, struct gb_view_row row,
                                   void (*notify)(void *), void *owner)
{
    if (!parent)
        return -ESTALE;
    return view_create_in(out, parent->dashboard, parent->context, parent->seat_context, e,
                          parent->generation, row, true, notify, owner);
}
int gb_dashboard_popup_view_create_seat(struct gb_dashboard_view **out,
                                        struct gb_dashboard_view *parent, uint64_t seat_context,
                                        const struct gb_output_effective *e, struct gb_view_row row,
                                        void (*notify)(void *), void *owner)
{
    if (!parent)
        return -ESTALE;
    return view_create_in(out, parent->dashboard, parent->context,
                          seat_context ? seat_context : parent->seat_context, e, parent->generation,
                          row, true, notify, owner);
}
static int capture_inputs(struct gb_dashboard_view *v)
{
    int r = 0;
    for (uint32_t i = 0; i < v->generation->source_count; ++i) {
        v->inputs[i] = (struct gb_view_input){};
        struct observation *o = &v->observations[i];
        o->capture = (struct gb_pacing_capture){};
        if (r || !o->lease.registry)
            continue;
        struct gb_configured_status status;
        r = gb_scopes_instance_status(&o->lease, &status);
        if (r)
            continue;
        bool stale = true;
        struct gb_model *model = nullptr;
        if (v->generation->sources[i].model) {
            r = gb_scopes_capture_model(&o->lease, v->generation->sources[i].name, &v->output,
                                        &o->subscription, &model, &stale, &o->capture);
            if (r == -EXDEV) {
                r = gb_model_subscription_release(&o->subscription);
                if (!r)
                    r = gb_scopes_capture_model(&o->lease, v->generation->sources[i].name,
                                                &v->output, &o->subscription, &model, &stale,
                                                &o->capture);
            }
            if (r == -ESHUTDOWN || r == -ENOENT) {
                int rel = gb_model_subscription_release(&o->subscription);
                if (rel)
                    r = rel;
                else
                    r = gb_scopes_model(&o->lease, v->generation->sources[i].name, &model, &stale);
            }
        } else
            stale = !status.initialized || status.closing || status.closed || status.error ||
                    status.module.provider.fatal_error;
        if (r == -ENOENT)
            r = 0;
        v->inputs[i] = (struct gb_view_input){model, status.provider_epoch, stale};
    }
    if (!r)
        r = gb_view_state_begin(v->state, v->inputs, v->generation->source_count);
    v->acknowledgment_count = v->acknowledgment_cursor = 0;
    for (uint32_t i = 0; i < v->generation->source_count; ++i) {
        gb_model_release(v->inputs[i].model);
        if (r >= 0 && v->observations[i].capture.model.epoch) {
            /* The packed prefix never reaches an input whose reference has
             * not yet been released. Byte copies avoid typed-aliasing rules. */
            memcpy((uint8_t *)v->inputs + (size_t)v->acknowledgment_count++ * sizeof(i), &i,
                   sizeof(i));
        }
    }
    return r;
}
static bool cfg_key_eq(struct gb_bytes k, const char *lit)
{
    size_t n = strlen(lit);
    return k.length == n && !memcmp(k.data, lit, n);
}
static void free_widget_list(struct gb_dashboard *d, struct widget_obs **head)
{
    while (*head) {
        struct widget_obs *wb = *head;
        *head = wb->next;
        (void)detach(d, &wb->obs);
        gb_model_release(wb->last_model);
        gb_model_release(wb->captured_model);
        gb_model_release(wb->console);
        free(wb->nodes);
        free(wb);
    }
}
static int prepare_static_image_payload(struct gb_dashboard *d, const struct gb_declarations *decl,
                                        const struct gb_decl_node *def, uint8_t **out_buf,
                                        uint32_t *out_len)
{
    *out_buf = nullptr;
    *out_len = 0;
    if (def->widget.config == GB_SCHEMA_NONE)
        return -ENOENT;
    const struct gb_config *in = gb_declarations_input(decl);
    struct gb_config_value tbl;
    int r = gb_config_get(in, def->widget.config, &tbl);
    if (r || tbl.kind != GB_CONFIG_TABLE)
        return r ? r : -EINVAL;
    struct gb_bytes path_str = {}, name_str = {}, theme_str = {};
    uint64_t icon_size = 24;
    for (uint32_t i = 0; i < tbl.children.count; ++i) {
        uint32_t id = tbl.children.first + i;
        struct gb_config_value v;
        if (gb_config_get(in, id, &v))
            continue;
        if ((cfg_key_eq(v.key, "path") || cfg_key_eq(v.key, "source")) &&
            v.kind == GB_CONFIG_STRING)
            path_str = v.text;
        else if (cfg_key_eq(v.key, "name") && v.kind == GB_CONFIG_STRING)
            name_str = v.text;
        else if (cfg_key_eq(v.key, "theme") && v.kind == GB_CONFIG_STRING)
            theme_str = v.text;
        else if (cfg_key_eq(v.key, "size"))
            (void)gb_config_u64(in, id, &icon_size);
    }
    if (path_str.length) {
        enum gb_path_location loc = GB_PATH_CONFIG;
        struct gb_bytes rel = path_str;
        if (rel.length >= 7 && !memcmp(rel.data, "bundle:", 7)) {
            rel.data += 7;
            rel.length -= 7;
            loc = GB_PATH_BUNDLE;
        } else if (rel.data[0] == '/')
            loc = GB_PATH_ABSOLUTE;
        if (!rel.length || rel.length >= 4096 || memchr(rel.data, 0, rel.length))
            return -EINVAL;
        char cpath[4096];
        memcpy(cpath, rel.data, rel.length);
        cpath[rel.length] = '\0';
        int fd = -1;
        if (loc == GB_PATH_BUNDLE) {
            if (d->options.modules.bundle_directory < 0)
                return -EBADF;
            struct open_how how = {.flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK,
                                   .resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS};
            long opened =
                syscall(SYS_openat2, d->options.modules.bundle_directory, cpath, &how, sizeof(how));
            fd = opened < 0 ? -1 : (int)opened;
        } else if (loc == GB_PATH_CONFIG) {
            int dirfd = d->options.modules.config_directory >= 0
                            ? d->options.modules.config_directory
                            : AT_FDCWD;
            fd = openat(dirfd, cpath, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        } else {
            fd = open(cpath, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        }
        if (fd < 0)
            return -errno;
        struct stat st;
        if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
            st.st_size > (16 << 20)) {
            int err = !S_ISREG(st.st_mode) ? -EINVAL : st.st_size > (16 << 20) ? -EFBIG : -ENOENT;
            (void)close(fd);
            return err;
        }
        uint32_t flen = (uint32_t)st.st_size;
        uint8_t *buf = malloc(flen);
        if (!buf) {
            (void)close(fd);
            return -ENOMEM;
        }
        uint32_t got = 0;
        while (got < flen) {
            ssize_t n = read(fd, buf + got, flen - got);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                int err = -errno;
                free(buf);
                (void)close(fd);
                return err;
            }
            if (!n)
                break;
            got += (uint32_t)n;
        }
        (void)close(fd);
        if (got != flen) {
            free(buf);
            return -EIO;
        }
        *out_buf = buf;
        *out_len = flen;
        return 0;
    }
    if (name_str.length && name_str.length <= 255 && theme_str.length <= 63) {
        if (icon_size == 0)
            icon_size = 24;
        if (icon_size > 512)
            icon_size = 512;
        uint32_t total = GB_ICON_QUERY_HEADER + theme_str.length + name_str.length;
        uint8_t *buf = calloc(1, total);
        if (!buf)
            return -ENOMEM;
        gb_put_u32(buf, GB_ICON_QUERY_MAGIC);
        buf[4] = (uint8_t)(icon_size & 0xffu);
        buf[5] = (uint8_t)((icon_size >> 8) & 0xffu);
        buf[6] = 1;
        buf[7] = 0;
        buf[8] = 0;
        buf[9] = (uint8_t)theme_str.length;
        buf[10] = (uint8_t)(name_str.length & 0xffu);
        buf[11] = (uint8_t)((name_str.length >> 8) & 0xffu);
        if (theme_str.length)
            memcpy(buf + GB_ICON_QUERY_HEADER, theme_str.data, theme_str.length);
        memcpy(buf + GB_ICON_QUERY_HEADER + theme_str.length, name_str.data, name_str.length);
        *out_buf = buf;
        *out_len = total;
        return 0;
    }
    return -ENOENT;
}
static struct static_image_entry *ensure_static_image(struct gb_dashboard *d,
                                                      const struct gb_declarations *decl,
                                                      uint32_t def_id,
                                                      const struct gb_decl_node *def)
{
    for (struct static_image_entry *e = d->static_images; e; e = e->next)
        if (e->declarations == decl && e->def_id == def_id)
            return e;
    if (def->widget.config == GB_SCHEMA_NONE)
        return nullptr;
    struct static_image_entry *e = calloc(1, sizeof(*e));
    if (!e)
        return nullptr;
    e->declarations = decl;
    e->def_id = def_id;
    int r = prepare_static_image_payload(d, decl, def, &e->upload_bytes, &e->upload_len);
    e->state = r ? SIMG_FAILED : SIMG_PENDING;
    e->next = d->static_images;
    d->static_images = e;
    return e;
}
static int reconcile(struct gb_dashboard_view *v, const struct gb_view_topology *topology)
{
    if (v->observation_topology == topology)
        return 0;
    gb_view_topology_release(v->observation_topology);
    v->observation_topology = nullptr;
    struct gb_dashboard *d = v->dashboard;
    const struct gb_declarations *decl = v->generation->declarations;
    bool modified = false;
    for (uint32_t i = 0; i < v->generation->source_count; ++i) {
        const uint64_t *texts;
        uint64_t count;
        int r = gb_view_topology_consumers(topology, i, &texts, &count);
        if (r)
            return r;
        bool needed = (v->root_row.owner && v->root_row.source == i) || count ||
                      gb_view_topology_repeats_source(topology, i) ||
                      gb_view_topology_action_source(topology, i);
        if (needed && !v->observations[i].lease.registry) {
            r = attach(v, i);
            if (r)
                return r;
            modified = true;
        } else if (!needed && v->observations[i].lease.registry) {
            r = detach(d, &v->observations[i]);
            if (r)
                return r;
            modified = true;
        }
    }
    for (struct widget_obs *wb = v->widgets; wb; wb = wb->next)
        wb->node_count = 0;
    uint64_t ncount = gb_view_topology_count(topology);
    const struct gb_view_node *nodes = gb_view_topology_nodes(topology);
    for (uint64_t n = 0; n < ncount; ++n) {
        enum gb_view_kind kind = gb_view_node_kind(&nodes[n]);
        uint32_t def_id = gb_view_node_definition(&nodes[n]);
        const struct gb_decl_node *def = gb_declarations_node(decl, def_id);
        if (kind == GB_VIEW_IMAGE && !(def->flags & GB_NODE_CONTENT_PLAN)) {
            (void)ensure_static_image(d, decl, def_id, def);
            continue;
        }
        if (kind != GB_VIEW_PROVIDER)
            continue;
        struct gb_bytes tname = GB_BYTES_LITERAL("widget");
        bool def_tbl = true;
        if (def->widget.representation != GB_SCHEMA_NONE) {
            struct gb_config_value tv;
            if (!gb_config_get(gb_declarations_input(decl), def->widget.representation, &tv) &&
                tv.kind == GB_CONFIG_STRING && tv.text.length) {
                tname = tv.text;
                def_tbl = false;
            }
        }
        struct widget_obs key = {
            .provider = def->widget.provider, .default_table = def_tbl, .table = tname};
        struct widget_obs *wb = RB_FIND(widget_index, &v->widgets_by_table, &key);
        if (!wb) {
            wb = calloc(1, sizeof(*wb));
            if (!wb)
                return -ENOMEM;
            wb->provider = def->widget.provider;
            wb->table = tname;
            wb->default_table = def_tbl;
            RB_INSERT(widget_index, &v->widgets_by_table, wb);
            wb->next = v->widgets;
            v->widgets = wb;
        }
        if (wb->node_count == wb->node_capacity) {
            size_t capacity = wb->node_capacity ? wb->node_capacity * 2 : 1;
            if (capacity < wb->node_capacity)
                return -EOVERFLOW;
            uint64_t *nodes_for_table = reallocarray(wb->nodes, capacity, sizeof(*wb->nodes));
            if (!nodes_for_table)
                return -ENOMEM;
            wb->nodes = nodes_for_table;
            wb->node_capacity = capacity;
        }
        wb->nodes[wb->node_count++] = n;
        if (!wb->obs.lease.registry) {
            int r = attach_provider_lease(v, wb->provider, &wb->obs);
            if (r)
                return r;
            modified = true;
        }
    }
    for (struct widget_obs **at = &v->widgets; *at;) {
        struct widget_obs *wb = *at;
        if (!wb->node_count) {
            *at = wb->next;
            RB_REMOVE(widget_index, &v->widgets_by_table, wb);
            int r = detach(d, &wb->obs);
            gb_model_release(wb->last_model);
            gb_model_release(wb->captured_model);
            gb_model_release(wb->console);
            free(wb->nodes);
            free(wb);
            if (r)
                return r;
            modified = true;
        } else
            at = &wb->next;
    }
    gb_view_topology_acquire(topology);
    v->observation_topology = topology;
    return modified ? 1 : 0;
}
static int capture_widget_obs(struct gb_dashboard_view *v, struct widget_obs *wb)
{
    gb_model_release(wb->captured_model);
    wb->captured_model = nullptr;
    wb->captured_epoch = 0;
    wb->obs.capture = (struct gb_pacing_capture){};
    wb->ack_pending = false;
    if (!wb->obs.lease.registry)
        return 0;
    struct gb_configured_status status;
    int r = gb_scopes_instance_status(&wb->obs.lease, &status);
    if (r)
        return r;
    wb->captured_epoch = status.provider_epoch;
    static const struct gb_bytes fallbacks[3] = {
        {(const uint8_t *)"widget", 6},
        {(const uint8_t *)"console_spans", 13},
        {(const uint8_t *)"subtree", 7},
    };
    unsigned tries = wb->default_table ? (wb->resolved_table.length ? 4u : 3u) : 1u;
    for (unsigned t = 0; t < tries; ++t) {
        struct gb_bytes name;
        if (!wb->default_table)
            name = wb->table;
        else if (wb->resolved_table.length) {
            if (t == 0)
                name = wb->resolved_table;
            else {
                name = fallbacks[t - 1];
                if (name.length == wb->resolved_table.length &&
                    !memcmp(name.data, wb->resolved_table.data, name.length))
                    continue;
            }
        } else
            name = fallbacks[t];
        bool stale = true;
        struct gb_model *m = nullptr;
        r = gb_scopes_capture_model(&wb->obs.lease, name, &v->output, &wb->obs.subscription, &m,
                                    &stale, &wb->obs.capture);
        if (r == -EXDEV) {
            r = gb_model_subscription_release(&wb->obs.subscription);
            if (!r)
                r = gb_scopes_capture_model(&wb->obs.lease, name, &v->output, &wb->obs.subscription,
                                            &m, &stale, &wb->obs.capture);
        }
        if (r == -ESHUTDOWN || r == -ENOENT) {
            int rel = gb_model_subscription_release(&wb->obs.subscription);
            if (rel)
                r = rel;
            else
                r = gb_scopes_model(&wb->obs.lease, name, &m, &stale);
        }
        if (!r && m) {
            if (wb->default_table)
                wb->resolved_table = name;
            wb->captured_model = m;
            wb->ack_pending = wb->obs.capture.model.epoch != 0;
            return 0;
        }
        gb_model_release(m);
        if (r && r != -ENOENT)
            return r;
    }
    return 0;
}
static bool console_cursor(const struct gb_model *console, struct gb_provider_cursor *cursor)
{
    uint32_t cur, id;
    if (!console || gb_model_find_column(console, GB_BYTES_LITERAL("cursor"), &cur))
        return false;
    bool has_id = !gb_model_find_column(console, GB_BYTES_LITERAL("id"), &id);
    for (uint32_t row = 0; row < gb_model_rows(console); ++row) {
        struct gb_model_value value;
        if (gb_model_get(console, row, cur, &value) || !value.present ||
            value.kind != GB_VALUE_U64 || value.integer > UINT32_MAX)
            continue;
        uint32_t col = (uint32_t)value.integer;
        uint64_t index = row;
        if (has_id && !gb_model_get(console, row, id, &value) && value.present &&
            value.kind == GB_VALUE_U64)
            index = value.integer;
        if (index <= UINT32_MAX) {
            *cursor = (struct gb_provider_cursor){(uint32_t)index, col};
            return true;
        }
    }
    return false;
}
static bool refresh_widget_cursor(struct widget_obs *wb)
{
    struct gb_model *console = nullptr;
    bool stale;
    if (wb->obs.lease.registry && wb->captured_model)
        (void)gb_scopes_model(&wb->obs.lease, GB_BYTES_LITERAL("console"), &console, &stale);
    if (console == wb->console) {
        gb_model_release(console);
        return false;
    }
    gb_model_release(wb->console);
    wb->console = console;
    struct gb_provider_cursor cursor = {};
    bool present = console_cursor(console, &cursor);
    bool changed =
        wb->has_cursor != present ||
        (present && (wb->cursor.row != cursor.row || wb->cursor.column != cursor.column));
    wb->has_cursor = present;
    wb->cursor = cursor;
    return changed;
}
static int sync_external_presentation(struct gb_dashboard_view *v,
                                      const struct gb_view_snapshot *snapshot,
                                      struct gb_presentation_state *target, bool force_all,
                                      bool *changed_out)
{
    if (changed_out)
        *changed_out = false;
    struct gb_dashboard *d = v->dashboard;
    const struct gb_declarations *decl = v->generation->declarations;
    const struct gb_view_topology *topology = gb_view_snapshot_topology(snapshot);
    uint64_t ncount = gb_view_topology_count(topology);
    const struct gb_view_node *nodes = gb_view_topology_nodes(topology);
    bool any = false;
    if (force_all || v->static_images_dirty) {
        for (uint64_t n = 0; n < ncount; ++n) {
            if (gb_view_node_kind(&nodes[n]) != GB_VIEW_IMAGE)
                continue;
            uint32_t def_id = gb_view_node_definition(&nodes[n]);
            const struct gb_decl_node *def = gb_declarations_node(decl, def_id);
            if (def->flags & GB_NODE_CONTENT_PLAN)
                continue;
            struct static_image_entry *se = ensure_static_image(d, decl, def_id, def);
            if (se && se->state == SIMG_READY && se->asset &&
                !gb_presentation_bind_static_image(target, n, se->asset))
                any = true;
        }
    }
    for (struct widget_obs *wb = v->widgets; wb; wb = wb->next) {
        int r = capture_widget_obs(v, wb);
        if (r)
            return r;
        bool cursor_changed = refresh_widget_cursor(wb);
        bool same_model = !force_all && wb->captured_model == wb->last_model &&
                          wb->captured_epoch == wb->last_epoch;
        if (!same_model || cursor_changed || wb->retry_projection) {
            enum gb_provider_update_kind kind = !same_model      ? GB_PROVIDER_MODEL_REPLACE
                                                : cursor_changed ? GB_PROVIDER_CURSOR_MOVE
                                                                 : GB_PROVIDER_MODEL_RETRY;
            struct gb_provider_update update = {};
            int mr = gb_presentation_set_provider_models(
                target, wb->nodes, wb->node_count, wb->captured_model,
                wb->has_cursor ? &wb->cursor : nullptr, kind, &update);
            if (mr < 0 && wb->reported != mr)
                fprintf(stderr,
                        "gaybar: provider %u view node %llu rejected GWP1 model (%d); "
                        "retaining previous subtree\n",
                        wb->provider, (unsigned long long)update.rejected_view, mr);
            wb->reported = mr;
            wb->retry_projection = update.retryable;
            any |= update.applied != 0;
        }
        gb_model_release(wb->last_model);
        wb->last_model = wb->captured_model;
        wb->last_epoch = wb->captured_epoch;
        wb->captured_model = nullptr;
    }
    if (force_all || v->scrolls_dirty) {
        for (uint32_t i = 0; i < v->scroll_count; ++i) {
            if (v->scrolls[i].node < ncount &&
                !gb_presentation_set_scroll(target, v->scrolls[i].node, v->scrolls[i].x,
                                            v->scrolls[i].y))
                any = true;
        }
        v->scrolls_dirty = false;
    }
    if (force_all || v->followers_dirty) {
        for (uint32_t i = 0; i < v->follower_count; ++i) {
            if (v->followers[i].follower_view < ncount &&
                gb_presentation_set_follower_target(target, v->followers[i].follower_view,
                                                    v->followers[i].target_view) > 0)
                any = true;
        }
        v->followers_dirty = false;
    }
    if (force_all || v->pointer_dirty) {
        int pr = gb_presentation_set_pointer_state(target, v->hovered_identity, v->active_identity);
        if (pr < 0)
            return pr;
        if (pr > 0)
            any = true;
        v->pointer_dirty = false;
    }
    v->static_images_dirty = false;
    if (changed_out)
        *changed_out = any;
    return 0;
}
int gb_dashboard_view_pointer_state(struct gb_dashboard_view *v, uint64_t hovered_identity,
                                    uint64_t active_identity)
{
    if (!v)
        return -EINVAL;
    if (v->hovered_identity == hovered_identity && v->active_identity == active_identity)
        return 0;
    v->hovered_identity = hovered_identity;
    v->active_identity = active_identity;
    v->pointer_dirty = true;
    changed(v);
    return 1;
}
int gb_dashboard_view_scroll(struct gb_dashboard_view *v, uint64_t view_node, double scroll_x,
                             double scroll_y)
{
    if (!v || !isfinite(scroll_x) || !isfinite(scroll_y))
        return -EINVAL;
    if (scroll_x < 0.0)
        scroll_x = 0.0;
    if (scroll_y < 0.0)
        scroll_y = 0.0;
    for (uint32_t i = 0; i < v->scroll_count; ++i) {
        if (v->scrolls[i].node == view_node) {
            if (fabs(v->scrolls[i].x - scroll_x) < 1e-6 && fabs(v->scrolls[i].y - scroll_y) < 1e-6)
                return 0;
            v->scrolls[i].x = scroll_x;
            v->scrolls[i].y = scroll_y;
            v->scrolls_dirty = true;
            changed(v);
            return 1;
        }
    }
    if (v->scroll_count == v->scroll_capacity) {
        uint32_t cap = v->scroll_capacity ? v->scroll_capacity * 2u : 4u;
        size_t bytes;
        if (cap < v->scroll_count || ckd_mul(&bytes, cap, sizeof(*v->scrolls)))
            return -EOVERFLOW;
        void *grown = realloc(v->scrolls, bytes);
        if (!grown)
            return -ENOMEM;
        v->scrolls = grown;
        v->scroll_capacity = cap;
    }
    v->scrolls[v->scroll_count++] = (struct scroll_offset){view_node, scroll_x, scroll_y};
    v->scrolls_dirty = true;
    changed(v);
    return 1;
}
int gb_dashboard_view_follower_target(struct gb_dashboard_view *v, uint64_t follower_view,
                                      uint64_t target_view)
{
    if (!v)
        return -EINVAL;
    for (uint32_t i = 0; i < v->follower_count; ++i) {
        if (v->followers[i].follower_view == follower_view) {
            if (v->followers[i].target_view == target_view)
                return 0;
            v->followers[i].target_view = target_view;
            v->followers_dirty = true;
            changed(v);
            return 1;
        }
    }
    if (v->follower_count == v->follower_capacity) {
        uint32_t cap = v->follower_capacity ? v->follower_capacity * 2u : 4u;
        size_t bytes;
        if (cap < v->follower_count || ckd_mul(&bytes, cap, sizeof(*v->followers)))
            return -EOVERFLOW;
        void *grown = realloc(v->followers, bytes);
        if (!grown)
            return -ENOMEM;
        v->followers = grown;
        v->follower_capacity = cap;
    }
    v->followers[v->follower_count++] = (struct follower_override){follower_view, target_view};
    v->followers_dirty = true;
    changed(v);
    return 1;
}
static int acknowledge_widgets(struct gb_dashboard_view *v, bool *obsolete)
{
    for (struct widget_obs *wb = v->widgets; wb; wb = wb->next) {
        if (!wb->ack_pending)
            continue;
        wb->ack_pending = false;
        int r = gb_model_subscription_acknowledge(&wb->obs.subscription, wb->obs.capture);
        if (r == -ESTALE || r == -ESHUTDOWN)
            *obsolete = true;
        else if (r)
            return r;
    }
    return 0;
}
int gb_dashboard_view_progress(struct gb_dashboard_view *v, uint32_t steps)
{
    if (!v || v->dashboard->stopping)
        return 0;
    struct gb_dashboard *d = v->dashboard;
    int r = 0;
    if (v->acknowledging) {
        bool obsolete = false;
        for (uint32_t i = 0; i < steps && v->acknowledgment_cursor < v->acknowledgment_count; ++i) {
            uint32_t index;
            memcpy(&index,
                   (const uint8_t *)v->inputs + (size_t)v->acknowledgment_cursor++ * sizeof(index),
                   sizeof(index));
            struct observation *o = &v->observations[index];
            r = gb_model_subscription_acknowledge(&o->subscription, o->capture);
            if (r == -ESTALE || r == -ESHUTDOWN)
                obsolete = true;
            else if (r)
                return r;
        }
        if (v->acknowledgment_cursor == v->acknowledgment_count) {
            r = acknowledge_widgets(v, &obsolete);
            if (r)
                return r;
        }
        if (obsolete)
            changed(v);
        v->acknowledging = v->acknowledgment_cursor != v->acknowledgment_count;
        return 1;
    }
    if (v->building_text) {
        struct gb_presentation_state *target = v->candidate ? v->candidate : v->text;
        r = gb_presentation_progress(target, steps);
        if (!r)
            return 1;
        if (r < 0) {
            v->error = gb_presentation_error(target);
            gb_presentation_state_destroy(&v->candidate);
        } else {
            if (v->candidate) {
                gb_presentation_state_destroy(&v->text);
                v->text = v->candidate;
                v->candidate = nullptr;
                v->text_tree = v->tree;
            }
            v->error = (struct gb_style_error){0};
            bool has_widget_ack = false;
            for (const struct widget_obs *wb = v->widgets; wb; wb = wb->next)
                has_widget_ack |= wb->ack_pending;
            v->acknowledging = v->acknowledgment_count != 0 || has_widget_ack;
            if (r >= 2 && v->notify)
                v->notify(v->owner);
        }
        v->building_text = false;
        gb_view_snapshot_release(v->pending);
        v->pending = nullptr;
        return r < 0 ? r : 1;
    }
    if (!v->building_view) {
        if (!v->dirty)
            return 0;
        v->dirty = false;
        if (v->text && !v->observation_topology) {
            struct gb_view_snapshot *snap = gb_view_state_snapshot(v->state);
            if (snap) {
                r = reconcile(v, gb_view_snapshot_topology(snap));
                gb_view_snapshot_release(snap);
                if (r < 0)
                    return r;
            }
        }
        r = capture_inputs(v);
        if (r < 0)
            return r;
        if (r == 1 && v->text) {
            if (v->widgets || v->static_images_dirty || v->scrolls_dirty || v->followers_dirty ||
                v->pointer_dirty) {
                struct gb_view_snapshot *snap = gb_view_state_snapshot(v->state);
                if (snap) {
                    bool ext_changed = false;
                    int sr = sync_external_presentation(v, snap, v->text, false, &ext_changed);
                    if (sr < 0) {
                        gb_view_snapshot_release(snap);
                        return sr;
                    }
                    if (ext_changed) {
                        int br = gb_presentation_begin(v->text, snap);
                        if (br < 0) {
                            gb_view_snapshot_release(snap);
                            return br;
                        }
                        if (!br) {
                            v->pending = snap;
                            v->building_text = true;
                            return 1;
                        }
                    }
                    gb_view_snapshot_release(snap);
                }
            }
            bool obs = false;
            r = acknowledge_widgets(v, &obs);
            if (r)
                return r;
            if (obs)
                changed(v);
            v->acknowledging = v->acknowledgment_count != 0;
            return v->acknowledging;
        }
        v->building_view = r == 0;
    }
    if (v->building_view) {
        r = gb_view_state_progress(v->state, steps);
        if (!r)
            return 1;
        v->building_view = false;
        if (r < 0) {
            struct gb_view_error error = gb_view_state_error(v->state);
            v->error = (struct gb_style_error){r, error.source, error.source};
            return r;
        }
    }
    struct gb_view_snapshot *snapshot = gb_view_state_snapshot(v->state);
    r = reconcile(v, gb_view_snapshot_topology(snapshot));
    if (r > 0) {
        v->dirty = true;
        gb_view_snapshot_release(snapshot);
        return 1;
    }
    if (!r)
        r = gb_style_sheet_prepare(v->styles, snapshot, &v->sheet, &v->error);
    if (!r)
        r = gb_box_tree_prepare(v->sheet, d->options.view_bytes, &v->tree, &v->error);
    bool fresh_candidate = false;
    if (!r && (!v->text || v->text_tree != v->tree)) {
        struct gb_presentation_program *program = nullptr;
        r = gb_presentation_program_create(&program, v->tree, snapshot, d->options.view_bytes,
                                           &v->error);
        if (!r)
            r = gb_presentation_state_create(&v->candidate, program, d->epochs, d->texts,
                                             d->options.output_bytes, d->options.view_bytes);
        gb_presentation_program_release(program);
        fresh_candidate = !r;
    }
    if (!r) {
        struct gb_presentation_state *target = v->candidate ? v->candidate : v->text;
        r = sync_external_presentation(v, snapshot, target, fresh_candidate, nullptr);
    }
    if (!r)
        r = gb_presentation_begin(v->candidate ? v->candidate : v->text, snapshot);
    if (r < 0) {
        if (!v->error.error)
            v->error = (struct gb_style_error){r, GB_SCHEMA_NONE, GB_SCHEMA_NONE};
        gb_presentation_state_destroy(&v->candidate);
        gb_view_snapshot_release(snapshot);
        return r;
    }
    v->pending = snapshot;
    v->building_text = true;
    return 1;
}
struct gb_presentation_snapshot *gb_dashboard_view_capture(struct gb_dashboard_view *v)
{
    return v ? gb_presentation_capture(v->text) : nullptr;
}
struct gb_style_error gb_dashboard_view_error(const struct gb_dashboard_view *v)
{
    return v ? v->error : (struct gb_style_error){-EINVAL, GB_SCHEMA_NONE, GB_SCHEMA_NONE};
}
int gb_dashboard_view_output(struct gb_dashboard_view *v, uint64_t frames, bool available)
{
    if (!v)
        return -EINVAL;
    return gb_pacing_output_update(&v->output, frames, available && !v->dashboard->stopping);
}
int gb_dashboard_view_retry(struct gb_dashboard_view *v)
{
    return v ? gb_pacing_output_retry(&v->output) : -EINVAL;
}
int gb_dashboard_probe(struct gb_dashboard *d, void **owner, uint64_t *after)
{
    if (!d || !owner || !after)
        return -EINVAL;
    struct gb_pacing_output *output;
    int r = gb_pacing_probe(&d->pacing, 64, &output);
    if (r == 1) {
        /* This registry contains only the embedded outputs of its live views. */
        struct gb_dashboard_view *v =
            (struct gb_dashboard_view *)((uint8_t *)output -
                                         offsetof(struct gb_dashboard_view, output));
        if (v->dashboard != d)
            abort();
        *owner = v->owner;
        *after = output->frame;
    }
    return r;
}
int gb_dashboard_view_probe(struct gb_dashboard_view *v)
{
    return v ? gb_pacing_probe_validate(&v->output) : -EINVAL;
}
int gb_dashboard_view_destroy(struct gb_dashboard_view **handle)
{
    if (!handle || !*handle)
        return handle ? 0 : -EINVAL;
    struct gb_dashboard_view *v = *handle;
    struct gb_dashboard *d = v->dashboard;
    int result = 0;
    if (gb_pacing_output_close(&v->output))
        abort();
    for (uint32_t i = 0; i < v->generation->source_count; ++i) {
        int r = detach(d, &v->observations[i]);
        if (!result)
            result = r;
    }
    free_widget_list(d, &v->widgets);
    gb_view_topology_release(v->observation_topology);
    gb_presentation_state_destroy(&v->candidate);
    gb_presentation_state_destroy(&v->text);
    gb_view_snapshot_release(v->pending);
    gb_view_state_destroy(&v->state);
    gb_box_tree_release(v->tree);
    gb_style_sheet_release(v->sheet);
    gb_style_engine_destroy(&v->styles);
    if (gb_pacing_output_finish(&v->output))
        abort();
    struct gb_dashboard_view **link = &d->views;
    while (*link != v)
        link = &(*link)->next;
    *link = v->next;
    free(v->scrolls);
    free(v->followers);
    free(v->observations);
    free(v->inputs);
    release_generation(v->generation);
    free(v);
    *handle = nullptr;
    return result;
}
static int progress_static_images(struct gb_dashboard *d)
{
    int work = 0;
    if (!d->pixel_service && !d->stopping) {
        bool has_pending = false;
        for (struct static_image_entry *e = d->static_images; e; e = e->next) {
            if (e->state == SIMG_PENDING) {
                if (!d->options.modules.pixels || !*d->options.modules.pixels) {
                    free(e->upload_bytes);
                    e->upload_bytes = nullptr;
                    e->state = SIMG_FAILED;
                } else
                    has_pending = true;
            }
        }
        if (has_pending) {
            if (!d->pixel_pool && gb_pixel_pool_create(&d->pixel_pool, 32u << 20, 256))
                return 0;
            uint64_t px_epoch = 0, now = 0, end = UINT64_MAX;
            if (!gb_epoch_reserve(d->epochs, 1, &px_epoch) && !gb_sys_monotonic(&now)) {
                uint64_t tmo = d->options.timeout_ns ? d->options.timeout_ns : 10'000'000'000ULL;
                if (ckd_add(&end, now, tmo))
                    end = UINT64_MAX - 1;
                struct gb_preparer_limits lim = {.artifact_bytes = 32u << 20,
                                                 .max_input_bytes =
                                                     (256u << 10) + GB_PIXEL_JOB_HEADER,
                                                 .max_output_bytes = 4096};
                int sr = gb_pixel_service_start(&d->pixel_service, d->reactor, px_epoch,
                                                d->options.modules.pixels, &lim, 256, d->pixel_pool,
                                                end);
                if (sr < 0 && !d->pixel_service)
                    return 0;
                ++work;
            }
        }
    }
    if (!d->pixel_service)
        return work;
    int r = gb_pixel_service_progress(d->pixel_service);
    if (r < 0)
        return r;
    work += r;
    struct gb_pixel_service_result res;
    while ((r = gb_pixel_service_next(d->pixel_service, &res)) > 0) {
        ++work;
        struct static_image_entry *e = d->active_static_image;
        if (!e) {
            gb_pixel_asset_release(res.asset);
            continue;
        }
        if (res.status < 0) {
            free(e->upload_bytes);
            e->upload_bytes = nullptr;
            e->state = SIMG_FAILED;
            d->active_static_image = nullptr;
            gb_pixel_asset_release(res.asset);
            continue;
        }
        if (e->state == SIMG_BEGIN_SENT) {
            e->remote_handle = res.handle;
            e->state = SIMG_APPENDING;
        } else if (e->state == SIMG_FINISH_SENT) {
            free(e->upload_bytes);
            e->upload_bytes = nullptr;
            e->asset = res.asset;
            e->state = e->asset ? SIMG_READY : SIMG_FAILED;
            d->active_static_image = nullptr;
            if (e->asset) {
                for (struct gb_dashboard_view *v = d->views; v; v = v->next) {
                    v->static_images_dirty = true;
                    changed(v);
                }
            }
        }
    }
    if (r < 0)
        return r;
    struct gb_pixel_service_status ps = {};
    if (d->stopping || gb_pixel_service_status(d->pixel_service, &ps) || !ps.ready || ps.busy ||
        ps.pending)
        return work;
    if (!d->active_static_image) {
        for (struct static_image_entry *e = d->static_images; e; e = e->next)
            if (e->state == SIMG_PENDING) {
                d->active_static_image = e;
                break;
            }
    }
    struct static_image_entry *e = d->active_static_image;
    if (!e)
        return work;
    uint64_t now = 0, end = UINT64_MAX;
    if (!gb_sys_monotonic(&now) && !ckd_add(&end, now, 10'000'000'000ULL)) {
        uint64_t seq = 0;
        if (e->state == SIMG_PENDING) {
            if (!gb_pixel_service_submit(d->pixel_service, GB_PIXEL_BEGIN_ENCODED, 0, e->upload_len,
                                         (struct gb_bytes){}, end, &seq)) {
                e->state = SIMG_BEGIN_SENT;
                ++work;
            }
        } else if (e->state == SIMG_APPENDING && e->upload_sent < e->upload_len) {
            uint32_t rem = e->upload_len - e->upload_sent;
            uint32_t chunk = rem > ps.max_chunk_bytes ? ps.max_chunk_bytes : rem;
            if (!gb_pixel_service_submit(d->pixel_service, GB_PIXEL_APPEND, e->remote_handle, 0,
                                         (struct gb_bytes){e->upload_bytes + e->upload_sent, chunk},
                                         end, &seq)) {
                e->upload_sent += chunk;
                ++work;
            }
        } else if (e->state == SIMG_APPENDING && e->upload_sent >= e->upload_len) {
            if (!gb_pixel_service_submit(d->pixel_service, GB_PIXEL_FINISH, e->remote_handle, 0,
                                         (struct gb_bytes){}, end, &seq)) {
                e->state = SIMG_FINISH_SENT;
                ++work;
            }
        }
    }
    return work;
}
int gb_dashboard_inspect_providers(struct gb_dashboard *d, gb_dashboard_provider_emit emit,
                                   struct gb_inspect_builder *builder, uint32_t *active_count)
{
    if (active_count)
        *active_count = 0;
    if (!d)
        return 0;
    uint64_t now_ns = 0;
    (void)gb_sys_monotonic(&now_ns);
    const struct gb_declarations *decl = d->active ? d->active->declarations : nullptr;
    uint32_t nprov = decl ? gb_declarations_provider_count(decl) : 0;
    uint32_t count = 0;
    struct tracked_instance *ti;
    RB_FOREACH(ti, tracked_instances, &d->tracked)
    {
        if (ti->closed)
            continue;
        ++count;
        if (!builder || !emit)
            continue;
        struct gb_inspect_provider_entry entry = {.scope = ti->scope,
                                                  .epoch = ti->instance,
                                                  .revision = ti->revision,
                                                  .published_ns = ti->published_ns,
                                                  .now_ns = now_ns,
                                                  .failures = ti->failures,
                                                  .restarts = ti->restarts,
                                                  .error = ti->error,
                                                  .initialized = ti->initialized,
                                                  .stale = !ti->initialized || ti->retiring ||
                                                           ti->error != 0};
        if (decl && ti->provider < nprov) {
            const struct gb_decl_provider *p = gb_declarations_provider(decl, ti->provider);
            const struct gb_decl_provider_plan *plan =
                gb_declarations_provider_plan(decl, ti->provider);
            const char *mpath = gb_declarations_module_path(decl, ti->provider);
            struct gb_config_value pv;
            if (p && !gb_config_get(gb_declarations_input(decl), p->source, &pv))
                entry.name = pv.key;
            if (mpath)
                entry.module_path =
                    (struct gb_bytes){(const uint8_t *)mpath, (uint32_t)strlen(mpath)};
            if (plan) {
                entry.pending_limit = plan->limits.pending_events;
                entry.max_memory_pages = plan->limits.memory_pages;
                entry.model_bytes_limit = plan->limits.model_bytes;
                entry.service_bytes_used = plan->service_bytes;
                entry.service_bytes_limit = d->options.modules.service_budget;
                entry.cpu_share = plan->limits.cpu_share;
                entry.restart_budget =
                    plan->restart.disabled
                        ? 0
                        : (plan->restart.max_attempts ? plan->restart.max_attempts : 3);
            } else {
                const struct gb_decl_runtime *rt = gb_declarations_runtime(decl);
                entry.restart_budget =
                    rt->restart.disabled
                        ? 0
                        : (rt->restart.max_attempts ? rt->restart.max_attempts : 3);
            }
        }
        struct watch wkey = {.instance = ti->instance};
        struct watch *w = RB_FIND(watches, &d->watches, &wkey);
        struct gb_configured_status cs = {};
        bool have_cs = (w && w->first && !gb_scopes_instance_status(&w->first->lease, &cs)) ||
                       !gb_scopes_status_by_id(d->scopes, ti->instance, &cs);
        if (have_cs) {
            entry.epoch = cs.provider_epoch;
            entry.revision = cs.module.provider.revision;
            entry.published_ns = cs.module.provider.published_ns;
            entry.completed_actions = cs.module.provider.completed_actions;
            entry.tables = cs.module.provider.tables;
            entry.model_bytes_used = cs.module.provider.model_bytes;
            entry.queued_events = cs.module.provider.queued_events;
            entry.memory_pages = cs.module.memory_pages
                                     ? cs.module.memory_pages
                                     : (cs.initialized ? entry.max_memory_pages : 0);
            entry.initialized = cs.initialized;
            entry.busy = cs.module.provider.busy;
            entry.quiesced = cs.module.provider.quiesced;
            entry.closed = cs.closed;
            if (cs.error)
                entry.error = cs.error;
            else if (cs.module.provider.fatal_error)
                entry.error = cs.module.provider.fatal_error;
            entry.stale = !cs.initialized || cs.closing || cs.closed || cs.error ||
                          cs.module.provider.fatal_error;
        }
        int r = emit(builder, &entry);
        if (r)
            return r;
    }
    if (active_count)
        *active_count = count;
    return 0;
}
int gb_dashboard_poll_clipboard(struct gb_dashboard *d, uint64_t *last_stamp, uint8_t **out_bytes,
                                uint32_t *out_length)
{
    if (!last_stamp || !out_bytes || !out_length)
        return -EINVAL;
    *out_bytes = nullptr;
    *out_length = 0;
    if (!d || d->stopping)
        return 0;
    if (d->clipboard_seq == *last_stamp)
        return 0;
    struct watch *w;
    uint64_t best_obs = 0;
    struct gb_model *best_model = nullptr;
    uint32_t best_col = 0;
    RB_FOREACH(w, watches, &d->watches)
    {
        if (!w->first)
            continue;
        struct gb_model *m = nullptr;
        bool stale = true;
        if (gb_scopes_model(&w->first->lease, GB_BYTES_LITERAL("clipboard"), &m, &stale) || !m ||
            stale || !gb_model_rows(m)) {
            gb_model_release(m);
            continue;
        }
        uint32_t col = 0;
        if (gb_model_find_column(m, GB_BYTES_LITERAL("text"), &col) &&
            gb_model_find_column(m, GB_BYTES_LITERAL("data"), &col) &&
            gb_model_find_column(m, GB_BYTES_LITERAL("content"), &col)) {
            gb_model_release(m);
            continue;
        }
        uint64_t obs = gb_model_observed(m);
        if (!best_model || obs >= best_obs) {
            gb_model_release(best_model);
            best_model = m;
            best_obs = obs;
            best_col = col;
        } else
            gb_model_release(m);
    }
    *last_stamp = d->clipboard_seq;
    if (!best_model)
        return 0;
    struct gb_model_value val;
    int r = gb_model_get(best_model, 0, best_col, &val);
    if (r || !val.present || val.kind != GB_VALUE_TEXT || !val.text.length) {
        gb_model_release(best_model);
        return 0;
    }
    uint8_t *copy = malloc(val.text.length);
    if (!copy) {
        gb_model_release(best_model);
        return -ENOMEM;
    }
    memcpy(copy, val.text.data, val.text.length);
    *out_bytes = copy;
    *out_length = val.text.length;
    gb_model_release(best_model);
    return 1;
}
int gb_dashboard_progress(struct gb_dashboard *d)
{
    if (!d)
        return 0;
    int r = gb_scopes_progress(d->scopes, 64);
    if (!r)
        r = gb_services_progress(d->services);
    if (r)
        return r;
    int work = gb_pacing_progress(&d->pacing, 64);
    if (work < 0)
        return work;
    int px_work = progress_static_images(d);
    if (px_work < 0)
        return px_work;
    work += px_work;
    struct gb_service_stats available;
    r = gb_services_stats(d->services, &available);
    if (r)
        return r;
    uint64_t remaining = available.ready;
    for (unsigned i = 0; i < 64 && remaining; ++i, --remaining) {
        struct gb_service_result event;
        int got = gb_services_next(d->services, &event);
        if (got < 0)
            return got;
        if (!got) {
            remaining = 0;
            break;
        }
        r = gb_scopes_deliver(d->scopes, &event);
        if (r == -EAGAIN) {
            r = gb_services_defer(d->services, event.owner, event.capability, event.operation);
        } else if (!r)
            ++work;
        if (r)
            return r;
    }
    /* A fully deferred rotation waits for a real owner/worker event. Continue
     * locally only when the bounded pass has not visited all candidates yet. */
    work += remaining != 0;
    struct gb_scope_notice notice;
    int got = 0;
    for (unsigned i = 0; i < 64 && (got = gb_scopes_next(d->scopes, &notice)) > 0; ++i) {
        ++work;
        if (d->candidate &&
            (notice.changes & (GB_SCOPE_CREATED | GB_SCOPE_INITIALIZED | GB_SCOPE_HEALTH |
                               GB_SCOPE_RETIRING | GB_SCOPE_CLOSED)))
            d->candidate->check_admission = true;
        if (!notice.instance) {
            for (struct gb_dashboard_view *v = d->views; v; v = v->next) {
                uint64_t eff_seat = v->seat_context ? v->seat_context
                                    : d->seat_count ? d->seat_contexts[0]
                                                    : d->default_seat;
                if (!notice.context || v->context == notice.context || eff_seat == notice.context)
                    changed(v);
            }
            continue;
        }
        struct tracked_instance tkey = {.instance = notice.instance};
        struct tracked_instance *ti = RB_FIND(tracked_instances, &d->tracked, &tkey);
        int closed_reported = 0;
        uint64_t closed_revision = 0;
        bool closed_initialized = false;
        if (notice.closed) {
            if (ti) {
                closed_reported = ti->reported_error;
                closed_revision = ti->revision;
                closed_initialized = ti->initialized;
                RB_REMOVE(tracked_instances, &d->tracked, ti);
                free(ti);
                ti = nullptr;
            }
        } else {
            if (!ti) {
                ti = calloc(1, sizeof(*ti));
                if (ti) {
                    ti->instance = notice.instance;
                    if (RB_INSERT(tracked_instances, &d->tracked, ti))
                        abort();
                }
            }
            if (ti) {
                if (notice.error && !ti->error) {
                    ++ti->failures;
                    ti->ever_failed = true;
                }
                if ((notice.changes & GB_SCOPE_INITIALIZED) && notice.initialized &&
                    !ti->initialized && ti->ever_failed)
                    ++ti->restarts;
                ti->provider = notice.provider;
                ti->scope = notice.scope;
                ti->error = notice.error;
                ti->initialized = notice.initialized;
                ti->retiring = notice.retiring;
                if (notice.changes & GB_SCOPE_MODEL) {
                    ti->revision = notice.revision;
                    (void)gb_sys_monotonic(&ti->published_ns);
                    ++d->clipboard_seq;
                }
            }
        }
        if ((notice.changes & (GB_SCOPE_ACTION | GB_SCOPE_INITIALIZED | GB_SCOPE_HEALTH |
                               GB_SCOPE_RETIRING | GB_SCOPE_CLOSED)) &&
            d->action_notify)
            d->action_notify(d->action_owner, notice.instance);
        struct watch key = {.instance = notice.instance};
        struct watch *watch = RB_FIND(watches, &d->watches, &key);
        bool was_running = notice.initialized || notice.revision != 0 || closed_initialized ||
                           (ti && ti->initialized) || (watch && watch->initialized);
        int prev_reported = watch ? watch->reported : (ti ? ti->reported_error : closed_reported);
        if (notice.error && notice.error != prev_reported) {
            struct gb_configured_status status = {.error_source = GB_SCHEMA_NONE};
            bool have_status = (watch && watch->first &&
                                !gb_scopes_instance_status(&watch->first->lease, &status)) ||
                               !gb_scopes_status_by_id(d->scopes, notice.instance, &status);
            const char *phase = was_running ? "running" : "admission";
            if (!was_running && have_status) {
                if (status.module.attached)
                    phase = "initialization";
                else if (status.module.provider.epoch)
                    phase = "AOT preparation";
            }
            bool has_model = notice.revision != 0 || closed_revision != 0 ||
                             (ti && ti->revision != 0) ||
                             (have_status && status.module.provider.tables != 0);
            bool in_candidate = false;
            if (d->candidate) {
                for (size_t ei = 0; ei < d->candidate->eager_count; ++ei)
                    if (d->candidate->eager[ei].instance == notice.instance) {
                        in_candidate = true;
                        break;
                    }
                if (!in_candidate && watch) {
                    for (const struct observation *o = watch->first; o; o = o->next)
                        if (o->view && o->view->generation == d->candidate) {
                            in_candidate = true;
                            break;
                        }
                }
            }
            const struct gb_declarations *decl =
                in_candidate ? d->candidate->declarations
                             : (d->active ? d->active->declarations
                                          : (d->candidate ? d->candidate->declarations : nullptr));
            const char *disp_path = (in_candidate && d->candidate_config_path[0])
                                        ? d->candidate_config_path
                                    : d->config_path[0] ? d->config_path
                                                        : "<config>";
            struct gb_bytes pname = {};
            if (decl && notice.provider < gb_declarations_provider_count(decl)) {
                const struct gb_decl_provider *dp = gb_declarations_provider(decl, notice.provider);
                struct gb_config_value pv;
                if (dp && !gb_config_get(gb_declarations_input(decl), dp->source, &pv))
                    pname = pv.key;
            }
            struct gb_wasm_error werr = {};
            bool have_werr =
                !gb_scopes_diagnostic_by_id(d->scopes, notice.instance, &werr) && werr.detail[0];
            const char *err_str = (-notice.error >= 1 && -notice.error <= 4095)
                                      ? strerror(-notice.error)
                                      : "provider error";
            char reason[384];
            if (have_werr)
                snprintf(reason, sizeof(reason), "%s: %s", err_str, werr.detail);
            else
                snprintf(reason, sizeof(reason), "%s", err_str);
            const char *model_note =
                has_model ? " (retaining its last model)" : " (provider inactive)";
            char headline[640];
            if (pname.length)
                snprintf(headline, sizeof(headline), "provider '%.*s' failed during %s: %s%s",
                         (int)pname.length, (const char *)pname.data, phase, reason, model_note);
            else
                snprintf(headline, sizeof(headline), "provider #%u failed during %s: %s%s",
                         notice.provider, phase, reason, model_note);
            bool prev_emitted = gb_diag_was_emitted();
            struct gb_config_value ev = {};
            bool have_ev = false;
            if (decl && have_status && status.error_source != GB_SCHEMA_NONE &&
                !gb_config_get(gb_declarations_input(decl), status.error_source, &ev))
                have_ev = true;
            struct gb_bytes src_bytes = decl ? gb_declarations_source(decl) : (struct gb_bytes){};
            if (have_ev && src_bytes.length && (ev.start || ev.end))
                gb_diag_span(disp_path, src_bytes, ev.start, ev.end, headline, nullptr);
            else
                gb_diag_error("%s", headline);
            if (notice.error == -ENOENT && have_ev && ev.kind == GB_CONFIG_STRING) {
                if (bytes_contains_cstr(ev.text, "guest/workspace.ext4") ||
                    bytes_contains_cstr(ev.text, "assets/fw_jump.bin") ||
                    bytes_contains_cstr(ev.text, "assets/Image")) {
                    gb_diag_tip("run 'gaybar init -t workspace --force' to switch to bundled RV64 "
                                "Linux assets and auto-provision guest/workspace.ext4");
                } else {
                    gb_diag_tip("verify the file exists (relative to the configuration directory "
                                "unless prefixed with '/' or 'bundle:')");
                }
            }
            if (!prev_emitted)
                gb_diag_reset();
        }
        if (ti)
            ti->reported_error = notice.error;
        if (!watch)
            continue;
        watch->initialized = notice.initialized;
        watch->reported = notice.error;
        if (notice.changes & ~GB_SCOPE_ACTION)
            for (struct observation *o = watch->first; o; o = o->next)
                changed(o->view);
    }
    if (got < 0)
        return got;
    struct gb_scopes_status status;
    r = gb_scopes_status(d->scopes, &status);
    return r ? r : work + status.runnable;
}
int gb_dashboard_dispatch(struct gb_dashboard *d, const struct gb_io_event *event)
{
    return d ? gb_scopes_dispatch(d->scopes, event) : -ENOENT;
}
int gb_dashboard_wait_deadline(struct gb_dashboard *d, uint64_t upper, uint64_t *deadline)
{
    if (!deadline)
        return -EINVAL;
    *deadline = upper;
    if (!d)
        return 0;
    if (gb_pacing_runnable(&d->pacing))
        upper = 0;
    int r = gb_services_wait_deadline(d->services, upper, deadline);
    return r ? r : gb_scopes_wait_deadline(d->scopes, *deadline, deadline);
}
int gb_dashboard_stop(struct gb_dashboard *d)
{
    if (!d || d->stopping)
        return 0;
    int r = gb_dashboard_discard(d);
    if (r)
        return r;
    d->stopping = true;
    if (d->default_seat) {
        (void)gb_scopes_context_close(d->scopes, d->default_seat);
        d->default_seat = 0;
    }
    if (d->pixel_service && !d->pixel_stopping) {
        uint64_t now = 0, end = UINT64_MAX;
        if (!gb_sys_monotonic(&now) && !ckd_add(&end, now, 5'000'000'000ULL))
            (void)gb_pixel_service_stop(d->pixel_service, end);
        else
            (void)gb_pixel_service_abort(d->pixel_service, -ECANCELED);
        d->pixel_stopping = true;
    }
    return gb_scopes_stop(d->scopes);
}
bool gb_dashboard_closed(struct gb_dashboard *d)
{
    if (!d)
        return true;
    if (d->pixel_service) {
        struct gb_pixel_service_status ps = {};
        if (gb_pixel_service_status(d->pixel_service, &ps) || !ps.closed)
            return false;
    }
    struct gb_scopes_status status;
    struct gb_service_stats services;
    return !gb_scopes_status(d->scopes, &status) && status.closed &&
           !gb_services_stats(d->services, &services) && !services.clock_pending;
}
uint64_t gb_dashboard_quiesce_deadline(const struct gb_dashboard *d)
{
    struct gb_scopes_status status;
    return d && !gb_scopes_status(d->scopes, &status) ? status.last_quiesce_deadline : 0;
}
int gb_dashboard_destroy(struct gb_dashboard **handle)
{
    if (!handle || !*handle)
        return handle ? 0 : -EINVAL;
    struct gb_dashboard *d = *handle;
    if (d->views || !RB_EMPTY(&d->watches) || !gb_dashboard_closed(d))
        return -EBUSY;
    while (!RB_EMPTY(&d->tracked)) {
        struct tracked_instance *ti = RB_MIN(tracked_instances, &d->tracked);
        RB_REMOVE(tracked_instances, &d->tracked, ti);
        free(ti);
    }
    while (d->static_images) {
        struct static_image_entry *se = d->static_images;
        d->static_images = se->next;
        free(se->upload_bytes);
        gb_pixel_asset_release(se->asset);
        free(se);
    }
    int r = d->pixel_service ? gb_pixel_service_destroy(&d->pixel_service) : 0;
    if (r)
        return r;
    gb_pixel_pool_release(d->pixel_pool);
    d->pixel_pool = nullptr;
    free(d->seat_contexts);
    d->seat_contexts = nullptr;
    d->seat_count = d->seat_capacity = 0;
    release_generation(d->active);
    d->active = nullptr;
    r = gb_scopes_destroy(&d->scopes);
    if (!r)
        r = gb_services_destroy(&d->services);
    if (!r)
        r = gb_pacing_finish(&d->pacing);
    if (r)
        return r;
    gb_text_budget_release(d->texts);
    free(d);
    *handle = nullptr;
    return 0;
}
