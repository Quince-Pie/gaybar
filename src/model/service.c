#include "service.h"
#include "image.h"
#include "reactor/syscalls.h"
#include "worker/wire.h"

#include <errno.h>
#include <fcntl.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static thread_local unsigned char owner_cookie;

struct gb_model_service_group {
    const void *owner;
    struct gb_worker *host;
    uint64_t epoch, ceiling, stop_deadline;
    uint32_t max_input_bytes, member_count;
    struct gb_model_service *members_head, *queue_head, *queue_tail, *active;
    int error;
    bool ready, stopping, host_stopping, closed, active_orphaned, in_progress;
};

struct gb_model_service {
    const void *owner;
    struct gb_worker *worker;
    struct gb_model_service_group *group;
    struct gb_model_service *member_prev, *member_next;
    struct gb_model_service *queue_prev, *queue_next;
    void (*observe)(void *);
    void *observe_context;
    struct gb_model_service_result result;
    uint64_t epoch, ceiling, sequence, next_seq, host_sequence, req_deadline;
    size_t budget;
    struct gb_bytes req_body;
    uint8_t *name_buf;
    uint32_t name_cap, req_offset, req_size;
    uint32_t input_length, max_input_bytes;
    uint8_t prefix[12];
    int fatal, req_fd;
    bool ready, busy, pending, closing, closed, queued, req_image, req_file;
};

static int owned(const struct gb_model_service *s)
{
    return !s ? -EINVAL : s->owner == &owner_cookie ? 0 : -EXDEV;
}

static int group_owned(const struct gb_model_service_group *g)
{
    return !g ? -EINVAL : g->owner == &owner_cookie ? 0 : -EXDEV;
}

static void close_req_fd(struct gb_model_service *s)
{
    if (s->req_fd >= 0) {
        (void)close(s->req_fd);
        s->req_fd = -1;
    }
}

static void notify_member(struct gb_model_service *s)
{
    if (s->observe)
        s->observe(s->observe_context);
}

static void group_enqueue(struct gb_model_service_group *g, struct gb_model_service *s)
{
    if (s->queued)
        return;
    s->queued = true;
    s->queue_prev = g->queue_tail;
    s->queue_next = nullptr;
    if (g->queue_tail)
        g->queue_tail->queue_next = s;
    else
        g->queue_head = s;
    g->queue_tail = s;
}

static void group_dequeue(struct gb_model_service_group *g, struct gb_model_service *s)
{
    if (!s->queued)
        return;
    if (s->queue_prev)
        s->queue_prev->queue_next = s->queue_next;
    else
        g->queue_head = s->queue_next;
    if (s->queue_next)
        s->queue_next->queue_prev = s->queue_prev;
    else
        g->queue_tail = s->queue_prev;
    s->queue_prev = s->queue_next = nullptr;
    s->queued = false;
}

static void group_enqueue_front(struct gb_model_service_group *g, struct gb_model_service *s)
{
    if (s->queued)
        return;
    s->queued = true;
    s->queue_prev = nullptr;
    s->queue_next = g->queue_head;
    if (g->queue_head)
        g->queue_head->queue_prev = s;
    else
        g->queue_tail = s;
    g->queue_head = s;
}

static void fail_grouped_member(struct gb_model_service *s, int error)
{
    struct gb_model_service_group *g = s->group;
    if (!s->fatal)
        s->fatal = error;
    s->closing = s->closed = true;
    if (s->queued)
        group_dequeue(g, s);
    close_req_fd(s);
    s->req_body = (struct gb_bytes){};
    if (g->active == s) {
        g->active = nullptr;
        g->active_orphaned = true;
    }
    if (s->busy) {
        s->result = (struct gb_model_service_result){.sequence = s->sequence,
                                                     .status = s->fatal ? s->fatal : -ESHUTDOWN};
        s->busy = false;
        s->pending = true;
    }
    notify_member(s);
}

static int group_progress_internal(struct gb_model_service_group *g);

static int fail(struct gb_model_service *s, int error)
{
    if (s->group) {
        fail_grouped_member(s, error);
        return group_progress_internal(s->group);
    }
    if (!s->fatal)
        s->fatal = error;
    s->closing = true;
    return gb_worker_abort(s->worker, error);
}

int gb_model_service_observe(struct gb_model_service *s, void (*notify)(void *), void *context)
{
    int r = owned(s);
    if (r < 0)
        return r;
    s->observe = notify;
    s->observe_context = notify ? context : nullptr;
    if (notify)
        notify(context);
    return 0;
}

int gb_model_service_start(struct gb_model_service **out, struct gb_reactor *reactor,
                           uint64_t epoch, const char *executable,
                           const struct gb_preparer_limits *limits, uint64_t deadline_ns)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (!limits || !limits->artifact_bytes || limits->artifact_bytes > SIZE_MAX ||
        limits->max_input_bytes < 12 || limits->max_output_bytes < 12)
        return -EINVAL;
    struct gb_model_service *s = calloc(1, sizeof(*s));
    if (!s)
        return -ENOMEM;
    s->owner = &owner_cookie;
    s->epoch = epoch;
    s->ceiling = limits->artifact_bytes;
    s->max_input_bytes = limits->max_input_bytes;
    s->req_fd = -1;
    int result =
        gb_worker_start_preparer(&s->worker, reactor, epoch, executable, limits, deadline_ns);
    if (result < 0) {
        if (!s->worker) {
            free(s);
            return result;
        }
        s->fatal = result;
        s->closing = true;
    }
    *out = s;
    return result;
}

static void group_submit_next(struct gb_model_service_group *g)
{
    while (g->ready && !g->stopping && !g->closed && !g->error && !g->active &&
           !g->active_orphaned && g->queue_head && g->host) {
        struct gb_model_service *m = g->queue_head;
        group_dequeue(g, m);
        uint64_t now = 0;
        int cr = gb_sys_monotonic(&now);
        if (cr < 0 || now >= m->req_deadline) {
            fail_grouped_member(m, cr < 0 ? cr : -ETIMEDOUT);
            continue;
        }
        uint32_t frame_len = m->req_file ? 20u + (uint32_t)m->req_body.length
                                         : (m->req_image ? 12u : 8u) + (uint32_t)m->req_body.length;
        uint8_t *dst = nullptr;
        uint64_t host_seq = 0;
        int r = gb_worker_prepare_invoke(g->host, frame_len, m->req_deadline, &dst, &host_seq);
        if (r == -EBUSY) {
            group_enqueue_front(g, m);
            return;
        }
        if (r < 0) {
            fail_grouped_member(m, r);
            continue;
        }
        gb_put_u64(dst, m->budget);
        if (m->req_file) {
            uint32_t nlen = (uint32_t)m->req_body.length;
            gb_put_u32(dst + 8, nlen);
            memcpy(dst + 12, m->req_body.data, nlen);
            gb_put_u32(dst + 12 + nlen, m->req_offset);
            gb_put_u32(dst + 16 + nlen, m->req_size);
            r = gb_worker_commit_resource(g->host, m->req_fd);
            close_req_fd(m);
        } else {
            if (m->req_image) {
                gb_put_u32(dst + 8, 0);
                if (m->req_body.length)
                    memcpy(dst + 12, m->req_body.data, m->req_body.length);
            } else if (m->req_body.length) {
                memcpy(dst + 8, m->req_body.data, m->req_body.length);
            }
            r = gb_worker_commit_invoke(g->host);
        }
        m->req_body = (struct gb_bytes){};
        if (r < 0) {
            fail_grouped_member(m, r);
            continue;
        }
        m->host_sequence = host_seq;
        g->active = m;
        g->active_orphaned = false;
        return;
    }
}

static int submit(struct gb_model_service *s, struct gb_bytes body, size_t budget,
                  uint64_t deadline, uint64_t *sequence, bool image)
{
    int result = owned(s);
    if (result < 0 || !sequence || (body.length && !body.data))
        return result < 0 ? result : -EINVAL;
    if (s->closing || s->closed)
        return -ESHUTDOWN;
    if (!s->ready || s->busy || s->pending)
        return -EBUSY;
    if (!budget || budget > s->ceiling)
        return !budget ? -EINVAL : -EPERM;
    if (image && body.length > UINT32_MAX - 4)
        return -EMSGSIZE;
    if (s->group) {
        struct gb_model_service_group *g = s->group;
        if (g->stopping || g->closed || g->error)
            return g->error ? g->error : -ESHUTDOWN;
        uint32_t prefix_len = image ? 12u : 8u;
        uint64_t total_len = (uint64_t)prefix_len + body.length;
        if (total_len > s->max_input_bytes)
            return -EMSGSIZE;
        uint64_t now = 0;
        if ((result = gb_sys_monotonic(&now)) < 0)
            return result;
        if (!deadline || deadline == UINT64_MAX)
            return -EINVAL;
        if (now >= deadline)
            return -ETIMEDOUT;
        if (s->next_seq == UINT64_MAX)
            return -EOVERFLOW;
        uint64_t next = ++s->next_seq;
        s->sequence = *sequence = next;
        s->budget = budget;
        s->input_length = (uint32_t)body.length + (image ? 4u : 0u);
        s->busy = true;
        s->req_body = body;
        s->req_deadline = deadline;
        s->req_image = image;
        s->req_file = false;
        group_enqueue(g, s);
        group_submit_next(g);
        return 0;
    }
    gb_put_u64(s->prefix, budget);
    gb_put_u32(s->prefix + 8, 0);
    uint64_t next;
    result = gb_worker_invoke_borrowed(s->worker, s->prefix, image ? 12 : 8, body.data,
                                       (uint32_t)body.length, deadline, &next);
    if (result < 0)
        return result;
    s->sequence = next;
    s->budget = budget;
    s->input_length = (uint32_t)body.length + (image ? 4u : 0u);
    s->busy = true;
    *sequence = next;
    return 0;
}

int gb_model_service_submit(struct gb_model_service *s, struct gb_bytes payload, size_t limit,
                            uint64_t deadline, uint64_t *sequence)
{
    return submit(s, payload, limit, deadline, sequence, false);
}

int gb_model_service_submit_image(struct gb_model_service *s, struct gb_bytes image, size_t limit,
                                  uint64_t deadline, uint64_t *sequence)
{
    return submit(s, image, limit, deadline, sequence, true);
}

int gb_model_service_submit_file(struct gb_model_service *s, struct gb_bytes name, int fd,
                                 uint32_t offset, uint32_t size, size_t budget, uint64_t deadline,
                                 uint64_t *sequence)
{
    int r = owned(s);
    if (r || !sequence || !name.length || !name.data || fd < 0 || !size || !budget)
        return r ? r : -EINVAL;
    if (s->closing || s->closed)
        return -ESHUTDOWN;
    if (!s->ready || s->busy || s->pending)
        return -EBUSY;
    if (budget > s->ceiling || size > budget)
        return -EMSGSIZE;
    if (name.length > UINT32_MAX - 20 || size > UINT32_MAX - (uint32_t)name.length - 4)
        return -EOVERFLOW;
    if (s->group) {
        struct gb_model_service_group *g = s->group;
        if (g->stopping || g->closed || g->error)
            return g->error ? g->error : -ESHUTDOWN;
        if (20ULL + name.length > s->max_input_bytes)
            return -EMSGSIZE;
        if (!deadline || deadline == UINT64_MAX)
            return -EINVAL;
        uint64_t now = 0;
        if ((r = gb_sys_monotonic(&now)) < 0)
            return r;
        if (now >= deadline)
            return -ETIMEDOUT;
        if (s->next_seq == UINT64_MAX)
            return -EOVERFLOW;
        if (name.length > s->name_cap) {
            uint8_t *grown = realloc(s->name_buf, name.length);
            if (!grown)
                return -ENOMEM;
            s->name_buf = grown;
            s->name_cap = (uint32_t)name.length;
        }
        int dup_fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (dup_fd < 0)
            return -errno;
        memcpy(s->name_buf, name.data, name.length);
        uint64_t next = ++s->next_seq;
        s->sequence = *sequence = next;
        s->budget = budget;
        s->input_length = 4u + (uint32_t)name.length + size;
        s->busy = true;
        s->req_body = (struct gb_bytes){s->name_buf, name.length};
        s->req_offset = offset;
        s->req_size = size;
        s->req_fd = dup_fd;
        s->req_deadline = deadline;
        s->req_file = true;
        s->req_image = false;
        group_enqueue(g, s);
        group_submit_next(g);
        return 0;
    }
    uint8_t *p;
    uint64_t next;
    r = gb_worker_prepare_invoke(s->worker, 20 + (uint32_t)name.length, deadline, &p, &next);
    if (r)
        return r;
    gb_put_u64(p, budget);
    gb_put_u32(p + 8, (uint32_t)name.length);
    memcpy(p + 12, name.data, name.length);
    gb_put_u32(p + 12 + name.length, offset);
    gb_put_u32(p + 16 + name.length, size);
    if ((r = gb_worker_commit_resource(s->worker, fd)))
        return r;
    s->sequence = *sequence = next;
    s->budget = budget;
    s->input_length = 4u + (uint32_t)name.length + size;
    s->busy = true;
    return 0;
}

static int complete_worker_notice(struct gb_model_service *s, struct gb_worker *worker,
                                  uint64_t expected_seq, const struct gb_worker_notice *notice)
{
    if (!s->busy || notice->sequence != expected_seq || notice->status || notice->length != 12 ||
        notice->records != 1 || gb_get_u32(notice->bytes) != 8)
        return -EPROTO;
    int status = (int32_t)gb_get_u32(notice->bytes + 4);
    uint32_t offset = gb_get_u32(notice->bytes + 8);
    if (status > 0 || offset > s->input_length ||
        (status ? notice->has_resource : !notice->has_resource || offset))
        return -EPROTO;
    struct gb_model *model = nullptr;
    if (!status) {
        int fd;
        int result = gb_worker_take_resource(worker, expected_seq, &fd);
        if (result < 0)
            return result;
        struct gb_model_error error;
        result = gb_model_map_trusted(&model, fd, s->budget, &error);
        (void)close(fd);
        /* Local address-space pressure is a completed failed adoption. Any
         * other inconsistency violates this trusted producer's contract. */
        if (result < 0 && result != -ENOMEM)
            return result;
        status = result;
    }
    s->result = (struct gb_model_service_result){s->sequence, status, offset, model};
    s->busy = false;
    s->pending = true;
    return 0;
}

static void group_fail_all(struct gb_model_service_group *g, int reason)
{
    int err = reason ? reason : -ECHILD;
    if (!g->error)
        g->error = err;
    g->active = nullptr;
    g->active_orphaned = false;
    if (g->host)
        (void)gb_worker_abort(g->host, g->error);
    while (g->queue_head)
        fail_grouped_member(g->queue_head, g->error);
    for (struct gb_model_service *m = g->members_head; m; m = m->member_next) {
        if (!m->closed)
            fail_grouped_member(m, g->error);
    }
}

static int group_progress_internal(struct gb_model_service_group *g)
{
    if (!g || g->closed || g->in_progress)
        return 0;
    g->in_progress = true;
    int r = g->host ? gb_worker_progress(g->host) : 0;
    struct gb_worker_notice notice;
    if (!r) {
        while (g->host && (r = gb_worker_next(g->host, &notice)) > 0) {
            if (notice.kind == GB_WORKER_NOTICE_READY) {
                if (notice.status || notice.length || notice.has_resource) {
                    group_fail_all(g, notice.status ? notice.status : -EPROTO);
                } else {
                    g->ready = true;
                    for (struct gb_model_service *m = g->members_head; m; m = m->member_next) {
                        if (!m->closing && !m->closed && !m->ready) {
                            m->ready = true;
                            notify_member(m);
                        }
                    }
                }
            } else if (notice.kind == GB_WORKER_NOTICE_RESULT) {
                if (g->active_orphaned) {
                    if (notice.has_resource) {
                        int fd = -1;
                        if (!gb_worker_take_resource(g->host, notice.sequence, &fd) && fd >= 0)
                            (void)close(fd);
                    }
                    g->active = nullptr;
                    g->active_orphaned = false;
                } else if (!g->active) {
                    group_fail_all(g, -EPROTO);
                } else {
                    struct gb_model_service *m = g->active;
                    g->active = nullptr;
                    int cr = complete_worker_notice(m, g->host, m->host_sequence, &notice);
                    if (cr < 0) {
                        fail_grouped_member(m, cr);
                        group_fail_all(g, cr);
                    } else {
                        notify_member(m);
                    }
                }
            } else if (notice.kind == GB_WORKER_NOTICE_FAILED) {
                int err = notice.status ? notice.status : -EPROTO;
                if (g->active && !g->active_orphaned) {
                    struct gb_model_service *m = g->active;
                    g->active = nullptr;
                    fail_grouped_member(m, err);
                }
                g->active_orphaned = false;
                /* A deadline or transport failure on one request terminates this host
                 * channel; fail remaining in-flight work cleanly so scopes can rotate. */
                group_fail_all(g, err);
            } else if (notice.kind == GB_WORKER_NOTICE_CLOSED) {
                g->closed = true;
                if (notice.status && !g->error)
                    g->error = notice.status;
                int err = g->error ? g->error : (g->stopping ? -ESHUTDOWN : -ECHILD);
                if (g->active && !g->active_orphaned) {
                    struct gb_model_service *m = g->active;
                    g->active = nullptr;
                    fail_grouped_member(m, err);
                }
                g->active_orphaned = false;
                while (g->queue_head)
                    fail_grouped_member(g->queue_head, err);
                for (struct gb_model_service *m = g->members_head; m; m = m->member_next) {
                    if (!m->closed)
                        fail_grouped_member(m, g->stopping && !g->error ? 0 : err);
                }
            }
        }
    }
    if (r >= 0 && !g->closed) {
        group_submit_next(g);
        if (g->stopping && !g->active && !g->active_orphaned && !g->queue_head && g->host &&
            !g->host_stopping) {
            if (!g->ready) {
                if (!gb_worker_abort(g->host, 0))
                    g->host_stopping = true;
            } else {
                uint64_t now = 0, end = g->stop_deadline;
                if (!end && !gb_sys_monotonic(&now))
                    end = now < UINT64_MAX - 5'000'000'000ULL ? now + 5'000'000'000ULL
                                                              : UINT64_MAX - 1;
                if (end && !gb_worker_shutdown(g->host, end))
                    g->host_stopping = true;
            }
        }
    }
    g->in_progress = false;
    return r < 0 ? r : 0;
}

static void group_host_observed(void *context)
{
    struct gb_model_service_group *g = context;
    for (struct gb_model_service *m = g->members_head; m; m = m->member_next) {
        if (!m->closed)
            notify_member(m);
    }
}

int gb_model_service_group_create(struct gb_model_service_group **out, struct gb_reactor *reactor,
                                  uint64_t epoch, const char *executable,
                                  const struct gb_preparer_limits *limits, uint64_t deadline_ns)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (!reactor || !epoch || !executable || !limits || !limits->artifact_bytes ||
        limits->artifact_bytes > SIZE_MAX || limits->max_input_bytes < 20 ||
        limits->max_output_bytes < 12 || !deadline_ns || deadline_ns == UINT64_MAX)
        return -EINVAL;
    struct gb_model_service_group *g = calloc(1, sizeof(*g));
    if (!g)
        return -ENOMEM;
    g->owner = &owner_cookie;
    g->epoch = epoch;
    g->ceiling = limits->artifact_bytes;
    g->max_input_bytes = limits->max_input_bytes;
    int r = gb_worker_start_preparer(&g->host, reactor, epoch, executable, limits, deadline_ns);
    if (r < 0 && !g->host) {
        free(g);
        return r;
    }
    *out = g;
    if (g->host)
        (void)gb_worker_observe(g->host, group_host_observed, g);
    if (r < 0)
        group_fail_all(g, r);
    return r;
}

int gb_model_service_group_progress(struct gb_model_service_group *group)
{
    int r = group_owned(group);
    return r ? r : group_progress_internal(group);
}

int gb_model_service_group_status(const struct gb_model_service_group *group, uint32_t *members,
                                  bool *ready, bool *closed, int *error)
{
    int r = group_owned(group);
    if (r)
        return r;
    if (members)
        *members = group->member_count;
    if (ready)
        *ready = group->ready && !group->stopping && !group->closed && !group->error;
    if (closed)
        *closed = group->closed;
    if (error)
        *error = group->error;
    return 0;
}

int gb_model_service_group_stop(struct gb_model_service_group *group, uint64_t deadline_ns)
{
    int r = group_owned(group);
    if (r)
        return r;
    if (!deadline_ns || deadline_ns == UINT64_MAX)
        return -EINVAL;
    group->stopping = true;
    group->stop_deadline = deadline_ns;
    return group_progress_internal(group);
}

int gb_model_service_group_abort(struct gb_model_service_group *group, int reason)
{
    int r = group_owned(group);
    if (r || reason > 0)
        return r ? r : -EINVAL;
    group_fail_all(group, reason);
    return group_progress_internal(group);
}

int gb_model_service_group_destroy(struct gb_model_service_group **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_model_service_group *g = *handle;
    if (!g)
        return 0;
    int r = group_owned(g);
    if (r)
        return r;
    if (!g->closed || g->member_count)
        return -EBUSY;
    r = gb_worker_destroy(&g->host);
    if (r && g->host)
        return r;
    free(g);
    *handle = nullptr;
    return 0;
}

int gb_model_service_start_grouped(struct gb_model_service **out,
                                   struct gb_model_service_group *group, uint64_t epoch,
                                   const struct gb_preparer_limits *limits, uint64_t deadline_ns)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    int r = group_owned(group);
    if (r)
        return r;
    if (group->stopping || group->closed || group->error)
        return group->error ? group->error : -ESHUTDOWN;
    if (!epoch || epoch == group->epoch || !limits || !limits->artifact_bytes ||
        limits->artifact_bytes > SIZE_MAX || limits->artifact_bytes > group->ceiling ||
        limits->max_input_bytes < 12 || limits->max_input_bytes > group->max_input_bytes ||
        limits->max_output_bytes < 12 || !deadline_ns || deadline_ns == UINT64_MAX)
        return -EINVAL;
    uint64_t now = 0;
    r = gb_sys_monotonic(&now);
    if (r < 0 || now >= deadline_ns)
        return r < 0 ? r : -ETIMEDOUT;
    for (const struct gb_model_service *m = group->members_head; m; m = m->member_next) {
        if (m->epoch == epoch)
            return -EEXIST;
    }
    struct gb_model_service *s = calloc(1, sizeof(*s));
    if (!s)
        return -ENOMEM;
    s->owner = &owner_cookie;
    s->group = group;
    s->epoch = epoch;
    s->ceiling = limits->artifact_bytes;
    s->max_input_bytes = limits->max_input_bytes;
    s->req_fd = -1;
    s->ready = group->ready;
    s->member_next = group->members_head;
    if (group->members_head)
        group->members_head->member_prev = s;
    group->members_head = s;
    ++group->member_count;
    *out = s;
    return group_progress_internal(group);
}

int gb_model_service_progress(struct gb_model_service *s)
{
    int result = owned(s);
    if (result < 0)
        return result;
    if (s->group)
        return group_progress_internal(s->group);
    result = gb_worker_progress(s->worker);
    if (result < 0)
        return result;
    struct gb_worker_notice notice;
    while ((result = gb_worker_next(s->worker, &notice)) > 0) {
        if (notice.kind == GB_WORKER_NOTICE_CLOSED) {
            s->closed = s->closing = true;
            if (notice.status && !s->fatal)
                s->fatal = notice.status;
            if (s->busy) {
                s->result = (struct gb_model_service_result){
                    .sequence = s->sequence, .status = s->fatal ? s->fatal : -ESHUTDOWN};
                s->busy = false;
                s->pending = true;
            }
        } else if (notice.kind == GB_WORKER_NOTICE_FAILED) {
            result = fail(s, notice.status ? notice.status : -EPROTO);
            if (result < 0)
                return result;
        } else if (notice.kind == GB_WORKER_NOTICE_READY) {
            if (notice.status || notice.length || notice.has_resource) {
                result = fail(s, notice.status ? notice.status : -EPROTO);
                if (result < 0)
                    return result;
            } else
                s->ready = true;
        } else {
            result = complete_worker_notice(s, s->worker, s->sequence, &notice);
            if (result < 0) {
                result = fail(s, result);
                if (result < 0)
                    return result;
            }
        }
    }
    return result;
}

int gb_model_service_next(struct gb_model_service *s, struct gb_model_service_result *result)
{
    int status = owned(s);
    if (status < 0 || !result)
        return status < 0 ? status : -EINVAL;
    if (!s->pending)
        return 0;
    *result = s->result;
    s->result = (struct gb_model_service_result){};
    s->pending = false;
    return 1;
}

int gb_model_service_status(const struct gb_model_service *s,
                            struct gb_model_service_status *status)
{
    int result = owned(s);
    if (result < 0 || !status)
        return result < 0 ? result : -EINVAL;
    *status = (struct gb_model_service_status){.epoch = s->epoch,
                                               .artifact_bytes = s->ceiling,
                                               .max_input_bytes = s->max_input_bytes,
                                               .fatal = s->fatal,
                                               .ready = s->ready,
                                               .busy = s->busy,
                                               .result_pending = s->pending,
                                               .closing = s->closing,
                                               .closed = s->closed};
    return 0;
}

int gb_model_service_stop(struct gb_model_service *s, uint64_t deadline_ns)
{
    int result = owned(s);
    if (result < 0 || s->closed || s->closing)
        return result;
    if (s->busy || !s->ready)
        return fail(s, -ECANCELED);
    if (s->group) {
        if (!deadline_ns || deadline_ns == UINT64_MAX)
            return -EINVAL;
        s->closing = s->closed = true;
        notify_member(s);
        return group_progress_internal(s->group);
    }
    result = gb_worker_shutdown(s->worker, deadline_ns);
    if (!result)
        s->closing = true;
    return result;
}

int gb_model_service_destroy(struct gb_model_service **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_model_service *s = *handle;
    if (!s)
        return 0;
    int result = owned(s);
    if (result < 0)
        return result;
    if (!s->closed || s->busy || s->pending)
        return -EBUSY;
    if (s->group) {
        struct gb_model_service_group *g = s->group;
        if (s->queued)
            group_dequeue(g, s);
        if (s->member_prev)
            s->member_prev->member_next = s->member_next;
        else
            g->members_head = s->member_next;
        if (s->member_next)
            s->member_next->member_prev = s->member_prev;
        --g->member_count;
    } else {
        result = gb_worker_destroy(&s->worker);
        if (result < 0)
            return result;
    }
    close_req_fd(s);
    free(s->name_buf);
    free(s);
    *handle = nullptr;
    return 0;
}

int gb_model_service_abort(struct gb_model_service *s, int reason)
{
    int result = owned(s);
    if (result < 0 || reason >= 0)
        return result < 0 ? result : -EINVAL;
    return s->closed ? 0 : fail(s, reason);
}
