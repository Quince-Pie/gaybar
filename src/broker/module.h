#ifndef GAYBAR_BROKER_MODULE_H
#define GAYBAR_BROKER_MODULE_H
#include "provider.h"
#include "source/content.h"

struct gb_module;
int gb_module_compute_usage(const struct gb_module *module, struct gb_compute_usage *out);
int gb_module_quiesce(struct gb_module *module);
int gb_module_abort_quiesce(struct gb_module *module, int error);
struct gb_module_spec {
    bool defer_effects;
    const char *compiler, *worker, *preparer;
    struct gb_provider_limits limits;
    const struct gb_provider_grant *grants;
    uint32_t grant_count;
    struct gb_bytes config;
    const struct gb_service_owner_lease *owner_group;
    const struct gb_provider_publication_ops *publication_ops;
    void *publication_owner;
    struct gb_pacing *pacing;
    size_t pacing_bytes;
    uint64_t provider_epoch, compiler_epoch, preparer_epoch, startup_deadline_ns;
    struct gb_worker_group *worker_group;
    struct gb_model_service_group *preparer_group;
    void (*wake)(void *owner);
    void *wake_owner;
    const struct gb_content_id *expected_source;
    struct gb_content_id *compiled_source;
    struct gb_bytes restore_state;
    bool has_restore;
};
void gb_module_activate(struct gb_module *module);
int gb_module_save_begin(struct gb_module *module);
int gb_module_save_poll(struct gb_module *module, struct gb_checkpoint **state);
struct gb_module_status {
    struct gb_provider_status provider;
    uint32_t memory_pages;
    int error;
    bool attached, closing, closed;
    bool restore_completed, restore_rejected;
};
/* Asynchronous compiler -> AOT provider lifecycle. Spec, executable strings and
 * grant/config storage remain immutable until destruction. An optional exact
 * owner-group lease must remain held and unchanged through destruction.
 * Source/cache descriptors are borrowed only by start. On *out != null the
 * module owns revocation of that exact group (or provider-epoch grants without
 * a group), even after failed startup. Progress through CLOSED then destroy.
 * The three epochs must be distinct, fresh owners on this reactor. */
[[nodiscard]] int gb_module_start(struct gb_module **out, struct gb_reactor *reactor,
                                  struct gb_services *services, const struct gb_module_spec *spec,
                                  int source, int cache);
[[nodiscard]] int gb_module_progress(struct gb_module *module);
[[nodiscard]] int gb_module_stop(struct gb_module *module);
[[nodiscard]] int gb_module_status(const struct gb_module *module, struct gb_module_status *status);
[[nodiscard]] int gb_module_diagnostic(const struct gb_module *module, struct gb_wasm_error *error);
/* A closing/unattached module acknowledges its own late service results. */
[[nodiscard]] int gb_module_deliver(struct gb_module *module,
                                    const struct gb_service_result *event);
/* Retains last successfully published models after failure, until destroy. */
[[nodiscard]] int gb_module_get_model(struct gb_module *module, struct gb_bytes name,
                                      struct gb_model **model);
int gb_module_capture_model(struct gb_module *module, struct gb_bytes name,
                            struct gb_pacing_output *output,
                            struct gb_model_subscription *subscription, struct gb_model **model,
                            struct gb_pacing_capture *capture);
[[nodiscard]] int gb_module_action_submit_borrowed(struct gb_module *module, uint64_t epoch,
                                                   const struct gb_action *action,
                                                   struct gb_action_handle *handle);
[[nodiscard]] int gb_module_action_status(struct gb_module *module, struct gb_action_handle handle,
                                          struct gb_action_result *result);
[[nodiscard]] int gb_module_action_release(struct gb_module *module,
                                           struct gb_action_handle handle);
[[nodiscard]] int gb_module_action_next(struct gb_module *module, struct gb_action_handle *handle,
                                        struct gb_action_result *result);
[[nodiscard]] int gb_module_destroy(struct gb_module **module);
#endif
