#include "model_pacing_internal.h"
#include "provider.h"
#include <errno.h>
#include <stdbit.h>
#include <stdckdint.h>
#include <stdlib.h>

static thread_local unsigned char model_pacing_owner;
static int owned(const struct gb_model_pacing *p)
{
    return !p ? -EINVAL : p->owner == &model_pacing_owner ? 0 : -EXDEV;
}
int gb_model_pacing_authorize(const struct gb_model_pacing *p, struct gb_pacing *registry,
                              uint64_t epoch)
{
    int r = owned(p);
    return r                         ? r
           : p->stopping             ? -ESHUTDOWN
           : p->registry != registry ? -EXDEV
           : p->epoch != epoch       ? -EPERM
                                     : 0;
}
static struct gb_pacing_source *source(struct gb_model_pacing *p, uint32_t identity)
{
    unsigned segment = stdc_bit_width(identity + 1) - 1;
    uint32_t base = (UINT32_C(1) << segment) - 1;
    return &p->segments[segment][identity - base].pacing;
}
static int reserve_source(struct gb_model_pacing *p, uint32_t identity)
{
    unsigned segment = stdc_bit_width(identity + 1) - 1;
    if (p->segments[segment])
        return 0;
    size_t bytes;
    if (ckd_mul(&bytes, (size_t)UINT32_C(1) << segment, sizeof(struct source_slot)))
        return -EOVERFLOW;
    if (bytes > p->budget - p->allocation)
        return -ENOSPC;
    void *storage = malloc(bytes);
    if (!storage)
        return -ENOMEM;
    p->segments[segment] = storage;
    p->allocation += bytes;
    return 0;
}
/* Called only for owned, initialized sources. A closed source with a retained
 * binding/change stays address-stable until that last borrow is released. */
static void finish_source(struct gb_model_pacing *p, struct gb_pacing_source *s)
{
    if (!s->closed || s->first || s->request || s->staged || ((struct source_slot *)s)->frame)
        return;
    if (gb_pacing_source_finish(s))
        abort();
    --p->live;
}
int gb_model_pacing_create(struct gb_model_pacing **out, struct gb_pacing *registry, uint64_t epoch,
                           size_t budget)
{
    if (!out || !registry || !epoch)
        return -EINVAL;
    *out = nullptr;
    /* Check the registry owner without allocating an identity or keeping a
     * publication reference on constructor failure. */
    struct gb_pacing_publication probe = {};
    int r = gb_pacing_publication_init(&probe, registry);
    if (r)
        return r;
    if (gb_pacing_publication_abort(&probe) || gb_pacing_publication_finish(&probe))
        abort();
    if (budget < sizeof(struct gb_model_pacing))
        return -ENOSPC;
    struct gb_model_pacing *p = calloc(1, sizeof(*p));
    if (!p)
        return -ENOMEM;
    *p = (struct gb_model_pacing){.owner = &model_pacing_owner,
                                  .registry = registry,
                                  .epoch = epoch,
                                  .budget = budget,
                                  .allocation = sizeof(*p)};
    *out = p;
    return 0;
}
static int publication_begin(void *owner, uint64_t epoch, uint64_t sequence, uint32_t count,
                             void **out)
{
    struct gb_model_pacing *p = owner;
    int r = owned(p);
    if (r || !out || !sequence || !count || epoch != p->epoch)
        return r ? r : -EINVAL;
    if (p->active || p->stopping)
        return p->stopping ? -ESHUTDOWN : -EBUSY;
    if (count > p->change_capacity) {
        p->allocation -= (size_t)p->change_capacity * sizeof(*p->changes);
        free(p->changes); /* No old publication borrows this dead workspace. */
        p->changes = nullptr;
        p->change_capacity = 0;
        size_t bytes;
        if (ckd_mul(&bytes, count, sizeof(*p->changes)))
            return -EOVERFLOW;
        if (bytes > p->budget - p->allocation)
            return -ENOSPC;
        p->changes = malloc(bytes);
        if (!p->changes)
            return -ENOMEM;
        p->change_capacity = count;
        p->allocation += bytes;
    }
    r = gb_pacing_publication_init(&p->publication, p->registry);
    if (r)
        return r;
    p->candidate_count = p->count;
    p->staged = p->retired = 0;
    p->expected = count;
    p->active = true;
    *out = p;
    return 0;
}
static int publication_stage(void *transaction, uint32_t index, uint32_t identity,
                             struct gb_bytes name, struct gb_model *previous,
                             struct gb_model *candidate)
{
    struct gb_model_pacing *p = transaction;
    int r = owned(p);
    if (r)
        return r;
    if (!p->active || index != p->staged || index >= p->expected || !candidate || !name.length ||
        identity == UINT32_MAX || (!!previous != (identity < p->count)) ||
        (uint64_t)identity >= (uint64_t)p->count + p->expected)
        return -EPROTO;
    if (p->stopping)
        return -ESHUTDOWN;
    r = reserve_source(p, identity);
    if (r)
        return r;
    struct gb_pacing_source *s = source(p, identity);
    if (!previous) {
        *(struct source_slot *)s = (struct source_slot){};
        r = gb_pacing_source_init(s, p->registry);
        if (r)
            return r;
        ++p->live;
    }
    struct gb_pacing_change *change = &p->changes[index];
    *change = (struct gb_pacing_change){};
    r = gb_pacing_stage(s, &p->publication, change);
    if (r) {
        if (!previous) {
            if (gb_pacing_source_close(s))
                abort();
            finish_source(p, s);
        }
        return r;
    }
    if (identity >= p->candidate_count)
        p->candidate_count = identity + 1;
    ++p->staged;
    return 0;
}
static int publication_commit(void *transaction)
{
    struct gb_model_pacing *p = transaction;
    int r = owned(p);
    if (r)
        return r;
    if (p->stopping || !p->active || p->staged != p->expected)
        return p->stopping ? -ESHUTDOWN : -EPROTO;
    r = gb_pacing_publication_commit(&p->publication);
    if (!r)
        p->count = p->candidate_count;
    return r;
}
static void publication_retire(void *transaction, uint32_t index, bool committed)
{
    struct gb_model_pacing *p = transaction;
    if (owned(p) || !p->active || index != p->retired || index >= p->staged)
        abort();
    struct gb_pacing_change *change = &p->changes[index];
    struct gb_pacing_source *s = change->source;
    /* A source's initial version equals its identity. Every successful model
     * publication reserves a distinct later version, so this fact identifies a
     * new private source without retaining a redundant per-change flag. */
    bool fresh = change->before == s->identity;
    if (!committed && gb_pacing_publication_abort(&p->publication))
        abort();
    if (gb_pacing_change_finish(change))
        abort();
    struct gb_model_frame *frame = ((struct source_slot *)s)->frame;
    if (committed && frame && s->version > *frame->cutoff)
        frame->changed(frame);
    if (!committed && fresh && gb_pacing_source_close(s))
        abort();
    finish_source(p, s);
    ++p->retired;
}
static void publication_finish(void *transaction, bool committed)
{
    struct gb_model_pacing *p = transaction;
    if (owned(p) || !p->active || p->retired != p->staged)
        abort();
    if (!committed && gb_pacing_publication_abort(&p->publication))
        abort();
    if (gb_pacing_publication_finish(&p->publication))
        abort();
    p->active = false;
}
const struct gb_provider_publication_ops gb_model_pacing_publications = {
    publication_begin, publication_stage, publication_commit, publication_retire,
    publication_finish};

int gb_model_pacing_capture(struct gb_model_pacing *p, uint32_t identity,
                            struct gb_pacing_output *output,
                            struct gb_model_subscription *subscription,
                            struct gb_pacing_capture *capture)
{
    int r = owned(p);
    if (r || !output || !subscription || !capture)
        return r ? r : -EINVAL;
    if (p->stopping)
        return -ESHUTDOWN;
    if (identity >= p->count)
        return -ENOENT;
    struct gb_pacing_source *s = source(p, identity);
    if (subscription->owner) {
        if (subscription->owner != p || subscription->binding.source != s ||
            subscription->binding.output != output)
            return -EXDEV;
    } else {
        r = gb_pacing_bind(&subscription->binding, s, output);
        if (r)
            return r;
        subscription->owner = p;
    }
    return gb_pacing_capture(&subscription->binding, capture);
}
int gb_model_subscription_acknowledge(struct gb_model_subscription *subscription,
                                      struct gb_pacing_capture capture)
{
    int r = owned(subscription ? subscription->owner : nullptr);
    if (r)
        return r;
    return subscription->owner->stopping ? -ESHUTDOWN
                                         : gb_pacing_acknowledge(&subscription->binding, capture);
}
int gb_model_subscription_release(struct gb_model_subscription *subscription)
{
    if (!subscription)
        return -EINVAL;
    struct gb_model_pacing *p = subscription->owner;
    if (!p)
        return 0;
    int r = owned(p);
    if (r)
        return r;
    struct gb_pacing_source *s = subscription->binding.source;
    r = gb_pacing_unbind(&subscription->binding);
    if (r)
        return r;
    subscription->owner = nullptr;
    finish_source(p, s);
    return 0;
}
int gb_model_frame_lookup(struct gb_model_pacing *p, uint32_t table, struct gb_pacing *registry,
                          struct gb_model_frame **frame)
{
    int r = owned(p);
    if (r || !frame)
        return r ? r : -EINVAL;
    if (p->stopping)
        return -ESHUTDOWN;
    if (p->registry != registry)
        return -EXDEV;
    if (table >= p->count)
        return -ENOENT;
    *frame = ((struct source_slot *)source(p, table))->frame;
    return 0;
}
int gb_model_frame_bind(struct gb_model_pacing *p, uint32_t table, struct gb_pacing *registry,
                        struct gb_model_frame *frame)
{
    int r = owned(p);
    if (r || !frame || !frame->changed || !frame->cutoff || frame->owner)
        return r ? r : -EINVAL;
    if (p->stopping)
        return -ESHUTDOWN;
    if (p->registry != registry)
        return -EXDEV;
    if (table >= p->count)
        return -ENOENT;
    struct gb_pacing_source *s = source(p, table);
    struct source_slot *slot = (struct source_slot *)s;
    if (slot->frame)
        return -EBUSY;
    frame->owner = p;
    frame->source = s;
    slot->frame = frame;
    return 0;
}
int gb_model_frame_status(const struct gb_model_frame *frame)
{
    int r = owned(frame ? frame->owner : nullptr);
    if (r)
        return r;
    if (frame->owner->stopping)
        return -ESHUTDOWN;
    if (((struct source_slot *)frame->source)->frame != frame)
        return -ESTALE;
    struct gb_pacing_version version;
    r = gb_pacing_version(frame->source, &version);
    return r ? r : version.version <= *frame->cutoff ? 0 : -ESTALE;
}
int gb_model_frame_prepare(struct gb_model_frame *frame, struct gb_pacing_request *request,
                           struct gb_pacing_gate *gate)
{
    int r = owned(frame ? frame->owner : nullptr);
    if (r)
        return r;
    if (frame->owner->stopping)
        return -ESHUTDOWN;
    if (((struct source_slot *)frame->source)->frame != frame)
        return -ESTALE;
    return gb_pacing_begin_gated(frame->source, request, gate);
}
int gb_model_frame_begin(struct gb_model_frame *frame, struct gb_pacing_request *request)
{
    int r = gb_model_frame_status(frame);
    return r ? r : gb_pacing_begin(frame->source, request);
}
int gb_model_frame_take(struct gb_model_frame *frame, struct gb_pacing_request *request,
                        uint32_t budget, struct gb_pacing_grant *grant)
{
    int r = gb_model_frame_status(frame);
    if (r)
        return r;
    struct gb_pacing_version expected;
    r = gb_pacing_version(frame->source, &expected);
    if (r)
        return r;
    return gb_pacing_take(request, budget, expected, grant);
}
int gb_model_frame_release(struct gb_model_frame *frame)
{
    if (!frame)
        return -EINVAL;
    if (!frame->owner)
        return 0;
    struct gb_model_pacing *p = frame->owner;
    int r = owned(p);
    if (r)
        return r;
    struct gb_pacing_source *s = frame->source;
    struct source_slot *slot = (struct source_slot *)s;
    if (slot->frame != frame)
        return -ESTALE;
    if (s->request)
        return -EBUSY;
    slot->frame = nullptr;
    frame->source = nullptr;
    frame->owner = nullptr;
    finish_source(p, s);
    return 0;
}
int gb_model_pacing_stop(struct gb_model_pacing *p)
{
    if (!p)
        return 0;
    int r = owned(p);
    if (r)
        return r;
    p->stopping = true;
    return 0;
}
int gb_model_pacing_progress(struct gb_model_pacing *p, uint32_t budget)
{
    if (!p)
        return 0;
    int r = owned(p);
    if (r)
        return r;
    if (!p->stopping)
        return 0;
    for (uint32_t i = 0; i < budget && p->closing < p->count; ++i) {
        struct gb_pacing_source *s = source(p, p->closing++);
        if (gb_pacing_source_close(s))
            abort();
        struct gb_model_frame *frame = ((struct source_slot *)s)->frame;
        if (frame)
            frame->changed(frame);
        finish_source(p, s);
    }
    return p->closing != p->count;
}
bool gb_model_pacing_stopped(const struct gb_model_pacing *p)
{
    return !p || (!owned(p) && p->stopping && p->closing == p->count);
}
size_t gb_model_pacing_allocation(const struct gb_model_pacing *p)
{
    return p && !owned(p) ? p->allocation : 0;
}
int gb_model_pacing_destroy(struct gb_model_pacing **handle)
{
    if (!handle || !*handle)
        return handle ? 0 : -EINVAL;
    struct gb_model_pacing *p = *handle;
    int r = owned(p);
    if (r)
        return r;
    if (p->live || p->active)
        return -EBUSY;
    for (unsigned i = 0; i < 32; ++i)
        free(p->segments[i]);
    free(p->changes);
    free(p);
    *handle = nullptr;
    return 0;
}
