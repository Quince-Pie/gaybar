#include "load.h"
#include "reactor/dispatch.h"
#include "reactor/syscalls.h"
#include "service_wire.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int gb_config_origin_open(struct gb_config_origin *out, const char *path)
{
    if (!out || !path || !*path)
        return -EINVAL;
    char *storage = strdup(path);
    if (!storage)
        return -ENOMEM;
    char *slash = strrchr(storage, '/');
    const char *parent = ".", *name = storage;
    if (slash) {
        parent = slash == storage ? "/" : storage;
        *slash = 0;
        name = slash[1] ? slash + 1 : ".";
    }
    int fd = open(parent, O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        int r = -errno;
        free(storage);
        return r;
    }
    *out = (struct gb_config_origin){fd, storage, name};
    return 0;
}
void gb_config_origin_close(struct gb_config_origin *origin)
{
    if (origin && origin->storage) {
        (void)close(origin->directory);
        free(origin->storage);
        *origin = (struct gb_config_origin){.directory = -1};
    }
}
struct gb_config_load {
    struct gb_event_sink sink;
    struct gb_reactor *r;
    struct gb_configuration_service *service;
    struct gb_config_load_spec spec;
    struct gb_configuration_result result;
    struct open_how how;
    gb_source directory;
    gb_ticket opening, cancel;
    uint64_t epoch, deadline;
    int fd;
    bool finished, taken, submitted, cancel_sent;
};
static void finish(struct gb_config_load *l, int error)
{
    if (!l->finished) {
        l->finished = true;
        l->result.error.error = error;
    }
}
static int file_event(void *ctx, const struct gb_io_event *e)
{
    struct gb_config_load *l = ctx;
    if (e->owner != l->epoch || (e->flags & IORING_CQE_F_MORE))
        return -ESTALE;
    if (e->ticket == l->opening) {
        int r = 0;
        if (!l->finished && e->result >= 0)
            r = gb_reactor_take_descriptor(l->r, l->epoch, e->ticket, &l->fd);
        else if (e->result < 0)
            finish(l, e->result);
        if (r)
            return r;
        l->opening = 0;
    } else if (e->ticket == l->cancel) {
        if (e->result && e->result != -ENOENT && e->result != -EALREADY)
            return e->result;
        l->cancel = 0;
    } else
        return -ESTALE;
    return gb_reactor_retire(l->r, l->epoch, e->ticket);
}
int gb_config_load_start(struct gb_config_load **out, struct gb_reactor *r, uint64_t epoch,
                         const struct gb_config_load_spec *spec, uint64_t deadline)
{
    if (!out || !r || !epoch || !spec || !spec->origin || spec->origin->directory < 0 ||
        !spec->origin->name || !spec->executable || !spec->budget || !spec->source_limit ||
        spec->source_limit > UINT32_MAX - GB_CONFIGURATION_PREFIX || !deadline)
        return -EINVAL;
    *out = nullptr;
    struct gb_config_load *l = calloc(1, sizeof(*l));
    if (!l)
        return -ENOMEM;
    *l = (struct gb_config_load){.sink.accept = file_event,
                                 .r = r,
                                 .spec = *spec,
                                 .epoch = epoch,
                                 .deadline = deadline,
                                 .fd = -1,
                                 .how.flags = O_RDONLY | O_CLOEXEC | O_NOCTTY};
    int err = gb_reactor_source_duplicate(r, epoch, spec->origin->directory, &l->directory);
    if (!err)
        err = gb_reactor_openat2(r, epoch, l->directory, spec->origin->name, &l->how, true, l,
                                 &l->opening);
    if (err) {
        if (l->directory && gb_reactor_source_release(r, epoch, l->directory))
            abort();
        free(l);
        return err;
    }
    *out = l;
    return 0;
}
int gb_config_load_progress(struct gb_config_load *l)
{
    if (!l)
        return 0;
    int work = 0, r;
    if (!l->finished) {
        uint64_t now;
        if ((r = gb_sys_monotonic(&now)))
            return r;
        if (now >= l->deadline) {
            finish(l, -ETIMEDOUT);
            ++work;
        }
    }
    if (l->finished && l->opening && !l->cancel_sent) {
        r = gb_reactor_cancel(l->r, l->epoch, l->opening, l, &l->cancel);
        if (r)
            return r;
        l->cancel_sent = true;
        ++work;
    }
    if (!l->finished && l->fd >= 0 && !l->service) {
        struct gb_preparer_limits limits = {.artifact_bytes = l->spec.budget,
                                            .max_input_bytes =
                                                l->spec.source_limit + GB_CONFIGURATION_PREFIX,
                                            .max_output_bytes = GB_CONFIGURATION_REPLY};
        r = gb_configuration_start(&l->service, l->r, l->epoch, l->spec.executable, &limits,
                                   l->deadline);
        if (r)
            finish(l, r);
        ++work;
    }
    if (l->service) {
        struct gb_configuration_status status;
        if ((r = gb_configuration_progress(l->service)) ||
            (r = gb_configuration_status(l->service, &status)))
            return r;
        struct gb_configuration_result parsed;
        r = gb_configuration_next(l->service, &parsed);
        if (r < 0)
            return r;
        if (r) {
            if (l->finished)
                gb_declarations_destroy(&parsed.declarations);
            else {
                l->result = parsed;
                finish(l, parsed.error.error);
            }
            ++work;
        }
        if (status.closed) {
            finish(l, status.fatal ? status.fatal : -EPIPE);
            if ((r = gb_configuration_destroy(&l->service)))
                return r;
            ++work;
        } else if (l->finished && !status.closing) {
            r = l->result.sequence ? gb_configuration_stop(l->service, l->deadline)
                                   : gb_configuration_abort(l->service, l->result.error.error);
            if (r < 0 && r != -ETIMEDOUT)
                return r;
            if (r == -ETIMEDOUT && (r = gb_configuration_abort(l->service, r)))
                return r;
            ++work;
        } else if (!l->finished && status.ready && !l->submitted) {
            uint64_t sequence;
            r = gb_configuration_submit_fd(l->service, l->fd, l->spec.budget, l->deadline,
                                           &sequence);
            if (r)
                finish(l, r);
            else
                l->submitted = true;
            ++work;
        }
    }
    if (l->fd >= 0 && (l->finished || l->submitted)) {
        (void)close(l->fd);
        l->fd = -1;
    }
    return work;
}
int gb_config_load_take(struct gb_config_load *l, struct gb_configuration_result *out)
{
    if (!l || !out)
        return -EINVAL;
    if (!l->finished || l->taken)
        return 0;
    *out = l->result;
    l->result.declarations = nullptr;
    l->taken = true;
    return 1;
}
void gb_config_load_cancel(struct gb_config_load *l)
{
    if (l)
        finish(l, -ECANCELED);
}
uint64_t gb_config_load_deadline(const struct gb_config_load *l)
{
    return l && !l->finished ? l->deadline : UINT64_MAX;
}
bool gb_config_load_closed(const struct gb_config_load *l)
{
    return !l || (l->finished && !l->service && !l->opening && !l->cancel);
}
int gb_config_load_destroy(struct gb_config_load **p)
{
    if (!p)
        return -EINVAL;
    struct gb_config_load *l = *p;
    if (!l)
        return 0;
    if (!gb_config_load_closed(l))
        return -EBUSY;
    int r = gb_reactor_source_release(l->r, l->epoch, l->directory);
    if (r)
        return r;
    if (l->fd >= 0)
        (void)close(l->fd);
    gb_declarations_destroy(&l->result.declarations);
    free(l);
    *p = nullptr;
    return 0;
}
