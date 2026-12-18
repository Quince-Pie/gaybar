/* Wayland tray protocol provider. Presentation resources and menus are layered
 * on the retained item state; the transport and ownership domains stay here. */
#include "module/bus_calls.h"
#include "module/bus_message.h"
#include "module/bus_owners.h"
#include "module/model_writer.h"
#include "providers/tray_host.h"
#include "providers/tray_items.h"
#include "providers/tray_service.h"
#include "providers/tray_state.h"
#include "providers/tray_watch.h"
#include "tray_action_types.h"
#include "tray_icon_types.h"
#include "tray_menu_types.h"
#include "tray_options.h"
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

struct query {
    struct gb_bus_message message;
    uint64_t ticket;
    uint32_t serial;
};
#include "tray_owner_types.h"
static struct {
    struct tray_options options;
    struct gb_bus_transport bus;
    struct gb_bus_calls calls;
    struct gb_bus_owners resolver;
    struct gb_tray_watch watch;
    struct gb_tray_service service;
    struct gb_tray_host host;
    struct gb_tray_items items;
    struct tray_icons icons;
    struct tray_actions actions;
    struct tray_menu_state menu;
    struct gb_bus_outbox outbox;
    struct owner_clients owners;
    struct gb_buffer owner_rpcs;
    uint32_t owner_rpc_free;
    uint64_t property_revision, property_admission_retry;
    bool property_service, property_admission;
    struct query item_matches[2];
    uint8_t item_matches_done;
    bool properties_changed;
    bool publication_deferred;
    int publication_error;
    uint64_t item_output_bytes;
    uint64_t write_deadline;
    bool output_turn;
    struct query queries[GB_TRAY_CONTROL_COUNT];
    uint64_t epoch, connection, markers, reloads, host_retry, host_scan_revision;
    int observed_error;
    enum gb_bus_phase observed_phase;
    bool changed;
} client;
static struct gb_bytes span(const struct gb_bus_packet *p, struct gb_bus_span s)
{
    return (struct gb_bytes){p->bytes.data + s.offset, s.length};
}
static bool same(struct gb_bytes a, struct gb_bytes b)
{
    return a.length == b.length && (!a.length || !memcmp(a.data, b.data, a.length));
}
static bool equal(struct gb_bytes a, const char *b)
{
    return same(a, (struct gb_bytes){(const uint8_t *)b, (uint32_t)strlen(b)});
}
static uint64_t tray_after(uint64_t now, uint64_t delay)
{
    return delay >= UINT64_MAX - now ? UINT64_MAX - 1 : now + delay;
}
static struct gb_bytes unique(void)
{
    return (struct gb_bytes){(const uint8_t *)client.watch.unique.bytes,
                             client.watch.unique.length};
}
static uint32_t items_count(void)
{
    return client.service.active ? client.service.items.count : client.host.ready;
}
static size_t items_text_bytes(void)
{
    return client.service.active ? gb_tray_roster_text_bytes(&client.service.items)
                                 : client.host.text_bytes;
}
static int items_id(uint64_t id, struct gb_tray_item_view *out)
{
    return client.service.active ? gb_tray_roster_id(&client.service.items, id, out)
                                 : gb_tray_host_id(&client.host, id, true, out);
}
static int items_next(struct gb_tray_roster_cursor *cursor, struct gb_tray_item_view *out)
{
    return client.service.active ? gb_tray_roster_next(&client.service.items, cursor, out)
                                 : gb_tray_host_next(&client.host, cursor, true, out);
}
static uint64_t publication_bytes(uint32_t size, struct gb_bytes name)
{
    return (uint64_t)size + name.length + 4 + GB_RECORD_HEADER + 20 + GB_PROVIDER_HEADER + 4;
}
static int publication_space(uint64_t total)
{
    uint64_t needed = total - GB_PROVIDER_HEADER - 4;
    uint32_t available = gb_module_output_available();
    if (needed <= available)
        return 0;
    uint64_t fresh = (uint64_t)available + gb_module_mark().length - GB_PROVIDER_HEADER;
    return needed <= fresh ? 1 : -GB_EMSGSIZE;
}
/* Private implementation fragments have explicit dependencies. */
// clang-format off
#define GB_TRAY_MENU_ICON_SUPPORT 1
static uint16_t tray_icon_target_size(void);
static uint16_t tray_icon_target_scale(void);
static struct gb_bytes tray_icon_target_theme(void);
static bool tray_menu_icon_borrow(uint32_t item_id, struct gb_bytes *name,
                                  struct gb_bytes *theme_path, struct gb_bytes *png_data);
static void tray_menu_icon_published(struct tray_icon_task *t);
static void tray_menu_icon_failed(struct tray_icon_task *t, int error);
static void menu_on_item_removed(uint64_t id);
static void menu_on_item_changed(uint64_t id);
#include "tray_icons.h"
#include "tray_properties.h"
static bool action_prefers_menu(uint64_t registration)
{
    const struct gb_tray_item *q = property_find(registration);
    struct gb_tray_saved_property v;
    return q && (q->state.usable & (1U << GB_TRAY_ITEM_IS_MENU)) &&
           gb_tray_state_get(&q->state, GB_TRAY_ITEM_IS_MENU, &v) == 1 && v.number != 0;
}
#define GB_TRAY_MENU_ACTION_SUPPORT 1
static int menu_action_admit(const struct gb_action *input, uint64_t operation, uint64_t now,
                             bool *handled);
#include "tray_actions.h"
#include "tray_menu.h"
#include "tray_owner_clients.h"
#include "tray_owner_io.h"
#include "tray_membership.h"
#include "tray_config.h"
// clang-format on
static int clear_queries(void)
{
    property_clear();
    int error = gb_tray_service_reset(&client.service);
    if (client.host.generation) {
        int r = gb_tray_host_sync(&client.host, client.host.generation, 0);
        if (r < 0 && !error)
            error = r;
    }
    gb_bus_outbox_clear(&client.outbox);
    int reset = gb_bus_owners_reset(&client.resolver);
    if (reset && !error)
        error = reset;
    struct owner_rpc *rpcs = (void *)client.owner_rpcs.data;
    for (uint32_t i = 0; i < client.owner_rpcs.length / sizeof(*rpcs); ++i)
        gb_bus_message_release(&rpcs[i].message);
    owner_clients_clear();
    client.owner_rpcs.length = 0;
    client.owner_rpc_free = UINT32_MAX;
    client.write_deadline = UINT64_MAX;
    struct gb_bus_call call;
    while (gb_bus_calls_take(&client.calls, UINT64_MAX, &call) == 1) {
        if (call.tag & ACTION_TAG)
            action_complete(&call, call.offered ? GB_ACTION_UNKNOWN : GB_ACTION_NOT_SENT,
                            -GB_ECONNRESET);
        else if (call.tag & MENU_TAG) {
            uint64_t mslot = call.tag & ~MENU_TAG;
            if (mslot < TRAY_MENU_MAX_RPCS && client.menu.rpcs[mslot].action_slot != UINT32_MAX)
                action_enqueue_done(client.menu.rpcs[mslot].action_slot,
                                    call.offered ? GB_ACTION_UNKNOWN : GB_ACTION_NOT_SENT,
                                    -GB_ECONNRESET);
        }
    }
    menu_clear_connection();
    for (unsigned i = 0; i < GB_TRAY_CONTROL_COUNT; ++i) {
        gb_bus_message_release(&client.queries[i].message);
        client.queries[i] = (struct query){};
    }
    gb_tray_watch_init(&client.watch);
    client.host_retry = 0;
    client.changed = true;
    return error;
}
static int packet(const struct gb_bus_packet *p)
{
    struct gb_bus_header h;
    int r = gb_bus_wire_header(p, &h);
    if (r)
        return r;
    struct gb_bus_body_view body = {};
    if (p->kind == 4) {
        if (equal(span(p, h.sender), "org.freedesktop.DBus") &&
            equal(span(p, h.path), "/org/freedesktop/DBus") &&
            equal(span(p, h.interface), "org.freedesktop.DBus") &&
            equal(span(p, h.member), "NameOwnerChanged")) {
            r = gb_bus_body_read(p, &h, GB_BUS_BODY_SSS, 0, &body);
            if (r)
                return r;
            struct gb_bytes name = span(p, body.texts[0]);
            struct gb_bytes old = span(p, body.texts[1]), next = span(p, body.texts[2]);
            r = gb_bus_name_validate(&name, GB_BUS_NAME_BUS);
            if (!r && old.length)
                r = gb_bus_name_validate(&old, GB_BUS_NAME_UNIQUE);
            if (!r && next.length)
                r = gb_bus_name_validate(&next, GB_BUS_NAME_UNIQUE);
            if (r)
                return r;
            uint64_t revision = client.watch.revision;
            r = gb_tray_watch_owner(&client.watch, name, old, next);
            client.changed |= revision != client.watch.revision;
            if (r < 0)
                return r;
            r = sync_collections();
            if (!r)
                r = owner_event(name, old, next);
            if (!r && client.menu.open)
                menu_on_item_changed(client.menu.registration);
            return r;
        }
        if (equal(span(p, h.path), "/StatusNotifierWatcher") &&
            equal(span(p, h.interface), "org.kde.StatusNotifierWatcher") &&
            equal(span(p, h.member), "StatusNotifierHostRegistered") &&
            !same(span(p, h.sender), unique()) &&
            same(span(p, h.sender), (struct gb_bytes){(const uint8_t *)client.watch.owner.bytes,
                                                      client.watch.owner.length})) {
            r = gb_bus_body_read(p, &h, GB_BUS_BODY_EMPTY, 0, &body);
            if (r)
                return r;
            if (client.markers == UINT64_MAX)
                return -GB_EOVERFLOW;
            ++client.markers;
            client.changed = true;
        }
        r = host_signal(p, &h);
        if (!r)
            r = property_signal(p, &h);
        return r ? r : menu_signal(p, &h);
    }
    if (p->kind == 1)
        return gb_tray_service_dispatch(&client.service, p, &h, gb_module_monotonic());
    if (p->kind != 2 && p->kind != 3)
        return 0;
    struct gb_bus_call call;
    r = gb_bus_calls_find(&client.calls, p->generation, h.reply, &call);
    if (r <= 0)
        return r;
    if (!call.offered)
        return -GB_EPROTO;
    if (call.tag & ACTION_TAG)
        return action_response(p, &h, &call);
    if (call.tag & PROPERTY_TAG)
        return property_reply(p, &h, &call);
    if (call.tag & MENU_TAG)
        return menu_reply(p, &h, &call);
    if (call.tag >= GB_TRAY_CONTROL_COUNT)
        return owner_reply(p, &h, &call);
    unsigned kind = (unsigned)call.tag;
    struct query *q = &client.queries[kind];
    struct gb_bytes sender;
    r = gb_tray_watch_current(&client.watch, q->ticket, &sender);
    if (r <= 0)
        return r;
    if (!same(span(p, h.sender), sender) ||
        (kind != GB_TRAY_HELLO && !same(span(p, h.destination), unique())))
        return 0;
    struct gb_bytes error = p->kind == 3 ? span(p, h.error) : (struct gb_bytes){};
    struct gb_bytes text = {};
    if (p->kind == 2) {
        enum gb_bus_body_kind shape =
            kind == GB_TRAY_HELLO || kind == GB_TRAY_MACHINE || kind == GB_TRAY_LOOKUP_WATCHER
                ? GB_BUS_BODY_STRING
            : kind == GB_TRAY_HOST_NAME || kind == GB_TRAY_CLAIM_WATCHER ? GB_BUS_BODY_U32
            : kind == GB_TRAY_LIST_ITEMS                                 ? GB_BUS_BODY_V_STRINGS
                                                                         : GB_BUS_BODY_EMPTY;
        r = gb_bus_body_read(p, &h, shape, client.options.decode_bytes, &body);
        if (r)
            return kind == GB_TRAY_LIST_ITEMS ? host_list_failure(gb_module_monotonic()) : r;
        text = span(p, body.texts[0]);
        if (kind == GB_TRAY_HELLO || kind == GB_TRAY_LOOKUP_WATCHER)
            r = gb_bus_name_validate(&text, GB_BUS_NAME_UNIQUE);
        if (!r && kind == GB_TRAY_HELLO && !same(span(p, h.destination), text))
            r = -GB_EPROTO;
        if (r) {
            gb_bus_body_release(&body);
            return r;
        }
    }
    if (kind == GB_TRAY_LIST_ITEMS) {
        struct gb_tray_host_report report;
        r = error.length ? -GB_EIO
                         : gb_tray_host_snapshot(&client.host, p->generation, q->ticket, p->bytes,
                                                 body.array, body.count, &report);
        if (r == 1 && report.invalid && client.host.needs_snapshot)
            client.host_retry = tray_after(gb_module_monotonic(), client.options.retry);
        if (r < 0) {
            if (r == -GB_EOVERFLOW) {
                gb_bus_body_release(&body);
                return r;
            }
            (void)gb_tray_host_abort(&client.host, p->generation, q->ticket);
            r = gb_tray_watch_retry_items(&client.watch, q->ticket);
            client.host_retry = tray_after(gb_module_monotonic(), client.options.retry);
        } else
            r = gb_tray_watch_finish(&client.watch, q->ticket, (struct gb_bytes){}, text,
                                     body.number);
        client.properties_changed = true;
    } else
        r = gb_tray_watch_finish(&client.watch, q->ticket, error, text, body.number);
    gb_bus_body_release(&body);
    if (r < 0)
        return r;
    if (gb_bus_calls_remove(&client.calls, p->generation, h.reply, &call) != 1)
        return -GB_EPROTO;
    gb_bus_message_release(&q->message);
    *q = (struct query){};
    if (kind == GB_TRAY_HELLO && !error.length)
        r = gb_bus_transport_confirm(&client.bus);
    client.changed = true;
    if (r < 0)
        return r;
    return sync_collections();
}
static int reconcile(uint64_t now)
{
    if (client.host.needs_snapshot && !client.host.snapshot && now >= client.host_retry)
        gb_tray_watch_refresh(&client.watch);
    for (unsigned i = 0; i < GB_TRAY_CONTROL_COUNT; ++i) {
        struct query *q = &client.queries[i];
        struct gb_bytes sender;
        if (q->ticket && !gb_tray_watch_current(&client.watch, q->ticket, &sender)) {
            struct gb_bus_call discarded;
            if (i == GB_TRAY_LOOKUP_WATCHER)
                owner_cancel(&client.watch, q->ticket);
            else if (gb_bus_calls_remove(&client.calls, client.bus.generation, q->serial,
                                         &discarded) != 1)
                return -GB_EPROTO;
            gb_bus_message_release(&q->message);
            *q = (struct query){};
        }
    }
    for (unsigned i = 0; i < GB_TRAY_CONTROL_COUNT; ++i) {
        if (client.watch.role == GB_TRAY_HOST && now < client.host_retry &&
            (client.watch.done & (1U << GB_TRAY_REGISTER_HOST)))
            break;
        struct gb_tray_control c;
        int r = gb_tray_watch_next(&client.watch, &c);
        if (r < 0)
            return r;
        if (!r)
            break;
        struct query *q = &client.queries[c.kind];
        if (q->ticket)
            return -GB_EPROTO;
        q->ticket = c.ticket;
        if (c.kind == GB_TRAY_LOOKUP_WATCHER) {
            r = owner_lookup(&client.watch, c.ticket, c.body.value.texts[0],
                             tray_after(now, client.options.timeout));
            if (r)
                return r;
            continue;
        }
        r = gb_bus_calls_add(&client.calls, c.kind, tray_after(now, client.options.timeout),
                             &q->serial);
        if (r)
            return r;
        if (c.kind == GB_TRAY_LIST_ITEMS) {
            r = gb_tray_host_begin(&client.host, c.ticket);
            if (r)
                return r;
        }
        c.message.serial = q->serial;
        r = gb_bus_message_encode(&c.message, &c.body, client.options.message_bytes, &q->message);
        if (r)
            return r;
    }
    int r = host_reconcile(now);
    return r ? r : property_reconcile(now);
}
static int publish(void)
{
    struct gb_module_mark mark = gb_module_mark();
    const struct gb_column_spec fields[] = {
        {GB_BYTES_LITERAL("generation"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("owner_generation"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("role"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("ready"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("items"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("markers"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("owner"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("host"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("error"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("publication_error"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("item_output_bytes"), {}, GB_VALUE_U64, false}};
    enum { COLUMNS = sizeof(fields) / sizeof(*fields) };
    uint32_t text_bytes = client.watch.owner.length + client.watch.host_length, size;
    int r = gb_model_size(fields, COLUMNS, 1, text_bytes, &size);
    if (!r)
        r = publication_space(publication_bytes(size, GB_BYTES_LITERAL("tray_state")));
    if (r)
        return r;
    uint8_t *bytes;
    if (!r)
        r = gb_module_model(GB_BYTES_LITERAL("tray_state"), size, &bytes);
    struct gb_model_writer writer;
    struct gb_write_column columns[COLUMNS];
    if (!r)
        r = gb_model_write_begin(&writer, bytes, size, fields, columns, COLUMNS, 1, text_bytes,
                                 gb_module_monotonic(), client.epoch);
    if (!r)
        r = gb_model_write_id(&writer, 0, 0);
    uint64_t values[] = {client.bus.generation, client.watch.owner_generation, client.watch.role};
    for (uint32_t i = 0; !r && i < 3; ++i)
        r = gb_model_write_u64(&writer, 0, i, values[i]);
    if (!r)
        r = gb_model_write_bool(
            &writer, 0, 3,
            client.bus.phase == GB_BUS_READY &&
                (client.watch.role == GB_TRAY_WATCHER ||
                 (client.watch.role == GB_TRAY_HOST &&
                  (client.watch.done & (1U << GB_TRAY_LIST_ITEMS)) && !client.host.needs_snapshot &&
                  !client.host.snapshot && client.host.wanted == client.host.ready)));
    if (!r)
        r = gb_model_write_u64(&writer, 0, 4, items_count());
    if (!r)
        r = gb_model_write_u64(&writer, 0, 5, client.markers);
    if (!r)
        r = gb_model_write_text(&writer, 0, 6,
                                (struct gb_bytes){(const uint8_t *)client.watch.owner.bytes,
                                                  client.watch.owner.length});
    if (!r)
        r = gb_model_write_text(
            &writer, 0, 7,
            (struct gb_bytes){(const uint8_t *)client.watch.host, client.watch.host_length});
    if (!r)
        r = gb_model_write_u64(&writer, 0, 8, (uint64_t)-(int64_t)client.bus.error);
    if (!r)
        r = gb_model_write_u64(&writer, 0, 9, (uint64_t)-(int64_t)client.publication_error);
    if (!r)
        r = gb_model_write_u64(&writer, 0, 10, client.item_output_bytes);
    if (!r)
        client.changed = false;
    else
        gb_module_rollback(mark);
    return r;
}
static int expire_calls(uint64_t now)
{
    for (unsigned work = 0; work < client.options.work; ++work) {
        struct gb_bus_call call;
        int r = gb_bus_calls_due(&client.calls, now, &call);
        if (r <= 0)
            return r;
        if (call.tag & ACTION_TAG) {
            r = action_finish(&call, call.offered ? GB_ACTION_UNKNOWN : GB_ACTION_NOT_SENT,
                              -GB_ETIMEDOUT);
            if (r)
                return r;
        } else if (call.tag & PROPERTY_TAG) {
            uint64_t index = call.tag & ~PROPERTY_TAG;
            if (index < 2)
                return -GB_ETIMEDOUT;
            index -= 2;
            if (index >= client.items.capacity)
                return -GB_EPROTO;
            r = gb_tray_items_fail(&client.items, (uint32_t)index, call.serial, -GB_ETIMEDOUT,
                                   tray_after(now, client.options.retry));
            if (r != 1)
                return r ? r : -GB_EPROTO;
            client.properties_changed = true;
        } else if (call.tag & MENU_TAG) {
            r = menu_timeout(&call, now);
            if (r)
                return r;
        } else if (call.tag >= GB_TRAY_CONTROL_COUNT) {
            r = owner_timeout(&call);
            if (r)
                return r;
        } else if (call.tag == GB_TRAY_LIST_ITEMS) {
            r = host_list_failure(now);
            if (r)
                return r;
        } else
            return -GB_ETIMEDOUT;
    }
    return gb_bus_calls_deadline(&client.calls) <= now ? 1 : 0;
}
/* Power-of-two stride (64B on wasm32, 128B on 64-bit) keeps LLVM SCEV trip-count
 * shifts free of __udivti3 in AOT while preserving <= 8B alignment for calloc(). */
struct tray_pub_row {
    union {
        struct {
            struct gb_tray_item_view item;
            struct gb_bytes key;
            struct gb_tray_item *prop;
            uint32_t id_rank;
            uint8_t pin_rank, status_rank, category_rank;
        };
        uint8_t stride_pad[sizeof(void *) == 8 ? 128 : 64];
    };
};
static_assert((sizeof(struct tray_pub_row) & (sizeof(struct tray_pub_row) - 1)) == 0);
static uint64_t tray_row_prop_text(const struct gb_tray_item *q)
{
    if (!q)
        return 0;
    static const enum gb_tray_property fields[] = {GB_TRAY_CATEGORY,        GB_TRAY_ID,
                                                   GB_TRAY_TITLE,           GB_TRAY_STATUS,
                                                   GB_TRAY_ICON_THEME_PATH, GB_TRAY_MENU,
                                                   GB_TRAY_ICON_NAME,       GB_TRAY_OVERLAY_NAME,
                                                   GB_TRAY_ATTENTION_NAME,  GB_TRAY_ATTENTION_MOVIE,
                                                   GB_TRAY_TOOLTIP};
    uint64_t total = 0;
    for (unsigned f = 0; f < sizeof(fields) / sizeof(*fields); ++f) {
        unsigned count = fields[f] == GB_TRAY_TOOLTIP ? 3 : 1;
        struct gb_tray_saved_property value;
        if ((q->state.usable & (1U << fields[f])) &&
            gb_tray_state_get(&q->state, fields[f], &value) == 1)
            for (unsigned i = 0; i < count; ++i)
                total += value.text[i].length;
    }
    return total;
}
static int tray_bytes_cmp_ci(struct gb_bytes a, struct gb_bytes b)
{
    uint32_t n = a.length < b.length ? a.length : b.length;
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t ca = a.data[i], cb = b.data[i];
        if (ca >= 'A' && ca <= 'Z')
            ca = (uint8_t)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z')
            cb = (uint8_t)(cb + ('a' - 'A'));
        if (ca != cb)
            return ca < cb ? -1 : 1;
    }
    if (a.length != b.length)
        return a.length < b.length ? -1 : 1;
    return n ? memcmp(a.data, b.data, n) : 0;
}
static int tray_pub_row_cmp(const struct tray_pub_row *a, const struct tray_pub_row *b)
{
    if (a->pin_rank != b->pin_rank)
        return a->pin_rank < b->pin_rank ? -1 : 1;
    if (client.options.sort == TRAY_SORT_STATUS && a->status_rank != b->status_rank)
        return a->status_rank < b->status_rank ? -1 : 1;
    if (client.options.sort == TRAY_SORT_CATEGORY && a->category_rank != b->category_rank)
        return a->category_rank < b->category_rank ? -1 : 1;
    if (client.options.sort == TRAY_SORT_ID) {
        int c = tray_bytes_cmp_ci(a->key, b->key);
        if (c)
            return c;
    }
    return (a->item.id > b->item.id) - (a->item.id < b->item.id);
}
static void tray_pub_row_sift(struct tray_pub_row *items, uint32_t count, uint32_t root)
{
    while (root < count / 2u) {
        uint32_t child = root * 2u + 1u;
        if (child + 1u < count && tray_pub_row_cmp(&items[child], &items[child + 1u]) < 0)
            ++child;
        if (tray_pub_row_cmp(&items[root], &items[child]) >= 0)
            return;
        struct tray_pub_row tmp = items[root];
        items[root] = items[child];
        items[child] = tmp;
        root = child;
    }
}
static void tray_pub_row_sort(struct tray_pub_row *items, uint32_t count)
{
    for (uint32_t i = count / 2u; i > 0; --i)
        tray_pub_row_sift(items, count, i - 1u);
    for (uint32_t i = count; i > 1u; --i) {
        struct tray_pub_row tmp = items[0];
        items[0] = items[i - 1u];
        items[i - 1u] = tmp;
        tray_pub_row_sift(items, i - 1u, 0);
    }
}
static int publish_items(void)
{
    struct gb_module_mark mark = gb_module_mark();
    const struct gb_column_spec fields[] = {
        {GB_BYTES_LITERAL("service"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("path"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("owner"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("category"), {}, GB_VALUE_TEXT, true},
        {GB_BYTES_LITERAL("id"), {}, GB_VALUE_TEXT, true},
        {GB_BYTES_LITERAL("title"), {}, GB_VALUE_TEXT, true},
        {GB_BYTES_LITERAL("status"), {}, GB_VALUE_TEXT, true},
        {GB_BYTES_LITERAL("icon_theme_path"), {}, GB_VALUE_TEXT, true},
        {GB_BYTES_LITERAL("menu"), {}, GB_VALUE_TEXT, true},
        {GB_BYTES_LITERAL("icon_name"), {}, GB_VALUE_TEXT, true},
        {GB_BYTES_LITERAL("overlay_icon_name"), {}, GB_VALUE_TEXT, true},
        {GB_BYTES_LITERAL("attention_icon_name"), {}, GB_VALUE_TEXT, true},
        {GB_BYTES_LITERAL("attention_movie_name"), {}, GB_VALUE_TEXT, true},
        {GB_BYTES_LITERAL("tooltip_icon_name"), {}, GB_VALUE_TEXT, true},
        {GB_BYTES_LITERAL("tooltip_title"), {}, GB_VALUE_TEXT, true},
        {GB_BYTES_LITERAL("tooltip_description"), {}, GB_VALUE_TEXT, true},
        {GB_BYTES_LITERAL("category_id"), {}, GB_VALUE_U64, true},
        {GB_BYTES_LITERAL("status_id"), {}, GB_VALUE_U64, true},
        {GB_BYTES_LITERAL("item_is_menu"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("has_menu"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("primary_opens_menu"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("present"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("usable"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("invalidated"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("error"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("loading"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("registration"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("icon_pixmap"), {}, GB_VALUE_IMAGE, true},
        {GB_BYTES_LITERAL("overlay_pixmap"), {}, GB_VALUE_IMAGE, true},
        {GB_BYTES_LITERAL("attention_pixmap"), {}, GB_VALUE_IMAGE, true},
        {GB_BYTES_LITERAL("tooltip_pixmap"), {}, GB_VALUE_IMAGE, true},
        {GB_BYTES_LITERAL("image_error"), {}, GB_VALUE_U64, false}};
    enum { COLUMNS = sizeof(fields) / sizeof(*fields) };
    uint32_t total_rows = items_count();
    uint32_t rows = total_rows;
    client.item_output_bytes = 0;
    uint64_t text = items_text_bytes();
    struct tray_pub_row *custom_rows = nullptr;
    bool use_custom = !client.options.show_passive ||
                      client.options.sort != TRAY_SORT_REGISTRATION ||
                      client.options.pinned_count != 0;
    bool reordered_ids = false;
    if (!use_custom) {
        text += client.items.text_bytes;
    } else if (total_rows) {
        custom_rows = calloc(total_rows, sizeof(*custom_rows));
        if (!custom_rows)
            return -GB_ENOMEM;
        struct gb_tray_roster_cursor cscan = {};
        struct gb_tray_item_view iv;
        uint32_t kept = 0;
        text = 0;
        int sg = 0;
        while ((sg = items_next(&cscan, &iv)) == 1) {
            struct gb_tray_item *q = property_find(iv.id);
            struct gb_tray_saved_property sv;
            uint8_t status_num = 0, cat_num = 0;
            if (q && (q->state.usable & (1U << GB_TRAY_STATUS)) &&
                gb_tray_state_get(&q->state, GB_TRAY_STATUS, &sv) == 1)
                status_num = (uint8_t)sv.number;
            if (!client.options.show_passive && status_num == GB_TRAY_PASSIVE)
                continue;
            if (q && (q->state.usable & (1U << GB_TRAY_CATEGORY)) &&
                gb_tray_state_get(&q->state, GB_TRAY_CATEGORY, &sv) == 1)
                cat_num = (uint8_t)sv.number;
            struct gb_bytes item_id_str = {}, title_str = {};
            if (q && (q->state.usable & (1U << GB_TRAY_ID)) &&
                gb_tray_state_get(&q->state, GB_TRAY_ID, &sv) == 1)
                item_id_str = sv.text[0];
            if (q && (q->state.usable & (1U << GB_TRAY_TITLE)) &&
                gb_tray_state_get(&q->state, GB_TRAY_TITLE, &sv) == 1)
                title_str = sv.text[0];
            uint8_t pin = UINT8_MAX;
            for (uint8_t p = 0; p < client.options.pinned_count; ++p) {
                struct gb_bytes pat = {(const uint8_t *)client.options.pinned[p],
                                       client.options.pinned_len[p]};
                if (same(item_id_str, pat) || same(title_str, pat) || same(iv.service, pat)) {
                    pin = p;
                    break;
                }
            }
            /* NeedsAttention(3)->0, Active(2)->1, unset(0)->2, Passive(1)->3 */
            uint8_t srank = status_num == GB_TRAY_NEEDS_ATTENTION ? 0
                            : status_num == GB_TRAY_ACTIVE        ? 1
                            : status_num == 0                     ? 2
                                                                  : 3;
            uint8_t crank = cat_num ? (uint8_t)(cat_num - 1u) : 254u;
            custom_rows[kept] = (struct tray_pub_row){.item = iv,
                                                      .id_rank = kept,
                                                      .prop = q,
                                                      .key = item_id_str.length ? item_id_str
                                                             : title_str.length ? title_str
                                                                                : iv.service,
                                                      .pin_rank = pin,
                                                      .status_rank = srank,
                                                      .category_rank = crank};
            ++kept;
            text += iv.service.length + iv.path.length + iv.owner.length + tray_row_prop_text(q);
        }
        if (sg < 0) {
            free(custom_rows);
            return sg;
        }
        rows = kept;
        if (rows > 1 &&
            (client.options.sort != TRAY_SORT_REGISTRATION || client.options.pinned_count != 0)) {
            tray_pub_row_sort(custom_rows, rows);
            for (uint32_t i = 1; i < rows; ++i)
                if (custom_rows[i - 1].item.id >= custom_rows[i].item.id) {
                    reordered_ids = true;
                    break;
                }
        }
    } else {
        text = 0;
    }
    if (text > UINT32_MAX) {
        free(custom_rows);
        return -GB_EOVERFLOW;
    }
    uint32_t size;
    struct tray_icons *icons = &client.icons;
    const struct gb_model_image_group group = {icons->grant.capability, icons->handles,
                                               icons->count};
    uint32_t groups = icons->count != 0;
    int r = gb_model_size_images(fields, COLUMNS, rows, (uint32_t)text, &group, groups, &size);
    uint32_t prefix = r ? 0 : size;
    if (!r && reordered_ids)
        r = gb_model_indexed_size(prefix, rows, &size);
    client.item_output_bytes = r ? 0 : publication_bytes(size, GB_BYTES_LITERAL("tray_items"));
    if (!r)
        r = publication_space(client.item_output_bytes);
    if (r) {
        free(custom_rows);
        return r;
    }
    uint8_t *bytes;
    if (!r)
        r = gb_module_model(GB_BYTES_LITERAL("tray_items"), size, &bytes);
    struct gb_model_writer writer;
    struct gb_write_column columns[COLUMNS];
    if (!r)
        r = gb_model_write_begin_images(&writer, bytes, prefix, fields, columns, COLUMNS, rows,
                                        (uint32_t)text, &group, groups, gb_module_monotonic(),
                                        client.epoch);
    struct gb_tray_roster_cursor cursor = {};
    struct gb_tray_item_view item;
    uint32_t row = 0;
    int got = 0;
    uint8_t *rank = !r && reordered_ids ? gb_model_write_rank_plane(bytes, prefix) : nullptr;
    if (use_custom) {
        for (row = 0; !r && row < rows; ++row) {
            item = custom_rows[row].item;
            struct gb_tray_item *q = custom_rows[row].prop;
            if (rank)
                gb_put_u32(rank + (size_t)custom_rows[row].id_rank * 4, row);
            r = gb_model_write_id(&writer, row, item.id);
            if (!r)
                r = gb_model_write_text(&writer, row, 0, item.service);
            if (!r)
                r = gb_model_write_text(&writer, row, 1, item.path);
            if (!r)
                r = gb_model_write_text(&writer, row, 2, item.owner);
            if (!r)
                r = property_write(&writer, row, q);
            if (!r)
                r = gb_model_write_u64(&writer, row, COLUMNS - 6, item.id);
            for (unsigned k = 0; q && !r && k < GB_TRAY_ICON_FAMILIES; ++k) {
                struct tray_icon_task *t = q->icons[k];
                if (t && t->catalog != UINT32_MAX)
                    r = gb_model_write_image(&writer, row, COLUMNS - 5 + k, t->catalog);
            }
            if (!r && q && q->image_error)
                r = gb_model_write_u64(&writer, row, COLUMNS - 1,
                                       (uint64_t)-(int64_t)q->image_error);
        }
        free(custom_rows);
    } else {
        while (!r && (got = items_next(&cursor, &item)) == 1) {
            r = gb_model_write_id(&writer, row, item.id);
            if (!r)
                r = gb_model_write_text(&writer, row, 0, item.service);
            if (!r)
                r = gb_model_write_text(&writer, row, 1, item.path);
            if (!r)
                r = gb_model_write_text(&writer, row, 2, item.owner);
            if (!r) {
                struct gb_tray_item *q = property_find(item.id);
                r = property_write(&writer, row, q);
                if (!r)
                    r = gb_model_write_u64(&writer, row, COLUMNS - 6, item.id);
                for (unsigned k = 0; q && !r && k < GB_TRAY_ICON_FAMILIES; ++k) {
                    struct tray_icon_task *t = q->icons[k];
                    if (t && t->catalog != UINT32_MAX)
                        r = gb_model_write_image(&writer, row, COLUMNS - 5 + k, t->catalog);
                }
                if (!r && q && q->image_error)
                    r = gb_model_write_u64(&writer, row, COLUMNS - 1,
                                           (uint64_t)-(int64_t)q->image_error);
            }
            ++row;
        }
    }
    if (!r && (got || row != rows))
        r = -GB_EPROTO;
    if (!r) {
        client.service.changed = false;
        client.properties_changed = false;
    } else
        gb_module_rollback(mark);
    return r;
}
static int publish_pending(void)
{
    int result = 0;
    if (client.service.changed || client.properties_changed) {
        int r = publish_items();
        if (r == -GB_EMSGSIZE || r == -GB_EOVERFLOW) {
            client.publication_error = r;
            client.service.changed = client.properties_changed = false;
        } else if (r < 0)
            return r;
        else if (r)
            result = 1;
        else
            client.publication_error = 0;
        client.changed = true;
    }
    if (client.menu.changed) {
        int r = publish_menu();
        if (r == -GB_EMSGSIZE || r == -GB_EOVERFLOW) {
            client.menu.error = r;
            client.menu.changed = false;
        } else if (r < 0)
            return r;
        else if (r)
            result = 1;
    }
    if (client.changed) {
        int r = publish();
        if (r < 0)
            return r;
        if (r)
            result = 1;
    }
    client.publication_deferred = result != 0;
    return result;
}
static int init(const struct gb_module_call *call)
{
    struct gb_module_grant bus, timer;
    int r = gb_module_grant(call, GB_BYTES_LITERAL("bus"), GB_CAP_ENDPOINT, &bus);
    if (!r)
        r = gb_module_grant(call, GB_BYTES_LITERAL("schedule"), GB_CAP_TIMER, &timer);
    if (!r)
        r = gb_module_grant(call, GB_BYTES_LITERAL("pixels"), GB_CAP_IMAGE, &client.icons.grant);
    if (!r && (!client.icons.grant.source || !client.icons.grant.limit))
        r = -GB_EPROTO;
    if (!r)
        r = configure();
    const struct tray_options *c = &client.options;
    const struct gb_bus_options options = {c->bus_bytes,  c->message_bytes, c->outgoing_bytes,
                                           c->auth_bytes, c->timeout,       c->timeout,
                                           c->retry_min,  c->retry};
    if (!r)
        r = gb_bus_transport_init(&client.bus, bus, timer, &options);
    if (!r)
        r = gb_bus_calls_init(&client.calls, c->calls_bytes);
    if (!r)
        r = gb_bus_owners_init(&client.resolver, c->owner_bytes, owner_rpc_cancel, nullptr);
    if (!r)
        r = owner_clients_init(c->owner_meta_bytes);
    if (!r)
        r = gb_bus_outbox_init(&client.outbox, c->outbox_bytes, c->message_bytes);
    const struct gb_tray_service_options service_options = {
        c->registry_bytes, c->hosts_bytes, c->pending_bytes, c->snapshot_bytes, c->timeout};
    const struct gb_tray_service_hooks hooks = {owner_lookup, owner_cancel, owner_current};
    if (!r)
        r = gb_tray_service_init(&client.service, &client.outbox, &client.calls, &service_options,
                                 &hooks, nullptr);
    if (!r)
        r = gb_tray_host_init(&client.host, c->registry_bytes, host_retire, nullptr);
    if (!r)
        r = gb_tray_items_init(&client.items, c->items_bytes, c->item_bytes, property_rpc_cancel,
                               nullptr);
    if (r)
        return r;
    client.items.images = icon_changes;
    client.icons.limit = c->image_meta_bytes;
    client.icons.retry_at = UINT64_MAX;
    client.icons.first_turn = true;
    menu_init();
    gb_tray_watch_init(&client.watch);
    client.epoch = call->header.epoch;
    client.changed = true;
    client.owner_rpcs.limit = c->owner_rpc_bytes;
    client.owner_rpc_free = UINT32_MAX;
    client.write_deadline = UINT64_MAX;
    return gb_module_more();
}
static int events(const struct gb_module_call *call)
{
    uint64_t now = gb_module_monotonic();
    bool publication_first =
        client.publication_deferred && !client.actions.done_head && call->header.records == 1;
    if (publication_first) {
        int r = publish_pending();
        if (r < 0)
            return r;
    }
    for (uint32_t i = 1; i < call->header.records; ++i) {
        const struct gb_record_view *event = &call->records[i];
        int r;
        if (event->kind == GB_EVENT_ACTION)
            r = action_admit(event, now);
        else if (event->kind == GB_EVENT_IMAGE)
            r = icon_result(event, now);
        else
            r = gb_bus_transport_accept(&client.bus, event, now);
        if (r)
            return r;
    }
    if (client.actions.done_head) {
        int r = action_flush();
        if (r)
            return r;
        if (client.actions.done_head)
            return gb_module_continue(false);
    }
    (void)gb_bus_transport_take_wake(&client.bus);
    bool retry_work = icon_retries(now);
    bool image_first = client.icons.first_turn && (client.icons.first || client.icons.current);
    int image_work = 0;
    if (image_first) {
        uint64_t before = client.bus.operation;
        image_work = icon_drive(now, !publication_first);
        if (image_work < 0)
            return image_work;
        if (client.bus.operation != before)
            client.icons.first_turn = false;
    }
    uint64_t bus_before = client.bus.operation;
    if (gb_bus_transport_output_idle(&client.bus))
        client.write_deadline = UINT64_MAX;
    if (client.write_deadline != UINT64_MAX && now >= client.write_deadline)
        gb_bus_transport_disconnect(&client.bus, -GB_ETIMEDOUT, now);
    int expired = gb_tray_service_expire(&client.service, now);
    if (expired)
        return expired;
    int due = expire_calls(now);
    if (due == -GB_ETIMEDOUT)
        gb_bus_transport_disconnect(&client.bus, -GB_ETIMEDOUT, now);
    else if (due < 0)
        return due;
    bool more = due == 1 || retry_work, credit = false;
    for (unsigned work = 0; work < client.options.work; ++work) {
        struct gb_bus_packet p;
        int r = gb_bus_transport_next(&client.bus, &p, now, client.options.byte_work);
        if (r == -GB_EINPROGRESS) {
            more = true;
            break;
        }
        if (r < 0)
            return r;
        if (client.bus.phase == GB_BUS_READY && client.connection != client.bus.generation) {
            int cleared = clear_queries();
            if (cleared)
                return cleared;
            client.connection = client.bus.generation;
            int began = gb_bus_calls_begin(&client.calls, client.connection);
            if (began)
                return began;
            began = gb_bus_owners_begin(&client.resolver, client.connection);
            if (began)
                return began;
            began = sync_collections();
            if (began)
                return began;
        }
        if (!r)
            break;
        r = packet(&p);
        int consumed = gb_bus_transport_consume(&client.bus);
        if (consumed)
            return consumed;
        if (r) {
            if (r == -GB_EOVERFLOW)
                return r;
            gb_bus_transport_disconnect(&client.bus, r, now);
            break;
        }
        if (work + 1 == client.options.work)
            more = true;
    }
    if (client.bus.phase == GB_BUS_READY) {
        int r = owner_results(now, client.options.work);
        if (r < 0)
            return r;
        more |= r == 1;
        credit |= r == 2;
        r = reconcile(now);
        if (r < 0)
            return r;
        more |= r == 1;
        r = owner_dispatch(now, client.options.work);
        if (r < 0)
            return r;
        more |= r == 1;
        credit |= r == 2;
        struct gb_bus_call first;
        r = gb_bus_calls_front(&client.calls, &first);
        if (r < 0)
            return r;
        const struct gb_bus_outgoing *out = gb_bus_outbox_front(&client.outbox);
        if (out && (client.output_turn || !r)) {
            r = gb_bus_transport_offer(
                &client.bus, (struct gb_bytes){out->message.data, out->message.length}, 1);
            if (!r) {
                r = gb_bus_outbox_pop(&client.outbox);
                client.output_turn = false;
                client.write_deadline = tray_after(now, client.options.timeout);
            }
            if (r == -GB_EAGAIN)
                credit = true;
            else if (r)
                return r;
        } else if (r && (first.tag & ACTION_TAG)) {
            r = action_offer(&first);
            if (r == -GB_EAGAIN)
                credit = true;
            else if (r < 0)
                return r;
            else if (r == 1)
                more = true;
            else {
                client.output_turn = true;
                client.write_deadline = tray_after(now, client.options.timeout);
            }
        } else if (r && (first.tag & MENU_TAG)) {
            r = menu_offer(&first);
            if (r == -GB_EAGAIN)
                credit = true;
            else if (r < 0)
                return r;
            else if (r == 1)
                more = true;
            else {
                client.output_turn = true;
                client.write_deadline = tray_after(now, client.options.timeout);
            }
        } else if (r) {
            struct gb_bus_message *message;
            if (first.tag & PROPERTY_TAG)
                message = property_message(first.tag);
            else if (first.tag < GB_TRAY_CONTROL_COUNT)
                message = &client.queries[first.tag].message;
            else {
                uint64_t index = first.tag - GB_TRAY_CONTROL_COUNT;
                if (index >= client.owner_rpcs.length / sizeof(struct owner_rpc))
                    return -GB_EPROTO;
                struct owner_rpc *queries = (void *)client.owner_rpcs.data;
                message = &queries[index].message;
            }
            r = gb_bus_transport_offer(&client.bus,
                                       (struct gb_bytes){message->data, message->length}, 1);
            if (!r) {
                r = gb_bus_calls_offered(&client.calls, client.connection, first.serial);
                if (!r && !(first.tag & PROPERTY_TAG) && first.tag >= GB_TRAY_CONTROL_COUNT) {
                    struct owner_rpc *q =
                        &((struct owner_rpc *)(void *)
                              client.owner_rpcs.data)[first.tag - GB_TRAY_CONTROL_COUNT];
                    int marked = gb_bus_owners_offered(&client.resolver, q->query, q->serial);
                    if (marked != 1)
                        r = marked ? marked : -GB_EPROTO;
                }
                if ((first.tag & PROPERTY_TAG) && (first.tag & ~PROPERTY_TAG) >= 2)
                    gb_tray_items_sent(&client.items, (uint32_t)((first.tag & ~PROPERTY_TAG) - 2));
                else
                    gb_bus_message_release(message);
                client.output_turn = true;
                client.write_deadline = tray_after(now, client.options.timeout);
            }
            if (r == -GB_EAGAIN)
                credit = true;
            else if (r)
                return r;
        }
    } else if (client.watch.unique.length || client.calls.count) {
        int cleared = clear_queries();
        if (cleared)
            return cleared;
    }
    if (client.observed_phase != client.bus.phase || client.observed_error != client.bus.error) {
        client.observed_phase = client.bus.phase;
        client.observed_error = client.bus.error;
        client.changed = true;
    }
    int flushed = action_flush();
    if (flushed)
        return flushed;
    more |= client.actions.done_head != 0;
    if (!publication_first) {
        int r = publish_pending();
        if (r < 0)
            return r;
    }
    more |= client.publication_deferred ||
            (publication_first && (client.service.changed || client.properties_changed ||
                                   client.menu.changed || client.changed));
    uint64_t deadline = gb_bus_calls_deadline(&client.calls),
             service_deadline = gb_tray_service_deadline(&client.service);
    if (service_deadline < deadline)
        deadline = service_deadline;
    if (client.write_deadline < deadline)
        deadline = client.write_deadline;
    uint64_t property_deadline = property_retry();
    if (property_deadline < deadline)
        deadline = property_deadline;
    uint64_t host_deadline = host_retry_at();
    if (host_deadline < deadline)
        deadline = host_deadline;
    uint64_t owner_deadline = gb_bus_owners_deadline(&client.resolver);
    if (owner_deadline < deadline)
        deadline = owner_deadline;
    if (client.icons.retry_at < deadline)
        deadline = client.icons.retry_at;
    if (client.icons.drop_retry > now && client.icons.drop_retry < deadline)
        deadline = client.icons.drop_retry;
    int collected = gb_bus_owners_collect(&client.resolver, client.options.work);
    if (collected < 0)
        return collected;
    more |= collected == 1;
    gb_bus_transport_wake_at(&client.bus, deadline);
    int r = gb_bus_transport_drive(&client.bus, now, client.options.work);
    if (r < 0)
        return r;
    if (client.bus.operation != bus_before)
        client.icons.first_turn = true;
    if (!image_first) {
        uint64_t before = client.bus.operation;
        image_work = icon_drive(now, !publication_first);
        if (image_work < 0)
            return image_work;
        if (client.bus.operation != before)
            client.icons.first_turn = false;
    } else if (!image_work && !client.icons.pending && !client.icons.drop_retry &&
               client.icons.first)
        more = true;
    more |= image_work == 1;
    if (more)
        return gb_module_continue(false);
    if (r || image_work == 2 || (credit && gb_bus_transport_output_idle(&client.bus)))
        return gb_module_continue(true);
    return 0;
}
static constexpr uint32_t TRAY_STATE_MAGIC = 0x53595254u; /* "TRYS" */
static constexpr uint32_t TRAY_STATE_VERSION = 1u;
static constexpr uint32_t TRAY_STATE_BYTES = 40u;

static void tray_put_u32(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)v;
    dst[1] = (uint8_t)(v >> 8);
    dst[2] = (uint8_t)(v >> 16);
    dst[3] = (uint8_t)(v >> 24);
}
static uint32_t tray_get_u32(const uint8_t *src)
{
    return (uint32_t)src[0] | ((uint32_t)src[1] << 8) | ((uint32_t)src[2] << 16) |
           ((uint32_t)src[3] << 24);
}
static void tray_put_u64(uint8_t *dst, uint64_t v)
{
    tray_put_u32(dst, (uint32_t)v);
    tray_put_u32(dst + 4, (uint32_t)(v >> 32));
}
static uint64_t tray_get_u64(const uint8_t *src)
{
    return (uint64_t)tray_get_u32(src) | ((uint64_t)tray_get_u32(src + 4) << 32);
}

static int save(const struct gb_module_call *call)
{
    (void)call;
    uint8_t *dst = nullptr;
    int r = gb_module_record(GB_COMMAND_STATE, 0, TRAY_STATE_BYTES, &dst);
    if (r)
        return r;
    uint64_t max_id = client.service.items.next_id > client.host.next_id
                          ? client.service.items.next_id
                          : client.host.next_id;
    tray_put_u32(dst + 0, TRAY_STATE_MAGIC);
    tray_put_u32(dst + 4, TRAY_STATE_VERSION);
    tray_put_u64(dst + 8, client.markers);
    tray_put_u64(dst + 16, max_id);
    tray_put_u64(dst + 24, client.menu.next_session);
    tray_put_u64(dst + 32, client.reloads + 1u);
    return 0;
}

static int restore(const struct gb_module_call *call)
{
    if (call->header.records != 2 || call->records[1].kind != GB_COMMAND_STATE)
        return -GB_EPROTO;
    struct gb_bytes s = call->records[1].payload;
    if (s.length < 4)
        return -GB_EPROTO;
    if (tray_get_u32(s.data) != TRAY_STATE_MAGIC ||
        (s.length >= 8 && tray_get_u32(s.data + 4) != TRAY_STATE_VERSION))
        return -GB_ENOTSUP;
    if (s.length != TRAY_STATE_BYTES)
        return -GB_EPROTO;
    client.markers = tray_get_u64(s.data + 8);
    uint64_t last_id = tray_get_u64(s.data + 16);
    if (last_id) {
        gb_tray_roster_ids_after(&client.service.items, last_id);
        gb_tray_host_ids_after(&client.host, last_id);
    }
    client.menu.next_session = tray_get_u64(s.data + 24);
    client.reloads = tray_get_u64(s.data + 32);
    client.changed = true;
    return gb_module_more();
}

static int shutdown(const struct gb_module_call *call)
{
    (void)call;
    (void)clear_queries(); /* Final release below retires the exhausted instance. */
    menu_shutdown();
    free(client.actions.slots);
    gb_tray_service_release(&client.service);
    gb_tray_host_release(&client.host);
    gb_bus_outbox_release(&client.outbox);
    gb_bus_owners_release(&client.resolver);
    owner_clients_clear();
    gb_buffer_free(&client.owner_rpcs);
    gb_tray_items_release(&client.items);
    icon_shutdown();
    gb_bus_transport_release(&client.bus);
    gb_bus_calls_release(&client.calls);
    return 0;
}
const struct gb_module_hooks gb_module_hooks = {
    .init = init, .restore = restore, .events = events, .save = save, .shutdown = shutdown};
