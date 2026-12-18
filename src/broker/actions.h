#ifndef GAYBAR_BROKER_ACTIONS_H
#define GAYBAR_BROKER_ACTIONS_H
/* Private controller implementation. Slots carry immutable source loans until
 * terminal completion. Generation/slot handles permit O(1) reply attribution;
 * the provider epoch separately prevents cross-instance authority. */
static uint64_t action_operation(const struct gb_provider *p, uint32_t index)
{
    return (uint64_t)p->actions[index].generation << 32 | ((uint64_t)index + 1);
}
static struct action_slot *action_find(struct gb_provider *p, uint64_t operation)
{
    uint32_t low = (uint32_t)operation, generation = (uint32_t)(operation >> 32);
    if (!low || !generation || low - 1 >= p->action_used)
        return nullptr;
    struct action_slot *slot = &p->actions[low - 1];
    if (slot->generation != generation)
        return nullptr;
    if (slot->phase == ACTION_OFFERED && slot->checked_sequence &&
        slot->checked_sequence <= p->action_confirmed_sequence) {
        slot->phase = ACTION_DONE;
    }
    return slot->generation == generation && slot->phase >= ACTION_WAITING &&
                   slot->phase <= ACTION_DONE
               ? slot
               : nullptr;
}
static void action_finish(struct gb_provider *p, uint32_t index, struct gb_action_result result)
{
    struct action_slot *slot = &p->actions[index];
    slot->result = result;
    slot->phase = ACTION_DONE;
    /* Each admitted token can complete once. At most (2^32-1)^2 tokens
     * exist before all slot generations retire, so this cannot wrap. */
    ++p->action_completed;
    slot->next = none;
    slot->previous = p->action_tail;
    if (p->action_tail == none)
        p->action_head = index;
    else
        p->actions[p->action_tail].next = index;
    p->action_tail = index;
}
static uint32_t action_unwait(struct gb_provider *p)
{
    uint32_t tail = p->action_wait_tail - 1, index = p->actions[tail].next;
    if (tail == index)
        p->action_wait_tail = 0;
    else
        p->actions[tail].next = p->actions[index].next;
    return index;
}
static void action_event(struct gb_provider *p, uint32_t index)
{
    struct action_slot *slot = &p->actions[index];
    uint32_t event = event_allocate(p);
    if (event == none)
        abort();
    slot->phase = ACTION_QUEUED;
    p->events[event].action = true;
    p->events[event].action_index = index;
    p->events[event].length = GB_RECORD_HEADER + slot->image.length;
}
static void actions_stop(struct gb_provider *p)
{
    uint32_t i = 0;
    while (i < provider_turn_steps && p->action_wait_tail) {
        action_finish(p, action_unwait(p),
                      (struct gb_action_result){GB_ACTION_NOT_SENT, -ECANCELED, 0});
        ++i;
    }
    for (; i < provider_turn_steps && p->action_stop_cursor < p->action_used; ++i) {
        struct action_slot *slot = &p->actions[p->action_stop_cursor++];
        if (slot->phase == ACTION_QUEUED)
            abort(); /* Queued event ownership must retire first. */
        if (slot->phase == ACTION_OFFERED) {
            if (slot->checked_sequence && slot->checked_sequence <= p->action_confirmed_sequence)
                slot->phase = ACTION_DONE; /* Already in the published result queue. */
            else
                action_finish(p, p->action_stop_cursor - 1,
                              (struct gb_action_result){GB_ACTION_UNKNOWN,
                                                        p->fatal ? p->fatal : -ECANCELED, 0});
        }
    }
}
static int action_submit(struct gb_provider *p, uint64_t epoch, const struct gb_action *action,
                         struct gb_action_handle *handle, bool wait)
{
    int r = owned(p);
    if (r || !action || !handle || !action->image.data)
        return r ? r : -EINVAL;
    uintptr_t target = (uintptr_t)handle, source = (uintptr_t)action->image.data;
    if (target >= source ? target - source < action->image.length
                         : source - target < sizeof(*handle))
        return -EINVAL;
    if (epoch != p->epoch)
        return -ESTALE;
    if (p->stopping || p->closed || p->quiescing)
        return -ESHUTDOWN;
    bool immediate = !p->action_wait_tail && event_credit(p);
    if (!p->initialized || (!wait && !immediate))
        return -EAGAIN;
    if (action->image.length > p->limits.wasm.max_input_bytes - GB_PROVIDER_HEADER -
                                   GB_PROVIDER_LIMITS_RECORD - GB_RECORD_HEADER ||
        p->limits.wasm.max_output_bytes <
            8 + GB_PROVIDER_HEADER + 2 * GB_RECORD_HEADER + GB_ACTION_RESULT_BYTES)
        return -EMSGSIZE;
    if (!p->actions) {
        p->actions = calloc(p->limits.pending_events, sizeof(*p->actions));
        if (!p->actions)
            return -ENOMEM;
        p->action_free = none;
        p->action_head = p->action_tail = none;
    }
    uint32_t index = p->action_free;
    if (index == none) {
        if (p->action_used == p->limits.pending_events)
            return p->action_retained ? -EAGAIN : -EOVERFLOW;
        index = p->action_used++;
        p->actions[index].generation = 1;
    } else
        p->action_free = p->actions[index].next;
    struct action_slot *slot = &p->actions[index];
    slot->image = action->image;
    slot->checked_sequence = 0;
    if (immediate)
        action_event(p, index);
    else {
        slot->phase = ACTION_WAITING;
        if (p->action_wait_tail) {
            struct action_slot *tail = &p->actions[p->action_wait_tail - 1];
            slot->next = tail->next;
            tail->next = index;
        } else
            slot->next = index;
        p->action_wait_tail = index + 1;
    }
    ++p->action_retained;
    *handle = (struct gb_action_handle){p->epoch, action_operation(p, index)};
    return 0;
}
int gb_provider_action_submit_borrowed(struct gb_provider *p, uint64_t epoch,
                                       const struct gb_action *action,
                                       struct gb_action_handle *handle)
{
    return action_submit(p, epoch, action, handle, false);
}
int gb_provider_action_queue_borrowed(struct gb_provider *p, uint64_t epoch,
                                      const struct gb_action *action,
                                      struct gb_action_handle *handle)
{
    return action_submit(p, epoch, action, handle, true);
}
int gb_provider_action_status(struct gb_provider *p, struct gb_action_handle handle,
                              struct gb_action_result *result)
{
    int r = owned(p);
    if (r || !result)
        return r ? r : -EINVAL;
    struct action_slot *slot =
        handle.epoch == p->epoch ? action_find(p, handle.operation) : nullptr;
    if (!slot)
        return -ESTALE;
    if (slot->phase != ACTION_DONE)
        return -EINPROGRESS;
    *result = slot->result;
    return 0;
}
int gb_provider_action_release(struct gb_provider *p, struct gb_action_handle handle)
{
    int r = owned(p);
    if (r)
        return r;
    struct action_slot *slot =
        handle.epoch == p->epoch ? action_find(p, handle.operation) : nullptr;
    if (!slot)
        return -ESTALE;
    if (slot->phase != ACTION_DONE)
        return -EBUSY;
    if (slot->previous == none)
        p->action_head = slot->next;
    else
        p->actions[slot->previous].next = slot->next;
    if (slot->next == none)
        p->action_tail = slot->previous;
    else
        p->actions[slot->next].previous = slot->previous;
    --p->action_retained;
    if (slot->generation == UINT32_MAX)
        slot->phase = ACTION_RETIRED;
    else {
        ++slot->generation;
        slot->phase = ACTION_FREE;
        slot->next = p->action_free;
        p->action_free = (uint32_t)handle.operation - 1;
    }
    return 0;
}
int gb_provider_action_next(struct gb_provider *p, struct gb_action_handle *handle,
                            struct gb_action_result *result)
{
    int r = owned(p);
    if (r || !handle || !result)
        return r ? r : -EINVAL;
    if (!p->actions || p->action_head == none)
        return 0;
    *handle = (struct gb_action_handle){p->epoch, action_operation(p, p->action_head)};
    r = gb_provider_action_status(p, *handle, result);
    if (r)
        abort(); /* Only complete, validated results enter this queue. */
    return 1;
}
#endif
