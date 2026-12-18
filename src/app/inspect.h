#ifndef GAYBAR_APP_INSPECT_H
#define GAYBAR_APP_INSPECT_H
#include "broker/provider.h"
#include "config/schema.h"

struct gb_semantic_node;

enum gb_inspect_topic : uint32_t {
    GB_INSPECT_STATUS = 1u << 0,
    GB_INSPECT_OUTPUTS = 1u << 1,
    GB_INSPECT_PROVIDERS = 1u << 2,
    GB_INSPECT_FRAMES = 1u << 3,
    GB_INSPECT_RING = 1u << 4,
    GB_INSPECT_SEMANTICS = 1u << 5,
    GB_INSPECT_ALL = 0x3fu
};

enum gb_control_op : uint16_t {
    GB_CONTROL_OP_INSPECT = 0u,
    GB_CONTROL_OP_RELOAD_WAIT = 1u,
    GB_CONTROL_OP_RELOAD_ASYNC = 2u,
    GB_CONTROL_OP_WALLPAPER_NEXT = 3u
};

enum : uint32_t {
    GB_INSPECT_MAGIC = 0x31494247u, /* "GBI1" */
    GB_INSPECT_VERSION = 1u,
    GB_INSPECT_FRAME_SAMPLES = 256u,
    GB_INSPECT_MAX_CLIENTS = 8u,
    GB_INSPECT_MAX_PAYLOAD = 16u << 20
};

struct gb_inspect_options {
    /* Standalone provider mode (gaybar inspect cpu|memory ...). */
    const char *module, *snapshot;
    struct gb_provider_limits limits;
    uint64_t samples, interval_ns;
    uint32_t snapshot_bytes;
    /* Live runtime bar inspection / control mode. */
    bool live_bar, json, reload_bar, reload_async, wallpaper_next;
    const char *socket_path, *bar_filter, *output_filter;
    uint32_t topics;
    uint64_t timeout_ns;
};

struct gb_inspect_quantiles {
    uint64_t count, min_ns, p50_ns, p95_ns, p99_ns, max_ns, mean_ns;
};

struct gb_inspect_frame_sample {
    uint64_t present_latency_ns;
    uint64_t interval_ns;
    uint64_t prepare_ns;
};

struct gb_inspect_frame_window {
    struct gb_inspect_frame_sample ring[GB_INSPECT_FRAME_SAMPLES];
    uint64_t committed, presented, discarded, dropped_stale;
    uint64_t damage_full, damage_partial;
    uint32_t refresh_ns, last_flags, clock_id;
    uint32_t head, count;
};

void gb_inspect_frame_record(struct gb_inspect_frame_window *window, uint64_t present_latency_ns,
                             uint64_t interval_ns, uint64_t prepare_ns, uint32_t refresh_ns,
                             uint32_t wp_flags, uint32_t clock_id, bool partial_damage);
void gb_inspect_frame_discard(struct gb_inspect_frame_window *window, bool dropped_stale);
void gb_inspect_frame_summarize(const struct gb_inspect_frame_window *window,
                                struct gb_inspect_quantiles *latency,
                                struct gb_inspect_quantiles *interval,
                                struct gb_inspect_quantiles *prepare);

struct gb_inspect_status_entry {
    const char *config_path, *renderer;
    const char *renderer_policy, *renderer_fallback;
    uint64_t pid, uptime_ns, reload_generation, reload_failures;
    uint32_t active_outputs, active_bars, active_popups, active_providers;
    bool reload_pending, gpu_degraded;
};

struct gb_inspect_output_entry {
    const char *output_name, *description, *make, *model, *config_path;
    const struct gb_output_effective *effective;
    double ui_scale;
    uint32_t pixel_width, pixel_height, attached_buffers;
    uint64_t commits, frames, releases;
    bool configured, dirty, rendering, frame_pending, graphite;
};

struct gb_inspect_provider_entry {
    struct gb_bytes name, module_path;
    enum gb_provider_scope scope;
    uint64_t epoch, revision, published_ns, now_ns, completed_actions;
    uint32_t tables, queued_events, pending_limit;
    uint32_t memory_pages, max_memory_pages;
    uint64_t model_bytes_used, model_bytes_limit;
    uint64_t service_bytes_used, service_bytes_limit;
    uint64_t calls, steps, cpu_ns;
    double cpu_share;
    uint64_t failures, restarts, restart_budget;
    int error;
    bool initialized, busy, stale, quiesced, closed;
};

struct gb_reload_report {
    bool ok, redraw;
    int error;
    uint64_t generation, retained, started, retired;
    uint32_t span_start, span_end;
    const char *config_path;
    const char *message;
};

struct gb_inspect_builder;
int gb_inspect_emit_status(struct gb_inspect_builder *builder,
                           const struct gb_inspect_status_entry *entry);
int gb_inspect_emit_output(struct gb_inspect_builder *builder,
                           const struct gb_inspect_output_entry *entry);
int gb_inspect_emit_provider(struct gb_inspect_builder *builder,
                             const struct gb_inspect_provider_entry *entry);
int gb_inspect_emit_frames(struct gb_inspect_builder *builder, const char *output_name,
                           struct gb_bytes bar_name, const struct gb_inspect_frame_window *window);
int gb_inspect_emit_semantics(struct gb_inspect_builder *builder, const char *output_name,
                              struct gb_bytes bar_name, uint64_t revision,
                              const struct gb_semantic_node *nodes, size_t count);

struct gb_inspect_source {
    const struct gb_reactor *reactor;
    void *owner;
    /* Called synchronously on the reactor owner thread only when an authorized
     * same-UID client requests live inspection. Zero hot-path cost while idle. */
    int (*collect)(void *owner, uint32_t topics, struct gb_bytes bar_filter,
                   struct gb_bytes output_filter, struct gb_inspect_builder *builder);
    /* Optional: called when an authorized same-UID client sends GB_CONTROL_OP_RELOAD_*.
     * Return > 0 with *out_request_id set when reload is queued asynchronously
     * (completed later via gb_inspect_server_complete_reload), 0 if completed
     * synchronously into *immediate_out, or negative errno (e.g. -ENOTSUP) on refusal. */
    int (*request_reload)(void *owner, uint64_t *out_request_id,
                          struct gb_reload_report *immediate_out);
    int (*wallpaper_next)(void *owner);
};

struct gb_inspect_server;
/* Resolves $GAYBAR_CONTROL_SOCKET or creates a private 0700 same-UID runtime
 * directory ($XDG_RUNTIME_DIR/gaybar or /tmp/gaybar-<uid>) and returns the
 * owned NUL-terminated control.sock path. */
[[nodiscard]] int gb_inspect_default_socket_path(char **out_path);
/* Starts a non-blocking io_uring UNIX-domain control socket responder (mode 0600,
 * SO_PEERCRED same-UID check, live EADDRINUSE probe before unlink, bounded client
 * slots and deadlines, zero blocking reads/writes). Reserves 1 + GB_INSPECT_MAX_CLIENTS
 * epochs starting at first_epoch. */
[[nodiscard]] int gb_inspect_server_start(struct gb_inspect_server **out,
                                          struct gb_reactor *reactor, uint64_t first_epoch,
                                          const char *socket_path,
                                          const struct gb_inspect_source *source);
const char *gb_inspect_server_path(const struct gb_inspect_server *server);
void gb_inspect_server_complete_reload(struct gb_inspect_server *server, uint64_t request_id,
                                       const struct gb_reload_report *report);
[[nodiscard]] int gb_inspect_server_progress(struct gb_inspect_server *server);
void gb_inspect_server_stop(struct gb_inspect_server *server);
bool gb_inspect_server_closed(const struct gb_inspect_server *server);
[[nodiscard]] int gb_inspect_server_destroy(struct gb_inspect_server **server);

/* Foreground diagnostic: negative errno, 128+signal on interruption, or zero. */
[[nodiscard]] int gb_inspect(const struct gb_inspect_options *options);
#endif
