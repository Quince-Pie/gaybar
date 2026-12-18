/* Token replies may arrive out of order. Only jobs for the same captured
 * seat, surface and action owner share this wait. */
static int lane_order(const struct activation_lane *a, const struct activation_lane *b)
{
    if (a->seat != b->seat)
        return a->seat < b->seat ? -1 : 1;
    if (a->surface != b->surface)
        return a->surface < b->surface ? -1 : 1;
    if (a->epoch != b->epoch)
        return a->epoch < b->epoch ? -1 : 1;
    if (a->node != b->node)
        return a->node < b->node ? -1 : 1;
    return ((uintptr_t)a->program > (uintptr_t)b->program) -
           ((uintptr_t)a->program < (uintptr_t)b->program);
}
static int token_time_order(const struct token_wait *a, const struct token_wait *b)
{
    if (a->deadline != b->deadline)
        return a->deadline < b->deadline ? -1 : 1;
    return ((uintptr_t)a > (uintptr_t)b) - ((uintptr_t)a < (uintptr_t)b);
}
RB_GENERATE_STATIC(activation_lanes, activation_lane, link, lane_order)
RB_GENERATE_STATIC(token_deadlines, token_wait, timer, token_time_order)
static void button_schedule(struct gb_input *input, struct activation_lane *lane)
{
    if (lane->ready || !lane->first)
        return;
    if (!input->stopping && lane->first->button_extra == BUTTON_TOKEN &&
        !((struct token_wait *)(void *)(lane->first + 1))->ready)
        return;
    lane->ready = true;
    lane->next = nullptr;
    if (input->button_tail)
        input->button_tail->next = lane;
    else
        input->button_ready = lane;
    input->button_tail = lane;
}
static void token_untimer(struct token_wait *w)
{
    if (!w->timed)
        return;
    struct gb_input *input = w->input;
    if (input->earliest == w)
        input->earliest = RB_NEXT(token_deadlines, &input->token_deadlines, w);
    RB_REMOVE(token_deadlines, &input->token_deadlines, w);
    w->timed = false;
}
static void button_delivered(void *ctx, int error, const char *token)
{
    struct token_wait *w = ctx;
    w->request = nullptr;
    if (!error && w->timed) {
        uint64_t now;
        error = gb_sys_monotonic(&now);
        if (!error && now >= w->deadline)
            error = -ETIMEDOUT;
    }
    token_untimer(w);
    if (!error && token && *token) {
        size_t n = strlen(token);
        uint8_t *bytes = allocate(w->input->memory, n);
        if (!bytes)
            error = -errno;
        else {
            memcpy(bytes, token, n);
            w->text = (struct gb_bytes){bytes, (uint32_t)n};
        }
    }
    w->error = error;
    w->ready = true;
    button_schedule(w->input, w->lane);
}
static int activation_enqueue(struct gb_input *input, struct job *job, struct gb_pointer_item item,
                              uint64_t timeout)
{
    struct gb_view_snapshot *view = gb_presentation_input(job->snapshot->presentation);
    struct activation_lane key = {
        .seat = job->seat,
        .surface = item.origin->surface,
        .epoch = target_epoch(job->snapshot, job->owner, job->action),
        .program = gb_view_snapshot_program(view),
        .node = gb_view_topology_nodes(gb_view_snapshot_topology(view))[job->owner].identity};
    struct activation_lane *lane = RB_FIND(activation_lanes, &input->activation_lanes, &key);
    bool created = false;
    if (!lane) {
        if (job->button_extra != BUTTON_TOKEN)
            return 0;
        if (!key.epoch)
            return -ESTALE;
        lane = allocate(input->memory, sizeof(*lane));
        if (!lane)
            return -errno;
        *lane = key;
        created = true;
    }
    if (job->button_extra == BUTTON_TOKEN) {
        struct token_wait *w = (void *)(job + 1);
        w->input = input;
        w->lane = lane;
        int r = 0;
        if (timeout) {
            uint64_t now;
            r = gb_sys_monotonic(&now);
            if (!r && ckd_add(&w->deadline, now, timeout))
                w->deadline = UINT64_MAX - 1;
        }
        if (!r)
            r = gb_shell_button_activation(input->shell, input->frame, item.origin_index,
                                           item.event_index, button_delivered, w, &w->request);
        if (r) {
            if (created)
                release(input->memory, lane, sizeof(*lane));
            return r;
        }
        if (timeout) {
            if (w->deadline == UINT64_MAX)
                --w->deadline;
            if (RB_INSERT(token_deadlines, &input->token_deadlines, w))
                abort();
            if (!input->earliest || token_time_order(w, input->earliest) < 0)
                input->earliest = w;
            w->timed = true;
        }
    }
    if (created && RB_INSERT(activation_lanes, &input->activation_lanes, lane))
        abort();
    if (lane->last)
        lane->last->next = job;
    else
        lane->first = job;
    lane->last = job;
    button_schedule(input, lane);
    return 1;
}
static void button_job(struct gb_input *input, struct activation_lane *lane)
{
    if (lane->ready) {
        if (input->button_ready != lane)
            abort();
        input->button_ready = lane->next;
        if (!input->button_ready)
            input->button_tail = nullptr;
        lane->ready = false;
    }
    struct job *job = lane->first;
    lane->first = job->next;
    int error = 0;
    if (job->button_extra == BUTTON_TOKEN) {
        struct token_wait *w = (void *)(job + 1);
        token_untimer(w);
        gb_button_activation_cancel(&w->request);
        error = w->error;
    }
    if (!lane->first) {
        RB_REMOVE(activation_lanes, &input->activation_lanes, lane);
        release(input->memory, lane, sizeof(*lane));
    } else
        button_schedule(input, lane);
    if (error || input->stopping) {
        if (error && !input->stopping)
            failed(input, job->action, error);
        job_release(input, job);
    } else {
        uint64_t close_surf = job->close_surface;
        job->close_surface = 0;
        queue_owned_job(input, job);
        if (close_surf && input->popup_lifecycle)
            input->popup_lifecycle(input->popup_lifecycle_owner, close_surf, true, -1);
    }
}
uint64_t gb_input_deadline(const struct gb_input *input)
{
    return input && input->earliest ? input->earliest->deadline : UINT64_MAX;
}
