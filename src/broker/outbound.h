#ifndef GAYBAR_BROKER_OUTBOUND_H
#define GAYBAR_BROKER_OUTBOUND_H
enum : uint32_t { GB_PROVIDER_SMALL_INPUT = 512 };

static bool outbound_holds_input(const struct gb_provider *p)
{
    return p->outbound.run.phase != OUT_NONE && !p->outbound.run.source_done;
}
static bool carries_events(enum gb_provider_call call)
{
    return call == GB_PROVIDER_EVENTS || call == GB_PROVIDER_STEP;
}
static void outbound_cancel(struct gb_provider *p)
{
    struct outbound *out = &p->outbound;
    if (out->run.phase == OUT_NONE || out->run.phase >= OUT_DETACH)
        return;
    if (out->input) {
        int result = gb_worker_input_discard(out->input);
        if (result < 0)
            abort(); /* An unsubmitted encoder cannot hold a kernel input lease. */
    }
    out->run = (struct outbound_run){};
    p->reserved = 0;
    if (p->transaction.phase == TX_NONE)
        p->busy = false;
}
static void outbound_source_done(struct gb_provider *p)
{
    struct outbound_run *run = &p->outbound.run;
    if (run->phase < OUT_DETACH)
        outbound_cancel(p);
    else {
        run->source_done = true;
        run->restore = (struct gb_bytes){};
        if (run->phase == OUT_WAIT)
            run->phase = OUT_ACK;
    }
    if (p->control_sequence == p->sequence && p->control_status == -EINPROGRESS &&
        p->control_pending) {
        p->control_status = p->control_pending;
        p->control_pending = 0;
    }
}
static int invoke(struct gb_provider *p, enum gb_provider_call call, struct gb_bytes state)
{
    if (p->outbound.run.phase != OUT_NONE || p->busy)
        return -EBUSY;
    if (state.length && !state.data)
        return -EINVAL;
    if (call == GB_PROVIDER_RESTORE &&
        !gb_provider_restore_fits(state.length, p->limits.wasm.max_input_bytes))
        return -EMSGSIZE;
    uint64_t now, end, sequence;
    int result = gb_sys_monotonic(&now);
    if (result < 0 || ckd_add(&end, now, p->limits.call_timeout_ns))
        return result < 0 ? result : -EOVERFLOW;
    result = gb_worker_input_sequence(p->worker, &sequence);
    if (result < 0)
        return result;
    bool continuation = call == GB_PROVIDER_EVENTS && p->continuation;
    if (p->compute && call != GB_PROVIDER_SHUTDOWN) {
        result = gb_worker_cpu_time(p->worker, &p->compute->start_cpu);
        if (result)
            return fail_provider(p, result);
        p->compute->start_wall = now;
        p->compute->offered = call == GB_PROVIDER_STEP ? (p->compute->estimate < p->compute->ceiling
                                                              ? p->compute->estimate
                                                              : p->compute->ceiling)
                                                       : 0;
    }
    bool reserve_credit = continuation && p->continuation_credit;
    uint32_t continuation_events =
        p->continuation_credit && p->queued == p->limits.pending_events ? 1u : 0u;
    p->outbound.run = (struct outbound_run){
        .restore = state,
        .phase = OUT_SELECT,
        .remaining = call == GB_PROVIDER_INIT ? p->grant_count
                     : carries_events(call)   ? (continuation ? continuation_events : p->queued)
                                              : 0,
        .length = GB_PROVIDER_HEADER + GB_PROVIDER_LIMITS_RECORD,
        .metadata_length = GB_PROVIDER_HEADER + GB_PROVIDER_LIMITS_RECORD,
        .count = 1,
        .next_event = continuation && !continuation_events ? none : p->head};
    p->call = call;
    p->sequence = sequence;
    p->deadline = end;
    p->busy = true;
    if (reserve_credit) {
        /* Preserve the promised credit across suspended input construction.
         * If the queue was full, the captured first event supplies its slot;
         * otherwise later arrivals cannot consume the last free slot. */
        p->reserved = 1;
        credit_decreased(p);
    }
    if (call == GB_PROVIDER_INIT || call == GB_PROVIDER_QUIESCE || carries_events(call))
        p->more = p->continuation = p->continuation_credit = false;
    return 0;
}
static int outbound_flush_metadata(struct outbound *out)
{
    struct outbound_run *run = &out->run;
    uint32_t bytes = run->metadata_used - run->metadata_start;
    if (!bytes)
        return 0;
    int result = gb_worker_input_append(out->input, out->metadata + run->metadata_start, bytes);
    if (!result)
        run->metadata_start = run->metadata_used;
    return result;
}
static int outbound_body(struct outbound *out, struct gb_bytes bytes, uint32_t *credit)
{
    if (!bytes.length)
        return 0;
    if (bytes.length <= GB_PROVIDER_SMALL_INPUT) {
        if (bytes.length <= *credit) {
            memcpy(out->metadata + out->run.metadata_used, bytes.data, bytes.length);
            out->run.metadata_used += bytes.length;
            *credit -= bytes.length;
            return 0;
        }
        out->run.copy = bytes;
        out->run.copied = 0;
        out->run.phase = OUT_COPY;
        return 0;
    }
    int result = outbound_flush_metadata(out);
    return result < 0 ? result : gb_worker_input_append(out->input, bytes.data, bytes.length);
}
static void outbound_size_body(struct outbound_run *run, uint32_t length)
{
    if (length <= GB_PROVIDER_SMALL_INPUT)
        run->metadata_length += length;
    else
        ++run->borrowed;
}
static int outbound_select(struct gb_provider *p)
{
    struct outbound_run *run = &p->outbound.run;
    if (p->call == GB_PROVIDER_INIT && run->remaining) {
        const struct grant *grant = &p->grants[run->cursor++];
        run->length += 48 + grant->name.length; /* Checked once at attach. */
        run->metadata_length += 48;
        outbound_size_body(run, grant->name.length);
        ++run->count;
        --run->remaining;
        return 0;
    }
    if (carries_events(p->call) && run->remaining) {
        const struct event *event = &p->events[run->next_event];
        uint32_t overhead = 8 + GB_PROVIDER_HEADER + GB_RECORD_HEADER;
        if (p->call == GB_PROVIDER_STEP ||
            (p->compute && p->limits.wasm.max_output_bytes >= overhead + GB_COMPUTE_REPORT_RECORD +
                                                                  GB_RECORD_HEADER +
                                                                  GB_ACTION_RESULT_BYTES))
            overhead += GB_COMPUTE_REPORT_RECORD;
        uint32_t action_results = p->limits.wasm.max_output_bytes > overhead
                                      ? (p->limits.wasm.max_output_bytes - overhead) /
                                            (GB_RECORD_HEADER + GB_ACTION_RESULT_BYTES)
                                      : 0;
        if (event->length <= p->limits.wasm.max_input_bytes - run->length &&
            (!event->action || run->actions < action_results)) {
            run->length += event->length;
            run->metadata_length += event->action ? GB_RECORD_HEADER
                                    : event->service
                                        ? event->result.kind == GB_CAP_TIMER ? 36u : 48u
                                        : event->length;
            if (event->action)
                outbound_size_body(run, p->actions[event->action_index].image.length);
            else if (event->service && event->result.kind != GB_CAP_TIMER)
                outbound_size_body(run, event->result.bytes.length);
            run->acknowledgments += event->service;
            run->next_event = event->next;
            ++run->count;
            ++run->events;
            run->actions += event->action;
            --run->remaining;
            return 0;
        }
        run->remaining = 0;
    }
    /* The batch captured its prefix at invoke. A completion appended afterward
     * belongs to a later call, including when this is a metadata-only MORE turn. */
    if (carries_events(p->call) && !run->events && run->next_event != none)
        return -EMSGSIZE;
    if (p->call == GB_PROVIDER_INIT) {
        run->length += GB_RECORD_HEADER + p->config.length;
        run->metadata_length += GB_RECORD_HEADER;
        outbound_size_body(run, p->config.length);
        ++run->count;
    } else if (p->call == GB_PROVIDER_RESTORE) {
        run->length += GB_RECORD_HEADER + run->restore.length;
        run->metadata_length += GB_RECORD_HEADER;
        outbound_size_body(run, run->restore.length);
        ++run->count;
    }
    run->request_credits =
        p->call == GB_PROVIDER_SAVE || p->call == GB_PROVIDER_SHUTDOWN
            ? 0
            : p->limits.pending_events - p->queued - init_credit(p) + run->events;
    p->reserved = run->request_credits;
    credit_decreased(p);
    run->cursor = 0;
    run->phase = OUT_ALLOCATE;
    return 0;
}
static int outbound_encode(struct gb_provider *p, uint32_t *credit)
{
    struct outbound *out = &p->outbound;
    struct outbound_run *run = &out->run;
    if (run->cursor == run->count) {
        if (run->metadata_used != run->metadata_length)
            abort();
        int result = outbound_flush_metadata(out);
        if (!result)
            run->phase = OUT_SUBMIT;
        return result;
    }
    uint8_t *target = out->metadata + run->metadata_used;
    struct gb_bytes body = {};
    if (!run->cursor) {
        uint8_t *payload = record_write(target, GB_EVENT_LIMITS,
                                        p->call == GB_PROVIDER_STEP ? p->compute->offered : 0,
                                        GB_PROVIDER_LIMITS_BYTES);
        gb_put_u32(payload, p->limits.wasm.max_input_bytes);
        gb_put_u32(payload + 4, p->limits.wasm.max_output_bytes);
        gb_put_u32(payload + 8, run->request_credits);
        run->metadata_used += GB_PROVIDER_LIMITS_RECORD;
    } else if (p->call == GB_PROVIDER_INIT) {
        if (run->cursor <= p->grant_count) {
            const struct grant *grant = &p->grants[run->cursor - 1];
            uint8_t *payload = record_write(target, GB_EVENT_GRANT, 0, 32 + grant->name.length);
            gb_put_u64(payload, grant->service.capability);
            gb_put_u64(payload + 8, grant->service.source);
            gb_put_u32(payload + 16, grant->service.kind);
            gb_put_u32(payload + 20, grant->name.length);
            gb_put_u64(payload + 24, grant->service.limit);
            run->metadata_used += 48;
            body = grant->name;
        } else {
            (void)record_write(target, GB_EVENT_CONFIG, 0, p->config.length);
            run->metadata_used += GB_RECORD_HEADER;
            body = p->config;
        }
    } else if (p->call == GB_PROVIDER_RESTORE) {
        (void)record_write(target, GB_COMMAND_STATE, 0, run->restore.length);
        run->metadata_used += GB_RECORD_HEADER;
        body = run->restore;
    } else if (carries_events(p->call)) {
        const struct event *event = &p->events[run->next_event];
        if (event->action) {
            uint32_t index = event->action_index;
            body = p->actions[index].image;
            (void)record_write(target, GB_EVENT_ACTION, action_operation(p, index), body.length);
            run->metadata_used += GB_RECORD_HEADER;
        } else if (event->service) {
            const struct gb_service_result *result = &event->result;
            uint8_t *payload =
                record_write(target, gb_capability_event(result->kind), result->operation,
                             result->kind == GB_CAP_TIMER ? 20 : 32 + result->bytes.length);
            gb_put_u64(payload, result->capability);
            if (result->kind != GB_CAP_TIMER) {
                gb_put_u64(payload + 8, result->source_id);
                gb_put_u64(payload + 16, result->observed_ns);
                gb_put_u32(payload + 24, (uint32_t)result->status);
                gb_put_u32(payload + 28, result->bytes.length);
                run->metadata_used += 48;
                body = result->bytes;
            } else {
                gb_put_u64(payload + 8, result->observed_ns);
                gb_put_u32(payload + 16, (uint32_t)result->status);
                run->metadata_used += 36;
            }
            out->acks[run->acknowledgments++] =
                (struct input_ack){result->capability, result->operation};
        } else {
            memcpy(target, event->encoded, event->length);
            run->metadata_used += event->length;
        }
        run->next_event = event->next;
    } else
        return -EPROTO;
    ++run->cursor;
    return outbound_body(out, body, credit);
}
/* Large payloads are borrowed; small bodies join adjacent metadata under the
 * byte budget. Selected result leases remain retained until source-done. */
static int outbound_progress(struct gb_provider *p)
{
    struct outbound *out = &p->outbound;
    struct outbound_run *run = &out->run;
    uint32_t credit = provider_turn_bytes;
    for (uint32_t step = 0; step < provider_turn_steps && run->phase != OUT_NONE; ++step) {
        int result = 0;
        switch (run->phase) {
        case OUT_SELECT:
            result = outbound_select(p);
            break;
        case OUT_ALLOCATE: {
            if (run->metadata_length > out->metadata_capacity) {
                size_t size;
                if (ckd_add(&size, run->metadata_length, GB_WORKER_HEADER_BYTES))
                    return -EOVERFLOW;
                uint8_t *allocation = malloc(size);
                if (!allocation)
                    return -ENOMEM;
                if (out->metadata)
                    free(out->metadata - GB_WORKER_HEADER_BYTES);
                out->metadata = allocation + GB_WORKER_HEADER_BYTES;
                out->metadata_capacity = run->metadata_length;
            }
            void *array = out->acks;
            result = reserve(&array, &out->ack_capacity, run->acknowledgments, sizeof(*out->acks));
            if (result < 0)
                break;
            out->acks = array;
            uint32_t capacity;
            if (ckd_mul(&capacity, run->borrowed, 2) || ckd_add(&capacity, capacity, 1))
                return -EOVERFLOW;
            uint64_t sequence;
            result =
                gb_worker_input_prepare(&out->input, p->worker, capacity, p->deadline, &sequence);
            if (result < 0)
                break;
            if (sequence != p->sequence)
                return -ESTALE;
            result = gb_worker_input_frame(out->input, out->metadata - GB_WORKER_HEADER_BYTES,
                                           (size_t)out->metadata_capacity + GB_WORKER_HEADER_BYTES);
            if (result < 0)
                break;
            struct gb_provider_header header = {p->call, run->length, run->count, p->epoch,
                                                sequence};
            gb_provider_header_write(out->metadata, &header);
            run->metadata_used = GB_PROVIDER_HEADER;
            run->metadata_start = run->acknowledgments = run->acknowledged = 0;
            run->next_event = p->head;
            run->phase = OUT_ENCODE;
            break;
        }
        case OUT_ENCODE:
            result = outbound_encode(p, &credit);
            break;
        case OUT_COPY: {
            uint32_t n = run->copy.length - run->copied;
            if (n > credit)
                n = credit;
            if (!n)
                return 0;
            memcpy(out->metadata + run->metadata_used, run->copy.data + run->copied, n);
            run->metadata_used += n;
            run->copied += n;
            credit -= n;
            if (run->copied < run->copy.length)
                return 0;
            run->copy = (struct gb_bytes){};
            run->phase = OUT_ENCODE;
            break;
        }
        case OUT_SUBMIT:
            result = gb_worker_input_commit(out->input);
            if (result < 0)
                break;
            run->cursor = 0;
            if (carries_events(p->call)) {
                p->events_started = true;
                run->phase = OUT_DETACH;
            } else
                run->phase = OUT_WAIT;
            break;
        case OUT_DETACH:
            if (run->events) {
                result = event_pop(p, false);
                --run->events;
            } else
                run->phase = run->source_done ? OUT_ACK : OUT_WAIT;
            break;
        case OUT_WAIT:
            return 0;
        case OUT_ACK:
            if (run->acknowledged < run->acknowledgments) {
                const struct input_ack *ack = &out->acks[run->acknowledged++];
                result = gb_services_ack(p->services, p->epoch, ack->capability, ack->operation);
            } else {
                *run = (struct outbound_run){};
                if (p->transaction.phase == TX_NONE)
                    p->busy = false;
                return 1;
            }
            break;
        case OUT_NONE:
            break;
        }
        if (result < 0)
            return result;
    }
    return 0;
}
#endif
