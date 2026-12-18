#include "service_internal.h"
#include "worker/wire.h"
#include <errno.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

static thread_local unsigned char resolver_owner;

const void *gb_resolver__owner_cookie(void)
{
    return &resolver_owner;
}
static int owned(const struct gb_resolver *s)
{
    return !s ? -EINVAL : s->owner != &resolver_owner ? -EXDEV : s->notifying ? -EBUSY : 0;
}
static void notify_parent(void *context)
{
    struct gb_resolver *s = context;
    if (s->notify) {
        s->notifying = true;
        s->notify(s->notify_context);
        s->notifying = false;
    }
}
int gb_resolver_observe(struct gb_resolver *s, void (*notify)(void *), void *context)
{
    int r = owned(s);
    if (r)
        return r;
    s->notify = notify;
    s->notify_context = context;
    return gb_worker_observe(s->worker, notify_parent, s);
}
int gb_resolver_storage(uint32_t output, size_t *bytes)
{
    size_t worker;
    int r = gb_worker_resolver_storage(output, &worker);
    if (r || !bytes)
        return r ? r : -EINVAL;
    return ckd_add(bytes, worker, sizeof(struct gb_resolver)) ? -EOVERFLOW : 0;
}
int gb_resolver_allocation(const struct gb_resolver *s, size_t *bytes)
{
    int r = owned(s);
    if (r || !bytes)
        return r ? r : -EINVAL;
    size_t worker;
    r = gb_worker_allocation(s->worker, &worker);
    if (r)
        return r;
    if (ckd_add(bytes, worker, sizeof(*s)) || ckd_add(bytes, *bytes, s->result.storage.capacity))
        return -EOVERFLOW;
    return 0;
}
static int fail(struct gb_resolver *s, int error)
{
    if (!s->fatal)
        s->fatal = error;
    s->closing = s->stopped = true;
    return gb_worker_abort(s->worker, error);
}
int gb_resolver_start(struct gb_resolver **out, struct gb_reactor *reactor, uint64_t epoch,
                      const char *executable, const struct gb_preparer_limits *limits,
                      uint64_t deadline)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (!limits || !limits->artifact_bytes || limits->artifact_bytes > SIZE_MAX ||
        limits->max_input_bytes < 5 ||
        limits->max_output_bytes < GB_LOOKUP_HEADER + GB_IP_ADDRESS_BYTES)
        return -EINVAL;
    struct gb_resolver *s = calloc(1, sizeof(*s));
    if (!s)
        return -ENOMEM;
    s->owner = &resolver_owner;
    s->input_limit = limits->max_input_bytes;
    int r = gb_worker_start_resolver(&s->worker, reactor, epoch, executable, limits, deadline);
    if (r) {
        if (!s->worker) {
            free(s);
            return r;
        }
        s->fatal = r;
        s->closing = s->stopped = true;
    }
    *out = s;
    return r;
}
int gb_resolver_submit(struct gb_resolver *s, struct gb_bytes host, uint16_t port,
                       uint64_t deadline, uint64_t *sequence)
{
    int r = owned(s);
    if (r || !sequence || !port || !host.length || !host.data)
        return r ? r : -EINVAL;
    if (s->closing)
        return -ESHUTDOWN;
    if (!s->ready || s->busy || s->pending)
        return -EBUSY;
    if (host.length > s->input_limit - 4)
        return -EMSGSIZE;
    /* NUL and IDNA checks run in the helper. No host-sized validation pass on
     * the reactor before the immutable borrowed request is submitted. */
    gb_put_u32(s->prefix, port);
    uint64_t next;
    r = gb_worker_invoke_borrowed(s->worker, s->prefix, sizeof(s->prefix), host.data, host.length,
                                  deadline, &next);
    if (!r) {
        s->sequence = *sequence = next;
        s->busy = true;
    }
    return r;
}
static int complete(struct gb_resolver *s, const struct gb_worker_notice *n)
{
    if (!s->busy || n->sequence != s->sequence || n->status || n->has_resource || n->records != 1 ||
        n->length < GB_LOOKUP_HEADER || gb_get_u32(n->bytes) != n->length - 4)
        return -EPROTO;
    int status = (int32_t)gb_get_u32(n->bytes + 4), gai = (int32_t)gb_get_u32(n->bytes + 8);
    uint32_t count = gb_get_u32(n->bytes + 12);
    if (status > 0 || status < -4095 ||
        (uint64_t)count * GB_IP_ADDRESS_BYTES != n->length - GB_LOOKUP_HEADER ||
        (status ? count != 0 : !count || gai))
        return -EPROTO;
    struct gb_worker_output storage = {};
    if (count) {
        int r = gb_worker_take_output(s->worker, n->sequence, &storage);
        if (r)
            return r;
    }
    s->result = (struct gb_resolver_result){
        .sequence = s->sequence,
        .status = status,
        .gai_error = gai,
        .count = count,
        .storage = storage,
        .addresses = {count ? storage.bytes + GB_LOOKUP_HEADER : nullptr,
                      count * GB_IP_ADDRESS_BYTES}};
    s->busy = false;
    s->pending = true;
    return 0;
}
int gb_resolver_progress(struct gb_resolver *s)
{
    int r = owned(s);
    if (r || s->closed)
        return r;
    r = gb_worker_progress(s->worker);
    if (r)
        return r;
    struct gb_worker_notice n;
    while ((r = gb_worker_next(s->worker, &n)) > 0) {
        if (n.kind == GB_WORKER_NOTICE_CLOSED) {
            s->closed = s->closing = s->stopped = true;
            if (n.status && !s->fatal)
                s->fatal = n.status;
            if (s->busy) {
                s->result = (struct gb_resolver_result){.sequence = s->sequence,
                                                        .status = s->fatal ? s->fatal : -ESHUTDOWN};
                s->pending = true;
                s->busy = false;
            }
        } else if (n.kind == GB_WORKER_NOTICE_FAILED)
            r = fail(s, n.status ? n.status : -EPROTO);
        else if (n.kind == GB_WORKER_NOTICE_READY) {
            if (n.status || n.length || n.has_resource || s->ready)
                r = fail(s, n.status ? n.status : -EPROTO);
            else
                s->ready = true;
        } else {
            r = complete(s, &n);
            if (r)
                r = fail(s, r);
        }
        if (r < 0)
            return r;
    }
    if (r < 0)
        return r;
    if (s->closing && !s->stopped) {
        r = gb_worker_shutdown(s->worker, s->stop_deadline);
        if (r)
            return fail(s, r);
        s->stopped = true;
    }
    return 0;
}
int gb_resolver_next(struct gb_resolver *s, struct gb_resolver_result *result)
{
    int r = owned(s);
    if (r || !result)
        return r ? r : -EINVAL;
    if (!s->pending)
        return 0;
    *result = s->result;
    s->result = (struct gb_resolver_result){};
    s->pending = false;
    return 1;
}
void gb_resolver_result_destroy(struct gb_resolver_result *result)
{
    if (result) {
        gb_worker_output_destroy(&result->storage);
        *result = (struct gb_resolver_result){};
    }
}
int gb_resolver_status(const struct gb_resolver *s, struct gb_resolver_status *status)
{
    int r = owned(s);
    if (r || !status)
        return r ? r : -EINVAL;
    *status =
        (struct gb_resolver_status){s->fatal, s->ready, s->busy, s->pending, s->closing, s->closed};
    return 0;
}
int gb_resolver_stop(struct gb_resolver *s, uint64_t deadline)
{
    int r = owned(s);
    if (r || s->closing)
        return r;
    if (!deadline || deadline == UINT64_MAX)
        return -EINVAL;
    if (s->busy || !s->ready)
        return fail(s, -ECANCELED);
    s->stop_deadline = deadline;
    s->closing = true;
    return gb_resolver_progress(s);
}
int gb_resolver_destroy(struct gb_resolver **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_resolver *s = *handle;
    if (!s)
        return 0;
    int r = owned(s);
    if (r)
        return r;
    if (!s->closed || s->busy || s->pending)
        return -EBUSY;
    r = gb_worker_destroy(&s->worker);
    if (r)
        return r;
    free(s);
    *handle = nullptr;
    return 0;
}
