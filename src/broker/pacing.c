#include "pacing.h"
#include <errno.h>
#include <stddef.h>
#include <stdlib.h>

/* Status/identity tests need no cold queue-link cache line on the supported
 * 64-bit Linux layouts. These are layout assertions, not throughput claims. */
static_assert(offsetof(struct gb_pacing_source, ready_last) + sizeof(void *) <= 64);
static_assert(offsetof(struct gb_pacing_output, probe_candidate) + sizeof(void *) <= 64);
static_assert(offsetof(struct gb_pacing_binding, output_next) + sizeof(void *) <= 64);

static thread_local unsigned char pacing_owner;
static int owned(const struct gb_pacing *r)
{
    return !r || !r->owner ? -EINVAL : r->owner == &pacing_owner ? 0 : -EXDEV;
}
static uint64_t current_version(const struct gb_pacing_source *s)
{
    if (!s->staged)
        return s->version;
    const struct gb_pacing_change *c = s->proposal;
    return c->publication->state == GB_PACING_COMMITTED ? c->publication->version : c->before;
}
#define QUEUE(name, type, queue, link, flag)                                                       \
    static void name##_remove(struct gb_pacing *r, struct type *v)                                 \
    {                                                                                              \
        if (!v->flag)                                                                              \
            return;                                                                                \
        if (v->link.previous)                                                                      \
            v->link.previous->link.next = v->link.next;                                            \
        else                                                                                       \
            r->queue.first = v->link.next;                                                         \
        if (v->link.next)                                                                          \
            v->link.next->link.previous = v->link.previous;                                        \
        else                                                                                       \
            r->queue.last = v->link.previous;                                                      \
        v->link.previous = v->link.next = nullptr;                                                 \
        v->flag = false;                                                                           \
    }                                                                                              \
    static void name##_add(struct gb_pacing *r, struct type *v)                                    \
    {                                                                                              \
        if (v->flag)                                                                               \
            return;                                                                                \
        v->link.previous = r->queue.last;                                                          \
        v->link.next = nullptr;                                                                    \
        if (r->queue.last)                                                                         \
            r->queue.last->link.next = v;                                                          \
        else                                                                                       \
            r->queue.first = v;                                                                    \
        r->queue.last = v;                                                                         \
        v->flag = true;                                                                            \
    }
QUEUE(source_work, gb_pacing_source, source_work, work, work_queued)
QUEUE(plain_ready, gb_pacing_source, ready, ready, ready_queued)
QUEUE(gate_ready, gb_pacing_gate, ready_gates, link, ready_queued)
QUEUE(output_work, gb_pacing_output, output_work, work, work_queued)
QUEUE(probe, gb_pacing_output, probes, probe, probe_queued)
#undef QUEUE

static void ready_add(struct gb_pacing *r, struct gb_pacing_source *s)
{
    if (s->ready_queued)
        return;
    struct gb_pacing_gate *g = s->request ? s->request->gate : nullptr;
    if (!g || s->closed) {
        plain_ready_add(r, s);
        return;
    }
    s->ready.previous = g->ready.last;
    if (g->ready.last)
        g->ready.last->ready.next = s;
    else
        g->ready.first = s;
    g->ready.last = s;
    s->ready_queued = true;
    if (g->enabled)
        gate_ready_add(r, g);
}
static void ready_remove(struct gb_pacing *r, struct gb_pacing_source *s)
{
    if (!s->ready_queued)
        return;
    struct gb_pacing_gate *g = s->request ? s->request->gate : nullptr;
    if (!g || s->closed) {
        plain_ready_remove(r, s);
        return;
    }
    if (s->ready.previous)
        s->ready.previous->ready.next = s->ready.next;
    else
        g->ready.first = s->ready.next;
    if (s->ready.next)
        s->ready.next->ready.previous = s->ready.previous;
    else
        g->ready.last = s->ready.previous;
    s->ready = (struct gb_pacing_source_link){};
    s->ready_queued = false;
    if (!g->ready.first)
        gate_ready_remove(r, g);
}

static bool eligible(const struct gb_pacing_binding *b)
{
    return !b->source->closed && !b->output->closed && b->output->available &&
           b->acknowledged == current_version(b->source) &&
           b->output->hint_order > b->source->consumed;
}
static bool needs_probe(const struct gb_pacing_binding *b)
{
    return b && !b->source->closed && b->source->request && !b->output->closed &&
           b->output->available && b->acknowledged == current_version(b->source) &&
           b->output->hint_order <= b->source->consumed;
}
static void remove_binding_ready(struct gb_pacing_binding *b)
{
    if (!b->ready_generation)
        return;
    struct gb_pacing_source *s = b->source;
    /* A claim invalidates the entire old list in O(1). Stale links must never
     * be followed: their former neighbors may already have been detached. */
    if (!s->closed && b->ready_generation == s->consumed) {
        if (b->ready_previous)
            b->ready_previous->ready_next = b->ready_next;
        else
            s->ready_first = b->ready_next;
        if (b->ready_next)
            b->ready_next->ready_previous = b->ready_previous;
        else
            s->ready_last = b->ready_previous;
    }
    b->ready_previous = b->ready_next = nullptr;
    b->ready_generation = 0;
    if (!s->ready_first && !(s->closed && s->request))
        ready_remove(s->registry, s);
}
static void refresh(struct gb_pacing_binding *b)
{
    struct gb_pacing_source *s = b->source;
    struct gb_pacing_output *o = b->output;
    if (eligible(b)) {
        if (b->ready_generation != s->consumed) {
            b->ready_previous = s->ready_last;
            b->ready_next = nullptr;
            if (s->ready_last)
                s->ready_last->ready_next = b;
            else
                s->ready_first = b;
            s->ready_last = b;
            b->ready_generation = s->consumed;
        }
        if (s->request)
            ready_add(s->registry, s);
    } else
        remove_binding_ready(b);
    if (needs_probe(b) && !o->probe_notified) {
        o->probe_candidate = b;
        probe_add(o->registry, o);
    }
}
static void scan_output(struct gb_pacing_output *o)
{
    if (o->closed || !o->first)
        return;
    if (o->work_queued)
        o->again = true;
    else {
        o->cursor = o->first;
        output_work_add(o->registry, o);
    }
}
int gb_pacing_init(struct gb_pacing *r, uint64_t epoch)
{
    if (!r || !epoch || r->owner)
        return -EINVAL;
    *r = (struct gb_pacing){.owner = &pacing_owner, .epoch = epoch};
    return 0;
}
int gb_pacing_finish(struct gb_pacing *r)
{
    int e = owned(r);
    if (e)
        return e;
    if (r->sources || r->outputs || r->publications || r->gates || r->source_work.first ||
        r->output_work.first || r->ready.first || r->ready_gates.first || r->probes.first)
        return -EBUSY;
    *r = (struct gb_pacing){};
    return 0;
}
int gb_pacing_source_init(struct gb_pacing_source *s, struct gb_pacing *r)
{
    int e = owned(r);
    if (e)
        return e;
    if (!s || s->registry)
        return -EINVAL;
    if (r->order == UINT64_MAX || r->sources == UINT64_MAX)
        return -EOVERFLOW;
    uint64_t id = ++r->order;
    *s = (struct gb_pacing_source){.registry = r, .identity = id, .version = id, .consumed = id};
    ++r->sources;
    return 0;
}
int gb_pacing_output_init(struct gb_pacing_output *o, struct gb_pacing *r)
{
    int e = owned(r);
    if (e)
        return e;
    if (!o || o->registry)
        return -EINVAL;
    if (r->order == UINT64_MAX || r->outputs == UINT64_MAX)
        return -EOVERFLOW;
    *o = (struct gb_pacing_output){.registry = r, .identity = ++r->order};
    ++r->outputs;
    return 0;
}
int gb_pacing_publish(struct gb_pacing *r, struct gb_pacing_source *const *sources, uint32_t count)
{
    int e = owned(r);
    if (e)
        return e;
    if (count && !sources)
        return -EINVAL;
    if (count && r->order == UINT64_MAX)
        return -EOVERFLOW;
    for (uint32_t i = 0; i < count; ++i) {
        if (!sources[i] || sources[i]->registry != r)
            return -EXDEV;
        if (sources[i]->closed)
            return -ESHUTDOWN;
        if (sources[i]->staged)
            return -EBUSY;
    }
    if (count) {
        uint64_t version = ++r->order;
        for (uint32_t i = 0; i < count; ++i)
            sources[i]->version = version;
    }
    return 0;
}
int gb_pacing_version(const struct gb_pacing_source *s, struct gb_pacing_version *out)
{
    int e = owned(s ? s->registry : nullptr);
    if (e)
        return e;
    if (!out)
        return -EINVAL;
    *out = (struct gb_pacing_version){s->registry->epoch, s->identity, current_version(s)};
    return 0;
}
int gb_pacing_publication_init(struct gb_pacing_publication *p, struct gb_pacing *r)
{
    int e = owned(r);
    if (e)
        return e;
    if (!p || p->registry)
        return -EINVAL;
    if (r->publications == UINT64_MAX)
        return -EOVERFLOW;
    *p = (struct gb_pacing_publication){.registry = r};
    ++r->publications;
    return 0;
}
int gb_pacing_stage(struct gb_pacing_source *s, struct gb_pacing_publication *p,
                    struct gb_pacing_change *c)
{
    int e = owned(s ? s->registry : nullptr);
    if (e)
        return e;
    if (!p || !c)
        return -EINVAL;
    if (p->registry != s->registry)
        return -EXDEV;
    if (c->thread && c->thread != &pacing_owner)
        return -EXDEV;
    if (c->source || s->staged)
        return -EBUSY;
    if (s->closed)
        return -ESHUTDOWN;
    if (p->state != GB_PACING_OPEN)
        return -ECANCELED;
    if (p->pending == UINT64_MAX)
        return -EOVERFLOW;
    if (!c->thread)
        c->thread = &pacing_owner;
    c->publication = p;
    c->source = s;
    c->before = s->version;
    s->proposal = c;
    s->staged = true;
    ++p->pending;
    return 0;
}
int gb_pacing_publication_commit(struct gb_pacing_publication *p)
{
    int e = owned(p ? p->registry : nullptr);
    if (e)
        return e;
    if (p->state == GB_PACING_ABORTED)
        return -ECANCELED;
    if (p->state == GB_PACING_COMMITTED)
        return -EALREADY;
    if (p->pending && p->registry->order == UINT64_MAX)
        return -EOVERFLOW;
    p->version = p->pending ? ++p->registry->order : p->registry->order;
    p->state = GB_PACING_COMMITTED;
    return 0;
}
int gb_pacing_publication_abort(struct gb_pacing_publication *p)
{
    int e = owned(p ? p->registry : nullptr);
    if (e)
        return e;
    if (p->state == GB_PACING_COMMITTED)
        return -EALREADY;
    p->state = GB_PACING_ABORTED;
    return 0;
}
int gb_pacing_change_finish(struct gb_pacing_change *c)
{
    if (!c)
        return -EINVAL;
    if (c->thread && c->thread != &pacing_owner)
        return -EXDEV;
    if (!c->source)
        return 0;
    int e = owned(c->publication->registry);
    if (e)
        return e;
    struct gb_pacing_source *s = c->source;
    if (!s->staged || s->proposal != c)
        return -ESTALE;
    if (c->publication->state == GB_PACING_OPEN)
        return -EBUSY;
    uint64_t value = current_version(s);
    s->staged = false;
    s->version = value;
    --c->publication->pending;
    c->source = nullptr;
    c->publication = nullptr;
    return 0;
}
int gb_pacing_publication_finish(struct gb_pacing_publication *p)
{
    int e = owned(p ? p->registry : nullptr);
    if (e)
        return e;
    if (p->pending || p->state == GB_PACING_OPEN)
        return -EBUSY;
    --p->registry->publications;
    *p = (struct gb_pacing_publication){};
    return 0;
}
int gb_pacing_bind(struct gb_pacing_binding *b, struct gb_pacing_source *s,
                   struct gb_pacing_output *o)
{
    int e = owned(s ? s->registry : nullptr);
    if (e)
        return e;
    if (!b || b->registry || !o)
        return -EINVAL;
    if (o->registry != s->registry)
        return -EXDEV;
    if (s->closed || o->closed)
        return -ESHUTDOWN;
    if (s->registry->order == UINT64_MAX)
        return -EOVERFLOW;
    *b = (struct gb_pacing_binding){.registry = s->registry,
                                    .identity = ++s->registry->order,
                                    .source = s,
                                    .output = o,
                                    .source_next = s->first,
                                    .output_next = o->first};
    if (s->first)
        s->first->source_previous = b;
    if (o->first)
        o->first->output_previous = b;
    s->first = o->first = b;
    return 0;
}
int gb_pacing_unbind(struct gb_pacing_binding *b)
{
    if (!b)
        return -EINVAL;
    if (!b->registry)
        return 0;
    int e = owned(b->registry);
    if (e)
        return e;
    struct gb_pacing_source *s = b->source;
    struct gb_pacing_output *o = b->output;
    remove_binding_ready(b);
    if (s->cursor == b)
        s->cursor = b->source_next;
    if (o->cursor == b)
        o->cursor = b->output_next;
    bool rescan = o->probe_candidate == b;
    if (rescan) {
        o->probe_candidate = nullptr;
    }
    if (b->source_previous)
        b->source_previous->source_next = b->source_next;
    else
        s->first = b->source_next;
    if (b->source_next)
        b->source_next->source_previous = b->source_previous;
    if (b->output_previous)
        b->output_previous->output_next = b->output_next;
    else
        o->first = b->output_next;
    if (b->output_next)
        b->output_next->output_previous = b->output_previous;
    *b = (struct gb_pacing_binding){};
    if (rescan)
        scan_output(o);
    return 0;
}
int gb_pacing_capture(const struct gb_pacing_binding *b, struct gb_pacing_capture *out)
{
    int e = owned(b ? b->registry : nullptr);
    if (e)
        return e;
    if (!out)
        return -EINVAL;
    *out = (struct gb_pacing_capture){
        {b->registry->epoch, b->source->identity, current_version(b->source)}, b->identity};
    return 0;
}
int gb_pacing_acknowledge(struct gb_pacing_binding *b, struct gb_pacing_capture capture)
{
    int e = owned(b ? b->registry : nullptr);
    if (e)
        return e;
    if (b->source->closed || b->output->closed)
        return -ESHUTDOWN;
    struct gb_pacing_version v = capture.model;
    if (capture.consumer != b->identity || v.epoch != b->registry->epoch ||
        v.source != b->source->identity || v.version != current_version(b->source))
        return -ESTALE;
    b->acknowledged = v.version;
    refresh(b);
    return 0;
}
int gb_pacing_output_update(struct gb_pacing_output *o, uint64_t frame, bool available)
{
    int e = owned(o ? o->registry : nullptr);
    if (e)
        return e;
    if (o->closed)
        return -ESHUTDOWN;
    if (frame < o->frame)
        return -ESTALE;
    if (frame == o->frame && available == o->available)
        return 0;
    if (frame != o->frame) {
        if (o->registry->order == UINT64_MAX)
            return -EOVERFLOW;
        o->hint_order = ++o->registry->order;
        o->frame = frame;
    }
    o->available = available;
    o->probe_notified = false;
    scan_output(o);
    return 0;
}
int gb_pacing_output_retry(struct gb_pacing_output *o)
{
    int e = owned(o ? o->registry : nullptr);
    if (e)
        return e;
    if (o->closed)
        return -ESHUTDOWN;
    o->probe_notified = false;
    scan_output(o);
    return 0;
}
int gb_pacing_gate_init(struct gb_pacing_gate *g, struct gb_pacing *r)
{
    int e = owned(r);
    if (e || !g || g->registry)
        return e ? e : -EINVAL;
    if (r->gates == UINT64_MAX)
        return -EOVERFLOW;
    *g = (struct gb_pacing_gate){.registry = r};
    ++r->gates;
    return 0;
}
int gb_pacing_gate_enable(struct gb_pacing_gate *g, bool enabled)
{
    int e = owned(g ? g->registry : nullptr);
    if (e)
        return e;
    g->enabled = enabled;
    if (enabled && g->ready.first)
        gate_ready_add(g->registry, g);
    else
        gate_ready_remove(g->registry, g);
    return 0;
}
int gb_pacing_gate_finish(struct gb_pacing_gate *g)
{
    int e = owned(g ? g->registry : nullptr);
    if (e)
        return e;
    if (g->requests || g->ready.first)
        return -EBUSY;
    gate_ready_remove(g->registry, g);
    --g->registry->gates;
    *g = (struct gb_pacing_gate){};
    return 0;
}
int gb_pacing_begin_gated(struct gb_pacing_source *s, struct gb_pacing_request *q,
                          struct gb_pacing_gate *g)
{
    int e = owned(s ? s->registry : nullptr);
    if (e)
        return e;
    if (!q)
        return -EINVAL;
    if (q->thread && q->thread != &pacing_owner)
        return -EXDEV;
    if (q->source)
        return -EINVAL;
    if (s->closed)
        return -ESHUTDOWN;
    if (s->request)
        return -EBUSY;
    if (g && g->registry != s->registry)
        return -EXDEV;
    if (g && g->requests == UINT64_MAX)
        return -EOVERFLOW;
    if (!q->thread)
        q->thread = &pacing_owner;
    q->registry = s->registry;
    q->source = s;
    q->gate = g;
    if (g)
        ++g->requests;
    s->request = q;
    if (s->ready_first)
        ready_add(s->registry, s);
    s->cursor = s->first;
    if (s->cursor)
        source_work_add(s->registry, s);
    return 0;
}
int gb_pacing_begin(struct gb_pacing_source *s, struct gb_pacing_request *q)
{
    return gb_pacing_begin_gated(s, q, nullptr);
}
int gb_pacing_cancel(struct gb_pacing_request *q)
{
    if (!q)
        return -EINVAL;
    if (q->thread && q->thread != &pacing_owner)
        return -EXDEV;
    if (!q->source)
        return 0;
    int e = owned(q->registry);
    if (e)
        return e;
    struct gb_pacing_source *s = q->source;
    if (s->request != q)
        return -ESTALE;
    ready_remove(q->registry, s);
    if (q->gate)
        --q->gate->requests;
    q->gate = nullptr;
    s->request = nullptr;
    s->cursor = nullptr;
    source_work_remove(q->registry, s);
    q->source = nullptr;
    q->registry = nullptr;
    return 0;
}
int gb_pacing_progress(struct gb_pacing *r, uint32_t budget)
{
    int e = owned(r);
    if (e)
        return e;
    if (!budget)
        return -EINVAL;
    bool worked = false;
    while (budget-- && (r->source_work.first || r->output_work.first)) {
        worked = true;
        if (r->output_work.first && (!r->source_work.first || r->output_turn)) {
            struct gb_pacing_output *o = r->output_work.first;
            if (o->cursor) {
                struct gb_pacing_binding *b = o->cursor;
                o->cursor = b->output_next;
                refresh(b);
            }
            output_work_remove(r, o);
            if (!o->cursor && o->again) {
                o->again = false;
                o->cursor = o->first;
            }
            if (o->cursor)
                output_work_add(r, o);
            r->output_turn = false;
        } else {
            struct gb_pacing_source *s = r->source_work.first;
            if (s->cursor && s->request && !s->closed) {
                struct gb_pacing_binding *b = s->cursor;
                s->cursor = b->source_next;
                refresh(b);
            } else
                s->cursor = nullptr;
            source_work_remove(r, s);
            if (s->cursor)
                source_work_add(r, s);
            r->output_turn = true;
        }
    }
    return worked;
}
static int ready_source(struct gb_pacing *r, uint32_t budget, struct gb_pacing_source **out)
{
    while (budget-- && (r->ready.first || r->ready_gates.first)) {
        struct gb_pacing_source *s;
        if (r->ready_gates.first && (!r->ready.first || r->gate_turn)) {
            struct gb_pacing_gate *g = r->ready_gates.first;
            s = g->ready.first;
            if (!s || !g->enabled)
                abort();
            gate_ready_remove(r, g);
            gate_ready_add(r, g);
            r->gate_turn = false;
        } else {
            s = r->ready.first;
            r->gate_turn = true;
        }
        if (!s->request)
            abort();
        struct gb_pacing_binding *b = s->ready_first;
        if (!s->closed && (!b || !eligible(b))) {
            if (b)
                remove_binding_ready(b);
            else
                ready_remove(r, s);
            if (s->ready_queued) {
                ready_remove(r, s);
                ready_add(r, s);
            }
            continue;
        }
        *out = s;
        return 1;
    }
    return 0;
}
static struct gb_pacing_grant describe_source(const struct gb_pacing_source *s)
{
    struct gb_pacing_grant value = {.model = {s->registry->epoch, s->identity, current_version(s)}};
    if (s->closed)
        value.status = -ESHUTDOWN;
    else {
        value.output = s->ready_first->output->identity;
        value.frame = s->ready_first->output->frame;
    }
    return value;
}
int gb_pacing_gate_inspect(struct gb_pacing_gate *g, uint32_t budget,
                           struct gb_pacing_request **out)
{
    int e = owned(g ? g->registry : nullptr);
    if (e || !budget || !out)
        return e ? e : -EINVAL;
    if (!g->enabled)
        return 0;
    while (budget-- && g->ready.first) {
        struct gb_pacing_source *s = g->ready.first;
        struct gb_pacing_binding *b = s->ready_first;
        if (b && eligible(b)) {
            *out = s->request;
            return 1;
        }
        if (b)
            remove_binding_ready(b);
        else
            ready_remove(g->registry, s);
        if (s->ready_queued) {
            ready_remove(g->registry, s);
            ready_add(g->registry, s);
        }
    }
    return g->ready.first ? -EINPROGRESS : 0;
}
static int claim_source(struct gb_pacing_source *s, struct gb_pacing_grant *grant)
{
    struct gb_pacing *r = s->registry;
    struct gb_pacing_grant value = describe_source(s);
    if (!s->closed) {
        if (r->order == UINT64_MAX)
            return -EOVERFLOW;
        value.sequence = ++r->order;
        s->consumed = value.sequence;
        s->ready_first = s->ready_last = nullptr;
    }
    struct gb_pacing_request *q = s->request;
    ready_remove(r, s);
    if (q->gate)
        --q->gate->requests;
    q->gate = nullptr;
    s->request = nullptr;
    s->cursor = nullptr;
    source_work_remove(r, s);
    q->registry = nullptr;
    q->source = nullptr;
    *grant = value;
    return 1;
}
int gb_pacing_next(struct gb_pacing *r, uint32_t budget, struct gb_pacing_request **out,
                   struct gb_pacing_grant *grant)
{
    int e = owned(r);
    if (e || !budget || !out || !grant)
        return e ? e : -EINVAL;
    struct gb_pacing_source *s;
    int result = ready_source(r, budget, &s);
    if (result != 1)
        return result;
    struct gb_pacing_request *q = s->request;
    result = claim_source(s, grant);
    if (result == 1)
        *out = q;
    return result;
}
int gb_pacing_inspect(struct gb_pacing *r, uint32_t budget, struct gb_pacing_request **out,
                      struct gb_pacing_grant *grant)
{
    int e = owned(r);
    if (e || !budget || !out || !grant)
        return e ? e : -EINVAL;
    struct gb_pacing_source *s;
    int result = ready_source(r, budget, &s);
    if (result == 1) {
        *out = s->request;
        *grant = describe_source(s);
        ready_remove(r, s);
        ready_add(r, s);
    }
    return result;
}
int gb_pacing_take(struct gb_pacing_request *q, uint32_t budget, struct gb_pacing_version expected,
                   struct gb_pacing_grant *grant)
{
    if (!q || !budget || !grant)
        return -EINVAL;
    if (q->thread && q->thread != &pacing_owner)
        return -EXDEV;
    if (!q->source)
        return -ENOENT;
    int e = owned(q->registry);
    if (e)
        return e;
    struct gb_pacing_source *s = q->source;
    if (s->request != q || expected.epoch != q->registry->epoch || expected.source != s->identity ||
        expected.version != current_version(s))
        return -ESTALE;
    if (!s->closed && q->gate && !q->gate->enabled)
        return 0;
    while (budget-- && !s->closed && s->ready_first && !eligible(s->ready_first))
        remove_binding_ready(s->ready_first);
    if (!s->closed && (!s->ready_first || !eligible(s->ready_first)))
        return s->work_queued || s->ready_first ? -EINPROGRESS : 0;
    return claim_source(s, grant);
}
int gb_pacing_probe(struct gb_pacing *r, uint32_t budget, struct gb_pacing_output **out)
{
    int e = owned(r);
    if (e)
        return e;
    if (!budget || !out)
        return -EINVAL;
    while (budget-- && r->probes.first) {
        struct gb_pacing_output *o = r->probes.first;
        probe_remove(r, o);
        struct gb_pacing_binding *b = o->probe_candidate;
        if (!o->probe_notified && needs_probe(b)) {
            o->probe_notified = true;
            *out = o;
            return 1;
        }
        if (!o->probe_notified) {
            o->probe_candidate = nullptr;
            scan_output(o);
        }
    }
    return 0;
}
int gb_pacing_probe_validate(struct gb_pacing_output *o)
{
    int e = owned(o ? o->registry : nullptr);
    if (e)
        return e;
    if (!o->probe_notified)
        return 0;
    if (needs_probe(o->probe_candidate))
        return 1;
    o->probe_notified = false;
    o->probe_candidate = nullptr;
    scan_output(o);
    return 0;
}
bool gb_pacing_runnable(const struct gb_pacing *r)
{
    return !owned(r) && (r->source_work.first || r->output_work.first || r->ready.first ||
                         r->ready_gates.first || r->probes.first);
}
bool gb_pacing_offers(const struct gb_pacing *r)
{
    return !owned(r) && (r->ready.first || r->ready_gates.first);
}
int gb_pacing_source_close(struct gb_pacing_source *s)
{
    int e = owned(s ? s->registry : nullptr);
    if (e)
        return e;
    ready_remove(s->registry, s);
    s->closed = true;
    if (s->staged && s->proposal->publication->state == GB_PACING_OPEN)
        s->proposal->publication->state = GB_PACING_ABORTED;
    s->ready_first = s->ready_last = s->cursor = nullptr;
    source_work_remove(s->registry, s);
    if (s->request)
        ready_add(s->registry, s);
    else
        ready_remove(s->registry, s);
    return 0;
}
int gb_pacing_output_close(struct gb_pacing_output *o)
{
    int e = owned(o ? o->registry : nullptr);
    if (e)
        return e;
    o->closed = true;
    o->available = false;
    o->cursor = o->probe_candidate = nullptr;
    o->again = o->probe_notified = false;
    output_work_remove(o->registry, o);
    probe_remove(o->registry, o);
    return 0;
}
int gb_pacing_source_finish(struct gb_pacing_source *s)
{
    int e = owned(s ? s->registry : nullptr);
    if (e)
        return e;
    if (!s->closed || s->first || s->request || s->work_queued || s->ready_queued || s->staged)
        return -EBUSY;
    --s->registry->sources;
    *s = (struct gb_pacing_source){};
    return 0;
}
int gb_pacing_output_finish(struct gb_pacing_output *o)
{
    int e = owned(o ? o->registry : nullptr);
    if (e)
        return e;
    if (!o->closed || o->first || o->work_queued || o->probe_queued)
        return -EBUSY;
    --o->registry->outputs;
    *o = (struct gb_pacing_output){};
    return 0;
}
