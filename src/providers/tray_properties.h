/* Indexed property acquisition with shared retained-state admission. */
static constexpr uint64_t PROPERTY_TAG = UINT64_C(1) << 63;
static struct gb_tray_item *property_at(uint32_t index)
{
    return &client.items.items[index];
}
static uint32_t property_count(void)
{
    return client.items.capacity;
}
static struct gb_tray_item *property_find(uint64_t id)
{
    uint32_t slot;
    return gb_tray_items_find(&client.items, id, &slot) == 1 ? property_at(slot) : nullptr;
}
static void property_rpc_cancel(void *context, uint64_t generation, uint32_t serial)
{
    (void)context;
    struct gb_bus_call discarded;
    (void)gb_bus_calls_remove(&client.calls, generation, serial, &discarded);
}
static void property_clear(void)
{
    gb_tray_items_clear(&client.items);
    client.property_revision = 0;
    client.property_admission = false;
    client.property_admission_retry = 0;
    for (unsigned i = 0; i < 2; ++i) {
        gb_bus_message_release(&client.item_matches[i].message);
        client.item_matches[i] = (struct query){};
    }
    client.item_matches_done = 0;
    client.properties_changed = true;
}
static int property_membership(uint64_t now)
{
    uint64_t revision =
        client.service.active ? client.service.items.revision : client.host.revision;
    if (revision == client.property_revision && client.property_service == client.service.active &&
        (!client.property_admission || now < client.property_admission_retry))
        return 0;
    for (uint32_t i = 0; i < property_count(); ++i) {
        struct gb_tray_item *q = property_at(i);
        struct gb_tray_item_view item;
        if (q->id && items_id(q->id, &item) != 1) {
            uint64_t rid = q->id;
            int r = gb_tray_items_remove(&client.items, rid);
            if (r < 0)
                return r;
            menu_on_item_removed(rid);
            client.properties_changed = true;
        }
    }
    client.property_admission = false;
    struct gb_tray_roster_cursor cursor = {};
    struct gb_tray_item_view item;
    int got;
    while ((got = items_next(&cursor, &item)) == 1) {
        uint32_t index;
        int r = gb_tray_items_add(&client.items, item.id, client.bus.generation, &index);
        if (r == -GB_ENOMEM || r == -GB_ENOSPC) {
            client.property_admission = true;
            client.property_admission_retry = tray_after(now, client.options.retry);
            break;
        }
        if (r < 0)
            return r;
    }
    client.property_revision = revision;
    client.property_service = client.service.active;
    return got < 0 ? got : 0;
}
static int property_reconcile(uint64_t now)
{
    if (!client.watch.unique.length)
        return 0;
    for (unsigned i = 0; i < 2; ++i) {
        struct query *q = &client.item_matches[i];
        if ((client.item_matches_done & (1U << i)) || q->serial)
            continue;
        int r = gb_bus_calls_add(&client.calls, PROPERTY_TAG | i,
                                 tray_after(now, client.options.timeout), &q->serial);
        struct gb_bus_message_spec spec = {.kind = 1,
                                           .flags = 2,
                                           .serial = q->serial,
                                           .path = GB_BYTES_LITERAL("/org/freedesktop/DBus"),
                                           .interface = GB_BYTES_LITERAL("org.freedesktop.DBus"),
                                           .destination = GB_BYTES_LITERAL("org.freedesktop.DBus"),
                                           .member = GB_BYTES_LITERAL("AddMatch")};
        struct gb_bus_body body = {
            .kind = GB_BUS_BODY_STRING,
            .value.texts = {
                i ? GB_BYTES_LITERAL("type='signal',interface='org.freedesktop.DBus.Properties',"
                                     "member='PropertiesChanged'")
                  : GB_BYTES_LITERAL("type='signal',interface='org.kde.StatusNotifierItem'")}};
        if (!r)
            r = gb_bus_message_encode(&spec, &body, client.options.message_bytes, &q->message);
        if (r)
            return r;
    }
    int r = property_membership(now);
    if (r || client.item_matches_done != 3)
        return r;
    for (unsigned work = 0; work < client.options.work; ++work) {
        uint32_t index;
        r = gb_tray_items_due(&client.items, now, &index);
        if (r <= 0)
            return r;
        struct gb_tray_item *q = property_at(index);
        struct gb_tray_item_view item;
        if (items_id(q->id, &item) != 1) {
            r = gb_tray_items_remove(&client.items, q->id);
            if (r < 0)
                return r;
            continue;
        }
        uint64_t deadline = tray_after(now, client.options.timeout);
        uint32_t serial;
        r = gb_bus_calls_add(&client.calls, PROPERTY_TAG | (index + UINT64_C(2)), deadline,
                             &serial);
        if (r)
            return r;
        r = gb_tray_items_begin(&client.items, index, serial, deadline);
        if (r != 1)
            return r ? r : -GB_EPROTO;
        const struct gb_bus_message_spec spec = {
            .kind = 1,
            .flags = 2,
            .serial = serial,
            .path = item.path,
            .destination = item.owner,
            .interface = GB_BYTES_LITERAL("org.freedesktop.DBus.Properties"),
            .member = GB_BYTES_LITERAL("GetAll")};
        const struct gb_bus_body body = {
            .kind = GB_BUS_BODY_STRING,
            .value.texts = {GB_BYTES_LITERAL("org.kde.StatusNotifierItem")}};
        struct gb_bus_message message = {};
        r = gb_bus_message_encode(&spec, &body, client.options.message_bytes, &message);
        if (!r)
            r = gb_tray_items_message(&client.items, index, &message);
        gb_bus_message_release(&message);
        if (r) {
            int failed = gb_tray_items_fail(&client.items, index, serial, r,
                                            tray_after(now, client.options.retry));
            if (failed != 1)
                return failed ? failed : -GB_EPROTO;
            client.properties_changed = true;
        }
    }
    uint32_t due;
    return gb_tray_items_due(&client.items, now, &due) > 0 ? 1 : 0;
}
static struct gb_bus_message *property_message(uint64_t tag)
{
    uint64_t index = tag & ~PROPERTY_TAG;
    return index < 2 ? &client.item_matches[index].message
                     : &property_at((uint32_t)(index - 2))->message;
}
static int property_reply(const struct gb_bus_packet *p, const struct gb_bus_header *h,
                          const struct gb_bus_call *call)
{
    uint64_t index = call->tag & ~PROPERTY_TAG;
    if (!same(span(p, h->destination), unique()))
        return 0;
    if (index < 2) {
        struct query *q = &client.item_matches[index];
        if (!equal(span(p, h->sender), "org.freedesktop.DBus") || q->serial != h->reply)
            return 0;
        struct gb_bus_body_view body = {};
        int r = p->kind == 3 ? -GB_EPROTO : gb_bus_body_read(p, h, GB_BUS_BODY_EMPTY, 0, &body);
        if (r)
            return r;
        struct gb_bus_call discarded;
        if (gb_bus_calls_remove(&client.calls, p->generation, h->reply, &discarded) != 1)
            return -GB_EPROTO;
        gb_bus_message_release(&q->message);
        *q = (struct query){};
        client.item_matches_done |= (uint8_t)(1U << index);
        return 0;
    }
    if (index - 2 >= property_count())
        return -GB_EPROTO;
    struct gb_tray_item *q = property_at((uint32_t)(index - 2));
    struct gb_tray_item_view item;
    if (!q->id || q->generation != p->generation || q->state.pending != h->reply ||
        items_id(q->id, &item) != 1 || !same(span(p, h->sender), item.owner))
        return 0;
    struct gb_tray_properties v = {};
    int r = p->kind == 3 ? -GB_EIO
                         : gb_tray_item_read(p, h, GB_TRAY_ITEM_SNAPSHOT, 0,
                                             client.options.decode_bytes, &v);
    if (!r) {
        r = gb_tray_items_finish(&client.items, (uint32_t)(index - 2), h->reply, p, &v);
        if (r == 1) {
            q->menu_unsupported = false;
            r = 0;
        } else if (!r)
            r = -GB_EPROTO;
    }
    gb_tray_item_release(&v);
    if (r) {
        int failed = gb_tray_items_fail(&client.items, (uint32_t)(index - 2), h->reply, r,
                                        tray_after(gb_module_monotonic(), client.options.retry));
        if (failed < 0)
            return failed;
    }
    client.properties_changed = true;
    menu_on_item_changed(q->id);
    return 0;
}
static int property_signal(const struct gb_bus_packet *p, const struct gb_bus_header *h)
{
    bool changed = equal(span(p, h->interface), "org.freedesktop.DBus.Properties") &&
                   equal(span(p, h->member), "PropertiesChanged");
    bool item_signal = equal(span(p, h->interface), "org.kde.StatusNotifierItem");
    if ((!changed && !item_signal) ||
        (h->destination.length && !same(span(p, h->destination), unique())))
        return 0;
    bool status = item_signal && equal(span(p, h->member), "NewStatus");
    uint16_t invalid = 0;
    if (item_signal && !status) {
        static const struct {
            const char *name;
            uint16_t mask;
        } signals[] = {
            {"NewTitle", 1U << GB_TRAY_TITLE},
            {"NewIcon", (1U << GB_TRAY_ICON_NAME) | (1U << GB_TRAY_ICON_PIXMAP) |
                            (1U << GB_TRAY_ICON_THEME_PATH)},
            {"NewOverlayIcon", (1U << GB_TRAY_OVERLAY_NAME) | (1U << GB_TRAY_OVERLAY_PIXMAP)},
            {"NewAttentionIcon", (1U << GB_TRAY_ATTENTION_NAME) | (1U << GB_TRAY_ATTENTION_PIXMAP) |
                                     (1U << GB_TRAY_ATTENTION_MOVIE)},
            {"NewMenu", (1U << GB_TRAY_MENU) | (1U << GB_TRAY_ITEM_IS_MENU)},
            {"NewToolTip", 1U << GB_TRAY_TOOLTIP}};
        for (unsigned i = 0; i < sizeof(signals) / sizeof(*signals); ++i)
            if (equal(span(p, h->member), signals[i].name))
                invalid = signals[i].mask;
        if (!invalid)
            return 0;
    }
    struct gb_tray_properties v = {};
    bool decoded = false;
    int decoded_result = 0;
    for (uint32_t i = 0; i < property_count(); ++i) {
        struct gb_tray_item *q = property_at(i);
        struct gb_tray_item_view item;
        if (!q->id || items_id(q->id, &item) != 1 || !same(item.owner, span(p, h->sender)) ||
            !same(item.path, span(p, h->path)))
            continue;
        if (!decoded) {
            if (invalid) {
                struct gb_bus_body_view empty = {};
                decoded_result = gb_bus_body_read(p, h, GB_BUS_BODY_EMPTY, 0, &empty);
            } else
                decoded_result = gb_tray_item_read(
                    p, h, status ? GB_TRAY_ITEM_STATUS_SIGNAL : GB_TRAY_ITEM_CHANGED, 0,
                    client.options.decode_bytes, &v);
            decoded = true;
        }
        if (decoded_result)
            continue;
        int r = invalid ? gb_tray_items_invalidate(&client.items, i, invalid)
                        : gb_tray_items_change(&client.items, i, p, &v);
        if (!r && ((invalid | v.present | v.invalidated) & (1U << GB_TRAY_MENU)))
            q->menu_unsupported = false;
        if (r) {
            if (r != -GB_ENOMEM && r != -GB_ENOSPC) {
                gb_tray_item_release(&v);
                return r;
            }
            int error = r;
            r = gb_tray_items_invalidate(&client.items, i, v.present | v.invalidated);
            if (r) {
                gb_tray_item_release(&v);
                return r;
            }
            r = gb_tray_items_delay(&client.items, i, error,
                                    tray_after(gb_module_monotonic(), client.options.retry));
            if (r) {
                gb_tray_item_release(&v);
                return r;
            }
        }
        client.properties_changed = true;
        menu_on_item_changed(q->id);
    }
    gb_tray_item_release(&v);
    return 0;
}
static uint64_t property_retry(void)
{
    if (client.item_matches_done != 3 || client.bus.phase != GB_BUS_READY)
        return UINT64_MAX;
    uint64_t next = gb_tray_items_deadline(&client.items);
    if (client.property_admission && client.property_admission_retry < next)
        next = client.property_admission_retry;
    return next;
}
static bool item_has_valid_menu(const struct gb_tray_item *q)
{
    if (!q || q->menu_unsupported || !(q->state.usable & (1U << GB_TRAY_MENU)))
        return false;
    struct gb_tray_saved_property val;
    if (gb_tray_state_get(&q->state, GB_TRAY_MENU, &val) != 1)
        return false;
    struct gb_bytes mpath = val.text[0];
    if (mpath.length <= 1 || equal(mpath, "/NO_DBUSMENU"))
        return false;
    return gb_bus_name_validate(&mpath, GB_BUS_NAME_PATH) == 0;
}
static int property_write(struct gb_model_writer *writer, uint32_t row, struct gb_tray_item *q)
{
    if (!q) {
        int r = gb_model_write_bool(writer, row, 18, false);
        if (!r)
            r = gb_model_write_bool(writer, row, 19, false);
        if (!r)
            r = gb_model_write_bool(writer, row, 20, false);
        if (!r)
            r = gb_model_write_u64(writer, row, 24, GB_ENOSPC);
        return r ? r : gb_model_write_bool(writer, row, 25, true);
    }
    static const enum gb_tray_property fields[] = {GB_TRAY_CATEGORY,        GB_TRAY_ID,
                                                   GB_TRAY_TITLE,           GB_TRAY_STATUS,
                                                   GB_TRAY_ICON_THEME_PATH, GB_TRAY_MENU,
                                                   GB_TRAY_ICON_NAME,       GB_TRAY_OVERLAY_NAME,
                                                   GB_TRAY_ATTENTION_NAME,  GB_TRAY_ATTENTION_MOVIE,
                                                   GB_TRAY_TOOLTIP};
    uint32_t column = 3;
    int r = 0;
    for (unsigned f = 0; !r && f < sizeof(fields) / sizeof(*fields); ++f) {
        unsigned count = fields[f] == GB_TRAY_TOOLTIP ? 3 : 1;
        struct gb_tray_saved_property value;
        if ((q->state.usable & (1U << fields[f])) &&
            gb_tray_state_get(&q->state, fields[f], &value) == 1)
            for (unsigned i = 0; !r && i < count; ++i)
                r = gb_model_write_text(writer, row, column + i, value.text[i]);
        column += count;
    }
    const enum gb_tray_property numbers[] = {GB_TRAY_CATEGORY, GB_TRAY_STATUS};
    for (unsigned i = 0; !r && i < 2; ++i) {
        struct gb_tray_saved_property value;
        if ((q->state.usable & (1U << numbers[i])) &&
            gb_tray_state_get(&q->state, numbers[i], &value) == 1)
            r = gb_model_write_u64(writer, row, 16 + i, (uint64_t)value.number);
    }
    bool item_is_menu = false;
    struct gb_tray_saved_property menu_flag;
    if ((q->state.usable & (1U << GB_TRAY_ITEM_IS_MENU)) &&
        gb_tray_state_get(&q->state, GB_TRAY_ITEM_IS_MENU, &menu_flag) == 1)
        item_is_menu = menu_flag.number != 0;
    bool has_menu = item_has_valid_menu(q);
    if (!r)
        r = gb_model_write_bool(writer, row, 18, item_is_menu);
    if (!r)
        r = gb_model_write_bool(writer, row, 19, has_menu);
    if (!r)
        r = gb_model_write_bool(writer, row, 20, has_menu && item_is_menu);
    const uint64_t masks[] = {q->state.present, q->state.usable, q->state.invalidated,
                              (uint64_t)-(int64_t)q->error};
    for (unsigned i = 0; !r && i < 4; ++i)
        r = gb_model_write_u64(writer, row, 21 + i, masks[i]);
    return r ? r : gb_model_write_bool(writer, row, 25, q->state.present == 0);
}
