#include "live.h"
#include "broker/module.h"
#include "protocol/configuration.h"
#include "reactor/syscalls.h"
#include "system/paths.h"
#include "worker/wire.h"
#include <errno.h>
#include <fcntl.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

struct source {
    struct gb_module *module;
    struct gb_module_spec spec;
    struct gb_provider_grant grants[2];
    uint64_t revision;
    int reported;
    bool closed;
};
struct gb_live {
    struct gb_services *services;
    struct source sources[2];
    struct gb_binding *binding;
    char *compiler, *worker, *preparer;
    uint8_t config[GB_CONFIG_HEADER + 2 * GB_CONFIG_NODE + sizeof("interval") - 1];
    bool closing, closed, changed, runnable;
};
void gb_live_stop(struct gb_live *l)
{
    if (l)
        l->closing = true;
}
bool gb_live_closed(const struct gb_live *l)
{
    return !l || l->closed;
}
int gb_live_start(struct gb_live **out, struct gb_reactor *reactor, uint64_t epoch,
                  const struct gb_live_options *options)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (!reactor || !epoch || epoch > UINT64_MAX - 5 || !options || !options->interval_ns ||
        !options->cpu_source || !options->memory_source || !options->text_bytes)
        return -EINVAL;
    struct gb_live *l = calloc(1, sizeof(*l));
    if (!l)
        return -ENOMEM;
    *out = l;
    int cache = -1, source = -1, snapshot = -1;
    char *path = nullptr;
    int r = gb_services_create(&l->services, reactor);
    if (!r)
        r = gb_bundle_path("gaybar-compiler", &l->compiler);
    if (!r)
        r = gb_bundle_path("gaybar-worker", &l->worker);
    if (!r)
        r = gb_bundle_path("gaybar-prepare", &l->preparer);
    if (r < 0)
        goto done;
    struct gb_binding_cell cells[] = {{.source = 0, .row = 0, .column = GB_BYTES_LITERAL("busy")},
                                      {.source = 1, .row = 0, .column = GB_BYTES_LITERAL("used")},
                                      {.source = 1, .row = 0, .column = GB_BYTES_LITERAL("total")}};
    struct gb_binding_part parts[] = {
        {.format = GB_BIND_LITERAL, .text = GB_BYTES_LITERAL("CPU ")},
        {.format = GB_BIND_PERCENT, .cell = 0, .precision = 1, .text = GB_BYTES_LITERAL("—")},
        {.format = GB_BIND_STALE, .source = 0, .text = GB_BYTES_LITERAL(" (stale)")},
        {.format = GB_BIND_LITERAL, .text = GB_BYTES_LITERAL("   Memory ")},
        {.format = GB_BIND_IEC, .cell = 1, .precision = 1, .text = GB_BYTES_LITERAL("—")},
        {.format = GB_BIND_LITERAL, .text = GB_BYTES_LITERAL(" / ")},
        {.format = GB_BIND_IEC, .cell = 2, .precision = 1, .text = GB_BYTES_LITERAL("—")},
        {.format = GB_BIND_STALE, .source = 1, .text = GB_BYTES_LITERAL(" (stale)")}};
    r = gb_binding_create(&l->binding, 2, cells, 3, parts, 8, options->text_bytes);
    if (r < 0)
        goto done;
    cache = gb_user_aot_cache();
    if (cache < 0) {
        r = cache;
        goto done;
    }
    uint32_t config_length;
    r = gb_config_encode_u64(l->config, sizeof(l->config), GB_BYTES_LITERAL("interval"),
                             options->interval_ns, &config_length);
    if (r < 0)
        goto done;
    for (unsigned i = 0; i < 2; ++i) {
        struct source *s = &l->sources[i];
        s->spec =
            (struct gb_module_spec){.compiler = l->compiler,
                                    .worker = l->worker,
                                    .preparer = l->preparer,
                                    .provider_epoch = epoch + i * 3,
                                    .compiler_epoch = epoch + i * 3 + 1,
                                    .preparer_epoch = epoch + i * 3 + 2,
                                    .limits = {.wasm = {.stack_bytes = 65536,
                                                        .max_memory_pages = 4096,
                                                        .max_input_bytes = (1 << 20) + 256,
                                                        .max_output_bytes = 1 << 24,
                                                        .capabilities = GB_WASM_CAP_MONOTONIC},
                                               .call_timeout_ns = 5'000'000'000,
                                               .model_bytes = 1 << 26,
                                               .pending_events = 64},
                                    .grants = s->grants,
                                    .grant_count = 2,
                                    .config = {l->config, config_length}};
        r = gb_bundle_path(i ? "modules/memory.wasm" : "modules/cpu.wasm", &path);
        if (r < 0)
            goto done;
        source = open(path, O_RDONLY | O_CLOEXEC);
        free(path);
        path = nullptr;
        if (source < 0) {
            r = -errno;
            goto done;
        }
        snapshot = open(i ? options->memory_source : options->cpu_source, O_RDONLY | O_CLOEXEC);
        if (snapshot < 0) {
            r = -errno;
            goto done;
        }
        s->grants[0].name = GB_BYTES_LITERAL("stats");
        s->grants[1].name = GB_BYTES_LITERAL("schedule");
        r = gb_services_grant_snapshot(l->services, s->spec.provider_epoch, snapshot, 1 << 20, 1,
                                       &s->grants[0].capability);
        if (r < 0)
            goto done;
        snapshot = -1;
        r = gb_services_grant_timer(l->services, s->spec.provider_epoch, 0,
                                    &s->grants[1].capability);
        if (!r)
            r = gb_sys_monotonic(&s->spec.startup_deadline_ns);
        if (!r && ckd_add(&s->spec.startup_deadline_ns, s->spec.startup_deadline_ns,
                          s->spec.limits.call_timeout_ns))
            r = -EOVERFLOW;
        if (!r)
            r = gb_module_start(&s->module, reactor, l->services, &s->spec, source, cache);
        if (r < 0)
            goto done;
        (void)close(source);
        source = -1;
    }
    l->changed = true;
done:
    if (r < 0)
        l->closing = true;
    if (source >= 0)
        (void)close(source);
    if (snapshot >= 0)
        (void)close(snapshot);
    if (cache >= 0)
        (void)close(cache);
    free(path);
    return r;
}
int gb_live_progress(struct gb_live *l)
{
    if (!l || l->closed)
        return 0;
    l->runnable = false;
    bool closed = true;
    for (unsigned i = 0; i < 2; ++i) {
        struct source *s = &l->sources[i];
        int r;
        if (!s->module) {
            if (s->spec.provider_epoch && !s->closed) {
                r = gb_services_revoke_owner(l->services, s->spec.provider_epoch);
                if (r < 0)
                    return r;
                s->closed = true;
            }
            continue;
        }
        if (l->closing) {
            r = gb_module_stop(s->module);
            if (r < 0)
                return r;
        }
        r = gb_module_progress(s->module);
        if (r < 0)
            return r;
        struct gb_module_status status;
        r = gb_module_status(s->module, &status);
        if (r < 0)
            return r;
        closed &= status.closed;
        l->runnable |= status.provider.runnable;
        if (status.provider.revision != s->revision) {
            s->revision = status.provider.revision;
            l->changed = true;
        }
        int error = status.error ? status.error : status.provider.reported_error;
        if (error && error != s->reported)
            fprintf(stderr, "gaybar: %s provider error %d; retaining last published model\n",
                    i ? "memory" : "cpu", error);
        if (!!error != !!s->reported)
            l->changed = true;
        s->reported = error;
    }
    int r = l->services ? gb_services_progress(l->services) : 0;
    if (r < 0)
        return r;
    struct gb_service_stats stats = {};
    if (l->services) {
        r = gb_services_stats(l->services, &stats);
        if (r < 0)
            return r;
        uint64_t turns = stats.ready < 64 ? stats.ready : 64;
        bool accepted = false;
        for (uint64_t i = 0; i < turns; ++i) {
            struct gb_service_result event;
            r = gb_services_next(l->services, &event);
            if (r != 1)
                return r < 0 ? r : -EPROTO;
            struct gb_module *module = nullptr;
            for (unsigned j = 0; j < 2; ++j)
                if (event.owner == l->sources[j].spec.provider_epoch)
                    module = l->sources[j].module;
            r = module
                    ? gb_module_deliver(module, &event)
                    : gb_services_ack(l->services, event.owner, event.capability, event.operation);
            if (r == -EAGAIN) {
                r = gb_services_defer(l->services, event.owner, event.capability, event.operation);
            } else if (!r)
                accepted = true;
            else {
                int ack =
                    gb_services_ack(l->services, event.owner, event.capability, event.operation);
                (void)ack;
            }
            if (r < 0)
                return r;
        }
        /* Accepted delivery creates provider-local work even without another
         * CQE. All-deferred queues wait for worker credit instead of spinning. */
        l->runnable |= accepted || stats.ready > turns;
        r = gb_services_stats(l->services, &stats);
        if (r < 0)
            return r;
    }
    if (l->closing) {
        l->closed = closed && !stats.capabilities && !stats.operations && !stats.pending_owners &&
                    !stats.pending_cancels;
        return l->runnable;
    }
    if (l->changed && !gb_binding_busy(l->binding)) {
        struct gb_binding_source models[2] = {};
        for (unsigned i = 0; i < 2; ++i) {
            r = gb_module_get_model(l->sources[i].module,
                                    i ? GB_BYTES_LITERAL("summary") : GB_BYTES_LITERAL("cpu"),
                                    &models[i].model);
            if (r < 0 && r != -ENOENT) {
                for (unsigned j = 0; j < 2; ++j)
                    gb_model_release(models[j].model);
                return r;
            }
            models[i].stale = l->sources[i].reported != 0;
        }
        r = gb_binding_begin(l->binding, models, 2);
        for (unsigned i = 0; i < 2; ++i)
            gb_model_release(models[i].model);
        if (r < 0)
            return r;
        l->changed = false;
    }
    int publication = 0;
    if (gb_binding_busy(l->binding)) {
        publication = gb_binding_progress(l->binding);
        if (publication < 0)
            return publication;
    }
    l->runnable |= gb_binding_busy(l->binding) || l->changed;
    return publication == 2 || l->runnable;
}
int gb_live_wait_deadline(struct gb_live *l, uint64_t upper, uint64_t *end)
{
    if (!end)
        return -EINVAL;
    *end = l && l->runnable ? 0 : upper;
    return l && l->services ? gb_services_wait_deadline(l->services, *end, end) : 0;
}
struct gb_text_snapshot *gb_live_snapshot(struct gb_live *l)
{
    return l ? gb_binding_snapshot(l->binding) : nullptr;
}
int gb_live_destroy(struct gb_live **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_live *l = *handle;
    if (!l)
        return 0;
    if (!l->closed)
        return -EBUSY;
    for (unsigned i = 0; i < 2; ++i) {
        int r = gb_module_destroy(&l->sources[i].module);
        if (r < 0)
            return r;
    }
    int r = gb_services_destroy(&l->services);
    if (r < 0)
        return r;
    gb_binding_destroy(&l->binding);
    free(l->compiler);
    free(l->worker);
    free(l->preparer);
    free(l);
    *handle = nullptr;
    return 0;
}
