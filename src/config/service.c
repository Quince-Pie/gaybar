#include "service.h"
#include "service_wire.h"
#include "worker/wire.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static thread_local unsigned char owner_cookie;
struct gb_configuration_service {
    const void *owner;
    struct gb_worker *worker;
    struct gb_configuration_result result;
    uint64_t epoch, ceiling, sequence;
    size_t budget;
    uint32_t input_length, max_input_bytes;
    uint8_t prefix[GB_CONFIGURATION_PREFIX];
    int fatal;
    bool ready, busy, pending, closing, closed, descriptor_input;
};
static int owned(const struct gb_configuration_service *s)
{
    return !s ? -EINVAL : s->owner == &owner_cookie ? 0 : -EXDEV;
}
static int fail(struct gb_configuration_service *s, int error)
{
    if (!s->fatal)
        s->fatal = error;
    s->closing = true;
    return gb_worker_abort(s->worker, error);
}
int gb_configuration_start(struct gb_configuration_service **out, struct gb_reactor *reactor,
                           uint64_t epoch, const char *executable,
                           const struct gb_preparer_limits *limits, uint64_t deadline)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (!limits || !limits->artifact_bytes || limits->artifact_bytes > SIZE_MAX ||
        limits->max_input_bytes < GB_CONFIGURATION_PREFIX ||
        limits->max_output_bytes < GB_CONFIGURATION_REPLY)
        return -EINVAL;
    struct gb_configuration_service *s = calloc(1, sizeof(*s));
    if (!s)
        return -ENOMEM;
    s->owner = &owner_cookie;
    s->epoch = epoch;
    s->ceiling = limits->artifact_bytes;
    s->max_input_bytes = limits->max_input_bytes;
    int r = gb_worker_start_configuration(&s->worker, reactor, epoch, executable, limits, deadline);
    if (r < 0) {
        if (!s->worker) {
            free(s);
            return r;
        }
        s->fatal = r;
        s->closing = true;
    }
    *out = s;
    return r;
}
static int submit(struct gb_configuration_service *s, struct gb_bytes source, int fd, size_t budget,
                  uint64_t deadline, uint64_t *sequence)
{
    int r = owned(s);
    if (r < 0 || !sequence || (source.length && !source.data))
        return r < 0 ? r : -EINVAL;
    if (s->closing || s->closed)
        return -ESHUTDOWN;
    if (!s->ready || s->busy || s->pending)
        return -EBUSY;
    if (!budget || budget > s->ceiling)
        return !budget ? -EINVAL : -EPERM;
    gb_put_u64(s->prefix, budget);
    uint64_t next;
    r = fd >= 0 ? gb_worker_invoke_resource(s->worker, s->prefix, sizeof(s->prefix), fd, deadline,
                                            &next)
                : gb_worker_invoke_borrowed(s->worker, s->prefix, sizeof(s->prefix), source.data,
                                            source.length, deadline, &next);
    if (r < 0)
        return r;
    s->sequence = next;
    s->budget = budget;
    s->descriptor_input = fd >= 0;
    s->input_length = fd >= 0 ? s->max_input_bytes - GB_CONFIGURATION_PREFIX : source.length;
    s->busy = true;
    *sequence = next;
    return 0;
}
int gb_configuration_submit(struct gb_configuration_service *s, struct gb_bytes source,
                            size_t budget, uint64_t deadline, uint64_t *sequence)
{
    return submit(s, source, -1, budget, deadline, sequence);
}
int gb_configuration_submit_fd(struct gb_configuration_service *s, int fd, size_t budget,
                               uint64_t deadline, uint64_t *sequence)
{
    if (fd < 0)
        return -EINVAL;
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0)
        return -errno;
    if ((flags & O_ACCMODE) != O_RDONLY || (flags & O_PATH))
        return -EACCES;
    return submit(s, (struct gb_bytes){}, fd, budget, deadline, sequence);
}
static int complete(struct gb_configuration_service *s, const struct gb_worker_notice *n)
{
    if (!s->busy || n->sequence != s->sequence || n->status ||
        n->length != GB_CONFIGURATION_REPLY || n->records != 1 ||
        gb_get_u32(n->bytes) != GB_CONFIGURATION_REPLY - 4)
        return -EPROTO;
    struct gb_schema_error error = {.error = (int32_t)gb_get_u32(n->bytes + 4),
                                    .start = gb_get_u32(n->bytes + 8),
                                    .end = gb_get_u32(n->bytes + 12)};
    memcpy(error.message, n->bytes + 16, sizeof(error.message));
    uint32_t actual = gb_get_u32(n->bytes + 208);
    if (actual > s->input_length || (!s->descriptor_input && actual != s->input_length) ||
        error.error > 0 || error.start > error.end || error.end > actual ||
        !memchr(error.message, 0, sizeof(error.message)) ||
        (error.error ? n->has_resource
                     : !n->has_resource || error.start || error.end || error.message[0]))
        return -EPROTO;
    struct gb_declarations *d = nullptr;
    if (!error.error) {
        int fd;
        int r = gb_worker_take_resource(s->worker, s->sequence, &fd);
        if (r < 0)
            return r;
        r = gb_declarations_map_trusted(&d, fd, s->budget);
        (void)close(fd);
        if (r < 0 && r != -ENOMEM)
            return r;
        if (d && gb_declarations_source(d).length != actual) {
            gb_declarations_destroy(&d);
            return -EPROTO;
        }
        error.error = r;
    }
    s->result = (struct gb_configuration_result){s->sequence, error, d};
    s->busy = false;
    s->pending = true;
    return 0;
}
int gb_configuration_progress(struct gb_configuration_service *s)
{
    int r = owned(s);
    if (r < 0)
        return r;
    r = gb_worker_progress(s->worker);
    if (r < 0)
        return r;
    struct gb_worker_notice n;
    while ((r = gb_worker_next(s->worker, &n)) > 0) {
        if (n.kind == GB_WORKER_NOTICE_CLOSED) {
            s->closed = s->closing = true;
            if (n.status && !s->fatal)
                s->fatal = n.status;
            if (s->busy) {
                s->result = (struct gb_configuration_result){
                    .sequence = s->sequence, .error.error = s->fatal ? s->fatal : -ESHUTDOWN};
                s->busy = false;
                s->pending = true;
            }
        } else if (n.kind == GB_WORKER_NOTICE_FAILED)
            r = fail(s, n.status ? n.status : -EPROTO);
        else if (n.kind == GB_WORKER_NOTICE_READY) {
            if (n.status || n.length || n.has_resource)
                r = fail(s, n.status ? n.status : -EPROTO);
            else
                s->ready = true;
        } else {
            r = complete(s, &n);
            if (r < 0)
                r = fail(s, r);
        }
        if (r < 0)
            return r;
    }
    return r;
}
int gb_configuration_next(struct gb_configuration_service *s,
                          struct gb_configuration_result *result)
{
    int r = owned(s);
    if (r < 0 || !result)
        return r < 0 ? r : -EINVAL;
    if (!s->pending)
        return 0;
    *result = s->result;
    s->result = (struct gb_configuration_result){};
    s->pending = false;
    return 1;
}
int gb_configuration_status(const struct gb_configuration_service *s,
                            struct gb_configuration_status *status)
{
    int r = owned(s);
    if (r < 0 || !status)
        return r < 0 ? r : -EINVAL;
    *status = (struct gb_configuration_status){s->epoch,   s->ceiling, s->max_input_bytes,
                                               s->fatal,   s->ready,   s->busy,
                                               s->pending, s->closing, s->closed};
    return 0;
}
int gb_configuration_stop(struct gb_configuration_service *s, uint64_t deadline)
{
    int r = owned(s);
    if (r < 0 || s->closing || s->closed)
        return r;
    if (s->busy || !s->ready)
        return fail(s, -ECANCELED);
    r = gb_worker_shutdown(s->worker, deadline);
    if (!r)
        s->closing = true;
    return r;
}
int gb_configuration_abort(struct gb_configuration_service *s, int reason)
{
    int r = owned(s);
    if (r < 0 || reason >= 0)
        return r < 0 ? r : -EINVAL;
    return s->closed ? 0 : fail(s, reason);
}
int gb_configuration_destroy(struct gb_configuration_service **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_configuration_service *s = *handle;
    if (!s)
        return 0;
    int r = owned(s);
    if (r < 0)
        return r;
    if (!s->closed || s->busy || s->pending)
        return -EBUSY;
    r = gb_worker_destroy(&s->worker);
    if (r < 0)
        return r;
    free(s);
    *handle = nullptr;
    return 0;
}
