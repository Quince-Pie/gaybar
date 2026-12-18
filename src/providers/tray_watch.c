#include "tray_watch.h"
#include "protocol/error.h"
#include <string.h>

static const char watcher_name[] = "org.kde.StatusNotifierWatcher";
static const char bus_name[] = "org.freedesktop.DBus";
static constexpr uint16_t SETUP = (1U << GB_TRAY_HELLO) | (1U << GB_TRAY_MATCH_OWNERS) |
                                  (1U << GB_TRAY_MATCH_WATCHER) | (1U << GB_TRAY_MACHINE) |
                                  (1U << GB_TRAY_HOST_NAME);
static struct gb_bytes literal(const char *s)
{
    return (struct gb_bytes){(const uint8_t *)s, (uint32_t)strlen(s)};
}
static struct gb_bytes name_bytes(const struct gb_tray_name *name)
{
    return (struct gb_bytes){(const uint8_t *)name->bytes, name->length};
}
static bool same(struct gb_bytes a, struct gb_bytes b)
{
    return a.length == b.length && (!a.length || !memcmp(a.data, b.data, a.length));
}
static int copy_name(struct gb_tray_name *out, struct gb_bytes bytes)
{
    if (bytes.length > 255 || (bytes.length && !bytes.data))
        return -GB_EPROTO;
    if (bytes.length)
        memmove(out->bytes, bytes.data, bytes.length);
    out->bytes[bytes.length] = 0;
    out->length = bytes.length;
    return 0;
}
static int revise(struct gb_tray_watch *w, bool owner)
{
    if (w->revision == UINT64_MAX || (owner && w->owner_generation == UINT64_MAX))
        return -GB_EOVERFLOW;
    ++w->revision;
    if (owner)
        ++w->owner_generation;
    w->done &= (uint16_t)~((1U << GB_TRAY_REGISTER_HOST) | (1U << GB_TRAY_LIST_ITEMS));
    /* Pending work can retire later, but it must not block new-owner work. Old
     * replies carry a different never-reused ticket and cannot retire a new one. */
    for (unsigned i = GB_TRAY_LOOKUP_WATCHER; i < GB_TRAY_CONTROL_COUNT; ++i)
        w->tickets[i] = 0;
    return 0;
}
static void role(struct gb_tray_watch *w)
{
    if ((w->done & SETUP) != SETUP)
        w->role = GB_TRAY_STARTING;
    else if (!w->owner.length)
        w->role = GB_TRAY_WAITING;
    else if (same(name_bytes(&w->owner), name_bytes(&w->unique)))
        w->role = GB_TRAY_WATCHER;
    else
        w->role = GB_TRAY_HOST;
}
static int set_owner(struct gb_tray_watch *w, struct gb_bytes name)
{
    if (name.length > 255 || (name.length && (!name.data || name.data[0] != ':')))
        return -GB_EPROTO;
    bool changed = !w->owner_known || !same(name_bytes(&w->owner), name);
    if (!changed)
        return 0;
    int r = revise(w, true);
    if (r)
        return r;
    r = copy_name(&w->owner, name);
    if (r)
        return r;
    w->owner_known = true;
    w->claim_denied = false;
    role(w);
    return 1;
}
static int host_name(struct gb_tray_watch *w)
{
    uint64_t hash = UINT64_C(14695981039346656037);
    for (uint32_t i = 0; i < w->unique.length; ++i)
        hash = (hash ^ (uint8_t)w->unique.bytes[i]) * UINT64_C(1099511628211);
    /* A fixed identifier format must not pull libc's general stdio/FD paths
     * into the capability-only module. These are bounded integer encodings. */
    static constexpr char prefix[] = "org.kde.StatusNotifierHost-gaybar-";
    static constexpr char digits[] = "0123456789abcdef";
    static_assert(sizeof(w->host) >= sizeof(prefix) + 16 + 1 + 20);
    uint32_t length = sizeof(prefix) - 1;
    memcpy(w->host, prefix, length);
    for (unsigned i = 0; i < 16; ++i)
        w->host[length++] = digits[(hash >> ((15 - i) * 4)) & 15];
    w->host[length++] = '-';
    char decimal[20];
    uint32_t at = sizeof(decimal);
    uint64_t nonce = w->host_nonce;
    do {
        decimal[--at] = (char)('0' + nonce % 10);
        nonce /= 10;
    } while (nonce);
    memcpy(w->host + length, decimal + at, sizeof(decimal) - at);
    length += (uint32_t)sizeof(decimal) - at;
    w->host[length] = 0;
    w->host_length = length;
    return 0;
}
void gb_tray_watch_init(struct gb_tray_watch *w)
{
    *w = (struct gb_tray_watch){.revision = 1, .role = GB_TRAY_STARTING};
}
int gb_tray_watch_next(struct gb_tray_watch *w, struct gb_tray_control *out)
{
    if (!w || !out)
        return -GB_EINVAL;
    unsigned chosen = GB_TRAY_CONTROL_COUNT;
    if (!(w->done & (1U << GB_TRAY_HELLO))) {
        if (!w->tickets[GB_TRAY_HELLO])
            chosen = GB_TRAY_HELLO;
    } else {
        for (unsigned i = GB_TRAY_MATCH_OWNERS; i <= GB_TRAY_HOST_NAME; ++i)
            if (!(w->done & (1U << i)) && !w->tickets[i]) {
                chosen = i;
                break;
            }
        if (chosen == GB_TRAY_CONTROL_COUNT && (w->done & SETUP) == SETUP) {
            if (!w->owner_known)
                chosen = GB_TRAY_LOOKUP_WATCHER;
            else if (!w->owner.length && !w->claim_denied)
                chosen = GB_TRAY_CLAIM_WATCHER;
            else if (w->owner.length && !same(name_bytes(&w->owner), name_bytes(&w->unique))) {
                if (!(w->done & (1U << GB_TRAY_REGISTER_HOST)))
                    chosen = GB_TRAY_REGISTER_HOST;
                else if (!(w->done & (1U << GB_TRAY_LIST_ITEMS)))
                    chosen = GB_TRAY_LIST_ITEMS;
            }
        }
    }
    if (chosen == GB_TRAY_CONTROL_COUNT || w->tickets[chosen])
        return 0;
    if (w->next_ticket == UINT64_MAX)
        return -GB_EOVERFLOW;
    *out = (struct gb_tray_control){
        .kind = (enum gb_tray_control_kind)chosen,
        .ticket = ++w->next_ticket,
        .message = {.kind = 1,
                    .flags = 2,
                    .path = GB_BYTES_LITERAL("/org/freedesktop/DBus"),
                    .interface = GB_BYTES_LITERAL("org.freedesktop.DBus"),
                    .destination = GB_BYTES_LITERAL("org.freedesktop.DBus")}};
    struct gb_bus_body *b = &out->body;
    switch (chosen) {
    case GB_TRAY_HELLO:
        out->message.member = GB_BYTES_LITERAL("Hello");
        break;
    case GB_TRAY_MATCH_OWNERS:
    case GB_TRAY_MATCH_WATCHER:
        out->message.member = GB_BYTES_LITERAL("AddMatch");
        b->kind = GB_BUS_BODY_STRING;
        b->value.texts[0] =
            chosen == GB_TRAY_MATCH_OWNERS
                ? GB_BYTES_LITERAL("type='signal',sender='org.freedesktop.DBus',"
                                   "interface='org.freedesktop.DBus',"
                                   "path='/org/freedesktop/DBus',member='NameOwnerChanged'")
                : GB_BYTES_LITERAL("type='signal',interface='org.kde.StatusNotifierWatcher',"
                                   "path='/StatusNotifierWatcher'");
        break;
    case GB_TRAY_MACHINE:
        out->message.interface = GB_BYTES_LITERAL("org.freedesktop.DBus.Peer");
        out->message.member = GB_BYTES_LITERAL("GetMachineId");
        break;
    case GB_TRAY_HOST_NAME:
    case GB_TRAY_CLAIM_WATCHER:
        out->message.member = GB_BYTES_LITERAL("RequestName");
        b->kind = GB_BUS_BODY_SU;
        b->value.su.text = chosen == GB_TRAY_HOST_NAME
                               ? (struct gb_bytes){(const uint8_t *)w->host, w->host_length}
                               : literal(watcher_name);
        /* Never REPLACE_EXISTING or queue. A fallback watcher permits a later
         * watcher to replace it, then reconciles as a host of the new owner. */
        b->value.su.number = chosen == GB_TRAY_HOST_NAME ? 4 : 5;
        break;
    case GB_TRAY_LOOKUP_WATCHER:
        out->message.member = GB_BYTES_LITERAL("GetNameOwner");
        b->kind = GB_BUS_BODY_STRING;
        b->value.texts[0] = literal(watcher_name);
        break;
    case GB_TRAY_REGISTER_HOST:
    case GB_TRAY_LIST_ITEMS:
        out->message.destination = name_bytes(&w->owner);
        out->message.path = GB_BYTES_LITERAL("/StatusNotifierWatcher");
        if (chosen == GB_TRAY_REGISTER_HOST) {
            out->message.interface = literal(watcher_name);
            out->message.member = GB_BYTES_LITERAL("RegisterStatusNotifierHost");
            b->kind = GB_BUS_BODY_STRING;
            b->value.texts[0] = (struct gb_bytes){(const uint8_t *)w->host, w->host_length};
        } else {
            out->message.interface = GB_BYTES_LITERAL("org.freedesktop.DBus.Properties");
            out->message.member = GB_BYTES_LITERAL("Get");
            b->kind = GB_BUS_BODY_SS;
            b->value.texts[0] = literal(watcher_name);
            b->value.texts[1] = GB_BYTES_LITERAL("RegisteredStatusNotifierItems");
        }
        break;
    default:
        return -GB_EINVAL;
    }
    w->tickets[chosen] = out->ticket;
    w->scopes[chosen] = w->revision;
    return 1;
}
static unsigned find_ticket(const struct gb_tray_watch *w, uint64_t ticket)
{
    if (ticket)
        for (unsigned i = 0; i < GB_TRAY_CONTROL_COUNT; ++i)
            if (w->tickets[i] == ticket)
                return i;
    return GB_TRAY_CONTROL_COUNT;
}
void gb_tray_watch_refresh(struct gb_tray_watch *w)
{
    if (w && w->role == GB_TRAY_HOST && !w->tickets[GB_TRAY_LIST_ITEMS])
        w->done &= (uint16_t)~(1U << GB_TRAY_LIST_ITEMS);
}
int gb_tray_watch_retry_items(struct gb_tray_watch *w, uint64_t ticket)
{
    if (!w)
        return -GB_EINVAL;
    unsigned kind = find_ticket(w, ticket);
    if (kind == GB_TRAY_CONTROL_COUNT)
        return 0;
    if (kind != GB_TRAY_LIST_ITEMS)
        return -GB_EINVAL;
    w->tickets[kind] = 0;
    w->done &= (uint16_t)~(1U << kind);
    return 1;
}
int gb_tray_watch_items_observed(struct gb_tray_watch *w, uint64_t authority)
{
    if (!w)
        return -GB_EINVAL;
    if (w->role != GB_TRAY_HOST || !authority || w->owner_generation != authority)
        return 0;
    w->tickets[GB_TRAY_LIST_ITEMS] = 0;
    w->done |= 1U << GB_TRAY_LIST_ITEMS;
    return 1;
}
int gb_tray_watch_current(const struct gb_tray_watch *w, uint64_t ticket, struct gb_bytes *sender)
{
    if (!w || !sender)
        return -GB_EINVAL;
    unsigned kind = find_ticket(w, ticket);
    if (kind == GB_TRAY_CONTROL_COUNT ||
        (kind >= GB_TRAY_LOOKUP_WATCHER && w->scopes[kind] != w->revision))
        return 0;
    *sender = kind >= GB_TRAY_REGISTER_HOST ? name_bytes(&w->owner) : literal(bus_name);
    return 1;
}
int gb_tray_watch_finish(struct gb_tray_watch *w, uint64_t ticket, struct gb_bytes error,
                         struct gb_bytes text, uint32_t number)
{
    if (!w)
        return -GB_EINVAL;
    unsigned kind = find_ticket(w, ticket);
    if (kind == GB_TRAY_CONTROL_COUNT)
        return 0;
    w->tickets[kind] = 0;
    if (kind >= GB_TRAY_LOOKUP_WATCHER && w->scopes[kind] != w->revision)
        return 0;
    if (error.length) {
        if (kind == GB_TRAY_LOOKUP_WATCHER &&
            same(error, GB_BYTES_LITERAL("org.freedesktop.DBus.Error.NameHasNoOwner")))
            return set_owner(w, (struct gb_bytes){});
        if (kind == GB_TRAY_CLAIM_WATCHER &&
            same(error, GB_BYTES_LITERAL("org.freedesktop.DBus.Error.AccessDenied"))) {
            w->claim_denied = true; /* A later owner signal wakes reconciliation. */
            return 0;
        }
        return -GB_EIO;
    }
    int r = 0;
    if (kind == GB_TRAY_HELLO) {
        if (text.length < 2 || !text.data || text.data[0] != ':')
            return -GB_EPROTO;
        r = copy_name(&w->unique, text);
        if (!r)
            r = host_name(w);
    } else if (kind == GB_TRAY_MACHINE) {
        if (text.length != 32 || !text.data)
            return -GB_EPROTO;
        for (uint32_t i = 0; i < 32; ++i)
            if (!((text.data[i] >= '0' && text.data[i] <= '9') ||
                  (text.data[i] >= 'a' && text.data[i] <= 'f') ||
                  (text.data[i] >= 'A' && text.data[i] <= 'F')))
                return -GB_EPROTO;
        memcpy(w->machine, text.data, 32);
    } else if (kind == GB_TRAY_HOST_NAME || kind == GB_TRAY_CLAIM_WATCHER) {
        if (number == 3) { /* Another owner remains; never replace it. */
            if (kind == GB_TRAY_HOST_NAME) {
                if (w->host_nonce == UINT64_MAX)
                    return -GB_EOVERFLOW;
                ++w->host_nonce;
                return host_name(w);
            }
            w->owner_known = false;
            return 0;
        }
        if (number != 1 && number != 4)
            return -GB_EPROTO; /* DO_NOT_QUEUE cannot return IN_QUEUE. */
        if (kind == GB_TRAY_CLAIM_WATCHER)
            return set_owner(w, name_bytes(&w->unique));
    } else if (kind == GB_TRAY_LOOKUP_WATCHER)
        return set_owner(w, text);
    if (r)
        return r;
    w->done |= (uint16_t)(1U << kind);
    role(w);
    return 0;
}
int gb_tray_watch_retry_lookup(struct gb_tray_watch *w, uint64_t ticket)
{
    if (!w)
        return -GB_EINVAL;
    unsigned kind = find_ticket(w, ticket);
    if (kind == GB_TRAY_CONTROL_COUNT)
        return 0;
    if (kind != GB_TRAY_LOOKUP_WATCHER)
        return -GB_EINVAL;
    w->tickets[kind] = 0;
    return 1;
}
int gb_tray_watch_owner(struct gb_tray_watch *w, struct gb_bytes name, struct gb_bytes old_owner,
                        struct gb_bytes new_owner)
{
    if (!w)
        return -GB_EINVAL;
    if (!new_owner.length && old_owner.length && same(name, old_owner)) {
        if (same(name, name_bytes(&w->unique)))
            return -GB_ECONNRESET;
        if (w->owner_known && same(name, name_bytes(&w->owner)))
            return set_owner(w, (struct gb_bytes){});
    }
    if (same(name, literal(watcher_name)))
        return set_owner(w, new_owner);
    if (same(name, (struct gb_bytes){(const uint8_t *)w->host, w->host_length}) &&
        same(old_owner, name_bytes(&w->unique)) && !same(new_owner, name_bytes(&w->unique))) {
        if (w->host_nonce == UINT64_MAX)
            return -GB_EOVERFLOW;
        int r = revise(w, false);
        if (r)
            return r;
        ++w->host_nonce;
        w->done &= (uint16_t)~(1U << GB_TRAY_HOST_NAME);
        w->tickets[GB_TRAY_HOST_NAME] = 0;
        role(w);
        return host_name(w);
    }
    return 0;
}
