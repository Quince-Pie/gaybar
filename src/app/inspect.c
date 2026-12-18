#include "inspect.h"
#include "cli/color.h"
#include "cli/diag.h"
#include "config/export.h"
#include "config/prepared.h"
#include "protocol/configuration.h"
#include "reactor/dispatch.h"
#include "reactor/reactor_internal.h"
#include "reactor/syscalls.h"
#include "scene/image.h"
#include "system/paths.h"
#include "system/signals.h"
#include "worker/wire.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/magic.h>
#include <poll.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/vfs.h>
#include <tracy/TracyC.h>
#include <unistd.h>

static inline void put_u16(uint8_t *out, uint16_t value)
{
    out[0] = (uint8_t)(value & 0xffu);
    out[1] = (uint8_t)(value >> 8);
}
static inline uint16_t get_u16(const uint8_t *in)
{
    return (uint16_t)((uint16_t)in[0] | ((uint16_t)in[1] << 8));
}

static constexpr uint64_t provider_epoch = 1;
static constexpr uint64_t preparation_epoch = 2;
static constexpr uint64_t signal_epoch = 3;
static constexpr uint64_t output_epoch = 4;
static constexpr uint64_t model_epoch = 5;
struct inspection {
    struct gb_event_sink sink;
    struct gb_reactor *reactor;
    struct gb_services *services;
    struct gb_worker *preparation, *worker;
    struct gb_model_service *model_service;
    struct gb_provider *provider;
    gb_source signal_source;
    gb_ticket signal_poll, signal_cancel;
    gb_source output_source;
    gb_ticket output_write, output_poll, output_cancel;
    enum gb_io_kind output_kind;
    uint32_t output_flags;
    char *output;
    size_t output_length;
    int output_result;
    int interrupted;
    struct gb_signals signals;
    bool preparation_closed, worker_closed, service_runnable;
};

static int deadline(uint64_t duration, uint64_t *end)
{
    uint64_t now;
    int result = gb_sys_monotonic(&now);
    return result < 0 ? result : ckd_add(end, now, duration) ? -EOVERFLOW : 0;
}
static int accept_signal(void *context, const struct gb_io_event *event)
{
    struct inspection *app = context;
    if (event->owner == output_epoch) {
        if (event->ticket == app->output_write) {
            app->output_write = 0;
            app->output_result = event->result;
        } else if (event->ticket == app->output_poll) {
            app->output_poll = 0;
            app->output_result = event->result < 0 ? event->result : 0;
        } else if (event->ticket == app->output_cancel)
            app->output_cancel = 0;
        else
            return -ESTALE;
        return gb_reactor_retire(app->reactor, output_epoch, event->ticket);
    }
    if (event->owner != signal_epoch)
        return -EPROTO;
    if (event->ticket == app->signal_cancel) {
        app->signal_cancel = 0;
        return gb_reactor_retire(app->reactor, signal_epoch, event->ticket);
    }
    if (event->ticket != app->signal_poll)
        return -ESTALE;
    if (!(event->flags & IORING_CQE_F_MORE)) {
        app->signal_poll = 0;
        int result = gb_reactor_retire(app->reactor, signal_epoch, event->ticket);
        if (result < 0)
            return result;
    }
    if (event->result == -ECANCELED)
        return 0;
    if (event->result < 0)
        return event->result;
    int result = gb_signals_read(&app->signals, &app->interrupted);
    return result < 0 ? result : 0;
}
static int poll_events(struct inspection *app, uint64_t end)
{
    if (app->services) {
        int progress = gb_services_progress(app->services);
        if (progress < 0)
            return progress;
        progress = gb_services_wait_deadline(app->services, end, &end);
        if (progress < 0)
            return progress;
        if (app->service_runnable)
            end = 0;
    }
    struct gb_io_event events[64];
    size_t count;
    int result = gb_reactor_poll(app->reactor, events, 64, end, &count);
    for (size_t i = 0; i < count; ++i) {
        int dispatched = gb_event_dispatch(&events[i]);
        if (!result && dispatched < 0)
            result = dispatched;
    }
    return result;
}
static int poll_provider_events(struct inspection *app)
{
    struct gb_provider_status status;
    int result = gb_provider_status(app->provider, &status);
    if (result < 0)
        return result;
    uint64_t end = UINT64_MAX;
    if (status.runnable) {
        result = gb_sys_monotonic(&end);
        if (result < 0)
            return result;
    }
    return poll_events(app, end);
}
static int wait_worker(struct inspection *app, struct gb_worker *worker,
                       enum gb_worker_notice_kind wanted, bool draining)
{
    uint64_t end = UINT64_MAX;
    int result = draining ? deadline(30'000'000'000, &end) : 0;
    if (result < 0)
        return result;
    for (;;) {
        result = gb_worker_progress(worker);
        if (result < 0)
            return result;
        struct gb_worker_notice notice;
        while ((result = gb_worker_next(worker, &notice)) > 0) {
            if (notice.kind == GB_WORKER_NOTICE_CLOSED) {
                if (worker == app->preparation)
                    app->preparation_closed = true;
                else
                    app->worker_closed = true;
            }
            if (notice.kind == wanted) {
                if (!draining && notice.status && notice.kind != GB_WORKER_NOTICE_CLOSED) {
                    gb_diag_error("provider worker failed: %s", notice.diagnostic.detail[0]
                                                                    ? notice.diagnostic.detail
                                                                    : "execution refused");
                }
                return draining ? 0 : notice.status;
            }
            if (!draining && notice.status)
                return notice.status;
            if (notice.kind == GB_WORKER_NOTICE_CLOSED)
                return -ECHILD;
        }
        if (result < 0)
            return result;
        if (app->interrupted && !draining)
            return -EINTR;
        uint64_t now;
        result = gb_sys_monotonic(&now);
        if (result < 0 || now >= end)
            return result < 0 ? result : -ETIMEDOUT;
        result = poll_events(app, end);
        if (result < 0)
            return result;
    }
}
static int progress_provider(struct inspection *app)
{
    int result = app->provider ? gb_provider_progress(app->provider) : 0;
    if (result < 0)
        return result;
    struct gb_service_stats stats;
    result = gb_services_stats(app->services, &stats);
    if (result < 0)
        return result;
    uint64_t turns = stats.ready < 64 ? stats.ready : 64;
    app->service_runnable = stats.ready > turns;
    for (uint64_t i = 0; i < turns; ++i) {
        struct gb_service_result event;
        result = gb_services_next(app->services, &event);
        if (result != 1)
            return result < 0 ? result : -EPROTO;
        result = app->provider ? gb_provider_deliver(app->provider, &event)
                               : gb_services_ack(app->services, event.owner, event.capability,
                                                 event.operation);
        if (result == -EAGAIN) {
            result =
                gb_services_defer(app->services, event.owner, event.capability, event.operation);
            /* Inspection has one provider. Every remaining result is blocked
             * by the same input credits; wait for that invocation to advance. */
            app->service_runnable = false;
            if (result < 0)
                return result;
            break;
        }
        if (result < 0) {
            int ack =
                gb_services_ack(app->services, event.owner, event.capability, event.operation);
            (void)ack;
            return result;
        }
    }
    result = app->provider ? gb_provider_progress(app->provider) : 0;
    return result < 0 ? result : gb_services_progress(app->services);
}

/* A diagnostic sink outside the GUI reactor's contract. Decimal strings preserve
 * u64 exactly in consumers such as JavaScript; doubles remain JSON numbers. */
static void json_string(FILE *stream, struct gb_bytes text)
{
    fputc('"', stream);
    for (uint32_t i = 0; i < text.length; ++i) {
        uint8_t c = text.data[i];
        if (c == '"' || c == '\\') {
            fputc('\\', stream);
            fputc((int)c, stream);
        } else if (c < 0x20)
            fprintf(stream, "\\u%04x", (unsigned)c);
        else
            fputc((int)c, stream);
    }
    fputc('"', stream);
}
static void json_cstr(FILE *stream, const char *s)
{
    struct gb_bytes b = {(const uint8_t *)(s ? s : ""), s ? (uint32_t)strlen(s) : 0};
    json_string(stream, b);
}
static int encode_models(FILE *stream, struct inspection *app,
                         const struct gb_provider_status *status)
{
    fprintf(stream, "{\"revision\":\"%" PRIu64 "\",\"tables\":[", status->revision);
    for (uint32_t table = 0; table < status->tables; ++table) {
        struct gb_bytes name;
        struct gb_model *model;
        int result = gb_provider_table(app->provider, table, &name, &model);
        if (result < 0)
            return result;
        if (table)
            fputc(',', stream);
        fputs("{\"name\":", stream);
        json_string(stream, name);
        fprintf(stream, ",\"source\":\"%" PRIu64 "\",\"observed_ns\":\"%" PRIu64 "\",\"columns\":[",
                gb_model_source(model), gb_model_observed(model));
        uint32_t columns = gb_model_columns(model), rows = gb_model_rows(model);
        static const char *const kinds[] = {"invalid", "u64", "f64", "bool", "text", "image"};
        for (uint32_t col = 0; col < columns; ++col) {
            struct gb_column_spec spec;
            result = gb_model_column(model, col, &spec);
            if (result < 0) {
                gb_model_release(model);
                return result;
            }
            if (col)
                fputc(',', stream);
            fputs("{\"name\":", stream);
            json_string(stream, spec.name);
            fputs(",\"unit\":", stream);
            json_string(stream, spec.unit);
            fprintf(stream, ",\"kind\":\"%s\",\"nullable\":%s}", kinds[spec.kind],
                    spec.nullable ? "true" : "false");
        }
        fputs("],\"rows\":[", stream);
        for (uint32_t row = 0; row < rows; ++row) {
            if (row)
                fputc(',', stream);
            fprintf(stream, "{\"id\":\"%" PRIu64 "\",\"values\":[", gb_model_row_id(model, row));
            for (uint32_t col = 0; col < columns; ++col) {
                struct gb_model_value value;
                result = gb_model_get(model, row, col, &value);
                if (result < 0) {
                    gb_model_release(model);
                    return result;
                }
                if (col)
                    fputc(',', stream);
                if (!value.present)
                    fputs("null", stream);
                else
                    switch (value.kind) {
                    case GB_VALUE_U64:
                        fprintf(stream, "\"%" PRIu64 "\"", value.integer);
                        break;
                    case GB_VALUE_F64:
                        fprintf(stream, "%.17g", value.real);
                        break;
                    case GB_VALUE_BOOL:
                        fputs(value.boolean ? "true" : "false", stream);
                        break;
                    case GB_VALUE_TEXT:
                        json_string(stream, value.text);
                        break;
                    case GB_VALUE_IMAGE: {
                        uint64_t capability, resource;
                        result = gb_model_image_key(model, value.image, &capability, &resource);
                        if (result) {
                            gb_model_release(model);
                            return result;
                        }
                        fprintf(stream,
                                "{\"index\":%u,\"capability\":\"%" PRIu64
                                "\",\"resource\":\"%" PRIu64 "\"}",
                                value.image, capability, resource);
                        break;
                    }
                    }
            }
            fputs("]}", stream);
        }
        fputs("]}", stream);
        gb_model_release(model);
    }
    fputs("]}\n", stream);
    return ferror(stream) ? -(errno ? errno : EIO) : 0;
}
static int cancel_output(struct inspection *app)
{
    /* Delivery resumes in the cleanup driver after this output lease retires.
     * A ready-result hint must not spin this narrower cancellation wait. */
    app->service_runnable = false;
    int result = 0;
    gb_ticket target = app->output_write ? app->output_write : app->output_poll;
    if (target && !app->output_cancel)
        result = gb_reactor_cancel(app->reactor, output_epoch, target, app, &app->output_cancel);
    if (result < 0)
        return result;
    while (app->output_write || app->output_poll || app->output_cancel) {
        result = poll_events(app, UINT64_MAX);
        if (result < 0)
            return result;
    }
    free(app->output);
    app->output = nullptr;
    app->output_length = 0;
    return 0;
}
static int print_models(struct inspection *app, const struct gb_provider_status *status)
{
    int result = gb_provider_pause(app->provider, true);
    if (result < 0)
        return result;
    FILE *stream = open_memstream(&app->output, &app->output_length);
    if (!stream)
        return -errno;
    result = encode_models(stream, app, status);
    if (fclose(stream) == EOF && !result)
        result = -(errno ? errno : EIO);
    if (result < 0)
        return result;
    size_t written = 0;
    while (written < app->output_length && !app->interrupted) {
        size_t remaining = app->output_length - written;
        uint32_t length = remaining > 65536 ? 65536 : (uint32_t)remaining;
        result = gb_reactor_io(app->reactor, output_epoch, app->output_source, app->output_kind,
                               app->output + written, length,
                               app->output_kind == GB_IO_SEND ? 0 : UINT64_MAX, app->output_flags,
                               app, &app->output_write);
        if (result < 0)
            return result;
        while (app->output_write && !app->interrupted) {
            result = progress_provider(app);
            if (!result)
                result = poll_provider_events(app);
            if (result < 0)
                return result;
        }
        if (app->interrupted)
            break;
        if (app->output_result == -EAGAIN) {
            result = gb_reactor_watch(app->reactor, output_epoch, app->output_source, POLLOUT,
                                      false, app, &app->output_poll);
            if (result < 0)
                return result;
            while (app->output_poll && !app->interrupted) {
                result = progress_provider(app);
                if (!result)
                    result = poll_provider_events(app);
                if (result < 0)
                    return result;
            }
            if (app->interrupted)
                break;
            if (app->output_result < 0)
                return app->output_result;
            continue;
        }
        if (app->output_result <= 0)
            return app->output_result ? app->output_result : -EIO;
        if ((uint32_t)app->output_result > length)
            return -EPROTO;
        written += (uint32_t)app->output_result;
    }
    result = cancel_output(app);
    return result < 0 ? result : gb_provider_pause(app->provider, false);
}
static int cleanup(struct inspection *app)
{
    int result = cancel_output(app);
    if (result < 0)
        return result;
    if (app->preparation) {
        if (!app->preparation_closed) {
            result = gb_worker_abort(app->preparation, -ECANCELED);
            if (!result)
                result = wait_worker(app, app->preparation, GB_WORKER_NOTICE_CLOSED, true);
        }
        if (!result)
            result = gb_worker_destroy(&app->preparation);
        if (result < 0)
            return result;
    }
    if (app->provider)
        result = gb_provider_stop(app->provider);
    else if (app->worker) {
        if (!app->worker_closed) {
            result = gb_worker_abort(app->worker, -ECANCELED);
            if (!result)
                result = wait_worker(app, app->worker, GB_WORKER_NOTICE_CLOSED, true);
        }
        if (!result)
            result = gb_worker_destroy(&app->worker);
    }
    if (result < 0)
        return result;
    if (app->services) {
        result = gb_services_revoke_owner(app->services, provider_epoch);
        if (result < 0)
            return result;
        uint64_t end;
        result = deadline(30'000'000'000, &end);
        if (result < 0)
            return result;
        for (;;) {
            result = progress_provider(app);
            if (result < 0)
                return result;
            struct gb_service_stats stats;
            result = gb_services_stats(app->services, &stats);
            if (result < 0)
                return result;
            struct gb_provider_status status = {.closed = true};
            if (app->provider)
                result = gb_provider_status(app->provider, &status);
            if (result < 0)
                return result;
            if (status.closed && !stats.capabilities)
                break;
            uint64_t now;
            result = gb_sys_monotonic(&now);
            if (result < 0 || now >= end)
                return result < 0 ? result : -ETIMEDOUT;
            result = poll_events(app, status.runnable ? now : end);
            if (result < 0)
                return result;
        }
        result = gb_provider_destroy(&app->provider);
        if (!result)
            result = gb_worker_destroy(&app->worker);
        if (!result)
            result = gb_services_destroy(&app->services);
        if (result < 0)
            return result;
    }
    if (app->model_service) {
        result = gb_model_service_abort(app->model_service, -ECANCELED);
        if (result < 0)
            return result;
        uint64_t end;
        result = deadline(30'000'000'000, &end);
        if (result < 0)
            return result;
        for (;;) {
            struct gb_model_service_status status;
            result = gb_model_service_progress(app->model_service);
            if (!result)
                result = gb_model_service_status(app->model_service, &status);
            if (result < 0)
                return result;
            struct gb_model_service_result prepared;
            int next = gb_model_service_next(app->model_service, &prepared);
            if (next < 0)
                return next;
            if (next)
                gb_model_release(prepared.model);
            if (status.closed)
                break;
            uint64_t now;
            result = gb_sys_monotonic(&now);
            if (result < 0 || now >= end)
                return result < 0 ? result : -ETIMEDOUT;
            result = poll_events(app, end);
            if (result < 0)
                return result;
        }
        result = gb_model_service_destroy(&app->model_service);
        if (result < 0)
            return result;
    }
    if (app->signal_poll) {
        result = gb_reactor_cancel(app->reactor, signal_epoch, app->signal_poll, app,
                                   &app->signal_cancel);
        if (result < 0)
            return result;
    }
    while (app->signal_poll || app->signal_cancel) {
        result = poll_events(app, UINT64_MAX);
        if (result < 0)
            return result;
    }
    if (app->signal_source) {
        result = gb_reactor_source_release(app->reactor, signal_epoch, app->signal_source);
        if (result < 0)
            return result;
    }
    if (app->output_source) {
        result = gb_reactor_source_release(app->reactor, output_epoch, app->output_source);
        if (result < 0)
            return result;
    }
    return app->reactor ? gb_reactor_destroy(&app->reactor) : 0;
}
static int inspect_provider(const struct gb_inspect_options *options)
{
    struct inspection app = {.sink = {accept_signal}};
    char *compiler_path = nullptr, *worker_path = nullptr, *module_path = nullptr,
         *preparer_path = nullptr;
    int cache = -1, source = -1, artifact = -1, snapshot = -1;
    int result = gb_bundle_path("gaybar-compiler", &compiler_path);
    if (!result)
        result = gb_bundle_path("gaybar-worker", &worker_path);
    if (!result)
        result = gb_bundle_path(options->module, &module_path);
    if (!result)
        result = gb_bundle_path("gaybar-prepare", &preparer_path);
    if (result || !compiler_path || !worker_path || !module_path || !preparer_path) {
        if (!result)
            result = -ENOENT;
        goto done;
    }
    cache = gb_user_aot_cache();
    if (cache < 0) {
        result = cache;
        gb_diag_error("AOT cache directory is not private to this user (expected mode 0700): "
                      "%s (%d)",
                      result >= -4095 ? strerror(-result) : "cache error", result);
        goto done;
    }
    source = open(module_path, O_RDONLY | O_CLOEXEC);
    if (source < 0) {
        result = -errno;
        goto done;
    }
    artifact = memfd_create("gaybar-provider", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    if (artifact < 0) {
        result = -errno;
        goto done;
    }
    struct gb_ring_config ring_config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic = {};
    result = gb_reactor_create(&app.reactor, &ring_config, &diagnostic);
    if (result < 0) {
        gb_diag_ring_refusal("inspect", &diagnostic);
        goto done;
    }
    result = gb_signals_open(&app.signals);
    if (result < 0)
        goto done;
    result =
        gb_reactor_source_duplicate(app.reactor, signal_epoch, app.signals.fd, &app.signal_source);
    if (result < 0)
        goto done;
    result = gb_reactor_watch(app.reactor, signal_epoch, app.signal_source, POLLIN, true, &app,
                              &app.signal_poll);
    if (result < 0)
        goto done;
    int output_fd = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 0);
    if (output_fd < 0) {
        result = -errno;
        goto done;
    }
    struct stat output_info;
    struct statfs output_fs;
    if (fstat(output_fd, &output_info) < 0 || fstatfs(output_fd, &output_fs) < 0) {
        result = -errno;
        (void)close(output_fd);
        goto done;
    }
    result = gb_reactor_source_adopt(app.reactor, output_epoch, output_fd, &app.output_source);
    if (result < 0) {
        (void)close(output_fd);
        goto done;
    }
    if (S_ISFIFO(output_info.st_mode)) {
        app.output_kind = GB_IO_WRITE;
        app.output_flags = output_fs.f_type == PIPEFS_MAGIC ? RWF_NOWAIT : 0;
    } else if (S_ISSOCK(output_info.st_mode)) {
        app.output_kind = GB_IO_SEND;
        app.output_flags = MSG_DONTWAIT | MSG_NOSIGNAL;
    } else
        app.output_kind = GB_IO_WRITE_ASYNC;
    uint64_t end;
    uint64_t compile_budget = options->limits.call_timeout_ns > UINT64_C(60'000'000'000)
                                  ? options->limits.call_timeout_ns
                                  : UINT64_C(60'000'000'000);
    result = deadline(compile_budget, &end);
    if (!result)
        result = gb_worker_start_compiler(&app.preparation, app.reactor, preparation_epoch,
                                          compiler_path, source, artifact, cache,
                                          &options->limits.wasm, end, false);
    if (!result)
        result = wait_worker(&app, app.preparation, GB_WORKER_NOTICE_READY, false);
    if (!result)
        result = deadline(options->limits.call_timeout_ns, &end);
    if (!result)
        result = gb_worker_shutdown(app.preparation, end);
    if (!result)
        result = wait_worker(&app, app.preparation, GB_WORKER_NOTICE_CLOSED, false);
    if (!result)
        result = gb_worker_destroy(&app.preparation);
    if (result < 0)
        goto done;
    result = gb_services_create(&app.services, app.reactor);
    if (result < 0)
        goto done;
    snapshot = open(options->snapshot, O_RDONLY | O_CLOEXEC);
    if (snapshot < 0) {
        result = -errno;
        goto done;
    }
    gb_capability file, timer;
    result = gb_services_grant_snapshot(app.services, provider_epoch, snapshot,
                                        options->snapshot_bytes, 1, &file);
    if (result < 0)
        goto done;
    snapshot = -1;
    result = gb_services_grant_timer(app.services, provider_epoch, 0, &timer);
    if (!result)
        result = deadline(options->limits.call_timeout_ns, &end);
    if (!result)
        result = gb_worker_start_aot(&app.worker, app.reactor, provider_epoch, worker_path,
                                     artifact, &options->limits.wasm, end);
    if (result < 0)
        goto done;
    struct gb_provider_grant grants[] = {{GB_BYTES_LITERAL("stats"), file},
                                         {GB_BYTES_LITERAL("schedule"), timer}};
    uint8_t config[GB_CONFIG_HEADER + 2 * GB_CONFIG_NODE + sizeof("interval") - 1];
    uint32_t config_length;
    result = gb_config_encode_u64(config, sizeof(config), GB_BYTES_LITERAL("interval"),
                                  options->interval_ns, &config_length);
    if (result < 0)
        goto done;
    struct gb_preparer_limits preparation_limits = {options->limits.model_bytes,
                                                    options->limits.wasm.max_output_bytes, 12};
    result = deadline(options->limits.call_timeout_ns, &end);
    if (!result)
        result = gb_model_service_start(&app.model_service, app.reactor, model_epoch, preparer_path,
                                        &preparation_limits, end);
    if (result < 0)
        goto done;
    result = gb_provider_attach(&app.provider, app.services, app.worker, app.model_service,
                                provider_epoch, &options->limits, grants, 2,
                                (struct gb_bytes){config, config_length});
    if (result < 0)
        goto done;
    uint64_t revision = 0, samples = 0;
    while (samples < options->samples && !app.interrupted) {
        TracyCZoneN(zone, "provider progress", true);
        result = progress_provider(&app);
        TracyCZoneEnd(zone);
        if (result < 0)
            break;
        struct gb_provider_status status;
        result = gb_provider_status(app.provider, &status);
        if (result < 0)
            break;
        if (status.fatal_error || status.reported_error || status.closed) {
            result = status.fatal_error      ? status.fatal_error
                     : status.reported_error ? status.reported_error
                                             : -ECHILD;
            break;
        }
        if (status.revision != revision) {
            result = print_models(&app, &status);
            if (result < 0)
                break;
            revision = status.revision;
            ++samples;
            TracyCFrameMark;
            if (samples == options->samples || app.interrupted)
                break;
            continue;
        }
        uint64_t wait = UINT64_MAX;
        if (status.runnable) {
            result = gb_sys_monotonic(&wait);
            if (result < 0)
                break;
        }
        result = poll_events(&app, wait);
        if (result < 0)
            break;
    }
done:
    int drained = cleanup(&app);
    if (drained < 0) {
        fprintf(stderr, "gaybar: teardown failed: %d\n", drained);
        if (!result)
            result = drained;
    }
    if (snapshot >= 0)
        (void)close(snapshot);
    if (source >= 0)
        (void)close(source);
    if (artifact >= 0)
        (void)close(artifact);
    if (cache >= 0)
        (void)close(cache);
    free(compiler_path);
    free(worker_path);
    free(module_path);
    free(preparer_path);
    int signals_stopped = gb_signals_close(&app.signals);
    if (signals_stopped < 0 && !result)
        result = signals_stopped;
    return app.interrupted ? 128 + app.interrupted : result;
}

/* ---- Frame-timing ring window & exact order-statistic quantiles -------------- */

void gb_inspect_frame_record(struct gb_inspect_frame_window *w, uint64_t present_latency_ns,
                             uint64_t interval_ns, uint64_t prepare_ns, uint32_t refresh_ns,
                             uint32_t wp_flags, uint32_t clock_id, bool partial_damage)
{
    if (!w)
        return;
    ++w->committed;
    ++w->presented;
    if (partial_damage)
        ++w->damage_partial;
    else
        ++w->damage_full;
    w->refresh_ns = refresh_ns;
    w->last_flags = wp_flags;
    w->clock_id = clock_id;
    w->ring[w->head] =
        (struct gb_inspect_frame_sample){present_latency_ns, interval_ns, prepare_ns};
    w->head = (w->head + 1) & (GB_INSPECT_FRAME_SAMPLES - 1);
    if (w->count < GB_INSPECT_FRAME_SAMPLES)
        ++w->count;
}

void gb_inspect_frame_discard(struct gb_inspect_frame_window *w, bool dropped_stale)
{
    if (!w)
        return;
    ++w->committed;
    if (dropped_stale)
        ++w->dropped_stale;
    else
        ++w->discarded;
}

static void u64_sift(uint64_t *a, uint32_t n, uint32_t root)
{
    while (root < n / 2) {
        uint32_t child = root * 2 + 1;
        if (child + 1 < n && a[child] < a[child + 1])
            ++child;
        if (a[root] >= a[child])
            break;
        uint64_t tmp = a[root];
        a[root] = a[child];
        a[child] = tmp;
        root = child;
    }
}
static void u64_sort(uint64_t *a, uint32_t n)
{
    for (uint32_t i = n / 2; i; --i)
        u64_sift(a, n, i - 1);
    for (uint32_t i = n; i > 1; --i) {
        uint64_t tmp = a[0];
        a[0] = a[i - 1];
        a[i - 1] = tmp;
        u64_sift(a, i - 1, 0);
    }
}
static uint64_t nearest_rank(const uint64_t *sorted, uint32_t n, uint32_t pct)
{
    if (!n)
        return 0;
    uint32_t rank = (n * pct + 99u) / 100u;
    if (!rank)
        rank = 1;
    if (rank > n)
        rank = n;
    return sorted[rank - 1];
}
static struct gb_inspect_quantiles compute_quantiles(uint64_t *values, uint32_t n)
{
    if (!n)
        return (struct gb_inspect_quantiles){};
    u64_sort(values, n);
    uint64_t hi = 0, lo = 0;
    for (uint32_t i = 0; i < n; ++i) {
        uint64_t next;
        if (ckd_add(&next, lo, values[i]))
            ++hi;
        lo = next;
    }
    uint64_t mean = hi ? UINT64_MAX : lo / n;
    return (struct gb_inspect_quantiles){.count = n,
                                         .min_ns = values[0],
                                         .p50_ns = nearest_rank(values, n, 50),
                                         .p95_ns = nearest_rank(values, n, 95),
                                         .p99_ns = nearest_rank(values, n, 99),
                                         .max_ns = values[n - 1],
                                         .mean_ns = mean};
}
void gb_inspect_frame_summarize(const struct gb_inspect_frame_window *w,
                                struct gb_inspect_quantiles *latency,
                                struct gb_inspect_quantiles *interval,
                                struct gb_inspect_quantiles *prepare)
{
    if (!w || !w->count) {
        if (latency)
            *latency = (struct gb_inspect_quantiles){};
        if (interval)
            *interval = (struct gb_inspect_quantiles){};
        if (prepare)
            *prepare = (struct gb_inspect_quantiles){};
        return;
    }
    uint64_t a[GB_INSPECT_FRAME_SAMPLES], b[GB_INSPECT_FRAME_SAMPLES], c[GB_INSPECT_FRAME_SAMPLES];
    uint32_t n = w->count <= GB_INSPECT_FRAME_SAMPLES ? w->count : GB_INSPECT_FRAME_SAMPLES;
    uint32_t bi = 0;
    for (uint32_t i = 0; i < n; ++i) {
        a[i] = w->ring[i].present_latency_ns;
        if (w->ring[i].interval_ns)
            b[bi++] = w->ring[i].interval_ns;
        c[i] = w->ring[i].prepare_ns;
    }
    if (latency)
        *latency = compute_quantiles(a, n);
    if (interval)
        *interval = compute_quantiles(b, bi);
    if (prepare)
        *prepare = compute_quantiles(c, n);
}

/* ---- Snapshot JSON builder & human formatter --------------------------------- */

struct gb_inspect_builder {
    FILE *outputs_stream, *providers_stream, *frames_stream, *semantics_stream;
    char *status_buf, *outputs_buf, *providers_buf, *frames_buf, *semantics_buf;
    size_t status_len, outputs_len, providers_len, frames_len, semantics_len;
    uint32_t outputs_count, providers_count, frames_count, semantics_count;
    bool has_status;
    int error;
};

static void builder_fail(struct gb_inspect_builder *b, int err)
{
    if (!b->error)
        b->error = err < 0 ? err : -EIO;
}

int gb_inspect_emit_status(struct gb_inspect_builder *b, const struct gb_inspect_status_entry *e)
{
    if (!b || !e)
        return -EINVAL;
    if (b->error)
        return b->error;
    free(b->status_buf);
    b->status_buf = nullptr;
    b->status_len = 0;
    FILE *f = open_memstream(&b->status_buf, &b->status_len);
    if (!f) {
        builder_fail(b, -errno);
        return b->error;
    }
    fputs("{\"config_path\":", f);
    json_cstr(f, e->config_path);
    fputs(",\"renderer\":", f);
    json_cstr(f, e->renderer);
    if (e->renderer_policy) {
        fputs(",\"renderer_policy\":", f);
        json_cstr(f, e->renderer_policy);
    }
    if (e->renderer_fallback && *e->renderer_fallback) {
        fputs(",\"renderer_fallback\":", f);
        json_cstr(f, e->renderer_fallback);
    }
    fprintf(f,
            ",\"pid\":\"%" PRIu64 "\",\"uptime_ns\":\"%" PRIu64
            "\",\"reload_generation\":\"%" PRIu64 "\",\"reload_failures\":\"%" PRIu64
            "\",\"active_outputs\":%u,\"active_bars\":%u,\"active_popups\":%u,"
            "\"active_providers\":%u,\"reload_pending\":%s,\"gpu_degraded\":%s}",
            e->pid, e->uptime_ns, e->reload_generation, e->reload_failures, e->active_outputs,
            e->active_bars, e->active_popups, e->active_providers,
            e->reload_pending ? "true" : "false", e->gpu_degraded ? "true" : "false");
    if (fclose(f) == EOF || !b->status_buf) {
        builder_fail(b, -EIO);
        return b->error;
    }
    b->has_status = true;
    return 0;
}

static void json_selector(FILE *f, const struct gb_rule_selector *sel)
{
    static const char *const keys[4] = {"name", "description", "make", "model"};
    fprintf(f, "{\"rule\":%u,\"specificity\":\"%s\",\"match\":{", sel->rule,
            gb_specificity_name(sel->specificity));
    bool first = true;
    for (unsigned i = 0; i < 4; ++i) {
        if (!sel->patterns[i].data)
            continue;
        if (!first)
            fputc(',', f);
        first = false;
        json_cstr(f, keys[i]);
        fputc(':', f);
        json_string(f, sel->patterns[i]);
    }
    fputs("}}", f);
}

static void json_effective_field_value(FILE *f, const struct gb_declarations *d,
                                       const struct gb_output_effective *eff, uint32_t slot)
{
    static const char *const edges[] = {"top", "right", "bottom", "left"};
    static const char *const excl_edges[] = {"auto", "top", "right", "bottom", "left"};
    static const char *const input_regions[] = {"auto", "full", "none", "interactive"};
    static const char *const layers[] = {"background", "bottom", "top", "overlay"};
    static const char *const keyboards[] = {"none", "exclusive", "on-demand"};
    static const char *const colors[] = {"sdr-managed", "hdr-managed", "compositor-default",
                                         "auto"};
    switch (slot) {
    case GB_WIN_VIEW: {
        struct gb_config_value v = {};
        if (!gb_config_get(gb_declarations_input(d), gb_declarations_view(d, eff->view)->source,
                           &v))
            json_string(f, v.key);
        else
            json_cstr(f, "");
        break;
    }
    case GB_WIN_EDGE:
        json_cstr(f, eff->edge < 4 ? edges[eff->edge] : "top");
        break;
    case GB_WIN_LAYER:
        json_cstr(f, eff->layer < 4 ? layers[eff->layer] : "top");
        break;
    case GB_WIN_KEYBOARD:
        json_cstr(f, eff->keyboard < 3 ? keyboards[eff->keyboard] : "none");
        break;
    case GB_WIN_WIDTH:
        if (eff->present & GB_OUTPUT_WIDTH)
            fprintf(f, "%.9g", eff->width);
        else
            json_cstr(f, "auto");
        break;
    case GB_WIN_HEIGHT:
        if (eff->present & GB_OUTPUT_HEIGHT)
            fprintf(f, "%.9g", eff->height);
        else
            json_cstr(f, "auto");
        break;
    case GB_WIN_EXCLUSIVE:
        if (eff->exclusive_mode == 1)
            json_cstr(f, "height");
        else if (eff->exclusive_mode == 2)
            json_cstr(f, "width");
        else if (eff->exclusive_mode == 3)
            json_cstr(f, "auto");
        else
            fprintf(f, "%.9g", eff->exclusive_zone);
        break;
    case GB_WIN_MARGIN:
        fprintf(f, "[%.9g,%.9g,%.9g,%.9g]", eff->margin[0], eff->margin[1], eff->margin[2],
                eff->margin[3]);
        break;
    case GB_WIN_VISIBLE:
        fputs(eff->visible ? "true" : "false", f);
        break;
    case GB_WIN_COLOR:
        json_cstr(f, eff->color_policy < 4 ? colors[eff->color_policy] : "unknown");
        break;
    case GB_WIN_SCALE:
        if (eff->scale)
            fprintf(f, "%.17g", gb_scale_factor(eff->scale));
        else
            json_cstr(f, "compositor");
        break;
    case GB_WIN_UI_SCALE:
        if (eff->ui_scale)
            fprintf(f, "%.17g", gb_scale_factor(eff->ui_scale));
        else
            json_cstr(f, "auto");
        break;
    case GB_WIN_RENDER_NODE:
        if (eff->node_paths[0].length)
            json_string(f, eff->node_paths[0]);
        else
            json_cstr(f, "auto");
        break;
    case GB_WIN_SAMPLE_NODE:
        if (eff->node_paths[1].length)
            json_string(f, eff->node_paths[1]);
        else
            json_cstr(f, "auto");
        break;
    case GB_WIN_CONFIGURE_TIMEOUT:
        fprintf(f, "\"%" PRIu64 "\"", eff->configure_timeout_ns);
        break;
    case GB_WIN_AUTOHIDE:
        fputs(eff->autohide_enabled ? "true" : "false", f);
        break;
    case GB_WIN_REVEAL_DELAY:
        fprintf(f, "\"%" PRIu64 "\"", eff->reveal_ns);
        break;
    case GB_WIN_HIDE_DELAY:
        fprintf(f, "\"%" PRIu64 "\"", eff->hide_ns);
        break;
    case GB_WIN_EXCLUSIVE_EDGE:
        json_cstr(f, eff->exclusive_edge < 5 ? excl_edges[eff->exclusive_edge] : "auto");
        break;
    case GB_WIN_INPUT_REGION:
        json_cstr(f, eff->input_region < 4 ? input_regions[eff->input_region] : "auto");
        break;
    case GB_WIN_MIGRATION:
        if (eff->migration_mode == GB_MIGRATE_TARGET && eff->migration_target.length)
            json_string(f, eff->migration_target);
        else if (eff->migration_mode == GB_MIGRATE_FALLBACK)
            json_cstr(f, "fallback");
        else
            json_cstr(f, "none");
        break;
    default:
        fputs("null", f);
        break;
    }
}

int gb_inspect_emit_output(struct gb_inspect_builder *b, const struct gb_inspect_output_entry *e)
{
    if (!b || !e || !e->effective || !e->effective->owner)
        return -EINVAL;
    if (b->error)
        return b->error;
    if (!b->outputs_stream) {
        b->outputs_stream = open_memstream(&b->outputs_buf, &b->outputs_len);
        if (!b->outputs_stream) {
            builder_fail(b, -errno);
            return b->error;
        }
    }
    FILE *f = b->outputs_stream;
    if (b->outputs_count++)
        fputc(',', f);
    const struct gb_output_effective *eff = e->effective;
    const struct gb_declarations *d = eff->owner;
    struct gb_line_index lines = {};
    int r = gb_line_index_init(&lines, gb_declarations_source(d), 16u << 20);
    if (r < 0) {
        builder_fail(b, r);
        return r;
    }
    fputs("{\"output\":", f);
    json_cstr(f, e->output_name ? e->output_name : "(unnamed)");
    fputs(",\"bar\":", f);
    json_string(f, eff->bar);
    fputs(",\"description\":", f);
    json_cstr(f, e->description);
    fputs(",\"make\":", f);
    json_cstr(f, e->make);
    fputs(",\"model\":", f);
    json_cstr(f, e->model);
    fputs(",\"config_path\":", f);
    json_cstr(f, e->config_path);
    fprintf(f,
            ",\"ui_scale\":%.9g,\"pixels\":[%u,%u],\"attached_buffers\":%u,\"commits\":\"%" PRIu64
            "\",\"frames\":\"%" PRIu64 "\",\"releases\":\"%" PRIu64
            "\",\"configured\":%s,\"dirty\":%s,\"rendering\":%s,\"frame_pending\":%s,"
            "\"graphite\":%s,\"winners\":[",
            e->ui_scale > 0.0 ? e->ui_scale : 1.0, e->pixel_width, e->pixel_height,
            e->attached_buffers, e->commits, e->frames, e->releases,
            e->configured ? "true" : "false", e->dirty ? "true" : "false",
            e->rendering ? "true" : "false", e->frame_pending ? "true" : "false",
            e->graphite ? "true" : "false");
    for (uint32_t slot = 0; slot < GB_WIN_COUNT; ++slot) {
        struct gb_output_winner w = {};
        if ((r = gb_output_winner_inspect(eff, slot, &w)) < 0) {
            gb_line_index_destroy(&lines);
            builder_fail(b, r);
            return r;
        }
        if (slot)
            fputc(',', f);
        fputs("{\"field\":", f);
        json_cstr(f, w.field);
        fputs(",\"value\":", f);
        json_effective_field_value(f, d, eff, slot);
        if (!w.from_rule) {
            fputs(",\"source\":\"default\"}", f);
        } else {
            struct gb_source_span span = {};
            (void)gb_line_index_locate(&lines, w.field_start, w.field_end, &span);
            fputs(",\"source\":", f);
            json_selector(f, &w.rule);
            fprintf(f, ",\"span\":{\"bytes\":[%u,%u],\"lines\":[%u,%u],\"columns\":[%u,%u]}}",
                    w.field_start, w.field_end, span.start.line, span.end.line, span.start.column,
                    span.end.column);
        }
    }
    fputs("],\"styles\":[", f);
    for (uint32_t i = 0; i < eff->style_count; ++i) {
        struct gb_style_layer_info sinfo = {};
        if ((r = gb_output_style_inspect(eff, i, &sinfo)) < 0) {
            gb_line_index_destroy(&lines);
            builder_fail(b, r);
            return r;
        }
        struct gb_source_span span = {};
        (void)gb_line_index_locate(&lines, sinfo.start, sinfo.end, &span);
        if (i)
            fputc(',', f);
        if (sinfo.is_theme) {
            fputs("{\"origin\":\"theme\"", f);
        } else {
            fputs("{\"origin\":", f);
            json_selector(f, &sinfo.rule);
        }
        fprintf(f, ",\"span\":{\"bytes\":[%u,%u],\"lines\":[%u,%u],\"columns\":[%u,%u]}}",
                sinfo.start, sinfo.end, span.start.line, span.end.line, span.start.column,
                span.end.column);
    }
    fputs("]}", f);
    gb_line_index_destroy(&lines);
    if (ferror(f)) {
        builder_fail(b, -EIO);
        return b->error;
    }
    return 0;
}

int gb_inspect_emit_provider(struct gb_inspect_builder *b,
                             const struct gb_inspect_provider_entry *e)
{
    if (!b || !e)
        return -EINVAL;
    if (b->error)
        return b->error;
    if (!b->providers_stream) {
        b->providers_stream = open_memstream(&b->providers_buf, &b->providers_len);
        if (!b->providers_stream) {
            builder_fail(b, -errno);
            return b->error;
        }
    }
    FILE *f = b->providers_stream;
    if (b->providers_count++)
        fputc(',', f);
    static const char *const scopes[] = {"global", "output", "seat"};
    uint64_t age_ns =
        (e->published_ns && e->now_ns >= e->published_ns) ? (e->now_ns - e->published_ns) : 0;
    fputs("{\"name\":", f);
    json_string(f, e->name);
    fputs(",\"module\":", f);
    json_string(f, e->module_path);
    fprintf(f,
            ",\"scope\":\"%s\",\"epoch\":\"%" PRIu64 "\",\"revision\":\"%" PRIu64
            "\",\"published_ns\":\"%" PRIu64 "\",\"age_ns\":\"%" PRIu64
            "\",\"completed_actions\":\"%" PRIu64
            "\",\"tables\":%u,\"queued_events\":%u,\"pending_limit\":%u,"
            "\"memory_pages\":%u,\"max_memory_pages\":%u,"
            "\"model_bytes_used\":\"%" PRIu64 "\",\"model_bytes_limit\":\"%" PRIu64
            "\",\"service_bytes_used\":\"%" PRIu64 "\",\"service_bytes_limit\":\"%" PRIu64
            "\",\"calls\":\"%" PRIu64 "\",\"steps\":\"%" PRIu64 "\",\"cpu_ns\":\"%" PRIu64
            "\",\"cpu_share\":%.9g,\"failures\":\"%" PRIu64 "\",\"restarts\":\"%" PRIu64
            "\",\"restart_budget\":\"%" PRIu64 "\",\"error\":%d,"
            "\"initialized\":%s,\"busy\":%s,\"stale\":%s,\"quiesced\":%s,\"closed\":%s}",
            e->scope <= GB_SCOPE_SEAT ? scopes[e->scope] : "unknown", e->epoch, e->revision,
            e->published_ns, age_ns, e->completed_actions, e->tables, e->queued_events,
            e->pending_limit, e->memory_pages, e->max_memory_pages, e->model_bytes_used,
            e->model_bytes_limit, e->service_bytes_used, e->service_bytes_limit, e->calls, e->steps,
            e->cpu_ns, e->cpu_share, e->failures, e->restarts, e->restart_budget, e->error,
            e->initialized ? "true" : "false", e->busy ? "true" : "false",
            e->stale ? "true" : "false", e->quiesced ? "true" : "false",
            e->closed ? "true" : "false");
    if (ferror(f)) {
        builder_fail(b, -EIO);
        return b->error;
    }
    return 0;
}

static void json_quantiles(FILE *f, const struct gb_inspect_quantiles *q)
{
    fprintf(f,
            "{\"samples\":\"%" PRIu64 "\",\"min_ns\":\"%" PRIu64 "\",\"p50_ns\":\"%" PRIu64
            "\",\"p95_ns\":\"%" PRIu64 "\",\"p99_ns\":\"%" PRIu64 "\",\"max_ns\":\"%" PRIu64
            "\",\"mean_ns\":\"%" PRIu64 "\"}",
            q->count, q->min_ns, q->p50_ns, q->p95_ns, q->p99_ns, q->max_ns, q->mean_ns);
}

int gb_inspect_emit_frames(struct gb_inspect_builder *b, const char *output_name,
                           struct gb_bytes bar_name, const struct gb_inspect_frame_window *w)
{
    if (!b || !w)
        return -EINVAL;
    if (b->error)
        return b->error;
    if (!b->frames_stream) {
        b->frames_stream = open_memstream(&b->frames_buf, &b->frames_len);
        if (!b->frames_stream) {
            builder_fail(b, -errno);
            return b->error;
        }
    }
    FILE *f = b->frames_stream;
    if (b->frames_count++)
        fputc(',', f);
    struct gb_inspect_quantiles lat = {}, iv = {}, prep = {};
    gb_inspect_frame_summarize(w, &lat, &iv, &prep);
    fputs("{\"output\":", f);
    json_cstr(f, output_name ? output_name : "(unnamed)");
    fputs(",\"bar\":", f);
    json_string(f, bar_name);
    fprintf(f,
            ",\"committed\":\"%" PRIu64 "\",\"presented\":\"%" PRIu64 "\",\"discarded\":\"%" PRIu64
            "\",\"dropped_stale\":\"%" PRIu64 "\",\"damage_full\":\"%" PRIu64
            "\",\"damage_partial\":\"%" PRIu64
            "\",\"refresh_ns\":%u,\"wp_flags\":%u,\"clock_id\":%u,\"present_latency\":",
            w->committed, w->presented, w->discarded, w->dropped_stale, w->damage_full,
            w->damage_partial, w->refresh_ns, w->last_flags, w->clock_id);
    json_quantiles(f, &lat);
    fputs(",\"frame_interval\":", f);
    json_quantiles(f, &iv);
    fputs(",\"scene_prepare\":", f);
    json_quantiles(f, &prep);
    fputc('}', f);
    if (ferror(f)) {
        builder_fail(b, -EIO);
        return b->error;
    }
    return 0;
}

int gb_inspect_emit_semantics(struct gb_inspect_builder *b, const char *output_name,
                              struct gb_bytes bar_name, uint64_t revision,
                              const struct gb_semantic_node *nodes, size_t count)
{
    if (!b || (count && !nodes))
        return -EINVAL;
    if (b->error)
        return b->error;
    if (!b->semantics_stream) {
        b->semantics_stream = open_memstream(&b->semantics_buf, &b->semantics_len);
        if (!b->semantics_stream) {
            builder_fail(b, -errno);
            return b->error;
        }
    }
    static const char *const roles[GB_ROLE_COUNT] = {
        "none", "bar",      "group",   "button",      "label",      "image",
        "list", "listitem", "meter",   "progressbar", "scrollarea", "status",
        "tab",  "tablist",  "textbox", "toolbar",     "tooltip",    "widget"};
    FILE *f = b->semantics_stream;
    if (b->semantics_count++)
        fputc(',', f);
    fputs("{\"output\":", f);
    json_cstr(f, output_name ? output_name : "(unnamed)");
    fputs(",\"bar\":", f);
    json_string(f, bar_name);
    fprintf(f, ",\"revision\":\"%" PRIu64 "\",\"nodes\":[", revision);
    for (size_t i = 0; i < count; ++i) {
        if (i)
            fputc(',', f);
        const char *role = nodes[i].role < GB_ROLE_COUNT ? roles[nodes[i].role] : "unknown";
        fprintf(f, "{\"node\":\"%" PRIu64 "\",\"role\":\"%s\",\"id\":", nodes[i].node, role);
        json_string(f, nodes[i].accessibility_id);
        fputs(",\"label\":", f);
        json_string(f, nodes[i].label);
        fputc('}', f);
    }
    fputs("]}", f);
    if (ferror(f)) {
        builder_fail(b, -EIO);
        return b->error;
    }
    return 0;
}

static void encode_ring_json(FILE *f, const struct gb_reactor *r)
{
    struct gb_reactor_stats st = {};
    (void)gb_reactor_get_stats(r, &st);
    const struct gb_ring *ring = &r->ring;
    uint32_t sq_head = ring->sq_head ? __atomic_load_n(ring->sq_head, __ATOMIC_ACQUIRE) : 0;
    uint32_t cq_tail = ring->cq_tail ? __atomic_load_n(ring->cq_tail, __ATOMIC_ACQUIRE) : 0;
    uint32_t sq_dropped =
        ring->sq_dropped ? __atomic_load_n(ring->sq_dropped, __ATOMIC_ACQUIRE) : 0;
    uint32_t cq_overflow =
        ring->cq_overflow ? __atomic_load_n(ring->cq_overflow, __ATOMIC_ACQUIRE) : 0;
    uint32_t sq_unconsumed = ring->tail - sq_head;
    uint32_t cq_ready = cq_tail - ring->head;
    uint64_t pending_queued = 0, ready_local = 0;
    for (uint32_t idx = r->pending_head;
         idx != UINT32_MAX && pending_queued < r->operation_capacity;
         idx = gb_slot_at((struct gb_reactor *)r, idx)->next)
        ++pending_queued;
    for (uint32_t idx = r->ready_head; idx != UINT32_MAX && ready_local < r->operation_capacity;
         idx = gb_slot_at((struct gb_reactor *)r, idx)->next)
        ++ready_local;
    fprintf(f,
            "{\"sq_entries\":%u,\"cq_entries\":%u,\"sq_unconsumed\":%u,\"cq_ready\":%u,"
            "\"sq_high_water\":%u,\"cq_high_water\":%u,\"live_high_water\":\"%" PRIu64 "\","
            "\"pending_queued\":\"%" PRIu64 "\",\"ready_local\":\"%" PRIu64
            "\",\"kernel_requests\":\"%" PRIu64 "\",\"operations\":\"%" PRIu64
            "\",\"sources\":\"%" PRIu64 "\",\"timers\":\"%" PRIu64
            "\",\"operations_high_water\":\"%" PRIu64 "\",\"sources_high_water\":\"%" PRIu64
            "\",\"kernel_high_water\":\"%" PRIu64 "\",\"pending_high_water\":\"%" PRIu64
            "\",\"enter_calls\":\"%" PRIu64 "\",\"overflow_observations\":\"%" PRIu64
            "\",\"sq_dropped\":%u,\"cq_overflow\":%u,\"no_iowait\":%s,\"registered_fd\":%s,"
            "\"operation_storage_bytes\":\"%" PRIu64 "\",\"source_storage_bytes\":\"%" PRIu64
            "\",\"deadline_storage_bytes\":\"%" PRIu64 "\",\"counter_storage_bytes\":\"%" PRIu64
            "\"}",
            ring->sq_entries, ring->cq_entries, sq_unconsumed, cq_ready, st.sq_high_water,
            st.cq_high_water, ring->live_high_water, pending_queued, ready_local,
            st.kernel_requests, st.operations, st.sources, st.timers, st.operations_high_water,
            st.sources_high_water, st.kernel_high_water, st.pending_high_water, ring->enter_calls,
            ring->overflow_observations, sq_dropped, cq_overflow,
            ring->no_iowait ? "true" : "false", ring->registered_fd >= 0 ? "true" : "false",
            (uint64_t)st.operation_storage_bytes, (uint64_t)st.source_storage_bytes,
            (uint64_t)st.deadline_storage_bytes, st.counter_storage_bytes);
}

static void builder_destroy(struct gb_inspect_builder *b)
{
    if (b->outputs_stream)
        (void)fclose(b->outputs_stream);
    if (b->providers_stream)
        (void)fclose(b->providers_stream);
    if (b->frames_stream)
        (void)fclose(b->frames_stream);
    if (b->semantics_stream)
        (void)fclose(b->semantics_stream);
    free(b->status_buf);
    free(b->outputs_buf);
    free(b->providers_buf);
    free(b->frames_buf);
    free(b->semantics_buf);
    *b = (struct gb_inspect_builder){};
}

static int build_response_frame(const struct gb_inspect_source *src, uint32_t topics,
                                struct gb_bytes bar_filter, struct gb_bytes output_filter,
                                uint8_t **out_buf, size_t *out_len)
{
    *out_buf = nullptr;
    *out_len = 0;
    struct gb_inspect_builder b = {};
    int r = 0;
    if (src->collect && (topics & (GB_INSPECT_STATUS | GB_INSPECT_OUTPUTS | GB_INSPECT_PROVIDERS |
                                   GB_INSPECT_FRAMES | GB_INSPECT_SEMANTICS))) {
        r = src->collect(src->owner, topics, bar_filter, output_filter, &b);
        if (!r && b.error)
            r = b.error;
    }
    if (b.outputs_stream) {
        if (fclose(b.outputs_stream) == EOF && !r)
            r = -EIO;
        b.outputs_stream = nullptr;
    }
    if (b.providers_stream) {
        if (fclose(b.providers_stream) == EOF && !r)
            r = -EIO;
        b.providers_stream = nullptr;
    }
    if (b.frames_stream) {
        if (fclose(b.frames_stream) == EOF && !r)
            r = -EIO;
        b.frames_stream = nullptr;
    }
    if (b.semantics_stream) {
        if (fclose(b.semantics_stream) == EOF && !r)
            r = -EIO;
        b.semantics_stream = nullptr;
    }

    char *json = nullptr;
    size_t json_len = 0;
    if (!r) {
        FILE *f = open_memstream(&json, &json_len);
        if (!f) {
            r = -errno;
        } else {
            fputc('{', f);
            bool comma = false;
            if (topics & GB_INSPECT_STATUS) {
                fputs("\"status\":", f);
                fputs(b.has_status ? b.status_buf : "null", f);
                comma = true;
            }
            if (topics & GB_INSPECT_RING) {
                if (comma)
                    fputc(',', f);
                fputs("\"ring\":", f);
                if (src->reactor)
                    encode_ring_json(f, src->reactor);
                else
                    fputs("null", f);
                comma = true;
            }
            if (topics & GB_INSPECT_OUTPUTS) {
                if (comma)
                    fputc(',', f);
                fputs("\"outputs\":[", f);
                if (b.outputs_buf && b.outputs_len)
                    fwrite(b.outputs_buf, 1, b.outputs_len, f);
                fputc(']', f);
                comma = true;
            }
            if (topics & GB_INSPECT_PROVIDERS) {
                if (comma)
                    fputc(',', f);
                fputs("\"providers\":[", f);
                if (b.providers_buf && b.providers_len)
                    fwrite(b.providers_buf, 1, b.providers_len, f);
                fputc(']', f);
                comma = true;
            }
            if (topics & GB_INSPECT_FRAMES) {
                if (comma)
                    fputc(',', f);
                fputs("\"frames\":[", f);
                if (b.frames_buf && b.frames_len)
                    fwrite(b.frames_buf, 1, b.frames_len, f);
                fputc(']', f);
                comma = true;
            }
            if (topics & GB_INSPECT_SEMANTICS) {
                if (comma)
                    fputc(',', f);
                fputs("\"semantics\":[", f);
                if (b.semantics_buf && b.semantics_len)
                    fwrite(b.semantics_buf, 1, b.semantics_len, f);
                fputc(']', f);
            }
            fputs("}\n", f);
            if (fclose(f) == EOF)
                r = -EIO;
        }
    }
    builder_destroy(&b);
    if (json_len > GB_INSPECT_MAX_PAYLOAD)
        r = -EFBIG;

    uint32_t payload = r < 0 ? 0 : (uint32_t)json_len;
    size_t total = 16u + (size_t)payload;
    uint8_t *frame = malloc(total);
    if (!frame) {
        free(json);
        return -ENOMEM;
    }
    gb_put_u32(frame + 0, GB_INSPECT_MAGIC);
    put_u16(frame + 4, (uint16_t)GB_INSPECT_VERSION);
    int16_t wire_status = r < -32767 ? -32767 : (int16_t)r;
    put_u16(frame + 6, (uint16_t)wire_status);
    gb_put_u32(frame + 8, topics);
    gb_put_u32(frame + 12, payload);
    if (payload && json)
        memcpy(frame + 16, json, payload);
    free(json);
    *out_buf = frame;
    *out_len = total;
    return 0;
}

/* ---- Non-blocking io_uring UNIX control socket server ------------------------ */

enum client_phase : uint8_t {
    CLIENT_FREE,
    CLIENT_RECV_HDR,
    CLIENT_RECV_BODY,
    CLIENT_WAIT_RELOAD,
    CLIENT_SEND,
    CLIENT_WAIT_OUT,
    CLIENT_CLOSING
};

struct inspect_client {
    struct gb_event_sink sink;
    struct gb_inspect_server *server;
    uint64_t owner, wait_reload_id;
    gb_source source;
    gb_ticket io, io_cancel, timer, timer_cancel;
    uint8_t req_hdr[16];
    uint8_t *req_body;
    uint32_t req_got, req_need, topics, bar_len, out_len;
    uint16_t op;
    uint8_t *resp_buf;
    size_t resp_len, resp_sent;
    enum client_phase phase;
    bool io_cancel_sent, timer_cancel_sent;
};

struct gb_inspect_server {
    struct gb_event_sink sink;
    struct gb_reactor *reactor;
    struct gb_inspect_source source;
    uint64_t listen_owner;
    gb_source listen_source;
    gb_ticket listen_poll, listen_cancel;
    char *socket_path;
    struct inspect_client clients[GB_INSPECT_MAX_CLIENTS];
    bool stopping, unlinked, listen_cancel_sent, accept_pending;
};

int gb_inspect_default_socket_path(char **out_path)
{
    if (!out_path)
        return -EINVAL;
    *out_path = nullptr;
    const char *env = getenv("GAYBAR_CONTROL_SOCKET");
    if (env && *env) {
        char *copy = strdup(env);
        if (!copy)
            return -ENOMEM;
        *out_path = copy;
        return 0;
    }
    char *dir = nullptr;
    int r = gb_user_runtime_dir(&dir);
    if (r < 0)
        return r;
    static constexpr char suffix[] = "/control.sock";
    size_t dlen = strlen(dir), total;
    if (ckd_add(&total, dlen, sizeof(suffix))) {
        free(dir);
        return -EOVERFLOW;
    }
    char *full = malloc(total);
    if (!full) {
        free(dir);
        return -ENOMEM;
    }
    memcpy(full, dir, dlen);
    memcpy(full + dlen, suffix, sizeof(suffix));
    free(dir);
    *out_path = full;
    return 0;
}

static int build_reload_frame(int wire_err, bool queued, uint64_t req_id,
                              const struct gb_reload_report *rep, uint8_t **out_buf,
                              size_t *out_len)
{
    *out_buf = nullptr;
    *out_len = 0;
    char *json = nullptr;
    size_t json_len = 0;
    int r = wire_err;
    if (!r) {
        FILE *f = open_memstream(&json, &json_len);
        if (!f) {
            r = -errno;
        } else {
            if (queued) {
                fprintf(f, "{\"ok\":true,\"queued\":true,\"request_id\":\"%" PRIu64 "\"}\n",
                        req_id);
            } else if (rep) {
                fprintf(f,
                        "{\"ok\":%s,\"queued\":false,\"error\":%d,\"generation\":\"%" PRIu64
                        "\",\"retained\":\"%" PRIu64 "\",\"started\":\"%" PRIu64
                        "\",\"retired\":\"%" PRIu64 "\",\"redraw\":%s,\"config_path\":",
                        rep->ok ? "true" : "false", rep->error, rep->generation, rep->retained,
                        rep->started, rep->retired, rep->redraw ? "true" : "false");
                json_cstr(f, rep->config_path ? rep->config_path : "");
                fprintf(f, ",\"span\":[%u,%u],\"message\":", rep->span_start, rep->span_end);
                json_cstr(f, rep->message ? rep->message : "");
                fputs("}\n", f);
            } else {
                fputs("{\"ok\":true,\"queued\":false}\n", f);
            }
            if (fclose(f) == EOF)
                r = -EIO;
        }
    }
    if (json_len > GB_INSPECT_MAX_PAYLOAD)
        r = -EFBIG;
    uint32_t payload = r < 0 ? 0 : (uint32_t)json_len;
    size_t total = 16u + (size_t)payload;
    uint8_t *frame = malloc(total);
    if (!frame) {
        free(json);
        return -ENOMEM;
    }
    gb_put_u32(frame + 0, GB_INSPECT_MAGIC);
    put_u16(frame + 4, (uint16_t)GB_INSPECT_VERSION);
    int16_t wire_status = r < -32767 ? -32767 : (int16_t)r;
    put_u16(frame + 6, (uint16_t)wire_status);
    gb_put_u32(frame + 8, 0);
    gb_put_u32(frame + 12, payload);
    if (payload && json)
        memcpy(frame + 16, json, payload);
    free(json);
    *out_buf = frame;
    *out_len = total;
    return 0;
}

static void client_begin_close(struct inspect_client *c)
{
    if (c->phase == CLIENT_FREE)
        return;
    c->phase = CLIENT_CLOSING;
    if (c->io && !c->io_cancel && !c->io_cancel_sent) {
        if (!gb_reactor_cancel(c->server->reactor, c->owner, c->io, c, &c->io_cancel))
            c->io_cancel_sent = true;
    }
    if (c->timer && !c->timer_cancel && !c->timer_cancel_sent) {
        if (!gb_reactor_cancel(c->server->reactor, c->owner, c->timer, c, &c->timer_cancel))
            c->timer_cancel_sent = true;
    }
}

static void client_try_reclaim(struct inspect_client *c)
{
    if (c->phase != CLIENT_CLOSING)
        return;
    if (c->io || c->io_cancel || c->timer || c->timer_cancel) {
        client_begin_close(c);
        return;
    }
    if (c->source) {
        (void)gb_reactor_source_release(c->server->reactor, c->owner, c->source);
        c->source = 0;
    }
    free_sized(c->req_body, c->req_need);
    c->req_body = nullptr;
    free_sized(c->resp_buf, c->resp_len);
    c->resp_buf = nullptr;
    c->req_got = c->req_need = 0;
    c->resp_len = c->resp_sent = 0;
    c->io_cancel_sent = c->timer_cancel_sent = false;
    c->phase = CLIENT_FREE;
}

static void client_submit_send(struct inspect_client *c)
{
    if (c->resp_sent >= c->resp_len) {
        client_begin_close(c);
        client_try_reclaim(c);
        return;
    }
    size_t rem = c->resp_len - c->resp_sent;
    uint32_t chunk = rem > 65536u ? 65536u : (uint32_t)rem;
    c->phase = CLIENT_SEND;
    int r =
        gb_reactor_io(c->server->reactor, c->owner, c->source, GB_IO_SEND,
                      c->resp_buf + c->resp_sent, chunk, 0, MSG_DONTWAIT | MSG_NOSIGNAL, c, &c->io);
    if (r < 0) {
        client_begin_close(c);
        client_try_reclaim(c);
    }
}

static void client_handle_request(struct inspect_client *c)
{
    struct gb_bytes bar_f = {}, out_f = {};
    if (c->bar_len)
        bar_f = (struct gb_bytes){c->req_body, c->bar_len};
    if (c->out_len)
        out_f = (struct gb_bytes){c->req_body + c->bar_len, c->out_len};
    int r = build_response_frame(&c->server->source, c->topics, bar_f, out_f, &c->resp_buf,
                                 &c->resp_len);
    free_sized(c->req_body, c->req_need);
    c->req_body = nullptr;
    c->req_need = 0;
    if (r < 0) {
        client_begin_close(c);
        client_try_reclaim(c);
        return;
    }
    c->resp_sent = 0;
    client_submit_send(c);
}

static int client_event(void *ctx, const struct gb_io_event *ev)
{
    struct inspect_client *c = ctx;
    struct gb_reactor *r = c->server->reactor;
    if (ev->owner != c->owner || (ev->flags & IORING_CQE_F_MORE))
        return -EPROTO;
    if (ev->ticket == c->io_cancel) {
        c->io_cancel = 0;
        int ret = gb_reactor_retire(r, c->owner, ev->ticket);
        client_try_reclaim(c);
        return ret;
    }
    if (ev->ticket == c->timer_cancel) {
        c->timer_cancel = 0;
        int ret = gb_reactor_retire(r, c->owner, ev->ticket);
        client_try_reclaim(c);
        return ret;
    }
    if (ev->ticket == c->timer) {
        c->timer = 0;
        int ret = gb_reactor_retire(r, c->owner, ev->ticket);
        if (c->phase != CLIENT_FREE && c->phase != CLIENT_CLOSING)
            client_begin_close(c);
        client_try_reclaim(c);
        return ret;
    }
    if (ev->ticket != c->io)
        return -ESTALE;
    c->io = 0;
    int32_t res = ev->result;
    int ret = gb_reactor_retire(r, c->owner, ev->ticket);
    if (ret < 0)
        return ret;
    if (c->phase == CLIENT_CLOSING || c->server->stopping) {
        client_begin_close(c);
        client_try_reclaim(c);
        return 0;
    }

    if (c->phase == CLIENT_RECV_HDR) {
        if (res == -EAGAIN) {
            if (gb_reactor_watch(r, c->owner, c->source, POLLIN, false, c, &c->io) < 0)
                client_begin_close(c);
            else
                c->phase = CLIENT_WAIT_OUT;
            client_try_reclaim(c);
            return 0;
        }
        if (res <= 0) {
            client_begin_close(c);
            client_try_reclaim(c);
            return 0;
        }
        c->req_got += (uint32_t)res;
        if (c->req_got < 16u) {
            if (gb_reactor_io(r, c->owner, c->source, GB_IO_RECV, c->req_hdr + c->req_got,
                              16u - c->req_got, 0, MSG_DONTWAIT, c, &c->io) < 0)
                client_begin_close(c);
            client_try_reclaim(c);
            return 0;
        }
        uint32_t magic = gb_get_u32(c->req_hdr + 0);
        uint16_t ver = get_u16(c->req_hdr + 4);
        uint16_t op = get_u16(c->req_hdr + 6);
        uint32_t topics = gb_get_u32(c->req_hdr + 8);
        uint16_t bar_len = get_u16(c->req_hdr + 12);
        uint16_t out_len = get_u16(c->req_hdr + 14);
        if (magic != GB_INSPECT_MAGIC || ver != GB_INSPECT_VERSION || bar_len > 1024u ||
            out_len > 1024u) {
            client_begin_close(c);
            client_try_reclaim(c);
            return 0;
        }
        if (op == GB_CONTROL_OP_WALLPAPER_NEXT) {
            int status = (topics || bar_len || out_len) ? -EINVAL
                         : c->server->source.wallpaper_next
                             ? c->server->source.wallpaper_next(c->server->source.owner)
                             : -ENOTSUP;
            if (build_reload_frame(status, false, 0, nullptr, &c->resp_buf, &c->resp_len) < 0) {
                client_begin_close(c);
                client_try_reclaim(c);
            } else {
                c->resp_sent = 0;
                client_submit_send(c);
            }
            return 0;
        }
        if (op == GB_CONTROL_OP_RELOAD_WAIT || op == GB_CONTROL_OP_RELOAD_ASYNC) {
            if (bar_len != 0 || out_len != 0) {
                client_begin_close(c);
                client_try_reclaim(c);
                return 0;
            }
            c->op = op;
            if (!c->server->source.request_reload) {
                if (build_reload_frame(-ENOTSUP, false, 0, nullptr, &c->resp_buf, &c->resp_len) <
                    0) {
                    client_begin_close(c);
                    client_try_reclaim(c);
                    return 0;
                }
                c->resp_sent = 0;
                client_submit_send(c);
                return 0;
            }
            uint64_t req_id = 0;
            struct gb_reload_report imm = {};
            int rc = c->server->source.request_reload(c->server->source.owner, &req_id, &imm);
            if (rc < 0) {
                int fr =
                    (imm.message || imm.config_path)
                        ? build_reload_frame(0, false, 0, &imm, &c->resp_buf, &c->resp_len)
                        : build_reload_frame(rc, false, 0, nullptr, &c->resp_buf, &c->resp_len);
                if (fr < 0) {
                    client_begin_close(c);
                    client_try_reclaim(c);
                    return 0;
                }
                c->resp_sent = 0;
                client_submit_send(c);
                return 0;
            }
            if (rc == 0) {
                if (build_reload_frame(0, false, 0, &imm, &c->resp_buf, &c->resp_len) < 0) {
                    client_begin_close(c);
                    client_try_reclaim(c);
                    return 0;
                }
                c->resp_sent = 0;
                client_submit_send(c);
                return 0;
            }
            if (op == GB_CONTROL_OP_RELOAD_ASYNC) {
                if (build_reload_frame(0, true, req_id, nullptr, &c->resp_buf, &c->resp_len) < 0) {
                    client_begin_close(c);
                    client_try_reclaim(c);
                    return 0;
                }
                c->resp_sent = 0;
                client_submit_send(c);
                return 0;
            }
            c->phase = CLIENT_WAIT_RELOAD;
            c->wait_reload_id = req_id;
            if (c->timer) {
                uint64_t now = 0, end = UINT64_MAX;
                if (!gb_sys_monotonic(&now) && !ckd_add(&end, now, UINT64_C(30'000'000'000)))
                    (void)gb_reactor_reschedule(r, c->owner, c->timer, end);
            }
            return 0;
        }
        if (op != GB_CONTROL_OP_INSPECT || !(topics & GB_INSPECT_ALL) ||
            (topics & ~GB_INSPECT_ALL)) {
            client_begin_close(c);
            client_try_reclaim(c);
            return 0;
        }
        c->op = op;
        c->topics = topics;
        c->bar_len = bar_len;
        c->out_len = out_len;
        c->req_need = (uint32_t)bar_len + (uint32_t)out_len;
        c->req_got = 0;
        if (!c->req_need) {
            client_handle_request(c);
            return 0;
        }
        c->req_body = malloc(c->req_need);
        if (!c->req_body) {
            client_begin_close(c);
            client_try_reclaim(c);
            return 0;
        }
        c->phase = CLIENT_RECV_BODY;
        if (gb_reactor_io(r, c->owner, c->source, GB_IO_RECV, c->req_body, c->req_need, 0,
                          MSG_DONTWAIT, c, &c->io) < 0) {
            client_begin_close(c);
            client_try_reclaim(c);
        }
        return 0;
    }

    if (c->phase == CLIENT_WAIT_OUT) {
        if (res < 0) {
            client_begin_close(c);
            client_try_reclaim(c);
            return 0;
        }
        if (!c->resp_buf && !c->req_body) {
            c->phase = CLIENT_RECV_HDR;
            if (gb_reactor_io(r, c->owner, c->source, GB_IO_RECV, c->req_hdr + c->req_got,
                              16u - c->req_got, 0, MSG_DONTWAIT, c, &c->io) < 0) {
                client_begin_close(c);
                client_try_reclaim(c);
            }
        } else if (!c->resp_buf) {
            c->phase = CLIENT_RECV_BODY;
            if (gb_reactor_io(r, c->owner, c->source, GB_IO_RECV, c->req_body + c->req_got,
                              c->req_need - c->req_got, 0, MSG_DONTWAIT, c, &c->io) < 0) {
                client_begin_close(c);
                client_try_reclaim(c);
            }
        } else {
            client_submit_send(c);
        }
        return 0;
    }

    if (c->phase == CLIENT_RECV_BODY) {
        if (res == -EAGAIN) {
            c->phase = CLIENT_WAIT_OUT;
            if (gb_reactor_watch(r, c->owner, c->source, POLLIN, false, c, &c->io) < 0) {
                client_begin_close(c);
                client_try_reclaim(c);
            }
            return 0;
        }
        if (res <= 0) {
            client_begin_close(c);
            client_try_reclaim(c);
            return 0;
        }
        c->req_got += (uint32_t)res;
        if (c->req_got < c->req_need) {
            if (gb_reactor_io(r, c->owner, c->source, GB_IO_RECV, c->req_body + c->req_got,
                              c->req_need - c->req_got, 0, MSG_DONTWAIT, c, &c->io) < 0) {
                client_begin_close(c);
                client_try_reclaim(c);
            }
            return 0;
        }
        client_handle_request(c);
        return 0;
    }

    if (c->phase == CLIENT_SEND) {
        if (res == -EAGAIN) {
            c->phase = CLIENT_WAIT_OUT;
            if (gb_reactor_watch(r, c->owner, c->source, POLLOUT, false, c, &c->io) < 0) {
                client_begin_close(c);
                client_try_reclaim(c);
            }
            return 0;
        }
        if (res <= 0) {
            client_begin_close(c);
            client_try_reclaim(c);
            return 0;
        }
        c->resp_sent += (uint32_t)res;
        client_submit_send(c);
        return 0;
    }
    return 0;
}

static void accept_ready_clients(struct gb_inspect_server *s)
{
    if (s->stopping || !s->listen_source)
        return;
    int lfd = -1;
    if (gb_reactor_source_borrow(s->reactor, s->listen_owner, s->listen_source, &lfd) < 0)
        return;
    for (unsigned burst = 0; burst < GB_INSPECT_MAX_CLIENTS * 2; ++burst) {
        int cfd = accept4(lfd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0)
            break;
        struct ucred cred = {};
        socklen_t clen = sizeof(cred);
        if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) < 0 || cred.uid != geteuid()) {
            (void)close(cfd);
            continue;
        }
        struct inspect_client *slot = nullptr;
        for (unsigned i = 0; i < GB_INSPECT_MAX_CLIENTS; ++i) {
            if (s->clients[i].phase == CLIENT_FREE) {
                slot = &s->clients[i];
                break;
            }
        }
        if (!slot) {
            (void)close(cfd);
            continue;
        }
        gb_source src = 0;
        if (gb_reactor_source_adopt(s->reactor, slot->owner, cfd, &src) < 0) {
            (void)close(cfd);
            continue;
        }
        slot->source = src;
        slot->phase = CLIENT_RECV_HDR;
        slot->req_got = slot->req_need = 0;
        slot->resp_len = slot->resp_sent = 0;
        slot->io_cancel_sent = slot->timer_cancel_sent = false;
        uint64_t now = 0, end = UINT64_MAX;
        if (!gb_sys_monotonic(&now) && !ckd_add(&end, now, UINT64_C(2000000000)))
            (void)gb_reactor_at(s->reactor, slot->owner, end, slot, &slot->timer);
        if (gb_reactor_io(s->reactor, slot->owner, slot->source, GB_IO_RECV, slot->req_hdr, 16u, 0,
                          MSG_DONTWAIT, slot, &slot->io) < 0) {
            client_begin_close(slot);
            client_try_reclaim(slot);
        }
    }
}

static int listen_event(void *ctx, const struct gb_io_event *ev)
{
    struct gb_inspect_server *s = ctx;
    if (ev->owner != s->listen_owner)
        return -EPROTO;
    if (ev->ticket == s->listen_cancel) {
        s->listen_cancel = 0;
        return gb_reactor_retire(s->reactor, s->listen_owner, ev->ticket);
    }
    if (ev->ticket != s->listen_poll)
        return -ESTALE;
    bool more = (ev->flags & IORING_CQE_F_MORE) != 0;
    if (!more) {
        s->listen_poll = 0;
        int ret = gb_reactor_retire(s->reactor, s->listen_owner, ev->ticket);
        if (ret < 0)
            return ret;
    }
    if (!s->stopping && ev->result >= 0) {
        accept_ready_clients(s);
        if (!more && !s->listen_poll) {
            (void)gb_reactor_watch(s->reactor, s->listen_owner, s->listen_source, POLLIN, true, s,
                                   &s->listen_poll);
        }
    }
    return 0;
}

int gb_inspect_server_start(struct gb_inspect_server **out, struct gb_reactor *reactor,
                            uint64_t first_epoch, const char *socket_path,
                            const struct gb_inspect_source *source)
{
    if (!out || !reactor || !first_epoch || !source)
        return -EINVAL;
    *out = nullptr;
    if (first_epoch > UINT64_MAX - GB_INSPECT_MAX_CLIENTS)
        return -EOVERFLOW;

    char *owned_path = nullptr;
    int r = 0;
    if (socket_path && *socket_path) {
        owned_path = strdup(socket_path);
        if (!owned_path)
            return -ENOMEM;
    } else {
        r = gb_inspect_default_socket_path(&owned_path);
        if (r < 0)
            return r;
    }

    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    size_t plen = strlen(owned_path);
    if (!plen || plen >= sizeof(addr.sun_path)) {
        free(owned_path);
        return -ENAMETOOLONG;
    }
    memcpy(addr.sun_path, owned_path, plen + 1);

    struct stat existing;
    if (lstat(owned_path, &existing) == 0) {
        if (!S_ISSOCK(existing.st_mode) || existing.st_uid != geteuid()) {
            free(owned_path);
            return -EEXIST;
        }
        int pfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (pfd >= 0) {
            int cr = connect(pfd, (const struct sockaddr *)&addr, (socklen_t)sizeof(addr));
            int cerr = cr < 0 ? errno : 0;
            (void)close(pfd);
            if (cr == 0 || cerr == EINPROGRESS || cerr == EAGAIN) {
                gb_diag_error("control socket '%s' is already in use by a running Gaybar instance",
                              owned_path);
                gb_diag_tip("run 'gaybar reload' to update the active bar, or set "
                            "GAYBAR_CONTROL_SOCKET for an isolated instance");
                free(owned_path);
                return -EADDRINUSE;
            }
        }
        if (unlink(owned_path) < 0 && errno != ENOENT) {
            r = -errno;
            free(owned_path);
            return r;
        }
    } else if (errno != ENOENT) {
        r = -errno;
        free(owned_path);
        return r;
    }

    int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (lfd < 0) {
        r = -errno;
        free(owned_path);
        return r;
    }
    if (fchmod(lfd, 0600) < 0 ||
        bind(lfd, (const struct sockaddr *)&addr, (socklen_t)sizeof(addr)) < 0 ||
        chmod(owned_path, 0600) < 0 || listen(lfd, 16) < 0) {
        r = -errno;
        (void)close(lfd);
        free(owned_path);
        return r;
    }

    struct gb_inspect_server *s = calloc(1, sizeof(*s));
    if (!s) {
        (void)unlink(owned_path);
        (void)close(lfd);
        free(owned_path);
        return -ENOMEM;
    }
    s->sink.accept = listen_event;
    s->reactor = reactor;
    s->source = *source;
    if (!s->source.reactor)
        s->source.reactor = reactor;
    s->listen_owner = first_epoch;
    s->socket_path = owned_path;
    for (unsigned i = 0; i < GB_INSPECT_MAX_CLIENTS; ++i) {
        s->clients[i].sink.accept = client_event;
        s->clients[i].server = s;
        s->clients[i].owner = first_epoch + 1 + i;
        s->clients[i].phase = CLIENT_FREE;
    }

    r = gb_reactor_source_adopt(reactor, s->listen_owner, lfd, &s->listen_source);
    if (r < 0) {
        (void)unlink(owned_path);
        (void)close(lfd);
        free(owned_path);
        free(s);
        return r;
    }
    r = gb_reactor_watch(reactor, s->listen_owner, s->listen_source, POLLIN, true, s,
                         &s->listen_poll);
    if (r < 0) {
        (void)gb_reactor_source_release(reactor, s->listen_owner, s->listen_source);
        (void)unlink(owned_path);
        free(owned_path);
        free(s);
        return r;
    }
    *out = s;
    return 0;
}

const char *gb_inspect_server_path(const struct gb_inspect_server *server)
{
    return server ? server->socket_path : nullptr;
}

void gb_inspect_server_complete_reload(struct gb_inspect_server *s, uint64_t request_id,
                                       const struct gb_reload_report *report)
{
    if (!s || s->stopping || !report)
        return;
    for (unsigned i = 0; i < GB_INSPECT_MAX_CLIENTS; ++i) {
        struct inspect_client *c = &s->clients[i];
        if (c->phase == CLIENT_WAIT_RELOAD && c->wait_reload_id <= request_id) {
            if (build_reload_frame(0, false, 0, report, &c->resp_buf, &c->resp_len) < 0) {
                client_begin_close(c);
                client_try_reclaim(c);
                continue;
            }
            c->resp_sent = 0;
            client_submit_send(c);
        }
    }
}

int gb_inspect_server_progress(struct gb_inspect_server *s)
{
    if (!s)
        return -EINVAL;
    if (s->stopping) {
        if (!s->unlinked && s->socket_path) {
            (void)unlink(s->socket_path);
            s->unlinked = true;
        }
        if (s->listen_poll && !s->listen_cancel && !s->listen_cancel_sent) {
            if (!gb_reactor_cancel(s->reactor, s->listen_owner, s->listen_poll, s,
                                   &s->listen_cancel))
                s->listen_cancel_sent = true;
        }
        if (!s->listen_poll && !s->listen_cancel && s->listen_source) {
            int r = gb_reactor_source_release(s->reactor, s->listen_owner, s->listen_source);
            if (r < 0)
                return r;
            s->listen_source = 0;
        }
    }
    for (unsigned i = 0; i < GB_INSPECT_MAX_CLIENTS; ++i) {
        if (s->stopping && s->clients[i].phase != CLIENT_FREE)
            client_begin_close(&s->clients[i]);
        if (s->clients[i].phase == CLIENT_CLOSING)
            client_try_reclaim(&s->clients[i]);
    }
    return 0;
}

void gb_inspect_server_stop(struct gb_inspect_server *s)
{
    if (!s)
        return;
    s->stopping = true;
    (void)gb_inspect_server_progress(s);
}

bool gb_inspect_server_closed(const struct gb_inspect_server *s)
{
    if (!s)
        return true;
    if (!s->stopping || s->listen_poll || s->listen_cancel || s->listen_source)
        return false;
    for (unsigned i = 0; i < GB_INSPECT_MAX_CLIENTS; ++i)
        if (s->clients[i].phase != CLIENT_FREE)
            return false;
    return true;
}

int gb_inspect_server_destroy(struct gb_inspect_server **server)
{
    if (!server)
        return -EINVAL;
    struct gb_inspect_server *s = *server;
    if (!s)
        return 0;
    if (!gb_inspect_server_closed(s))
        return -EBUSY;
    free(s->socket_path);
    free_sized(s, sizeof(*s));
    *server = nullptr;
    return 0;
}

/* ---- Live inspection CLI client & human-readable report --------------------- */

static int poll_io_until(int fd, short events, uint64_t end)
{
    for (;;) {
        uint64_t now;
        int r = gb_sys_monotonic(&now);
        if (r < 0)
            return r;
        if (now >= end)
            return -ETIMEDOUT;
        uint64_t rem_ns = end - now;
        int ms = rem_ns / 1'000'000 > (uint64_t)INT32_MAX ? INT32_MAX : (int)(rem_ns / 1'000'000);
        if (!ms)
            ms = 1;
        struct pollfd pfd = {.fd = fd, .events = events};
        int pr = poll(&pfd, 1, ms);
        if (pr > 0)
            return 0;
        if (pr < 0 && errno != EINTR)
            return -errno;
    }
}

static int send_all_bounded(int fd, const uint8_t *buf, size_t len, uint64_t end)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int r = poll_io_until(fd, POLLOUT, end);
            if (r < 0)
                return r;
            continue;
        }
        return n < 0 ? -errno : -EPIPE;
    }
    return 0;
}

static int recv_all_bounded(int fd, uint8_t *buf, size_t len, uint64_t end)
{
    size_t got = 0;
    while (got < len) {
        ssize_t n = recv(fd, buf + got, len - got, MSG_DONTWAIT);
        if (n > 0) {
            got += (size_t)n;
            continue;
        }
        if (n == 0)
            return -ECONNRESET;
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            int r = poll_io_until(fd, POLLIN, end);
            if (r < 0)
                return r;
            continue;
        }
        return -errno;
    }
    return 0;
}

static void print_human_json(const char *json, size_t len, uint32_t topics)
{
    /* Format clean section headers + indented structured view of the canonical
     * JSON snapshot while keeping exact values, winning spans and quantiles. */
    bool color = gb_cli_use_color(stdout);
    bool tty = gb_cli_is_tty(stdout);
    fprintf(stdout, "%sGaybar Live Runtime Inspection%s (topics=0x%02x)\n", gb_ansi_bold(color),
            gb_ansi_reset(color), topics);
    int depth = 0;
    bool in_str = false;
    for (size_t i = 0; i < len; ++i) {
        char c = json[i];
        if (in_str) {
            size_t start = i;
            bool esc = false;
            while (i < len) {
                char sc = json[i];
                if (esc) {
                    esc = false;
                    ++i;
                    continue;
                }
                if (sc == '\\') {
                    esc = true;
                    ++i;
                    continue;
                }
                if (sc == '"')
                    break;
                ++i;
            }
            gb_term_write_sanitized(
                stdout, (struct gb_bytes){(const uint8_t *)(json + start), (uint32_t)(i - start)},
                tty);
            if (i < len && json[i] == '"') {
                fputc('"', stdout);
                in_str = false;
            }
            continue;
        }
        if (c == '"') {
            in_str = true;
            fputc(c, stdout);
        } else if (c == '{' || c == '[') {
            fputc(c, stdout);
            if (i + 1 < len && json[i + 1] != '}' && json[i + 1] != ']') {
                ++depth;
                fputc('\n', stdout);
                for (int d = 0; d < depth; ++d)
                    fputs("  ", stdout);
            }
        } else if (c == '}' || c == ']') {
            if (i > 0 && json[i - 1] != '{' && json[i - 1] != '[') {
                --depth;
                fputc('\n', stdout);
                for (int d = 0; d < depth; ++d)
                    fputs("  ", stdout);
            }
            fputc(c, stdout);
        } else if (c == ',') {
            fputs(",\n", stdout);
            for (int d = 0; d < depth; ++d)
                fputs("  ", stdout);
        } else if (c == ':') {
            fputs(": ", stdout);
        } else if (c != '\n') {
            fputc(c, stdout);
        }
    }
    fputc('\n', stdout);
}

static bool json_extract_cstr(const char *json, const char *key, char *out, size_t cap)
{
    out[0] = '\0';
    if (!json || !key || !cap)
        return false;
    const char *p = strstr(json, key);
    if (!p)
        return false;
    p += strlen(key);
    while (*p == ' ' || *p == ':')
        ++p;
    if (*p != '"')
        return false;
    ++p;
    size_t pos = 0;
    while (*p && *p != '"' && pos + 1 < cap) {
        if (*p == '\\' && p[1]) {
            ++p;
            out[pos++] = *p++;
        } else {
            out[pos++] = *p++;
        }
    }
    out[pos] = '\0';
    return true;
}

static int format_reload_outcome(const char *body, size_t len, bool json_mode)
{
    bool ok = body && strstr(body, "\"ok\":true") != nullptr;
    bool queued = body && strstr(body, "\"queued\":true") != nullptr;
    if (json_mode) {
        if (len && body)
            fwrite(body, 1, len, stdout);
        if (fflush(stdout) == EOF || ferror(stdout))
            return -EIO;
        if (!ok) {
            gb_diag_mark_emitted();
            return -EINVAL;
        }
        return 0;
    }

    bool color = gb_cli_use_color(stdout);
    bool tty = gb_cli_is_tty(stdout);
    char req_id[32] = {}, gen[32] = {}, ret[32] = {}, start_cnt[32] = {}, retired[32] = {};
    char cfg_path[256] = {}, msg[256] = {};
    (void)json_extract_cstr(body, "\"request_id\"", req_id, sizeof(req_id));
    (void)json_extract_cstr(body, "\"generation\"", gen, sizeof(gen));
    (void)json_extract_cstr(body, "\"retained\"", ret, sizeof(ret));
    (void)json_extract_cstr(body, "\"started\"", start_cnt, sizeof(start_cnt));
    (void)json_extract_cstr(body, "\"retired\"", retired, sizeof(retired));
    (void)json_extract_cstr(body, "\"config_path\"", cfg_path, sizeof(cfg_path));
    (void)json_extract_cstr(body, "\"message\"", msg, sizeof(msg));

    if (queued) {
        fprintf(stdout, "%s✓%s Queued transactional reload request #%s\n", gb_ansi_tip(color),
                gb_ansi_reset(color), req_id[0] ? req_id : "1");
        return (fflush(stdout) == EOF || ferror(stdout)) ? -EIO : 0;
    }
    if (ok) {
        fprintf(stdout, "%s✓%s Reloaded ", gb_ansi_tip(color), gb_ansi_reset(color));
        if (cfg_path[0]) {
            fputc('\'', stdout);
            gb_term_cstr_sanitized(stdout, cfg_path, tty);
            fputs("' ", stdout);
        }
        fprintf(stdout, "(generation %s: %s retained, %s started, %s retired)\n",
                gen[0] ? gen : "0", ret[0] ? ret : "0", start_cnt[0] ? start_cnt : "0",
                retired[0] ? retired : "0");
        return (fflush(stdout) == EOF || ferror(stdout)) ? -EIO : 0;
    }

    if (cfg_path[0]) {
        gb_diag_error("reload rejected for '%s': %s", cfg_path,
                      msg[0] ? msg : "candidate configuration failed validation");
    } else {
        gb_diag_error("reload rejected: %s",
                      msg[0] ? msg : "candidate configuration failed validation");
    }
    gb_diag_note("active bar generation preserved without interruption");
    return -EINVAL;
}

static int inspect_live(const struct gb_inspect_options *options)
{
    uint16_t op = options->wallpaper_next ? GB_CONTROL_OP_WALLPAPER_NEXT
                  : options->reload_bar   ? (options->reload_async ? GB_CONTROL_OP_RELOAD_ASYNC
                                                                   : GB_CONTROL_OP_RELOAD_WAIT)
                                          : GB_CONTROL_OP_INSPECT;
    uint32_t topics = (options->reload_bar || options->wallpaper_next)
                          ? 0u
                          : (options->topics ? options->topics : GB_INSPECT_ALL);
    uint64_t timeout = options->timeout_ns ? options->timeout_ns
                                           : (options->reload_bar ? UINT64_C(15'000'000'000)
                                                                  : UINT64_C(5'000'000'000));
    uint64_t end = 0;
    int r = deadline(timeout, &end);
    if (r < 0)
        return r;

    char *owned_sock = nullptr;
    const char *sock_path = options->socket_path;
    if (!sock_path || !*sock_path) {
        r = gb_inspect_default_socket_path(&owned_sock);
        if (r < 0)
            return r;
        sock_path = owned_sock;
    }

    size_t bar_len =
        (!options->reload_bar && options->bar_filter) ? strlen(options->bar_filter) : 0;
    size_t out_len =
        (!options->reload_bar && options->output_filter) ? strlen(options->output_filter) : 0;
    if (bar_len > 1024u || out_len > 1024u) {
        free(owned_sock);
        return -EINVAL;
    }

    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    size_t slen = strlen(sock_path);
    if (!slen || slen >= sizeof(addr.sun_path)) {
        gb_diag_error("control socket path is invalid or exceeds UNIX sun_path limit");
        free(owned_sock);
        return -ENAMETOOLONG;
    }
    memcpy(addr.sun_path, sock_path, slen + 1);
    free(owned_sock);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -errno;
    if (connect(fd, (const struct sockaddr *)&addr, (socklen_t)sizeof(addr)) < 0) {
        if (errno == EINPROGRESS || errno == EAGAIN) {
            r = poll_io_until(fd, POLLOUT, end);
            if (!r) {
                int serr = 0;
                socklen_t sl = sizeof(serr);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &serr, &sl) < 0)
                    r = -errno;
                else if (serr)
                    r = -serr;
            }
        } else {
            r = -errno;
        }
        if (r < 0) {
            (void)close(fd);
            gb_diag_error("cannot connect to Gaybar control socket '%s': %s (%d)", addr.sun_path,
                          r >= -4095 ? strerror(-r) : "connection failed", r);
            gb_diag_tip("ensure Gaybar is running in this Wayland session, or pass '--socket "
                        "<PATH>'");
            return r;
        }
    }

    size_t req_len = 16u + bar_len + out_len;
    uint8_t *req = malloc(req_len);
    if (!req) {
        (void)close(fd);
        return -ENOMEM;
    }
    gb_put_u32(req + 0, GB_INSPECT_MAGIC);
    put_u16(req + 4, (uint16_t)GB_INSPECT_VERSION);
    put_u16(req + 6, op);
    gb_put_u32(req + 8, topics);
    put_u16(req + 12, (uint16_t)bar_len);
    put_u16(req + 14, (uint16_t)out_len);
    if (bar_len)
        memcpy(req + 16u, options->bar_filter, bar_len);
    if (out_len)
        memcpy(req + 16u + bar_len, options->output_filter, out_len);

    r = send_all_bounded(fd, req, req_len, end);
    free_sized(req, req_len);
    if (r < 0) {
        (void)close(fd);
        return r;
    }

    uint8_t hdr[16];
    r = recv_all_bounded(fd, hdr, sizeof(hdr), end);
    if (r < 0) {
        (void)close(fd);
        if (r == -ETIMEDOUT) {
            gb_diag_error("timed out waiting for Gaybar control socket '%s'", addr.sun_path);
            gb_diag_tip("increase the deadline with '--timeout 30s'");
        }
        return r;
    }
    uint32_t magic = gb_get_u32(hdr + 0);
    uint16_t ver = get_u16(hdr + 4);
    int16_t status = (int16_t)get_u16(hdr + 6);
    uint32_t payload_len = gb_get_u32(hdr + 12);
    if (magic != GB_INSPECT_MAGIC || ver != GB_INSPECT_VERSION ||
        payload_len > GB_INSPECT_MAX_PAYLOAD) {
        (void)close(fd);
        return -EPROTO;
    }
    if (status < 0) {
        (void)close(fd);
        gb_diag_error("%s refused by running Gaybar instance: %s (%d)",
                      options->wallpaper_next ? "wallpaper switch"
                      : options->reload_bar   ? "reload"
                                              : "inspection",
                      status >= -4095 ? strerror(-status) : "control error", (int)status);
        return (int)status;
    }
    char *body = payload_len ? malloc((size_t)payload_len + 1) : nullptr;
    if (payload_len && !body) {
        (void)close(fd);
        return -ENOMEM;
    }
    if (payload_len) {
        r = recv_all_bounded(fd, (uint8_t *)body, payload_len, end);
        if (r < 0) {
            free(body);
            (void)close(fd);
            return r;
        }
        body[payload_len] = 0;
    }
    (void)close(fd);

    if (options->wallpaper_next) {
        free(body);
        return 0;
    }
    if (options->reload_bar) {
        int rr = format_reload_outcome(body, payload_len, options->json);
        free(body);
        return rr;
    }

    if (options->json) {
        if (payload_len)
            fwrite(body, 1, payload_len, stdout);
    } else if (payload_len) {
        print_human_json(body, payload_len, topics);
    }
    free(body);
    return (fflush(stdout) == EOF || ferror(stdout)) ? -EIO : 0;
}

int gb_inspect(const struct gb_inspect_options *options)
{
    if (!options)
        return -EINVAL;
    if (options->live_bar)
        return inspect_live(options);
    return inspect_provider(options);
}
