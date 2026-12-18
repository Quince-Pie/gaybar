/* The display owner issues and retires proxies. Cancellation detaches the
 * application observer immediately, including under Wayland write pressure. */
struct gb_button_activation {
    struct gb_button_activation *live_next, **live_link, *next;
    struct pointer_seat *seat;
    uint64_t device, surface;
    uint32_t serial;
    struct xdg_activation_token_v1 *proxy;
    gb_activation_delivery done;
    void *owner;
    bool queued;
};
static void activation_queue(struct gb_button_activation *a)
{
    if (a->queued)
        return;
    struct gb_shell *s = a->seat->memory->shell;
    a->queued = true;
    a->next = nullptr;
    if (s->activation_tail)
        s->activation_tail->next = a;
    else
        s->activation_head = a;
    s->activation_tail = a;
}
static struct gb_surface *gesture_surface(struct pointer_seat *seat, uint64_t device,
                                          uint64_t surface)
{
    struct gb_shell *s = seat->memory->shell;
    if (s->stopping || !seat->active || !seat->proxy || !device)
        return nullptr;
    struct gb_surface *v = nullptr;
    if (seat->device == device) {
        if (!seat->pointer || seat->pointer_lost)
            return nullptr;
        v = seat->focus;
    } else if (!touch_has_device(seat, device, surface)) {
        struct tablet_tool *tool = tablet_find_tool(seat, device);
        if (!tool)
            return nullptr;
        v = tool->focus;
    }
    if (!v || v->identity != surface)
        for (v = s->surfaces; v && v->identity != surface; v = v->next) {
        }
    if (!v || v->status.closed || !v->proxy)
        return nullptr;
    if (v->popup && (v->popup->policy.rules & GB_POPUP_GRAB) && v->popup->seat != seat)
        return nullptr;
    return v;
}
static struct gb_surface *activation_surface(const struct gb_button_activation *a)
{
    return gesture_surface(a->seat, a->device, a->surface);
}
static void activation_finish(struct gb_button_activation *a, int error, const char *token)
{
    gb_activation_delivery done = a->done;
    void *owner = a->owner;
    a->done = nullptr;
    a->owner = nullptr;
    activation_queue(a);
    if (done)
        done(owner, error, token);
}
static void activation_revoke(struct gb_shell *s, uint64_t surface, const struct pointer_seat *seat)
{
    for (struct gb_button_activation *a = s->activation_live; a; a = a->live_next)
        if (a->done && (!surface || a->surface == surface) && (!seat || a->seat == seat))
            activation_finish(a, -ESTALE, nullptr);
}
static void activation_token_done(void *data, struct xdg_activation_token_v1 *proxy,
                                  const char *token)
{
    struct gb_button_activation *a = data;
    if (a->proxy != proxy || !a->done)
        return;
    if (!activation_surface(a))
        activation_finish(a, -ESTALE, nullptr);
    else
        activation_finish(a, 0, token);
}
static const struct xdg_activation_token_v1_listener activation_listener = {activation_token_done};
static int gesture_record(struct gb_shell *s, const struct gb_pointer_frame *f, uint64_t origin,
                          uint64_t event, uint64_t *surface, uint32_t *serial)
{
    int r = owned(s);
    if (r)
        return r;
    if (!gb_shell_pointer_owns_frame(s, f))
        return -EXDEV;
    const struct gb_pointer_origin *o = gb_pointer_frame_origin(f, origin);
    uint64_t index = event / 2;
    if (!o || index <= origin || index >= f->count || index >= f->records[origin].context.next ||
        pointer_record_tag(&f->records[index]) == POINTER_ORIGIN)
        return -EINVAL;
    const struct gb_pointer_event *e = &f->records[index].events[event % 2];
    if (e->kind != GB_POINTER_BUTTON || !o->surface || !o->focus)
        return -EINVAL;
    if (!gesture_surface(f->seat, f->info.device, o->surface))
        return -ESTALE;
    *surface = o->surface;
    *serial = e->serial;
    return 0;
}
int gb_shell_button_activation(struct gb_shell *s, const struct gb_pointer_frame *f,
                               uint64_t origin, uint64_t event, gb_activation_delivery done,
                               void *owner, struct gb_button_activation **out)
{
    if (!out || !done)
        return -EINVAL;
    *out = nullptr;
    uint64_t surface;
    uint32_t serial;
    int r = gesture_record(s, f, origin, event, &surface, &serial);
    if (r)
        return r;
    struct gb_button_activation initial = {.seat = f->seat,
                                           .device = f->info.device,
                                           .surface = surface,
                                           .serial = serial,
                                           .done = done,
                                           .owner = owner};
    if (f->seat->references == UINT64_MAX)
        return -EOVERFLOW;
    r = pointer_space(s->input, sizeof(initial));
    if (r)
        return r;
    struct gb_button_activation *a = malloc(sizeof(*a));
    if (!a)
        return -ENOMEM;
    *a = initial;
    ++a->seat->references;
    s->input->used += sizeof(*a);
    a->live_next = s->activation_live;
    a->live_link = &s->activation_live;
    if (a->live_next)
        a->live_next->live_link = &a->live_next;
    s->activation_live = a;
    s->activation_requested = true;
    activation_queue(a);
    *out = a;
    return 0;
}
void gb_button_activation_cancel(struct gb_button_activation **request)
{
    if (request && *request) {
        struct gb_button_activation *a = *request;
        if (owned(a->seat->memory->shell))
            abort();
        *request = nullptr;
        a->done = nullptr;
        a->owner = nullptr;
        activation_queue(a);
    }
}
static int activation_progress(struct gb_shell *s, uint32_t budget)
{
    uint32_t work = 0;
    while (s->activation_head && work < budget) {
        struct gb_button_activation *a = s->activation_head;
        struct gb_surface *v = a->done ? activation_surface(a) : nullptr;
        int r = 0;
        if (a->done && !v)
            activation_finish(a, -ESTALE, nullptr);
        if (a->done) {
            r = gb_shell_require(s, GB_SHELL_ACTIVATION);
            if (r == -ENOTSUP)
                activation_finish(a, 0, "");
            else if (r && r != -EAGAIN)
                return r;
            if (r == -EAGAIN)
                break;
        }
        if (a->done || a->proxy) {
            r = credit(s, a->done ? 48u : 8u);
            if (r == -EAGAIN)
                break;
            if (r < 0)
                return r;
        }
        s->activation_head = a->next;
        if (!s->activation_head)
            s->activation_tail = nullptr;
        a->queued = false;
        if (a->done) {
            a->proxy = xdg_activation_v1_get_activation_token(s->managers[ACTIVATION].proxy);
            if (!a->proxy) {
                activation_finish(a, -ENOMEM, nullptr);
                ++work;
                continue;
            }
            if (xdg_activation_token_v1_add_listener(a->proxy, &activation_listener, a))
                abort();
            xdg_activation_token_v1_set_serial(a->proxy, a->serial, a->seat->proxy);
            xdg_activation_token_v1_set_surface(a->proxy, v->proxy);
            xdg_activation_token_v1_commit(a->proxy);
        } else {
            if (a->proxy)
                xdg_activation_token_v1_destroy(a->proxy);
            *a->live_link = a->live_next;
            if (a->live_next)
                a->live_next->live_link = a->live_link;
            s->input->used -= sizeof(*a);
            pointer_seat_release(a->seat);
            free(a);
        }
        ++work;
    }
    return (int)work;
}
