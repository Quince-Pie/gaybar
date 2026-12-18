#ifndef GAYBAR_WAYLAND_TABLET_PRIVATE_H
#define GAYBAR_WAYLAND_TABLET_PRIVATE_H
/* Graphics tablet support via zwp_tablet_manager_v2 v1 and wp_cursor_shape_v1.
 * Each tool owns an independent device identity, pending frame and cursor shape
 * device while sharing the seat's popup-grab and activation provenance. */
struct tablet_device {
    struct tablet_device *next;
    struct pointer_seat *seat;
    struct zwp_tablet_v2 *proxy;
    bool removed;
};
struct tablet_pad_ring {
    struct tablet_pad_ring *next;
    struct zwp_tablet_pad_ring_v2 *proxy;
};
struct tablet_pad_strip {
    struct tablet_pad_strip *next;
    struct zwp_tablet_pad_strip_v2 *proxy;
};
struct tablet_pad_group {
    struct tablet_pad_group *next;
    struct pointer_seat *seat;
    struct zwp_tablet_pad_group_v2 *proxy;
    struct tablet_pad_ring *rings;
    struct tablet_pad_strip *strips;
};
struct tablet_pad {
    struct tablet_pad *next;
    struct pointer_seat *seat;
    struct zwp_tablet_pad_v2 *proxy;
    struct tablet_pad_group *groups;
    bool removed;
};
struct tablet_tool {
    struct tablet_tool *next;
    struct pointer_seat *seat;
    struct zwp_tablet_tool_v2 *proxy;
    struct wp_cursor_shape_device_v1 *cursor;
    struct gb_surface *focus;
    struct gb_pointer_frame *pending;
    uint64_t device, focus_epoch;
    uint32_t serial, enter_serial, tip_serial, desired_shape, tool_type, buttons_down;
    int32_t x, y;
    bool removed, serial_valid, cursor_dirty, pending_enter, tip_down, cancelled;
};
static bool tablet_wanted(const struct pointer_seat *seat)
{
    struct gb_shell *s = seat->memory->shell;
    return seat->active && seat->proxy && !seat->memory->closing && !s->error &&
           s->managers[TABLET_MANAGER].proxy && has_global(s, s->managers[TABLET_MANAGER].name);
}
static bool tablet_tool_live(const struct tablet_tool *tool, struct zwp_tablet_tool_v2 *proxy)
{
    return tool && tool->proxy == proxy && !tool->removed && tablet_wanted(tool->seat);
}
static void tablet_dev_name(void *data, struct zwp_tablet_v2 *proxy, const char *name)
{
    (void)data;
    (void)proxy;
    (void)name;
}
static void tablet_dev_id(void *data, struct zwp_tablet_v2 *proxy, uint32_t vid, uint32_t pid)
{
    (void)data;
    (void)proxy;
    (void)vid;
    (void)pid;
}
static void tablet_dev_path(void *data, struct zwp_tablet_v2 *proxy, const char *path)
{
    (void)data;
    (void)proxy;
    (void)path;
}
static void tablet_dev_done(void *data, struct zwp_tablet_v2 *proxy)
{
    (void)data;
    (void)proxy;
}
static void tablet_dev_removed(void *data, struct zwp_tablet_v2 *proxy)
{
    struct tablet_device *tab = data;
    if (tab->proxy == proxy && !tab->removed) {
        tab->removed = true;
        pointer_queue(tab->seat);
    }
}
static const struct zwp_tablet_v2_listener tablet_device_listener = {.name = tablet_dev_name,
                                                                     .id = tablet_dev_id,
                                                                     .path = tablet_dev_path,
                                                                     .done = tablet_dev_done,
                                                                     .removed = tablet_dev_removed};
static void tablet_ring_source(void *d, struct zwp_tablet_pad_ring_v2 *p, uint32_t s)
{
    (void)d;
    (void)p;
    (void)s;
}
static void tablet_ring_angle(void *d, struct zwp_tablet_pad_ring_v2 *p, wl_fixed_t a)
{
    (void)d;
    (void)p;
    (void)a;
}
static void tablet_ring_stop(void *d, struct zwp_tablet_pad_ring_v2 *p)
{
    (void)d;
    (void)p;
}
static void tablet_ring_frame(void *d, struct zwp_tablet_pad_ring_v2 *p, uint32_t t)
{
    (void)d;
    (void)p;
    (void)t;
}
static const struct zwp_tablet_pad_ring_v2_listener tablet_ring_listener = {
    tablet_ring_source, tablet_ring_angle, tablet_ring_stop, tablet_ring_frame};
static void tablet_strip_source(void *d, struct zwp_tablet_pad_strip_v2 *p, uint32_t s)
{
    (void)d;
    (void)p;
    (void)s;
}
static void tablet_strip_pos(void *d, struct zwp_tablet_pad_strip_v2 *p, uint32_t pos)
{
    (void)d;
    (void)p;
    (void)pos;
}
static void tablet_strip_stop(void *d, struct zwp_tablet_pad_strip_v2 *p)
{
    (void)d;
    (void)p;
}
static void tablet_strip_frame(void *d, struct zwp_tablet_pad_strip_v2 *p, uint32_t t)
{
    (void)d;
    (void)p;
    (void)t;
}
static const struct zwp_tablet_pad_strip_v2_listener tablet_strip_listener = {
    tablet_strip_source, tablet_strip_pos, tablet_strip_stop, tablet_strip_frame};
static void tablet_group_buttons(void *d, struct zwp_tablet_pad_group_v2 *p, struct wl_array *b)
{
    (void)d;
    (void)p;
    (void)b;
}
static void tablet_group_ring(void *data, struct zwp_tablet_pad_group_v2 *p,
                              struct zwp_tablet_pad_ring_v2 *ring)
{
    (void)p;
    struct tablet_pad_group *g = data;
    struct pointer_memory *m = g->seat->memory;
    if (pointer_space(m, sizeof(struct tablet_pad_ring))) {
        zwp_tablet_pad_ring_v2_destroy(ring);
        pointer_error(g->seat, -ENOSPC);
        return;
    }
    struct tablet_pad_ring *r = calloc(1, sizeof(*r));
    if (!r) {
        zwp_tablet_pad_ring_v2_destroy(ring);
        pointer_error(g->seat, -ENOMEM);
        return;
    }
    m->used += sizeof(*r);
    r->proxy = ring;
    r->next = g->rings;
    g->rings = r;
    if (zwp_tablet_pad_ring_v2_add_listener(ring, &tablet_ring_listener, r))
        abort();
}
static void tablet_group_strip(void *data, struct zwp_tablet_pad_group_v2 *p,
                               struct zwp_tablet_pad_strip_v2 *strip)
{
    (void)p;
    struct tablet_pad_group *g = data;
    struct pointer_memory *m = g->seat->memory;
    if (pointer_space(m, sizeof(struct tablet_pad_strip))) {
        zwp_tablet_pad_strip_v2_destroy(strip);
        pointer_error(g->seat, -ENOSPC);
        return;
    }
    struct tablet_pad_strip *st = calloc(1, sizeof(*st));
    if (!st) {
        zwp_tablet_pad_strip_v2_destroy(strip);
        pointer_error(g->seat, -ENOMEM);
        return;
    }
    m->used += sizeof(*st);
    st->proxy = strip;
    st->next = g->strips;
    g->strips = st;
    if (zwp_tablet_pad_strip_v2_add_listener(strip, &tablet_strip_listener, st))
        abort();
}
static void tablet_group_modes(void *d, struct zwp_tablet_pad_group_v2 *p, uint32_t m)
{
    (void)d;
    (void)p;
    (void)m;
}
static void tablet_group_done(void *d, struct zwp_tablet_pad_group_v2 *p)
{
    (void)d;
    (void)p;
}
static void tablet_group_mode_switch(void *d, struct zwp_tablet_pad_group_v2 *p, uint32_t t,
                                     uint32_t s, uint32_t m)
{
    (void)d;
    (void)p;
    (void)t;
    (void)s;
    (void)m;
}
static const struct zwp_tablet_pad_group_v2_listener tablet_group_listener = {
    tablet_group_buttons, tablet_group_ring, tablet_group_strip,
    tablet_group_modes,   tablet_group_done, tablet_group_mode_switch};
static void tablet_pad_group_ev(void *data, struct zwp_tablet_pad_v2 *p,
                                struct zwp_tablet_pad_group_v2 *group)
{
    (void)p;
    struct tablet_pad *pad = data;
    struct pointer_memory *m = pad->seat->memory;
    if (pointer_space(m, sizeof(struct tablet_pad_group))) {
        zwp_tablet_pad_group_v2_destroy(group);
        pointer_error(pad->seat, -ENOSPC);
        return;
    }
    struct tablet_pad_group *g = calloc(1, sizeof(*g));
    if (!g) {
        zwp_tablet_pad_group_v2_destroy(group);
        pointer_error(pad->seat, -ENOMEM);
        return;
    }
    m->used += sizeof(*g);
    g->seat = pad->seat;
    g->proxy = group;
    g->next = pad->groups;
    pad->groups = g;
    if (zwp_tablet_pad_group_v2_add_listener(group, &tablet_group_listener, g))
        abort();
}
static void tablet_pad_path(void *d, struct zwp_tablet_pad_v2 *p, const char *path)
{
    (void)d;
    (void)p;
    (void)path;
}
static void tablet_pad_buttons(void *d, struct zwp_tablet_pad_v2 *p, uint32_t b)
{
    (void)d;
    (void)p;
    (void)b;
}
static void tablet_pad_done(void *d, struct zwp_tablet_pad_v2 *p)
{
    (void)d;
    (void)p;
}
static void tablet_pad_button(void *d, struct zwp_tablet_pad_v2 *p, uint32_t t, uint32_t b,
                              uint32_t s)
{
    (void)d;
    (void)p;
    (void)t;
    (void)b;
    (void)s;
}
static void tablet_pad_enter(void *d, struct zwp_tablet_pad_v2 *p, uint32_t s,
                             struct zwp_tablet_v2 *tab, struct wl_surface *surf)
{
    (void)d;
    (void)p;
    (void)s;
    (void)tab;
    (void)surf;
}
static void tablet_pad_leave(void *d, struct zwp_tablet_pad_v2 *p, uint32_t s,
                             struct wl_surface *surf)
{
    (void)d;
    (void)p;
    (void)s;
    (void)surf;
}
static void tablet_pad_removed(void *data, struct zwp_tablet_pad_v2 *p)
{
    struct tablet_pad *pad = data;
    if (pad->proxy == p && !pad->removed) {
        pad->removed = true;
        pointer_queue(pad->seat);
    }
}
static const struct zwp_tablet_pad_v2_listener tablet_pad_listener = {
    tablet_pad_group_ev, tablet_pad_path,  tablet_pad_buttons, tablet_pad_done,
    tablet_pad_button,   tablet_pad_enter, tablet_pad_leave,   tablet_pad_removed};
static void tablet_tool_flush_enter(struct tablet_tool *tool)
{
    if (!tool->pending_enter || !tool->focus)
        return;
    tool->pending_enter = false;
    pointer_append_for(
        tool->seat, tool->device, &tool->pending, tool->focus, tool->focus_epoch,
        (struct gb_pointer_event){
            .kind = GB_POINTER_ENTER, .serial = tool->enter_serial, .x = tool->x, .y = tool->y});
}
static void tablet_tool_cancel(struct tablet_tool *tool)
{
    gb_pointer_frame_release(tool->pending);
    tool->pending = nullptr;
    if (tool->device && !tool->cancelled && !tool->seat->memory->closing) {
        pointer_append_for(tool->seat, tool->device, &tool->pending, nullptr, 0,
                           (struct gb_pointer_event){.kind = GB_POINTER_CANCEL});
        pointer_publish_for(tool->seat, &tool->pending, UINT32_MAX);
    }
    struct gb_surface *old = tool->focus;
    tool->focus = nullptr;
    tool->focus_epoch = 0;
    tool->cancelled = true;
    tool->serial_valid = tool->cursor_dirty = tool->pending_enter = tool->tip_down = false;
    tool->buttons_down = 0;
    if (old)
        autohide_surface_activity(old);
}
static void tablet_tool_type_ev(void *data, struct zwp_tablet_tool_v2 *p, uint32_t t)
{
    struct tablet_tool *tool = data;
    if (tablet_tool_live(tool, p))
        tool->tool_type = t;
}
static void tablet_tool_hw_serial(void *d, struct zwp_tablet_tool_v2 *p, uint32_t hi, uint32_t lo)
{
    (void)d;
    (void)p;
    (void)hi;
    (void)lo;
}
static void tablet_tool_hw_id(void *d, struct zwp_tablet_tool_v2 *p, uint32_t hi, uint32_t lo)
{
    (void)d;
    (void)p;
    (void)hi;
    (void)lo;
}
static void tablet_tool_cap(void *d, struct zwp_tablet_tool_v2 *p, uint32_t cap)
{
    (void)d;
    (void)p;
    (void)cap;
}
static void tablet_tool_done(void *d, struct zwp_tablet_tool_v2 *p)
{
    (void)d;
    (void)p;
}
static void tablet_tool_removed(void *data, struct zwp_tablet_tool_v2 *p)
{
    struct tablet_tool *tool = data;
    if (tool->proxy == p && !tool->removed) {
        tablet_tool_cancel(tool);
        tool->removed = true;
        pointer_queue(tool->seat);
    }
}
static void tablet_tool_proximity_in(void *data, struct zwp_tablet_tool_v2 *p, uint32_t serial,
                                     struct zwp_tablet_v2 *tablet, struct wl_surface *surface)
{
    (void)tablet;
    struct tablet_tool *tool = data;
    if (!tablet_tool_live(tool, p))
        return;
    struct pointer_seat *seat = tool->seat;
    if (tool->focus) {
        pointer_error(seat, -EPROTO);
        return;
    }
    seat->last_input_serial = serial;
    seat->has_input_serial = true;
    tool->focus = pointer_surface(seat, surface);
    tool->serial = serial;
    tool->enter_serial = serial;
    tool->serial_valid = tool->focus != nullptr;
    if (!tool->focus)
        return;
    if (seat->memory->next_focus == UINT64_MAX) {
        pointer_error(seat, -EOVERFLOW);
        return;
    }
    tool->focus_epoch = ++seat->memory->next_focus;
    tool->cancelled = false;
    tool->pending_enter = true;
    tool->desired_shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    tool->cursor_dirty = true;
    autohide_surface_activity(tool->focus);
    pointer_queue(seat);
}
static void tablet_tool_proximity_out(void *data, struct zwp_tablet_tool_v2 *p)
{
    struct tablet_tool *tool = data;
    if (!tablet_tool_live(tool, p))
        return;
    struct gb_surface *v = tool->focus;
    if (v) {
        tablet_tool_flush_enter(tool);
        pointer_append_for(
            tool->seat, tool->device, &tool->pending, v, tool->focus_epoch,
            (struct gb_pointer_event){
                .kind = GB_POINTER_LEAVE, .serial = tool->serial, .x = tool->x, .y = tool->y});
    }
    tool->focus = nullptr;
    tool->focus_epoch = 0;
    tool->serial_valid = tool->cursor_dirty = tool->pending_enter = tool->tip_down = false;
    tool->buttons_down = 0;
    if (v)
        autohide_surface_activity(v);
}
static void tablet_tool_down(void *data, struct zwp_tablet_tool_v2 *p, uint32_t serial)
{
    struct tablet_tool *tool = data;
    if (!tablet_tool_live(tool, p))
        return;
    tool->seat->last_input_serial = serial;
    tool->seat->has_input_serial = true;
    tool->tip_down = true;
    tool->tip_serial = serial;
    if (tool->focus) {
        tablet_tool_flush_enter(tool);
        autohide_surface_activity(tool->focus);
        pointer_append_for(tool->seat, tool->device, &tool->pending, tool->focus, tool->focus_epoch,
                           (struct gb_pointer_event){.kind = GB_POINTER_BUTTON,
                                                     .serial = serial,
                                                     .code = 0x110,
                                                     .value = 1,
                                                     .x = tool->x,
                                                     .y = tool->y});
    }
}
static void tablet_tool_up(void *data, struct zwp_tablet_tool_v2 *p)
{
    struct tablet_tool *tool = data;
    if (!tablet_tool_live(tool, p))
        return;
    tool->tip_down = false;
    if (tool->focus) {
        tablet_tool_flush_enter(tool);
        autohide_surface_activity(tool->focus);
        pointer_append_for(tool->seat, tool->device, &tool->pending, tool->focus, tool->focus_epoch,
                           (struct gb_pointer_event){.kind = GB_POINTER_BUTTON,
                                                     .serial = tool->tip_serial,
                                                     .code = 0x110,
                                                     .value = 0,
                                                     .x = tool->x,
                                                     .y = tool->y});
    }
}
static void tablet_tool_motion(void *data, struct zwp_tablet_tool_v2 *p, wl_fixed_t x, wl_fixed_t y)
{
    struct tablet_tool *tool = data;
    if (!tablet_tool_live(tool, p))
        return;
    tool->x = x;
    tool->y = y;
    if (!tool->focus)
        return;
    if (tool->pending_enter) {
        tablet_tool_flush_enter(tool);
        return;
    }
    pointer_append_for(tool->seat, tool->device, &tool->pending, tool->focus, tool->focus_epoch,
                       (struct gb_pointer_event){.kind = GB_POINTER_MOTION, .x = x, .y = y});
}
static void tablet_tool_pressure(void *d, struct zwp_tablet_tool_v2 *p, uint32_t v)
{
    (void)d;
    (void)p;
    (void)v;
}
static void tablet_tool_distance(void *d, struct zwp_tablet_tool_v2 *p, uint32_t v)
{
    (void)d;
    (void)p;
    (void)v;
}
static void tablet_tool_tilt(void *d, struct zwp_tablet_tool_v2 *p, wl_fixed_t tx, wl_fixed_t ty)
{
    (void)d;
    (void)p;
    (void)tx;
    (void)ty;
}
static void tablet_tool_rotation(void *d, struct zwp_tablet_tool_v2 *p, wl_fixed_t deg)
{
    (void)d;
    (void)p;
    (void)deg;
}
static void tablet_tool_slider(void *d, struct zwp_tablet_tool_v2 *p, int32_t pos)
{
    (void)d;
    (void)p;
    (void)pos;
}
static void tablet_tool_wheel(void *data, struct zwp_tablet_tool_v2 *p, wl_fixed_t degrees,
                              int32_t clicks)
{
    struct tablet_tool *tool = data;
    if (!tablet_tool_live(tool, p) || !tool->focus)
        return;
    tablet_tool_flush_enter(tool);
    if (clicks) {
        int64_t scaled = (int64_t)clicks * 120;
        int32_t v120 = scaled < INT32_MIN   ? INT32_MIN
                       : scaled > INT32_MAX ? INT32_MAX
                                            : (int32_t)scaled;
        pointer_append_for(
            tool->seat, tool->device, &tool->pending, tool->focus, tool->focus_epoch,
            (struct gb_pointer_event){
                .kind = GB_POINTER_VALUE120, .code = 0, .value = v120, .x = tool->x, .y = tool->y});
    } else if (degrees) {
        pointer_append_for(tool->seat, tool->device, &tool->pending, tool->focus, tool->focus_epoch,
                           (struct gb_pointer_event){.kind = GB_POINTER_AXIS,
                                                     .code = 0,
                                                     .value = degrees,
                                                     .direction = 2,
                                                     .x = tool->x,
                                                     .y = tool->y});
    }
}
static void tablet_tool_button(void *data, struct zwp_tablet_tool_v2 *p, uint32_t serial,
                               uint32_t button, uint32_t state)
{
    struct tablet_tool *tool = data;
    if (!tablet_tool_live(tool, p))
        return;
    if (button > UINT16_MAX || state > 1) {
        pointer_error(tool->seat, -EPROTO);
        return;
    }
    tool->seat->last_input_serial = serial;
    tool->seat->has_input_serial = true;
    if (state) {
        if (tool->buttons_down != UINT32_MAX)
            ++tool->buttons_down;
    } else if (tool->buttons_down)
        --tool->buttons_down;
    if (tool->focus) {
        tablet_tool_flush_enter(tool);
        autohide_surface_activity(tool->focus);
        pointer_append_for(tool->seat, tool->device, &tool->pending, tool->focus, tool->focus_epoch,
                           (struct gb_pointer_event){.kind = GB_POINTER_BUTTON,
                                                     .serial = serial,
                                                     .code = button,
                                                     .value = (int32_t)state,
                                                     .x = tool->x,
                                                     .y = tool->y});
    }
}
static void tablet_tool_frame(void *data, struct zwp_tablet_tool_v2 *p, uint32_t time)
{
    struct tablet_tool *tool = data;
    if (!tablet_tool_live(tool, p))
        return;
    if (tool->focus && tool->pending_enter)
        tablet_tool_flush_enter(tool);
    if (!tool->pending)
        return;
    struct gb_pointer_frame *f = tool->pending;
    for (uint64_t i = 0; i < f->count; ++i) {
        if (pointer_record_tag(&f->records[i]) == POINTER_ORIGIN)
            continue;
        for (unsigned part = 0; part < 2; ++part) {
            struct gb_pointer_event *ev = &f->records[i].events[part];
            if (ev->kind < GB_POINTER_CANCEL && !ev->time_ms)
                ev->time_ms = time;
        }
    }
    pointer_publish_for(tool->seat, &tool->pending, UINT32_MAX);
}
static const struct zwp_tablet_tool_v2_listener tablet_tool_listener = {
    .type = tablet_tool_type_ev,
    .hardware_serial = tablet_tool_hw_serial,
    .hardware_id_wacom = tablet_tool_hw_id,
    .capability = tablet_tool_cap,
    .done = tablet_tool_done,
    .removed = tablet_tool_removed,
    .proximity_in = tablet_tool_proximity_in,
    .proximity_out = tablet_tool_proximity_out,
    .down = tablet_tool_down,
    .up = tablet_tool_up,
    .motion = tablet_tool_motion,
    .pressure = tablet_tool_pressure,
    .distance = tablet_tool_distance,
    .tilt = tablet_tool_tilt,
    .rotation = tablet_tool_rotation,
    .slider = tablet_tool_slider,
    .wheel = tablet_tool_wheel,
    .button = tablet_tool_button,
    .frame = tablet_tool_frame};
static void tablet_seat_tablet_added(void *data, struct zwp_tablet_seat_v2 *ts,
                                     struct zwp_tablet_v2 *id)
{
    struct pointer_seat *seat = data;
    if (seat->tablet_seat != ts || !tablet_wanted(seat)) {
        zwp_tablet_v2_destroy(id);
        return;
    }
    struct pointer_memory *m = seat->memory;
    if (pointer_space(m, sizeof(struct tablet_device))) {
        zwp_tablet_v2_destroy(id);
        pointer_error(seat, -ENOSPC);
        return;
    }
    struct tablet_device *tab = calloc(1, sizeof(*tab));
    if (!tab) {
        zwp_tablet_v2_destroy(id);
        pointer_error(seat, -ENOMEM);
        return;
    }
    m->used += sizeof(*tab);
    tab->seat = seat;
    tab->proxy = id;
    tab->next = seat->tablets;
    seat->tablets = tab;
    if (zwp_tablet_v2_add_listener(id, &tablet_device_listener, tab))
        abort();
}
static void tablet_seat_tool_added(void *data, struct zwp_tablet_seat_v2 *ts,
                                   struct zwp_tablet_tool_v2 *id)
{
    struct pointer_seat *seat = data;
    if (seat->tablet_seat != ts || !tablet_wanted(seat)) {
        zwp_tablet_tool_v2_destroy(id);
        return;
    }
    struct pointer_memory *m = seat->memory;
    if (m->next_device == UINT64_MAX) {
        zwp_tablet_tool_v2_destroy(id);
        pointer_error(seat, -EOVERFLOW);
        return;
    }
    if (pointer_space(m, sizeof(struct tablet_tool))) {
        zwp_tablet_tool_v2_destroy(id);
        pointer_error(seat, -ENOSPC);
        return;
    }
    struct tablet_tool *tool = calloc(1, sizeof(*tool));
    if (!tool) {
        zwp_tablet_tool_v2_destroy(id);
        pointer_error(seat, -ENOMEM);
        return;
    }
    m->used += sizeof(*tool);
    tool->seat = seat;
    tool->proxy = id;
    tool->device = ++m->next_device;
    tool->desired_shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    tool->next = seat->tablet_tools;
    seat->tablet_tools = tool;
    if (zwp_tablet_tool_v2_add_listener(id, &tablet_tool_listener, tool))
        abort();
    pointer_revision(m);
    pointer_queue(seat);
}
static void tablet_seat_pad_added(void *data, struct zwp_tablet_seat_v2 *ts,
                                  struct zwp_tablet_pad_v2 *id)
{
    struct pointer_seat *seat = data;
    if (seat->tablet_seat != ts || !tablet_wanted(seat)) {
        zwp_tablet_pad_v2_destroy(id);
        return;
    }
    struct pointer_memory *m = seat->memory;
    if (pointer_space(m, sizeof(struct tablet_pad))) {
        zwp_tablet_pad_v2_destroy(id);
        pointer_error(seat, -ENOSPC);
        return;
    }
    struct tablet_pad *pad = calloc(1, sizeof(*pad));
    if (!pad) {
        zwp_tablet_pad_v2_destroy(id);
        pointer_error(seat, -ENOMEM);
        return;
    }
    m->used += sizeof(*pad);
    pad->seat = seat;
    pad->proxy = id;
    pad->next = seat->tablet_pads;
    seat->tablet_pads = pad;
    if (zwp_tablet_pad_v2_add_listener(id, &tablet_pad_listener, pad))
        abort();
}
static const struct zwp_tablet_seat_v2_listener tablet_seat_listener = {
    tablet_seat_tablet_added, tablet_seat_tool_added, tablet_seat_pad_added};
static uint32_t tablet_pad_destroy_bytes(const struct tablet_pad *pad)
{
    uint32_t bytes = 8;
    for (const struct tablet_pad_group *g = pad->groups; g; g = g->next) {
        bytes += 8;
        for (const struct tablet_pad_ring *r = g->rings; r; r = r->next)
            bytes += 8;
        for (const struct tablet_pad_strip *s = g->strips; s; s = s->next)
            bytes += 8;
    }
    return bytes;
}
static void tablet_pad_destroy_now(struct pointer_seat *seat, struct tablet_pad *pad)
{
    struct pointer_memory *m = seat->memory;
    while (pad->groups) {
        struct tablet_pad_group *g = pad->groups;
        pad->groups = g->next;
        while (g->rings) {
            struct tablet_pad_ring *r = g->rings;
            g->rings = r->next;
            zwp_tablet_pad_ring_v2_destroy(r->proxy);
            m->used -= sizeof(*r);
            free(r);
        }
        while (g->strips) {
            struct tablet_pad_strip *st = g->strips;
            g->strips = st->next;
            zwp_tablet_pad_strip_v2_destroy(st->proxy);
            m->used -= sizeof(*st);
            free(st);
        }
        zwp_tablet_pad_group_v2_destroy(g->proxy);
        m->used -= sizeof(*g);
        free(g);
    }
    zwp_tablet_pad_v2_destroy(pad->proxy);
    m->used -= sizeof(*pad);
    free(pad);
}
static void tablet_forget_surface(struct pointer_seat *seat, struct gb_surface *surface)
{
    for (struct tablet_tool *tool = seat->tablet_tools; tool; tool = tool->next)
        if (tool->focus == surface)
            tablet_tool_cancel(tool);
}
static bool tablet_has_surface(const struct pointer_seat *seat, const struct gb_surface *surface)
{
    for (const struct tablet_tool *tool = seat->tablet_tools; tool; tool = tool->next)
        if (!tool->removed && tool->focus == surface)
            return true;
    return false;
}
static struct tablet_tool *tablet_find_tool(struct pointer_seat *seat, uint64_t device)
{
    for (struct tablet_tool *tool = seat->tablet_tools; tool; tool = tool->next)
        if (!tool->removed && tool->device == device)
            return tool;
    return nullptr;
}
static bool tablet_seat_busy(const struct pointer_seat *seat)
{
    return seat->tablet_seat || seat->tablets || seat->tablet_tools || seat->tablet_pads;
}
static bool tablet_any_seat_busy(const struct gb_shell *s)
{
    if (!s->input)
        return false;
    for (const struct pointer_seat *seat = s->input->seats; seat; seat = seat->next)
        if (tablet_seat_busy(seat))
            return true;
    return false;
}
static bool tablet_seat_needs_work(const struct pointer_seat *seat)
{
    struct gb_shell *s = seat->memory->shell;
    if ((seat->tablet_seat != nullptr) != tablet_wanted(seat))
        return true;
    bool retire_all = !tablet_wanted(seat);
    if (retire_all && (seat->tablets || seat->tablet_tools || seat->tablet_pads))
        return true;
    for (const struct tablet_device *t = seat->tablets; t; t = t->next)
        if (t->removed)
            return true;
    for (const struct tablet_pad *p = seat->tablet_pads; p; p = p->next)
        if (p->removed)
            return true;
    for (const struct tablet_tool *tool = seat->tablet_tools; tool; tool = tool->next) {
        if (tool->removed)
            return true;
        if (!tool->cursor && s->managers[CURSOR].proxy && !s->error)
            return true;
        if (tool->cursor && !s->managers[CURSOR].proxy)
            return true;
        if (tool->cursor && tool->cursor_dirty && tool->serial_valid && tool->focus && !s->error)
            return true;
    }
    return false;
}
/* Returns 1 when one protocol step ran, 0 when no tablet work was due, or <0 on error/-EAGAIN. */
static int tablet_seat_step(struct pointer_seat *seat)
{
    struct gb_shell *s = seat->memory->shell;
    bool wanted = tablet_wanted(seat);
    for (struct tablet_tool **link = &seat->tablet_tools; *link; link = &(*link)->next) {
        struct tablet_tool *tool = *link;
        if (tool->removed || !wanted) {
            int r = credit(s, tool->cursor ? 16u : 8u);
            if (r)
                return r;
            tablet_tool_cancel(tool);
            if (tool->cursor)
                wp_cursor_shape_device_v1_destroy(tool->cursor);
            zwp_tablet_tool_v2_destroy(tool->proxy);
            *link = tool->next;
            seat->memory->used -= sizeof(*tool);
            free(tool);
            pointer_revision(seat->memory);
            return 1;
        }
        if (tool->cursor && !s->managers[CURSOR].proxy) {
            int r = credit(s, 8);
            if (r)
                return r;
            wp_cursor_shape_device_v1_destroy(tool->cursor);
            tool->cursor = nullptr;
            tool->cursor_dirty = false;
            return 1;
        }
    }
    for (struct tablet_pad **link = &seat->tablet_pads; *link; link = &(*link)->next) {
        struct tablet_pad *pad = *link;
        if (pad->removed || !wanted) {
            int r = credit(s, tablet_pad_destroy_bytes(pad));
            if (r)
                return r;
            *link = pad->next;
            tablet_pad_destroy_now(seat, pad);
            return 1;
        }
    }
    for (struct tablet_device **link = &seat->tablets; *link; link = &(*link)->next) {
        struct tablet_device *tab = *link;
        if (tab->removed || !wanted) {
            int r = credit(s, 8);
            if (r)
                return r;
            zwp_tablet_v2_destroy(tab->proxy);
            *link = tab->next;
            seat->memory->used -= sizeof(*tab);
            free(tab);
            return 1;
        }
    }
    if (seat->tablet_seat && !wanted) {
        int r = credit(s, 8);
        if (r)
            return r;
        zwp_tablet_seat_v2_destroy(seat->tablet_seat);
        seat->tablet_seat = nullptr;
        return 1;
    }
    if (!seat->tablet_seat && wanted) {
        int r = credit(s, 16);
        if (r)
            return r;
        seat->tablet_seat =
            zwp_tablet_manager_v2_get_tablet_seat(s->managers[TABLET_MANAGER].proxy, seat->proxy);
        if (!seat->tablet_seat)
            return -ENOMEM;
        if (zwp_tablet_seat_v2_add_listener(seat->tablet_seat, &tablet_seat_listener, seat))
            abort();
        return 1;
    }
    for (struct tablet_tool *tool = seat->tablet_tools; tool; tool = tool->next) {
        if (!tool->cursor && s->managers[CURSOR].proxy && !s->error) {
            int r = credit(s, 16);
            if (r)
                return r;
            tool->cursor = wp_cursor_shape_manager_v1_get_tablet_tool_v2(s->managers[CURSOR].proxy,
                                                                         tool->proxy);
            if (!tool->cursor)
                return -ENOMEM;
            return 1;
        }
        if (tool->cursor && tool->cursor_dirty && tool->serial_valid && tool->focus && !s->error) {
            int r = credit(s, 16);
            if (r)
                return r;
            wp_cursor_shape_device_v1_set_shape(tool->cursor, tool->serial,
                                                cursor_shape_for_version(s, tool->desired_shape));
            tool->cursor_dirty = false;
            return 1;
        }
    }
    return 0;
}
#endif
