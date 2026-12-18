#include "encoder.h"
#include "protocol/material.h"
#include "reactor/dispatch.h"
#include "render/protocol.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <unistd.h>

struct job {
    struct gb_encoded_scene result;
    size_t budget;
    uint64_t at;
    bool materials;
    uint32_t element_bytes;
    uint8_t elements[];
};
struct gb_image_encoder {
    struct gb_event_sink sink;
    struct gb_reactor *reactor;
    uint64_t epoch, signal;
    gb_source source;
    gb_ticket read, cancel;
    int writer, error;
    pthread_t thread;
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    struct job *queued, *done, *preparing;
    bool stopping, exited; /* Protected by mutex. */
    bool started, joined, closing, outstanding, closed;
};
static void lock(struct gb_image_encoder *e)
{
    if (pthread_mutex_lock(&e->mutex))
        abort();
}
static void unlock(struct gb_image_encoder *e)
{
    if (pthread_mutex_unlock(&e->mutex))
        abort();
}
static void notify(struct gb_image_encoder *e)
{
    uint64_t one = 1;
    ssize_t n;
    do {
        n = write(e->writer, &one, sizeof(one));
    } while (n < 0 && errno == EINTR);
    /* One outstanding job plus exit cannot saturate an eventfd counter. A
     * failure means descriptor ownership or the process domain is broken. */
    if (n != sizeof(one))
        abort();
}
struct export {
    struct gb_scene_image_source original;
    const uint64_t *names;
    uint64_t count;
};
static const struct gb_text_style *export_font(const void *owner, uint64_t index)
{
    const struct export *source = owner;
    return source->original.font(source->original.owner, index);
}
static int export_item(const void *owner, uint64_t node, uint64_t view,
                       struct gb_scene_image_item *out)
{
    const struct export *source = owner;
    int r = source->original.item(source->original.owner, node, view, out);
    if (r || !out->pixels.resource)
        return r;
    uint64_t index = out->pixels.resource - 1;
    if (index >= source->count || !source->names[index])
        return -EPROTO;
    out->pixels.resource = source->names[index];
    return 0;
}
static void *run(void *owner)
{
    struct gb_image_encoder *e = owner;
    for (;;) {
        lock(e);
        while (!e->queued && !e->stopping)
            if (pthread_cond_wait(&e->condition, &e->mutex))
                abort();
        struct job *job = e->queued;
        if (!job) {
            e->exited = true;
            unlock(e);
            notify(e);
            return nullptr;
        }
        e->queued = nullptr;
        unlock(e);
        struct gb_scene_image_source source = gb_presentation_image_source(job->result.snapshot);
        source.omit_materials = !job->materials;
        source.surface_elements = (struct gb_bytes){job->elements, job->element_bytes};
        struct export mapped = {.original = source};
        if (job->result.imports) {
            mapped.names = gb_scene_imports_names(job->result.imports, &mapped.count);
            source.owner = &mapped;
            source.font = export_font;
            source.item = export_item;
        }
        job->result.error =
            gb_scene_image_prepare(&job->result.fd, &source, job->result.scene,
                                   job->result.revision, job->budget, &job->result.diagnostic);
        lock(e);
        if (e->done)
            abort();
        e->done = job;
        unlock(e);
        notify(e);
    }
}
static void discard(struct job *job)
{
    if (!job)
        return;
    if (job->result.fd >= 0)
        (void)close(job->result.fd);
    gb_presentation_snapshot_release(job->result.snapshot);
    gb_scene_imports_release(&job->result.imports);
    free(job);
}
void gb_image_encoder_stop(struct gb_image_encoder *e)
{
    if (!e || e->closing)
        return;
    e->closing = true;
    if (e->preparing) {
        discard(e->preparing);
        e->preparing = nullptr;
        e->outstanding = false;
    }
    lock(e);
    e->stopping = true;
    if (pthread_cond_signal(&e->condition))
        abort();
    unlock(e);
}
static int accept(void *owner, const struct gb_io_event *event)
{
    struct gb_image_encoder *e = owner;
    if (event->owner != e->epoch)
        return -EXDEV;
    if (event->ticket == e->cancel)
        e->cancel = 0;
    else if (event->ticket == e->read) {
        e->read = 0;
        if (event->result != sizeof(e->signal) && event->result != -ECANCELED) {
            e->error = event->result < 0 ? event->result : -EIO;
            gb_image_encoder_stop(e);
        }
    } else
        return -ESTALE;
    return gb_reactor_retire(e->reactor, e->epoch, event->ticket);
}
int gb_image_encoder_start(struct gb_image_encoder **out, struct gb_reactor *reactor,
                           uint64_t epoch)
{
    if (!out || !reactor || !epoch)
        return -EINVAL;
    *out = nullptr;
    struct gb_image_encoder *e = calloc(1, sizeof(*e));
    if (!e)
        return -ENOMEM;
    *e = (struct gb_image_encoder){
        .sink = {accept}, .reactor = reactor, .epoch = epoch, .writer = -1};
    int r = pthread_mutex_init(&e->mutex, nullptr);
    if (r) {
        free(e);
        return -r;
    }
    r = pthread_cond_init(&e->condition, nullptr);
    if (r) {
        (void)pthread_mutex_destroy(&e->mutex);
        free(e);
        return -r;
    }
    int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd < 0) {
        r = -errno;
        goto early;
    }
    e->writer = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (e->writer < 0) {
        r = -errno;
        (void)close(fd);
        goto early;
    }
    r = gb_reactor_source_adopt(reactor, epoch, fd, &e->source);
    if (r) {
        (void)close(fd);
        goto early;
    }
    *out = e;
    r = pthread_create(&e->thread, nullptr, run, e);
    if (r) {
        gb_image_encoder_stop(e);
        return -r;
    }
    e->started = true;
    r = gb_image_encoder_progress(e);
    return r < 0 ? r : 0;
early:
    if (e->writer >= 0)
        (void)close(e->writer);
    (void)pthread_cond_destroy(&e->condition);
    (void)pthread_mutex_destroy(&e->mutex);
    free(e);
    return r;
}
static void queue_job(struct gb_image_encoder *e, struct job *job)
{
    lock(e);
    e->queued = job;
    if (pthread_cond_signal(&e->condition))
        abort();
    unlock(e);
}
int gb_image_encoder_submit(struct gb_image_encoder *e, uint64_t scene,
                            struct gb_presentation_snapshot *snapshot, size_t budget,
                            struct gb_scene_resources *resources, struct gb_bytes elements)
{
    if (!e || !scene || !snapshot || !budget)
        return -EINVAL;
    if (e->closing || e->error)
        return -ESHUTDOWN;
    if (e->outstanding)
        return -EBUSY;
    bool layout = gb_material_uses_view(elements);
    uint32_t bytes = elements.length;
    struct job *job = calloc(1, sizeof(*job) + (size_t)bytes);
    if (!job)
        return -ENOMEM;
    job->result = (struct gb_encoded_scene){.scene = scene,
                                            .revision = gb_presentation_revision(snapshot),
                                            .fd = -1,
                                            .snapshot = snapshot};
    job->budget = budget;
    job->materials = layout;
    job->element_bytes = bytes;
    if (bytes)
        memcpy(job->elements, elements.data, bytes);
    gb_presentation_snapshot_acquire(snapshot);
    e->outstanding = true;
    uint64_t leaves = gb_presentation_pixel_count(snapshot);
    if (leaves) {
        job->result.error = gb_scene_imports_begin(resources, leaves, &job->result.imports);
        e->preparing = job;
    } else
        queue_job(e, job);
    return 0;
}
int gb_image_encoder_try_patch(uint64_t scene,
                               const struct gb_presentation_snapshot *active_snapshot,
                               const struct gb_presentation_snapshot *snapshot, uint32_t max_bytes,
                               uint8_t **buf, uint32_t *capacity, uint32_t *out_length)
{
    if (out_length)
        *out_length = 0;
    if (!scene || !active_snapshot || !snapshot || !buf || !capacity || !out_length)
        return -EINVAL;
    if (!gb_presentation_patch_eligible(active_snapshot, snapshot))
        return -EXDEV;
    if (max_bytes < GB_RENDER_PATCH_BYTES)
        return -ENOSPC;
    for (;;) {
        if (!*buf || *capacity < GB_RENDER_PATCH_BYTES) {
            uint32_t init = max_bytes < 4096u ? max_bytes : 4096u;
            uint8_t *grown = realloc(*buf, init);
            if (!grown)
                return -ENOMEM;
            *buf = grown;
            *capacity = init;
        }
        uint32_t limit = *capacity > max_bytes ? max_bytes : *capacity;
        int r =
            gb_presentation_encode_patch(active_snapshot, snapshot, scene, *buf, limit, out_length);
        if (r != -ENOSPC || limit >= max_bytes)
            return r;
        uint32_t next = *capacity <= max_bytes / 2u ? *capacity * 2u : max_bytes;
        if (next <= *capacity)
            next = max_bytes;
        uint8_t *grown = realloc(*buf, next);
        if (!grown)
            return -ENOMEM;
        *buf = grown;
        *capacity = next;
    }
}
int gb_image_encoder_take(struct gb_image_encoder *e, struct gb_encoded_scene *result)
{
    if (!e || !result)
        return -EINVAL;
    lock(e);
    struct job *job = e->done;
    e->done = nullptr;
    unlock(e);
    if (!job)
        return 0;
    gb_scene_imports_encoded(job->result.imports);
    *result = job->result;
    free(job);
    e->outstanding = false;
    return 1;
}
int gb_image_encoder_progress(struct gb_image_encoder *e)
{
    if (!e || e->closed)
        return 0;
    int work = 0;
    if (e->preparing) {
        struct job *job = e->preparing;
        uint64_t count = gb_presentation_pixel_count(job->result.snapshot);
        for (unsigned i = 0; i < 128 && !job->result.error && job->at < count; ++i) {
            struct gb_image_run run;
            job->result.error = gb_presentation_pixel(job->result.snapshot, job->at, &run);
            if (!job->result.error)
                job->result.error = gb_scene_imports_append(job->result.imports, run.asset);
            ++job->at;
        }
        if (job->result.error || job->at == count) {
            e->preparing = nullptr;
            if (job->result.error) {
                job->result.diagnostic =
                    (struct gb_scene_image_error){job->result.error, UINT64_MAX, UINT64_MAX};
                lock(e);
                e->done = job;
                unlock(e);
            } else
                queue_job(e, job);
        }
        work = 1;
    }
    lock(e);
    bool exited = e->exited;
    struct job *drop = e->closing ? e->done : nullptr;
    if (drop)
        e->done = nullptr;
    unlock(e);
    if (drop) {
        discard(drop);
        e->outstanding = false;
    }
    if (exited && !e->joined) {
        int r = pthread_tryjoin_np(e->thread, nullptr);
        if (r && r != EBUSY)
            return -r;
        if (r == EBUSY)
            return 1;
        e->joined = true;
    }
    if ((!e->started || e->joined) && e->closing) {
        if (e->read && !e->cancel)
            return gb_reactor_cancel(e->reactor, e->epoch, e->read, e, &e->cancel);
        if (e->read || e->cancel)
            return 0;
        int r = gb_reactor_source_release(e->reactor, e->epoch, e->source);
        e->source = 0;
        if (e->writer >= 0) {
            (void)close(e->writer);
            e->writer = -1;
        }
        e->closed = true;
        return r;
    }
    if (!e->read && !e->cancel) {
        int r = gb_reactor_io(e->reactor, e->epoch, e->source, GB_IO_READ, &e->signal,
                              sizeof(e->signal), 0, 0, e, &e->read);
        if (r)
            return r;
    }
    return e->error ? e->error : work;
}
bool gb_image_encoder_busy(const struct gb_image_encoder *e)
{
    return e && e->outstanding;
}
bool gb_image_encoder_closed(const struct gb_image_encoder *e)
{
    return !e || e->closed;
}
int gb_image_encoder_destroy(struct gb_image_encoder **handle)
{
    if (!handle || !*handle)
        return handle ? 0 : -EINVAL;
    struct gb_image_encoder *e = *handle;
    if (!e->closed || e->outstanding)
        return -EBUSY;
    if (pthread_cond_destroy(&e->condition) || pthread_mutex_destroy(&e->mutex))
        abort();
    free(e);
    *handle = nullptr;
    return 0;
}
