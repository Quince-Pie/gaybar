#ifndef GAYBAR_WAYLAND_TOUCH_PRIVATE_H
#define GAYBAR_WAYLAND_TOUCH_PRIVATE_H
/* Multi-touch routing over wl_seat/wl_touch v11. Each active contact receives a
 * monotonic device identity so simultaneous touches track independent hit/drag
 * lifecycles while preserving single-seat popup and activation provenance. */
struct touch_slot {
    struct touch_slot *next;
    struct gb_surface *focus;
    struct gb_pointer_frame *pending;
    uint64_t device, focus_epoch;
    uint32_t serial;
    int32_t id, x, y;
    bool active, ended;
};
static bool touch_wanted(const struct pointer_seat *seat)
{
    return seat->active && seat->proxy && !seat->memory->closing && !seat->memory->shell->error &&
           (seat->capabilities & WL_SEAT_CAPABILITY_TOUCH);
}
static bool touch_live(struct pointer_seat *seat, struct wl_touch *touch)
{
    return seat->touch == touch && !seat->touch_lost && touch_wanted(seat);
}
static struct touch_slot *touch_find_active(struct pointer_seat *seat, int32_t id)
{
    for (struct touch_slot *tp = seat->touches; tp; tp = tp->next)
        if (tp->active && tp->id == id)
            return tp;
    return nullptr;
}
static struct touch_slot *touch_acquire_slot(struct pointer_seat *seat)
{
    for (struct touch_slot *tp = seat->touches; tp; tp = tp->next)
        if (!tp->active && !tp->ended && !tp->pending)
            return tp;
    struct pointer_memory *m = seat->memory;
    if (pointer_space(m, sizeof(struct touch_slot))) {
        pointer_error(seat, -ENOSPC);
        return nullptr;
    }
    struct touch_slot *tp = calloc(1, sizeof(*tp));
    if (!tp) {
        pointer_error(seat, -ENOMEM);
        return nullptr;
    }
    m->used += sizeof(*tp);
    tp->next = seat->touches;
    seat->touches = tp;
    return tp;
}
static void touch_down(void *data, struct wl_touch *touch, uint32_t serial, uint32_t time,
                       struct wl_surface *surface, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
    struct pointer_seat *seat = data;
    if (!touch_live(seat, touch))
        return;
    if (touch_find_active(seat, id)) {
        pointer_error(seat, -EPROTO);
        return;
    }
    struct pointer_memory *m = seat->memory;
    if (m->next_device == UINT64_MAX || m->next_focus == UINT64_MAX) {
        pointer_error(seat, -EOVERFLOW);
        return;
    }
    struct touch_slot *tp = touch_acquire_slot(seat);
    if (!tp)
        return;
    seat->last_input_serial = serial;
    seat->has_input_serial = true;
    struct gb_surface *v = pointer_surface(seat, surface);
    tp->id = id;
    tp->device = ++m->next_device;
    tp->serial = serial;
    tp->x = x;
    tp->y = y;
    tp->active = true;
    tp->ended = false;
    tp->focus = v;
    tp->focus_epoch = v ? ++m->next_focus : 0;
    if (!v)
        return;
    seat->last_touch_device = tp->device;
    seat->last_touch_surface = v->identity;
    autohide_surface_activity(v);
    pointer_append_for(
        seat, tp->device, &tp->pending, v, tp->focus_epoch,
        (struct gb_pointer_event){
            .kind = GB_POINTER_ENTER, .serial = serial, .time_ms = time, .x = x, .y = y});
    pointer_append_for(seat, tp->device, &tp->pending, v, tp->focus_epoch,
                       (struct gb_pointer_event){.kind = GB_POINTER_BUTTON,
                                                 .serial = serial,
                                                 .time_ms = time,
                                                 .code = 0x110,
                                                 .value = 1,
                                                 .x = x,
                                                 .y = y});
}
static void touch_up(void *data, struct wl_touch *touch, uint32_t serial, uint32_t time, int32_t id)
{
    struct pointer_seat *seat = data;
    if (!touch_live(seat, touch))
        return;
    seat->last_input_serial = serial;
    seat->has_input_serial = true;
    struct touch_slot *tp = touch_find_active(seat, id);
    if (!tp)
        return;
    tp->active = false;
    tp->ended = true;
    if (!tp->focus)
        return;
    pointer_append_for(seat, tp->device, &tp->pending, tp->focus, tp->focus_epoch,
                       (struct gb_pointer_event){.kind = GB_POINTER_BUTTON,
                                                 .serial = serial,
                                                 .time_ms = time,
                                                 .code = 0x110,
                                                 .value = 0,
                                                 .x = tp->x,
                                                 .y = tp->y});
    pointer_append_for(
        seat, tp->device, &tp->pending, tp->focus, tp->focus_epoch,
        (struct gb_pointer_event){
            .kind = GB_POINTER_LEAVE, .serial = serial, .time_ms = time, .x = tp->x, .y = tp->y});
}
static void touch_motion(void *data, struct wl_touch *touch, uint32_t time, int32_t id,
                         wl_fixed_t x, wl_fixed_t y)
{
    struct pointer_seat *seat = data;
    if (!touch_live(seat, touch))
        return;
    struct touch_slot *tp = touch_find_active(seat, id);
    if (!tp)
        return;
    tp->x = x;
    tp->y = y;
    if (tp->focus)
        pointer_append_for(
            seat, tp->device, &tp->pending, tp->focus, tp->focus_epoch,
            (struct gb_pointer_event){.kind = GB_POINTER_MOTION, .time_ms = time, .x = x, .y = y});
}
static void touch_frame_event(void *data, struct wl_touch *touch)
{
    struct pointer_seat *seat = data;
    if (!touch_live(seat, touch))
        return;
    for (struct touch_slot *tp = seat->touches; tp; tp = tp->next) {
        if (tp->pending)
            pointer_publish_for(seat, &tp->pending, GB_AXIS_SOURCE_TOUCH);
        if (tp->ended) {
            struct gb_surface *v = tp->focus;
            tp->focus = nullptr;
            tp->focus_epoch = 0;
            tp->ended = false;
            if (v)
                autohide_surface_activity(v);
        }
    }
}
static void touch_cancel_slot(struct pointer_seat *seat, struct touch_slot *tp)
{
    gb_pointer_frame_release(tp->pending);
    tp->pending = nullptr;
    if ((tp->active || tp->ended) && tp->focus && !seat->memory->closing) {
        pointer_append_for(seat, tp->device, &tp->pending, nullptr, 0,
                           (struct gb_pointer_event){.kind = GB_POINTER_CANCEL});
        pointer_publish_for(seat, &tp->pending, UINT32_MAX);
    }
    struct gb_surface *v = tp->focus;
    tp->active = false;
    tp->ended = false;
    tp->focus = nullptr;
    tp->focus_epoch = 0;
    if (v)
        autohide_surface_activity(v);
}
static void touch_cancel_all(struct pointer_seat *seat)
{
    for (struct touch_slot *tp = seat->touches; tp; tp = tp->next)
        touch_cancel_slot(seat, tp);
}
static void touch_cancel_event(void *data, struct wl_touch *touch)
{
    struct pointer_seat *seat = data;
    if (touch_live(seat, touch))
        touch_cancel_all(seat);
}
static void touch_shape(void *data, struct wl_touch *touch, int32_t id, wl_fixed_t major,
                        wl_fixed_t minor)
{
    (void)data;
    (void)touch;
    (void)id;
    (void)major;
    (void)minor;
}
static void touch_orientation(void *data, struct wl_touch *touch, int32_t id,
                              wl_fixed_t orientation)
{
    (void)data;
    (void)touch;
    (void)id;
    (void)orientation;
}
static const struct wl_touch_listener touch_listener = {.down = touch_down,
                                                        .up = touch_up,
                                                        .motion = touch_motion,
                                                        .frame = touch_frame_event,
                                                        .cancel = touch_cancel_event,
                                                        .shape = touch_shape,
                                                        .orientation = touch_orientation};
static void touch_free_slots(struct pointer_seat *seat)
{
    struct pointer_memory *m = seat->memory;
    while (seat->touches) {
        struct touch_slot *tp = seat->touches;
        seat->touches = tp->next;
        gb_pointer_frame_release(tp->pending);
        tp->pending = nullptr;
        m->used -= sizeof(*tp);
        free(tp);
    }
    seat->last_touch_device = 0;
    seat->last_touch_surface = 0;
}
static void touch_forget_surface(struct pointer_seat *seat, struct gb_surface *surface)
{
    for (struct touch_slot *tp = seat->touches; tp; tp = tp->next)
        if (tp->focus == surface)
            touch_cancel_slot(seat, tp);
    if (seat->last_touch_surface == surface->identity) {
        seat->last_touch_device = 0;
        seat->last_touch_surface = 0;
    }
}
static bool touch_has_surface(const struct pointer_seat *seat, const struct gb_surface *surface)
{
    for (const struct touch_slot *tp = seat->touches; tp; tp = tp->next)
        if (tp->active && tp->focus == surface)
            return true;
    return false;
}
static bool touch_has_device(const struct pointer_seat *seat, uint64_t device, uint64_t surface)
{
    if (!seat->touch || seat->touch_lost || !device)
        return false;
    if (seat->last_touch_device == device && (!surface || seat->last_touch_surface == surface))
        return true;
    for (const struct touch_slot *tp = seat->touches; tp; tp = tp->next)
        if (tp->device == device && tp->focus && (!surface || tp->focus->identity == surface))
            return true;
    return false;
}
#endif
