#ifndef GAYBAR_BROKER_SERVICE_IMAGES_H
#define GAYBAR_BROKER_SERVICE_IMAGES_H
#include "image/pixels_private.h"
#include "image/service.h"

enum image_phase : uint8_t {
    IMAGE_IDLE,
    IMAGE_INPUT,
    IMAGE_SEND,
    IMAGE_WAIT,
    IMAGE_CLEAN,
    IMAGE_CLEAN_WAIT
};
struct image_job {
    struct capability *cap;
    struct image_job *previous, *next;
    struct gb_pixel_service *worker;
    struct gb_pixel_pool *pool;
    struct gb_pixel_directory *directory;
    struct gb_image_options options;
    const char *executable;
    uint8_t *input;
    size_t allocation, accounted, transport_bound;
    uint64_t source, deadline, sequence, local, remote, argument;
    struct gb_pixel_error diagnostic;
    uint32_t expected, copied, drain_cursor;
    uint8_t result[GB_IMAGE_RESULT_BYTES];
    enum gb_image_command command;
    enum image_phase phase;
    bool queued, retiring, retired, catalog_pressure;
};
static void image_unqueue(struct image_job *job)
{
    if (!job->queued)
        return;
    struct gb_services *s = job->cap->services;
    if (job->previous)
        job->previous->next = job->next;
    else
        s->image_head = job->next;
    if (job->next)
        job->next->previous = job->previous;
    else
        s->image_tail = job->previous;
    job->previous = job->next = nullptr;
    job->queued = false;
    --s->image_queued;
}
static void image_queue(void *owner)
{
    struct image_job *job = owner;
    if (job->queued)
        return;
    struct gb_services *s = job->cap->services;
    job->previous = s->image_tail;
    job->next = nullptr;
    if (s->image_tail)
        s->image_tail->next = job;
    else
        s->image_head = job;
    s->image_tail = job;
    job->queued = true;
    ++s->image_queued;
}
static int image_account(struct image_job *job)
{
    size_t transport = 0;
    int r = job->worker ? gb_pixel_service_transport_allocation(job->worker, &transport) : 0;
    if (r || transport > job->transport_bound)
        return r ? r : -EOVERFLOW;
    size_t bytes;
    if (ckd_add(&bytes, gb_pixel_pool_usage(job->pool).bytes, transport))
        return -EOVERFLOW;
    struct gb_services *s = job->cap->services;
    uint64_t total = s->buffer_bytes - job->accounted;
    if (ckd_add(&total, total, bytes))
        return -EOVERFLOW;
    s->buffer_bytes = total;
    job->accounted = bytes;
    return 0;
}
static void image_release(struct capability *cap)
{
    struct image_job *job = cap->image;
    if (!job)
        return;
    if (job->worker || !job->retired || gb_pixel_directory_count(job->directory))
        abort();
    if (gb_pixel_pool_observe(job->pool, nullptr, nullptr))
        abort();
    image_unqueue(job);
    cap->services->buffer_bytes -= job->accounted;
    struct gb_pixel_pool *pool = job->pool;
    gb_pixel_directory_destroy(&job->directory);
    gb_pixel_pool_deallocate(pool, job, job->allocation);
    gb_pixel_pool_release(pool);
}
static int image_deadline(struct image_job *job, uint64_t *deadline)
{
    uint64_t now;
    int r = gb_sys_monotonic(&now);
    return r ? r : ckd_add(deadline, now, job->options.timeout_ns) ? -EOVERFLOW : 0;
}
static void image_describe(const struct capability *cap, struct gb_service_grant *out)
{
    out->source = cap->image->source;
    out->limit = cap->image->options.chunk_bytes;
    out->result_limit = GB_IMAGE_RESULT_BYTES;
}
static void image_result(const struct capability *cap, struct gb_service_result *out)
{
    out->source_id = cap->image->source;
    out->bytes = (struct gb_bytes){cap->image->result, GB_IMAGE_RESULT_BYTES};
}
static int image_publish(struct image_job *job, int status)
{
    struct capability *cap = job->cap;
    cap->status = status;
    const struct gb_image_result result = {
        job->command, status && gb_image_is_begin(job->command) ? 0 : job->local,
        job->diagnostic.offset, job->diagnostic.representation,
        job->catalog_pressure && (status == -ENOSPC || status == -EMFILE || status == -ENOMEM)};
    gb_image_result_write(job->result, &result);
    int r = gb_sys_monotonic(&cap->observed);
    if (r)
        return r;
    job->phase = IMAGE_IDLE;
    job->expected = job->copied = 0;
    publish(cap);
    return 0;
}
static int image_revoke(struct capability *cap)
{
    struct image_job *job = cap->image;
    job->retiring = true;
    if (cap->phase == ACTIVE && !cap->status)
        cap->status = -ECANCELED;
    image_queue(job);
    return 0;
}
static int image_fault(struct image_job *job, int status)
{
    if (job->cap->phase == ACTIVE && !job->cap->status)
        job->cap->status = status;
    return gb_services_revoke(job->cap->services, job->cap->domain->id, job->cap->handle);
}
static int image_cancel(struct capability *cap)
{
    cap->flags |= CANCELLED;
    cap->status = -ECANCELED;
    image_queue(cap->image);
    return 0;
}
static int image_drop_local(struct image_job *job)
{
    int r = gb_pixel_directory_drop(job->directory, job->local);
    return r == -ESTALE ? 0 : r;
}
static int image_cleanup(struct image_job *job, int status)
{
    if (!job->cap->status)
        job->cap->status = status;
    int r = image_drop_local(job);
    if (r)
        return r;
    if (!job->remote)
        return image_publish(job, job->cap->status);
    r = image_deadline(job, &job->deadline);
    if (r)
        return image_fault(job, r);
    job->phase = IMAGE_CLEAN;
    image_queue(job);
    return 0;
}
static int image_complete(struct image_job *job, struct gb_pixel_service_result *reply)
{
    bool cancelled = job->cap->flags & CANCELLED;
    if (reply->sequence != job->sequence)
        return -EPROTO;
    if (job->phase == IMAGE_CLEAN_WAIT) {
        if (reply->asset)
            return -EPROTO;
        if (reply->status && reply->status != -ESTALE)
            return image_fault(job, reply->status);
        return image_publish(job, job->cap->status);
    }
    if (job->phase != IMAGE_WAIT)
        return -EPROTO;
    job->diagnostic = reply->diagnostic;
    job->catalog_pressure = reply->catalog_pressure;
    if (gb_image_is_begin(job->command)) {
        if (reply->asset)
            return -EPROTO;
        if (reply->status) {
            int r = image_drop_local(job);
            return r ? r : image_publish(job, cancelled ? -ECANCELED : reply->status);
        }
        job->remote = reply->handle;
        if (cancelled)
            return image_cleanup(job, -ECANCELED);
        int r = gb_pixel_directory_bind(job->directory, job->local, job->remote);
        return r ? r : image_publish(job, 0);
    }
    if (job->command == GB_IMAGE_APPEND) {
        if (reply->asset)
            return -EPROTO;
        return cancelled || reply->status
                   ? image_cleanup(job, cancelled ? -ECANCELED : reply->status)
                   : image_publish(job, 0);
    }
    if (job->command == GB_IMAGE_FINISH) {
        if (reply->status == -EINPROGRESS)
            return cancelled ? image_cleanup(job, -ECANCELED) : image_publish(job, reply->status);
        /* Every other FINISH outcome consumes the remote upload. */
        int r = reply->status;
        if (!r && !cancelled) {
            r = gb_pixel_directory_promote(job->directory, job->local, job->remote, reply->asset);
            if (!r)
                reply->asset = nullptr;
        }
        if (cancelled || r) {
            int dropped = image_drop_local(job);
            if (dropped)
                return dropped;
        }
        return image_publish(job, cancelled ? -ECANCELED : r);
    }
    if (job->command == GB_IMAGE_DROP) {
        if (reply->asset)
            return -EPROTO;
        int r = reply->status == -ESTALE ? 0 : reply->status;
        return r ? image_fault(job, r) : image_publish(job, cancelled ? -ECANCELED : 0);
    }
    return -EPROTO;
}
static int image_retire_step(struct image_job *job, const struct gb_pixel_service_status *status)
{
    if (job->worker) {
        if (!status->closed) {
            if (!status->closing) {
                uint64_t deadline;
                int r = image_deadline(job, &deadline);
                if (r)
                    return r;
                r = gb_pixel_service_stop(job->worker, deadline);
                if (r)
                    return r;
                image_queue(job);
            }
            return 0;
        }
        int r = gb_pixel_service_observe(job->worker, nullptr, nullptr);
        if (!r)
            r = gb_pixel_service_destroy(&job->worker);
        if (r)
            return r;
    }
    int r = gb_pixel_directory_drain(job->directory, &job->drain_cursor, 1);
    if (r < 0)
        return r;
    if (!r) {
        image_queue(job);
        return image_account(job);
    }
    job->retired = true;
    r = image_account(job);
    if (r)
        return r;
    if (job->cap->phase == ACTIVE) {
        job->diagnostic = (struct gb_pixel_error){};
        return image_publish(job, job->cap->status ? job->cap->status : -ECANCELED);
    }
    return job->cap->phase == IDLE ? release(job->cap) : 0;
}
static int image_step(struct gb_services *services)
{
    struct image_job *job = services->image_head;
    image_unqueue(job);
    struct gb_pixel_service_status status = {};
    int r = 0;
    if (job->worker) {
        r = gb_pixel_service_progress(job->worker);
        if (r)
            return r;
        r = gb_pixel_service_status(job->worker, &status);
        if (r)
            return r;
        if ((status.fatal || status.closed) && !job->retiring) {
            r = image_fault(job, status.fatal ? status.fatal : -ESHUTDOWN);
            if (r)
                return r;
        }
        struct gb_pixel_service_result reply;
        r = gb_pixel_service_next(job->worker, &reply);
        if (r < 0)
            return r;
        if (r) {
            int completed = job->retiring ? 0 : image_complete(job, &reply);
            gb_pixel_asset_release(reply.asset);
            if (completed) {
                r = image_fault(job, completed);
                if (r)
                    return r;
            }
        }
    }
    r = image_account(job);
    if (r)
        return r;
    if (job->retiring)
        return image_retire_step(job, &status);
    if (job->cap->phase != ACTIVE)
        return 0;
    if ((job->cap->flags & CANCELLED) && (job->phase == IMAGE_INPUT || job->phase == IMAGE_SEND))
        return image_cleanup(job, -ECANCELED);
    if (job->phase != IMAGE_SEND && job->phase != IMAGE_CLEAN)
        return 0;
    if (job->phase == IMAGE_SEND && job->command == GB_IMAGE_DROP && !job->remote) {
        r = image_drop_local(job);
        return r ? r : image_publish(job, 0);
    }
    if (!job->worker) {
        const struct gb_preparer_limits limits = {job->options.worker_bytes,
                                                  GB_PIXEL_JOB_HEADER + job->options.chunk_bytes,
                                                  GB_PIXEL_JOB_REPLY};
        r = gb_pixel_service_start(&job->worker, services->reactor, job->source, job->executable,
                                   &limits, job->options.files, job->pool, job->deadline);
        if (job->worker && !r && (job->options.theme || job->options.theme_dirs))
            r = gb_pixel_service_set_theme(job->worker, job->options.theme,
                                           job->options.theme_dirs);
        if (job->worker) {
            int observed = gb_pixel_service_observe(job->worker, image_queue, job);
            if (!r)
                r = observed;
        }
        if (r)
            return image_fault(job, r);
        return image_account(job);
    }
    if (!status.ready || status.busy)
        return 0;
    enum gb_pixel_job kind = job->phase == IMAGE_CLEAN || job->command == GB_IMAGE_DROP
                                 ? GB_PIXEL_DROP
                             : job->command == GB_IMAGE_BEGIN         ? GB_PIXEL_BEGIN
                             : job->command == GB_IMAGE_BEGIN_ENCODED ? GB_PIXEL_BEGIN_ENCODED
                             : job->command == GB_IMAGE_APPEND        ? GB_PIXEL_APPEND
                                                                      : GB_PIXEL_FINISH;
    if (job->phase == IMAGE_SEND && job->command == GB_IMAGE_DROP) {
        r = image_drop_local(job);
        if (r)
            return r;
    }
    r = gb_pixel_service_submit(job->worker, kind, gb_pixel_job_is_begin(kind) ? 0 : job->remote,
                                gb_pixel_job_is_begin(kind) ? job->argument : 0,
                                kind == GB_PIXEL_APPEND
                                    ? (struct gb_bytes){job->input, job->expected}
                                    : (struct gb_bytes){},
                                job->deadline, &job->sequence);
    if (r) {
        if (job->phase == IMAGE_CLEAN)
            return image_fault(job, r);
        return image_cleanup(job, r);
    }
    job->phase = job->phase == IMAGE_CLEAN ? IMAGE_CLEAN_WAIT : IMAGE_WAIT;
    return image_account(job);
}
int gb_services_grant_image(struct gb_services *s, uint64_t owner, uint64_t source,
                            const char *executable, const struct gb_image_options *o,
                            gb_capability *out)
{
    int r = owned(s);
    if (r || !out || !source || source == owner || !executable || !*executable || !o ||
        !o->allocation_bytes || !o->worker_bytes || o->worker_bytes > SIZE_MAX || !o->timeout_ns ||
        !o->files || !o->chunk_bytes || o->chunk_bytes > UINT32_MAX - GB_IMAGE_REQUEST_HEADER)
        return r ? r : -EINVAL;
    size_t transport, path_bytes, theme_bytes = 0, dirs_bytes = 0, job_bytes;
    r = gb_worker_preparer_storage(GB_PIXEL_JOB_REPLY, &transport);
    if (r)
        return r;
    if (transport >= o->allocation_bytes)
        return -ENOSPC;
    if (o->theme && *o->theme && ckd_add(&theme_bytes, strlen(o->theme), 1))
        return -EOVERFLOW;
    if (o->theme_dirs && *o->theme_dirs && ckd_add(&dirs_bytes, strlen(o->theme_dirs), 1))
        return -EOVERFLOW;
    if (ckd_add(&path_bytes, strlen(executable), 1) ||
        ckd_add(&job_bytes, sizeof(struct image_job), path_bytes) ||
        ckd_add(&job_bytes, job_bytes, theme_bytes) || ckd_add(&job_bytes, job_bytes, dirs_bytes) ||
        ckd_add(&job_bytes, job_bytes, o->chunk_bytes))
        return -EOVERFLOW;
    struct gb_pixel_pool *pool;
    r = gb_pixel_pool_create(&pool, o->allocation_bytes - transport, o->files);
    if (r)
        return r;
    struct image_job *job = gb_pixel_pool_allocate(pool, job_bytes, &r);
    if (!job) {
        gb_pixel_pool_release(pool);
        return r;
    }
    char *str_tail = (char *)(job + 1);
    memcpy(str_tail, executable, path_bytes);
    char *theme_copy = nullptr, *dirs_copy = nullptr;
    if (theme_bytes) {
        theme_copy = str_tail + path_bytes;
        memcpy(theme_copy, o->theme, theme_bytes);
    }
    if (dirs_bytes) {
        dirs_copy = str_tail + path_bytes + theme_bytes;
        memcpy(dirs_copy, o->theme_dirs, dirs_bytes);
    }
    *job = (struct image_job){
        .pool = pool,
        .options = *o,
        .allocation = job_bytes,
        .transport_bound = transport,
        .source = source,
        .executable = str_tail,
        .input = (uint8_t *)str_tail + path_bytes + theme_bytes + dirs_bytes,
    };
    job->options.theme = theme_copy;
    job->options.theme_dirs = dirs_copy;
    r = gb_pixel_directory_create(&job->directory, pool);
    struct capability *cap = nullptr;
    if (!r)
        r = allocate(s, owner, GB_CAP_IMAGE, &cap);
    if (r) {
        gb_pixel_directory_destroy(&job->directory);
        gb_pixel_pool_deallocate(pool, job, job_bytes);
        gb_pixel_pool_release(pool);
        return r;
    }
    cap->image = job;
    job->cap = cap;
    r = image_account(job);
    if (!r)
        r = gb_pixel_pool_observe(pool, image_queue, job);
    if (r) {
        job->retired = true;
        (void)release(cap);
        return r;
    }
    *out = cap->handle;
    return 0;
}
int gb_services_image_prepare(struct gb_services *s, uint64_t owner, uint64_t operation,
                              const struct gb_image_request *request)
{
    uint32_t bytes;
    if (gb_image_request_size(request, &bytes))
        return -EINVAL;
    struct capability *cap;
    int r = lookup(s, owner, request->capability, &cap);
    if (r || (r = admit(cap, GB_CAP_IMAGE, operation)))
        return r;
    struct image_job *job = cap->image;
    if (request->source != job->source)
        return -ESTALE;
    if (request->bytes.length > job->options.chunk_bytes)
        return -EMSGSIZE;
    uint64_t deadline, local = request->resource, remote = 0;
    r = image_deadline(job, &deadline);
    if (r)
        return r;
    if (gb_image_is_begin(request->command))
        r = gb_pixel_directory_reserve(job->directory, &local);
    else {
        r = gb_pixel_directory_remote(job->directory, local, &remote);
        if (r == -EALREADY && request->command == GB_IMAGE_DROP)
            r = 0;
    }
    if (r)
        return r;
    if (request->command == GB_IMAGE_DROP) {
        r = gb_pixel_directory_drop(job->directory, local);
        if (r)
            return r;
    }
    job->command = request->command;
    job->local = local;
    job->remote = remote;
    job->argument = request->argument;
    job->deadline = deadline;
    job->diagnostic = (struct gb_pixel_error){};
    job->catalog_pressure = false;
    job->expected = request->bytes.length;
    job->copied = 0;
    job->phase = job->expected ? IMAGE_INPUT : IMAGE_SEND;
    cap->phase = ACTIVE;
    cap->operation = operation;
    cap->status = 0;
    cap->observed = 0;
    cap->flags &= (uint16_t)~CANCELLED;
    ++s->operations;
    image_queue(job);
    return 0;
}
int gb_services_image_part(struct gb_services *s, uint64_t owner, gb_capability capability,
                           uint64_t operation, struct gb_bytes bytes)
{
    struct capability *cap;
    int r = lookup(s, owner, capability, &cap);
    if (r)
        return r;
    if (cap->kind != GB_CAP_IMAGE)
        return -EPERM;
    if (cap->operation != operation)
        return -ESTALE;
    if (cap->phase != ACTIVE || revoked(cap) || cap->flags & CANCELLED)
        return -ECANCELED;
    struct image_job *job = cap->image;
    if (job->phase != IMAGE_INPUT || !bytes.data || !bytes.length ||
        bytes.length > job->expected - job->copied)
        return -EINVAL;
    memcpy(job->input + job->copied, bytes.data, bytes.length);
    job->copied += bytes.length;
    if (job->copied == job->expected) {
        job->phase = IMAGE_SEND;
        image_queue(job);
    }
    return 0;
}
int gb_services_image_capture(struct gb_services *s, uint64_t owner, gb_capability capability,
                              uint64_t resource, struct gb_pixel_asset **out)
{
    if (!out)
        return -EINVAL;
    struct capability *cap;
    int r = lookup(s, owner, capability, &cap);
    if (r)
        return r;
    if (cap->kind != GB_CAP_IMAGE)
        return -EPERM;
    if (revoked(cap))
        return -ESHUTDOWN;
    struct gb_pixel_asset *asset;
    r = gb_pixel_directory_get(cap->image->directory, resource, &asset);
    if (r)
        return r;
    gb_pixel_asset_acquire(asset);
    *out = asset;
    return 0;
}
#endif
