#ifndef GAYBAR_WAYLAND_POINTER_PRIVATE_H
#define GAYBAR_WAYLAND_POINTER_PRIVATE_H
/* Included by shell.c: one display owner, one registry, no separate read loop. */
enum { POINTER_ORIGIN = 255 };
static constexpr enum gb_pointer_kind POINTER_UNUSED = (enum gb_pointer_kind)255;
static constexpr enum gb_pointer_kind POINTER_SCREEN = (enum gb_pointer_kind)254;
struct pointer_seat;
struct pointer_origin_record {
    uint8_t tag, reserved[7];
    uint64_t next;
    struct gb_pointer_origin origin;
};
union pointer_record {
    struct pointer_origin_record context;
    struct gb_pointer_event events[2];
};
static_assert(sizeof(union pointer_record) == 56);
struct gb_pointer_frame {
    struct pointer_memory *memory;
    struct pointer_seat *seat;
    struct gb_pointer_frame *next;
    struct gb_pointer_frame_info info;
    union pointer_record *records;
    uint64_t count, capacity, first_origin, last_origin, references;
    union pointer_record local[2];
};
struct pointer_memory {
    const void *owner;
    struct gb_shell *shell;
    struct pointer_seat *seats, *ready_head, *ready_tail;
    struct gb_pointer_frame *free, *head, *tail;
    size_t used, limit;
    uint64_t references, next_seat, next_device, next_focus, next_frame, revision;
    uint64_t frame_allocations, buffer_growths;
    uint32_t active_seats;
    bool closing, capturing;
};
struct touch_slot;
struct tablet_device;
struct tablet_tool;
struct tablet_pad;
struct clip_offer;
struct clip_payload;
struct pointer_seat {
    struct gb_surface *popup_grab;
    struct gb_surface *popups;
    struct pointer_seat *next, *previous, *ready_next;
    struct pointer_memory *memory;
    struct wl_seat *proxy;
    struct wl_pointer *pointer;
    struct wl_touch *touch;
    struct touch_slot *touches;
    uint64_t last_touch_device, last_touch_surface;
    struct zwp_tablet_seat_v2 *tablet_seat;
    struct tablet_device *tablets;
    struct tablet_tool *tablet_tools;
    struct tablet_pad *tablet_pads;
    struct wl_data_device *data_device;
    struct wl_data_source *selection_source, *retired_source;
    struct clip_payload *selection_payload;
    struct clip_offer *clip_offers, *selection_offer, *dnd_offer;
    struct wl_keyboard *keyboard;
    struct gb_key_device *keys;
    struct ime_seat *ime;
    uint64_t denied_ime_revision;
    struct gb_surface *key_focus;
    uint64_t denied_keyboard_revision;
    struct wp_cursor_shape_device_v1 *cursor;
    struct gb_surface *focus, *button_surface;
    struct gb_pointer_frame *pending;
    uint64_t identity, device, focus_epoch, references;
    uint32_t global, version, capabilities, serial, last_input_serial, desired_shape, axis_source,
        buttons_down;
    int32_t x, y;
    char *name;
    size_t name_bytes;
    uint8_t direction[2], movement;
    bool active, queued, pointer_lost, touch_lost, keyboard_lost, cursor_dirty, serial_valid,
        has_input_serial, selection_dirty, cancelled;
};
static uint8_t pointer_record_tag(const union pointer_record *record)
{
    return *(const uint8_t *)record;
}
static void pointer_seat_release(struct pointer_seat *seat);
static void pointer_queue(struct pointer_seat *seat)
{
    if (seat->queued)
        return;
    struct pointer_memory *m = seat->memory;
    seat->queued = true;
    seat->ready_next = nullptr;
    if (m->ready_tail)
        m->ready_tail->ready_next = seat;
    else
        m->ready_head = seat;
    m->ready_tail = seat;
}
static void pointer_frame_free(struct gb_pointer_frame *f)
{
    size_t bytes = sizeof(*f);
    if (f->records != f->local) {
        bytes += (size_t)f->capacity * sizeof(*f->records);
        free(f->records);
    }
    if (bytes > f->memory->used)
        abort();
    f->memory->used -= bytes;
    free(f);
}
static void pointer_memory_release(struct pointer_memory *m)
{
    if (!m || --m->references)
        return;
    if (m->seats || m->head)
        abort();
    while (m->free) {
        struct gb_pointer_frame *f = m->free;
        m->free = f->next;
        pointer_frame_free(f);
    }
    if (m->used != sizeof(*m))
        abort();
    free(m);
}
static int pointer_space(struct pointer_memory *m, size_t bytes)
{
    while (bytes > m->limit - m->used && m->free) {
        struct gb_pointer_frame *f = m->free;
        m->free = f->next;
        pointer_frame_free(f);
    }
    return bytes > m->limit - m->used ? -ENOSPC : 0;
}
void gb_pointer_frame_acquire(struct gb_pointer_frame *f)
{
    if (f && (f->memory->owner != &owner_cookie || f->references++ == UINT64_MAX))
        abort();
}
void gb_pointer_frame_release(struct gb_pointer_frame *f)
{
    if (!f)
        return;
    struct pointer_memory *m = f->memory;
    if (m->owner != &owner_cookie || !f->references)
        abort();
    if (--f->references)
        return;
    /* Only origin records own references. Their producer-built chain avoids
     * scanning all motion/button records during retirement. */
    for (uint64_t i = f->first_origin; i != UINT64_MAX; i = f->records[i].context.next) {
        struct gb_pointer_snapshot *snapshot = &f->records[i].context.origin.snapshot;
        if (snapshot->owner)
            snapshot->release(snapshot->owner);
    }
    struct pointer_seat *seat = f->seat;
    f->seat = nullptr;
    f->count = 0;
    f->first_origin = f->last_origin = UINT64_MAX;
    f->info = (struct gb_pointer_frame_info){};
    if (m->closing)
        pointer_frame_free(f);
    else {
        f->next = m->free;
        m->free = f;
    }
    pointer_seat_release(seat);
    pointer_memory_release(m);
}
struct gb_pointer_frame_info gb_pointer_frame_info(const struct gb_pointer_frame *f)
{
    return f ? f->info : (struct gb_pointer_frame_info){};
}
const struct gb_pointer_origin *gb_pointer_frame_origin(const struct gb_pointer_frame *f,
                                                        uint64_t i)
{
    return f && i < f->count && pointer_record_tag(&f->records[i]) == POINTER_ORIGIN
               ? &f->records[i].context.origin
               : nullptr;
}
void gb_pointer_frame_begin(struct gb_pointer_cursor *cursor)
{
    *cursor = (struct gb_pointer_cursor){.origin = UINT64_MAX};
}
int gb_pointer_frame_next(const struct gb_pointer_frame *f, struct gb_pointer_cursor *cursor,
                          struct gb_pointer_item *out)
{
    if (!f || !cursor || !out || cursor->record > f->count || cursor->part > 1)
        return -EINVAL;
    while (cursor->record < f->count) {
        const union pointer_record *record = &f->records[cursor->record];
        if (pointer_record_tag(record) == POINTER_ORIGIN) {
            if (cursor->part)
                return -EINVAL;
            cursor->origin = cursor->record++;
            continue;
        }
        const struct gb_pointer_event *event = &record->events[cursor->part];
        if (event->kind == POINTER_UNUSED || event->kind == POINTER_SCREEN) {
            ++cursor->record;
            cursor->part = 0;
            continue;
        }
        const struct gb_pointer_origin *origin = gb_pointer_frame_origin(f, cursor->origin);
        if (cursor->origin != UINT64_MAX && !origin)
            return -EINVAL;
        *out = (struct gb_pointer_item){.event = event,
                                        .origin = origin,
                                        .origin_index = cursor->origin,
                                        .event_index = cursor->record * 2 + cursor->part};
        if (!cursor->part && event->kind == GB_POINTER_BUTTON &&
            record->events[1].kind == POINTER_SCREEN) {
            out->screen_x = record->events[1].x;
            out->screen_y = record->events[1].y;
            out->screen_position = true;
        }
        if (++cursor->part == 2) {
            cursor->part = 0;
            ++cursor->record;
        }
        return 1;
    }
    return 0;
}
static int pointer_frame_start_for(struct pointer_seat *seat, uint64_t device,
                                   struct gb_pointer_frame **slot)
{
    if (*slot)
        return 0;
    struct pointer_memory *m = seat->memory;
    if (m->next_frame == UINT64_MAX || m->references == UINT64_MAX ||
        seat->references == UINT64_MAX)
        return -EOVERFLOW;
    uint64_t now;
    int r = gb_sys_monotonic(&now);
    if (r)
        return r;
    struct gb_pointer_frame *f = m->free;
    if (f)
        m->free = f->next;
    else {
        r = pointer_space(m, sizeof(*f));
        if (r)
            return r;
        f = calloc(1, sizeof(*f));
        if (!f)
            return -ENOMEM;
        m->used += sizeof(*f);
        if (m->frame_allocations != UINT64_MAX)
            ++m->frame_allocations;
        f->memory = m;
        f->records = f->local;
        f->capacity = 2;
    }
    ++m->references;
    ++seat->references;
    f->seat = seat;
    f->references = 1;
    f->next = nullptr;
    f->count = 0;
    f->first_origin = f->last_origin = UINT64_MAX;
    f->info = (struct gb_pointer_frame_info){.sequence = ++m->next_frame,
                                             .seat = seat->identity,
                                             .device = device,
                                             .received_ns = now,
                                             .axis_source = UINT32_MAX};
    *slot = f;
    return 0;
}
static int pointer_grow(struct gb_pointer_frame *f)
{
    if (f->count < f->capacity)
        return 0;
    struct pointer_memory *m = f->memory;
    bool local = f->records == f->local;
    size_t prior = local ? 0 : (size_t)f->capacity * sizeof(*f->records);
    size_t minimum;
    if (f->count == UINT64_MAX || f->count >= SIZE_MAX / sizeof(*f->records) ||
        ckd_mul(&minimum, (size_t)f->count + 1, sizeof(*f->records)))
        return -EOVERFLOW;
    int r = pointer_space(m, minimum - prior);
    if (r)
        return r;
    size_t maximum = (m->limit - m->used + prior) / sizeof(*f->records);
    uint64_t count = f->capacity <= maximum / 2 ? f->capacity * 2 : maximum;
    if (count <= f->count)
        abort();
    size_t bytes = (size_t)count * sizeof(*f->records);
    void *next = local ? malloc(bytes) : realloc(f->records, bytes);
    if (!next)
        return -ENOMEM;
    if (local)
        memcpy(next, f->records, (size_t)f->count * sizeof(*f->records));
    m->used += bytes - prior;
    f->records = next;
    f->capacity = count;
    if (m->buffer_growths != UINT64_MAX)
        ++m->buffer_growths;
    return 0;
}
static int input_capture(struct pointer_memory *m, struct gb_surface *v,
                         struct gb_pointer_snapshot *out)
{
    *out = (struct gb_pointer_snapshot){};
    if (v->pointer_source.capture && !v->status.closed) {
        if (m->capturing)
            return -EDEADLK;
        m->capturing = true;
        int r = v->pointer_source.capture(v->pointer_source.owner, v->status.committed_content,
                                          v->committed_geometry, out);
        m->capturing = false;
        if (r)
            return r < 0 ? r : -EPROTO;
        if (out->owner ? (!out->acquire || !out->release) : (out->acquire || out->release))
            return -EINVAL;
    }
    return 0;
}
static int pointer_origin_for(struct pointer_seat *seat, struct gb_pointer_frame *f,
                              struct gb_surface *v, uint64_t focus_epoch)
{
    struct gb_pointer_origin origin = {.surface = v->identity, .focus = focus_epoch};
    int captured = input_capture(seat->memory, v, &origin.snapshot);
    if (captured)
        return captured;
    if (f->last_origin != UINT64_MAX) {
        const struct gb_pointer_origin *last = &f->records[f->last_origin].context.origin;
        if (last->surface == origin.surface && last->focus == origin.focus &&
            last->snapshot.owner == origin.snapshot.owner &&
            last->snapshot.acquire == origin.snapshot.acquire &&
            last->snapshot.release == origin.snapshot.release)
            return 0;
    }
    int r = pointer_grow(f);
    if (r)
        return r;
    if (origin.snapshot.owner)
        origin.snapshot.acquire(origin.snapshot.owner);
    uint64_t index = f->count++;
    f->records[index].context =
        (struct pointer_origin_record){.tag = POINTER_ORIGIN, .next = UINT64_MAX, .origin = origin};
    if (f->last_origin == UINT64_MAX)
        f->first_origin = index;
    else
        f->records[f->last_origin].context.next = index;
    f->last_origin = index;
    ++f->info.origins;
    return 0;
}
static void pointer_error_for(struct pointer_seat *seat, struct gb_pointer_frame **slot, int error)
{
    if (!seat->memory->shell->error)
        seat->memory->shell->error = error;
    gb_pointer_frame_release(*slot);
    *slot = nullptr;
}
static void pointer_error(struct pointer_seat *seat, int error)
{
    pointer_error_for(seat, &seat->pending, error);
}
static int32_t button_coordinate(const struct gb_surface *v, bool vertical, int32_t fixed)
{
    int64_t relative = 0;
    while (v->popup) {
        int32_t delta = vertical ? v->popup->committed_y : v->popup->committed_x;
        if (ckd_add(&relative, relative, (int64_t)delta))
            relative = delta < 0 ? INT64_MIN : INT64_MAX;
        v = v->popup->parent;
    }
    const struct gb_output_info *o = &v->output->current;
    int64_t origin =
        o->logical_position ? (vertical ? o->logical_y : o->logical_x) : (vertical ? o->y : o->x);
    int64_t extent = vertical ? o->logical_height : o->logical_width;
    if (!o->logical_size) {
        int64_t mode = (vertical != (bool)(o->transform & 1)) ? o->mode_height : o->mode_width;
        int scale = o->scale > 0 ? o->scale : 1;
        extent = (mode + scale - 1) / scale;
    }
    int64_t size = vertical ? v->destination_height : v->destination_width;
    unsigned ends = vertical ? v->anchors & 3u : (v->anchors >> 2) & 3u;
    int64_t near = v->margins[vertical ? 0 : 3], far = v->margins[vertical ? 2 : 1];
    if (ends == 1)
        origin += near;
    else if (extent > 0 && size > 0) {
        if (ends == 2)
            origin += extent - size - far;
        else
            origin += (extent - size + (ends == 3 ? near - far : 0)) / 2;
    }
    int64_t hint = origin + fixed / 256 - (fixed % 256 < 0);
    if (ckd_add(&hint, hint, relative))
        hint = relative < 0 ? INT64_MIN : INT64_MAX;
    return hint < INT32_MIN ? INT32_MIN : hint > INT32_MAX ? INT32_MAX : (int32_t)hint;
}
static void pointer_append_for(struct pointer_seat *seat, uint64_t device,
                               struct gb_pointer_frame **slot, struct gb_surface *surface,
                               uint64_t focus_epoch, struct gb_pointer_event event)
{
    if (seat->memory->shell->error)
        return;
    int r = pointer_frame_start_for(seat, device, slot);
    if (r) {
        pointer_error_for(seat, slot, r);
        return;
    }
    struct gb_pointer_frame *f = *slot;
    if (surface)
        r = pointer_origin_for(seat, f, surface, focus_epoch);
    if (r) {
        pointer_error_for(seat, slot, r);
        return;
    }
    bool hint = event.kind == GB_POINTER_BUTTON && surface && surface->screen_hints;
    struct gb_pointer_event screen_ev =
        hint ? (struct gb_pointer_event){.kind = POINTER_SCREEN,
                                         .x = button_coordinate(surface, false, event.x),
                                         .y = button_coordinate(surface, true, event.y)}
             : (struct gb_pointer_event){.kind = POINTER_UNUSED};
    if (surface && surface->ui_scale && surface->ui_scale != 120u &&
        event.kind != GB_POINTER_CANCEL) {
        double u = gb_scale_factor(surface->ui_scale);
        double dx = (double)event.x / u, dy = (double)event.y / u;
        event.x = dx <= (double)INT32_MIN   ? INT32_MIN
                  : dx >= (double)INT32_MAX ? INT32_MAX
                                            : (int32_t)llround(dx);
        event.y = dy <= (double)INT32_MIN   ? INT32_MIN
                  : dy >= (double)INT32_MAX ? INT32_MAX
                                            : (int32_t)llround(dy);
        if (event.kind == GB_POINTER_AXIS) {
            double dv = (double)event.value / u;
            event.value = dv <= (double)INT32_MIN   ? INT32_MIN
                          : dv >= (double)INT32_MAX ? INT32_MAX
                                                    : (int32_t)llround(dv);
        }
    }
    if (!hint && f->count && pointer_record_tag(&f->records[f->count - 1]) != POINTER_ORIGIN) {
        struct gb_pointer_event *pair = f->records[f->count - 1].events;
        bool full = pair[1].kind != POINTER_UNUSED;
        struct gb_pointer_event *last = &pair[full ? 1 : 0];
        /* A changed origin inserts a context record, so adjacent motions here
         * necessarily share the same captured semantic snapshot. */
        if (event.kind == GB_POINTER_MOTION && last->kind == GB_POINTER_MOTION) {
            *last = event;
            return;
        }
        if (!full) {
            pair[1] = event;
            ++f->info.events;
            return;
        }
    }
    r = pointer_grow(f);
    if (r)
        pointer_error_for(seat, slot, r);
    else {
        f->records[f->count++].events[0] = event;
        f->records[f->count - 1].events[1] = screen_ev;
        ++f->info.events;
    }
}
static void pointer_append(struct pointer_seat *seat, struct gb_surface *surface,
                           struct gb_pointer_event event)
{
    pointer_append_for(seat, seat->device, &seat->pending, surface, seat->focus_epoch, event);
}
static void pointer_publish_for(struct pointer_seat *seat, struct gb_pointer_frame **slot,
                                uint32_t axis_source)
{
    struct gb_pointer_frame *f = *slot;
    if (!f)
        return;
    int r = gb_sys_monotonic(&f->info.completed_ns);
    if (r) {
        pointer_error_for(seat, slot, r);
        return;
    }
    f->info.axis_source = axis_source;
    struct pointer_memory *m = seat->memory;
    if (m->tail)
        m->tail->next = f;
    else
        m->head = f;
    m->tail = f;
    *slot = nullptr;
}
static void pointer_publish(struct pointer_seat *seat)
{
    pointer_publish_for(seat, &seat->pending, seat->axis_source);
}
static void pointer_cancel(struct pointer_seat *seat)
{
    gb_pointer_frame_release(seat->pending);
    seat->pending = nullptr;
    if (seat->device && !seat->cancelled && !seat->memory->closing) {
        pointer_append(seat, nullptr, (struct gb_pointer_event){.kind = GB_POINTER_CANCEL});
        pointer_publish(seat);
    }
    struct gb_surface *old_focus = seat->focus, *old_btn = seat->button_surface;
    seat->focus = nullptr;
    seat->button_surface = nullptr;
    seat->buttons_down = 0;
    seat->focus_epoch = 0;
    seat->cancelled = true;
    seat->serial_valid = seat->cursor_dirty = false;
    seat->direction[0] = seat->direction[1] = 2;
    seat->axis_source = UINT32_MAX;
    seat->movement = 0;
    if (old_focus)
        autohide_surface_activity(old_focus);
    if (old_btn && old_btn != old_focus)
        autohide_surface_activity(old_btn);
}
static bool pointer_live(struct pointer_seat *seat, struct wl_pointer *pointer)
{
    return seat->pointer == pointer && seat->active && !seat->pointer_lost &&
           !seat->memory->closing && !seat->memory->shell->error;
}
static struct gb_surface *pointer_surface(struct pointer_seat *seat, struct wl_surface *proxy)
{
    /* Compare owned proxy identities; never dereference a queued surface
     * argument's user_data after that surface has been destroyed locally. */
    for (struct gb_surface *v = seat->memory->shell->surfaces; v; v = v->next)
        if (v->proxy == proxy && !v->status.closed) {
            if (v->popup && (v->popup->policy.rules & GB_POPUP_GRAB) && v->popup->seat != seat)
                return nullptr;
            return v;
        }
    return nullptr;
}
static void pointer_enter(void *data, struct wl_pointer *pointer, uint32_t serial,
                          struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y)
{
    struct pointer_seat *seat = data;
    if (!pointer_live(seat, pointer))
        return;
    if (seat->focus || (seat->movement & 4)) {
        pointer_error(seat, -EPROTO);
        return;
    }
    seat->movement |= 1;
    seat->focus = pointer_surface(seat, surface);
    seat->x = x;
    seat->y = y;
    seat->serial = serial;
    seat->last_input_serial = serial;
    seat->has_input_serial = true;
    seat->serial_valid = seat->focus != nullptr;
    if (!seat->focus)
        return;
    if (seat->memory->next_focus == UINT64_MAX) {
        pointer_error(seat, -EOVERFLOW);
        return;
    }
    seat->focus_epoch = ++seat->memory->next_focus;
    seat->cancelled = false;
    seat->desired_shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    seat->cursor_dirty = true;
    autohide_surface_activity(seat->focus);
    pointer_queue(seat);
    pointer_append(
        seat, seat->focus,
        (struct gb_pointer_event){.kind = GB_POINTER_ENTER, .serial = serial, .x = x, .y = y});
}
static void pointer_leave(void *data, struct wl_pointer *pointer, uint32_t serial,
                          struct wl_surface *surface)
{
    struct pointer_seat *seat = data;
    if (!pointer_live(seat, pointer))
        return;
    struct gb_surface *v = pointer_surface(seat, surface);
    if (!v)
        return; /* Foreign or already closed surface; cannot affect another focus. */
    if (v != seat->focus) {
        pointer_error(seat, -EPROTO);
        return;
    }
    pointer_append(seat, v,
                   (struct gb_pointer_event){
                       .kind = GB_POINTER_LEAVE, .serial = serial, .x = seat->x, .y = seat->y});
    seat->focus = nullptr;
    seat->button_surface = nullptr;
    seat->buttons_down = 0;
    seat->focus_epoch = 0;
    seat->serial_valid = seat->cursor_dirty = false;
    autohide_surface_activity(v);
}
static void pointer_move(struct pointer_seat *seat, uint32_t time, int32_t x, int32_t y, bool warp)
{
    if ((warp && (seat->movement & 3)) || (!warp && (seat->movement & 4))) {
        pointer_error(seat, -EPROTO);
        return;
    }
    seat->movement |= warp ? 4u : 2u;
    seat->x = x;
    seat->y = y;
    if (seat->focus)
        pointer_append(seat, seat->focus,
                       (struct gb_pointer_event){.kind = warp ? GB_POINTER_WARP : GB_POINTER_MOTION,
                                                 .time_ms = time,
                                                 .x = x,
                                                 .y = y});
}
static void pointer_motion(void *data, struct wl_pointer *pointer, uint32_t time, wl_fixed_t x,
                           wl_fixed_t y)
{
    struct pointer_seat *seat = data;
    if (pointer_live(seat, pointer))
        pointer_move(seat, time, x, y, false);
}
static void pointer_warp(void *data, struct wl_pointer *pointer, wl_fixed_t x, wl_fixed_t y)
{
    struct pointer_seat *seat = data;
    if (pointer_live(seat, pointer))
        pointer_move(seat, 0, x, y, true);
}
static void pointer_button(void *data, struct wl_pointer *pointer, uint32_t serial, uint32_t time,
                           uint32_t button, uint32_t state)
{
    struct pointer_seat *seat = data;
    if (!pointer_live(seat, pointer))
        return;
    if (button > UINT16_MAX || state > 1) {
        pointer_error(seat, -EPROTO);
        return;
    }
    seat->last_input_serial = serial;
    seat->has_input_serial = true;
    if (state) {
        if (seat->buttons_down != UINT32_MAX)
            ++seat->buttons_down;
        if (!seat->button_surface)
            seat->button_surface = seat->focus;
    } else if (seat->buttons_down && !--seat->buttons_down) {
        struct gb_surface *released = seat->button_surface;
        seat->button_surface = nullptr;
        if (released && released != seat->focus)
            autohide_surface_activity(released);
    }
    if (seat->focus) {
        autohide_surface_activity(seat->focus);
        pointer_append(seat, seat->focus,
                       (struct gb_pointer_event){.kind = GB_POINTER_BUTTON,
                                                 .serial = serial,
                                                 .time_ms = time,
                                                 .code = button,
                                                 .value = (int32_t)state,
                                                 .x = seat->x,
                                                 .y = seat->y});
    }
}
static void pointer_axis(void *data, struct wl_pointer *pointer, uint32_t time, uint32_t axis,
                         wl_fixed_t value)
{
    struct pointer_seat *seat = data;
    if (!pointer_live(seat, pointer))
        return;
    if (axis > 1) {
        pointer_error(seat, -EPROTO);
        return;
    }
    if (seat->focus)
        pointer_append(seat, seat->focus,
                       (struct gb_pointer_event){.kind = GB_POINTER_AXIS,
                                                 .time_ms = time,
                                                 .code = axis,
                                                 .value = value,
                                                 .direction = seat->direction[axis],
                                                 .x = seat->x,
                                                 .y = seat->y});
    seat->direction[axis] = 2;
}
static void pointer_frame(void *data, struct wl_pointer *pointer)
{
    struct pointer_seat *seat = data;
    if (!pointer_live(seat, pointer))
        return;
    if (seat->direction[0] != 2 || seat->direction[1] != 2) {
        pointer_error(seat, -EPROTO);
        return;
    }
    pointer_publish(seat);
    seat->movement = 0;
    seat->axis_source = UINT32_MAX;
}
static void pointer_axis_source(void *data, struct wl_pointer *pointer, uint32_t source)
{
    struct pointer_seat *seat = data;
    if (!pointer_live(seat, pointer))
        return;
    if (source > WL_POINTER_AXIS_SOURCE_WHEEL_TILT || seat->axis_source != UINT32_MAX)
        pointer_error(seat, -EPROTO);
    else
        seat->axis_source = source;
}
static void pointer_axis_stop(void *data, struct wl_pointer *pointer, uint32_t time, uint32_t axis)
{
    struct pointer_seat *seat = data;
    if (!pointer_live(seat, pointer))
        return;
    if (axis > 1)
        pointer_error(seat, -EPROTO);
    else if (seat->focus)
        pointer_append(seat, seat->focus,
                       (struct gb_pointer_event){.kind = GB_POINTER_AXIS_STOP,
                                                 .time_ms = time,
                                                 .code = axis,
                                                 .x = seat->x,
                                                 .y = seat->y});
}
static void pointer_discrete(void *data, struct wl_pointer *pointer, uint32_t axis, int32_t value)
{
    (void)axis;
    (void)value;
    struct pointer_seat *seat = data;
    if (pointer_live(seat, pointer))
        pointer_error(seat, -EPROTO); /* Forbidden for the current pointer version. */
}
static void pointer_value120(void *data, struct wl_pointer *pointer, uint32_t axis, int32_t value)
{
    struct pointer_seat *seat = data;
    if (!pointer_live(seat, pointer))
        return;
    if (axis > 1 || !value)
        pointer_error(seat, -EPROTO);
    else if (seat->focus)
        pointer_append(seat, seat->focus,
                       (struct gb_pointer_event){.kind = GB_POINTER_VALUE120,
                                                 .code = axis,
                                                 .value = value,
                                                 .x = seat->x,
                                                 .y = seat->y});
}
static void pointer_direction(void *data, struct wl_pointer *pointer, uint32_t axis,
                              uint32_t direction)
{
    struct pointer_seat *seat = data;
    if (!pointer_live(seat, pointer))
        return;
    if (axis > 1 || direction > 1 || seat->direction[axis] != 2)
        pointer_error(seat, -EPROTO);
    else
        seat->direction[axis] = (uint8_t)direction;
}
static const struct wl_pointer_listener pointer_listener = {.enter = pointer_enter,
                                                            .leave = pointer_leave,
                                                            .motion = pointer_motion,
                                                            .button = pointer_button,
                                                            .axis = pointer_axis,
                                                            .frame = pointer_frame,
                                                            .axis_source = pointer_axis_source,
                                                            .axis_stop = pointer_axis_stop,
                                                            .axis_discrete = pointer_discrete,
                                                            .axis_value120 = pointer_value120,
                                                            .axis_relative_direction =
                                                                pointer_direction,
                                                            .warp = pointer_warp};
static void pointer_revision(struct pointer_memory *m)
{
    if (m->revision == UINT64_MAX)
        m->shell->error = -EOVERFLOW;
    else
        ++m->revision;
}
static void pointer_queue_all(struct gb_shell *s, bool retire);
static uint32_t cursor_shape_for_version(const struct gb_shell *s, uint32_t shape)
{
    if (s->managers[CURSOR].version >= 2 || shape <= WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT)
        return shape;
    return shape == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE
               ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_SCROLL
               : WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COPY;
}
#include "ime_private.h"
#include "keyboard_private.h"
#include "tablet_private.h"
#include "touch_private.h"
/* Clipboard paste inspects keyboard and IME seat focus defined above. */
#include "clipboard_private.h"
static void seat_capabilities(void *data, struct wl_seat *proxy, uint32_t caps)
{
    (void)proxy;
    struct pointer_seat *seat = data;
    if (!seat->active || seat->memory->closing)
        return;
    if (caps & ~7u) {
        pointer_error(seat, -EPROTO);
        return;
    }
    if ((seat->capabilities & WL_SEAT_CAPABILITY_POINTER) && !(caps & WL_SEAT_CAPABILITY_POINTER)) {
        seat->pointer_lost = true;
        activation_revoke(seat->memory->shell, 0, seat);
        popup_revoke_seat(seat);
        pointer_cancel(seat);
    }
    if (seat->touch && !(caps & WL_SEAT_CAPABILITY_TOUCH)) {
        seat->touch_lost = true;
        touch_cancel_all(seat);
    }
    if (seat->keyboard && !(caps & WL_SEAT_CAPABILITY_KEYBOARD)) {
        seat->keyboard_lost = true;
        keyboard_unfocus(seat);
    }
    if (caps != seat->capabilities) {
        seat->capabilities = caps;
        pointer_revision(seat->memory);
        pointer_queue(seat);
    }
}
static void seat_name(void *data, struct wl_seat *proxy, const char *name)
{
    (void)proxy;
    struct pointer_seat *seat = data;
    if (!seat->active || seat->memory->closing)
        return;
    if (seat->name) {
        pointer_error(seat, -EPROTO);
        return;
    }
    size_t bytes = strlen(name) + 1;
    int r = pointer_space(seat->memory, bytes);
    if (!r && !(seat->name = malloc(bytes)))
        r = -ENOMEM;
    if (r) {
        pointer_error(seat, r);
        return;
    }
    memcpy(seat->name, name, bytes);
    seat->name_bytes = bytes;
    seat->memory->used += bytes;
    pointer_revision(seat->memory);
}
static const struct wl_seat_listener seat_listener = {seat_capabilities, seat_name};
static int pointer_add_seat(struct gb_shell *s, uint32_t global, uint32_t version)
{
    struct pointer_memory *m = s->input;
    if (m->next_seat == UINT64_MAX || m->active_seats == UINT32_MAX)
        return -EOVERFLOW;
    int r = pointer_space(m, sizeof(struct pointer_seat));
    if (r)
        return r;
    struct pointer_seat *seat = calloc(1, sizeof(*seat));
    if (!seat)
        return -ENOMEM;
    uint32_t bound_ver = version < interfaces[SEAT].maximum ? version : interfaces[SEAT].maximum;
    *seat = (struct pointer_seat){.memory = m,
                                  .references = 1,
                                  .identity = ++m->next_seat,
                                  .global = global,
                                  .version = bound_ver,
                                  .active = true,
                                  .direction = {2, 2},
                                  .axis_source = UINT32_MAX,
                                  .desired_shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT,
                                  .next = m->seats};
    if (m->seats)
        m->seats->previous = seat;
    m->seats = seat;
    m->used += sizeof(*seat);
    ++m->active_seats;
    pointer_revision(m);
    pointer_queue(seat);
    return 0;
}
static void pointer_remove_seat(struct gb_shell *s, uint32_t global)
{
    if (!s->input)
        return;
    for (struct pointer_seat *seat = s->input->seats; seat; seat = seat->next)
        if (seat->global == global && seat->active) {
            seat->active = false;
            activation_revoke(s, 0, seat);
            popup_revoke_seat(seat);
            if (seat->ime)
                ime_leave_field(seat->ime);
            keyboard_unfocus(seat);
            touch_cancel_all(seat);
            for (struct tablet_tool *tool = seat->tablet_tools; tool; tool = tool->next)
                tablet_tool_cancel(tool);
            --s->input->active_seats;
            pointer_cancel(seat);
            pointer_revision(s->input);
            pointer_queue(seat);
            return;
        }
}
static void pointer_queue_all(struct gb_shell *s, bool retire)
{
    if (!s->input)
        return;
    for (struct pointer_seat *seat = s->input->seats; seat; seat = seat->next) {
        if (retire && seat->pointer) {
            seat->pointer_lost = true;
            activation_revoke(s, 0, seat);
            popup_revoke_seat(seat);
            pointer_cancel(seat);
        }
        if (retire && s->stopping && seat->touch) {
            seat->touch_lost = true;
            touch_cancel_all(seat);
        }
        if (retire && s->stopping) {
            for (struct tablet_tool *tool = seat->tablet_tools; tool; tool = tool->next)
                tablet_tool_cancel(tool);
        }
        pointer_queue(seat);
    }
}
static void pointer_forget_surface(struct gb_surface *surface)
{
    activation_revoke(surface->shell, surface->identity, nullptr);
    if (surface->screen_hints) {
        surface->screen_hints = false;
        --surface->output->hint_views;
    }
    while (surface->ime_focus)
        ime_leave_field(surface->ime_focus);
    if (surface->text_input) {
        surface->text_input = false;
        if (!--surface->shell->text_views)
            pointer_queue_all(surface->shell, false);
    }
    if (surface->requires_cursor) {
        surface->requires_cursor = false;
        --surface->shell->cursor_views;
    }
    if (surface->keyboard_input) {
        surface->keyboard_input = false;
        if (!--surface->shell->keyboard_views)
            pointer_queue_all(surface->shell, false);
    }
    if (surface->shell->input)
        for (struct pointer_seat *seat = surface->shell->input->seats; seat; seat = seat->next) {
            if (seat->key_focus == surface)
                keyboard_unfocus(seat);
            if (seat->focus == surface)
                pointer_cancel(seat);
            if (seat->button_surface == surface) {
                seat->button_surface = nullptr;
                seat->buttons_down = 0;
            }
            touch_forget_surface(seat, surface);
            tablet_forget_surface(seat, surface);
        }
}
static void pointer_stop(struct gb_shell *s)
{
    if (!s->input || s->input->closing)
        return;
    s->input->closing = true;
    s->input->active_seats = 0;
    pointer_queue_all(s, true);
}
static bool pointer_stopped(struct gb_shell *s)
{
    return !s->input || (!s->input->seats && !s->input->head);
}
static void pointer_seat_release(struct pointer_seat *seat)
{
    if (--seat->references)
        return;
    if (seat->proxy || seat->pointer || seat->touch || seat->touches || seat->cursor ||
        seat->pending || seat->keyboard || seat->keys || tablet_seat_busy(seat) ||
        clipboard_seat_busy(seat))
        abort();
    seat->memory->used -= sizeof(*seat) + seat->name_bytes;
    free(seat->name);
    free(seat);
}
static void pointer_free_seat(struct pointer_seat *seat)
{
    struct pointer_memory *m = seat->memory;
    if (seat->previous)
        seat->previous->next = seat->next;
    else
        m->seats = seat->next;
    if (seat->next)
        seat->next->previous = seat->previous;
    if (seat->pending)
        abort();
    pointer_seat_release(seat);
}
static int pointer_progress(struct gb_shell *s, uint32_t budget)
{
    struct pointer_memory *m = s->input;
    if (!m)
        return 0;
    uint32_t work = 0;
    if (m->closing) {
        while (m->head && work < budget) {
            struct gb_pointer_frame *f = m->head;
            m->head = f->next;
            gb_pointer_frame_release(f);
            ++work;
        }
        if (!m->head)
            m->tail = nullptr;
    }
    while (m->ready_head && work < budget) {
        struct pointer_seat *seat = m->ready_head;
        int r = 0;
        if (seat->ime && (!ime_wanted(seat) || seat->ime->retire ||
                          !gb_composition_in_pool(seat->ime->pending, s->composition_pool))) {
            r = credit(s, 8);
            if (r)
                return r == -EAGAIN ? (int)work : r;
            ime_destroy_seat(seat);
        } else if (seat->keyboard && (!keyboard_wanted(seat) || seat->keyboard_lost)) {
            r = credit(s, 8);
            if (r)
                return r == -EAGAIN ? (int)work : r;
            keyboard_unfocus(seat);
            wl_keyboard_release(seat->keyboard);
            gb_key_device_map(seat->keys, -1, 0);
            seat->keyboard = nullptr;
            seat->keyboard_lost = false;
        } else if (seat->touch && (!touch_wanted(seat) || seat->touch_lost)) {
            r = credit(s, 8);
            if (r)
                return r == -EAGAIN ? (int)work : r;
            touch_cancel_all(seat);
            touch_free_slots(seat);
            wl_touch_release(seat->touch);
            seat->touch = nullptr;
            seat->touch_lost = false;
            pointer_revision(m);
        } else if (seat->pointer && (m->closing || !seat->active || seat->pointer_lost)) {
            r = credit(s, 16);
            if (r)
                return r == -EAGAIN ? (int)work : r;
            pointer_cancel(seat);
            if (seat->cursor)
                wp_cursor_shape_device_v1_destroy(seat->cursor);
            wl_pointer_release(seat->pointer);
            seat->cursor = nullptr;
            seat->pointer = nullptr;
            seat->device = 0;
            seat->pointer_lost = false;
            pointer_revision(m);
        } else if (tablet_seat_needs_work(seat)) {
            r = tablet_seat_step(seat);
            if (r < 0)
                return r == -EAGAIN ? (int)work : r;
        } else if (clipboard_seat_needs_work(seat)) {
            r = clipboard_seat_step(seat);
            if (r < 0)
                return r == -EAGAIN ? (int)work : r;
        } else if (seat->keys && !seat->keyboard && !seat->ime && !keyboard_wanted(seat) &&
                   !ime_wanted(seat)) {
            gb_key_device_remove(&seat->keys);
        } else if ((m->closing || !seat->active) && seat->proxy && !tablet_seat_busy(seat) &&
                   !clipboard_seat_busy(seat)) {
            r = credit(s, 8);
            if (r)
                return r == -EAGAIN ? (int)work : r;
            wl_seat_release(seat->proxy);
            seat->proxy = nullptr;
        } else if (!seat->proxy && seat->active && !m->closing && !s->error) {
            r = credit(s, 32);
            if (r)
                return r == -EAGAIN ? (int)work : r;
            seat->proxy =
                wl_registry_bind(s->registry, seat->global, &wl_seat_interface, seat->version);
            if (!seat->proxy)
                return -ENOMEM;
            if (wl_seat_add_listener(seat->proxy, &seat_listener, seat))
                abort();
        } else if (!seat->keys && (keyboard_wanted(seat) || ime_wanted(seat))) {
            r = gb_key_device_create(s->keyboards, seat->identity, keyboard_refresh, seat,
                                     &seat->keys);
            if (r == -ENOSPC) {
                seat->denied_keyboard_revision = s->keyboard_wait_revision =
                    gb_keyboards_space_revision(s->keyboards);
                fprintf(stderr, "gaybar: keyboard seat %llu waiting for metadata budget\n",
                        (unsigned long long)seat->identity);
            } else if (r)
                return r;
        } else if (seat->keys && !seat->ime && ime_wanted(seat)) {
            r = credit(s, 16);
            if (r)
                return r == -EAGAIN ? (int)work : r;
            r = ime_create_seat(seat);
            if (r == -ENOSPC)
                seat->denied_ime_revision = s->composition_wait_revision =
                    gb_composition_space_revision(s->composition_pool);
            else if (r)
                return r;
        } else if (seat->ime && seat->ime->dirty) {
            r = ime_update_field(seat->ime);
            if (r)
                return r == -EAGAIN ? (int)work : r;
        } else if (seat->keys && !seat->keyboard && keyboard_wanted(seat)) {
            r = credit(s, 12);
            if (r)
                return r == -EAGAIN ? (int)work : r;
            seat->keyboard = wl_seat_get_keyboard(seat->proxy);
            if (!seat->keyboard) {
                return -ENOMEM;
            }
            if (wl_keyboard_add_listener(seat->keyboard, &keyboard_listener, seat))
                abort();
        } else if (!seat->touch && touch_wanted(seat)) {
            r = credit(s, 12);
            if (r)
                return r == -EAGAIN ? (int)work : r;
            seat->touch = wl_seat_get_touch(seat->proxy);
            if (!seat->touch)
                return -ENOMEM;
            seat->touch_lost = false;
            if (wl_touch_add_listener(seat->touch, &touch_listener, seat))
                abort();
            pointer_revision(m);
        } else if (seat->active && !m->closing && !s->error && seat->proxy && !seat->pointer &&
                   (seat->capabilities & WL_SEAT_CAPABILITY_POINTER) && s->managers[CURSOR].proxy) {
            if (m->next_device == UINT64_MAX)
                return -EOVERFLOW;
            r = credit(s, 28);
            if (r)
                return r == -EAGAIN ? (int)work : r;
            seat->pointer = wl_seat_get_pointer(seat->proxy);
            if (!seat->pointer)
                return -ENOMEM;
            seat->device = ++m->next_device;
            seat->cancelled = false;
            if (wl_pointer_add_listener(seat->pointer, &pointer_listener, seat))
                abort();
            seat->cursor =
                wp_cursor_shape_manager_v1_get_pointer(s->managers[CURSOR].proxy, seat->pointer);
            if (!seat->cursor)
                return -ENOMEM;
            pointer_revision(m);
        } else if (seat->cursor && seat->cursor_dirty && seat->serial_valid && seat->focus &&
                   !m->closing && !s->error) {
            r = credit(s, 16);
            if (r)
                return r == -EAGAIN ? (int)work : r;
            wp_cursor_shape_device_v1_set_shape(seat->cursor, seat->serial,
                                                cursor_shape_for_version(s, seat->desired_shape));
            seat->cursor_dirty = false;
        }
        m->ready_head = seat->ready_next;
        if (!m->ready_head)
            m->ready_tail = nullptr;
        seat->queued = false;
        ++work;
        if ((m->closing || !seat->active) && !seat->proxy && !seat->pointer && !seat->touch &&
            !seat->keys && !seat->ime && !tablet_seat_busy(seat) && !clipboard_seat_busy(seat)) {
            touch_free_slots(seat);
            pointer_free_seat(seat);
        } else if (m->closing || !seat->active || seat->pointer_lost || seat->touch_lost ||
                   seat->keyboard_lost || ((seat->ime != nullptr) != ime_wanted(seat)) ||
                   (seat->ime && (seat->ime->retire || seat->ime->dirty)) ||
                   (seat->keys && !seat->keyboard && !seat->ime && !keyboard_wanted(seat)) ||
                   ((seat->keyboard != nullptr) != keyboard_wanted(seat)) ||
                   ((seat->touch != nullptr) != touch_wanted(seat)) ||
                   tablet_seat_needs_work(seat) || clipboard_seat_needs_work(seat) ||
                   (!s->error && seat->proxy && !seat->pointer &&
                    (seat->capabilities & WL_SEAT_CAPABILITY_POINTER) && s->managers[CURSOR].proxy))
            pointer_queue(seat);
    }
    return (int)work;
}
int gb_shell_pointer_start(struct gb_shell *s, size_t budget)
{
    int r = owned(s);
    if (r)
        return r;
    if (s->stopping)
        return -ESHUTDOWN;
    if (s->error)
        return s->error;
    if (s->input)
        return -EALREADY;
    if (budget < sizeof(struct pointer_memory))
        return -ENOSPC;
    struct pointer_memory *m = calloc(1, sizeof(*m));
    if (!m)
        return -ENOMEM;
    *m = (struct pointer_memory){
        .owner = &owner_cookie, .shell = s, .references = 1, .used = sizeof(*m), .limit = budget};
    s->input = m;
    for (uint32_t i = 0; i < s->count; ++i)
        if (s->globals[i].kind == SEAT && s->globals[i].version >= interfaces[SEAT].minimum) {
            r = pointer_add_seat(s, s->globals[i].name, s->globals[i].version);
            if (r) {
                while (m->seats)
                    pointer_free_seat(m->seats);
                m->ready_head = m->ready_tail = nullptr;
                s->input = nullptr;
                pointer_memory_release(m);
                return r;
            }
        }
    return 0;
}
uint64_t gb_shell_seat_revision(const struct gb_shell *s)
{
    return owned(s) || !s->input ? 0 : s->input->revision;
}
int gb_shell_seats(struct gb_shell *s, struct gb_seat_info *out, uint32_t capacity, uint32_t *count)
{
    int r = owned(s);
    if (r || !count)
        return r ? r : -EINVAL;
    *count = s->input ? s->input->active_seats : 0;
    if (capacity < *count)
        return -ENOSPC;
    if (*count && !out)
        return -EINVAL;
    if (s->input)
        for (struct pointer_seat *seat = s->input->seats; seat; seat = seat->next)
            if (seat->active && !s->input->closing)
                *out++ = (struct gb_seat_info){seat->identity, seat->device, seat->name,
                                               seat->capabilities, true};
    return s->error;
}
int gb_surface_pointer_source(struct gb_surface *v, const struct gb_pointer_source *source)
{
    if (!v)
        return -EINVAL;
    int r = owned(v->shell);
    if (r)
        return r;
    if (v->shell->input && v->shell->input->capturing)
        return -EDEADLK;
    if (v->status.closed)
        return -ESHUTDOWN;
    if (source && !source->capture)
        return -EINVAL;
    v->pointer_source = source ? *source : (struct gb_pointer_source){};
    gb_surface_text_changed(v);
    return 0;
}
uint64_t gb_surface_identity(const struct gb_surface *v)
{
    return !v || owned(v->shell) ? 0 : v->identity;
}
int gb_shell_pointer_next(struct gb_shell *s, struct gb_pointer_frame **out)
{
    int r = owned(s);
    if (r || !out)
        return r ? r : -EINVAL;
    if (s->input && s->input->capturing)
        return -EDEADLK;
    if (s->input && s->input->closing)
        return -ESHUTDOWN;
    if (!s->input || !s->input->head)
        return s->error ? s->error : 0;
    struct gb_pointer_frame *f = s->input->head;
    s->input->head = f->next;
    if (!s->input->head)
        s->input->tail = nullptr;
    f->next = nullptr;
    *out = f;
    return 1;
}
bool gb_shell_pointer_owns_frame(const struct gb_shell *s, const struct gb_pointer_frame *f)
{
    return !owned(s) && f && s->input == f->memory;
}
int gb_shell_pointer_stats(const struct gb_shell *s, struct gb_pointer_stats *out)
{
    int r = owned(s);
    if (r || !out)
        return r ? r : -EINVAL;
    const struct pointer_memory *m = s->input;
    *out = m ? (struct gb_pointer_stats){m->used, m->limit, m->frame_allocations, m->buffer_growths}
             : (struct gb_pointer_stats){};
    return 0;
}
int gb_shell_pointer_cursor(struct gb_shell *s, const struct gb_pointer_frame *f, uint64_t origin,
                            uint32_t shape)
{
    int r = owned(s);
    if (r)
        return r;
    if (s->input && s->input->capturing)
        return -EDEADLK;
    if (s->error)
        return s->error;
    if (!shape || shape > WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE)
        return -EINVAL;
    if (!gb_shell_pointer_owns_frame(s, f))
        return -EXDEV;
    const struct gb_pointer_origin *source = gb_pointer_frame_origin(f, origin);
    if (!source)
        return -EINVAL;
    struct pointer_seat *seat = f->seat;
    if (!s->input->closing && seat->active) {
        if (seat->device == f->info.device && seat->device && seat->focus &&
            seat->focus->identity == source->surface && seat->focus_epoch == source->focus &&
            seat->serial_valid && !seat->pointer_lost) {
            if (seat->desired_shape != shape) {
                seat->desired_shape = shape;
                seat->cursor_dirty = true;
                pointer_queue(seat);
            }
            return 0;
        }
        struct tablet_tool *tool = tablet_find_tool(seat, f->info.device);
        if (tool && tool->focus && tool->focus->identity == source->surface &&
            tool->focus_epoch == source->focus && tool->serial_valid) {
            if (tool->desired_shape != shape) {
                tool->desired_shape = shape;
                tool->cursor_dirty = true;
                pointer_queue(seat);
            }
            return 0;
        }
        if (touch_has_device(seat, f->info.device, source->surface))
            return 0;
    }
    return -ESTALE;
}
#endif
