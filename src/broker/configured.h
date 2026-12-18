#ifndef GAYBAR_BROKER_CONFIGURED_H
#define GAYBAR_BROKER_CONFIGURED_H
#include "config/schema.h"
#include "module.h"
struct gb_configured_module;
void gb_configured_activate(struct gb_configured_module *module);
struct gb_file_stamp;
struct gb_disk_predecessor {
    uint64_t owner;
    gb_capability capability;
};
bool gb_configured_writable_disk(const struct gb_configured_module *module,
                                 const struct gb_file_stamp *file, struct gb_disk_predecessor *out);
bool gb_configured_files_match(const struct gb_configured_module *module,
                               const struct gb_file_stamp *files, uint32_t count);
int gb_configured_compute_usage(const struct gb_configured_module *module,
                                struct gb_compute_usage *out);
int gb_configured_save_begin(struct gb_configured_module *module);
int gb_configured_save_poll(struct gb_configured_module *module, struct gb_checkpoint **state);
struct gb_configured_options {
    bool immutable_bundle;
    bool defer_effects;
    const struct gb_file_stamp *expected_files; /* Copied before start returns. */
    uint32_t expected_file_count;
    const char *compiler, *worker, *preparer, *resolver, *pixels;
    struct gb_epoch_allocator
        *epochs; /* Required for TCP/clock services, borrowed through destroy. */
    int config_directory, bundle_directory, cache_directory;
    uint32_t file_parallelism;
    size_t allocation_budget;
    uint64_t service_budget, first_epoch, deadline_ns;
    const struct gb_provider_publication_ops *publication_ops;
    void *publication_owner;  /* Native participant; both fields outlive destroy. */
    struct gb_pacing *pacing; /* Alternative production participant, borrowed through destroy. */
    size_t pacing_bytes;
    void (*wake)(void *owner, uint64_t first_epoch);
    void *wake_owner;
    bool (*replacing_disk)(void *owner, uint64_t first_epoch, const struct gb_file_stamp *file,
                           struct gb_disk_predecessor *out);
    struct gb_worker_group *worker_group;
    struct gb_model_service_group *preparer_group;
    struct gb_bytes restore_state; /* Borrowed until RESTORE completes or the module has closed. */
    bool has_restore;
};
struct gb_configured_status {
    struct gb_module_status module;
    uint64_t provider_epoch;
    uint32_t error_source, pending_files;
    int error;
    bool initialized, closing, closed, runnable;
    bool restore_rejected;
};
/* One instance of a selected declaration. The scope registry chooses when to
 * instantiate global/output/seat and on-demand providers; this layer preserves
 * those declarations without collapsing their scope. Reserve 4 + grant_count
 * fresh epoch values, even on failure. Options' executable strings and the
 * immutable declarations remain live through destroy. Directory descriptors are
 * duplicated during start. Config-relative paths use the supplied directory;
 * bundle: paths are confined beneath the bundle directory. */
[[nodiscard]] int gb_configured_start(struct gb_configured_module **out, struct gb_reactor *reactor,
                                      struct gb_services *services,
                                      const struct gb_declarations *declarations, uint32_t provider,
                                      const struct gb_configured_options *options);
/* Drive global services and dispatch their ready results separately. progress
 * bounds its own preparation/retirement steps; existing module attachment and
 * allocations retain their documented non-hard-real-time costs. */
[[nodiscard]] int gb_configured_progress(struct gb_configured_module *module);
[[nodiscard]] int gb_configured_status(const struct gb_configured_module *module,
                                       struct gb_configured_status *status);
[[nodiscard]] int gb_configured_diagnostic(const struct gb_configured_module *module,
                                           struct gb_wasm_error *error);
[[nodiscard]] int gb_configured_wait_deadline(const struct gb_configured_module *module,
                                              uint64_t upper_bound, uint64_t *deadline);
[[nodiscard]] int gb_configured_deliver(struct gb_configured_module *module,
                                        const struct gb_service_result *event);
[[nodiscard]] int gb_configured_get_model(struct gb_configured_module *module, struct gb_bytes name,
                                          struct gb_model **model);
int gb_configured_capture_model(struct gb_configured_module *module, struct gb_bytes name,
                                struct gb_pacing_output *output,
                                struct gb_model_subscription *subscription, struct gb_model **model,
                                struct gb_pacing_capture *capture);
[[nodiscard]] int gb_configured_stop(struct gb_configured_module *module);
/* Whole-session orderly exit. Explicit grant or scope withdrawal continues
 * to use stop and takes effect immediately, including during this grace. */
int gb_configured_graceful_stop(struct gb_configured_module *module, uint64_t requested_at);
[[nodiscard]] int gb_configured_action_submit_borrowed(struct gb_configured_module *module,
                                                       uint64_t epoch,
                                                       const struct gb_action *action,
                                                       struct gb_action_handle *handle);
[[nodiscard]] int gb_configured_action_status(struct gb_configured_module *module,
                                              struct gb_action_handle handle,
                                              struct gb_action_result *result);
[[nodiscard]] int gb_configured_action_next(struct gb_configured_module *module,
                                            struct gb_action_handle *handle,
                                            struct gb_action_result *result);
[[nodiscard]] int gb_configured_action_release(struct gb_configured_module *module,
                                               struct gb_action_handle handle);
struct gb_bus_grant_plan {
    struct gb_endpoint_options endpoint;
    enum gb_path_location location;
    char path[256];
    uint32_t path_source;
    bool system_bus, explicit_path;
};

bool gb_stream_is_auto(const struct gb_decl_stream *stream, const char *name);
void gb_stream_resolve_auto(const struct gb_decl_stream *stream, char buf[512], uint32_t *out_len,
                            uint16_t *out_port, bool *out_unix);
[[nodiscard]] int gb_stream_expand_tilde(const char *name, char buf[512], const char **out_path);
[[nodiscard]] int gb_configured_grant_stream_target(
    const struct gb_decl_grant *grant, const struct gb_decl_stream *stream, const char *name,
    struct gb_reactor *reactor, uint64_t dir_epoch, gb_source config_src, gb_source bundle_src,
    const char *resolver, struct gb_epoch_allocator *epochs, struct gb_services *services,
    uint64_t owner_epoch, uint64_t grant_source, gb_capability *capability);
[[nodiscard]] int gb_configured_parse_bus_grant(const struct gb_declarations *declarations,
                                                const struct gb_decl_grant *grant,
                                                uint64_t max_input_bytes,
                                                bool fallback_session_path,
                                                struct gb_bus_grant_plan *plan,
                                                uint32_t *error_source);
[[nodiscard]] int gb_configured_grant_bus_plan(const struct gb_bus_grant_plan *plan,
                                               struct gb_reactor *reactor, uint64_t dir_epoch,
                                               gb_source config_src, gb_source bundle_src,
                                               struct gb_services *services, uint64_t owner_epoch,
                                               uint64_t grant_source, gb_capability *capability);

/* CLOSED includes this instance's exact service-owner group, file requests,
 * cancellation controls and worker processes. Failed start with non-null *out
 * retains those responsibilities and must be progressed to CLOSED. */
[[nodiscard]] int gb_configured_destroy(struct gb_configured_module **module);
#endif
