#include "files.h"
#include "reactor/dispatch.h"
#include "reactor/syscalls.h"
#include "source/proof.h"
#include <errno.h>
#include <fcntl.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct gb_file_requirement gb_file_requirement(const struct gb_declarations *d, uint32_t provider,
                                               uint32_t grant)
{
    const struct gb_decl_provider *p = gb_declarations_provider(d, provider);
    const struct gb_decl_grant *g =
        grant == GB_SCHEMA_NONE ? nullptr : gb_declarations_provider_grant(d, provider, grant);
    enum gb_path_location location = g ? g->location : p->module_location;
    struct open_how how = {
        .flags = O_RDONLY | O_NONBLOCK | O_CLOEXEC,
        .resolve = location == GB_PATH_BUNDLE ? RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS : 0};
    if (g && (g->kind == GB_GRANT_BLOCK || g->kind == GB_GRANT_ASSET)) {
        how.flags =
            (g->writable ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW | O_NOCTTY;
        how.resolve = RESOLVE_NO_MAGICLINKS | (location == GB_PATH_ABSOLUTE ? 0 : RESOLVE_BENEATH);
    }
    return (struct gb_file_requirement){.path = g ? gb_declarations_file_path(d, provider, grant)
                                                  : gb_declarations_module_path(d, provider),
                                        .how = how,
                                        .origin = g ? g->file.path_source : p->module,
                                        .location = location,
                                        .kind = g ? g->kind : 0};
}
uint32_t gb_file_stat_mask(uint8_t kind)
{
    uint32_t mask = STATX_TYPE | STATX_INO;
    if (kind != GB_GRANT_SNAPSHOT)
        mask |= STATX_SIZE;
    return mask;
}
int gb_file_stamp(const struct statx *s, uint8_t kind, struct gb_file_stamp *out)
{
    uint32_t required =
        STATX_TYPE | (kind == GB_GRANT_ASSET || kind == GB_GRANT_BLOCK ? STATX_SIZE : 0);
    if ((s->stx_mask & required) != required)
        return -EOPNOTSUPP;
    if (!S_ISREG(s->stx_mode))
        return -EPERM;
    if ((kind == GB_GRANT_ASSET || kind == GB_GRANT_BLOCK) && s->stx_size > INT64_MAX)
        return -EINVAL;
    if (kind == GB_GRANT_BLOCK && (!s->stx_size || s->stx_size % 512))
        return -EINVAL;
    uint32_t mask = gb_file_stat_mask(kind);
    *out = (struct gb_file_stamp){.device = ((uint64_t)s->stx_dev_major << 32) | s->stx_dev_minor,
                                  .inode = s->stx_ino,
                                  .size = mask & STATX_SIZE ? s->stx_size : 0};
    out->identity = (s->stx_mask & mask) == mask ? GB_FILE_OBJECT : GB_FILE_INVALID;
    return 0;
}
bool gb_file_stamp_equal(const struct gb_file_stamp *a, const struct gb_file_stamp *b)
{
    if (a->identity != b->identity || !gb_file_comparable(a) || a->size != b->size)
        return false;
    return a->identity == GB_FILE_CONTENT
               ? !memcmp(a->content.bytes, b->content.bytes, sizeof(a->content.bytes))
               : a->device == b->device && a->inode == b->inode;
}

/* Typical admissions prove that every permitted lane can own a helper in O(1).
 * Only a tight budget needs the exact number of mutable declarations. */
int gb_file_lanes(const struct gb_declarations *d, uint32_t first, uint32_t providers, bool modules,
                  bool immutable_bundle, size_t budget, size_t lane_bytes, uint32_t *lanes)
{
    size_t control;
    int r = gb_worker_preparer_storage(GB_SOURCE_REPLY, &control);
    if (r < 0)
        return r;
    size_t all = budget / (lane_bytes + control);
    if (*lanes <= all)
        return 0;
    uint32_t proofs = 0;
    for (uint32_t i = 0; i < providers && proofs <= all; ++i) {
        uint32_t p = first + i;
        const struct gb_decl_provider *provider = gb_declarations_provider(d, p);
        const struct gb_decl_provider_plan *plan = gb_declarations_provider_plan(d, p);
        if (modules && !(immutable_bundle && provider->module_location == GB_PATH_BUNDLE))
            ++proofs;
        for (uint32_t j = 0; j < plan->grant_count && proofs <= all; ++j) {
            const struct gb_decl_grant *g = gb_declarations_provider_grant(d, p, j);
            if (g->kind == GB_GRANT_ASSET && !(immutable_bundle && g->location == GB_PATH_BUNDLE))
                ++proofs;
        }
    }
    size_t fit = proofs > all ? all : (budget - (size_t)proofs * control) / lane_bytes;
    if (!fit)
        return -ENOSPC;
    if (fit < *lanes)
        *lanes = (uint32_t)fit;
    return 0;
}

struct file_probe {
    struct gb_event_sink sink;
    struct gb_file_scan *parent;
    struct gb_file_requirement request;
    struct gb_source_lane lane;
    struct gb_source_turn turn;
    struct statx metadata;
    gb_ticket target, cancel;
    gb_source file;
    uint32_t slot, provider, grant;
    uint64_t deadline;
    bool cancel_sent, seeded, proving;
};
struct gb_file_scan {
    struct gb_reactor *r;
    struct gb_source_pool pool;
    struct gb_declarations *d;
    uint64_t epoch, timeout;
    gb_source directories[2];
    struct file_probe *jobs;
    struct gb_file_stamp *stamps;
    uint32_t width, providers, provider, grant, slot, total, active, origin;
    int error;
    const char *preparer;
    bool immutable_bundle, pump;
    uint32_t first[];
};
static void wake_scan(void *owner, void *job)
{
    (void)job;
    ((struct gb_file_scan *)owner)->pump = true;
}
static void failed(struct gb_file_scan *s, int error, uint32_t origin)
{
    if (!s->error) {
        s->error = error;
        s->origin = origin;
    }
}
static int complete_probe(void *context, const struct gb_io_event *e)
{
    struct file_probe *j = context;
    struct gb_file_scan *s = j->parent;
    if (e->owner != s->epoch || (e->flags & IORING_CQE_F_MORE))
        return -ESTALE;
    if (j->cancel && e->ticket == j->cancel) {
        j->cancel = 0;
        return gb_reactor_retire(s->r, s->epoch, e->ticket);
    }
    if (e->ticket != j->target)
        return -ESTALE;
    int r = 0;
    bool opened = !j->file;
    if (!s->error && opened && e->result == -ENOENT && !j->seeded && j->grant != GB_SCHEMA_NONE) {
        const struct gb_decl_grant *g = gb_declarations_provider_grant(s->d, j->provider, j->grant);
        if (g && g->kind == GB_GRANT_BLOCK && g->writable && g->file.seed_length > 0 &&
            j->request.location != GB_PATH_BUNDLE) {
            if ((r = gb_reactor_retire(s->r, s->epoch, e->ticket)))
                return r;
            j->target = 0;
            j->seeded = true;
            enum gb_path_location seed_loc = g->file.seed_location;
            uint32_t seed_src =
                g->file.seed_source != GB_SCHEMA_NONE ? g->file.seed_source : g->source;
            j->request = (struct gb_file_requirement){
                .path = gb_declarations_file_seed_path(s->d, j->provider, j->grant),
                .how = {.flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW | O_NOCTTY,
                        .resolve = RESOLVE_NO_MAGICLINKS |
                                   (seed_loc == GB_PATH_ABSOLUTE
                                        ? 0
                                        : (RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS))},
                .origin = seed_src,
                .location = seed_loc,
                .kind = GB_GRANT_BLOCK,
            };
            gb_source dir =
                seed_loc == GB_PATH_ABSOLUTE ? 0 : s->directories[seed_loc == GB_PATH_BUNDLE];
            r = (!j->request.path || (!dir && seed_loc != GB_PATH_ABSOLUTE))
                    ? (!j->request.path ? -EINVAL : -EBADF)
                    : gb_reactor_openat2(s->r, s->epoch, dir, j->request.path, &j->request.how,
                                         true, j, &j->target);
            if (!r)
                return 0;
            failed(s, r, j->request.origin);
            --s->active;
            return 0;
        }
    }
    if (e->result < 0)
        failed(s, e->result, j->request.origin);
    else if (!s->error && opened) {
        int fd = -1;
        r = gb_reactor_take_descriptor(s->r, s->epoch, e->ticket, &fd);
        if (r)
            return r;
        if (!r) {
            r = gb_reactor_source_adopt(s->r, s->epoch, fd, &j->file);
            if (r) {
                (void)close(fd);
                failed(s, r, j->request.origin);
            }
        }
    } else if (!s->error) {
        struct gb_file_stamp stamp;
        r = gb_file_stamp(&j->metadata, j->request.kind, &stamp);
        if (r)
            failed(s, r, j->request.origin);
        else if (j->seeded)
            s->stamps[j->slot] = (struct gb_file_stamp){};
        else {
            s->stamps[j->slot] = stamp;
            if ((!j->request.kind || j->request.kind == GB_GRANT_ASSET) &&
                !(s->immutable_bundle && j->request.location == GB_PATH_BUNDLE)) {
                j->proving = true;
                gb_source_pool_enter(&s->pool, &j->turn, j, stamp.size, false);
            }
        }
    }
    if ((r = gb_reactor_retire(s->r, s->epoch, e->ticket)))
        return r;
    j->target = 0;
    if (!s->error && opened) {
        r = gb_reactor_statx(s->r, s->epoch, j->file, "", AT_EMPTY_PATH,
                             gb_file_stat_mask(j->request.kind), &j->metadata, j, &j->target);
        if (!r)
            return 0;
        failed(s, r, j->request.origin);
    }
    if (j->proving)
        return 0;
    if (j->file) {
        if ((r = gb_reactor_source_release(s->r, s->epoch, j->file)))
            return r;
        j->file = 0;
    }
    --s->active;
    return 0;
}
int gb_file_scan_start(struct gb_file_scan **out, struct gb_reactor *r, uint64_t epoch,
                       struct gb_declarations *d, int root, int bundle, uint32_t parallelism,
                       size_t budget, uint64_t timeout_ns, const char *preparer,
                       bool immutable_bundle)
{
    if (!out || !d || !r || !epoch || !parallelism || !timeout_ns || !preparer)
        return -EINVAL;
    *out = nullptr;
    uint32_t providers = gb_declarations_provider_count(d), total = 0;
    for (uint32_t i = 0; i < providers; ++i)
        if (ckd_add(&total, total, gb_declarations_provider_plan(d, i)->file_count))
            return -EOVERFLOW;
    size_t bytes, marks, jobs, fixed;
    uint32_t width = total < parallelism ? total : parallelism;
    if (ckd_mul(&bytes, (size_t)providers + 1, sizeof(uint32_t)) ||
        ckd_add(&bytes, bytes, sizeof(struct gb_file_scan)) ||
        ckd_mul(&marks, (size_t)total, sizeof(struct gb_file_stamp)) ||
        ckd_add(&fixed, bytes, marks))
        return -EOVERFLOW;
    if (fixed > budget)
        return -ENOSPC;
    int capacity = gb_file_lanes(d, 0, providers, true, immutable_bundle, budget - fixed,
                                 sizeof(struct file_probe), &width);
    if (capacity < 0)
        return capacity;
    jobs = (size_t)width * sizeof(struct file_probe);
    struct gb_file_scan *s = calloc(1, bytes);
    if (!s)
        return -ENOMEM;
    s->d = d;
    s->preparer = preparer;
    s->immutable_bundle = immutable_bundle;
    s->r = r;
    s->epoch = epoch;
    s->timeout = timeout_ns;
    s->width = width;
    s->providers = providers;
    s->total = total;
    s->origin = s->grant = GB_SCHEMA_NONE;
    gb_declarations_acquire(d);
    int e = 0;
    if ((marks && !(s->stamps = malloc(marks))) || (jobs && !(s->jobs = calloc(1, jobs))))
        e = -ENOMEM;
    if (!e && root >= 0)
        e = gb_reactor_source_duplicate(r, epoch, root, &s->directories[0]);
    if (!e && bundle >= 0)
        e = gb_reactor_source_duplicate(r, epoch, bundle, &s->directories[1]);
    if (e) {
        if (gb_file_scan_destroy(&s))
            abort();
        return e;
    }
    for (uint32_t i = 0; i < providers; ++i)
        s->first[i + 1] = s->first[i] + gb_declarations_provider_plan(d, i)->file_count;
    gb_source_pool_init(&s->pool, s->jobs, offsetof(struct file_probe, lane),
                        sizeof(struct file_probe), width, wake_scan, s);
    for (uint32_t i = 0; i < width; ++i) {
        s->jobs[i].sink.accept = complete_probe;
        s->jobs[i].parent = s;
    }
    *out = s;
    return 0;
}
int gb_file_scan_progress(struct gb_file_scan *s)
{
    uint64_t now;
    int clock = gb_sys_monotonic(&now);
    if (clock)
        return clock;
    int work = 0;
    do {
        s->pump = false;
        for (uint32_t i = 0; i < s->width; ++i) {
            struct file_probe *j = &s->jobs[i];
            if ((j->target || j->proving) && !s->error && now >= j->deadline)
                failed(s, -ETIMEDOUT, j->request.origin);
            if (j->proving && !s->error) {
                struct gb_content_id content;
                int fd, unused;
                int result = gb_reactor_source_borrow(s->r, s->epoch, j->file, &fd);
                if (!result)
                    result = gb_source_pool_poll(
                        &j->turn, s->r, s->epoch, s->preparer, fd, -1, GB_SOURCE_IDENTIFY,
                        j->request.kind ? INT64_MAX : UINT32_MAX, j->deadline, &content, &unused);
                if (result < 0)
                    failed(s, result, j->request.origin);
                if (result > 0) {
                    if (content.size != s->stamps[j->slot].size)
                        failed(s, -ESTALE, j->request.origin);
                    else {
                        s->stamps[j->slot].content = content;
                        s->stamps[j->slot].identity = GB_FILE_CONTENT;
                    }
                    j->proving = false;
                    int release = gb_reactor_source_release(s->r, s->epoch, j->file);
                    if (release)
                        return release;
                    j->file = 0;
                    --s->active;
                    ++work;
                }
            }
            if (s->error) {
                if (j->target && !j->cancel_sent) {
                    int r = gb_reactor_cancel(s->r, s->epoch, j->target, j, &j->cancel);
                    if (r)
                        return r;
                    j->cancel_sent = true;
                    ++work;
                }
                continue;
            }
            if (j->target || j->cancel || j->proving || s->slot == s->total)
                continue;
            const struct gb_decl_provider_plan *p =
                gb_declarations_provider_plan(s->d, s->provider);
            j->slot = s->slot++;
            j->provider = s->provider;
            j->grant = s->grant;
            j->seeded = false;
            j->request = gb_file_requirement(s->d, s->provider, s->grant);
            uint64_t span =
                p->limits.startup_timeout_ns ? p->limits.startup_timeout_ns : s->timeout;
            if (ckd_add(&j->deadline, now, span)) {
                failed(s, -EOVERFLOW, j->request.origin);
                ++work;
                continue;
            }
            gb_source directory = j->request.location == GB_PATH_ABSOLUTE
                                      ? 0
                                      : s->directories[j->request.location == GB_PATH_BUNDLE];
            int r = !directory && j->request.location != GB_PATH_ABSOLUTE
                        ? -EBADF
                        : gb_reactor_openat2(s->r, s->epoch, directory, j->request.path,
                                             &j->request.how, true, j, &j->target);
            if (r)
                failed(s, r, j->request.origin);
            else
                ++s->active;
            ++work;
            s->grant = s->grant == GB_SCHEMA_NONE ? 0 : s->grant + 1;
            while (s->grant < p->grant_count &&
                   !gb_decl_file_grant(
                       gb_declarations_provider_grant(s->d, s->provider, s->grant)->kind))
                ++s->grant;
            if (s->grant == p->grant_count) {
                ++s->provider;
                s->grant = GB_SCHEMA_NONE;
            }
        }
    } while (s->pump && !s->error);
    if (s->pool.reserved && (s->error || (s->slot == s->total && !s->active))) {
        uint32_t before = s->pool.workers;
        int closed = gb_source_pool_close(&s->pool, 0, s->error != 0);
        if (closed < 0)
            return closed;
        work += before != s->pool.workers;
    }
    if (s->error && !s->pool.workers) {
        for (uint32_t i = 0; i < s->width; ++i) {
            struct file_probe *j = &s->jobs[i];
            if (!j->proving)
                continue;
            j->proving = false;
            int result = gb_reactor_source_release(s->r, s->epoch, j->file);
            if (result)
                return result;
            j->file = 0;
            --s->active;
        }
    }
    return work;
}
uint64_t gb_file_scan_deadline(const struct gb_file_scan *s)
{
    uint64_t end = UINT64_MAX;
    if (s && !s->error && s->active)
        for (uint32_t i = 0; i < s->width; ++i)
            if ((s->jobs[i].target || s->jobs[i].proving) && s->jobs[i].deadline < end)
                end = s->jobs[i].deadline;
    return end;
}
int gb_file_scan_result(const struct gb_file_scan *s, uint32_t *origin)
{
    if (origin)
        *origin = s->origin;
    return s->error ? s->error : s->slot == s->total && !s->active && !s->pool.workers;
}
const struct gb_file_stamp *gb_file_scan_provider(const struct gb_file_scan *s, uint32_t provider,
                                                  uint32_t *count)
{
    if (!s || provider >= s->providers || gb_file_scan_result(s, nullptr) != 1)
        return nullptr;
    *count = s->first[provider + 1] - s->first[provider];
    return s->stamps + s->first[provider];
}
void gb_file_scan_cancel(struct gb_file_scan *s)
{
    if (s)
        failed(s, -ECANCELED, GB_SCHEMA_NONE);
}
int gb_file_scan_destroy(struct gb_file_scan **handle)
{
    struct gb_file_scan *s = *handle;
    if (!s)
        return 0;
    if (s->active || s->pool.workers)
        return -EBUSY;
    for (uint32_t i = 0; s->jobs && i < s->width; ++i)
        if (s->jobs[i].cancel)
            return -EBUSY;
    for (unsigned i = 0; i < 2; ++i) {
        if (!s->directories[i])
            continue;
        int r = gb_reactor_source_release(s->r, s->epoch, s->directories[i]);
        if (r)
            return r;
        s->directories[i] = 0;
    }
    gb_declarations_destroy(&s->d);
    free(s->stamps);
    free(s->jobs);
    free(s);
    *handle = nullptr;
    return 0;
}
