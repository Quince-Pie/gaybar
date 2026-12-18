#ifndef GAYBAR_BROKER_SERVICE_FRAME_PLANS_H
#define GAYBAR_BROKER_SERVICE_FRAME_PLANS_H
/* Persistent table plans. The snapshot adapter is retained only as an explicit
 * native experiment control; old module ABIs are rejected by the runtime. */
#include <stdbit.h>

static void frame_unqueue(struct frame_job *j)
{
    if (!j->queued)
        return;
    struct gb_services *s = j->cap->services;
    if (j->previous)
        j->previous->next = j->next;
    else
        s->frame_head = j->next;
    if (j->next)
        j->next->previous = j->previous;
    else
        s->frame_tail = j->previous;
    j->previous = j->next = nullptr;
    j->queued = false;
    --s->frame_queued;
}
static void frame_queue(struct frame_job *j)
{
    if (j->queued)
        return;
    struct gb_services *s = j->cap->services;
    j->previous = s->frame_tail;
    if (s->frame_tail)
        s->frame_tail->next = j;
    else
        s->frame_head = j;
    s->frame_tail = j;
    j->queued = true;
    ++s->frame_queued;
}
static int frame_allocate(struct frame_job *j, size_t bytes, void **out)
{
    size_t total;
    uint64_t accounted;
    if (ckd_add(&total, j->allocation, bytes) ||
        ckd_add(&accounted, j->cap->services->buffer_bytes, bytes))
        return -EOVERFLOW;
    if (total > j->budget)
        return -ENOSPC;
    void *p = malloc(bytes);
    if (!p)
        return -ENOMEM;
    j->allocation = total;
    if (total > j->peak)
        j->peak = total;
    j->cap->services->buffer_bytes = accounted;
    *out = p;
    return 0;
}
static int frame_buffer(struct frame_job *j, void *buffer, size_t *capacity, size_t need,
                        bool preserve, void **out)
{
    *out = buffer;
    if (need <= *capacity)
        return 0;
    void *next;
    int r = frame_allocate(j, need, &next);
    if (r)
        return r;
    if (preserve && *capacity)
        memcpy(next, buffer, *capacity);
    free(buffer);
    j->allocation -= *capacity;
    j->cap->services->buffer_bytes -= *capacity;
    *out = next;
    *capacity = need;
    return 0;
}
static int frame_new(struct frame_job *j, struct frame_entry **out)
{
    uint32_t i = j->free_head;
    if (i != none) {
        *out = frame_at(j, i);
        j->free_head = (*out)->free_next;
    } else {
        i = j->used;
        if (i == none)
            return -EOVERFLOW;
        unsigned segment = stdc_bit_width(i);
        if (!j->segments[segment]) {
            size_t bytes;
            if (ckd_mul(&bytes, (size_t)UINT32_C(1) << (segment ? segment - 1 : 0), sizeof(**out)))
                return -EOVERFLOW;
            void *memory;
            int r = frame_allocate(j, bytes, &memory);
            if (r)
                return r;
            j->segments[segment] = memory;
        }
        ++j->used;
        *out = frame_at(j, i);
    }
    **out = (struct frame_entry){.ordinal = i, .state = FP_NEW};
    return 0;
}
/* Indexed four-way heap. Keys travel with indices, avoiding four dependent
 * entry loads when choosing a child; entries retain their exact position. */
static void frame_heap_put(struct frame_job *j, uint32_t p, struct frame_deadline value)
{
    j->heap[p] = value;
    frame_at(j, value.entry)->position = p;
}
static void frame_heap_place(struct frame_job *j, uint32_t p, struct frame_deadline value)
{
    if (p && value.when < j->heap[(p - 1) / 4].when) {
        do {
            uint32_t parent = (p - 1) / 4;
            frame_heap_put(j, p, j->heap[parent]);
            p = parent;
        } while (p && value.when < j->heap[(p - 1) / 4].when);
    } else {
        while ((uint64_t)p * 4 + 1 < j->heap_count) {
            uint32_t base = p * 4 + 1, child = base;
            for (uint32_t n = 1; n < 4 && (uint64_t)base + n < j->heap_count; ++n)
                if (j->heap[base + n].when < j->heap[child].when)
                    child = base + n;
            if (value.when <= j->heap[child].when)
                break;
            frame_heap_put(j, p, j->heap[child]);
            p = child;
        }
    }
    frame_heap_put(j, p, value);
}
static void frame_heap_remove(struct frame_job *j, struct frame_entry *e)
{
    uint32_t p = e->position;
    struct frame_deadline last = j->heap[--j->heap_count];
    if (p != j->heap_count)
        frame_heap_place(j, p, last);
}
static void frame_error_remove(struct frame_job *j, struct frame_entry *e)
{
    if (e->error.previous != none)
        frame_at(j, e->error.previous)->error.next = e->error.next;
    else
        j->error_first = e->error.next;
    if (e->error.next != none)
        frame_at(j, e->error.next)->error.previous = e->error.previous;
    else
        j->error_last = e->error.previous;
}
static void frame_end_wait(struct frame_job *j, struct frame_entry *e)
{
    switch (frame_state(e)) {
    case FP_TIME:
        frame_heap_remove(j, e);
        break;
    case FP_PACING:
        if (gb_pacing_cancel(&e->pacing))
            abort();
        break;
    case FP_ERROR:
        frame_error_remove(j, e);
        break;
    default:
        break;
    }
    frame_state_set(e, FP_PREPARED);
}
static void frame_error(struct frame_job *j, struct frame_entry *e, int status)
{
    frame_end_wait(j, e);
    e->error.previous = j->error_last;
    e->error.next = none;
    e->error.status = status;
    if (j->error_last != none)
        frame_at(j, j->error_last)->error.next = e->ordinal;
    else
        j->error_first = e->ordinal;
    j->error_last = e->ordinal;
    frame_state_set(e, FP_ERROR);
    frame_queue(j);
}
static void frame_changed(struct gb_model_frame *reference)
{
    struct frame_entry *e = (struct frame_entry *)reference;
    struct frame_job *j = frame_owner(e);
    int r = gb_model_frame_status(reference);
    if (!r || j->phase == FP_CLOSE || frame_state(e) == FP_NEW)
        return;
    if (frame_state(e) == FP_SELECTED) {
        if (j->receiving && e->selected.operation == j->cap->operation)
            gb_put_u32(j->result + GB_FRAME_RESULT_HEADER +
                           (size_t)e->selected.index * GB_FRAME_RESULT_BYTES + 16,
                       (uint32_t)r);
    } else if (r != -ESTALE || j->receiving)
        frame_error(j, e, r);
}
static void frame_arm_entry(struct frame_job *j, struct frame_entry *e)
{
    frame_end_wait(j, e);
    if (!j->generation || !e->deadline) {
        e->pacing = (struct gb_pacing_request){.owner = e};
        int r = gb_model_frame_prepare(&e->model, &e->pacing, &j->gate);
        if (r)
            frame_error(j, e, r);
        else
            frame_state_set(e, FP_PACING);
    } else {
        frame_state_set(e, FP_TIME);
        frame_heap_place(j, j->heap_count++, (struct frame_deadline){e->deadline, e->ordinal});
    }
}
static void frame_free_entry(struct frame_job *j, struct frame_entry *e)
{
    bool fresh = frame_state(e) == FP_NEW;
    frame_end_wait(j, e);
    if (gb_model_frame_release(&e->model))
        abort();
    if (!fresh) {
        if (e->previous != none)
            frame_at(j, e->previous)->next = e->next;
        else
            j->first = e->next;
        if (e->next != none)
            frame_at(j, e->next)->previous = e->previous;
        else
            j->last = e->previous;
        --j->count;
    }
    e->state = FP_FREE;
    e->free_next = j->free_head;
    j->free_head = e->ordinal;
}
static void frame_release(struct capability *cap)
{
    struct frame_job *j = cap->frame;
    if (!j)
        return;
    if (j->queued || j->count || j->clock.queue || gb_pacing_gate_finish(&j->gate))
        abort();
    cap->services->buffer_bytes -= j->allocation;
    for (unsigned i = 0; i < 33; ++i)
        free(j->segments[i]);
    free(j->changes);
    free(j->heap);
    free(j->result);
    free(j);
}
static void frame_describe(const struct capability *cap, struct gb_service_grant *out)
{
    out->source = cap->services->clock_epoch;
    out->limit = out->result_limit = cap->frame->result_limit;
}
static void frame_result(const struct capability *cap, struct gb_service_result *out)
{
    out->source_id = cap->services->clock_epoch;
    if (!cap->status)
        out->bytes =
            (struct gb_bytes){cap->frame->result,
                              GB_FRAME_RESULT_HEADER + cap->frame->results * GB_FRAME_RESULT_BYTES};
}
int gb_services_grant_frame(struct gb_services *s, uint64_t owner, struct gb_pacing *registry,
                            struct gb_epoch_allocator *epochs,
                            const struct gb_frame_options *options, gb_capability *out)
{
    int r = owned(s);
    if (r || !owner || !registry || !epochs || !options || !out)
        return r ? r : -EINVAL;
    *out = 0;
    if (options->allocation_bytes < sizeof(struct frame_job) ||
        options->result_bytes < GB_FRAME_RESULT_HEADER)
        return -ENOSPC;
    if (s->pacing && s->pacing != registry)
        return -EXDEV;
    struct gb_pacing_publication probe = {};
    if ((r = gb_pacing_publication_init(&probe, registry)))
        return r;
    if (gb_pacing_publication_abort(&probe) || gb_pacing_publication_finish(&probe))
        abort();
    bool first = !s->clock;
    if ((r = ensure_clock(s, epochs, options->allocation_bytes - sizeof(struct frame_job))))
        return r;
    size_t budget = options->allocation_bytes - (first ? gb_clock_queue_allocation(s->clock) : 0);
    uint64_t bytes;
    if (ckd_add(&bytes, s->buffer_bytes, sizeof(struct frame_job)))
        return -EOVERFLOW;
    struct capability *cap;
    if ((r = allocate(s, owner, GB_CAP_FRAME, &cap)))
        return r;
    struct frame_job *j = calloc(1, sizeof(*j));
    if (!j) {
        (void)release(cap);
        return -ENOMEM;
    }
    *j = (struct frame_job){.cap = cap,
                            .allocation = sizeof(*j),
                            .peak = sizeof(*j),
                            .budget = budget,
                            .result_limit = options->result_bytes,
                            .phase = FP_WAIT,
                            .free_head = none,
                            .first = none,
                            .last = none,
                            .error_first = none,
                            .error_last = none};
    r = gb_pacing_gate_init(&j->gate, registry);
    if (r) {
        free(j);
        (void)release(cap);
        return r;
    }
    cap->frame = j;
    s->pacing = registry;
    s->buffer_bytes = bytes;
    *out = cap->handle;
    return 0;
}
static void frame_abort(struct frame_job *j, int status)
{
    if (!j->cap->status)
        j->cap->status = status;
    j->receiving = false;
    if (gb_pacing_gate_enable(&j->gate, false))
        abort();
    if (j->phase == FP_INPUT) {
        j->phase = FP_ROLLBACK;
        j->cursor = 0;
    }
    frame_queue(j);
}
static int frame_commit_input(struct frame_job *j)
{
    uint64_t bytes = GB_FRAME_RESULT_HEADER + (uint64_t)j->projected * GB_FRAME_RESULT_BYTES;
    if (bytes > j->result_limit)
        return -EMSGSIZE;
    void *memory;
    int r = frame_buffer(j, j->result, &j->result_capacity, (size_t)bytes, false, &memory);
    j->result = memory;
    size_t heap_bytes;
    uint32_t max = j->count > j->projected ? j->count : j->projected;
    if (!r && ckd_mul(&heap_bytes, max, sizeof(*j->heap)))
        r = -EOVERFLOW;
    if (!r) {
        r = frame_buffer(j, j->heap, &j->heap_capacity, heap_bytes, true, &memory);
        j->heap = memory;
    }
    if (r)
        return r;
    j->changed_generation = j->generation != j->input_generation;
    if (j->changed_generation) {
        if (j->clock.queue && gb_clock_queue_cancel(j->cap->services->clock, &j->clock))
            abort();
        j->sampled = false;
    }
    j->generation = j->input_generation;
    bool prune = j->replace && j->covered != j->count;
    j->phase = prune ? FP_PRUNE : j->drop_first != none ? FP_DROP : FP_APPLY;
    j->cursor = prune ? j->first : j->drop_first != none ? j->drop_first : 0;
    frame_queue(j);
    return 0;
}
/* Full replacement and deltas share admission, application and lifetime rules. */
static int frame_begin_update(struct gb_services *s, uint64_t owner, uint64_t operation,
                              struct gb_model_pacing *catalog,
                              const struct gb_frame_request *request, bool replace)
{
    if (!request || !catalog)
        return -EINVAL;
    struct capability *cap;
    int r = lookup(s, owner, request->capability, &cap);
    if (r || (r = admit(cap, GB_CAP_FRAME, operation)))
        return r;
    if (request->source != s->clock_epoch)
        return -ESTALE;
    if ((r = gb_model_pacing_authorize(catalog, s->pacing, owner)) ||
        (r = gb_clock_queue_validate(s->clock, request->generation)))
        return r;
    struct frame_job *j = cap->frame;
    if (j->catalog && j->catalog != catalog)
        return -EXDEV;
    size_t bytes;
    if (ckd_mul(&bytes, request->count, sizeof(*j->changes)))
        return -EOVERFLOW;
    void *memory;
    r = frame_buffer(j, j->changes, &j->change_capacity, bytes, false, &memory);
    j->changes = memory;
    if (r)
        return r;
    j->catalog = catalog;
    j->expected = request->count;
    j->received = j->results = j->copied = 0;
    j->covered = 0;
    j->drop_first = none;
    j->projected = replace ? 0 : j->count;
    j->input_generation = request->generation;
    j->replace = replace;
    j->phase = FP_INPUT;
    cap->phase = ACTIVE;
    cap->operation = operation;
    cap->observed = 0;
    cap->status = 0;
    cap->flags &= (uint16_t)~CANCELLED;
    ++s->operations;
    if (!request->count && (r = frame_commit_input(j)))
        frame_abort(j, r);
    return 0;
}
int gb_services_frame_begin(struct gb_services *s, uint64_t owner, uint64_t operation,
                            struct gb_model_pacing *catalog, const struct gb_frame_request *request)
{
    if (!request || request->update > GB_FRAME_PATCH)
        return -EINVAL;
    return frame_begin_update(s, owner, operation, catalog, request,
                              request->update == GB_FRAME_REPLACE);
}
int gb_services_frame_append(struct gb_services *s, uint64_t owner, gb_capability capability,
                             uint64_t operation, struct gb_bytes bytes)
{
    struct capability *cap;
    int r = lookup(s, owner, capability, &cap);
    if (r)
        return r;
    if (cap->kind != GB_CAP_FRAME)
        return -EPERM;
    if (cap->operation != operation)
        return -ESTALE;
    struct frame_job *j = cap->frame;
    if (cap->phase != ACTIVE || j->phase != FP_INPUT || revoked(cap))
        return -ECANCELED;
    if (!bytes.length || !bytes.data || bytes.length > GB_FRAME_TARGET_BYTES - j->copied)
        return -EINVAL;
    memcpy(j->fragment + j->copied, bytes.data, bytes.length);
    j->copied = (uint8_t)(j->copied + bytes.length);
    if (j->copied != GB_FRAME_TARGET_BYTES)
        return 0;
    struct gb_frame_target value;
    r = gb_frame_target_read(&value, j->fragment);
    bool drop = !r && value.deadline == frame_drop;
    struct gb_model_frame *reference = nullptr;
    if (!r)
        r = gb_model_frame_lookup(j->catalog, value.table, s->pacing, &reference);
    if (!r && reference && reference->cutoff != &j->cutoff)
        r = -EBUSY;
    struct frame_entry *e = (struct frame_entry *)reference;
    if (!r && e && (e->state & frame_proposed))
        r = -EEXIST;
    bool fresh = !e;
    if (!r && fresh) {
        r = frame_new(j, &e);
        if (!r) {
            e->model = (struct gb_model_frame){.changed = frame_changed, .cutoff = &j->cutoff};
            r = gb_model_frame_bind(j->catalog, value.table, s->pacing, &e->model);
            if (r)
                frame_free_entry(j, e);
            else
                e->table = value.table;
        }
    }
    if (r) {
        frame_abort(j, r);
        return -ECANCELED;
    }
    struct frame_change *change = &j->changes[j->received++];
    *change = (struct frame_change){.entry = e->ordinal,
                                    .tag = value.tag,
                                    .cookie = value.cookie,
                                    .deadline = value.deadline,
                                    .before = e->cookie};
    if (drop) {
        /* A DROP has no result cookie. Its private cookie word links only the
         * drops, so ordinary SET-only batches need no deletion pass. */
        change->cookie = j->drop_first;
        j->drop_first = j->received - 1;
    } else if (!fresh)
        ++j->covered;
    e->proposal = change;
    e->state |= frame_proposed;
    if (j->replace)
        j->projected += !drop;
    else if (fresh && !drop)
        ++j->projected;
    else if (!fresh && drop)
        --j->projected;
    j->copied = 0;
    if (j->received == j->expected && (r = frame_commit_input(j))) {
        frame_abort(j, r);
        return -ECANCELED;
    }
    return 0;
}
static int frame_cancel(struct capability *cap)
{
    cap->flags |= CANCELLED;
    frame_abort(cap->frame, -ECANCELED);
    return 0;
}
static int frame_revoke(struct capability *cap)
{
    struct frame_job *j = cap->frame;
    if (cap->phase == ACTIVE)
        return frame_cancel(cap);
    j->receiving = false;
    if (gb_pacing_gate_enable(&j->gate, false))
        abort();
    j->phase = FP_CLOSE;
    frame_queue(j);
    return 0;
}
static int frame_clock_ready(struct capability *cap, struct gb_clock_wait *wait,
                             const struct gb_clock_observation *observation, int status)
{
    struct frame_job *j = cap->frame;
    if (wait != &j->clock)
        return -EPROTO;
    if (j->changed_generation && j->phase >= FP_PRUNE && j->phase <= FP_REBASE)
        return 0;
    j->sample = *observation;
    j->sampled = true;
    j->clock_error = status;
    frame_queue(j);
    return 0;
}
static int frame_timer(struct frame_job *j)
{
    struct gb_clock_queue *clock = j->cap->services->clock;
    if (j->sampled && j->heap_count &&
        (j->clock_error || j->sample.generation != j->generation ||
         j->heap[0].when <= j->sample.realtime)) {
        struct frame_entry *e = frame_at(j, j->heap[0].entry);
        frame_end_wait(j, e);
        if (j->clock_error)
            frame_error(j, e, j->clock_error);
        else {
            e->pacing = (struct gb_pacing_request){.owner = e};
            int r = gb_model_frame_prepare(&e->model, &e->pacing, &j->gate);
            if (r)
                frame_error(j, e, r);
            else
                frame_state_set(e, FP_PACING);
        }
        frame_queue(j);
        return 1;
    }
    j->sampled = false;
    if (j->clock.queue && (!j->heap_count || j->clock.generation != j->generation ||
                           j->timer_deadline != j->heap[0].when)) {
        int r = gb_clock_queue_cancel(clock, &j->clock);
        if (r)
            return r;
    }
    if (j->heap_count && !j->clock.queue) {
        int r = gb_clock_queue_begin(clock, &j->clock, j->cap, j->generation, j->heap[0].when);
        if (r) {
            j->sampled = true;
            j->clock_error = r;
            frame_queue(j);
            return 1;
        }
        j->timer_deadline = j->heap[0].when;
    }
    return 0;
}
static void frame_select(struct frame_job *j, struct frame_entry *e, int status)
{
    frame_end_wait(j, e);
    uint32_t index = j->results++;
    const struct gb_frame_result_entry value = {e->table, e->tag, e->cookie, status};
    gb_frame_result_entry_write(
        j->result + GB_FRAME_RESULT_HEADER + (size_t)index * GB_FRAME_RESULT_BYTES, &value);
    e->selected.operation = j->cap->operation;
    e->selected.index = index;
    frame_state_set(e, FP_SELECTED);
}
static void frame_receive_end(struct frame_job *j)
{
    if (!j->count)
        j->catalog = nullptr;
    j->receiving = false;
    if (gb_pacing_gate_enable(&j->gate, false))
        abort();
    publish(j->cap);
}
static int frame_work(struct frame_job *j)
{
    struct capability *cap = j->cap;
    if (cap->phase == ACTIVE && revoked(cap) && !cap->status)
        frame_abort(j, -ECANCELED);
    switch (j->phase) {
    case FP_INPUT:
        return 0;
    case FP_ROLLBACK:
        if (j->cursor < j->received) {
            struct frame_change *c = &j->changes[j->cursor++];
            struct frame_entry *e = frame_at(j, c->entry);
            e->cookie = c->before;
            e->state &= (uint8_t)~frame_proposed;
            if (frame_state(e) == FP_NEW)
                frame_free_entry(j, e);
        } else
            j->phase = FP_WAIT;
        break;
    case FP_PRUNE:
        if (j->cursor != none) {
            struct frame_entry *e = frame_at(j, j->cursor);
            j->cursor = e->next;
            if (!(e->state & frame_proposed) || e->proposal->deadline == frame_drop) {
                if (e->state & frame_proposed)
                    e->proposal->entry = none;
                frame_free_entry(j, e);
            }
        } else {
            j->phase = j->drop_first != none ? FP_DROP : FP_APPLY;
            j->cursor = j->drop_first != none ? j->drop_first : 0;
        }
        break;
    case FP_DROP:
        if (j->cursor != none) {
            struct frame_change *c = &j->changes[j->cursor];
            j->cursor = (uint32_t)c->cookie;
            if (c->entry != none) {
                frame_free_entry(j, frame_at(j, c->entry));
                c->entry = none;
            }
        } else {
            j->phase = FP_APPLY;
            j->cursor = 0;
        }
        break;
    case FP_APPLY:
        if (j->cursor < j->received) {
            struct frame_change *c = &j->changes[j->cursor++];
            if (c->entry != none) {
                struct frame_entry *e = frame_at(j, c->entry);
                bool fresh = frame_state(e) == FP_NEW;
                bool arm = fresh || frame_state(e) == FP_SELECTED || frame_state(e) == FP_ERROR ||
                           e->deadline != c->deadline;
                if (fresh) {
                    e->previous = j->last;
                    e->next = none;
                    if (j->last != none)
                        frame_at(j, j->last)->next = e->ordinal;
                    else
                        j->first = e->ordinal;
                    j->last = e->ordinal;
                    ++j->count;
                    frame_state_set(e, FP_PREPARED);
                }
                e->state &= (uint8_t)~frame_proposed;
                e->cookie = c->cookie;
                e->tag = c->tag;
                if (arm)
                    frame_end_wait(j, e);
                e->deadline = c->deadline;
                if (arm && !j->changed_generation)
                    frame_arm_entry(j, e);
            }
        } else {
            j->phase = j->changed_generation ? FP_REBASE : FP_RECOVER;
            j->cursor = j->changed_generation ? j->first : j->error_first;
        }
        break;
    case FP_REBASE:
        if (j->cursor != none) {
            struct frame_entry *e = frame_at(j, j->cursor);
            j->cursor = e->next;
            if (frame_state(e) != FP_SELECTED)
                frame_arm_entry(j, e);
        } else {
            j->phase = FP_RECOVER;
            j->cursor = j->error_first;
        }
        break;
    case FP_RECOVER:
        if (j->cursor != none) {
            struct frame_entry *e = frame_at(j, j->cursor);
            j->cursor = e->error.next;
            if (e->error.status == -ESTALE)
                frame_arm_entry(j, e);
        } else {
            j->cutoff = cap->services->pacing->order;
            j->phase = FP_WAIT;
            j->receiving = !cap->status;
            j->changed_generation = false;
            if (gb_pacing_gate_enable(&j->gate, j->receiving))
                abort();
        }
        break;
    case FP_CLOSE:
        if (j->clock.queue && gb_clock_queue_cancel(cap->services->clock, &j->clock))
            abort();
        if (j->first != none)
            frame_free_entry(j, frame_at(j, j->first));
        else {
            j->catalog = nullptr;
            if (cap->phase == ACTIVE)
                frame_receive_end(j);
            else if (cap->phase == IDLE)
                return release(cap);
            return 0;
        }
        break;
    case FP_WAIT: {
        if (revoked(cap)) {
            j->phase = FP_CLOSE;
            break;
        }
        int r = frame_timer(j);
        if (r)
            return r < 0 ? r : 0;
        if (cap->phase != ACTIVE)
            return 0;
        if (cap->status) {
            frame_receive_end(j);
            return 0;
        }
        if (j->error_first != none) {
            struct frame_entry *e = frame_at(j, j->error_first);
            frame_select(j, e, e->error.status);
            break;
        }
        struct gb_pacing_request *request;
        r = gb_pacing_gate_inspect(&j->gate, 1, &request);
        if (r == -EINPROGRESS)
            break;
        if (r < 0)
            return r;
        if (r) {
            struct frame_entry *e = request->owner;
            struct gb_pacing_grant grant;
            r = gb_model_frame_take(&e->model, request, 1, &grant);
            if (r == 1) {
                frame_state_set(e, FP_PREPARED); /* take ended the request */
                frame_select(j, e, grant.status);
            } else if (r < 0 && r != -EINPROGRESS)
                frame_select(j, e, r);
            break;
        }
        if (!j->results)
            return 0;
        struct gb_clock_observation observation;
        r = gb_clock_queue_observe(cap->services->clock, &observation);
        if (r == -EINTR)
            break;
        if (r)
            cap->status = r;
        else {
            gb_clock_observation_write(j->result, &observation);
            gb_put_u32(j->result + GB_CLOCK_OBSERVATION_BYTES, j->results);
            gb_put_u32(j->result + GB_CLOCK_OBSERVATION_BYTES + 4, 0);
            cap->observed = observation.monotonic_after;
        }
        frame_receive_end(j);
        return 0;
    }
    }
    frame_queue(j);
    return 0;
}
static int frame_step(struct gb_services *s)
{
    if (gb_pacing_offers(s->pacing) && (!s->frame_head || s->frame_discover_turn)) {
        s->frame_discover_turn = false;
        struct gb_pacing_request *request;
        struct gb_pacing_grant offer;
        int r = gb_pacing_inspect(s->pacing, 1, &request, &offer);
        if (r <= 0)
            return r;
        struct frame_entry *e = request->owner;
        struct frame_job *j = frame_owner(e);
        if (j->cap->services != s || frame_state(e) != FP_PACING || &e->pacing != request)
            return -EPROTO;
        if (offer.status)
            frame_error(j, e, offer.status);
        else
            frame_queue(j);
        return 0;
    }
    s->frame_discover_turn = true;
    struct frame_job *j = s->frame_head;
    if (!j)
        return 0;
    frame_unqueue(j);
    return frame_work(j);
}
#endif
