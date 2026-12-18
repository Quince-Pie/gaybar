static void host_retire(void *context, uint64_t id)
{
    (void)context;
    owner_cancel(&client.host, id);
    struct gb_tray_item *q = property_find(id);
    if (q) {
        (void)gb_tray_items_remove(&client.items, id);
    }
    menu_on_item_removed(id);
    client.properties_changed = client.changed = true;
}
static int sync_collections(void)
{
    /* Both roles publish tray_items in the same provider epoch. */
    gb_tray_roster_ids_after(&client.service.items, client.host.next_id);
    gb_tray_host_ids_after(&client.host, client.service.items.next_id);
    int r = gb_tray_service_sync(&client.service, client.bus.generation, &client.watch);
    if (r)
        return r;
    uint64_t authority =
        !client.service.active && client.watch.owner.length ? client.watch.owner_generation : 0;
    r = gb_tray_host_sync(&client.host, client.bus.generation, authority);
    if (r > 0) {
        client.host_retry = 0;
        client.properties_changed = client.changed = true;
    }
    if (client.menu.open)
        menu_on_item_changed(client.menu.registration);
    return r < 0 ? r : 0;
}
static struct owner_query *host_query(uint64_t id)
{
    return owner_consumer(OWNER_HOST, id);
}
static void host_owner_retry(struct owner_query *q, int error, uint64_t now)
{
    (void)now;
    q->error = error;
    owner_client_retry_add(q);
}
static int host_owner_result(const struct owner_query *q, const struct gb_owner_result *result,
                             uint64_t now)
{
    struct gb_bytes owner = result->owner, error = owner_error(result);
    struct gb_tray_item_view item;
    if (gb_tray_host_id(&client.host, q->request, false, &item) != 1) {
        owner_cancel(&client.host, q->request);
        return 0;
    }
    if (result->status == -GB_ESTALE && now < q->deadline)
        return owner_lookup(&client.host, q->request, item.service, q->deadline);
    if (now >= q->deadline || result->status < 0 ||
        (error.length && !equal(error, "org.freedesktop.DBus.Error.NameHasNoOwner"))) {
        struct owner_query *pending = host_query(q->request);
        if (!pending)
            return -GB_EPROTO;
        host_owner_retry(pending, now >= q->deadline ? -GB_ETIMEDOUT : -GB_EIO, now);
        return 0;
    }
    /* Binding may replace the key's allocation. End its borrowed lookup first. */
    owner_cancel(&client.host, q->request);
    uint64_t previous_revision = client.host.revision;
    int r = error.length ? gb_tray_host_remove(&client.host, q->request)
                         : gb_tray_host_bind(&client.host, q->request, owner);
    if (r == -GB_ENOMEM || r == -GB_ENOSPC) {
        /* bind failure preserves the key. Restore its canceled lookup lease
         * without allocating or sending another request in this invocation. */
        struct owner_query *restored;
        int acquired = owner_client_get(q->domain, q->request, &restored);
        if (acquired < 0)
            return acquired;
        *restored = *q;
        restored->pending = false;
        restored->error = r;
        restored->queued_retry = false;
        owner_client_retry_add(restored);
        return 0;
    }
    if (r < 0)
        return r;
    if (client.host_scan_revision == previous_revision)
        client.host_scan_revision = client.host.revision;
    client.properties_changed = client.changed = true;
    return 0;
}
static int host_reconcile(uint64_t now)
{
    if (!client.host.authority)
        return 0;
    if (client.host_scan_revision != client.host.revision) {
        struct gb_tray_roster_cursor cursor = {};
        struct gb_tray_item_view item;
        int got;
        while ((got = gb_tray_host_next(&client.host, &cursor, false, &item)) == 1) {
            if (item.owner.length)
                continue;
            struct owner_query *q = host_query(item.id);
            if (q)
                continue;
            int r = owner_lookup(&client.host, item.id, item.service,
                                 tray_after(now, client.options.timeout));
            if (r)
                return r;
        }
        if (got < 0)
            return got;
        client.host_scan_revision = client.host.revision;
    }
    for (uint32_t work = 0; work < client.options.work; ++work) {
        uint32_t at = client.owners.retry_head;
        if (at == OWNER_CLIENT_NONE || client.owners.records[at].retry > now)
            break;
        struct owner_query *q = &client.owners.records[at];
        struct gb_tray_item_view item;
        if (gb_tray_host_id(&client.host, q->request, false, &item) != 1 || item.owner.length) {
            owner_cancel(&client.host, q->request);
            continue;
        }
        int r = owner_lookup(&client.host, q->request, item.service,
                             tray_after(now, client.options.timeout));
        if (r)
            return r;
    }
    return 0;
}
static int host_list_failure(uint64_t now)
{
    struct query *q = &client.queries[GB_TRAY_LIST_ITEMS];
    if (!q->serial)
        return 0;
    int r = gb_tray_host_abort(&client.host, client.bus.generation, q->ticket);
    if (r < 0)
        return r;
    r = gb_tray_watch_retry_items(&client.watch, q->ticket);
    if (r < 0)
        return r;
    struct gb_bus_call removed;
    (void)gb_bus_calls_remove(&client.calls, client.bus.generation, q->serial, &removed);
    gb_bus_message_release(&q->message);
    *q = (struct query){};
    client.host_retry = tray_after(now, client.options.retry);
    client.changed = true;
    return 0;
}
static uint64_t host_retry_at(void)
{
    uint64_t at = UINT64_MAX;
    if (client.host.needs_snapshot && !client.host.snapshot &&
        !client.watch.tickets[GB_TRAY_LIST_ITEMS] &&
        (client.watch.done & (1U << GB_TRAY_REGISTER_HOST)))
        at = client.host_retry;
    uint32_t first = client.owners.retry_head;
    if (first != OWNER_CLIENT_NONE && client.owners.records[first].retry < at)
        at = client.owners.records[first].retry;
    return at;
}
static int host_signal(const struct gb_bus_packet *p, const struct gb_bus_header *h)
{
    if (!client.host.authority || p->generation != client.host.generation ||
        !same(span(p, h->sender), (struct gb_bytes){(const uint8_t *)client.watch.owner.bytes,
                                                    client.watch.owner.length}) ||
        !equal(span(p, h->path), "/StatusNotifierWatcher") ||
        (h->destination.length && !same(span(p, h->destination), unique())))
        return 0;
    if (equal(span(p, h->interface), "org.freedesktop.DBus.Properties") &&
        equal(span(p, h->member), "PropertiesChanged")) {
        struct gb_bus_body_view body = {};
        int r =
            gb_bus_body_read(p, h, GB_BUS_BODY_WATCHER_CHANGED, client.options.decode_bytes, &body);
        if (!r && !equal(span(p, body.texts[0]), "org.kde.StatusNotifierWatcher")) {
            gb_bus_body_release(&body);
            return 0;
        }
        if (!r && (body.number & GB_BUS_WATCHER_ITEMS_USABLE)) {
            struct gb_tray_host_report report;
            r = gb_tray_host_replace(&client.host, p->generation, client.watch.owner_generation,
                                     p->bytes, body.array, body.count, &report);
            if (r == 1) {
                if (report.invalid && client.host.needs_snapshot)
                    client.host_retry = tray_after(gb_module_monotonic(), client.options.retry);
                struct query *q = &client.queries[GB_TRAY_LIST_ITEMS];
                struct gb_bus_call removed;
                if (q->serial)
                    (void)gb_bus_calls_remove(&client.calls, p->generation, q->serial, &removed);
                gb_bus_message_release(&q->message);
                *q = (struct query){};
                r = gb_tray_watch_items_observed(&client.watch, client.watch.owner_generation);
                if (r == 1)
                    r = 0;
            }
        } else if (!r && body.number)
            gb_tray_host_invalidate(&client.host);
        gb_bus_body_release(&body);
        if (r < 0) {
            if (r == -GB_EOVERFLOW)
                return r;
            gb_tray_host_invalidate(&client.host);
            r = host_list_failure(gb_module_monotonic());
            client.host_retry = tray_after(gb_module_monotonic(), client.options.retry);
            if (r)
                return r;
        }
        client.properties_changed = client.changed = true;
        return 0;
    }
    if (!equal(span(p, h->interface), "org.kde.StatusNotifierWatcher"))
        return 0;
    bool registered = equal(span(p, h->member), "StatusNotifierItemRegistered");
    if (!registered && !equal(span(p, h->member), "StatusNotifierItemUnregistered"))
        return 0;
    struct gb_bus_body_view body = {};
    int r = gb_bus_body_read(p, h, GB_BUS_BODY_STRING, 0, &body);
    if (!r)
        r = gb_tray_host_delta(&client.host, p->generation, client.watch.owner_generation,
                               registered, span(p, body.texts[0]));
    if (r < 0) {
        if (r == -GB_EOVERFLOW)
            return r;
        gb_tray_host_invalidate(&client.host);
        client.host_retry = tray_after(gb_module_monotonic(), client.options.retry);
    }
    client.properties_changed = client.changed = true;
    return 0;
}
