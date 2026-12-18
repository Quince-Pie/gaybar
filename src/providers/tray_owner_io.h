static int sync_collections(void);
static int host_owner_result(const struct owner_query *, const struct gb_owner_result *, uint64_t);
static uint32_t owner_domain(void *context)
{
    return context == &client.host    ? OWNER_HOST
           : context == &client.watch ? OWNER_WATCHER
                                      : OWNER_SERVICE;
}
static void owner_rpc_cancel(void *context, uint64_t generation, uint32_t serial)
{
    (void)context;
    struct gb_bus_call call;
    if (gb_bus_calls_remove(&client.calls, generation, serial, &call) != 1)
        return;
    if (call.tag < GB_TRAY_CONTROL_COUNT || (call.tag & (PROPERTY_TAG | ACTION_TAG | MENU_TAG)))
        return;
    uint64_t index = call.tag - GB_TRAY_CONTROL_COUNT;
    if (index >= client.owner_rpcs.length / sizeof(struct owner_rpc))
        return;
    struct owner_rpc *rpc = &((struct owner_rpc *)(void *)client.owner_rpcs.data)[index];
    gb_bus_message_release(&rpc->message);
    *rpc = (struct owner_rpc){.serial = client.owner_rpc_free};
    client.owner_rpc_free = (uint32_t)index;
}
static void owner_cancel(void *context, uint64_t request)
{
    uint32_t domain = owner_domain(context);
    (void)gb_bus_owners_cancel(&client.resolver, (struct gb_owner_consumer){request, domain});
    owner_client_remove(domain, request);
}
static int owner_lookup(void *context, uint64_t request, struct gb_bytes service, uint64_t deadline)
{
    uint32_t domain = owner_domain(context);
    struct owner_query *q;
    int created = owner_client_get(domain, request, &q);
    if (created < 0)
        return created;
    int r = gb_bus_owners_request(&client.resolver, (struct gb_owner_consumer){request, domain},
                                  service, deadline);
    if (r) {
        if (domain == OWNER_HOST && (r == -GB_ENOMEM || r == -GB_ENOSPC)) {
            (void)gb_bus_owners_cancel(&client.resolver,
                                       (struct gb_owner_consumer){request, domain});
            owner_client_retry_remove(q);
            *q = (struct owner_query){.request = request,
                                      .domain = domain,
                                      .hash = owner_client_hash(domain, request),
                                      .generation = client.bus.generation,
                                      .service = service,
                                      .deadline = deadline,
                                      .retry =
                                          tray_after(gb_module_monotonic(), client.options.retry),
                                      .error = r};
            owner_client_retry_add(q);
            return 0;
        }
        if (created)
            owner_client_remove(domain, request);
        return r;
    }
    owner_client_retry_remove(q);
    *q = (struct owner_query){.request = request,
                              .domain = domain,
                              .hash = owner_client_hash(domain, request),
                              .generation = client.bus.generation,
                              .service = service,
                              .deadline = deadline,
                              .pending = true};
    return 0;
}
static bool owner_current(void *context, struct gb_bytes service, struct gb_bytes owner,
                          uint64_t lease)
{
    (void)context;
    return gb_bus_owners_current(&client.resolver, lease, service, owner);
}
static int owner_event(struct gb_bytes name, struct gb_bytes old, struct gb_bytes next)
{
    int r = gb_bus_owners_observe(&client.resolver, name, old, next);
    if (r < 0)
        return r;
    r = gb_tray_service_owner_lost(&client.service, name, old);
    if (!r && old.length) {
        r = gb_tray_host_owner_lost(&client.host, name, old);
        if (r > 0) {
            client.properties_changed = client.changed = true;
            r = 0;
        }
    }
    return r;
}
static int owner_dispatch(uint64_t now, uint32_t budget)
{
    for (uint32_t work = 0; work < budget; ++work) {
        struct gb_owner_work next;
        int r = gb_bus_owners_next_query(&client.resolver, &next);
        if (r <= 0)
            return r;
        struct owner_rpc *all = (void *)client.owner_rpcs.data;
        uint32_t at = client.owner_rpc_free;
        if (at == UINT32_MAX) {
            at = client.owner_rpcs.length / sizeof(*all);
            const struct owner_rpc empty = {};
            r = gb_buffer_append(&client.owner_rpcs, &empty, sizeof(empty));
            if (r == -GB_EMSGSIZE && at)
                return 2;
            if (r)
                return r;
        } else {
            client.owner_rpc_free = all[at].serial;
        }
        struct owner_rpc *q = &((struct owner_rpc *)(void *)client.owner_rpcs.data)[at];
        *q = (struct owner_rpc){};
        q->generation = client.bus.generation;
        q->deadline = tray_after(now, client.options.timeout);
        q->query = next.query;
        r = gb_bus_calls_add(&client.calls, (uint64_t)GB_TRAY_CONTROL_COUNT + at, q->deadline,
                             &q->serial);
        if (r) {
            *q = (struct owner_rpc){.serial = client.owner_rpc_free};
            client.owner_rpc_free = at;
            return r;
        }
        if (gb_bus_owners_attach(&client.resolver, q->query, q->serial) != 1)
            return -GB_EPROTO;
        const struct gb_bus_message_spec spec = {
            .kind = 1,
            .flags = 2,
            .serial = q->serial,
            .path = GB_BYTES_LITERAL("/org/freedesktop/DBus"),
            .interface = GB_BYTES_LITERAL("org.freedesktop.DBus"),
            .destination = GB_BYTES_LITERAL("org.freedesktop.DBus"),
            .member = GB_BYTES_LITERAL("GetNameOwner")};
        const struct gb_bus_body body = {.kind = GB_BUS_BODY_STRING, .value.texts = {next.name}};
        r = gb_bus_message_encode(&spec, &body, client.options.message_bytes, &q->message);
        if (r) {
            int finished =
                gb_bus_owners_finish(&client.resolver, q->generation, q->query, q->serial,
                                     (struct gb_bytes){}, (struct gb_bytes){}, r);
            owner_rpc_cancel(nullptr, q->generation, q->serial);
            if (finished != 1)
                return finished ? finished : -GB_EPROTO;
        }
    }
    struct gb_owner_work next;
    return gb_bus_owners_next_query(&client.resolver, &next) > 0 ? 1 : 0;
}
static int owner_reply(const struct gb_bus_packet *p, const struct gb_bus_header *h,
                       const struct gb_bus_call *call)
{
    uint64_t index = call->tag - GB_TRAY_CONTROL_COUNT;
    if (index >= client.owner_rpcs.length / sizeof(struct owner_rpc))
        return -GB_EPROTO;
    struct owner_rpc *q = &((struct owner_rpc *)(void *)client.owner_rpcs.data)[index];
    if (q->serial != h->reply || q->generation != p->generation)
        return -GB_EPROTO;
    if (!equal(span(p, h->sender), "org.freedesktop.DBus") ||
        !same(span(p, h->destination), unique()))
        return 0;
    struct gb_bytes owner = {}, error = p->kind == 3 ? span(p, h->error) : (struct gb_bytes){};
    if (!error.length) {
        struct gb_bus_body_view body = {};
        int r = gb_bus_body_read(p, h, GB_BUS_BODY_STRING, 0, &body);
        if (r)
            return r;
        owner = span(p, body.texts[0]);
        if (gb_bus_name_validate(&owner, GB_BUS_NAME_UNIQUE))
            return -GB_EPROTO;
    }
    int r =
        gb_bus_owners_finish(&client.resolver, p->generation, q->query, q->serial, owner, error, 0);
    if (r == -GB_ENOMEM || r == -GB_ENOSPC)
        r = gb_bus_owners_finish(&client.resolver, p->generation, q->query, q->serial,
                                 (struct gb_bytes){}, (struct gb_bytes){}, r);
    if (r != 1)
        return r ? r : -GB_EPROTO;
    owner_rpc_cancel(nullptr, p->generation, q->serial);
    return 0;
}
static struct gb_bytes owner_error(const struct gb_owner_result *r)
{
    if (!r->status)
        return r->error;
    if (r->status == -GB_ESTALE)
        return (struct gb_bytes){};
    if (r->status == -GB_ETIMEDOUT)
        return GB_BYTES_LITERAL("org.freedesktop.DBus.Error.NoReply");
    if (r->status == -GB_ENOMEM || r->status == -GB_ENOSPC)
        return GB_BYTES_LITERAL("org.freedesktop.DBus.Error.NoMemory");
    return GB_BYTES_LITERAL("org.freedesktop.DBus.Error.Failed");
}
static int owner_results(uint64_t now, uint32_t budget)
{
    for (uint32_t work = 0; work < budget; ++work) {
        struct gb_owner_result result;
        int r = gb_bus_owners_next_result(&client.resolver, now, &result);
        if (r <= 0)
            return r;
        struct owner_query *stored = owner_consumer(result.consumer.domain, result.consumer.id);
        if (!stored) {
            (void)gb_bus_owners_consume(&client.resolver, result.lease, false);
            continue;
        }
        struct owner_query q = *stored;
        stored->pending = false;
        if (q.domain == OWNER_SERVICE)
            r = gb_tray_service_resolved(&client.service, q.request, result.owner, result.lease,
                                         owner_error(&result), now);
        else if (q.domain == OWNER_HOST)
            r = host_owner_result(&q, &result, now);
        else {
            struct gb_bytes sender;
            if (!gb_tray_watch_current(&client.watch, q.request, &sender))
                r = 0;
            else if (result.status == -GB_ESTALE)
                r = gb_tray_watch_retry_lookup(&client.watch, q.request);
            else
                r = gb_tray_watch_finish(&client.watch, q.request, owner_error(&result),
                                         result.owner, 0);
            owner_cancel(&client.watch, q.request);
            if (client.queries[GB_TRAY_LOOKUP_WATCHER].ticket == q.request)
                client.queries[GB_TRAY_LOOKUP_WATCHER] = (struct query){};
            if (r >= 0)
                r = sync_collections();
            client.changed = true;
        }
        bool defer = r == -GB_ENOMEM || r == -GB_ENOSPC;
        int consumed = gb_bus_owners_consume(&client.resolver, result.lease, defer);
        if (consumed != 1)
            return consumed ? consumed : -GB_EPROTO;
        if (defer) {
            stored = owner_consumer(q.domain, q.request);
            if (stored)
                stored->pending = gb_bus_owners_pending(&client.resolver, result.consumer);
            return 2;
        }
        if (r < 0)
            return r;
    }
    return 1;
}
static int owner_timeout(const struct gb_bus_call *call)
{
    uint64_t index = call->tag - GB_TRAY_CONTROL_COUNT;
    if (index >= client.owner_rpcs.length / sizeof(struct owner_rpc))
        return -GB_EPROTO;
    struct owner_rpc *q = &((struct owner_rpc *)(void *)client.owner_rpcs.data)[index];
    int r = gb_bus_owners_finish(&client.resolver, q->generation, q->query, q->serial,
                                 (struct gb_bytes){}, (struct gb_bytes){}, -GB_ETIMEDOUT);
    if (r < 0)
        return r;
    owner_rpc_cancel(nullptr, q->generation, q->serial);
    return 0;
}
