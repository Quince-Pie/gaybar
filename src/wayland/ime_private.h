/* text-input-v3 v2 shares wl_seat but has its own enter/leave authority.
 * The same seat can receive input-method commits without a physical keyboard. */
struct ime_seat {
    struct pointer_seat *seat;
    struct zwp_text_input_v3 *proxy;
    struct gb_composition *pending;
    struct gb_preedit *visible;
    struct gb_surface *focus;
    struct ime_seat *next, **link;
    struct gb_pointer_snapshot active, group;
    struct gb_text_target target;
    struct gb_ime_serial serial;
    struct gb_cursor_rect sent, desired;
    bool external, announced_rect;
    bool dirty, retire, waiting_geometry, withdrawn;
};
static bool ime_wanted(const struct pointer_seat *seat)
{
    struct gb_shell *s = seat->memory->shell;
    return seat->active && seat->proxy && !seat->memory->closing && !s->error && s->keyboards &&
           s->composition_pool && s->text_views && s->managers[TEXT_INPUT].proxy &&
           seat->denied_keyboard_revision != gb_keyboards_space_revision(s->keyboards) &&
           seat->denied_ime_revision != gb_composition_space_revision(s->composition_pool);
}
static void ime_release_snapshot(struct gb_pointer_snapshot *snap)
{
    if (snap->owner)
        snap->release(snap->owner);
    *snap = (struct gb_pointer_snapshot){};
}
static void ime_mark(struct gb_surface *v)
{
    if (!v || v->status.closed || v->shell->stopping)
        return;
    if (v->ime_generation == UINT64_MAX) {
        v->shell->error = -EOVERFLOW;
        return;
    }
    ++v->ime_generation;
    changed(v, GB_SURFACE_COMPOSITION);
}
static void ime_visible(struct ime_seat *i, struct gb_preedit *image)
{
    struct gb_bytes a = gb_preedit_bytes(i->visible), b = gb_preedit_bytes(image);
    if (a.length == b.length && (!a.length || !memcmp(a.data, b.data, a.length))) {
        gb_preedit_release(image);
        return;
    }
    gb_preedit_release(i->visible);
    i->visible = image;
    ime_mark(i->focus);
}
static void ime_reset(struct ime_seat *i)
{
    gb_composition_reset(i->pending);
    ime_release_snapshot(&i->group);
    ime_release_snapshot(&i->active);
    i->target = (struct gb_text_target){};
    i->sent = (struct gb_cursor_rect){};
    i->withdrawn = false;
    ime_visible(i, nullptr);
}
static void ime_leave_field(struct ime_seat *i)
{
    if (i->link) {
        *i->link = i->next;
        if (i->next)
            i->next->link = i->link;
        i->link = nullptr;
        i->next = nullptr;
    }
    struct gb_surface *v = i->focus;
    i->focus = nullptr;
    if (i->visible)
        ime_mark(v);
    ime_reset(i);
    gb_ime_left(&i->serial);
    i->dirty = i->waiting_geometry = false;
    if (v)
        autohide_surface_activity(v);
}
static void ime_manager_lost(struct gb_shell *s)
{
    if (!s->input)
        return;
    for (struct pointer_seat *seat = s->input->seats; seat; seat = seat->next)
        if (seat->ime) {
            ime_leave_field(seat->ime);
            seat->ime->retire = true;
            pointer_queue(seat);
        }
}
static bool ime_live(const struct ime_seat *i, struct zwp_text_input_v3 *proxy)
{
    return i && i->proxy == proxy && !i->retire && ime_wanted(i->seat);
}
static void ime_enter(void *data, struct zwp_text_input_v3 *proxy, struct wl_surface *surface)
{
    struct ime_seat *i = data;
    if (!ime_live(i, proxy))
        return;
    ime_leave_field(i);
    struct gb_surface *v = pointer_surface(i->seat, surface);
    if (!v || !v->text_input)
        return;
    i->focus = v;
    struct ime_seat **link = &v->ime_focus;
    while (*link && (*link)->seat->identity < i->seat->identity)
        link = &(*link)->next;
    i->next = *link;
    i->link = link;
    if (*link)
        (*link)->link = &i->next;
    *link = i;
    i->dirty = true;
    autohide_surface_activity(v);
    pointer_queue(i->seat);
}
static void ime_leave(void *data, struct zwp_text_input_v3 *proxy, struct wl_surface *surface)
{
    struct ime_seat *i = data;
    if (ime_live(i, proxy) && i->focus && i->focus->proxy == surface)
        ime_leave_field(i);
}
static struct gb_text_target ime_capture(struct ime_seat *i, struct gb_pointer_snapshot *snap)
{
    *snap = (struct gb_pointer_snapshot){};
    struct gb_surface *v = i->focus;
    if (!v || !v->pointer_source.text_target || input_capture(i->seat->memory, v, snap) ||
        !snap->owner)
        return (struct gb_text_target){};
    return v->pointer_source.text_target(snap->owner);
}
static bool ime_group(struct ime_seat *i, struct zwp_text_input_v3 *p)
{
    if (!ime_live(i, p) || !i->focus || !i->serial.activation || i->withdrawn)
        return false;
    if (i->group.owner)
        return true;
    struct gb_pointer_snapshot snap;
    if (!gb_text_target_equal(ime_capture(i, &snap), i->target))
        return false;
    i->group = snap;
    snap.acquire(snap.owner);
    return true;
}
static struct gb_bytes ime_string(const char *s)
{
    return (struct gb_bytes){(const uint8_t *)s, s ? (uint32_t)strlen(s) : 0};
}
static bool ime_concealed(struct gb_text_target t)
{
    return t.purpose == ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD ||
           t.purpose == ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PIN;
}
static void ime_preedit(void *data, struct zwp_text_input_v3 *p, const char *s, int32_t a,
                        int32_t b)
{
    struct ime_seat *i = data;
    if (!ime_concealed(i->target) && ime_group(i, p))
        gb_composition_preedit(i->pending, ime_string(s), a, b);
}
static void ime_commit_string(void *data, struct zwp_text_input_v3 *p, const char *s)
{
    struct ime_seat *i = data;
    if (ime_group(i, p))
        gb_composition_commit(i->pending, ime_string(s));
}
static void ime_delete(void *data, struct zwp_text_input_v3 *p, uint32_t a, uint32_t b)
{
    struct ime_seat *i = data;
    if (ime_group(i, p))
        gb_composition_delete(i->pending, a, b);
}
static void ime_hint(void *data, struct zwp_text_input_v3 *p, uint32_t a, uint32_t b, uint32_t hint)
{
    struct ime_seat *i = data;
    if (!ime_concealed(i->target) && ime_group(i, p))
        gb_composition_hint(i->pending, a, b, hint);
}
static void ime_action(void *data, struct zwp_text_input_v3 *p, uint32_t action, uint32_t serial)
{
    (void)data;
    (void)p;
    (void)action;
    (void)serial; /* The terminal advertises no submit action. */
}
static void ime_language(void *data, struct zwp_text_input_v3 *p, const char *language)
{
    (void)data;
    (void)p;
    (void)language;
}
static void ime_done_event(void *data, struct zwp_text_input_v3 *p, uint32_t serial)
{
    struct ime_seat *i = data;
    struct gb_pointer_snapshot now;
    if (!ime_live(i, p) || i->withdrawn || !gb_ime_done(&i->serial, serial) ||
        !gb_text_target_equal(ime_capture(i, &now), i->target)) {
        gb_composition_reset(i->pending);
        ime_release_snapshot(&i->group);
        return;
    }
    struct gb_composition_edit e = gb_composition_done(i->pending);
    int r = e.commit_error;
    if (!r && e.commit.length) {
        uint64_t ns;
        r = gb_sys_monotonic(&ns);
        if (!r)
            r = gb_key_device_text(i->seat->keys, i->group.owner ? &i->group : &now,
                                   i->focus->identity, e.commit, ns);
    }
    gb_composition_reset(i->pending); /* End the commit text loan. */
    ime_release_snapshot(&i->group);
    if (r || e.preedit_error)
        fprintf(stderr, "gaybar: input method seat %llu transaction errors %d/%d\n",
                (unsigned long long)i->seat->identity, r, e.preedit_error);
    if (r) {
        gb_preedit_release(e.preedit);
        e.preedit = nullptr;
    }
    ime_visible(i, e.preedit);
    if (i->serial.feedback) {
        i->dirty = true;
        pointer_queue(i->seat);
    }
}
static const struct zwp_text_input_v3_listener ime_listener = {.enter = ime_enter,
                                                               .leave = ime_leave,
                                                               .preedit_string = ime_preedit,
                                                               .commit_string = ime_commit_string,
                                                               .delete_surrounding_text =
                                                                   ime_delete,
                                                               .done = ime_done_event,
                                                               .action = ime_action,
                                                               .language = ime_language,
                                                               .preedit_hint = ime_hint};
static int ime_create_seat(struct pointer_seat *seat)
{
    struct gb_shell *s = seat->memory->shell;
    struct gb_composition *composition;
    void *tail;
    int r = gb_composition_create_extra(&composition, s->composition_pool, sizeof(struct ime_seat),
                                        &tail);
    if (r)
        return r;
    struct ime_seat *i = tail;
    i->seat = seat;
    i->pending = composition;
    i->proxy = zwp_text_input_manager_v3_get_text_input(s->managers[TEXT_INPUT].proxy, seat->proxy);
    if (!i->proxy) {
        gb_composition_destroy(&composition);
        return -ENOMEM;
    }
    if (zwp_text_input_v3_add_listener(i->proxy, &ime_listener, i))
        abort();
    seat->ime = i;
    return 0;
}
static void ime_destroy_seat(struct pointer_seat *seat)
{
    struct ime_seat *i = seat->ime;
    ime_leave_field(i);
    zwp_text_input_v3_destroy(i->proxy);
    seat->ime = nullptr;
    struct gb_composition *pending = i->pending;
    gb_composition_destroy(&pending);
}
static bool ime_rollover(struct ime_seat *i)
{
    if (i->serial.commits != UINT32_MAX)
        return false;
    i->retire = true;
    ime_leave_field(i);
    pointer_queue(i->seat);
    return true;
}
static void ime_send_commit(struct ime_seat *i, enum gb_ime_request kind)
{
    if (gb_ime_sent(&i->serial, kind))
        abort();
    zwp_text_input_v3_commit(i->proxy);
}
static void ime_send_rect(struct ime_seat *i, struct gb_cursor_rect r)
{
    struct gb_cursor_rect wl = r;
    if (i->focus && i->focus->ui_scale && i->focus->ui_scale != 120u && r.width > 0 &&
        r.height > 0) {
        double u = gb_scale_factor(i->focus->ui_scale);
        double x0 = floor((double)r.x * u), y0 = floor((double)r.y * u);
        double x1 = ceil((double)((int64_t)r.x + r.width) * u);
        double y1 = ceil((double)((int64_t)r.y + r.height) * u);
        int32_t ix0 = x0 <= (double)INT32_MIN       ? INT32_MIN
                      : x0 >= (double)INT32_MAX - 1 ? INT32_MAX - 1
                                                    : (int32_t)x0;
        int32_t iy0 = y0 <= (double)INT32_MIN       ? INT32_MIN
                      : y0 >= (double)INT32_MAX - 1 ? INT32_MAX - 1
                                                    : (int32_t)y0;
        int32_t ix1 = x1 <= (double)ix0 + 1     ? ix0 + 1
                      : x1 >= (double)INT32_MAX ? INT32_MAX
                                                : (int32_t)x1;
        int32_t iy1 = y1 <= (double)iy0 + 1     ? iy0 + 1
                      : y1 >= (double)INT32_MAX ? INT32_MAX
                                                : (int32_t)y1;
        wl = (struct gb_cursor_rect){ix0, iy0, ix1 - ix0, iy1 - iy0};
    }
    zwp_text_input_v3_set_cursor_rectangle(i->proxy, wl.x, wl.y, wl.width, wl.height);
    i->sent = r;
}
static bool ime_features_changed(const struct ime_seat *i)
{
    return i->seat->memory->shell->managers[TEXT_INPUT].version >= 2 &&
           i->announced_rect != (i->desired.height > 0) && !i->visible && !i->group.owner;
}
static void ime_configure(struct ime_seat *i, enum gb_ime_request kind)
{
    zwp_text_input_v3_enable(i->proxy);
    i->announced_rect = i->desired.height > 0;
    bool v2 = i->seat->memory->shell->managers[TEXT_INPUT].version >= 2;
    uint32_t hints = ime_concealed(i->target) ? ZWP_TEXT_INPUT_V3_CONTENT_HINT_HIDDEN_TEXT |
                                                    ZWP_TEXT_INPUT_V3_CONTENT_HINT_SENSITIVE_DATA
                     : (v2 && i->announced_rect) ? ZWP_TEXT_INPUT_V3_CONTENT_HINT_PREEDIT_SHOWN
                                                 : 0;
    zwp_text_input_v3_set_content_type(i->proxy, hints, i->target.purpose);
    i->sent = (struct gb_cursor_rect){};
    if (i->announced_rect)
        ime_send_rect(i, i->desired);
    ime_send_commit(i, kind);
}
static int ime_update_field(struct ime_seat *i)
{
    if (!i->focus || ime_rollover(i)) {
        i->dirty = false;
        return 0;
    }
    struct gb_surface *v = i->focus;
    struct gb_pointer_snapshot snap;
    struct gb_text_target t = ime_capture(i, &snap);
    if (i->serial.activation && (i->withdrawn || !gb_text_target_equal(t, i->target))) {
        int r = credit(v->shell, 16);
        if (r)
            return r;
        zwp_text_input_v3_disable(i->proxy);
        ime_send_commit(i, GB_IME_DISABLE);
        ime_reset(i);
        if (ime_rollover(i))
            return 0;
    }
    if (!i->serial.activation && t.epoch) {
        if (t.anchored && !gb_text_target_equal(v->caret_target, t)) {
            i->dirty = false;
            if (!i->waiting_geometry) {
                i->waiting_geometry = true;
                changed(v, GB_SURFACE_COMPOSITION);
            }
            return 0;
        }
        i->waiting_geometry = false;
        int r = credit(v->shell, 64);
        if (r)
            return r;
        i->active = snap;
        snap.acquire(snap.owner);
        i->target = t;
        i->desired =
            gb_text_target_equal(v->caret_target, t) ? v->caret : (struct gb_cursor_rect){};
        ime_configure(i, GB_IME_ENABLE);
        if (i->desired.height > 0)
            wl_surface_commit(v->proxy);
    } else if (i->serial.activation && i->serial.feedback && ime_features_changed(i)) {
        int r = credit(v->shell, 64);
        if (r)
            return r;
        /* The first rectangle may become available after the terminal boots.
         * Refresh idle capabilities with enable. The logical editable target
         * and the eligibility of its earlier application edits are unchanged. */
        ime_configure(i, GB_IME_UPDATE);
        if (i->announced_rect)
            wl_surface_commit(v->proxy);
    } else if (i->serial.activation && i->serial.feedback &&
               memcmp(&i->sent, &i->desired, sizeof(i->sent))) {
        int r = credit(v->shell, 52);
        if (r)
            return r;
        if (i->external)
            zwp_text_input_v3_set_text_change_cause(i->proxy, ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
        ime_send_rect(i, i->desired);
        ime_send_commit(i, GB_IME_UPDATE);
        wl_surface_commit(v->proxy);
    }
    i->dirty = false;
    return 0;
}
void gb_surface_text_changed(struct gb_surface *v)
{
    if (!v || v->status.closed || !v->ime_focus)
        return;
    struct gb_pointer_snapshot snap;
    struct gb_text_target target = ime_capture(v->ime_focus, &snap);
    for (struct ime_seat *i = v->ime_focus; i; i = i->next) {
        bool same = gb_text_target_equal(i->target, target);
        if (i->serial.activation && same && !i->withdrawn && !i->dirty)
            continue;
        if (!i->serial.activation && !target.epoch && !i->dirty)
            continue;
        if (i->serial.activation && !i->withdrawn && !same) {
            /* Revoke at publication. A later change back to the same target
             * before the writable turn still needs a new activation. */
            i->withdrawn = true;
            gb_composition_reset(i->pending);
            ime_release_snapshot(&i->group);
            ime_visible(i, nullptr);
        }
        i->dirty = true;
        pointer_queue(i->seat);
    }
}
bool gb_surface_text_available(const struct gb_surface *v)
{
    return v && v->text_input && v->shell->composition_pool && v->shell->managers[TEXT_INPUT].proxy;
}
uint64_t gb_surface_preedit_generation(const struct gb_surface *v)
{
    return v ? v->ime_generation : 0;
}
int gb_surface_preedit_verify(const struct gb_surface *v, struct gb_text_target target,
                              struct gb_bytes positions)
{
    if (!v || (positions.length && !positions.data))
        return -EINVAL;
    for (const struct ime_seat *i = v->ime_focus; i; i = i->next) {
        if (!i->visible || i->withdrawn || !gb_text_target_equal(i->target, target))
            continue;
        if (positions.length < 24 || gb_get_u64(positions.data) != i->seat->identity)
            return -EPROTO;
        positions.data += 24;
        positions.length -= 24;
    }
    return positions.length ? -EPROTO : 0;
}
int gb_surface_preedit_size(const struct gb_surface *v, struct gb_text_target t, uint32_t *out,
                            uint32_t *count)
{
    if (!v || !out || !count)
        return -EINVAL;
    uint32_t size = 0, n = 0;
    for (const struct ime_seat *i = v->ime_focus; i; i = i->next)
        if (i->visible && gb_text_target_equal(t, i->target)) {
            if (ckd_add(&size, size, 8u) ||
                ckd_add(&size, size, gb_preedit_bytes(i->visible).length))
                return -EOVERFLOW;
            ++n;
        }
    *out = size;
    *count = n;
    return 0;
}
int gb_surface_preedit_write(const struct gb_surface *v, struct gb_text_target t, uint8_t *out,
                             uint32_t left)
{
    if (!v || (!out && left))
        return -EINVAL;
    for (const struct ime_seat *i = v->ime_focus; i; i = i->next)
        if (i->visible && gb_text_target_equal(t, i->target)) {
            struct gb_bytes bytes = gb_preedit_bytes(i->visible);
            if (left < 8 || bytes.length > left - 8)
                return -ENOSPC;
            gb_put_u64(out, i->seat->identity);
            memcpy(out + 8, bytes.data, bytes.length);
            out += 8 + bytes.length;
            left -= 8 + bytes.length;
        }
    return left ? -EINVAL : 0;
}
/* The parent buffer and callback already hold outbound credit. Eligible
 * rectangles are committed just before the same wl_surface.commit. A seat
 * awaiting a matching done or transport credit retains its desired position. */
static void ime_frame_rects(struct gb_surface *v, struct gb_text_target t,
                            struct gb_cursor_rect base, struct gb_bytes positions)
{
    bool external = memcmp(&v->caret, &base, sizeof(base)) != 0;
    v->caret = base;
    v->caret_target = t;
    for (struct ime_seat *i = v->ime_focus; i; i = i->next) {
        if (!i->serial.activation || i->withdrawn || !gb_text_target_equal(i->target, t))
            continue;
        while (positions.length >= 24 && gb_get_u64(positions.data) < i->seat->identity) {
            positions.data += 24;
            positions.length -= 24;
        }
        i->desired = positions.length >= 24 && gb_get_u64(positions.data) == i->seat->identity
                         ? gb_cursor_rect_read(positions.data + 8)
                         : base;
        i->external = external;
        if (i->serial.feedback && ime_features_changed(i)) {
            if (i->serial.commits == UINT32_MAX || credit(v->shell, 56)) {
                i->dirty = true;
                pointer_queue(i->seat);
            } else
                ime_configure(i, GB_IME_UPDATE);
            continue;
        }
        if (!memcmp(&i->sent, &i->desired, sizeof(i->sent)) || !i->serial.feedback)
            continue;
        if (i->serial.commits == UINT32_MAX || credit(v->shell, external ? 44 : 32)) {
            i->dirty = true;
            pointer_queue(i->seat);
            continue;
        }
        if (external)
            zwp_text_input_v3_set_text_change_cause(i->proxy, ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
        ime_send_rect(i, i->desired);
        ime_send_commit(i, GB_IME_UPDATE);
    }
}
