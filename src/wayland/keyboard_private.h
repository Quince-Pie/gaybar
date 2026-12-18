/* The seat and layer surface share the shell's one Wayland event queue. */
static bool keyboard_wanted(const struct pointer_seat *s)
{
    return s->active && s->proxy && !s->memory->closing && !s->memory->shell->error &&
           s->memory->shell->keyboards && s->memory->shell->keyboard_views &&
           s->denied_keyboard_revision !=
               gb_keyboards_space_revision(s->memory->shell->keyboards) &&
           (s->capabilities & WL_SEAT_CAPABILITY_KEYBOARD);
}
static bool keyboard_live(const struct pointer_seat *s, struct wl_keyboard *keyboard)
{
    return s->keyboard == keyboard && !s->keyboard_lost && keyboard_wanted(s);
}
static void keyboard_unfocus(struct pointer_seat *s)
{
    struct gb_surface *old = s->key_focus;
    s->key_focus = nullptr;
    gb_key_device_focus(s->keys, 0);
    if (old)
        autohide_surface_activity(old);
}
static int keyboard_refresh(void *data, const struct gb_key_event *original,
                            struct gb_pointer_snapshot *out)
{
    struct pointer_seat *s = data;
    struct gb_surface *v = s->key_focus;
    if (!v || v->identity != original->surface || !keyboard_live(s, s->keyboard))
        return 0;
    int r = input_capture(s->memory, v, out);
    if (r || !out->owner || out->acquire != original->snapshot.acquire ||
        out->release != original->snapshot.release)
        return r;
    return out->owner == original->snapshot.owner ||
           (v->pointer_source.same_key_target &&
            v->pointer_source.same_key_target(original->snapshot.owner, out->owner,
                                              original->code));
}
static void keyboard_map(void *data, struct wl_keyboard *keyboard, uint32_t format, int fd,
                         uint32_t size)
{
    struct pointer_seat *s = data;
    if (!keyboard_live(s, keyboard)) {
        close(fd);
        return;
    }
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || !size) {
        close(fd);
        fd = -1;
    }
    gb_key_device_map(s->keys, fd, size);
}
static void keyboard_enter(void *data, struct wl_keyboard *keyboard, uint32_t serial,
                           struct wl_surface *surface, struct wl_array *held)
{
    (void)held; /* Held on enter has no press authority in this focus. */
    struct pointer_seat *s = data;
    if (!keyboard_live(s, keyboard))
        return;
    s->last_input_serial = serial;
    s->has_input_serial = true;
    struct gb_surface *v = pointer_surface(s, surface);
    s->key_focus = v && v->keyboard_input ? v : nullptr;
    gb_key_device_focus(s->keys, s->key_focus ? v->identity : 0);
    if (s->key_focus)
        autohide_surface_activity(s->key_focus);
}
static void keyboard_leave(void *data, struct wl_keyboard *keyboard, uint32_t serial,
                           struct wl_surface *surface)
{
    (void)serial;
    struct pointer_seat *s = data;
    if (keyboard_live(s, keyboard) && s->key_focus && s->key_focus->proxy == surface)
        keyboard_unfocus(s);
}
static void keyboard_key(void *data, struct wl_keyboard *keyboard, uint32_t serial, uint32_t time,
                         uint32_t code, uint32_t state)
{
    struct pointer_seat *s = data;
    if (!keyboard_live(s, keyboard))
        return;
    s->last_input_serial = serial;
    s->has_input_serial = true;
    if (!s->key_focus)
        return;
    autohide_surface_activity(s->key_focus);
    struct gb_pointer_snapshot snapshot;
    uint64_t now;
    int r = input_capture(s->memory, s->key_focus, &snapshot);
    if (!r)
        r = gb_sys_monotonic(&now);
    if (!r)
        r = gb_key_device_event(s->keys, &snapshot, code, state, time, serial, now);
    else
        (void)gb_key_device_event(s->keys, nullptr, code, state, time, serial, 0);
    if (r)
        fprintf(stderr, "gaybar: failed to receive focused keyboard input (%d)\n", r);
}
static void keyboard_modifiers(void *data, struct wl_keyboard *keyboard, uint32_t serial,
                               uint32_t depressed, uint32_t latched, uint32_t locked,
                               uint32_t group)
{
    (void)serial;
    struct pointer_seat *s = data;
    if (keyboard_live(s, keyboard))
        gb_key_device_modifiers(s->keys, depressed, latched, locked, group);
}
static void keyboard_repeat(void *data, struct wl_keyboard *keyboard, int32_t rate, int32_t delay)
{
    struct pointer_seat *s = data;
    if (keyboard_live(s, keyboard))
        gb_key_device_repeat(s->keys, rate, delay);
}
static const struct wl_keyboard_listener keyboard_listener = {keyboard_map,       keyboard_enter,
                                                              keyboard_leave,     keyboard_key,
                                                              keyboard_modifiers, keyboard_repeat};
