#ifndef GAYBAR_WAYLAND_CLIPBOARD_PRIVATE_H
#define GAYBAR_WAYLAND_CLIPBOARD_PRIVATE_H
/* Non-blocking Wayland clipboard over wl_data_device_manager v3 and io_uring.
 * Outbound copy streams immutable refcounted UTF-8 payloads via GB_IO_WRITE;
 * inbound paste streams offer pipes via GB_IO_READ up to CLIP_MAX_PASTE_BYTES,
 * validates UTF-8 and re-checks target epoch authority before committing text. */
enum {
    CLIP_SEND_SLOTS = 8,
    CLIP_RECV_SLOTS = 8,
    CLIP_INITIAL_BUF = 4096,
    CLIP_MAX_PASTE_BYTES = 65536
};
static constexpr uint64_t CLIP_TIMEOUT_NS = UINT64_C(5000000000);
struct clip_payload {
    uint32_t references, length;
    uint8_t data[];
};
struct clip_offer {
    struct clip_offer *next;
    struct pointer_seat *seat;
    struct wl_data_offer *proxy;
    uint8_t mime_priority;
    bool retired;
};
struct clip_send_slot {
    struct gb_event_sink sink;
    struct gb_shell *shell;
    struct clip_payload *payload;
    gb_source source;
    gb_ticket io, timer, io_cancel, timer_cancel;
    uint64_t owner;
    uint32_t offset;
    bool active, closing;
};
struct clip_recv_slot {
    struct gb_event_sink sink;
    struct gb_shell *shell;
    struct pointer_seat *seat;
    uint64_t surface_id;
    struct gb_text_target target;
    uint8_t *buf;
    uint32_t length, capacity;
    gb_source source;
    gb_ticket io, timer, io_cancel, timer_cancel;
    uint64_t owner;
    bool active, closing;
};
struct clipboard_manager {
    struct gb_reactor *reactor;
    uint64_t first_epoch;
    struct clip_send_slot sends[CLIP_SEND_SLOTS];
    struct clip_recv_slot recvs[CLIP_RECV_SLOTS];
};
static void clip_payload_release(struct clip_payload *p)
{
    if (p && !--p->references)
        free(p);
}
static bool clipboard_wanted(const struct pointer_seat *seat)
{
    struct gb_shell *s = seat->memory->shell;
    return s->clipboard && !s->stopping && seat->active && seat->proxy && !seat->memory->closing &&
           !s->error && s->managers[DATA_DEVICE_MANAGER].proxy &&
           has_global(s, s->managers[DATA_DEVICE_MANAGER].name);
}
static void clip_send_finish_check(struct clip_send_slot *slot)
{
    struct gb_reactor *r = slot->shell->clipboard->reactor;
    if (!slot->io && !slot->io_cancel && slot->source) {
        (void)gb_reactor_source_release(r, slot->owner, slot->source);
        slot->source = 0;
    }
    if (!slot->io && !slot->io_cancel && !slot->timer && !slot->timer_cancel && !slot->source) {
        clip_payload_release(slot->payload);
        slot->payload = nullptr;
        slot->offset = 0;
        slot->active = false;
        slot->closing = false;
    }
}
static void clip_send_abort(struct clip_send_slot *slot)
{
    if (!slot->active)
        return;
    slot->closing = true;
    struct gb_reactor *r = slot->shell->clipboard->reactor;
    if (slot->io && !slot->io_cancel)
        (void)gb_reactor_cancel(r, slot->owner, slot->io, slot, &slot->io_cancel);
    if (slot->timer && !slot->timer_cancel)
        (void)gb_reactor_cancel(r, slot->owner, slot->timer, slot, &slot->timer_cancel);
    clip_send_finish_check(slot);
}
static int clip_send_event(void *ctx, const struct gb_io_event *e)
{
    struct clip_send_slot *slot = ctx;
    struct gb_reactor *r = slot->shell->clipboard->reactor;
    if (e->owner != slot->owner)
        return -ESTALE;
    if (slot->io_cancel && e->ticket == slot->io_cancel) {
        slot->io_cancel = 0;
        int ret = gb_reactor_retire(r, slot->owner, e->ticket);
        clip_send_finish_check(slot);
        return ret;
    }
    if (slot->timer_cancel && e->ticket == slot->timer_cancel) {
        slot->timer_cancel = 0;
        int ret = gb_reactor_retire(r, slot->owner, e->ticket);
        clip_send_finish_check(slot);
        return ret;
    }
    if (slot->timer && e->ticket == slot->timer) {
        slot->timer = 0;
        int ret = gb_reactor_retire(r, slot->owner, e->ticket);
        if (!e->result)
            clip_send_abort(slot);
        else
            clip_send_finish_check(slot);
        return ret;
    }
    if (!slot->io || e->ticket != slot->io)
        return -ESTALE;
    slot->io = 0;
    int ret = gb_reactor_retire(r, slot->owner, e->ticket);
    if (ret) {
        clip_send_abort(slot);
        return ret;
    }
    if (!slot->closing && e->result > 0) {
        slot->offset += (uint32_t)e->result;
        if (slot->offset < slot->payload->length) {
            uint32_t left = slot->payload->length - slot->offset;
            if (!gb_reactor_io(r, slot->owner, slot->source, GB_IO_WRITE,
                               slot->payload->data + slot->offset, left, UINT64_MAX, 0, slot,
                               &slot->io))
                return 0;
        }
    }
    clip_send_abort(slot);
    return 0;
}
static void clip_recv_deliver(struct clip_recv_slot *slot)
{
    if (!slot->length || gb_utf8_portable_prefix(slot->buf, slot->length) != slot->length)
        return;
    struct gb_shell *s = slot->shell;
    struct pointer_seat *seat = slot->seat;
    if (s->stopping || !seat || !seat->active || seat->memory->closing || !seat->keys)
        return;
    struct gb_surface *v = nullptr;
    for (struct gb_surface *cur = s->surfaces; cur; cur = cur->next)
        if (cur->identity == slot->surface_id && !cur->status.closed) {
            v = cur;
            break;
        }
    if (!v || !v->pointer_source.text_target)
        return;
    if (seat->key_focus != v && (!seat->ime || seat->ime->focus != v))
        return;
    struct gb_pointer_snapshot snap;
    if (input_capture(seat->memory, v, &snap) || !snap.owner)
        return;
    struct gb_text_target now_target = v->pointer_source.text_target(snap.owner);
    if (!gb_text_target_equal(now_target, slot->target))
        return;
    uint64_t ns;
    if (gb_sys_monotonic(&ns))
        return;
    (void)gb_key_device_text(seat->keys, &snap, v->identity,
                             (struct gb_bytes){slot->buf, slot->length}, ns);
}
static void clip_recv_finish_check(struct clip_recv_slot *slot)
{
    struct gb_reactor *r = slot->shell->clipboard->reactor;
    if (!slot->io && !slot->io_cancel && slot->source) {
        (void)gb_reactor_source_release(r, slot->owner, slot->source);
        slot->source = 0;
    }
    if (!slot->io && !slot->io_cancel && !slot->timer && !slot->timer_cancel && !slot->source) {
        free(slot->buf);
        slot->buf = nullptr;
        slot->length = slot->capacity = 0;
        slot->surface_id = 0;
        slot->target = (struct gb_text_target){};
        if (slot->seat) {
            pointer_seat_release(slot->seat);
            slot->seat = nullptr;
        }
        slot->active = false;
        slot->closing = false;
    }
}
static void clip_recv_abort(struct clip_recv_slot *slot)
{
    if (!slot->active)
        return;
    slot->closing = true;
    struct gb_reactor *r = slot->shell->clipboard->reactor;
    if (slot->io && !slot->io_cancel)
        (void)gb_reactor_cancel(r, slot->owner, slot->io, slot, &slot->io_cancel);
    if (slot->timer && !slot->timer_cancel)
        (void)gb_reactor_cancel(r, slot->owner, slot->timer, slot, &slot->timer_cancel);
    clip_recv_finish_check(slot);
}
static int clip_recv_event(void *ctx, const struct gb_io_event *e)
{
    struct clip_recv_slot *slot = ctx;
    struct gb_reactor *r = slot->shell->clipboard->reactor;
    if (e->owner != slot->owner)
        return -ESTALE;
    if (slot->io_cancel && e->ticket == slot->io_cancel) {
        slot->io_cancel = 0;
        int ret = gb_reactor_retire(r, slot->owner, e->ticket);
        clip_recv_finish_check(slot);
        return ret;
    }
    if (slot->timer_cancel && e->ticket == slot->timer_cancel) {
        slot->timer_cancel = 0;
        int ret = gb_reactor_retire(r, slot->owner, e->ticket);
        clip_recv_finish_check(slot);
        return ret;
    }
    if (slot->timer && e->ticket == slot->timer) {
        slot->timer = 0;
        int ret = gb_reactor_retire(r, slot->owner, e->ticket);
        if (!e->result)
            clip_recv_abort(slot);
        else
            clip_recv_finish_check(slot);
        return ret;
    }
    if (!slot->io || e->ticket != slot->io)
        return -ESTALE;
    slot->io = 0;
    int ret = gb_reactor_retire(r, slot->owner, e->ticket);
    if (ret) {
        clip_recv_abort(slot);
        return ret;
    }
    if (!slot->closing) {
        if (e->result == 0) {
            clip_recv_deliver(slot);
            clip_recv_abort(slot);
            return 0;
        }
        if (e->result > 0) {
            slot->length += (uint32_t)e->result;
            if (slot->length <= CLIP_MAX_PASTE_BYTES) {
                if (slot->length == slot->capacity) {
                    uint32_t next_cap = slot->capacity <= CLIP_MAX_PASTE_BYTES / 2
                                            ? slot->capacity * 2
                                            : CLIP_MAX_PASTE_BYTES + 1;
                    uint8_t *grown = realloc(slot->buf, next_cap);
                    if (grown) {
                        slot->buf = grown;
                        slot->capacity = next_cap;
                    }
                }
                if (slot->length < slot->capacity) {
                    if (!gb_reactor_io(r, slot->owner, slot->source, GB_IO_READ,
                                       slot->buf + slot->length, slot->capacity - slot->length,
                                       UINT64_MAX, 0, slot, &slot->io))
                        return 0;
                }
            }
        }
    }
    clip_recv_abort(slot);
    return 0;
}
static uint8_t clip_mime_rank(const char *mime)
{
    if (!mime)
        return 0;
    if (!strcmp(mime, "text/plain;charset=utf-8"))
        return 2;
    if (!strcmp(mime, "text/plain") || !strcmp(mime, "UTF8_STRING"))
        return 1;
    return 0;
}
static void data_offer_mime(void *data, struct wl_data_offer *proxy, const char *mime)
{
    struct clip_offer *offer = data;
    if (offer->proxy != proxy || offer->retired)
        return;
    uint8_t rank = clip_mime_rank(mime);
    if (rank > offer->mime_priority)
        offer->mime_priority = rank;
}
static void data_offer_source_actions(void *d, struct wl_data_offer *p, uint32_t a)
{
    (void)d;
    (void)p;
    (void)a;
}
static void data_offer_action(void *d, struct wl_data_offer *p, uint32_t a)
{
    (void)d;
    (void)p;
    (void)a;
}
static const struct wl_data_offer_listener clip_offer_listener = {
    data_offer_mime, data_offer_source_actions, data_offer_action};
static struct clip_offer *clip_find_offer(struct pointer_seat *seat, struct wl_data_offer *proxy)
{
    if (!proxy)
        return nullptr;
    for (struct clip_offer *o = seat->clip_offers; o; o = o->next)
        if (o->proxy == proxy && !o->retired)
            return o;
    return nullptr;
}
static void data_device_offer(void *data, struct wl_data_device *dev, struct wl_data_offer *id)
{
    struct pointer_seat *seat = data;
    if (seat->data_device != dev || !clipboard_wanted(seat)) {
        wl_data_offer_destroy(id);
        return;
    }
    struct pointer_memory *m = seat->memory;
    if (pointer_space(m, sizeof(struct clip_offer))) {
        wl_data_offer_destroy(id);
        pointer_error(seat, -ENOSPC);
        return;
    }
    struct clip_offer *o = calloc(1, sizeof(*o));
    if (!o) {
        wl_data_offer_destroy(id);
        pointer_error(seat, -ENOMEM);
        return;
    }
    m->used += sizeof(*o);
    o->seat = seat;
    o->proxy = id;
    o->next = seat->clip_offers;
    seat->clip_offers = o;
    if (wl_data_offer_add_listener(id, &clip_offer_listener, o))
        abort();
}
static void data_device_enter(void *data, struct wl_data_device *dev, uint32_t serial,
                              struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y,
                              struct wl_data_offer *id)
{
    (void)serial;
    (void)surface;
    (void)x;
    (void)y;
    struct pointer_seat *seat = data;
    if (seat->data_device != dev || !clipboard_wanted(seat))
        return;
    if (seat->dnd_offer && seat->dnd_offer != seat->selection_offer) {
        seat->dnd_offer->retired = true;
        pointer_queue(seat);
    }
    seat->dnd_offer = clip_find_offer(seat, id);
}
static void data_device_leave(void *data, struct wl_data_device *dev)
{
    struct pointer_seat *seat = data;
    if (seat->data_device != dev)
        return;
    if (seat->dnd_offer && seat->dnd_offer != seat->selection_offer) {
        seat->dnd_offer->retired = true;
        pointer_queue(seat);
    }
    seat->dnd_offer = nullptr;
}
static void data_device_motion(void *d, struct wl_data_device *dev, uint32_t t, wl_fixed_t x,
                               wl_fixed_t y)
{
    (void)d;
    (void)dev;
    (void)t;
    (void)x;
    (void)y;
}
static void data_device_drop(void *d, struct wl_data_device *dev)
{
    (void)d;
    (void)dev;
}
static void data_device_selection(void *data, struct wl_data_device *dev, struct wl_data_offer *id)
{
    struct pointer_seat *seat = data;
    if (seat->data_device != dev || !clipboard_wanted(seat))
        return;
    struct clip_offer *next = clip_find_offer(seat, id);
    if (seat->selection_offer && seat->selection_offer != next &&
        seat->selection_offer != seat->dnd_offer) {
        seat->selection_offer->retired = true;
        pointer_queue(seat);
    }
    seat->selection_offer = next;
}
static const struct wl_data_device_listener clip_device_listener = {
    data_device_offer,  data_device_enter, data_device_leave,
    data_device_motion, data_device_drop,  data_device_selection};
static void data_source_target(void *d, struct wl_data_source *s, const char *mime)
{
    (void)d;
    (void)s;
    (void)mime;
}
static void data_source_send(void *data, struct wl_data_source *src, const char *mime, int32_t fd)
{
    struct pointer_seat *seat = data;
    struct gb_shell *s = seat->memory->shell;
    if (seat->selection_source != src || !seat->selection_payload || !clipboard_wanted(seat) ||
        !clip_mime_rank(mime) || !seat->selection_payload->length) {
        close(fd);
        return;
    }
    struct clipboard_manager *cm = s->clipboard;
    struct clip_send_slot *slot = nullptr;
    for (unsigned i = 0; i < CLIP_SEND_SLOTS; ++i)
        if (!cm->sends[i].active) {
            slot = &cm->sends[i];
            break;
        }
    if (!slot) {
        close(fd);
        return;
    }
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
        close(fd);
        return;
    }
    uint64_t now, deadline;
    if (gb_sys_monotonic(&now) || ckd_add(&deadline, now, CLIP_TIMEOUT_NS)) {
        close(fd);
        return;
    }
    if (gb_reactor_source_adopt(cm->reactor, slot->owner, fd, &slot->source)) {
        close(fd);
        return;
    }
    slot->active = true;
    slot->closing = false;
    slot->offset = 0;
    slot->payload = seat->selection_payload;
    ++slot->payload->references;
    if (gb_reactor_at(cm->reactor, slot->owner, deadline, slot, &slot->timer) ||
        gb_reactor_io(cm->reactor, slot->owner, slot->source, GB_IO_WRITE, slot->payload->data,
                      slot->payload->length, UINT64_MAX, 0, slot, &slot->io)) {
        clip_send_abort(slot);
    }
}
static void data_source_cancelled(void *data, struct wl_data_source *src)
{
    struct pointer_seat *seat = data;
    if (seat->selection_source != src)
        return;
    if (!seat->retired_source) {
        seat->retired_source = src;
        seat->selection_source = nullptr;
    }
    if (!seat->selection_dirty) {
        clip_payload_release(seat->selection_payload);
        seat->selection_payload = nullptr;
    }
    pointer_queue(seat);
}
static void data_source_dnd_drop(void *d, struct wl_data_source *s)
{
    (void)d;
    (void)s;
}
static void data_source_dnd_finished(void *d, struct wl_data_source *s)
{
    (void)d;
    (void)s;
}
static void data_source_action(void *d, struct wl_data_source *s, uint32_t a)
{
    (void)d;
    (void)s;
    (void)a;
}
static const struct wl_data_source_listener clip_source_listener = {
    data_source_target,   data_source_send,         data_source_cancelled,
    data_source_dnd_drop, data_source_dnd_finished, data_source_action};
static bool clipboard_seat_busy(const struct pointer_seat *seat)
{
    return seat->data_device || seat->selection_source || seat->retired_source ||
           seat->clip_offers || seat->selection_payload;
}
static bool clipboard_any_seat_busy(const struct gb_shell *s)
{
    if (!s->input)
        return false;
    for (const struct pointer_seat *seat = s->input->seats; seat; seat = seat->next)
        if (clipboard_seat_busy(seat))
            return true;
    return false;
}
static bool clipboard_seat_needs_work(const struct pointer_seat *seat)
{
    bool wanted = clipboard_wanted(seat);
    if ((seat->data_device != nullptr) != wanted)
        return true;
    if (!wanted && clipboard_seat_busy(seat))
        return true;
    if (seat->retired_source)
        return true;
    for (const struct clip_offer *o = seat->clip_offers; o; o = o->next)
        if (o->retired)
            return true;
    if (wanted && seat->data_device && seat->selection_dirty)
        return true;
    return false;
}
static int clipboard_seat_step(struct pointer_seat *seat)
{
    struct gb_shell *s = seat->memory->shell;
    bool wanted = clipboard_wanted(seat);
    if (seat->retired_source) {
        int r = credit(s, 8);
        if (r)
            return r;
        wl_data_source_destroy(seat->retired_source);
        seat->retired_source = nullptr;
        return 1;
    }
    for (struct clip_offer **link = &seat->clip_offers; *link; link = &(*link)->next) {
        struct clip_offer *o = *link;
        if (o->retired || !wanted) {
            int r = credit(s, 8);
            if (r)
                return r;
            if (seat->selection_offer == o)
                seat->selection_offer = nullptr;
            if (seat->dnd_offer == o)
                seat->dnd_offer = nullptr;
            wl_data_offer_destroy(o->proxy);
            *link = o->next;
            seat->memory->used -= sizeof(*o);
            free(o);
            return 1;
        }
    }
    if (!wanted && seat->selection_source) {
        int r = credit(s, 8);
        if (r)
            return r;
        wl_data_source_destroy(seat->selection_source);
        seat->selection_source = nullptr;
        return 1;
    }
    if (!wanted && seat->selection_payload) {
        clip_payload_release(seat->selection_payload);
        seat->selection_payload = nullptr;
        seat->selection_dirty = false;
    }
    if (seat->data_device && !wanted) {
        int r = credit(s, 8);
        if (r)
            return r;
        wl_data_device_release(seat->data_device);
        seat->data_device = nullptr;
        return 1;
    }
    if (!seat->data_device && wanted) {
        int r = credit(s, 16);
        if (r)
            return r;
        seat->data_device = wl_data_device_manager_get_data_device(
            s->managers[DATA_DEVICE_MANAGER].proxy, seat->proxy);
        if (!seat->data_device)
            return -ENOMEM;
        if (wl_data_device_add_listener(seat->data_device, &clip_device_listener, seat))
            abort();
        return 1;
    }
    if (wanted && seat->data_device && seat->selection_dirty) {
        uint32_t need = (seat->selection_source ? 8u : 0u) + (seat->selection_payload ? 96u : 16u);
        int r = credit(s, need);
        if (r)
            return r;
        if (seat->selection_source) {
            wl_data_source_destroy(seat->selection_source);
            seat->selection_source = nullptr;
        }
        if (seat->selection_payload) {
            struct wl_data_source *src =
                wl_data_device_manager_create_data_source(s->managers[DATA_DEVICE_MANAGER].proxy);
            if (!src)
                return -ENOMEM;
            if (wl_data_source_add_listener(src, &clip_source_listener, seat))
                abort();
            wl_data_source_offer(src, "text/plain;charset=utf-8");
            wl_data_source_offer(src, "text/plain");
            wl_data_device_set_selection(seat->data_device, src, seat->last_input_serial);
            seat->selection_source = src;
        } else {
            wl_data_device_set_selection(seat->data_device, nullptr, seat->last_input_serial);
        }
        seat->selection_dirty = false;
        return 1;
    }
    return 0;
}
static void clipboard_stop(struct gb_shell *s)
{
    if (!s->clipboard)
        return;
    for (unsigned i = 0; i < CLIP_SEND_SLOTS; ++i)
        clip_send_abort(&s->clipboard->sends[i]);
    for (unsigned i = 0; i < CLIP_RECV_SLOTS; ++i)
        clip_recv_abort(&s->clipboard->recvs[i]);
}
static bool clipboard_stopped(const struct gb_shell *s)
{
    if (!s->clipboard)
        return true;
    for (unsigned i = 0; i < CLIP_SEND_SLOTS; ++i)
        if (s->clipboard->sends[i].active)
            return false;
    for (unsigned i = 0; i < CLIP_RECV_SLOTS; ++i)
        if (s->clipboard->recvs[i].active)
            return false;
    return !clipboard_any_seat_busy(s);
}
static void clipboard_destroy(struct gb_shell *s)
{
    free(s->clipboard);
    s->clipboard = nullptr;
}
int gb_shell_attach_clipboard(struct gb_shell *s, struct gb_reactor *reactor, uint64_t first_epoch)
{
    int r = owned(s);
    if (r || !reactor || !first_epoch || s->stopping || s->clipboard)
        return r ? r : -EINVAL;
    if (first_epoch > UINT64_MAX - (CLIP_SEND_SLOTS + CLIP_RECV_SLOTS))
        return -EOVERFLOW;
    struct clipboard_manager *cm = calloc(1, sizeof(*cm));
    if (!cm)
        return -ENOMEM;
    cm->reactor = reactor;
    cm->first_epoch = first_epoch;
    for (unsigned i = 0; i < CLIP_SEND_SLOTS; ++i) {
        cm->sends[i].sink.accept = clip_send_event;
        cm->sends[i].shell = s;
        cm->sends[i].owner = first_epoch + i;
    }
    for (unsigned i = 0; i < CLIP_RECV_SLOTS; ++i) {
        cm->recvs[i].sink.accept = clip_recv_event;
        cm->recvs[i].shell = s;
        cm->recvs[i].owner = first_epoch + CLIP_SEND_SLOTS + i;
    }
    s->clipboard = cm;
    pointer_queue_all(s, false);
    return 0;
}
int gb_shell_set_selection(struct gb_shell *s, uint64_t seat_id, const uint8_t *bytes,
                           uint32_t length)
{
    int r = owned(s);
    if (r)
        return r;
    if ((length && !bytes) || !s->clipboard || !s->input || s->stopping)
        return !s->clipboard ? -ENOTSUP : -EINVAL;
    if (length && gb_utf8_portable_prefix(bytes, length) != length)
        return -EILSEQ;
    struct pointer_seat *target = nullptr;
    for (struct pointer_seat *seat = s->input->seats; seat; seat = seat->next) {
        if (!seat->active || s->input->closing)
            continue;
        if (seat_id && seat->identity == seat_id) {
            target = seat;
            break;
        }
        if (!seat_id && (!target || (!target->has_input_serial && seat->has_input_serial)))
            target = seat;
    }
    if (!target)
        return -ENOENT;
    struct clip_payload *payload = nullptr;
    if (length) {
        size_t total;
        if (ckd_add(&total, sizeof(*payload), (size_t)length))
            return -EOVERFLOW;
        payload = malloc(total);
        if (!payload)
            return -ENOMEM;
        payload->references = 1;
        payload->length = length;
        memcpy(payload->data, bytes, length);
    }
    clip_payload_release(target->selection_payload);
    target->selection_payload = payload;
    target->selection_dirty = true;
    pointer_queue(target);
    return 0;
}
int gb_shell_paste_selection(struct gb_shell *s, uint64_t seat_id)
{
    int r = owned(s);
    if (r)
        return r;
    if (!s->clipboard || !s->input || s->stopping)
        return -ENOTSUP;
    struct pointer_seat *seat = nullptr;
    for (struct pointer_seat *cur = s->input->seats; cur; cur = cur->next) {
        if (!cur->active || s->input->closing)
            continue;
        if (seat_id && cur->identity == seat_id) {
            seat = cur;
            break;
        }
        if (!seat_id && (cur->key_focus || (cur->ime && cur->ime->focus))) {
            seat = cur;
            break;
        }
    }
    if (!seat || !seat->keys)
        return -ENOENT;
    struct gb_surface *v = seat->ime && seat->ime->focus ? seat->ime->focus : seat->key_focus;
    if (!v || v->status.closed || !v->pointer_source.text_target)
        return -ENOENT;
    struct gb_pointer_snapshot snap;
    r = input_capture(seat->memory, v, &snap);
    if (r || !snap.owner)
        return r ? r : -ENOENT;
    struct gb_text_target target = v->pointer_source.text_target(snap.owner);
    if (!target.epoch)
        return -ENOENT;
    struct clip_offer *offer = seat->selection_offer;
    if (!offer || offer->retired || !offer->mime_priority) {
        if (seat->selection_payload && seat->selection_payload->length) {
            uint64_t ns;
            r = gb_sys_monotonic(&ns);
            if (r)
                return r;
            return gb_key_device_text(
                seat->keys, &snap, v->identity,
                (struct gb_bytes){seat->selection_payload->data, seat->selection_payload->length},
                ns);
        }
        return -ENODATA;
    }
    struct clipboard_manager *cm = s->clipboard;
    struct clip_recv_slot *slot = nullptr;
    for (unsigned i = 0; i < CLIP_RECV_SLOTS; ++i)
        if (!cm->recvs[i].active) {
            slot = &cm->recvs[i];
            break;
        }
    if (!slot)
        return -EBUSY;
    if (seat->references == UINT64_MAX)
        return -EOVERFLOW;
    uint64_t now, deadline;
    r = gb_sys_monotonic(&now);
    if (!r && ckd_add(&deadline, now, CLIP_TIMEOUT_NS))
        r = -EOVERFLOW;
    if (r)
        return r;
    const char *mime = offer->mime_priority == 2 ? "text/plain;charset=utf-8" : "text/plain";
    uint32_t wire_bytes = 16u + ((uint32_t)strlen(mime) + 4u) / 4u * 4u;
    r = credit(s, wire_bytes);
    if (r)
        return r;
    uint8_t *buf = malloc(CLIP_INITIAL_BUF);
    if (!buf)
        return -ENOMEM;
    int fds[2];
    if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) < 0) {
        free(buf);
        return -errno;
    }
    r = gb_reactor_source_adopt(cm->reactor, slot->owner, fds[0], &slot->source);
    if (r) {
        close(fds[0]);
        close(fds[1]);
        free(buf);
        return r;
    }
    wl_data_offer_receive(offer->proxy, mime, fds[1]);
    close(fds[1]);
    ++seat->references;
    slot->active = true;
    slot->closing = false;
    slot->seat = seat;
    slot->surface_id = v->identity;
    slot->target = target;
    slot->buf = buf;
    slot->length = 0;
    slot->capacity = CLIP_INITIAL_BUF;
    if (gb_reactor_at(cm->reactor, slot->owner, deadline, slot, &slot->timer) ||
        gb_reactor_io(cm->reactor, slot->owner, slot->source, GB_IO_READ, slot->buf, slot->capacity,
                      UINT64_MAX, 0, slot, &slot->io)) {
        clip_recv_abort(slot);
        return -EIO;
    }
    return 0;
}
#endif
