#include "tray_service.h"
#include "protocol/error.h"
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

static constexpr uint32_t SVC_NONE = UINT32_MAX;
static const uint8_t svc_xml[] = {
#embed "../../protocol/status-notifier-watcher.xml"
};
enum svc_registration : uint8_t { SVC_ITEM, SVC_HOST, SVC_MACHINE };
struct gb_tray_registration {
    uint64_t id, deadline, authority;
    uint8_t *bytes;
    uint32_t key_bytes, reply, next;
    uint8_t service_bytes, caller_bytes;
    enum svc_registration kind;
};
static struct gb_bytes svc_literal(const char *s)
{
    return (struct gb_bytes){(const uint8_t *)s, (uint32_t)strlen(s)};
}
static bool svc_equal(struct gb_bytes a, struct gb_bytes b)
{
    return a.length == b.length && (!a.length || !memcmp(a.data, b.data, a.length));
}
static bool svc_is(struct gb_bytes a, const char *b)
{
    return svc_equal(a, svc_literal(b));
}
static struct gb_bytes svc_span(const struct gb_bus_packet *p, struct gb_bus_span v)
{
    return (struct gb_bytes){p->bytes.data + v.offset, v.length};
}
static bool svc_has_host(const struct gb_tray_service *s)
{
    return s->self_host || s->hosts.count;
}
static int svc_emit(struct gb_tray_service *s, struct gb_bytes caller, uint32_t reply,
                    const char *error, const struct gb_bus_body *body)
{
    if (!reply)
        return 0;
    struct gb_bus_message_spec spec = {
        .kind = error ? 3 : 2, .reply = reply, .destination = caller};
    if (error)
        spec.error = svc_literal(error);
    return gb_bus_outbox_push(s->outbox, s->serials, &spec, body, s->generation, 0);
}
static int svc_signal(struct gb_tray_service *s, const char *interface, const char *member,
                      const struct gb_bus_body *body)
{
    const struct gb_bus_message_spec spec = {.kind = 4,
                                             .path = GB_BYTES_LITERAL("/StatusNotifierWatcher"),
                                             .interface = svc_literal(interface),
                                             .member = svc_literal(member)};
    return gb_bus_outbox_push(s->outbox, s->serials, &spec, body, s->generation, s->authority);
}
static int svc_finish(struct gb_tray_service *s, int error)
{
    int finish = error ? gb_bus_outbox_abort(s->outbox) : gb_bus_outbox_commit(s->outbox);
    return error ? error : finish;
}
static int svc_reply(struct gb_tray_service *s, struct gb_bytes caller, uint32_t reply,
                     const char *error, const struct gb_bus_body *body)
{
    if (!reply)
        return 0;
    int r = gb_bus_outbox_begin(s->outbox);
    if (r)
        return r;
    return svc_finish(s, svc_emit(s, caller, reply, error, body));
}
static int svc_error(struct gb_tray_service *s, struct gb_bytes caller, uint32_t reply,
                     const char *error)
{
    const struct gb_bus_body body = {
        .kind = GB_BUS_BODY_STRING,
        .value.texts = {GB_BYTES_LITERAL("Status notifier operation failed")}};
    return svc_reply(s, caller, reply, error, &body);
}
static const char *svc_status_error(int error)
{
    return error == -GB_ENOMEM ? "org.freedesktop.DBus.Error.NoMemory"
           : error == -GB_ENOSPC || error == -GB_EMSGSIZE
               ? "org.freedesktop.DBus.Error.LimitsExceeded"
           : error == -GB_ETIMEDOUT ? "org.freedesktop.DBus.Error.NoReply"
                                    : "org.freedesktop.DBus.Error.Failed";
}
static int svc_invalidate(struct gb_tray_service *s)
{
    const struct gb_bus_body body = {.kind = GB_BUS_BODY_WATCHER_INVALIDATED};
    return svc_signal(s, "org.freedesktop.DBus.Properties", "PropertiesChanged", &body);
}
static int svc_host_signal(struct gb_tray_service *s, bool present)
{
    const struct gb_bus_body empty = {};
    int r = svc_signal(s, "org.kde.StatusNotifierWatcher",
                       present ? "StatusNotifierHostRegistered" : "StatusNotifierHostUnregistered",
                       &empty);
    if (!r) {
        const struct gb_bus_body body = {.kind = GB_BUS_BODY_HOST_CHANGED, .value.number = present};
        r = svc_signal(s, "org.freedesktop.DBus.Properties", "PropertiesChanged", &body);
    }
    return r;
}
static uint32_t svc_find(const struct gb_tray_service *s, uint64_t request)
{
    if (request)
        for (uint32_t i = 0; i < s->capacity; ++i)
            if (s->pending[i].id == request)
                return i;
    return SVC_NONE;
}
static void svc_drop(struct gb_tray_service *s, uint32_t slot)
{
    struct gb_tray_registration *p = &s->pending[slot];
    uint64_t request = p->id;
    if (p->kind != SVC_MACHINE)
        s->hooks.cancel(s->context, request);
    s->allocation -= (size_t)p->key_bytes + p->caller_bytes;
    free(p->bytes);
    *p = (struct gb_tray_registration){.next = s->free_head};
    s->free_head = slot;
    --s->count;
}
static int svc_pending_error(struct gb_tray_service *s, uint32_t slot, const char *error)
{
    const struct gb_tray_registration *p = &s->pending[slot];
    int r =
        svc_error(s, (struct gb_bytes){p->bytes + p->key_bytes, p->caller_bytes}, p->reply, error);
    svc_drop(s, slot);
    return r;
}
static int svc_register(struct gb_tray_service *s, enum svc_registration kind,
                        struct gb_bytes service, struct gb_bytes path, struct gb_bytes caller,
                        uint32_t reply, uint64_t now)
{
    if (s->next_request == UINT64_MAX)
        return -GB_EOVERFLOW;
    uint64_t deadline;
    uint32_t key_bytes;
    size_t bytes, total;
    if (ckd_add(&deadline, now, s->options.timeout_ns) || deadline == UINT64_MAX ||
        ckd_add(&key_bytes, service.length, path.length) ||
        ckd_add(&bytes, key_bytes, reply ? caller.length : 0) ||
        ckd_add(&total, s->allocation, bytes))
        return -GB_EOVERFLOW;
    if (total > s->options.pending_bytes)
        return svc_error(s, caller, reply, "org.freedesktop.DBus.Error.LimitsExceeded");
    uint8_t *copy = bytes ? malloc(bytes) : nullptr;
    if (bytes && !copy)
        return svc_error(s, caller, reply, "org.freedesktop.DBus.Error.NoMemory");
    if (service.length)
        memcpy(copy, service.data, service.length);
    if (path.length)
        memcpy(copy + service.length, path.data, path.length);
    if (reply)
        memcpy(copy + key_bytes, caller.data, caller.length);
    if (s->free_head == SVC_NONE) {
        uint32_t capacity = s->capacity ? s->capacity * 2 : 1;
        size_t size, peak;
        int error = s->capacity > UINT32_MAX / 2 || ckd_mul(&size, capacity, sizeof(*s->pending)) ||
                            ckd_add(&peak, total, size)
                        ? -GB_EOVERFLOW
                    : peak > s->options.pending_bytes ? -GB_ENOSPC
                                                      : 0;
        struct gb_tray_registration *next = error ? nullptr : malloc(size);
        if (!next) {
            free(copy);
            return svc_error(s, caller, reply, "org.freedesktop.DBus.Error.LimitsExceeded");
        }
        if (s->capacity)
            memcpy(next, s->pending, (size_t)s->capacity * sizeof(*next));
        for (uint32_t i = s->capacity; i < capacity; ++i)
            next[i] = (struct gb_tray_registration){.next = i + 1 == capacity ? SVC_NONE : i + 1};
        total = total - (size_t)s->capacity * sizeof(*next) + size;
        free(s->pending);
        s->pending = next;
        s->free_head = s->capacity;
        s->capacity = capacity;
        if (peak > s->peak)
            s->peak = peak;
    }
    uint32_t slot = s->free_head;
    s->free_head = s->pending[slot].next;
    struct gb_tray_registration *p = &s->pending[slot];
    *p = (struct gb_tray_registration){.id = ++s->next_request,
                                       .deadline = deadline,
                                       .authority = s->authority,
                                       .bytes = copy,
                                       .key_bytes = key_bytes,
                                       .reply = reply,
                                       .service_bytes = (uint8_t)service.length,
                                       .caller_bytes = reply ? (uint8_t)caller.length : 0,
                                       .kind = kind};
    s->allocation = total;
    if (total > s->peak)
        s->peak = total;
    ++s->count;
    if (kind == SVC_MACHINE)
        return 0;
    int r = s->hooks.lookup(s->context, p->id, (struct gb_bytes){copy, service.length}, deadline);
    return r ? svc_pending_error(s, slot, svc_status_error(r)) : 0;
}
int gb_tray_service_init(struct gb_tray_service *s, struct gb_bus_outbox *outbox,
                         struct gb_bus_calls *serials,
                         const struct gb_tray_service_options *options,
                         const struct gb_tray_service_hooks *hooks, void *context)
{
    if (!s || !outbox || !serials || !options || !hooks || !hooks->lookup || !hooks->cancel ||
        !hooks->current || !options->timeout_ns || !options->pending_bytes)
        return -GB_EINVAL;
    *s = (struct gb_tray_service){.outbox = outbox,
                                  .serials = serials,
                                  .hooks = *hooks,
                                  .options = *options,
                                  .context = context,
                                  .free_head = SVC_NONE};
    int r = gb_tray_roster_init(&s->items, options->item_bytes);
    if (!r)
        r = gb_tray_roster_init(&s->hosts, options->host_bytes);
    return r;
}
static bool svc_keep(void *context, const struct gb_bus_outgoing *message)
{
    const struct gb_tray_service *s = context;
    return message->generation == s->generation &&
           (!message->scope || (s->active && message->scope == s->authority));
}
int gb_tray_service_sync(struct gb_tray_service *s, uint64_t generation,
                         const struct gb_tray_watch *w)
{
    if (!s || !w || !s->serials || !s->outbox || !generation ||
        generation != s->serials->generation || w->unique.length > sizeof(s->unique) ||
        w->host_length > sizeof(s->host))
        return -GB_EINVAL;
    if (s->outbox->staging)
        return -GB_EBUSY;
    bool active = w->owner_known && w->unique.length &&
                  svc_equal((struct gb_bytes){(const uint8_t *)w->unique.bytes, w->unique.length},
                            (struct gb_bytes){(const uint8_t *)w->owner.bytes, w->owner.length});
    bool reset =
        generation != s->generation || w->owner_generation != s->authority || active != s->active;
    bool same_bus = generation == s->generation, old_host = svc_has_host(s);
    s->generation = generation;
    s->authority = w->owner_generation;
    s->active = active;
    s->unique_bytes = w->unique.length;
    s->host_bytes = w->host_length;
    memcpy(s->unique, w->unique.bytes, s->unique_bytes);
    memcpy(s->host, w->host, s->host_bytes);
    s->self_host = (w->done & (1U << GB_TRAY_HOST_NAME)) != 0;
    s->machine_ready = (w->done & (1U << GB_TRAY_MACHINE)) != 0;
    if (s->machine_ready)
        memcpy(s->machine, w->machine, 32);
    int first = gb_bus_outbox_filter(s->outbox, svc_keep, s);
    if (first)
        return first;
    if (reset) {
        for (uint32_t i = 0; i < s->capacity; ++i)
            if (s->pending[i].id) {
                if (same_bus && s->pending[i].kind != SVC_MACHINE) {
                    int r = svc_pending_error(s, i, "org.freedesktop.DBus.Error.NameHasNoOwner");
                    if (!first && r)
                        first = r;
                } else if (!same_bus)
                    svc_drop(s, i);
            }
        int r = gb_tray_roster_clear(&s->items);
        if (!first && r)
            first = r;
        r = gb_tray_roster_clear(&s->hosts);
        if (!first && r)
            first = r;
        s->changed = true;
    }
    if (s->machine_ready) {
        for (uint32_t i = 0; i < s->capacity; ++i)
            if (s->pending[i].id && s->pending[i].kind == SVC_MACHINE) {
                const struct gb_tray_registration *p = &s->pending[i];
                const struct gb_bus_body body = {.kind = GB_BUS_BODY_STRING,
                                                 .value.texts = {{s->machine, 32}}};
                int r = svc_reply(s, (struct gb_bytes){p->bytes, p->caller_bytes}, p->reply,
                                  nullptr, &body);
                svc_drop(s, i);
                if (!first && r)
                    first = r;
            }
    }
    if (s->active && (reset || old_host != svc_has_host(s))) {
        int r = gb_bus_outbox_begin(s->outbox);
        if (!r)
            r = svc_finish(s, svc_host_signal(s, svc_has_host(s)));
        if (!first && r)
            first = r;
    }
    return first;
}
static bool svc_interface(struct gb_bytes value, const char *name)
{
    return !value.length || svc_is(value, name);
}
static bool svc_known_interface(struct gb_bytes value)
{
    return !value.length || svc_is(value, "org.kde.StatusNotifierWatcher") ||
           svc_is(value, "org.freedesktop.DBus.Peer") ||
           svc_is(value, "org.freedesktop.DBus.Properties") ||
           svc_is(value, "org.freedesktop.DBus.Introspectable");
}
static int svc_properties(struct gb_tray_service *s, struct gb_bytes caller, uint32_t reply,
                          struct gb_bytes property, bool all, bool watcher)
{
    if (!reply)
        return 0;
    struct gb_bus_body body = {};
    struct gb_bytes *list = nullptr;
    if (!watcher)
        body.kind = GB_BUS_BODY_EMPTY_DICT;
    else if (all || svc_is(property, "RegisteredStatusNotifierItems")) {
        size_t bytes;
        if (ckd_mul(&bytes, s->items.count, sizeof(*list)) || bytes > s->options.snapshot_bytes)
            return svc_error(s, caller, reply, "org.freedesktop.DBus.Error.LimitsExceeded");
        list = bytes ? malloc(bytes) : nullptr;
        if (bytes && !list)
            return svc_error(s, caller, reply, "org.freedesktop.DBus.Error.NoMemory");
        struct gb_tray_roster_cursor cursor = {};
        struct gb_tray_item_view v;
        uint32_t count = 0;
        int r;
        while ((r = gb_tray_roster_next(&s->items, &cursor, &v)) > 0)
            list[count++] = v.key;
        if (r || count != s->items.count) {
            free(list);
            return -GB_EPROTO;
        }
        body.kind = all ? GB_BUS_BODY_WATCHER : GB_BUS_BODY_V_STRINGS;
        body.value.strings = (struct gb_bus_strings){list, count, svc_has_host(s)};
    } else if (svc_is(property, "IsStatusNotifierHostRegistered")) {
        body.kind = GB_BUS_BODY_V_BOOL;
        body.value.number = svc_has_host(s);
    } else if (svc_is(property, "ProtocolVersion"))
        body.kind = GB_BUS_BODY_V_I32;
    else
        return svc_error(s, caller, reply, "org.freedesktop.DBus.Error.UnknownProperty");
    int r = svc_reply(s, caller, reply, nullptr, &body);
    free(list);
    return r;
}
int gb_tray_service_dispatch(struct gb_tray_service *s, const struct gb_bus_packet *p,
                             const struct gb_bus_header *h, uint64_t now)
{
    if (!s || !p || !h || p->generation != s->generation)
        return -GB_ESTALE;
    if (p->kind != 1)
        return 0;
    struct gb_bytes caller = svc_span(p, h->sender), path = svc_span(p, h->path),
                    interface = svc_span(p, h->interface), member = svc_span(p, h->member);
    if (!caller.length || caller.length > 255 ||
        (gb_bus_name_validate(&caller, GB_BUS_NAME_UNIQUE) &&
         !svc_is(caller, "org.freedesktop.DBus")))
        return -GB_EPROTO;
    uint32_t reply = p->flags & 1 ? 0 : p->serial;
    struct gb_bus_body_view args = {};
    struct gb_bus_body body = {};
    if (svc_interface(interface, "org.freedesktop.DBus.Peer") &&
        (svc_is(member, "Ping") || svc_is(member, "GetMachineId"))) {
        if (gb_bus_body_read(p, h, GB_BUS_BODY_EMPTY, 0, &args))
            return svc_error(s, caller, reply, "org.freedesktop.DBus.Error.InvalidArgs");
        if (svc_is(member, "GetMachineId")) {
            if (!reply)
                return 0;
            if (!s->machine_ready)
                return svc_register(s, SVC_MACHINE, (struct gb_bytes){}, (struct gb_bytes){},
                                    caller, reply, now);
            body.kind = GB_BUS_BODY_STRING;
            body.value.texts[0] = (struct gb_bytes){s->machine, 32};
        }
        return svc_reply(s, caller, reply, nullptr, &body);
    }
    if (svc_is(path, "/") && svc_interface(interface, "org.freedesktop.DBus.Introspectable") &&
        svc_is(member, "Introspect")) {
        if (gb_bus_body_read(p, h, GB_BUS_BODY_EMPTY, 0, &args))
            return svc_error(s, caller, reply, "org.freedesktop.DBus.Error.InvalidArgs");
        body.kind = GB_BUS_BODY_STRING;
        body.value.texts[0] =
            s->active ? GB_BYTES_LITERAL("<node><node name='StatusNotifierWatcher'/></node>")
                      : GB_BYTES_LITERAL("<node/>");
        return svc_reply(s, caller, reply, nullptr, &body);
    }
    if (!s->active || !svc_is(path, "/StatusNotifierWatcher"))
        return svc_error(s, caller, reply, "org.freedesktop.DBus.Error.UnknownObject");
    if (svc_interface(interface, "org.kde.StatusNotifierWatcher") &&
        (svc_is(member, "RegisterStatusNotifierItem") ||
         svc_is(member, "RegisterStatusNotifierHost"))) {
        if (gb_bus_body_read(p, h, GB_BUS_BODY_STRING, 0, &args))
            return svc_error(s, caller, reply, "org.freedesktop.DBus.Error.InvalidArgs");
        struct gb_bytes name = svc_span(p, args.texts[0]), service = name, item_path = {};
        enum svc_registration kind =
            svc_is(member, "RegisterStatusNotifierItem") ? SVC_ITEM : SVC_HOST;
        if (kind == SVC_ITEM && name.length && name.data[0] == '/') {
            service = caller;
            item_path = name;
        } else if (kind == SVC_ITEM)
            item_path = GB_BYTES_LITERAL("/StatusNotifierItem");
        if (gb_bus_name_validate(&service, GB_BUS_NAME_BUS) ||
            (kind == SVC_ITEM && gb_bus_name_validate(&item_path, GB_BUS_NAME_PATH)))
            return svc_error(s, caller, reply, "org.freedesktop.DBus.Error.InvalidArgs");
        return svc_register(s, kind, service, item_path, caller, reply, now);
    }
    if (svc_interface(interface, "org.freedesktop.DBus.Introspectable") &&
        svc_is(member, "Introspect")) {
        if (gb_bus_body_read(p, h, GB_BUS_BODY_EMPTY, 0, &args))
            return svc_error(s, caller, reply, "org.freedesktop.DBus.Error.InvalidArgs");
        body.kind = GB_BUS_BODY_STRING;
        body.value.texts[0] = (struct gb_bytes){svc_xml, sizeof(svc_xml)};
        return svc_reply(s, caller, reply, nullptr, &body);
    }
    if (svc_interface(interface, "org.freedesktop.DBus.Properties") &&
        (svc_is(member, "Get") || svc_is(member, "GetAll") || svc_is(member, "Set"))) {
        bool all = svc_is(member, "GetAll"), set = svc_is(member, "Set");
        if (gb_bus_body_read(p, h,
                             all   ? GB_BUS_BODY_STRING
                             : set ? GB_BUS_BODY_SSV
                                   : GB_BUS_BODY_SS,
                             0, &args))
            return svc_error(s, caller, reply, "org.freedesktop.DBus.Error.InvalidArgs");
        struct gb_bytes iface = svc_span(p, args.texts[0]), property = svc_span(p, args.texts[1]);
        if (!svc_known_interface(iface))
            return svc_error(s, caller, reply, "org.freedesktop.DBus.Error.UnknownInterface");
        bool watcher = !iface.length || svc_is(iface, "org.kde.StatusNotifierWatcher");
        bool known = watcher && (svc_is(property, "RegisteredStatusNotifierItems") ||
                                 svc_is(property, "IsStatusNotifierHostRegistered") ||
                                 svc_is(property, "ProtocolVersion"));
        if (!all && !known)
            return svc_error(s, caller, reply, "org.freedesktop.DBus.Error.UnknownProperty");
        if (set)
            return svc_error(s, caller, reply, "org.freedesktop.DBus.Error.PropertyReadOnly");
        return svc_properties(s, caller, reply, property, all, watcher);
    }
    return svc_error(s, caller, reply, "org.freedesktop.DBus.Error.UnknownMethod");
}
int gb_tray_service_resolved(struct gb_tray_service *s, uint64_t request, struct gb_bytes owner,
                             uint64_t lease, struct gb_bytes error, uint64_t now)
{
    if (!s)
        return -GB_EINVAL;
    uint32_t slot = svc_find(s, request);
    if (slot == SVC_NONE)
        return 0;
    const struct gb_tray_registration *p = &s->pending[slot];
    if (p->kind == SVC_MACHINE)
        return -GB_EINVAL;
    if (!s->active || p->authority != s->authority)
        return svc_pending_error(s, slot, "org.freedesktop.DBus.Error.NameHasNoOwner");
    if (now >= p->deadline)
        return svc_pending_error(s, slot, "org.freedesktop.DBus.Error.NoReply");
    struct gb_bytes service = {p->bytes, p->service_bytes};
    if ((!error.length || svc_is(error, "org.freedesktop.DBus.Error.NameHasNoOwner")) &&
        !s->hooks.current(s->context, service, owner, lease)) {
        int r = s->hooks.lookup(s->context, request, service, p->deadline);
        return r ? svc_pending_error(s, slot, "org.freedesktop.DBus.Error.Failed") : 0;
    }
    if (error.length) {
        const char *name = svc_is(error, "org.freedesktop.DBus.Error.NameHasNoOwner")
                               ? "org.freedesktop.DBus.Error.NameHasNoOwner"
                           : svc_is(error, "org.freedesktop.DBus.Error.AccessDenied")
                               ? "org.freedesktop.DBus.Error.AccessDenied"
                           : svc_is(error, "org.freedesktop.DBus.Error.NoReply")
                               ? "org.freedesktop.DBus.Error.NoReply"
                               : "org.freedesktop.DBus.Error.Failed";
        return svc_pending_error(s, slot, name);
    }
    if (gb_bus_name_validate(&owner, GB_BUS_NAME_UNIQUE))
        return svc_pending_error(s, slot, "org.freedesktop.DBus.Error.InvalidArgs");
    struct gb_bytes key = {p->bytes, p->key_bytes},
                    caller = {p->bytes + p->key_bytes, p->caller_bytes};
    struct gb_tray_roster *roster = p->kind == SVC_ITEM ? &s->items : &s->hosts;
    struct gb_tray_item_view old;
    int exists = gb_tray_roster_key(roster, key, &old);
    if (exists < 0)
        return exists;
    bool self = p->kind == SVC_HOST && s->self_host &&
                svc_equal(key, (struct gb_bytes){s->host, s->host_bytes}) &&
                svc_equal(owner, (struct gb_bytes){s->unique, s->unique_bytes});
    struct gb_bus_body empty = {};
    if (self || (exists && svc_equal(old.owner, owner))) {
        int r = svc_reply(s, caller, p->reply, nullptr, &empty);
        svc_drop(s, slot);
        return r;
    }
    int r = gb_bus_outbox_begin(s->outbox);
    if (r)
        return r;
    struct gb_bus_body text = {.kind = GB_BUS_BODY_STRING, .value.texts = {key}};
    if (p->kind == SVC_ITEM) {
        if (exists)
            r = svc_signal(s, "org.kde.StatusNotifierWatcher", "StatusNotifierItemUnregistered",
                           &text);
        if (!r)
            r = svc_signal(s, "org.kde.StatusNotifierWatcher", "StatusNotifierItemRegistered",
                           &text);
        if (!r)
            r = svc_invalidate(s);
    } else {
        r = svc_signal(s, "org.kde.StatusNotifierWatcher", "StatusNotifierHostRegistered", &empty);
        if (!r && !svc_has_host(s)) {
            const struct gb_bus_body changed = {.kind = GB_BUS_BODY_HOST_CHANGED,
                                                .value.number = 1};
            r = svc_signal(s, "org.freedesktop.DBus.Properties", "PropertiesChanged", &changed);
        }
    }
    if (!r)
        r = svc_emit(s, caller, p->reply, nullptr, &empty);
    if (!r) {
        uint64_t id, retired;
        int put = gb_tray_roster_put(roster, key, p->service_bytes, owner, &id, &retired);
        if (put < 0)
            r = put;
    }
    r = svc_finish(s, r);
    bool item = p->kind == SVC_ITEM;
    if (r) {
        int response = svc_error(s, caller, p->reply, svc_status_error(r));
        svc_drop(s, slot);
        return response;
    }
    svc_drop(s, slot);
    if (!r && item)
        s->changed = true;
    return r;
}
struct svc_retirement {
    struct gb_tray_service *service;
    bool owns_transaction;
};
static int svc_retired(void *context, const struct gb_tray_item_view *view)
{
    struct svc_retirement *retirement = context;
    struct gb_tray_service *s = retirement->service;
    if (!retirement->owns_transaction)
        return 0;
    const struct gb_bus_body body = {.kind = GB_BUS_BODY_STRING, .value.texts = {view->key}};
    return svc_signal(s, "org.kde.StatusNotifierWatcher", "StatusNotifierItemUnregistered", &body);
}
int gb_tray_service_owner_lost(struct gb_tray_service *s, struct gb_bytes name, struct gb_bytes old)
{
    if (!s || !name.length || name.length > 255 || old.length > 255 || !name.data ||
        (old.length && !old.data))
        return -GB_EINVAL;
    if (!old.length)
        return 0;
    uint8_t name_copy[255], old_copy[255];
    memcpy(name_copy, name.data, name.length);
    memcpy(old_copy, old.data, old.length);
    name.data = name_copy;
    old.data = old_copy;
    struct gb_bytes service = name.data[0] == ':' ? (struct gb_bytes){} : name;
    bool was_host = svc_has_host(s);
    int error = s->active ? gb_bus_outbox_begin(s->outbox) : 0;
    struct svc_retirement retirement = {s, s->active && !error};
    uint32_t removed = 0, hosts = 0;
    int r = gb_tray_roster_retire(&s->items, service, old, svc_retired, &retirement, &removed);
    if (!error && r)
        error = r;
    r = gb_tray_roster_retire(&s->hosts, service, old, nullptr, nullptr, &hosts);
    if (!error && r)
        error = r;
    if (removed)
        s->changed = true;
    if (retirement.owns_transaction) {
        if (!error && removed)
            error = svc_invalidate(s);
        if (!error && was_host != svc_has_host(s))
            error = svc_host_signal(s, svc_has_host(s));
        error = svc_finish(s, error);
    }
    return error;
}
int gb_tray_service_expire(struct gb_tray_service *s, uint64_t now)
{
    if (!s)
        return -GB_EINVAL;
    int error = 0;
    for (uint32_t i = 0; i < s->capacity; ++i)
        if (s->pending[i].id && now >= s->pending[i].deadline) {
            int r = svc_pending_error(s, i, "org.freedesktop.DBus.Error.NoReply");
            if (!error && r)
                error = r;
        }
    return error;
}
uint64_t gb_tray_service_deadline(const struct gb_tray_service *s)
{
    uint64_t deadline = UINT64_MAX;
    for (uint32_t i = 0; i < s->capacity; ++i)
        if (s->pending[i].id && s->pending[i].deadline < deadline)
            deadline = s->pending[i].deadline;
    return deadline;
}
void gb_tray_service_release(struct gb_tray_service *s)
{
    if (s) {
        for (uint32_t i = 0; i < s->capacity; ++i)
            if (s->pending[i].id)
                svc_drop(s, i);
        free(s->pending);
        gb_tray_roster_release(&s->items);
        gb_tray_roster_release(&s->hosts);
        *s = (struct gb_tray_service){};
    }
}
int gb_tray_service_reset(struct gb_tray_service *s)
{
    if (!s)
        return -GB_EINVAL;
    for (uint32_t i = 0; i < s->capacity; ++i)
        if (s->pending[i].id)
            svc_drop(s, i);
    int error = gb_tray_roster_clear(&s->items);
    int r = gb_tray_roster_clear(&s->hosts);
    if (!error && r)
        error = r;
    s->generation = s->authority = 0;
    s->active = s->self_host = s->machine_ready = false;
    s->unique_bytes = s->host_bytes = 0;
    s->changed = true;
    return error;
}
