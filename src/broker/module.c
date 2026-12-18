#include "module.h"
#include "reactor/syscalls.h"
#include "worker/wire.h"
#include <errno.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

struct gb_module {
    const struct gb_module_spec *spec;
    struct gb_reactor *reactor;
    struct gb_services *services;
    struct gb_worker *compiler, *worker;
    struct gb_model_service *preparer;
    struct gb_provider *provider;
    struct gb_module_status status;
    struct gb_wasm_error diagnostic;
    int artifact, save_error;
    uint64_t restore_sequence, save_sequence;
    bool compiler_ready, compiler_stopped, compiler_closed;
    bool worker_closed, preparer_closed, revoked;
    bool restore_pending, saving;
};
static int deadline(const struct gb_module *m, uint64_t *end)
{
    uint64_t now;
    int r = gb_sys_monotonic(&now);
    return r < 0 ? r : ckd_add(end, now, m->spec->limits.call_timeout_ns) ? -EOVERFLOW : 0;
}
static void failed(struct gb_module *m, int error)
{
    if (!m->status.error)
        m->status.error = error;
    m->status.closing = true;
}
int gb_module_start(struct gb_module **out, struct gb_reactor *reactor,
                    struct gb_services *services, const struct gb_module_spec *spec, int source,
                    int cache)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (!reactor || !services || !spec || !spec->compiler || !spec->worker || !spec->preparer ||
        !spec->provider_epoch || !spec->compiler_epoch || !spec->preparer_epoch ||
        spec->provider_epoch == spec->compiler_epoch ||
        spec->provider_epoch == spec->preparer_epoch ||
        spec->compiler_epoch == spec->preparer_epoch || !spec->limits.call_timeout_ns ||
        !spec->startup_deadline_ns ||
        (spec->pacing && (spec->publication_ops || !spec->pacing_bytes)))
        return -EINVAL;
    if (spec->has_restore &&
        !gb_provider_restore_fits(spec->restore_state.length, spec->limits.wasm.max_input_bytes))
        return -EMSGSIZE;
    if (spec->owner_group) {
        uint64_t owner;
        bool active, drained;
        if (spec->owner_group->services != services)
            return -EXDEV;
        int r = gb_services_owner_identity(spec->owner_group, &owner);
        if (r < 0)
            return r;
        if (owner != spec->provider_epoch)
            return -EPERM;
        if ((r = gb_services_owner_state(spec->owner_group, &active, &drained)) < 0)
            return r;
        if (!active)
            return -ESHUTDOWN;
    }
    struct gb_module *m = calloc(1, sizeof(*m));
    if (!m)
        return -ENOMEM;
    m->spec = spec;
    m->reactor = reactor;
    m->services = services;
    m->artifact = -1;
    m->status.provider.epoch = spec->provider_epoch;
    *out = m;
    m->artifact = memfd_create("gaybar-module", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    int r = m->artifact < 0 ? -errno : 0;
    if (!r)
        r = gb_worker_start_compiler(&m->compiler, reactor, spec->compiler_epoch, spec->compiler,
                                     source, m->artifact, cache, &spec->limits.wasm,
                                     spec->startup_deadline_ns,
                                     spec->expected_source || spec->compiled_source);
    if (r < 0)
        failed(m, r);
    return r;
}
int gb_module_quiesce(struct gb_module *m)
{
    return !m                                  ? -EINVAL
           : !m->provider || m->status.closing ? -ESHUTDOWN
                                               : gb_provider_quiesce(m->provider);
}
int gb_module_abort_quiesce(struct gb_module *m, int error)
{
    return !m || !m->provider ? -EINVAL : gb_provider_abort(m->provider, error);
}
int gb_module_stop(struct gb_module *m)
{
    if (!m)
        return -EINVAL;
    m->status.closing = true;
    return 0;
}
static int launch(struct gb_module *m)
{
    const struct gb_module_spec *s = m->spec;
    uint64_t end = s->startup_deadline_ns;
    bool groupable =
        s->worker_group && s->limits.cpu_share == 0.0 && s->limits.wasm.address_bytes == 0 &&
        !(s->limits.wasm.capabilities & (GB_WASM_CAP_CALENDAR | GB_WASM_CAP_ENTROPY)) &&
        12ULL + (uint64_t)s->limits.wasm.max_input_bytes <= (16ULL << 20) &&
        s->limits.wasm.max_output_bytes <= (16u << 20);
    int r = groupable ? gb_worker_start_grouped(&m->worker, s->worker_group, s->provider_epoch,
                                                m->artifact, &s->limits.wasm, end)
                      : gb_worker_start_aot(&m->worker, m->reactor, s->provider_epoch, s->worker,
                                            m->artifact, &s->limits.wasm, end);
    if (r < 0)
        return r;
    if (groupable && s->wake)
        (void)gb_worker_observe(m->worker, s->wake, s->wake_owner);
    struct gb_preparer_limits limits = {s->limits.model_bytes, s->limits.wasm.max_output_bytes, 12};
    bool prep_groupable = s->preparer_group && s->limits.model_bytes > 0 &&
                          s->limits.model_bytes <= (UINT64_C(256) << 20) &&
                          limits.max_input_bytes >= 12 &&
                          20ULL + (uint64_t)limits.max_input_bytes <= (16ULL << 20) + 20ULL;
    r = prep_groupable ? gb_model_service_start_grouped(&m->preparer, s->preparer_group,
                                                        s->preparer_epoch, &limits, end)
                       : gb_model_service_start(&m->preparer, m->reactor, s->preparer_epoch,
                                                s->preparer, &limits, end);
    if (!r && prep_groupable && s->wake)
        (void)gb_model_service_observe(m->preparer, s->wake, s->wake_owner);
    if (!r)
        r = s->owner_group
                ? gb_provider_attach_group(&m->provider, m->services, m->worker, m->preparer,
                                           s->provider_epoch, &s->limits, s->grants, s->grant_count,
                                           s->config, s->owner_group)
                : gb_provider_attach(&m->provider, m->services, m->worker, m->preparer,
                                     s->provider_epoch, &s->limits, s->grants, s->grant_count,
                                     s->config);
    if (!r)
        gb_provider_defer_effects(m->provider, s->defer_effects, s->has_restore);
    if (!r && s->has_restore) {
        r = gb_provider_pause(m->provider, true);
        if (!r)
            m->restore_pending = true;
    }
    if (!r && s->publication_ops)
        r = gb_provider_publications(m->provider, s->publication_ops, s->publication_owner);
    if (!r && s->pacing)
        r = gb_provider_enable_pacing(m->provider, s->pacing, s->pacing_bytes);
    if (r < 0)
        return r;
    m->status.attached = true;
    (void)close(m->artifact);
    m->artifact = -1;
    return 0;
}
int gb_module_save_begin(struct gb_module *m)
{
    if (!m)
        return -EINVAL;
    if (!m->provider || m->status.closing || m->status.closed || m->restore_pending)
        return -ESHUTDOWN;
    if (m->saving)
        return 0;
    int r = gb_provider_pause(m->provider, true);
    if (r < 0)
        return r;
    m->saving = true;
    m->save_error = 0;
    m->save_sequence = 0;
    return 0;
}
int gb_module_save_poll(struct gb_module *m, struct gb_checkpoint **state)
{
    if (!m || !state)
        return -EINVAL;
    *state = nullptr;
    if (!m->saving)
        return -EINVAL;
    if (!m->provider || m->status.closing || m->status.closed) {
        m->saving = false;
        m->save_sequence = 0;
        return m->status.error ? m->status.error : -ECANCELED;
    }
    if (m->save_error) {
        m->saving = false;
        return m->save_error;
    }
    if (!m->save_sequence) {
        if (!m->status.provider.initialized || m->status.provider.busy)
            return 0;
        int r = gb_provider_save(m->provider, &m->save_sequence);
        if (r < 0) {
            (void)gb_provider_pause(m->provider, false);
            m->saving = false;
            return r;
        }
        return 0;
    }
    int cs = gb_provider_control_status(m->provider, m->save_sequence);
    if (cs == -EINPROGRESS)
        return 0;
    uint64_t seq = m->save_sequence;
    m->saving = false;
    m->save_sequence = 0;
    (void)gb_provider_pause(m->provider, false);
    if (cs < 0)
        return cs;
    int r = gb_provider_retain_checkpoint(m->provider, seq, state);
    return r < 0 ? r : 1;
}
void gb_module_activate(struct gb_module *m)
{
    if (m)
        gb_provider_defer_effects(m->provider, false, false);
}
int gb_module_progress(struct gb_module *m)
{
    if (!m)
        return -EINVAL;
    if (m->status.closed)
        return 0;
    int r;
    if (m->compiler && !m->compiler_closed) {
        r = gb_worker_progress(m->compiler);
        if (r < 0)
            return r;
        struct gb_worker_notice notice;
        while ((r = gb_worker_next(m->compiler, &notice)) > 0) {
            if (!m->status.error && notice.status &&
                (notice.kind == GB_WORKER_NOTICE_READY || notice.kind == GB_WORKER_NOTICE_RESULT))
                m->diagnostic = notice.diagnostic;
            if (notice.kind == GB_WORKER_NOTICE_CLOSED)
                m->compiler_closed = true;
            else if (notice.status) {
                if (!(m->status.closing && notice.status == -ECANCELED))
                    failed(m, notice.status);
            } else if (notice.kind == GB_WORKER_NOTICE_READY) {
                if (!m->spec->expected_source && !m->spec->compiled_source) {
                    m->compiler_ready = true;
                    continue;
                }
                struct gb_content_id captured = {.size = gb_get_u32(notice.bytes + 44)};
                memcpy(captured.bytes, notice.bytes + GB_COMPILER_METADATA_BYTES,
                       sizeof(captured.bytes));
                if (m->spec->expected_source &&
                    memcmp(&captured, m->spec->expected_source, sizeof(captured)))
                    failed(m, -ESTALE);
                else {
                    if (m->spec->compiled_source)
                        *m->spec->compiled_source = captured;
                    m->compiler_ready = true;
                }
            } else if (notice.kind == GB_WORKER_NOTICE_RESULT)
                failed(m, -EPROTO);
        }
        if (r < 0)
            return r;
        if (!m->compiler_stopped && !m->compiler_closed &&
            (m->compiler_ready || m->status.closing)) {
            uint64_t end;
            r = deadline(m, &end);
            if (!r)
                r = m->status.closing ? gb_worker_abort(m->compiler, -ECANCELED)
                                      : gb_worker_shutdown(m->compiler, end);
            if (r < 0)
                return r;
            m->compiler_stopped = true;
        }
    }
    if (m->compiler_closed && !m->status.closing && !m->status.attached) {
        if (!m->compiler_ready)
            failed(m, -ECHILD);
        else {
            r = gb_worker_destroy(&m->compiler);
            if (!r)
                r = launch(m);
            if (r < 0)
                failed(m, r);
        }
    }
    if (m->provider) {
        if (m->status.closing) {
            r = gb_provider_stop(m->provider);
            if (r < 0)
                return r;
        }
        r = gb_provider_progress(m->provider);
        if (r < 0)
            return r;
        r = gb_provider_status(m->provider, &m->status.provider);
        if (r < 0)
            return r;
        if (m->worker)
            (void)gb_worker_memory_pages(m->worker, &m->status.memory_pages);
        if (m->restore_pending && !m->status.closing) {
            if (m->restore_sequence && m->status.provider.fatal_error) {
                m->restore_pending = false;
            } else if (!m->restore_sequence && m->status.provider.initialized &&
                       !m->status.provider.busy) {
                r = gb_provider_restore_borrowed(m->provider, m->spec->restore_state,
                                                 &m->restore_sequence);
                if (r < 0) {
                    m->restore_pending = false;
                    failed(m, r);
                } else {
                    r = gb_provider_progress(m->provider);
                    if (r < 0)
                        return r;
                    r = gb_provider_status(m->provider, &m->status.provider);
                    if (r < 0)
                        return r;
                }
            }
            if (m->restore_pending && m->restore_sequence) {
                int cs = gb_provider_control_status(m->provider, m->restore_sequence);
                if (cs == 0) {
                    m->restore_pending = false;
                    m->status.restore_completed = true;
                    if (!m->saving)
                        (void)gb_provider_pause(m->provider, false);
                    r = gb_provider_progress(m->provider);
                    if (r < 0)
                        return r;
                    r = gb_provider_status(m->provider, &m->status.provider);
                    if (r < 0)
                        return r;
                } else if (cs != -EINPROGRESS) {
                    m->restore_pending = false;
                    m->status.restore_rejected = cs == -ENOTSUP &&
                                                 m->status.provider.reported_error == cs &&
                                                 !m->status.provider.fatal_error;
                    failed(m, cs);
                }
            }
        }
        if (m->saving && !m->save_sequence && !m->save_error && !m->status.closing &&
            m->status.provider.initialized && !m->status.provider.busy) {
            r = gb_provider_save(m->provider, &m->save_sequence);
            if (r < 0) {
                m->save_error = r;
                (void)gb_provider_pause(m->provider, false);
            } else {
                r = gb_provider_progress(m->provider);
                if (r < 0)
                    return r;
                r = gb_provider_status(m->provider, &m->status.provider);
                if (r < 0)
                    return r;
            }
        }
        if (m->status.provider.fatal_error)
            failed(m, m->status.provider.fatal_error);
        if (m->status.provider.closed) {
            m->worker_closed = m->preparer_closed = true;
            if (!m->status.closing)
                failed(m, -ECHILD);
        }
    }
    if (m->status.closing) {
        if (!m->revoked) {
            r = m->spec->owner_group
                    ? gb_services_owner_revoke(m->spec->owner_group)
                    : gb_services_revoke_owner(m->services, m->spec->provider_epoch);
            if (r < 0)
                return r;
            m->revoked = true;
        }
        if (!m->provider) {
            if (m->worker && !m->worker_closed) {
                r = gb_worker_abort(m->worker, -ECANCELED);
                if (r < 0)
                    return r;
                r = gb_worker_progress(m->worker);
                if (r < 0)
                    return r;
                struct gb_worker_notice notice;
                while ((r = gb_worker_next(m->worker, &notice)) > 0)
                    if (notice.kind == GB_WORKER_NOTICE_CLOSED)
                        m->worker_closed = true;
                if (r < 0)
                    return r;
            }
            if (m->preparer && !m->preparer_closed) {
                r = gb_model_service_abort(m->preparer, -ECANCELED);
                if (r < 0)
                    return r;
                r = gb_model_service_progress(m->preparer);
                if (r < 0)
                    return r;
                struct gb_model_service_status status;
                r = gb_model_service_status(m->preparer, &status);
                if (r < 0)
                    return r;
                m->preparer_closed = status.closed;
            }
        }
        m->status.closed = (!m->compiler || m->compiler_closed) &&
                           (!m->worker || m->worker_closed) && (!m->preparer || m->preparer_closed);
    }
    return 0;
}
int gb_module_status(const struct gb_module *m, struct gb_module_status *status)
{
    if (!m || !status)
        return -EINVAL;
    *status = m->status;
    return 0;
}
int gb_module_diagnostic(const struct gb_module *m, struct gb_wasm_error *error)
{
    if (!m || !error)
        return -EINVAL;
    if (m->diagnostic.error) {
        *error = m->diagnostic;
        return 0;
    }
    return m->provider ? gb_provider_diagnostic(m->provider, error) : -ENODATA;
}
int gb_module_deliver(struct gb_module *m, const struct gb_service_result *event)
{
    if (!m || !event || event->owner != m->spec->provider_epoch)
        return -EINVAL;
    if (m->spec->owner_group) {
        bool contains;
        int r = gb_services_owner_contains(m->spec->owner_group, event->capability, &contains);
        if (r < 0)
            return r;
        if (!contains)
            return -EPERM;
    }
    return m->provider && !m->status.closing
               ? gb_provider_deliver(m->provider, event)
               : gb_services_ack(m->services, event->owner, event->capability, event->operation);
}
int gb_module_compute_usage(const struct gb_module *m, struct gb_compute_usage *out)
{
    return !m || !out    ? -EINVAL
           : m->provider ? gb_provider_compute_usage(m->provider, out)
                         : -ENODATA;
}
int gb_module_get_model(struct gb_module *m, struct gb_bytes name, struct gb_model **model)
{
    if (!m || !model)
        return -EINVAL;
    *model = nullptr;
    return m->provider ? gb_provider_model(m->provider, name, model) : -ENOENT;
}
int gb_module_capture_model(struct gb_module *m, struct gb_bytes name,
                            struct gb_pacing_output *output,
                            struct gb_model_subscription *subscription, struct gb_model **model,
                            struct gb_pacing_capture *capture)
{
    if (!m || !model)
        return -EINVAL;
    *model = nullptr;
    return m->provider
               ? gb_provider_capture_model(m->provider, name, output, subscription, model, capture)
               : -ENOENT;
}
int gb_module_action_submit_borrowed(struct gb_module *m, uint64_t epoch,
                                     const struct gb_action *action,
                                     struct gb_action_handle *handle)
{
    if (!m)
        return -EINVAL;
    if (epoch != m->spec->provider_epoch)
        return -ESTALE;
    if (m->status.closing || m->status.closed)
        return -ESHUTDOWN;
    int r = m->provider ? gb_provider_action_queue_borrowed(m->provider, epoch, action, handle)
                        : -EAGAIN;
    if (!r && gb_provider_status(m->provider, &m->status.provider))
        abort(); /* Admission established this exact owner-thread controller. */
    return r;
}
int gb_module_action_status(struct gb_module *m, struct gb_action_handle handle,
                            struct gb_action_result *result)
{
    if (!m || !result)
        return -EINVAL;
    return m->provider ? gb_provider_action_status(m->provider, handle, result) : -ESTALE;
}
int gb_module_action_release(struct gb_module *m, struct gb_action_handle handle)
{
    if (!m)
        return -EINVAL;
    return m->provider ? gb_provider_action_release(m->provider, handle) : -ESTALE;
}
int gb_module_action_next(struct gb_module *m, struct gb_action_handle *handle,
                          struct gb_action_result *result)
{
    if (!m || !handle || !result)
        return -EINVAL;
    return m->provider ? gb_provider_action_next(m->provider, handle, result) : 0;
}
int gb_module_destroy(struct gb_module **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_module *m = *handle;
    if (!m)
        return 0;
    if (!m->status.closed)
        return -EBUSY;
    int r = gb_provider_destroy(&m->provider);
    if (!r)
        r = gb_model_service_destroy(&m->preparer);
    if (!r && m->worker)
        (void)gb_worker_observe(m->worker, nullptr, nullptr);
    if (!r)
        r = gb_worker_destroy(&m->worker);
    if (!r)
        r = gb_worker_destroy(&m->compiler);
    if (r < 0)
        return r;
    if (m->artifact >= 0)
        (void)close(m->artifact);
    free(m);
    *handle = nullptr;
    return 0;
}
