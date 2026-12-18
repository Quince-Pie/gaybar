/* Consolidated zero-arg unit & whitebox suite for the Wasm D-Bus transport,
 * serial/call registry, transactional outbox, name-owner resolver, and
 * StatusNotifier/DBusMenu tray components (roster, grouped property state,
 * external-watcher host, item store, chunked icon uploader, action state
 * machine, configuration parser, owner-client table, watcher role controller,
 * watcher D-Bus service, XDG icon-theme pixel service, and DBusMenu model). */
#include "helpers/cover_png.h"
#include "image/protocol.h"
#include "image/service.h"
#include "model/model.h"
#include "module/bus_calls.h"
#include "module/bus_message.h"
#include "module/bus_outbox.h"
#include "module/bus_owners.h"
#include "module/bus_transport.h"
#include "module/model_writer.h"
#include "module/sdk.h"
#include "protocol/configuration.h"
#include "protocol/error.h"
#include "providers/tray_action_types.h"
#include "providers/tray_host.h"
#include "providers/tray_icon_types.h"
#include "providers/tray_items.h"
#include "providers/tray_menu_store.h"
#include "providers/tray_options.h"
#include "providers/tray_owner_types.h"
#include "providers/tray_roster.h"
#include "providers/tray_service.h"
#include "providers/tray_state.h"
#include "providers/tray_watch.h"
#include "reactor/dispatch.h"
#include "support.h"
#include "worker/wire.h"
#include <dirent.h>
#include <fcntl.h>
#include <stdckdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define XXH_INLINE_ALL
#include <xxhash/xxhash.h>

/* ========================================================================== *
 * Wrapped allocator fault injection (-Wl,--wrap={malloc,calloc,realloc,free})
 * ========================================================================== */

extern void *__real_malloc(size_t);
extern void *__real_calloc(size_t, size_t);
extern void *__real_realloc(void *, size_t);
extern void __real_free(void *);

void *__wrap_malloc(size_t);
void *__wrap_calloc(size_t, size_t);
void *__wrap_realloc(void *, size_t);
void __wrap_free(void *);

static volatile unsigned alloc_fault;
static volatile unsigned alloc_calls;
static volatile bool alloc_deny;

void *__wrap_malloc(size_t n)
{
    ++alloc_calls;
    if (alloc_deny || (alloc_fault && !--alloc_fault))
        return nullptr;
    return __real_malloc(n);
}

void *__wrap_calloc(size_t c, size_t n)
{
    ++alloc_calls;
    if (alloc_deny || (alloc_fault && !--alloc_fault))
        return nullptr;
    return __real_calloc(c, n);
}

void *__wrap_realloc(void *p, size_t n)
{
    ++alloc_calls;
    if (alloc_deny || (alloc_fault && !--alloc_fault))
        return nullptr;
    return __real_realloc(p, n);
}

void __wrap_free(void *p)
{
    __real_free(p);
}

static void reset_alloc_faults(void)
{
    alloc_fault = 0;
    alloc_calls = 0;
    alloc_deny = false;
}

/* ========================================================================== *
 * Shared byte helpers, SDK mocks, and mode-switched bus_codec doubles        *
 * ========================================================================== */

static bool same(struct gb_bytes a, struct gb_bytes b)
{
    return a.length == b.length && (!a.length || !memcmp(a.data, b.data, a.length));
}

static bool equal(struct gb_bytes a, const char *b)
{
    return same(a, (struct gb_bytes){(const uint8_t *)b, (uint32_t)strlen(b)});
}

static struct gb_bytes literal(const char *s)
{
    return (struct gb_bytes){(const uint8_t *)s, (uint32_t)strlen(s)};
}

static struct gb_bytes span(const struct gb_bus_packet *p, struct gb_bus_span s)
{
    return (struct gb_bytes){p->bytes.data + s.offset, s.length};
}

static uint32_t tray_key_hash(struct gb_bytes k)
{
    uint64_t h = k.length <= 240 ? XXH3_64bits(k.data, k.length) : XXH64(k.data, k.length, 0);
    return (uint32_t)(h ^ (h >> 32));
}

enum sdk_clock_mode {
    SDK_CLOCK_FIXED,
    SDK_CLOCK_INCREMENT,
};

static enum sdk_clock_mode sdk_clock_mode = SDK_CLOCK_FIXED;
static uint64_t mock_monotonic_value = 10;
static uint32_t mock_credits = 1;
static uint32_t mock_available = 4096;
static int bt_emission_fault;
static const struct gb_config *mock_config;

static struct {
    enum gb_record_kind kind;
    uint64_t capability, operation, argument;
    uint8_t bytes[4096];
    uint32_t length;
} bt_sent;

static struct gb_module_image_result ic_ack;
static uint32_t ic_begun, ic_dropped, ic_length;
static uint64_t ic_resource = 100, ic_total;
static uint8_t ic_wire[256];

static struct gb_action_result act_results[64];

uint32_t gb_module_request_credits(void)
{
    return mock_credits;
}

uint32_t gb_module_output_available(void)
{
    return mock_available;
}

uint64_t gb_module_monotonic(void)
{
    if (sdk_clock_mode == SDK_CLOCK_INCREMENT)
        return ++mock_monotonic_value;
    return mock_monotonic_value;
}

const struct gb_config *gb_module_configuration(void)
{
    return mock_config;
}

static int bt_emit(enum gb_record_kind kind, uint64_t cap, uint64_t op, uint64_t arg,
                   struct gb_bytes data)
{
    if (bt_emission_fault)
        return bt_emission_fault;
    uint32_t bytes =
        GB_RECORD_HEADER +
        (kind == GB_COMMAND_STREAM_OPEN || kind == GB_COMMAND_TIMER || kind == GB_COMMAND_CANCEL
             ? 16U
             : 8U) +
        data.length;
    CHECK(mock_credits && mock_available >= bytes && !bt_sent.kind &&
          data.length <= sizeof(bt_sent.bytes));
    --mock_credits;
    mock_available -= bytes;
    bt_sent.kind = kind;
    bt_sent.capability = cap;
    bt_sent.operation = op;
    bt_sent.argument = arg;
    bt_sent.length = data.length;
    if (data.length)
        memcpy(bt_sent.bytes, data.data, data.length);
    return 0;
}

int gb_module_stream_open(uint64_t cap, uint64_t op)
{
    return bt_emit(GB_COMMAND_STREAM_OPEN, cap, op, 0, (struct gb_bytes){});
}
int gb_module_stream_read(uint64_t cap, uint64_t op)
{
    return bt_emit(GB_COMMAND_STREAM_READ, cap, op, 0, (struct gb_bytes){});
}
int gb_module_stream_write(uint64_t cap, uint64_t op, struct gb_bytes data)
{
    return bt_emit(GB_COMMAND_STREAM_WRITE, cap, op, 0, data);
}
int gb_module_stream_close(uint64_t cap, uint64_t op)
{
    return bt_emit(GB_COMMAND_STREAM_CLOSE, cap, op, 0, (struct gb_bytes){});
}
int gb_module_timer(uint64_t cap, uint64_t op, uint64_t at)
{
    return bt_emit(GB_COMMAND_TIMER, cap, op, at, (struct gb_bytes){});
}
int gb_module_cancel(uint64_t cap, uint64_t op, uint64_t target)
{
    return bt_emit(GB_COMMAND_CANCEL, cap, op, target, (struct gb_bytes){});
}
int gb_module_stream_event(const struct gb_record_view *record, struct gb_module_stream_result *out)
{
    CHECK(record->payload.length == sizeof(*out));
    memcpy(out, record->payload.data, sizeof(*out));
    return 0;
}
int gb_module_cancel_event(const struct gb_record_view *record, struct gb_module_cancel_result *out)
{
    CHECK(record->payload.length == sizeof(*out));
    memcpy(out, record->payload.data, sizeof(*out));
    return 0;
}

int gb_module_image(uint64_t operation, const struct gb_image_request *r)
{
    CHECK(!ic_ack.operation && r->capability == 17 && r->source == 19);
    ic_ack =
        (struct gb_module_image_result){.capability = 17,
                                        .source = 19,
                                        .operation = operation,
                                        .image = {.command = r->command, .resource = r->resource}};
    if (r->command == GB_IMAGE_BEGIN || r->command == GB_IMAGE_BEGIN_ENCODED) {
        CHECK(!r->resource && r->argument <= sizeof(ic_wire));
        ++ic_begun;
        ic_total = r->argument;
        ic_length = 0;
        ic_ack.image.resource = ++ic_resource;
    } else if (r->command == GB_IMAGE_APPEND) {
        CHECK(r->bytes.length && ic_length + r->bytes.length <= ic_total);
        memcpy(ic_wire + ic_length, r->bytes.data, r->bytes.length);
        ic_length += r->bytes.length;
    } else if (r->command == GB_IMAGE_FINISH) {
        CHECK(ic_length == ic_total);
    } else {
        CHECK(r->command == GB_IMAGE_DROP);
        ++ic_dropped;
    }
    return 0;
}

int gb_module_image_event(const struct gb_record_view *record, struct gb_module_image_result *out)
{
    (void)record;
    *out = ic_ack;
    return 0;
}

int gb_module_action_event(const struct gb_record_view *event, struct gb_action *out)
{
    return gb_action_open(out, event->payload);
}

int gb_module_action_result(uint64_t operation, const struct gb_action_result *result)
{
    CHECK(operation < 64 && !act_results[operation].outcome && gb_action_result_valid(result));
    CHECK(mock_available >= GB_RECORD_HEADER + GB_ACTION_RESULT_BYTES);
    mock_available -= GB_RECORD_HEADER + GB_ACTION_RESULT_BYTES;
    act_results[operation] = *result;
    return 0;
}

/* Mode-switched bus_codec native doubles */
enum codec_mode {
    CODEC_DEFAULT,
    CODEC_OUTBOX,
    CODEC_SERVICE,
    CODEC_ACTIONS,
};

static enum codec_mode codec_mode = CODEC_DEFAULT;

static size_t ob_messages;
static bool ob_fail_encode;

struct svc_input {
    uint8_t bytes[8192];
    uint32_t used;
    struct gb_bus_packet packet;
    struct gb_bus_header header;
    struct gb_bus_body_view args;
    enum gb_bus_body_kind shape;
};
static struct svc_input svc_input;

struct svc_notice {
    uint32_t kind, shape, serial, reply, number, count;
    char destination[256], member[128], interface[128], error[128], text[4096], keys[16][256];
};
static unsigned svc_encoding_failure, svc_live_messages;

static struct gb_tray_item_view act_registered;
static uint32_t act_encodes, act_offers, act_prefix_serial, act_effect_serial, act_pairs;
static bool act_paused, act_split_pair, act_menu, act_refuse_effect;

static void svc_copy_text(char *out, size_t capacity, struct gb_bytes value)
{
    CHECK(value.length < capacity);
    if (value.length)
        memcpy(out, value.data, value.length);
    out[value.length] = 0;
}

int gb_bus_message_encode(const struct gb_bus_message_spec *s, const struct gb_bus_body *b,
                          uint32_t maximum, struct gb_bus_message *out)
{
    if (codec_mode == CODEC_OUTBOX) {
        CHECK(maximum >= 32 && !out->data && s->serial);
        if (ob_fail_encode)
            return -GB_ENOMEM;
        out->data = __real_calloc(1, 32);
        CHECK(out->data);
        out->length = out->capacity = 32;
        gb_put_u32(out->data, s->serial);
        gb_put_u32(out->data + 4, b->value.number);
        ++ob_messages;
        return 0;
    }
    if (codec_mode == CODEC_SERVICE) {
        if (svc_encoding_failure && !--svc_encoding_failure)
            return -GB_ENOMEM;
        CHECK(maximum >= sizeof(struct svc_notice) && !out->data && s->serial);
        struct svc_notice *n = __real_calloc(1, sizeof(*n));
        CHECK(n);
        n->kind = s->kind;
        n->shape = b->kind;
        n->serial = s->serial;
        n->reply = s->reply;
        svc_copy_text(n->destination, sizeof(n->destination), s->destination);
        svc_copy_text(n->member, sizeof(n->member), s->member);
        svc_copy_text(n->interface, sizeof(n->interface), s->interface);
        svc_copy_text(n->error, sizeof(n->error), s->error);
        if (b->kind == GB_BUS_BODY_STRING)
            svc_copy_text(n->text, sizeof(n->text), b->value.texts[0]);
        if (b->kind == GB_BUS_BODY_V_BOOL || b->kind == GB_BUS_BODY_V_I32 ||
            b->kind == GB_BUS_BODY_HOST_CHANGED)
            n->number = b->value.number;
        if (b->kind == GB_BUS_BODY_WATCHER || b->kind == GB_BUS_BODY_V_STRINGS) {
            CHECK(b->value.strings.count <= 16);
            n->count = b->value.strings.count;
            n->number = b->value.strings.host;
            for (uint32_t i = 0; i < n->count; ++i)
                svc_copy_text(n->keys[i], sizeof(n->keys[i]), b->value.strings.data[i]);
        }
        *out = (struct gb_bus_message){(uint8_t *)n, sizeof(*n), sizeof(*n)};
        ++svc_live_messages;
        return 0;
    }
    CHECK(codec_mode == CODEC_ACTIONS);
    CHECK(!out->data && maximum >= 4 && s->kind == 1 && s->serial &&
          same(s->path, act_registered.path) && same(s->destination, act_registered.owner) &&
          equal(s->interface, "org.kde.StatusNotifierItem"));
    if (b->kind == GB_BUS_BODY_STRING) {
        CHECK(s->flags == 3 && equal(s->member, "ProvideXdgActivationToken") &&
              equal(b->value.texts[0], "test click"));
        act_prefix_serial = s->serial;
    } else if (b->kind == GB_BUS_BODY_II) {
        if (act_refuse_effect) {
            act_refuse_effect = false;
            return -GB_ENOMEM;
        }
        CHECK(s->flags == 2 && equal(s->member, act_menu ? "ContextMenu" : "Activate") &&
              b->value.numbers[0] == INT32_MIN && b->value.numbers[1] == INT32_MAX);
        act_effect_serial = s->serial;
    } else {
        CHECK(s->flags == 2 && equal(s->member, "Scroll") && b->kind == GB_BUS_BODY_IS &&
              (equal(b->value.is.text, "horizontal") || equal(b->value.is.text, "vertical")));
    }
    out->data = __real_malloc(4);
    CHECK(out->data);
    out->length = out->capacity = 4;
    gb_put_u32(out->data, s->serial);
    ++act_encodes;
    return 0;
}

void gb_bus_message_release(struct gb_bus_message *m)
{
    if (m->data) {
        if (codec_mode == CODEC_OUTBOX) {
            CHECK(ob_messages);
            --ob_messages;
        } else if (codec_mode == CODEC_SERVICE) {
            CHECK(svc_live_messages);
            --svc_live_messages;
        }
        __real_free(m->data);
    }
    *m = (struct gb_bus_message){};
}

int gb_bus_body_read(const struct gb_bus_packet *p, const struct gb_bus_header *h,
                     enum gb_bus_body_kind kind, uint32_t allocation, struct gb_bus_body_view *out)
{
    if (codec_mode == CODEC_SERVICE) {
        (void)h;
        (void)allocation;
        CHECK(p == &svc_input.packet);
        if (kind != svc_input.shape)
            return -GB_EPROTO;
        *out = svc_input.args;
        return 0;
    }
    CHECK(codec_mode == CODEC_ACTIONS && p->kind == 2 && h && kind == GB_BUS_BODY_EMPTY &&
          !allocation && !out->array);
    return 0;
}

void gb_bus_body_release(struct gb_bus_body_view *v)
{
    *v = (struct gb_bus_body_view){};
}

int gb_bus_name_validate(const struct gb_bytes *v, enum gb_bus_name_kind kind)
{
    if (codec_mode == CODEC_SERVICE) {
        if (!v->length || !v->data || memchr(v->data, ' ', v->length))
            return -GB_EPROTO;
        if (kind == GB_BUS_NAME_PATH)
            return v->data[0] == '/' ? 0 : -GB_EPROTO;
        if (v->length > 255 || v->data[0] == '/' || !memchr(v->data, '.', v->length))
            return -GB_EPROTO;
        return kind == GB_BUS_NAME_UNIQUE && v->data[0] != ':' ? -GB_EPROTO : 0;
    }
    if (!v || !v->data || !v->length)
        return -GB_EINVAL;
    if (kind == GB_BUS_NAME_PATH) {
        if (v->data[0] != '/')
            return -GB_EINVAL;
        if (v->length == 1)
            return 0;
        bool component = false;
        for (uint32_t i = 1; i < v->length; ++i) {
            unsigned c = v->data[i];
            if (c == '/') {
                if (!component)
                    return -GB_EINVAL;
                component = false;
            } else if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                       c == '_')
                component = true;
            else
                return -GB_EINVAL;
        }
        return component ? 0 : -GB_EINVAL;
    }
    bool unique = v->data[0] == ':';
    if (v->length > 255 || (kind == GB_BUS_NAME_UNIQUE && !unique))
        return -GB_EINVAL;
    bool component = false, dot = false;
    for (uint32_t i = unique ? 1 : 0; i < v->length; ++i) {
        unsigned c = v->data[i];
        if (c == '.') {
            if (!component)
                return -GB_EINVAL;
            component = false;
            dot = true;
        } else if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '-' ||
                   ((unique || component) && c >= '0' && c <= '9'))
            component = true;
        else
            return -GB_EINVAL;
    }
    return component && dot ? 0 : -GB_EINVAL;
}

/* ========================================================================== *
 * Shared client context for header-only tray modules                         *
 * ========================================================================== */

static struct {
    struct gb_bus_transport bus;
    struct gb_bus_calls calls;
    struct gb_tray_watch watch;
    struct gb_tray_service service;
    struct gb_tray_host host;
    struct gb_tray_items items;
    struct tray_icons icons;
    struct owner_clients owners;
    struct tray_options options;
    struct tray_actions actions;
    uint64_t connection;
    bool properties_changed;
} client;

static uint64_t tray_after(uint64_t now, uint64_t delay)
{
    return delay >= UINT64_MAX - now ? UINT64_MAX - 1 : now + delay;
}

static struct gb_bytes unique(void)
{
    return GB_BYTES_LITERAL(":1.2");
}

static bool action_prefers_menu(uint64_t registration)
{
    CHECK(registration == act_registered.id);
    return act_menu;
}

static int act_mock_roster_id(const struct gb_tray_roster *r, uint64_t id,
                              struct gb_tray_item_view *out)
{
    CHECK(r == &client.service.items);
    if (!act_registered.id || act_registered.id != id)
        return 0;
    *out = act_registered;
    return 1;
}

static int act_mock_host_action_id(const struct gb_tray_host *h, uint64_t id,
                                   struct gb_tray_item_view *out)
{
    CHECK(h == &client.host);
    return act_mock_roster_id(&client.service.items, id, out);
}

static int act_mock_transport_offer(struct gb_bus_transport *b, struct gb_bytes bytes,
                                    uint32_t minimum)
{
    CHECK(b == &client.bus && bytes.length == 4 && minimum == 1);
    if (act_paused)
        return -GB_EAGAIN;
    ++act_offers;
    return 0;
}

static uint32_t act_mock_transport_offer_space(const struct gb_bus_transport *b)
{
    CHECK(b == &client.bus);
    return act_paused ? 0 : 1024;
}

static int act_mock_transport_offer_pair(struct gb_bus_transport *b, struct gb_bytes prefix,
                                         struct gb_bytes method)
{
    CHECK(b == &client.bus && prefix.length == 4 && method.length == 4 &&
          gb_get_u32(prefix.data) == act_prefix_serial &&
          gb_get_u32(method.data) == act_prefix_serial + 1);
    if (act_split_pair)
        return 1;
    ++act_offers;
    ++act_pairs;
    return 0;
}

#include "providers/tray_config.h"
#include "providers/tray_icons.h"
#include "providers/tray_owner_clients.h"

#define gb_tray_roster_id act_mock_roster_id
#define gb_tray_host_action_id act_mock_host_action_id
#define gb_bus_transport_offer act_mock_transport_offer
#define gb_bus_transport_offer_space act_mock_transport_offer_space
#define gb_bus_transport_offer_pair act_mock_transport_offer_pair
#include "providers/tray_actions.h"
#undef gb_tray_roster_id
#undef gb_tray_host_action_id
#undef gb_bus_transport_offer
#undef gb_bus_transport_offer_space
#undef gb_bus_transport_offer_pair

/* ========================================================================== *
 * 1. bus_transport suite                                                     *
 * ========================================================================== */

static const struct gb_bus_options bt_options = {65536, 4096, 4096, 128, 1000, 100, 10, 80};
static const struct gb_module_grant bt_endpoint = {
    .capability = 10, .limit = 1, .kind = GB_CAP_ENDPOINT};
static const struct gb_module_grant bt_timer = {.capability = 20, .kind = GB_CAP_TIMER};
static uint64_t bt_clock_now = 1;

static void bt_initialize(struct gb_bus_transport *b)
{
    CHECK(!gb_bus_transport_init(b, bt_endpoint, bt_timer, &bt_options));
}

static void bt_stream_result(struct gb_bus_transport *b, struct gb_module_stream_result result)
{
    struct gb_record_view event = {.kind = result.kind,
                                   .operation = result.operation,
                                   .payload = {(const uint8_t *)&result, sizeof(result)}};
    CHECK(!gb_bus_transport_accept(b, &event, bt_clock_now));
}

static void bt_timer_result(struct gb_bus_transport *b, uint64_t id, int status)
{
    uint8_t bytes[20];
    gb_put_u64(bytes, bt_timer.capability);
    gb_put_u64(bytes + 8, bt_clock_now);
    gb_put_u32(bytes + 16, (uint32_t)status);
    struct gb_record_view event = {
        .kind = GB_EVENT_TIMER, .operation = id, .payload = {bytes, sizeof(bytes)}};
    CHECK(!gb_bus_transport_accept(b, &event, bt_clock_now));
}

static void bt_cancel_result(struct gb_bus_transport *b, uint64_t cap, uint64_t id, uint64_t target)
{
    struct gb_module_cancel_result value = {cap, id, target, 0};
    struct gb_record_view event = {.kind = GB_EVENT_CANCEL,
                                   .operation = id,
                                   .payload = {(const uint8_t *)&value, sizeof(value)}};
    CHECK(!gb_bus_transport_accept(b, &event, bt_clock_now));
}

static enum gb_record_kind bt_drive(struct gb_bus_transport *b)
{
    bt_sent = (typeof(bt_sent)){};
    mock_credits = 1;
    mock_available = 4096;
    CHECK(gb_bus_transport_drive(b, bt_clock_now, 1) >= 0);
    return bt_sent.kind;
}

static void bt_complete_timer_control(struct gb_bus_transport *b, bool control_first)
{
    uint64_t id = b->timer_cancel, target = b->timer_cancel_target;
    CHECK(id && target);
    if (control_first)
        bt_cancel_result(b, bt_timer.capability, id, target);
    if (b->timer_id)
        bt_timer_result(b, target, -GB_ECANCELED);
    if (!control_first)
        bt_cancel_result(b, bt_timer.capability, id, target);
}

static void bt_complete_write(struct gb_bus_transport *b, uint32_t bytes)
{
    CHECK(b->sending && bytes <= b->writing);
    bt_stream_result(b, (struct gb_module_stream_result){.kind = GB_EVENT_STREAM_WRITE,
                                                         .capability = b->connection.write,
                                                         .operation = b->sending,
                                                         .transferred = bytes});
}

static void bt_open_connection(struct gb_bus_transport *b, uint32_t receive, uint32_t send)
{
    CHECK(bt_drive(b) == GB_COMMAND_STREAM_OPEN);
    bt_stream_result(
        b, (struct gb_module_stream_result){.kind = GB_EVENT_STREAM_OPEN,
                                            .capability = bt_endpoint.capability,
                                            .operation = b->opening,
                                            .connection = {101, 102, 103, receive, send}});
    CHECK(b->phase == GB_BUS_AUTH && b->generation);
}

static void bt_get_read(struct gb_bus_transport *b)
{
    for (unsigned i = 0; !b->reading; ++i) {
        CHECK(i < 30);
        enum gb_record_kind kind = bt_drive(b);
        if (kind == GB_COMMAND_CANCEL)
            bt_complete_timer_control(b, (i & 1) != 0);
        else if (kind == GB_COMMAND_STREAM_WRITE)
            bt_complete_write(b, b->writing);
        else
            CHECK(kind == GB_COMMAND_TIMER || kind == GB_COMMAND_STREAM_READ);
    }
}

static void bt_receive(struct gb_bus_transport *b, const void *bytes, uint32_t count)
{
    bt_get_read(b);
    CHECK(count <= b->connection.receive_bytes);
    bt_stream_result(b, (struct gb_module_stream_result){.kind = GB_EVENT_STREAM_READ,
                                                         .capability = b->connection.read,
                                                         .operation = b->reading,
                                                         .observed_ns = bt_clock_now,
                                                         .bytes = {bytes, count}});
}

static int bt_next(struct gb_bus_transport *b, struct gb_bus_packet *packet)
{
    int r;
    unsigned turns = 0;
    do {
        CHECK(++turns < 1000);
        r = gb_bus_transport_next(b, packet, bt_clock_now, 1);
    } while (r == -GB_EINPROGRESS);
    return r;
}

static void bt_authenticate(struct gb_bus_transport *b)
{
    struct gb_bus_packet packet;
    const char reply[] = "DATA\r\nOK 0123456789abcdef0123456789ABCDEF\r\n";
    for (uint32_t i = 0; i < sizeof(reply) - 1; ++i) {
        bt_receive(b, reply + i, 1);
        CHECK(!bt_next(b, &packet));
    }
    CHECK(b->phase == GB_BUS_READY && b->guid[0] == 1 && b->guid[15] == 239);
    for (unsigned i = 0; b->output_count || b->sending || b->timer_id || b->timer_cancel; ++i) {
        CHECK(i < 50);
        enum gb_record_kind kind = bt_drive(b);
        if (kind == GB_COMMAND_CANCEL)
            bt_complete_timer_control(b, (i & 1) != 0);
        else if (kind == GB_COMMAND_STREAM_WRITE)
            bt_complete_write(b, b->writing);
        else
            CHECK(kind == GB_COMMAND_STREAM_READ || !kind);
    }
}

static void bt_close_connection(struct gb_bus_transport *b, bool close_first)
{
    gb_bus_transport_stop(b, bt_clock_now);
    uint64_t closing = b->closing;
    for (unsigned i = 0; b->phase != GB_BUS_STOPPED; ++i) {
        CHECK(i < 100);
        enum gb_record_kind kind = bt_drive(b);
        if (kind == GB_COMMAND_CANCEL)
            bt_complete_timer_control(b, (i & 1) != 0);
        else if (kind == GB_COMMAND_STREAM_CLOSE)
            closing = bt_sent.operation;
        else
            CHECK(!kind);
        if (closing && (close_first || (!b->reading && !b->sending))) {
            bt_stream_result(b,
                             (struct gb_module_stream_result){.kind = GB_EVENT_STREAM_CLOSE,
                                                              .capability = b->connection.control,
                                                              .operation = closing});
            closing = 0;
        }
        if (b->reading)
            bt_stream_result(b, (struct gb_module_stream_result){.kind = GB_EVENT_STREAM_READ,
                                                                 .capability = b->connection.read,
                                                                 .operation = b->reading,
                                                                 .status = -GB_ECANCELED});
        if (b->sending)
            bt_stream_result(b, (struct gb_module_stream_result){.kind = GB_EVENT_STREAM_WRITE,
                                                                 .capability = b->connection.write,
                                                                 .operation = b->sending,
                                                                 .status = -GB_ECANCELED});
    }
    CHECK(!b->reading && !b->sending && !b->closing && !b->opening && !b->open_cancel &&
          !b->timer_id && !b->timer_cancel);
    gb_bus_transport_release(b);
}

static bool bt_has_local_work(struct gb_bus_transport *b)
{
    bt_get_read(b);
    bt_sent = (typeof(bt_sent)){};
    mock_credits = 1;
    mock_available = 4096;
    int r = gb_bus_transport_drive(b, bt_clock_now, 1);
    CHECK(r >= 0 && !bt_sent.kind);
    return r != 0;
}

static void bt_framing(void)
{
    struct gb_bus_transport b;
    bt_initialize(&b);
    bt_open_connection(&b, 64, 64);
    bt_authenticate(&b);
    uint8_t packets[1024] = {};
    uint32_t size = 0;
    for (uint32_t i = 1; i <= 17; ++i) {
        uint32_t body = i % 13, fields = i % 5;
        uint32_t start = (16 + fields + 7) & ~UINT32_C(7);
        uint8_t *p = packets + size;
        p[0] = i & 1 ? 'B' : 'l';
        p[1] = 200;
        p[2] = (uint8_t)i;
        p[3] = 1;
        const uint32_t values[] = {body, i, fields};
        for (uint32_t k = 0; k < 3; ++k) {
            if (!(i & 1))
                gb_put_u32(p + 4 + k * 4, values[k]);
            else
                for (uint32_t j = 0; j < 4; ++j)
                    p[4 + k * 4 + j] = (uint8_t)(values[k] >> (24 - j * 8));
        }
        for (uint32_t j = 0; j < fields; ++j)
            p[16 + j] = (uint8_t)(j + 33);
        for (uint32_t j = 0; j < body; ++j)
            p[start + j] = (uint8_t)(i + j);
        size += start + body;
    }
    uint32_t consumed = 0, expect = 1, at = 0;
    while (at < size || consumed < size) {
        struct gb_bus_packet packet;
        int r = bt_next(&b, &packet);
        CHECK(r >= 0);
        if (r) {
            CHECK(packet.generation == 1 && packet.serial == expect && packet.kind == 200 &&
                  packet.fields_end == 16 + expect % 5 &&
                  packet.body_offset == ((16 + expect % 5 + 7) & ~UINT32_C(7)) &&
                  packet.big_endian == ((expect & 1) != 0) &&
                  packet.bytes.length == packet.body_offset + expect % 13 &&
                  !memcmp(packet.bytes.data, packets + consumed, packet.bytes.length));
            consumed += packet.bytes.length;
            ++expect;
            CHECK(gb_bus_transport_next(&b, &packet, bt_clock_now, 1) == -GB_EBUSY);
            CHECK(!gb_bus_transport_consume(&b));
        } else {
            CHECK(at < size);
            uint32_t n = at % 61 + 1;
            if (n > size - at)
                n = size - at;
            bt_receive(&b, packets + at, n);
            at += n;
        }
    }
    CHECK(expect == 18 && !b.output_count && !bt_has_local_work(&b));
    bt_close_connection(&b, true);
}

static void bt_output_ring(void)
{
    struct gb_bus_transport b;
    bt_initialize(&b);
    bt_open_connection(&b, 64, 37);
    bt_authenticate(&b);
    uint8_t expected[8192], actual[8192];
    uint32_t produced = 0, consumed = 0;
    for (unsigned turn = 0; consumed < sizeof(expected); ++turn) {
        CHECK(turn < 10000);
        if (produced < sizeof(expected)) {
            uint32_t n = turn % 73 + 1;
            if (n > sizeof(expected) - produced)
                n = (uint32_t)sizeof(expected) - produced;
            for (uint32_t j = 0; j < n; ++j)
                expected[produced + j] = (uint8_t)((produced + j) * 71);
            int r = gb_bus_transport_send(&b, (struct gb_bytes){expected + produced, n});
            CHECK(!r || r == -GB_EAGAIN);
            if (!r)
                produced += n;
        }
        enum gb_record_kind kind = bt_drive(&b);
        if (kind == GB_COMMAND_STREAM_WRITE) {
            uint32_t n = 1 + turn % bt_sent.length;
            memcpy(actual + consumed, bt_sent.bytes, n);
            consumed += n;
            bt_complete_write(&b, n);
        } else
            CHECK(kind == GB_COMMAND_STREAM_READ || !kind);
    }
    CHECK(produced == consumed && !memcmp(expected, actual, sizeof(expected)) && !b.output_count);
    bt_close_connection(&b, false);
}

static void bt_cancellation(void)
{
    for (unsigned order = 0; order < 2; ++order) {
        struct gb_bus_transport b;
        bt_initialize(&b);
        CHECK(bt_drive(&b) == GB_COMMAND_STREAM_OPEN);
        uint64_t opening = b.opening;
        gb_bus_transport_stop(&b, bt_clock_now);
        CHECK(bt_drive(&b) == GB_COMMAND_CANCEL);
        uint64_t control = b.open_cancel;
        if (order)
            bt_cancel_result(&b, bt_endpoint.capability, control, opening);
        bt_stream_result(&b,
                         (struct gb_module_stream_result){.kind = GB_EVENT_STREAM_OPEN,
                                                          .capability = bt_endpoint.capability,
                                                          .operation = opening,
                                                          .connection = {101, 102, 103, 64, 64}});
        CHECK(b.phase == GB_BUS_DRAINING);
        if (!order)
            bt_cancel_result(&b, bt_endpoint.capability, control, opening);
        bt_close_connection(&b, order != 0);
        bt_initialize(&b);
        bt_open_connection(&b, 64, 64);
        CHECK(bt_drive(&b) == GB_COMMAND_TIMER);
        bt_get_read(&b);
        bt_close_connection(&b, order != 0);
    }
}

static void bt_deadlines(void)
{
    struct gb_bus_transport b;
    bt_initialize(&b);
    bt_open_connection(&b, 64, 64);
    bt_authenticate(&b);
    gb_bus_transport_wake_at(&b, bt_clock_now + 10);
    CHECK(bt_drive(&b) == GB_COMMAND_TIMER);
    uint64_t old = b.timer_id;
    gb_bus_transport_wake_at(&b, bt_clock_now + 50);
    CHECK(bt_drive(&b) == GB_COMMAND_CANCEL);
    bt_clock_now += 10;
    bt_timer_result(&b, old, 0);
    bt_cancel_result(&b, bt_timer.capability, b.timer_cancel, old);
    (void)bt_drive(&b);
    CHECK(!gb_bus_transport_take_wake(&b));
    bt_clock_now += 40;
    CHECK(b.timer_id);
    bt_timer_result(&b, b.timer_id, 0);
    (void)bt_drive(&b);
    CHECK(gb_bus_transport_take_wake(&b) && !gb_bus_transport_take_wake(&b));
    uint8_t prefix = 'l';
    bt_receive(&b, &prefix, 1);
    struct gb_bus_packet packet;
    CHECK(!bt_next(&b, &packet));
    for (unsigned i = 0; !b.reading; ++i) {
        CHECK(i < 10);
        (void)bt_drive(&b);
    }
    CHECK(!bt_has_local_work(&b));
    bt_clock_now += bt_options.fragment_ns;
    (void)bt_drive(&b);
    CHECK(b.phase == GB_BUS_DRAINING && b.error == -GB_ETIMEDOUT);
    bt_close_connection(&b, true);
}

static void bt_allocation_rejection(void)
{
    struct gb_bus_transport b;
    bt_initialize(&b);
    bt_open_connection(&b, 64, 64);
    bt_authenticate(&b);
    uint8_t data[512] = {};
    CHECK(!gb_bus_transport_send(&b, (struct gb_bytes){data, 10}));
    size_t before = b.allocation;
    alloc_fault = 1;
    CHECK(gb_bus_transport_send(&b, (struct gb_bytes){data, sizeof(data)}) == -GB_ENOMEM &&
          b.output_count == 10 && b.allocation == before);
    CHECK(!gb_bus_transport_send(&b, (struct gb_bytes){data, sizeof(data)}));
    bt_close_connection(&b, false);
}

static void bt_offer_boundary(bool pair)
{
    struct gb_bus_transport b;
    bt_initialize(&b);
    bt_open_connection(&b, 64, 64);
    bt_authenticate(&b);
    uint8_t bytes[128];
    for (uint32_t i = 0; i < sizeof(bytes); ++i)
        bytes[i] = (uint8_t)i;
    uint64_t operation = b.operation;
    bt_sent = (typeof(bt_sent)){};
    mock_credits = 0;
    mock_available = 4096;
    CHECK(gb_bus_transport_offer(&b, (struct gb_bytes){bytes, 32}, 32) == -GB_EAGAIN &&
          !b.output_count && !b.sending && b.operation == operation && !bt_sent.kind);
    mock_credits = 1;
    mock_available = 60;
    CHECK(gb_bus_transport_offer_pair(&b, (struct gb_bytes){bytes, 16},
                                      (struct gb_bytes){bytes + 16, 32}) == 1 &&
          !b.output_count && !b.sending && !bt_sent.kind);
    CHECK(gb_bus_transport_offer(&b, (struct gb_bytes){bytes, 32}, 32) == -GB_EAGAIN &&
          !b.output_count && !b.sending && !bt_sent.kind);
    mock_available = 4096;
    CHECK(gb_bus_transport_offer(&b, (struct gb_bytes){bytes, 128}, 128) == -GB_EMSGSIZE);
    alloc_fault = 1;
    CHECK((pair ? gb_bus_transport_offer_pair(&b, (struct gb_bytes){bytes, 63},
                                              (struct gb_bytes){bytes + 63, 65}) == 1
                : gb_bus_transport_offer(&b, (struct gb_bytes){bytes, 128}, 1) == -GB_ENOMEM) &&
          !b.output_count && !b.sending && !bt_sent.kind);
    bt_emission_fault = -GB_ENOMEM;
    CHECK((pair ? gb_bus_transport_offer_pair(&b, (struct gb_bytes){bytes, 63},
                                              (struct gb_bytes){bytes + 63, 65}) == 1
                : gb_bus_transport_offer(&b, (struct gb_bytes){bytes, 128}, 1) == -GB_ENOMEM) &&
          !b.output_count && !b.sending && !bt_sent.kind && b.operation == operation);
    bt_emission_fault = 0;
    int r = pair ? gb_bus_transport_offer_pair(&b, (struct gb_bytes){bytes, 63},
                                               (struct gb_bytes){bytes + 63, 65})
                 : gb_bus_transport_offer(&b, (struct gb_bytes){bytes, 128}, 1);
    CHECK(!r && bt_sent.kind == GB_COMMAND_STREAM_WRITE && bt_sent.length == 64 && b.sending &&
          b.output_count == 128 && !memcmp(bt_sent.bytes, bytes, 64));
    bt_complete_write(&b, 7);
    CHECK(b.output_count == 121);
    enum gb_record_kind kind = bt_drive(&b);
    if (kind == GB_COMMAND_STREAM_READ)
        kind = bt_drive(&b);
    CHECK(kind == GB_COMMAND_STREAM_WRITE && !memcmp(bt_sent.bytes, bytes + 7, bt_sent.length));
    bt_close_connection(&b, true);
}

static void bt_reconnect(void)
{
    struct gb_bus_transport b;
    bt_initialize(&b);
    bt_open_connection(&b, 64, 64);
    bt_authenticate(&b);
    uint8_t bad[16] = {'l', 1, 0, 2};
    bt_receive(&b, bad, sizeof(bad));
    struct gb_bus_packet packet;
    CHECK(!bt_next(&b, &packet) && b.phase == GB_BUS_DRAINING && b.error == -GB_EPROTO);
    CHECK(bt_drive(&b) == GB_COMMAND_STREAM_CLOSE);
    bt_stream_result(&b, (struct gb_module_stream_result){.kind = GB_EVENT_STREAM_CLOSE,
                                                          .capability = b.connection.control,
                                                          .operation = b.closing});
    CHECK(b.phase == GB_BUS_DOWN && b.retry_delay == bt_options.retry_min_ns * 2);
    CHECK(bt_drive(&b) == GB_COMMAND_TIMER);
    bt_clock_now = b.retry_at;
    bt_timer_result(&b, b.timer_id, 0);
    bt_open_connection(&b, 64, 64);
    CHECK(b.generation == 2);
    bt_authenticate(&b);
    CHECK(b.retry_delay == bt_options.retry_min_ns * 2 && !gb_bus_transport_confirm(&b));
    CHECK(b.retry_delay == bt_options.retry_min_ns);
    bt_close_connection(&b, false);
}

static void bt_rejected_inputs(void)
{
    const char *lines[] = {"REJECTED EXTERNAL\r\n", "ERROR denied\r\n", "OK x\r\n",
                           "OK 0123456789abcdef0123456789abcdez\r\n", "bad\n"};
    for (uint32_t i = 0; i < sizeof(lines) / sizeof(*lines); ++i) {
        struct gb_bus_transport b;
        struct gb_bus_packet packet;
        bt_initialize(&b);
        bt_open_connection(&b, 256, 256);
        bt_receive(&b, lines[i], (uint32_t)strlen(lines[i]));
        CHECK(!bt_next(&b, &packet) && b.phase == GB_BUS_DRAINING &&
              b.error == (i < 2 ? -GB_EACCES : -GB_EPROTO));
        bt_close_connection(&b, i % 2 != 0);
    }
    struct gb_bus_transport b;
    struct gb_bus_packet packet;
    bt_initialize(&b);
    bt_open_connection(&b, 256, 256);
    bt_receive(&b, "EXTENSION\r\n", 11);
    CHECK(!bt_next(&b, &packet) && b.phase == GB_BUS_AUTH);
    for (unsigned i = 0; !b.sending; ++i) {
        CHECK(i < 10);
        (void)bt_drive(&b);
    }
    CHECK(bt_sent.length == 7 && !memcmp(bt_sent.bytes, "ERROR\r\n", 7));
    bt_complete_write(&b, b.writing);
    bt_authenticate(&b);
    bt_close_connection(&b, false);
    for (uint32_t kind = 0; kind < 9; ++kind) {
        bt_initialize(&b);
        bt_open_connection(&b, 256, 256);
        bt_authenticate(&b);
        uint8_t bytes[24] = {'l', 2, 0, 1};
        gb_put_u32(bytes + 8, 1);
        if (kind == 0)
            bytes[0] = 'X';
        else if (kind == 1)
            bytes[1] = 0;
        else if (kind == 2)
            bytes[3] = 2;
        else if (kind == 3)
            gb_put_u32(bytes + 8, 0);
        else if (kind == 4)
            gb_put_u32(bytes + 12, (1U << 26) + 1);
        else if (kind == 5)
            gb_put_u32(bytes + 4, 1U << 27);
        else if (kind == 6)
            gb_put_u32(bytes + 4, bt_options.message_bytes);
        else if (kind == 7) {
            gb_put_u32(bytes + 12, 1);
            bytes[17] = 1;
        } else
            bytes[1] = bytes[2] = 255;
        bt_receive(&b, bytes, kind == 7 ? 24 : 16);
        if (kind == 8) {
            CHECK(bt_next(&b, &packet) == 1 && packet.kind == 255 && packet.flags == 255 &&
                  !gb_bus_transport_consume(&b));
        } else
            CHECK(!bt_next(&b, &packet) && b.phase == GB_BUS_DRAINING &&
                  b.error == (kind == 6 ? -GB_EMSGSIZE : -GB_EPROTO));
        bt_close_connection(&b, kind % 2 != 0);
    }
}

static void bt_identities_and_space(void)
{
    struct gb_bus_transport b;
    bt_initialize(&b);
    bt_sent = (typeof(bt_sent)){};
    mock_credits = 1;
    mock_available = 51;
    CHECK(gb_bus_transport_drive(&b, bt_clock_now, 1) == 1 && !bt_sent.kind && !b.operation);
    mock_available = 52;
    CHECK(gb_bus_transport_drive(&b, bt_clock_now, 1) >= 0 &&
          bt_sent.kind == GB_COMMAND_STREAM_OPEN);
    struct gb_module_stream_result result = {.kind = GB_EVENT_STREAM_OPEN,
                                             .capability = bt_endpoint.capability + 1,
                                             .operation = b.opening,
                                             .connection = {101, 102, 103, 64, 64}};
    struct gb_record_view event = {.kind = result.kind,
                                   .operation = result.operation,
                                   .payload = {(const uint8_t *)&result, sizeof(result)}};
    CHECK(gb_bus_transport_accept(&b, &event, bt_clock_now) == -GB_EPROTO &&
          b.phase == GB_BUS_OPENING && b.opening);
    result.capability = bt_endpoint.capability;
    ++result.operation;
    CHECK(gb_bus_transport_accept(&b, &event, bt_clock_now) == -GB_EPROTO &&
          b.phase == GB_BUS_OPENING && b.opening);
    --result.operation;
    bt_stream_result(&b, result);
    bt_authenticate(&b);
    bt_close_connection(&b, false);
    bt_initialize(&b);
    b.operation = UINT64_MAX;
    bt_sent = (typeof(bt_sent)){};
    mock_credits = 1;
    mock_available = 52;
    CHECK(gb_bus_transport_drive(&b, bt_clock_now, 1) == -GB_EOVERFLOW && !bt_sent.kind &&
          b.phase == GB_BUS_DOWN);
    gb_bus_transport_release(&b);
}

static void run_bus_transport(void)
{
    reset_alloc_faults();
    codec_mode = CODEC_DEFAULT;
    bt_emission_fault = 0;
    bt_clock_now = 1;
    bt_framing();
    bt_output_ring();
    bt_cancellation();
    bt_deadlines();
    bt_allocation_rejection();
    bt_offer_boundary(false);
    bt_offer_boundary(true);
    bt_reconnect();
    bt_rejected_inputs();
    bt_identities_and_space();
}

/* ========================================================================== *
 * 2. bus_calls suite                                                         *
 * ========================================================================== */

static struct gb_bus_call bc_reference[1024];
static uint32_t bc_live;
static uint64_t bc_rng = 1;

static uint32_t bc_random(void)
{
    bc_rng ^= bc_rng << 13;
    bc_rng ^= bc_rng >> 7;
    bc_rng ^= bc_rng << 17;
    return (uint32_t)(bc_rng >> 16);
}

static uint32_t bc_home(uint32_t serial, uint32_t mask)
{
    serial ^= serial >> 16;
    serial *= UINT32_C(0x7feb352d);
    serial ^= serial >> 15;
    serial *= UINT32_C(0x846ca68b);
    serial ^= serial >> 16;
    return serial & mask;
}

static void bc_equal(struct gb_bus_call a, struct gb_bus_call b)
{
    CHECK(a.tag == b.tag && a.deadline == b.deadline && a.serial == b.serial &&
          a.offered == b.offered);
}

static uint32_t bc_earliest(void)
{
    uint32_t best = UINT32_MAX;
    for (uint32_t i = 0; i < bc_live; ++i)
        if (best == UINT32_MAX || bc_reference[i].deadline < bc_reference[best].deadline ||
            (bc_reference[i].deadline == bc_reference[best].deadline &&
             bc_reference[i].serial < bc_reference[best].serial))
            best = i;
    return best;
}

static uint32_t bc_front(void)
{
    uint32_t best = UINT32_MAX;
    for (uint32_t i = 0; i < bc_live; ++i)
        if (!bc_reference[i].offered &&
            (best == UINT32_MAX || bc_reference[i].serial < bc_reference[best].serial))
            best = i;
    return best;
}

static void bc_verify(struct gb_bus_calls *c)
{
    CHECK(c->count == bc_live && c->allocation <= c->peak && c->peak <= c->budget);
    uint32_t first = bc_earliest(), queued = bc_front();
    CHECK(gb_bus_calls_deadline(c) ==
          (first == UINT32_MAX ? UINT64_MAX : bc_reference[first].deadline));
    struct gb_bus_call got;
    CHECK(gb_bus_calls_front(c, &got) == (queued != UINT32_MAX));
    if (queued != UINT32_MAX)
        bc_equal(got, bc_reference[queued]);
    if (first != UINT32_MAX) {
        CHECK(gb_bus_calls_due(c, bc_reference[first].deadline, &got) == 1);
        bc_equal(got, bc_reference[first]);
    }
    for (uint32_t i = 0; i < bc_live; ++i) {
        CHECK(gb_bus_calls_find(c, c->generation, bc_reference[i].serial, &got) == 1);
        bc_equal(got, bc_reference[i]);
        CHECK(!gb_bus_calls_find(c, c->generation + 1, bc_reference[i].serial, &got));
    }
}

static void bc_histories(void)
{
    struct gb_bus_calls c;
    CHECK(!gb_bus_calls_init(&c, 1 << 20) && !gb_bus_calls_begin(&c, 1));
    for (uint32_t step = 0; step < 30000; ++step) {
        uint32_t kind = bc_random() % 8;
        struct gb_bus_call got;
        if (!bc_live || (bc_live < 1024 && kind < 3)) {
            uint32_t serial;
            uint64_t deadline = 1 + bc_random() % 256;
            CHECK(!gb_bus_calls_add(&c, step, deadline, &serial));
            bc_reference[bc_live++] = (struct gb_bus_call){step, deadline, serial, false};
        } else if (kind == 3) {
            uint32_t i = bc_front();
            if (i != UINT32_MAX) {
                CHECK(!gb_bus_calls_offered(&c, 1, bc_reference[i].serial));
                bc_reference[i].offered = true;
                CHECK(gb_bus_calls_offered(&c, 1, bc_reference[i].serial) == -GB_ESTALE);
            }
        } else if (kind < 7) {
            uint32_t i = bc_random() % bc_live;
            CHECK(!gb_bus_calls_remove(&c, 2, bc_reference[i].serial, &got));
            CHECK(gb_bus_calls_remove(&c, 1, bc_reference[i].serial, &got) == 1);
            bc_equal(got, bc_reference[i]);
            CHECK(!gb_bus_calls_remove(&c, 1, bc_reference[i].serial, &got));
            bc_reference[i] = bc_reference[--bc_live];
        } else {
            uint64_t now = bc_random() % 257;
            uint32_t i = bc_earliest();
            if (bc_reference[i].deadline <= now) {
                CHECK(gb_bus_calls_take(&c, now, &got) == 1);
                bc_equal(got, bc_reference[i]);
                bc_reference[i] = bc_reference[--bc_live];
            } else
                CHECK(!gb_bus_calls_take(&c, now, &got));
        }
        bc_verify(&c);
    }
    while (bc_live) {
        uint32_t i = bc_earliest();
        struct gb_bus_call got;
        CHECK(gb_bus_calls_take(&c, UINT64_MAX, &got) == 1);
        bc_equal(got, bc_reference[i]);
        bc_reference[i] = bc_reference[--bc_live];
        bc_verify(&c);
    }
    gb_bus_calls_release(&c);
}

static void bc_boundaries(void)
{
    struct gb_bus_calls c;
    struct gb_bus_call got;
    uint32_t a = 777, b;
    CHECK(!gb_bus_calls_init(&c, sizeof(c)) && !gb_bus_calls_begin(&c, 4));
    CHECK(gb_bus_calls_add(&c, 1, 1, &a) == -GB_ENOSPC && a == 777 && c.next_serial == 1);
    gb_bus_calls_release(&c);
    CHECK(!gb_bus_calls_init(&c, 1 << 20) && !gb_bus_calls_begin(&c, 4));
    alloc_deny = true;
    CHECK(gb_bus_calls_add(&c, 1, 1, &a) == -GB_ENOMEM && a == 777 && c.next_serial == 1);
    alloc_deny = false;
    CHECK(!gb_bus_calls_add(&c, 42, 100, &a) && a == 1);
    size_t allocation = c.allocation;
    alloc_deny = true;
    CHECK(gb_bus_calls_add(&c, 8, 5, &b) == -GB_ENOMEM && c.count == 1 &&
          c.allocation == allocation && c.next_serial == 2);
    alloc_deny = false;
    CHECK(gb_bus_calls_begin(&c, 5) == -GB_EBUSY);
    CHECK(!gb_bus_calls_add(&c, 9, 100, &b) && b == 2);
    CHECK(gb_bus_calls_offered(&c, 4, b) == -GB_ESTALE);
    CHECK(gb_bus_calls_take(&c, 100, &got) == 1 && got.serial == a && !got.offered);
    CHECK(!gb_bus_calls_offered(&c, 4, b));
    CHECK(gb_bus_calls_take(&c, 100, &got) == 1 && got.serial == b && got.offered);
    CHECK(gb_bus_calls_begin(&c, 4) == -GB_EINVAL && !gb_bus_calls_begin(&c, 5));
    c.next_serial = UINT32_MAX;
    CHECK(!gb_bus_calls_add(&c, 11, UINT64_MAX, &a) && a == UINT32_MAX);
    CHECK(gb_bus_calls_add(&c, 12, 1, &b) == -GB_EOVERFLOW);
    CHECK(gb_bus_calls_remove(&c, 5, a, &got) == 1);
    CHECK(gb_bus_calls_add(&c, 12, 1, &b) == -GB_EOVERFLOW);
    CHECK(!gb_bus_calls_begin(&c, 6) && !gb_bus_calls_add(&c, 13, 1, &b) && b == 1);
    CHECK(!gb_bus_calls_remove(&c, 4, b, &got));
    CHECK(gb_bus_calls_take(&c, UINT64_MAX, &got) == 1 && got.tag == 13);
    gb_bus_calls_release(&c);
}

static void bc_collisions(void)
{
    struct gb_bus_calls c;
    CHECK(!gb_bus_calls_init(&c, 1 << 20) && !gb_bus_calls_begin(&c, 1));
    for (uint32_t i = 0; i < 512; ++i) {
        uint32_t serial_candidate = c.next_serial;
        while (bc_home(serial_candidate, 1023) != 1023)
            ++serial_candidate;
        c.next_serial = serial_candidate;
        uint32_t serial;
        CHECK(!gb_bus_calls_add(&c, i, i + 1, &serial));
        bc_reference[bc_live++] = (struct gb_bus_call){i, i + 1, serial, false};
    }
    bc_verify(&c);
    while (bc_live) {
        uint32_t i = bc_random() % bc_live;
        struct gb_bus_call got;
        CHECK(gb_bus_calls_remove(&c, 1, bc_reference[i].serial, &got) == 1);
        bc_equal(got, bc_reference[i]);
        bc_reference[i] = bc_reference[--bc_live];
        bc_verify(&c);
    }
    gb_bus_calls_release(&c);
}

static void run_bus_calls(void)
{
    reset_alloc_faults();
    bc_live = 0;
    bc_rng = 1;
    bc_histories();
    bc_boundaries();
    bc_collisions();
}

/* ========================================================================== *
 * 3. bus_outbox suite                                                        *
 * ========================================================================== */

static const struct gb_bus_message_spec ob_spec = {.kind = 4};

static struct gb_bus_body ob_body(uint32_t number)
{
    return (struct gb_bus_body){.kind = GB_BUS_BODY_U32, .value.number = number};
}

static bool ob_keep_scope(void *context, const struct gb_bus_outgoing *message)
{
    uint64_t generation = *(uint64_t *)context;
    return message->generation == generation && (!message->scope || message->scope == 7);
}

static void ob_history(void)
{
    struct gb_bus_calls calls;
    struct gb_bus_outbox box;
    CHECK(!gb_bus_calls_init(&calls, 1 << 16) && !gb_bus_calls_begin(&calls, 9) &&
          !gb_bus_outbox_init(&box, 1 << 16, 256));
    uint32_t oracle[10000], serials[10000], head = 0, count = 0;
    uint32_t value = 0;
    for (uint32_t turn = 0; turn < 1000; ++turn) {
        CHECK(!gb_bus_outbox_begin(&box) && gb_bus_outbox_begin(&box) == -GB_EBUSY);
        CHECK(!gb_bus_outbox_front(&box));
        uint32_t added = turn % 9;
        bool commit = turn % 3 != 0;
        for (uint32_t i = 0; i < added; ++i) {
            struct gb_bus_body b = ob_body(++value);
            uint32_t serial = calls.next_serial;
            CHECK(!gb_bus_outbox_push(&box, &calls, &ob_spec, &b, 9, turn));
            if (commit) {
                oracle[head + count] = value;
                serials[head + count++] = serial;
            }
        }
        if (box.count)
            CHECK(gb_bus_outbox_pop(&box) == -GB_EBUSY);
        CHECK(!(commit ? gb_bus_outbox_commit(&box) : gb_bus_outbox_abort(&box)));
        CHECK(box.count == count && ob_messages == count && !calls.count && box.peak <= box.budget);
        for (uint32_t i = 0; count && i < 7; ++i) {
            const struct gb_bus_outgoing *p = gb_bus_outbox_front(&box);
            CHECK(p && p->generation == 9 && gb_get_u32(p->message.data) == serials[head] &&
                  gb_get_u32(p->message.data + 4) == oracle[head]);
            CHECK(!gb_bus_outbox_pop(&box));
            ++head;
            --count;
        }
        CHECK(box.allocation ==
              sizeof(box) + (size_t)box.capacity * sizeof(*box.entries) + (size_t)count * 32);
    }
    gb_bus_outbox_clear(&box);
    CHECK(!box.count && !ob_messages && !gb_bus_outbox_front(&box));
    CHECK(!gb_bus_calls_begin(&calls, 10));
    CHECK(!gb_bus_outbox_begin(&box));
    struct gb_bus_body b = ob_body(77);
    CHECK(gb_bus_outbox_push(&box, &calls, &ob_spec, &b, 9, 1) == -GB_ESTALE);
    CHECK(!gb_bus_outbox_push(&box, &calls, &ob_spec, &b, 10, 1) && !gb_bus_outbox_commit(&box));
    CHECK(gb_bus_outbox_front(&box)->generation == 10);
    gb_bus_outbox_release(&box);
    gb_bus_calls_release(&calls);
    CHECK(!ob_messages);
}

static void ob_failures(void)
{
    struct gb_bus_calls calls;
    struct gb_bus_outbox box;
    CHECK(!gb_bus_calls_init(&calls, 1 << 16) && !gb_bus_calls_begin(&calls, 1) &&
          !gb_bus_outbox_init(&box, 1 << 16, 256) && !gb_bus_outbox_begin(&box));
    struct gb_bus_body b = ob_body(1);
    ob_fail_encode = true;
    CHECK(gb_bus_outbox_push(&box, &calls, &ob_spec, &b, 1, 0) == -GB_ENOMEM && !box.count &&
          !ob_messages && calls.next_serial == 2);
    ob_fail_encode = false;
    alloc_fault = 1;
    CHECK(gb_bus_outbox_push(&box, &calls, &ob_spec, &b, 1, 0) == -GB_ENOMEM && !box.count &&
          !ob_messages && box.allocation == sizeof(box));
    CHECK(!gb_bus_outbox_push(&box, &calls, &ob_spec, &b, 1, 0) && !gb_bus_outbox_commit(&box));
    uint32_t first = gb_get_u32(gb_bus_outbox_front(&box)->message.data);
    CHECK(!gb_bus_outbox_begin(&box) && !gb_bus_outbox_push(&box, &calls, &ob_spec, &b, 1, 0));
    ob_fail_encode = true;
    CHECK(gb_bus_outbox_push(&box, &calls, &ob_spec, &b, 1, 0) == -GB_ENOMEM);
    ob_fail_encode = false;
    CHECK(!gb_bus_outbox_abort(&box) && box.count == 1 && ob_messages == 1 &&
          gb_get_u32(gb_bus_outbox_front(&box)->message.data) == first);
    gb_bus_outbox_release(&box);
    CHECK(!gb_bus_outbox_init(&box, sizeof(box), 256) && !gb_bus_outbox_begin(&box));
    CHECK(gb_bus_outbox_push(&box, &calls, &ob_spec, &b, 1, 0) == -GB_ENOSPC && !ob_messages &&
          !box.count);
    gb_bus_outbox_release(&box);
    CHECK(!gb_bus_outbox_init(&box, 1 << 16, 256) && !gb_bus_outbox_begin(&box));
    calls.next_serial = UINT32_MAX;
    CHECK(!gb_bus_outbox_push(&box, &calls, &ob_spec, &b, 1, 0));
    CHECK(gb_bus_outbox_push(&box, &calls, &ob_spec, &b, 1, 0) == -GB_EOVERFLOW);
    CHECK(!gb_bus_outbox_abort(&box) && !ob_messages);
    gb_bus_outbox_release(&box);
    gb_bus_calls_release(&calls);
}

static void ob_filtering(void)
{
    struct gb_bus_calls calls;
    struct gb_bus_outbox box;
    CHECK(!gb_bus_calls_init(&calls, 1 << 16) && !gb_bus_calls_begin(&calls, 1) &&
          !gb_bus_outbox_init(&box, 1 << 16, 256) && !gb_bus_outbox_begin(&box));
    struct gb_bus_body b = ob_body(1);
    CHECK(!gb_bus_outbox_push(&box, &calls, &ob_spec, &b, 1, 0) && !gb_bus_outbox_commit(&box));
    CHECK(!gb_bus_calls_begin(&calls, 2) && !gb_bus_outbox_begin(&box));
    for (uint32_t i = 10; i < 13; ++i) {
        b = ob_body(i);
        CHECK(!gb_bus_outbox_push(&box, &calls, &ob_spec, &b, 2, i == 10 ? 0 : i == 11 ? 9 : 7));
    }
    uint64_t generation = 2;
    CHECK(gb_bus_outbox_filter(&box, ob_keep_scope, &generation) == -GB_EBUSY && box.count == 4);
    CHECK(!gb_bus_outbox_commit(&box) && !gb_bus_outbox_filter(&box, ob_keep_scope, &generation) &&
          box.count == 2);
    CHECK(gb_get_u32(gb_bus_outbox_front(&box)->message.data + 4) == 10 &&
          !gb_bus_outbox_pop(&box));
    CHECK(gb_get_u32(gb_bus_outbox_front(&box)->message.data + 4) == 12 &&
          !gb_bus_outbox_pop(&box));
    CHECK(!ob_messages && !gb_bus_outbox_filter(&box, ob_keep_scope, &generation));
    gb_bus_outbox_release(&box);
    gb_bus_calls_release(&calls);
}

static void run_bus_outbox(void)
{
    reset_alloc_faults();
    codec_mode = CODEC_OUTBOX;
    ob_messages = 0;
    ob_fail_encode = false;
    ob_history();
    ob_failures();
    ob_filtering();
}

/* ========================================================================== *
 * 4. bus_owners suite                                                        *
 * ========================================================================== */

static unsigned bo_canceled;
static uint32_t bo_last_cancel;
static uint64_t bo_cancel_generation;

static void bo_cancel(void *context, uint64_t generation, uint32_t serial)
{
    (void)context;
    ++bo_canceled;
    bo_last_cancel = serial;
    bo_cancel_generation = generation;
}

static struct gb_owner_consumer bo_consumer(uint64_t id, uint32_t domain)
{
    return (struct gb_owner_consumer){id, domain};
}

static void bo_init(struct gb_bus_owners *o)
{
    CHECK(!gb_bus_owners_init(o, 4 << 20, bo_cancel, nullptr));
    CHECK(!gb_bus_owners_begin(o, 1));
}

static struct gb_owner_query bo_start(struct gb_bus_owners *o, uint32_t serial, const char *name)
{
    struct gb_owner_work work;
    CHECK(gb_bus_owners_next_query(o, &work) == 1 && same(work.name, literal(name)));
    CHECK(gb_bus_owners_attach(o, work.query, serial) == 1);
    CHECK(gb_bus_owners_offered(o, work.query, serial) == 1);
    return work.query;
}

static void bo_verify(const struct gb_bus_owners *o)
{
    for (uint32_t i = 1; i < o->heap_count; ++i)
        CHECK(o->deadlines[(i - 1) / 4] <= o->deadlines[i]);
    CHECK(o->allocation <= o->peak && o->peak <= o->budget);
}

static void bo_sharing_and_loans(void)
{
    struct gb_bus_owners o;
    bo_init(&o);
    CHECK(!gb_bus_owners_request(&o, bo_consumer(7, 1), literal("org.example.A"), 100));
    CHECK(!gb_bus_owners_request(&o, bo_consumer(7, 2), literal("org.example.A"), 200));
    CHECK(o.name_count == 1 && o.group_count == 1 && o.waiter_count == 2);
    struct gb_owner_query query = bo_start(&o, 9, "org.example.A");
    CHECK(!gb_bus_owners_request(&o, bo_consumer(7, 1), literal("org.example.A"), 150));
    CHECK(!bo_canceled && o.group_count == 1 && o.heap_count == 2);
    CHECK(gb_bus_owners_finish(&o, 1, query, 9, literal(":1.4"), (struct gb_bytes){}, 0) == 1);
    struct gb_owner_result result;
    CHECK(gb_bus_owners_next_result(&o, 50, &result) == 1 && !result.status &&
          result.consumer.domain == 2);
    CHECK(gb_bus_owners_current(&o, result.lease, result.name, result.owner));
    CHECK(gb_bus_owners_observe(&o, literal("org.example.A"), literal(":1.4"), literal(":1.5")) ==
          -GB_EBUSY);
    CHECK(gb_bus_owners_cancel(&o, result.consumer) == 1 &&
          !gb_bus_owners_current(&o, result.lease, result.name, result.owner) &&
          same(result.owner, literal(":1.4")));
    CHECK(!gb_bus_owners_request(&o, result.consumer, literal("org.example.A"), 300));
    CHECK(gb_bus_owners_consume(&o, result.lease, true) == 1 && o.waiter_count == 2 &&
          o.group_count == 2);
    CHECK(gb_bus_owners_next_result(&o, 50, &result) == 1 && result.consumer.domain == 1);
    CHECK(gb_bus_owners_consume(&o, result.lease, false) == 1);
    struct gb_owner_query next = bo_start(&o, 10, "org.example.A");
    CHECK(next.id > query.id &&
          !gb_bus_owners_finish(&o, 1, query, 9, literal(":1.4"), (struct gb_bytes){}, 0));
    CHECK(gb_bus_owners_finish(&o, 1, next, 10, literal(":1.5"), (struct gb_bytes){}, 0) == 1);
    CHECK(gb_bus_owners_next_result(&o, 50, &result) == 1 && same(result.owner, literal(":1.5")));
    CHECK(gb_bus_owners_consume(&o, result.lease, true) == 1);
    uint64_t lease = result.lease;
    CHECK(gb_bus_owners_next_result(&o, 50, &result) == 1 && result.lease > lease &&
          !gb_bus_owners_current(&o, lease, result.name, result.owner));
    CHECK(gb_bus_owners_consume(&o, result.lease, false) == 1 && !o.name_count && !o.group_count &&
          !o.waiter_count);
    bo_verify(&o);
    gb_bus_owners_release(&o);
}

static void bo_individual_deadlines(void)
{
    struct gb_bus_owners o;
    bo_init(&o);
    unsigned before = bo_canceled;
    CHECK(!gb_bus_owners_request(&o, bo_consumer(1, 0), literal("org.example.A"), 10) &&
          !gb_bus_owners_request(&o, bo_consumer(2, 0), literal("org.example.A"), 30));
    struct gb_owner_query q = bo_start(&o, 1, "org.example.A");
    struct gb_owner_result result;
    CHECK(gb_bus_owners_next_result(&o, 10, &result) == 1 && result.status == -GB_ETIMEDOUT &&
          result.consumer.id == 1);
    CHECK(bo_canceled == before && gb_bus_owners_deadline(&o) == 30);
    CHECK(gb_bus_owners_consume(&o, result.lease, true) == 1);
    CHECK(gb_bus_owners_finish(&o, 1, q, 1, literal(":1.1"), (struct gb_bytes){}, 0) == 1);
    unsigned seen = 0;
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(gb_bus_owners_next_result(&o, 20, &result) == 1);
        if (result.consumer.id == 1) {
            CHECK(result.status == -GB_ETIMEDOUT);
            seen |= 1;
        } else {
            CHECK(result.consumer.id == 2 && !result.status);
            seen |= 2;
        }
        CHECK(gb_bus_owners_consume(&o, result.lease, false) == 1);
    }
    CHECK(seen == 3 && !o.waiter_count);
    CHECK(!gb_bus_owners_request(&o, bo_consumer(3, 0), literal("org.example.B"), 40));
    q = bo_start(&o, 2, "org.example.B");
    CHECK(gb_bus_owners_next_result(&o, 40, &result) == 1 && result.status == -GB_ETIMEDOUT &&
          bo_canceled == before + 1 && bo_last_cancel == 2);
    CHECK(gb_bus_owners_finish(&o, 1, q, 2, literal(":1.2"), (struct gb_bytes){}, 0) == -GB_EBUSY);
    CHECK(gb_bus_owners_consume(&o, result.lease, false) == 1);
    CHECK(!gb_bus_owners_finish(&o, 1, q, 2, literal(":1.2"), (struct gb_bytes){}, 0));
    bo_verify(&o);
    gb_bus_owners_release(&o);
}

static void bo_observations(void)
{
    struct gb_bus_owners o;
    bo_init(&o);
    CHECK(!gb_bus_owners_request(&o, bo_consumer(1, 1), literal("org.example.A"), 100));
    struct gb_owner_query q = bo_start(&o, 1, "org.example.A");
    CHECK(!gb_bus_owners_observe(&o, literal(":1.7"), literal(":1.7"), (struct gb_bytes){}));
    CHECK(o.death_count == 1 && !gb_bus_owners_collect(&o, 1) && o.death_count == 1);
    CHECK(gb_bus_owners_finish(&o, 1, q, 1, literal(":1.7"), (struct gb_bytes){}, 0) == 1);
    struct gb_owner_result r;
    CHECK(gb_bus_owners_next_result(&o, 10, &r) == 1 && r.status == -GB_ESTALE && !r.owner.length &&
          !gb_bus_owners_current(&o, r.lease, r.name, r.owner));
    CHECK(!gb_bus_owners_request(&o, r.consumer, r.name, 100));
    CHECK(gb_bus_owners_consume(&o, r.lease, false) == 1 && !gb_bus_owners_collect(&o, 1) &&
          !o.death_count);
    q = bo_start(&o, 2, "org.example.A");
    unsigned before = bo_canceled;
    CHECK(!gb_bus_owners_observe(&o, literal("org.example.A"), literal(":1.7"), literal(":1.8")) &&
          bo_canceled == before + 1);
    CHECK(!gb_bus_owners_finish(&o, 1, q, 2, literal(":1.7"), (struct gb_bytes){}, 0));
    CHECK(gb_bus_owners_next_result(&o, 10, &r) == 1 && r.status == -GB_ESTALE);
    CHECK(gb_bus_owners_consume(&o, r.lease, false) == 1);
    CHECK(!gb_bus_owners_request(&o, bo_consumer(3, 1), literal("org.example.C"), 100));
    q = bo_start(&o, 3, "org.example.C");
    CHECK(gb_bus_owners_finish(&o, 1, q, 3, (struct gb_bytes){},
                               literal("org.freedesktop.DBus.Error.NameHasNoOwner"), 0) == 1);
    CHECK(
        !gb_bus_owners_observe(&o, literal("org.example.C"), (struct gb_bytes){}, literal(":1.9")));
    CHECK(gb_bus_owners_next_result(&o, 10, &r) == 1 && r.status == -GB_ESTALE);
    CHECK(gb_bus_owners_consume(&o, r.lease, false) == 1);
    bo_verify(&o);
    gb_bus_owners_release(&o);
}

static void bo_heap_and_growth(void)
{
    struct gb_bus_owners o;
    bo_init(&o);
    for (unsigned i = 0; i < 257; ++i)
        CHECK(!gb_bus_owners_request(&o, bo_consumer(i, i % 3), literal("org.example.Shared"),
                                     10 + (i * 73) % 257));
    CHECK(o.name_count == 1 && o.group_count == 1 && o.waiter_count == 257);
    struct gb_owner_query q = bo_start(&o, 88, "org.example.Shared");
    for (unsigned i = 0; i < 257; i += 3)
        CHECK(gb_bus_owners_cancel(&o, bo_consumer(i, i % 3)) == 1);
    bo_verify(&o);
    uint64_t previous = 0;
    struct gb_owner_result r;
    while (o.waiter_count) {
        uint64_t deadline = gb_bus_owners_deadline(&o);
        CHECK(deadline >= previous && gb_bus_owners_next_result(&o, deadline, &r) == 1 &&
              r.status == -GB_ETIMEDOUT);
        previous = deadline;
        CHECK(gb_bus_owners_consume(&o, r.lease, false) == 1);
        bo_verify(&o);
    }
    CHECK(!gb_bus_owners_finish(&o, 1, q, 88, literal(":1.1"), (struct gb_bytes){}, 0));
    CHECK(!gb_bus_owners_begin(&o, 2) && o.generation == 2 && o.allocation == sizeof(o));
    gb_bus_owners_release(&o);
}

static void bo_failures(void)
{
    for (unsigned failure = 1; failure < 8; ++failure) {
        struct gb_bus_owners o;
        bo_init(&o);
        CHECK(!gb_bus_owners_request(&o, bo_consumer(1, 1), literal("org.example.Old"), 100));
        struct gb_owner_query q = bo_start(&o, 1, "org.example.Old");
        alloc_fault = failure;
        int r = gb_bus_owners_request(&o, bo_consumer(1, 1), literal("org.example.New"), 200);
        alloc_fault = 0;
        if (r == -GB_ENOMEM) {
            CHECK(gb_bus_owners_finish(&o, 1, q, 1, literal(":1.2"), (struct gb_bytes){}, 0) == 1);
            struct gb_owner_result result;
            CHECK(gb_bus_owners_next_result(&o, 10, &result) == 1 &&
                  same(result.name, literal("org.example.Old")));
            CHECK(gb_bus_owners_consume(&o, result.lease, false) == 1);
        } else
            CHECK(!r &&
                  !gb_bus_owners_finish(&o, 1, q, 1, literal(":1.2"), (struct gb_bytes){}, 0));
        bo_verify(&o);
        gb_bus_owners_release(&o);
    }
}

static void bo_history_pressure(void)
{
    struct gb_bus_owners o;
    bo_init(&o);
    CHECK(!gb_bus_owners_request(&o, bo_consumer(1, 0), literal("org.example.A"), 100));
    struct gb_owner_query q = bo_start(&o, 1, "org.example.A");
    alloc_fault = 1;
    CHECK(gb_bus_owners_observe(&o, literal(":1.8"), literal(":1.8"), (struct gb_bytes){}) == 1);
    CHECK(!alloc_fault && !o.death_count && o.invalid_before == o.sequence);
    CHECK(gb_bus_owners_finish(&o, 1, q, 1, literal(":1.9"), (struct gb_bytes){}, 0) == 1);
    struct gb_owner_result r;
    CHECK(gb_bus_owners_next_result(&o, 1, &r) == 1 && r.status == -GB_ESTALE);
    CHECK(gb_bus_owners_consume(&o, r.lease, false) == 1);
    CHECK(!gb_bus_owners_request(&o, bo_consumer(2, 0), literal("org.example.A"), 100));
    q = bo_start(&o, 2, "org.example.A");
    CHECK(gb_bus_owners_finish(&o, 1, q, 2, literal(":1.9"), (struct gb_bytes){}, 0) == 1);
    CHECK(gb_bus_owners_next_result(&o, 1, &r) == 1 && !r.status &&
          gb_bus_owners_current(&o, r.lease, r.name, r.owner));
    CHECK(gb_bus_owners_consume(&o, r.lease, false) == 1);
    bo_verify(&o);
    gb_bus_owners_release(&o);
}

static void bo_terminal_results_release_history(void)
{
    struct gb_bus_owners o;
    bo_init(&o);
    CHECK(!gb_bus_owners_request(&o, bo_consumer(1, 0), literal("org.example.A"), 10));
    struct gb_owner_query q = bo_start(&o, 1, "org.example.A");
    CHECK(gb_bus_owners_finish(&o, 1, q, 1, literal(":1.9"), (struct gb_bytes){}, 0) == 1);
    CHECK(!gb_bus_owners_observe(&o, literal(":1.8"), literal(":1.8"), (struct gb_bytes){}));
    struct gb_owner_result r;
    CHECK(gb_bus_owners_next_result(&o, 10, &r) == 1 && r.status == -GB_ETIMEDOUT);
    CHECK(gb_bus_owners_consume(&o, r.lease, true) == 1 && o.issued_head == UINT32_MAX);
    CHECK(!gb_bus_owners_collect(&o, 1) && !o.death_count);
    CHECK(gb_bus_owners_next_result(&o, 20, &r) == 1 && r.status == -GB_ETIMEDOUT);
    CHECK(gb_bus_owners_consume(&o, r.lease, false) == 1);
    bo_verify(&o);
    gb_bus_owners_release(&o);
}

static void run_bus_owners(void)
{
    reset_alloc_faults();
    codec_mode = CODEC_DEFAULT;
    bo_canceled = 0;
    bo_last_cancel = 0;
    bo_cancel_generation = 0;
    bo_sharing_and_loans();
    bo_individual_deadlines();
    bo_observations();
    bo_heap_and_growth();
    bo_failures();
    bo_history_pressure();
    bo_terminal_results_release_history();
    CHECK(bo_cancel_generation == 1);
}

/* ========================================================================== *
 * 5. tray_roster suite                                                       *
 * ========================================================================== */

struct tr_reference {
    uint64_t id;
    unsigned owner;
};
static struct tr_reference tr_reference[96];
static uint64_t tr_expected_id;
static uint64_t tr_rng = 7;

static unsigned tr_random(void)
{
    tr_rng ^= tr_rng << 13;
    tr_rng ^= tr_rng >> 7;
    tr_rng ^= tr_rng << 17;
    return (unsigned)(tr_rng >> 16);
}

static struct gb_bytes tr_key(unsigned i, char storage[64])
{
    int n = snprintf(storage, 64, "org.example.S%u/Item_%u", i % 7, i);
    CHECK(n > 0 && n < 64);
    return (struct gb_bytes){(uint8_t *)storage, (uint32_t)n};
}

static struct gb_bytes tr_owner(unsigned i, char storage[32])
{
    int n = snprintf(storage, 32, ":1.%u", i);
    CHECK(n > 0 && n < 32);
    return (struct gb_bytes){(uint8_t *)storage, (uint32_t)n};
}

static uint32_t tr_service_bytes(struct gb_bytes k)
{
    return (uint32_t)((const uint8_t *)memchr(k.data, '/', k.length) - k.data);
}

static unsigned tr_live(void)
{
    unsigned count = 0;
    for (unsigned i = 0; i < 96; ++i)
        count += tr_reference[i].id != 0;
    return count;
}

static size_t tr_metadata_bytes(uint32_t capacity)
{
    return (size_t)capacity * (32 + 2 * 8 + 2 * sizeof(uint64_t) + 2 * sizeof(uint32_t));
}

static void tr_verify(struct gb_tray_roster *r)
{
    CHECK(r->count == tr_live() && r->allocation <= r->peak && r->peak <= r->budget &&
          r->used <= r->count * 2);
    size_t bytes = sizeof(*r) + tr_metadata_bytes(r->capacity);
    size_t text_bytes = 0;
    for (unsigned i = 0; i < 96; ++i) {
        char k[64], o[32];
        struct gb_bytes name = tr_key(i, k), who = tr_owner(tr_reference[i].owner, o);
        struct gb_tray_item_view v;
        int got = gb_tray_roster_key(r, name, &v);
        CHECK(got == (tr_reference[i].id != 0));
        if (!got)
            continue;
        CHECK(v.id == tr_reference[i].id && same(v.key, name) && same(v.owner, who) &&
              v.service.length + v.path.length == name.length && v.path.data[0] == '/');
        CHECK(gb_tray_roster_id(r, v.id, &v) == 1 && same(v.key, name));
        bytes += name.length + who.length;
        text_bytes += name.length + who.length;
    }
    CHECK(bytes == r->allocation && gb_tray_roster_text_bytes(r) == text_bytes);
    struct gb_tray_roster_cursor cursor = {};
    struct gb_tray_item_view v;
    uint64_t previous = 0;
    unsigned count = 0;
    int result;
    while ((result = gb_tray_roster_next(r, &cursor, &v)) == 1) {
        CHECK(v.id > previous);
        previous = v.id;
        ++count;
    }
    CHECK(!result && count == r->count);
}

struct tr_retiring {
    unsigned owner, service, count;
    bool by_service, error;
};

static int tr_retired(void *context, const struct gb_tray_item_view *v)
{
    struct tr_retiring *c = context;
    char expected_owner[32];
    CHECK(same(v->owner, tr_owner(c->owner, expected_owner)));
    bool found = false;
    for (unsigned i = 0; i < 96; ++i)
        if (tr_reference[i].id == v->id) {
            CHECK(tr_reference[i].owner == c->owner && (!c->by_service || i % 7 == c->service));
            tr_reference[i].id = 0;
            found = true;
            break;
        }
    CHECK(found);
    ++c->count;
    return c->error ? -GB_EIO : 0;
}

static void tr_histories(void)
{
    struct gb_tray_roster r;
    CHECK(!gb_tray_roster_init(&r, 1 << 20));
    for (unsigned step = 0; step < 15000; ++step) {
        unsigned which = tr_random() % 96, action = tr_random() % 8, who = tr_random() % 9;
        char k[64], o[32];
        struct gb_bytes name = tr_key(which, k), sender = tr_owner(who, o);
        struct gb_tray_roster_cursor cursor = {};
        struct gb_tray_item_view row;
        CHECK(gb_tray_roster_next(&r, &cursor, &row) >= 0);
        uint64_t revision = r.revision;
        if (action < 5) {
            uint64_t id, old;
            bool exists = tr_reference[which].id != 0,
                 unchanged = exists && tr_reference[which].owner == who;
            CHECK(gb_tray_roster_put(&r, name, tr_service_bytes(name), sender, &id, &old) ==
                  (unchanged ? 0
                   : exists  ? 2
                             : 1));
            CHECK(old == (unchanged ? 0 : tr_reference[which].id));
            CHECK(id == (unchanged ? tr_reference[which].id : ++tr_expected_id));
            if (old)
                CHECK(!gb_tray_roster_id(&r, old, &row) && !gb_tray_roster_remove(&r, old));
            tr_reference[which] = (struct tr_reference){id, who};
        } else if (action == 5) {
            uint64_t id = tr_reference[which].id;
            CHECK(gb_tray_roster_remove(&r, id) == (id != 0));
            tr_reference[which].id = 0;
        } else {
            struct tr_retiring c = {who, which % 7, 0, action == 6, step % 3 == 0};
            struct gb_bytes service = c.by_service
                                          ? (struct gb_bytes){name.data, tr_service_bytes(name)}
                                          : (struct gb_bytes){};
            uint32_t removed;
            int result = gb_tray_roster_retire(&r, service, sender, tr_retired, &c, &removed);
            CHECK(removed == c.count && result == (c.error && removed ? -GB_EIO : 0));
        }
        if (revision != r.revision)
            CHECK(gb_tray_roster_next(&r, &cursor, &row) == -GB_ESTALE);
        tr_verify(&r);
    }
    CHECK(!gb_tray_roster_clear(&r));
    memset(tr_reference, 0, sizeof(tr_reference));
    tr_verify(&r);
    uint64_t id, old;
    CHECK(gb_tray_roster_put(&r, GB_BYTES_LITERAL("org.example.S/"), 13, GB_BYTES_LITERAL(":1.4"),
                             &id, &old) == 1 &&
          id == ++tr_expected_id);
    gb_tray_roster_release(&r);
}

static void tr_failures_and_aliases(void)
{
    for (unsigned fault = 1; fault <= 2; ++fault) {
        struct gb_tray_roster r;
        CHECK(!gb_tray_roster_init(&r, 1 << 20));
        uint64_t id = 999, old = 888;
        alloc_fault = fault;
        CHECK(gb_tray_roster_put(&r, GB_BYTES_LITERAL("org.example.S/"), 13,
                                 GB_BYTES_LITERAL(":1.4"), &id, &old) == -GB_ENOMEM);
        CHECK(!r.count && !r.next_id && r.revision == 1 && r.allocation == sizeof(r) && id == 999 &&
              old == 888);
        alloc_fault = 0;
        CHECK(gb_tray_roster_put(&r, GB_BYTES_LITERAL("org.example.S/"), 13,
                                 GB_BYTES_LITERAL(":1.4"), &id, &old) == 1);
        struct gb_tray_item_view v;
        CHECK(gb_tray_roster_id(&r, id, &v) == 1);
        CHECK(gb_tray_roster_put(&r, v.key, v.service.length, GB_BYTES_LITERAL(":1.5"), &id,
                                 &old) == 2 &&
              old == 1 && id == 2);
        CHECK(gb_tray_roster_id(&r, id, &v) == 1);
        uint32_t removed;
        CHECK(!gb_tray_roster_retire(&r, v.service, v.owner, nullptr, nullptr, &removed) &&
              removed == 1 && !r.count);
        r.next_id = UINT64_MAX;
        CHECK(gb_tray_roster_put(&r, GB_BYTES_LITERAL("org.example.S/"), 13,
                                 GB_BYTES_LITERAL(":1.4"), &id, &old) == -GB_EOVERFLOW);
        gb_tray_roster_release(&r);
    }
    struct gb_tray_roster r;
    CHECK(!gb_tray_roster_init(&r, sizeof(r)));
    uint64_t id, old;
    CHECK(gb_tray_roster_put(&r, GB_BYTES_LITERAL("org.example.S/"), 13, GB_BYTES_LITERAL(":1.4"),
                             &id, &old) == -GB_ENOSPC);
    gb_tray_roster_release(&r);
}

static void tr_long_paths_and_collisions(void)
{
    struct gb_tray_roster r;
    CHECK(!gb_tray_roster_init(&r, 4 << 20));
    uint32_t length = 1 << 20;
    uint8_t *data = __real_malloc(length);
    CHECK(data);
    memset(data, 'x', length);
    memcpy(data, "org.example.S/", 14);
    uint64_t id, old;
    CHECK(gb_tray_roster_put(&r, (struct gb_bytes){data, length}, 13, GB_BYTES_LITERAL(":1.9"), &id,
                             &old) == 1);
    __real_free(data);
    struct gb_tray_item_view v;
    CHECK(gb_tray_roster_id(&r, id, &v) == 1 && v.path.length == length - 13);
    CHECK(gb_tray_roster_remove(&r, id) == 1);
    uint64_t ids[128];
    unsigned found = 0;
    for (unsigned candidate = 0; found < 128; ++candidate) {
        char storage[64];
        struct gb_bytes name = tr_key(candidate, storage);
        if ((tray_key_hash(name) & 255) != 255)
            continue;
        CHECK(gb_tray_roster_put(&r, name, tr_service_bytes(name), GB_BYTES_LITERAL(":1.9"),
                                 &ids[found], &old) == 1);
        ++found;
    }
    for (unsigned i = 0; i < 128; ++i) {
        unsigned which = (i * 73) % 128;
        CHECK(gb_tray_roster_id(&r, ids[which], &v) == 1);
        CHECK(gb_tray_roster_key(&r, v.key, &v) == 1 && v.id == ids[which]);
        CHECK(gb_tray_roster_remove(&r, ids[which]) == 1);
    }
    CHECK(!r.count && r.allocation == sizeof(r) + tr_metadata_bytes(r.capacity));
    gb_tray_roster_release(&r);
}

static void run_tray_roster(void)
{
    reset_alloc_faults();
    codec_mode = CODEC_DEFAULT;
    memset(tr_reference, 0, sizeof(tr_reference));
    tr_expected_id = 0;
    tr_rng = 7;
    tr_histories();
    tr_failures_and_aliases();
    tr_long_paths_and_collisions();
    struct gb_tray_roster r;
    CHECK(!gb_tray_roster_init(&r, 1 << 20));
    gb_tray_roster_ids_after(&r, UINT64_C(1) << 48);
    gb_tray_roster_ids_after(&r, 7);
    uint64_t id, old;
    CHECK(gb_tray_roster_put(&r, GB_BYTES_LITERAL("org.example.S/"), 13, GB_BYTES_LITERAL(":1.9"),
                             &id, &old) == 1 &&
          id == (UINT64_C(1) << 48) + 1 && !old);
    gb_tray_roster_release(&r);
}

/* ========================================================================== *
 * 6. tray_state suite (grouped small properties + independent large blocks)  *
 * ========================================================================== */

static constexpr uint16_t TS_TITLE = 1U << GB_TRAY_TITLE;
static constexpr uint16_t TS_ICON = 1U << GB_TRAY_ICON_PIXMAP;
static constexpr uint16_t TS_TIP = 1U << GB_TRAY_TOOLTIP;

static uint8_t ts_payload[] = {'o', 'l', 'd', 'n', 'e', 'w', 255, 11, 22, 33, 255, 44, 55, 66};
static struct gb_bus_packet ts_packet = {
    .bytes = {ts_payload, sizeof(ts_payload)}, .generation = 71, .serial = 29};
static struct gb_tray_pixmap ts_pixmaps[] = {
    {1, 1, {6, 4}, 0, GB_TRAY_ICON, 0, 0},
    {1, 1, {10, 4}, 1, GB_TRAY_ICON, 0, 0},
    {-1, 1, {6, 4}, 0, GB_TRAY_TOOLTIP_ICON, GB_TRAY_PIXMAP_DIMENSIONS, 0}};
static struct gb_tray_item_diagnostic ts_diags[] = {
    {97, 0, GB_TRAY_TOOLTIP, GB_TRAY_BAD_DIMENSIONS, 0}};

static struct gb_tray_properties ts_snapshot(void)
{
    struct gb_tray_properties v = {.present = TS_TITLE | TS_ICON | TS_TIP,
                                   .typed = TS_TITLE | TS_ICON | TS_TIP,
                                   .usable = TS_TITLE | TS_ICON | TS_TIP,
                                   .issues = TS_TIP,
                                   .images = ts_pixmaps,
                                   .image_count = 3,
                                   .diagnostics = ts_diags,
                                   .diagnostic_count = 1};
    v.text[GB_TRAY_TEXT_TITLE] = (struct gb_bus_span){0, 3};
    v.text[GB_TRAY_TEXT_TOOLTIP_ICON] = (struct gb_bus_span){3, 3};
    v.text[GB_TRAY_TEXT_TOOLTIP_TITLE] = (struct gb_bus_span){0, 3};
    v.text[GB_TRAY_TEXT_TOOLTIP_DESCRIPTION] = (struct gb_bus_span){3, 3};
    v.source[GB_TRAY_TITLE] = 24;
    v.source[GB_TRAY_TOOLTIP] = 97;
    v.count[GB_TRAY_ICON] = 2;
    v.first[GB_TRAY_TOOLTIP_ICON] = 2;
    v.count[GB_TRAY_TOOLTIP_ICON] = 1;
    return v;
}

static struct gb_tray_properties ts_title(bool newer)
{
    struct gb_tray_properties v = {.present = TS_TITLE, .typed = TS_TITLE, .usable = TS_TITLE};
    v.text[GB_TRAY_TEXT_TITLE] = (struct gb_bus_span){newer ? 3 : 0, 3};
    return v;
}

static void ts_verify_text(const struct gb_tray_state *s, const char *text)
{
    struct gb_tray_saved_property v;
    CHECK(gb_tray_state_get(s, GB_TRAY_TITLE, &v) == 1 && v.text[0].length == 3 &&
          !memcmp(v.text[0].data, text, 3) && (s->usable & TS_TITLE));
}

static void ts_retained(void)
{
    struct gb_tray_state s;
    CHECK(!gb_tray_state_init(&s, 1 << 20));
    CHECK(gb_tray_state_fetch_begin(&s, 1) == 1);
    struct gb_tray_properties v = ts_snapshot();
    CHECK(gb_tray_state_fetch_finish(&s, 1, &ts_packet, &v) == 1 && !s.dirty && !s.pending);
    ts_verify_text(&s, "old");
    struct gb_tray_saved_property image, tip;
    CHECK(gb_tray_state_get(&s, GB_TRAY_ICON_PIXMAP, &image) == 1 && image.image_count == 2);
    CHECK(gb_tray_state_get(&s, GB_TRAY_TOOLTIP, &tip) == 1 && tip.image_count == 1 &&
          tip.diagnostic_count == 1 && tip.source == 97 && tip.serial == 29 &&
          tip.generation == 71 && tip.images[0].issues == GB_TRAY_PIXMAP_DIMENSIONS);
    for (unsigned i = 0; i < 2; ++i)
        CHECK(
            image.images[i].ordinal == i && image.images[i].pixels.length == 4 &&
            !memcmp(image.storage.data + image.images[i].pixels.offset, ts_payload + 6 + 4 * i, 4));
    CHECK(!memcmp(tip.text[2].data, "new", 3) && tip.diagnostics[0].element == 0);
    v = ts_title(true);
    CHECK(!gb_tray_state_change(&s, &ts_packet, &v));
    ts_verify_text(&s, "new");
    struct gb_tray_saved_property after;
    CHECK(gb_tray_state_get(&s, GB_TRAY_ICON_PIXMAP, &after) == 1 &&
          after.storage.data == image.storage.data);
    uint8_t saved = ts_payload[6];
    ts_payload[6] = 0;
    CHECK(image.storage.data[image.images[0].pixels.offset] == saved);
    ts_payload[6] = saved;
    CHECK(s.allocation <= s.peak && s.peak <= s.budget);
    gb_tray_state_release(&s);
    CHECK(!s.allocation && !s.values[GB_TRAY_TITLE]);
}

static void ts_ordering(void)
{
    struct gb_tray_state s;
    CHECK(!gb_tray_state_init(&s, 1 << 20));
    CHECK(gb_tray_state_fetch_begin(&s, 7) == 1 && gb_tray_state_fetch_begin(&s, 8) == -GB_EBUSY);
    struct gb_tray_properties newer = ts_title(true), old = ts_snapshot();
    CHECK(!gb_tray_state_change(&s, &ts_packet, &newer));
    CHECK(!gb_tray_state_invalidate(&s, TS_ICON));
    CHECK(!gb_tray_state_invalidate(&s, TS_ICON));
    CHECK(!gb_tray_state_fetch_finish(&s, 8, &ts_packet, &old));
    CHECK(gb_tray_state_fetch_finish(&s, 7, &ts_packet, &old) == 1);
    ts_verify_text(&s, "new");
    CHECK(s.dirty == TS_ICON && !(s.present & TS_ICON) && s.invalidated == TS_ICON);
    CHECK(gb_tray_state_fetch_begin(&s, 9) == 1);
    CHECK(!gb_tray_state_fetch_fail(&s, 7) && s.pending == 9);
    CHECK(!gb_tray_state_change(&s, &ts_packet, &newer));
    CHECK(gb_tray_state_fetch_fail(&s, 9) == 1 && s.dirty == (uint16_t)~TS_TITLE);
    CHECK(gb_tray_state_fetch_begin(&s, 10) == 1);
    CHECK(gb_tray_state_fetch_finish(&s, 10, &ts_packet, &old) == 1);
    ts_verify_text(&s, "old");
    CHECK(!s.dirty && s.usable == old.usable);
    CHECK(!gb_tray_state_invalidate(&s, TS_TIP));
    CHECK(!(s.usable & TS_TIP) && (s.invalidated & TS_TIP));
    CHECK(gb_tray_state_fetch_begin(&s, 11) == 1);
    const struct gb_tray_properties empty = {};
    CHECK(gb_tray_state_fetch_finish(&s, 11, &ts_packet, &empty) == 1 && !s.present &&
          s.allocation == sizeof(s));
    gb_tray_state_release(&s);
}

static void ts_atomic_failure_and_grouping(void)
{
    uint8_t large[784] = {};
    memcpy(large, ts_payload, sizeof(ts_payload));
    struct gb_bus_packet large_packet = ts_packet;
    large_packet.bytes = (struct gb_bytes){large, sizeof(large)};
    struct gb_tray_pixmap large_images[3];
    memcpy(large_images, ts_pixmaps, sizeof(large_images));
    for (unsigned i = 0; i < 3; ++i) {
        large_images[i].width = i == 2 ? -1 : 8;
        large_images[i].height = 8;
        large_images[i].pixels = (struct gb_bus_span){16 + 256 * i, 256};
    }
    for (unsigned fail = 1; fail <= 3U; ++fail) {
        struct gb_tray_state s;
        CHECK(!gb_tray_state_init(&s, 1 << 20));
        struct gb_tray_properties old = ts_title(false), next = ts_snapshot();
        next.images = large_images;
        CHECK(!gb_tray_state_change(&s, &ts_packet, &old));
        CHECK(gb_tray_state_fetch_begin(&s, 1) == 1);
        const struct gb_tray_state before = s;
        alloc_fault = fail;
        CHECK(gb_tray_state_fetch_finish(&s, 1, &large_packet, &next) == -GB_ENOMEM);
        CHECK(!alloc_fault && s.allocation == before.allocation && s.pending == 1 &&
              s.revision == before.revision && s.usable == before.usable &&
              !memcmp(s.values, before.values, sizeof(s.values)));
        ts_verify_text(&s, "old");
        CHECK(gb_tray_state_fetch_finish(&s, 1, &large_packet, &next) == 1);
        size_t retained_bytes = s.allocation;
        s.budget = retained_bytes;
        next = ts_title(true);
        CHECK(gb_tray_state_change(&s, &ts_packet, &next) == -GB_ENOSPC &&
              s.allocation == retained_bytes);
        ts_verify_text(&s, "old");
        struct gb_tray_state sizing;
        CHECK(!gb_tray_state_init(&sizing, 1 << 20) &&
              !gb_tray_state_change(&sizing, &ts_packet, &next));
        s.budget += sizing.allocation - sizeof(sizing);
        gb_tray_state_release(&sizing);
        CHECK(!gb_tray_state_change(&s, &ts_packet, &next));
        ts_verify_text(&s, "new");
        gb_tray_state_release(&s);
    }
    /* Verify 128-byte group threshold (32B block+span + 96B text = 128B grouped vs 97B separate) */
    for (uint32_t length = 95; length <= 97; ++length) {
        uint8_t bytes[128];
        memset(bytes, 'x', sizeof(bytes));
        struct gb_bus_packet p = {.bytes = {bytes, sizeof(bytes)}, .generation = 1, .serial = 1};
        struct gb_tray_properties v = {.present = TS_TITLE | (1U << GB_TRAY_ID),
                                       .typed = TS_TITLE | (1U << GB_TRAY_ID),
                                       .usable = TS_TITLE | (1U << GB_TRAY_ID)};
        v.text[GB_TRAY_TEXT_ID] = (struct gb_bus_span){0, 3};
        v.text[GB_TRAY_TEXT_TITLE] = (struct gb_bus_span){4, length};
        struct gb_tray_state s;
        CHECK(!gb_tray_state_init(&s, 1 << 20) && !gb_tray_state_change(&s, &p, &v));
        struct gb_tray_saved_property id_saved, saved;
        CHECK(gb_tray_state_get(&s, GB_TRAY_ID, &id_saved) == 1 &&
              gb_tray_state_get(&s, GB_TRAY_TITLE, &saved) == 1 && saved.text[0].length == length &&
              saved.text[0].data[length - 1] == 'x');
        bool contiguous_group =
            (saved.storage.data == id_saved.storage.data + id_saved.storage.length);
        CHECK(contiguous_group == (length <= 96));
        v.present = v.typed = v.usable = 1U << GB_TRAY_ID;
        CHECK(!gb_tray_state_change(&s, &p, &v));
        struct gb_tray_saved_property after;
        CHECK(gb_tray_state_get(&s, GB_TRAY_TITLE, &after) == 1 &&
              after.storage.data == saved.storage.data);
        gb_tray_state_release(&s);
    }
}

static void run_tray_state(void)
{
    reset_alloc_faults();
    ts_retained();
    ts_ordering();
    ts_atomic_failure_and_grouping();
}

/* ========================================================================== *
 * 7. tray_host suite                                                         *
 * ========================================================================== */

static uint64_t th_retired[4096];
static unsigned th_retired_count;
static struct gb_bytes th_lease;
static uint64_t th_lease_id;

static void th_retire(void *context, uint64_t id)
{
    (void)context;
    CHECK(th_retired_count < 4096);
    th_retired[th_retired_count++] = id;
    if (id == th_lease_id) {
        CHECK(th_lease.length == 13 && !memcmp(th_lease.data, "org.example.A", 13));
        th_lease_id = 0;
        th_lease = (struct gb_bytes){};
    }
}

static uint64_t th_find(const struct gb_tray_host *h, const char *key, bool resolved)
{
    struct gb_tray_roster_cursor c = {};
    struct gb_tray_item_view row;
    int r;
    while ((r = gb_tray_host_next(h, &c, resolved, &row)) == 1)
        if (same(row.key, literal(key)))
            return row.id;
    CHECK(!r);
    return 0;
}

static void th_verify(const struct gb_tray_host *h)
{
    CHECK(h->used <= h->count * 2 && h->allocation <= h->peak && h->peak <= h->budget);
    struct gb_tray_roster_cursor cursor = {};
    struct gb_tray_item_view row;
    uint64_t previous = 0;
    uint32_t seen = 0, ready = 0;
    size_t text = 0;
    while (gb_tray_host_next(h, &cursor, false, &row) == 1) {
        CHECK(row.id > previous);
        previous = row.id;
        ++seen;
        if (row.owner.length) {
            ++ready;
            text += row.key.length + row.owner.length;
        }
    }
    CHECK(seen == h->wanted && ready == h->ready && text == h->text_bytes);
}

static int th_deliver_list(struct gb_tray_host *h, uint64_t generation, uint64_t token,
                           const char *const *strings, uint32_t count,
                           struct gb_tray_host_report *report, bool replacement)
{
    uint8_t bytes[4096];
    struct gb_bus_span spans[32];
    uint32_t at = 0;
    CHECK(count <= 32);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t n = (uint32_t)strlen(strings[i]);
        CHECK(n <= sizeof(bytes) - at);
        memcpy(bytes + at, strings[i], n);
        spans[i] = (struct gb_bus_span){at, n};
        at += n;
    }
    return replacement ? gb_tray_host_replace(h, generation, token, (struct gb_bytes){bytes, at},
                                              spans, count, report)
                       : gb_tray_host_snapshot(h, generation, token, (struct gb_bytes){bytes, at},
                                               spans, count, report);
}

static int th_snapshot(struct gb_tray_host *h, uint64_t generation, uint64_t token,
                       const char *const *strings, uint32_t count,
                       struct gb_tray_host_report *report)
{
    return th_deliver_list(h, generation, token, strings, count, report, false);
}

static void th_histories(void)
{
    struct gb_tray_host h;
    CHECK(!gb_tray_host_init(&h, 1 << 20, th_retire, nullptr));
    CHECK(gb_tray_host_sync(&h, 1, 10) == 1 && h.needs_snapshot);
    CHECK(!gb_tray_host_begin(&h, 17));
    CHECK(gb_tray_host_delta(&h, 1, 10, true, literal("org.example.A/Item")) == 1);
    uint64_t a = th_find(&h, "org.example.A/Item", false);
    CHECK(a && !th_find(&h, "org.example.A/Item", true));
    CHECK(gb_tray_host_bind(&h, a, literal(":1.3")) == 1);
    CHECK(gb_tray_host_delta(&h, 1, 10, false, literal("org.example.B/Item")) == 1);
    CHECK(gb_tray_host_delta(&h, 1, 10, true, literal("org.example.C/Item")) == 1);
    uint64_t c = th_find(&h, "org.example.C/Item", false);
    CHECK(gb_tray_host_bind(&h, c, literal(":1.4")) == 1);
    const char *keys[] = {"org.example.A/Item", "org.example.B/Item", "org.example.D/Item",
                          "invalid", "org.example.A/Item"};
    struct gb_tray_host_report report = {};
    CHECK(th_snapshot(&h, 1, 17, keys, 5, &report) == 1 && report.accepted == 3 &&
          report.duplicates == 1 && report.invalid == 1 && report.first_invalid == 3);
    CHECK(h.wanted == 3 && h.ready == 2 && th_find(&h, keys[0], true) == a &&
          !th_find(&h, keys[1], false) && th_find(&h, "org.example.C/Item", true) == c);
    th_verify(&h);
    CHECK(!gb_tray_host_begin(&h, 18));
    struct gb_tray_item_view row;
    CHECK(gb_tray_host_id(&h, a, true, &row) == 1);
    th_lease_id = a;
    th_lease = row.service;
    CHECK(gb_tray_host_delta(&h, 1, 10, false, literal(keys[0])) == 1 && !th_lease_id);
    CHECK(gb_tray_host_delta(&h, 1, 10, true, literal(keys[0])) == 1);
    uint64_t next = th_find(&h, keys[0], false);
    CHECK(next > a && !gb_tray_host_bind(&h, a, literal(":1.3")) &&
          gb_tray_host_bind(&h, next, literal(":1.5")) == 1);
    CHECK(th_snapshot(&h, 1, 18, keys, 1, &report) == 1 && h.wanted == 1 && h.ready == 1 &&
          th_find(&h, keys[0], true) == next && th_retired_count == 3);
    CHECK(!th_snapshot(&h, 1, 17, keys, 5, &report));
    CHECK(!gb_tray_host_delta(&h, 1, 9, false, literal(keys[0])));
    CHECK(gb_tray_host_sync(&h, 2, 20) == 1 && h.wanted == 0 && th_retired_count == 4);
    CHECK(!gb_tray_host_begin(&h, 17) && !th_snapshot(&h, 1, 17, keys, 5, &report));
    CHECK(th_snapshot(&h, 2, 17, keys, 1, &report) == 1 && th_find(&h, keys[0], false) > next);
    th_verify(&h);
    gb_tray_host_release(&h);
}

static void th_tombstone_reactivation(void)
{
    struct gb_tray_host h;
    CHECK(!gb_tray_host_init(&h, 1 << 20, nullptr, nullptr));
    CHECK(gb_tray_host_sync(&h, 1, 1) == 1 && !gb_tray_host_begin(&h, 1));
    const char *key = "org.example.A/Item";
    uint64_t previous = 0;
    for (unsigned i = 0; i < 500; ++i) {
        CHECK(gb_tray_host_delta(&h, 1, 1, false, literal(key)) == 1);
        CHECK(gb_tray_host_delta(&h, 1, 1, true, literal(key)) == 1);
        uint64_t id = th_find(&h, key, false);
        CHECK(id > previous);
        previous = id;
        th_verify(&h);
    }
    CHECK(gb_tray_host_abort(&h, 1, 1) == 1 && th_find(&h, key, false) == previous);
    gb_tray_host_release(&h);
}

static void th_failures(void)
{
    bool reached_success = false;
    for (unsigned fail = 1; fail <= 12 && !reached_success; ++fail) {
        struct gb_tray_host h;
        CHECK(!gb_tray_host_init(&h, 1 << 20, th_retire, nullptr));
        CHECK(gb_tray_host_sync(&h, 1, 1) == 1);
        CHECK(gb_tray_host_delta(&h, 1, 1, true, literal("org.example.A/Item")) == 1);
        CHECK(gb_tray_host_delta(&h, 1, 1, true, literal("org.example.B/Item")) == 1);
        CHECK(!gb_tray_host_begin(&h, 8));
        CHECK(gb_tray_host_delta(&h, 1, 1, false, literal("org.example.A/Item")) == 1);
        uint64_t b = th_find(&h, "org.example.B/Item", false), revision = h.revision,
                 next_id = h.next_id;
        uint32_t used = h.used, capacity = h.capacity;
        size_t allocation = h.allocation;
        unsigned retired_before = th_retired_count;
        struct gb_tray_roster_cursor cursor = {};
        struct gb_tray_item_view row;
        CHECK(gb_tray_host_next(&h, &cursor, false, &row) == 1 && row.id == b);
        const char *keys[] = {"org.example.C/Item", "org.example.D/Item", "org.example.E/Item"};
        struct gb_tray_host_report report = {.accepted = 99};
        alloc_fault = fail;
        alloc_calls = 0;
        int r = th_snapshot(&h, 1, 8, keys, 3, &report);
        unsigned attempts = alloc_calls;
        alloc_fault = 0;
        if (r == -GB_ENOMEM) {
            CHECK(attempts == fail && h.snapshot == 8 && h.revision == revision &&
                  h.next_id == next_id && h.used == used && h.wanted == 1 &&
                  h.capacity == capacity && h.allocation == allocation &&
                  th_find(&h, "org.example.B/Item", false) == b &&
                  th_retired_count == retired_before && report.accepted == 99 &&
                  !gb_tray_host_next(&h, &cursor, false, &row));
        } else {
            CHECK(r == 1 && fail > attempts && attempts >= 4 && h.wanted == 3);
            reached_success = true;
        }
        th_verify(&h);
        gb_tray_host_release(&h);
    }
    CHECK(reached_success);
    struct gb_tray_host h;
    CHECK(!gb_tray_host_init(&h, 1 << 20, nullptr, nullptr));
    CHECK(gb_tray_host_sync(&h, 1, 1) == 1 &&
          gb_tray_host_delta(&h, 1, 1, true, literal("org.example.A/Item")) == 1 &&
          !gb_tray_host_begin(&h, 1));
    uint64_t a = th_find(&h, "org.example.A/Item", false);
    h.budget = h.allocation;
    CHECK(gb_tray_host_delta(&h, 1, 1, false, literal("org.example.New/Item")) == -GB_ENOSPC &&
          !h.snapshot && h.needs_snapshot && th_find(&h, "org.example.A/Item", false) == a);
    struct gb_tray_host_report report;
    const char *old[] = {"org.example.New/Item"};
    CHECK(!th_snapshot(&h, 1, 1, old, 1, &report));
    h.budget = 1 << 20;
    th_verify(&h);
    gb_tray_host_release(&h);
}

static void th_owner_authority(void)
{
    struct gb_tray_host h;
    CHECK(!gb_tray_host_init(&h, 1 << 20, nullptr, nullptr));
    CHECK(gb_tray_host_sync(&h, 1, 1) == 1);
    const char *keys[] = {"org.example.A/Item", "org.example.B/Custom", "org.example.C/Item",
                          "org.example.D/Item"};
    uint64_t ids[4];
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(gb_tray_host_delta(&h, 1, 1, true, literal(keys[i])) == 1);
        ids[i] = th_find(&h, keys[i], false);
        if (i != 2)
            CHECK(gb_tray_host_bind(&h, ids[i], literal(i == 3 ? ":1.2" : ":1.1")) == 1);
    }
    CHECK(!gb_tray_host_owner_lost(&h, literal("org.example.A"), literal(":1.2")) && h.wanted == 4);
    CHECK(gb_tray_host_bind(&h, ids[3], literal(":1.1")) == -GB_ESTALE);
    CHECK(gb_tray_host_owner_lost(&h, literal("org.example.C"), literal(":1.7")) == 1 &&
          h.wanted == 3);
    CHECK(gb_tray_host_owner_lost(&h, literal(":1.1"), literal(":1.1")) == 1 && h.wanted == 1 &&
          th_find(&h, keys[3], true) == ids[3]);
    CHECK(!gb_tray_host_bind(&h, ids[0], literal(":1.2")));
    th_verify(&h);
    gb_tray_host_release(&h);
}

static void th_replacement(void)
{
    struct gb_tray_host h;
    CHECK(!gb_tray_host_init(&h, 1 << 20, nullptr, nullptr));
    CHECK(gb_tray_host_sync(&h, 1, 1) == 1);
    const char *keys[] = {"org.example.A/Item", "org.example.B/Item"};
    for (unsigned i = 0; i < 2; ++i)
        CHECK(gb_tray_host_delta(&h, 1, 1, true, literal(keys[i])) == 1);
    uint64_t a = th_find(&h, keys[0], false), b = th_find(&h, keys[1], false);
    CHECK(gb_tray_host_bind(&h, b, literal(":1.2")) == 1);
    CHECK(!gb_tray_host_begin(&h, 9));
    CHECK(gb_tray_host_delta(&h, 1, 1, false, literal(keys[0])) == 1 &&
          gb_tray_host_delta(&h, 1, 1, true, literal("org.example.C/Item")) == 1);
    gb_tray_host_ids_after(&h, UINT64_C(1) << 48);
    gb_tray_host_ids_after(&h, 1);
    struct gb_tray_host_report report;
    CHECK(th_deliver_list(&h, 1, 1, keys, 2, &report, true) == 1 && h.wanted == 2 && h.ready == 1 &&
          !h.snapshot && !h.needs_snapshot && th_find(&h, keys[0], false) > (UINT64_C(1) << 48) &&
          th_find(&h, keys[1], true) == b && !gb_tray_host_bind(&h, a, literal(":1.9")));
    const char *other[] = {"org.example.New/Item"};
    CHECK(!th_snapshot(&h, 1, 9, other, 1, &report));
    CHECK(!gb_tray_host_begin(&h, 10));
    report.accepted = 99;
    alloc_fault = 1;
    CHECK(th_deliver_list(&h, 1, 1, other, 1, &report, true) == -GB_ENOMEM && !h.snapshot &&
          h.needs_snapshot && h.wanted == 2 && h.ready == 1 && report.accepted == 99);
    CHECK(!alloc_fault && !th_snapshot(&h, 1, 10, other, 1, &report));
    CHECK(!gb_tray_host_begin(&h, 11));
    CHECK(!th_deliver_list(&h, 1, 2, other, 1, &report, true) && h.snapshot == 11);
    CHECK(th_deliver_list(&h, 1, 1, nullptr, 0, &report, true) == 1 && !h.count && !h.wanted &&
          !h.ready && !h.text_bytes && !h.needs_snapshot);
    th_verify(&h);
    gb_tray_host_release(&h);
}

static void th_owner_storage(void)
{
    struct gb_tray_host h;
    CHECK(!gb_tray_host_init(&h, 1 << 20, nullptr, nullptr));
    CHECK(gb_tray_host_sync(&h, 1, 1) == 1);
    CHECK(gb_tray_host_delta(&h, 1, 1, true, literal(":1.77/Custom")) == 1);
    uint64_t uniq = th_find(&h, ":1.77/Custom", false);
    size_t before = h.allocation;
    alloc_fault = 1;
    CHECK(gb_tray_host_bind(&h, uniq, literal(":1.78")) == -GB_ESTALE &&
          gb_tray_host_bind(&h, uniq, literal(":1.77")) == 1 && alloc_fault == 1 &&
          h.allocation == before);
    alloc_fault = 0;
    struct gb_tray_item_view v;
    CHECK(gb_tray_host_id(&h, uniq, true, &v) == 1 && v.owner.data == v.service.data &&
          same(v.owner, literal(":1.77")));
    CHECK(gb_tray_host_delta(&h, 1, 1, true, literal("org.example.A/Item")) == 1);
    uint64_t a = th_find(&h, "org.example.A/Item", false);
    CHECK(gb_tray_host_bind(&h, a, literal(":1.123456")) == 1 && !gb_tray_host_begin(&h, 1));
    CHECK(gb_tray_host_remove(&h, a) == 1);
    before = h.allocation;
    alloc_fault = 1;
    CHECK(gb_tray_host_delta(&h, 1, 1, true, literal("org.example.A/Item")) == 1 &&
          alloc_fault == 1);
    uint64_t next = th_find(&h, "org.example.A/Item", false);
    CHECK(next > a && gb_tray_host_bind(&h, next, literal(":1.4")) == 1 && alloc_fault == 1 &&
          h.allocation == before);
    alloc_fault = 0;
    CHECK(gb_tray_host_id(&h, next, true, &v) == 1 && same(v.owner, literal(":1.4")));
    CHECK(gb_tray_host_remove(&h, next) == 1 &&
          gb_tray_host_delta(&h, 1, 1, true, literal("org.example.A/Item")) == 1);
    next = th_find(&h, "org.example.A/Item", false);
    before = h.allocation;
    alloc_fault = 1;
    CHECK(gb_tray_host_bind(&h, next, literal(":1.123456789012345")) == -GB_ENOMEM &&
          h.allocation == before && !th_find(&h, "org.example.A/Item", true));
    CHECK(!alloc_fault && gb_tray_host_bind(&h, next, literal(":1.123456789012345")) == 1);
    th_verify(&h);
    CHECK(gb_tray_host_sync(&h, 1, 2) == 1 && h.allocation == sizeof(h) && !h.capacity);
    gb_tray_host_release(&h);
}

static void th_damaged_snapshot(void)
{
    struct gb_tray_host h;
    CHECK(!gb_tray_host_init(&h, 1 << 20, nullptr, nullptr));
    CHECK(gb_tray_host_sync(&h, 1, 1) == 1);
    const char *a = "org.example.A/Item", *b = "org.example.B/Item";
    CHECK(gb_tray_host_delta(&h, 1, 1, true, literal(a)) == 1 &&
          gb_tray_host_delta(&h, 1, 1, true, literal(b)) == 1);
    uint64_t aid = th_find(&h, a, false), bid = th_find(&h, b, false);
    CHECK(gb_tray_host_bind(&h, aid, literal(":1.1")) == 1 &&
          gb_tray_host_bind(&h, bid, literal(":1.2")) == 1 && !gb_tray_host_begin(&h, 1));
    const char *damaged[] = {"bad key", "org.example.New/Item"};
    struct gb_tray_host_report report;
    CHECK(th_snapshot(&h, 1, 1, damaged, 2, &report) == 1 && report.invalid == 1 &&
          report.first_invalid == 0 && h.needs_snapshot && h.wanted == 3 && h.ready == 2 &&
          th_find(&h, a, true) == aid && th_find(&h, b, true) == bid);
    struct gb_tray_item_view target;
    CHECK(!gb_tray_host_action_id(&h, aid, &target) && !gb_tray_host_action_id(&h, bid, &target));
    CHECK(!gb_tray_host_delta(&h, 1, 1, true, literal(b)) &&
          gb_tray_host_action_id(&h, bid, &target) == 1 && target.id == bid &&
          !gb_tray_host_action_id(&h, aid, &target));
    CHECK(!gb_tray_host_begin(&h, 2) && gb_tray_host_remove(&h, aid) == 1);
    const char *with_removed[] = {a, "bad key", b};
    CHECK(th_snapshot(&h, 1, 2, with_removed, 3, &report) == 1 && h.needs_snapshot &&
          !th_find(&h, a, false) && th_find(&h, b, true) == bid && h.wanted == 2);
    CHECK(th_deliver_list(&h, 1, 1, &b, 1, &report, true) == 1 && !h.needs_snapshot &&
          h.wanted == 1 && h.ready == 1 && th_find(&h, b, true) == bid);
    CHECK(gb_tray_host_action_id(&h, bid, &target) == 1 && !gb_tray_host_begin(&h, 3));
    gb_tray_host_invalidate(&h);
    CHECK(!gb_tray_host_action_id(&h, bid, &target));
    CHECK(th_snapshot(&h, 1, 3, &b, 1, &report) == 1 && h.needs_snapshot && !h.snapshot &&
          !gb_tray_host_action_id(&h, bid, &target));
    CHECK(!gb_tray_host_begin(&h, 4));
    gb_tray_host_invalidate(&h);
    CHECK(!gb_tray_host_delta(&h, 1, 1, true, literal(b)) &&
          gb_tray_host_action_id(&h, bid, &target) == 1 &&
          th_snapshot(&h, 1, 4, &a, 1, &report) == 1 &&
          gb_tray_host_action_id(&h, bid, &target) == 1 && !th_find(&h, a, false));
    th_verify(&h);
    gb_tray_host_release(&h);
}

static void th_sparse_rollback(void)
{
    for (unsigned failure = 1; failure < 5; ++failure) {
        struct gb_tray_host h;
        CHECK(!gb_tray_host_init(&h, 1 << 20, nullptr, nullptr));
        CHECK(gb_tray_host_sync(&h, 1, 1) == 1);
        const char *keys[] = {"org.example.A/Item", "org.example.B/Item", "org.example.C/Item"};
        for (unsigned i = 0; i < 3; ++i)
            CHECK(gb_tray_host_delta(&h, 1, 1, true, literal(keys[i])) == 1);
        CHECK(gb_tray_host_remove(&h, th_find(&h, keys[1], false)) == 1 &&
              gb_tray_host_remove(&h, th_find(&h, keys[2], false)) == 1);
        uint64_t a = th_find(&h, keys[0], false), revision = h.revision;
        size_t before = h.allocation;
        CHECK(!gb_tray_host_begin(&h, 8));
        struct gb_tray_host_report report;
        alloc_fault = failure;
        int r = th_snapshot(&h, 1, 8, keys, 3, &report);
        alloc_fault = 0;
        if (r == -GB_ENOMEM)
            CHECK(h.wanted == 1 && h.revision == revision && h.allocation == before &&
                  h.snapshot == 8 && th_find(&h, keys[0], false) == a);
        else
            CHECK(r == 1 && h.wanted == 3);
        th_verify(&h);
        gb_tray_host_release(&h);
    }
}

static void th_boundaries_and_collisions(void)
{
    struct gb_tray_host h;
    CHECK(!gb_tray_host_init(&h, 4 << 20, nullptr, nullptr));
    CHECK(gb_tray_host_sync(&h, 1, 1) == 1);
    uint32_t length = 1 << 20;
    uint8_t *bytes = __real_malloc(length);
    CHECK(bytes);
    memset(bytes, 'x', length);
    memcpy(bytes, "org.example.S/", 14);
    CHECK(gb_tray_host_delta(&h, 1, 1, true, (struct gb_bytes){bytes, length}) == 1);
    __real_free(bytes);
    struct gb_tray_item_view v;
    uint64_t id = h.next_id;
    CHECK(gb_tray_host_id(&h, id, false, &v) == 1 && v.path.length == length - 13 &&
          gb_tray_host_bind(&h, id, literal(":1.9")) == 1 && gb_tray_host_remove(&h, id) == 1);
    uint64_t ids[128];
    unsigned found = 0;
    for (unsigned candidate = 0; found < 128; ++candidate) {
        char key[96];
        int n = snprintf(key, sizeof(key), "org.example.S/Item_%u", candidate);
        CHECK(n > 0 && (size_t)n < sizeof(key));
        struct gb_bytes k = {(const uint8_t *)key, (uint32_t)n};
        if ((tray_key_hash(k) & 255) != 255)
            continue;
        CHECK(gb_tray_host_delta(&h, 1, 1, true, k) == 1);
        ids[found++] = h.next_id;
    }
    for (unsigned i = 0; i < 128; ++i) {
        unsigned at = (i * 73) % 128;
        CHECK(gb_tray_host_id(&h, ids[at], false, &v) == 1 &&
              gb_tray_host_remove(&h, ids[at]) == 1);
        th_verify(&h);
    }
    gb_tray_host_ids_after(&h, UINT64_MAX);
    CHECK(gb_tray_host_delta(&h, 1, 1, true, literal("org.example.New/Item")) == -GB_EOVERFLOW);
    CHECK(!gb_tray_host_begin(&h, 7));
    struct gb_tray_host_report report = {.accepted = 99};
    const char *keys[] = {"org.example.New/Item"};
    CHECK(th_snapshot(&h, 1, 7, keys, 1, &report) == -GB_EOVERFLOW && h.snapshot == 7 &&
          !h.wanted && report.accepted == 99);
    CHECK(gb_tray_host_abort(&h, 1, 7) == 1);
    h.revision = UINT64_MAX;
    CHECK(gb_tray_host_sync(&h, 2, 1) == -GB_EOVERFLOW);
    gb_tray_host_release(&h);
}

static void run_tray_host(void)
{
    reset_alloc_faults();
    codec_mode = CODEC_DEFAULT;
    th_retired_count = 0;
    th_lease = (struct gb_bytes){};
    th_lease_id = 0;
    th_histories();
    th_tombstone_reactivation();
    th_failures();
    th_owner_authority();
    th_replacement();
    th_owner_storage();
    th_damaged_snapshot();
    th_sparse_rollback();
    th_boundaries_and_collisions();
}

/* ========================================================================== *
 * 8. tray_items suite                                                        *
 * ========================================================================== */

static unsigned ti_cancels;
static uint32_t ti_canceled;

static void ti_cancel(void *context, uint64_t generation, uint32_t serial)
{
    (void)context;
    CHECK(generation == 9);
    ++ti_cancels;
    ti_canceled = serial;
}

static const uint8_t ti_bytes[] = "oldnewabcdefghijklmnopqrstuvwxyz";
static const struct gb_bus_packet ti_packet = {
    .bytes = {ti_bytes, sizeof(ti_bytes) - 1}, .generation = 9, .serial = 1};

static struct gb_tray_properties ti_title(bool newer)
{
    struct gb_tray_properties v = {.present = 1U << GB_TRAY_TITLE,
                                   .typed = 1U << GB_TRAY_TITLE,
                                   .usable = 1U << GB_TRAY_TITLE};
    v.text[GB_TRAY_TEXT_TITLE] = (struct gb_bus_span){newer ? 3 : 0, 3};
    return v;
}

static void ti_verify(const struct gb_tray_items *s)
{
    uint32_t count = 0, queued = 0;
    for (uint32_t n = 0; n < s->capacity; ++n) {
        const struct gb_tray_item *i = &s->items[n];
        if (!i->id)
            continue;
        ++count;
        uint32_t found = UINT32_MAX;
        CHECK(gb_tray_items_find(s, i->id, &found) == 1 && found == n);
        if (!i->state.pending && i->state.dirty) {
            ++queued;
            CHECK(i->waiting.heap < s->heap_count && s->heap[i->waiting.heap] == n &&
                  s->deadlines[i->waiting.heap] == i->retry);
        } else if (!i->state.pending) {
            CHECK(i->waiting.heap == UINT32_MAX);
        }
    }
    for (uint32_t i = 1; i < s->heap_count; ++i)
        CHECK(s->deadlines[(i - 1) / 4] <= s->deadlines[i]);
    CHECK(count == s->count && queued == s->heap_count && s->allocation <= s->peak &&
          s->peak <= s->budget);
}

static void ti_lifecycle(void)
{
    struct gb_tray_items s;
    CHECK(!gb_tray_items_init(&s, 1 << 20, 1 << 20, ti_cancel, nullptr));
    uint32_t a, b, due;
    CHECK(gb_tray_items_add(&s, 1, 9, &a) == 1 && gb_tray_items_add(&s, 2, 9, &b) == 1);
    CHECK(gb_tray_items_due(&s, 0, &due) == 1 && due == a);
    CHECK(gb_tray_items_begin(&s, a, 71, 100) == 1);
    struct gb_bus_message m = {.data = __real_malloc(128), .length = 100, .capacity = 128};
    CHECK(m.data && !gb_tray_items_message(&s, a, &m) && !m.data);
    ti_verify(&s);
    gb_tray_items_sent(&s, a);
    struct gb_tray_properties old = ti_title(false), next = ti_title(true);
    CHECK(!gb_tray_items_change(&s, a, &ti_packet, &next));
    CHECK(gb_tray_items_finish(&s, a, 71, &ti_packet, &old) == 1 && ti_canceled == 71);
    struct gb_tray_saved_property saved;
    CHECK(gb_tray_state_get(&s.items[a].state, GB_TRAY_TITLE, &saved) == 1 &&
          !memcmp(saved.text[0].data, "new", 3));
    CHECK(!s.items[a].state.dirty && gb_tray_items_due(&s, 0, &due) == 1 && due == b);
    CHECK(gb_tray_items_begin(&s, b, 72, 100) == 1 &&
          gb_tray_items_fail(&s, b, 72, -GB_EIO, 50) == 1 && ti_canceled == 72);
    CHECK(!gb_tray_items_due(&s, 49, &due) && gb_tray_items_due(&s, 50, &due) == 1 && due == b);
    CHECK(gb_tray_items_begin(&s, b, 73, 100) == 1);
    CHECK(!gb_tray_items_finish(&s, b, 72, &ti_packet, &old));
    CHECK(gb_tray_items_remove(&s, 2) == 1 && ti_canceled == 73 && !gb_tray_items_at(&s, b));
    CHECK(gb_tray_items_add(&s, 3, 9, &due) == 1 && due == b);
    CHECK(!gb_tray_items_find(&s, 2, &due));
    ti_verify(&s);
    gb_tray_items_release(&s);
}

static void ti_shared_budget(void)
{
    struct gb_tray_items s;
    CHECK(!gb_tray_items_init(&s, 1 << 20, 1 << 20, ti_cancel, nullptr));
    uint32_t a, b;
    CHECK(gb_tray_items_add(&s, 1, 9, &a) == 1 && gb_tray_items_add(&s, 2, 9, &b) == 1);
    struct gb_tray_properties v = ti_title(false);
    size_t base = s.allocation;
    CHECK(!gb_tray_items_change(&s, a, &ti_packet, &v));
    size_t payload = s.allocation - base;
    s.budget = s.allocation + payload - 1;
    s.peak = s.allocation;
    CHECK(gb_tray_items_change(&s, b, &ti_packet, &v) == -GB_ENOSPC && !s.items[b].state.present &&
          s.items[a].state.usable == (1U << GB_TRAY_TITLE));
    ++s.budget;
    CHECK(!gb_tray_items_change(&s, b, &ti_packet, &v));
    size_t retained = s.allocation;
    v = ti_title(true);
    CHECK(gb_tray_items_change(&s, a, &ti_packet, &v) == -GB_ENOSPC && s.allocation == retained);
    s.budget += payload;
    alloc_fault = 1;
    CHECK(gb_tray_items_change(&s, a, &ti_packet, &v) == -GB_ENOMEM && !alloc_fault);
    CHECK(!gb_tray_items_change(&s, a, &ti_packet, &v));
    ti_verify(&s);
    gb_tray_items_clear(&s);
    CHECK(s.allocation == sizeof(s) && !s.capacity && !s.count && !s.heap_count);
    gb_tray_items_release(&s);
}

static void ti_growth_and_deadlines(void)
{
    struct gb_tray_items s;
    CHECK(!gb_tray_items_init(&s, 1 << 20, 1 << 20, ti_cancel, nullptr));
    for (uint32_t n = 1; n <= 257; ++n) {
        uint32_t slot;
        CHECK(gb_tray_items_add(&s, n, 9, &slot) == 1);
        CHECK(gb_tray_items_begin(&s, slot, n, 1000) == 1);
        CHECK(gb_tray_items_fail(&s, slot, n, -GB_EIO, 10 + (n * 73) % 257) == 1);
    }
    for (uint32_t n = 1; n <= 257; n += 3)
        CHECK(gb_tray_items_remove(&s, n) == 1);
    ti_verify(&s);
    uint64_t previous = 0;
    while (s.count) {
        uint64_t deadline = gb_tray_items_deadline(&s);
        uint32_t slot;
        CHECK(deadline >= previous && gb_tray_items_due(&s, deadline, &slot) == 1);
        previous = deadline;
        CHECK(gb_tray_items_remove(&s, s.items[slot].id) == 1);
        ti_verify(&s);
    }
    gb_tray_items_release(&s);
}

static void run_tray_items(void)
{
    reset_alloc_faults();
    codec_mode = CODEC_DEFAULT;
    ti_cancels = 0;
    ti_canceled = 0;
    ti_lifecycle();
    ti_shared_budget();
    ti_growth_and_deadlines();
}

/* ========================================================================== *
 * 9. tray_icons + tray_config suite                                          *
 * ========================================================================== */

static void ic_complete(void)
{
    CHECK(ic_ack.operation && !icon_result(nullptr, mock_monotonic_value));
    ic_ack = (struct gb_module_image_result){};
}

static void ic_drive(enum gb_image_command cmd)
{
    CHECK(!icon_drive(mock_monotonic_value, true) && ic_ack.operation &&
          ic_ack.image.command == cmd && !client.icons.picture.storage &&
          !client.icons.encoder.current.pixels);
}

static void ic_change(uint32_t slot, enum gb_tray_icon_family role, uint8_t value, bool gap)
{
    uint8_t bytes[] = {0x80, value, 33, 55, 0xff, 4, value, 8};
    struct gb_bus_packet packet = {.bytes = {bytes, sizeof(bytes)}, .serial = 7, .generation = 9};
    uint16_t mask = (uint16_t)(1u << gb_tray_picture_field(role));
    struct gb_tray_pixmap entries[3] = {{.issues = GB_TRAY_PIXMAP_DIMENSIONS}};
    entries[1] = (struct gb_tray_pixmap){1, 1, {0, 4}, 4, role, 0, 0};
    entries[2] = (struct gb_tray_pixmap){1, 1, {4, 4}, 8, role, 0, 0};
    struct gb_tray_properties properties = {.present = mask,
                                            .typed = mask,
                                            .usable = mask,
                                            .images = entries + !gap,
                                            .image_count = gap ? 3u : 2u};
    properties.count[role] = properties.image_count;
    CHECK(!gb_tray_items_change(&client.items, slot, &packet, &properties));
}

static void ic_change_named_and_pixmap(uint32_t slot, const char *icon_name, uint8_t value)
{
    uint8_t bytes[128] = {0x80, value, 33, 55, 0xff, 4, value, 8};
    uint32_t nlen = icon_name ? (uint32_t)strlen(icon_name) : 0;
    CHECK(8u + nlen <= sizeof(bytes));
    if (nlen)
        memcpy(bytes + 8, icon_name, nlen);
    struct gb_bus_packet packet = {.bytes = {bytes, 8u + nlen}, .serial = 7, .generation = 9};
    uint16_t pmask = (uint16_t)(1u << GB_TRAY_ICON_PIXMAP);
    uint16_t nmask = nlen ? (uint16_t)(1u << GB_TRAY_ICON_NAME) : 0;
    struct gb_tray_pixmap entries[2] = {{1, 1, {0, 4}, 4, GB_TRAY_ICON, 0, 0},
                                        {1, 1, {4, 4}, 8, GB_TRAY_ICON, 0, 0}};
    struct gb_tray_properties properties = {.present = (uint16_t)(pmask | nmask),
                                            .typed = (uint16_t)(pmask | nmask),
                                            .usable = (uint16_t)(pmask | nmask),
                                            .images = entries,
                                            .image_count = 2u};
    properties.count[GB_TRAY_ICON] = 2u;
    if (nlen)
        properties.text[GB_TRAY_TEXT_ICON] = (struct gb_bus_span){8u, nlen};
    CHECK(!gb_tray_items_change(&client.items, slot, &packet, &properties));
}

static void ic_finish(uint8_t value)
{
    while (ic_length < ic_total) {
        ic_drive(GB_IMAGE_APPEND);
        ic_complete();
    }
    ic_drive(GB_IMAGE_FINISH);
    struct gb_pixel_family family;
    CHECK(!gb_pixels_open(&family, ic_wire, ic_length, nullptr) && family.count == 2 &&
          family.order == GB_PIXELS_ARGB8);
    for (uint32_t i = 0; i < 2; ++i) {
        struct gb_pixel_representation rep;
        CHECK(!gb_pixels_at(&family, i, &rep) && rep.ordinal == (i ? 8u : 4u) && rep.width == 1 &&
              rep.height == 1 && rep.pixels[i ? 2 : 1] == value);
    }
}

static void run_tray_icons(void)
{
    reset_alloc_faults();
    codec_mode = CODEC_DEFAULT;
    sdk_clock_mode = SDK_CLOCK_FIXED;
    mock_monotonic_value = 10;
    mock_credits = 1;
    mock_available = 512;
    ic_ack = (struct gb_module_image_result){};
    ic_begun = ic_dropped = ic_length = 0;
    ic_resource = 100;
    ic_total = 0;
    client = (typeof(client)){};

    CHECK(!gb_tray_items_init(&client.items, 1 << 20, 1 << 16, nullptr, nullptr));
    client.items.images = icon_changes;
    client.icons.grant = (struct gb_module_grant){17, 19, 1, GB_CAP_IMAGE};
    client.icons.limit = 4096;
    client.icons.retry_at = UINT64_MAX;
    client.options.byte_work = 5;
    client.options.work = 1;
    client.options.retry = 10;
    uint32_t slot, other;
    CHECK(gb_tray_items_add(&client.items, 3, 9, &slot) == 1);
    ic_change(slot, GB_TRAY_ICON, 11, true);
    mock_credits = 0;
    CHECK(icon_drive(mock_monotonic_value, true) == 2 && !ic_ack.operation);
    mock_credits = 1;
    mock_available = 60;
    CHECK(icon_drive(mock_monotonic_value, true) == 1 && !ic_ack.operation);
    mock_available = 512;
    ic_drive(GB_IMAGE_BEGIN);
    ic_complete();
    while (ic_length < 67) {
        ic_drive(GB_IMAGE_APPEND);
        ic_complete();
        ic_change(slot, GB_TRAY_ICON, 11, ic_length % 2 != 0);
    }
    CHECK(gb_tray_items_add(&client.items, 5, 9, &other) == 1);
    ic_finish(11);
    ic_complete();
    CHECK(ic_begun == 1 && client.icons.count == 1 && client.icons.handles[0] == 101);
    ic_change(slot, GB_TRAY_ICON, 11, true);
    CHECK(!icon_drive(mock_monotonic_value, true) && !ic_ack.operation);
    for (unsigned phase = 0; phase < 3; ++phase) {
        uint8_t old = (uint8_t)(20 + 2 * phase), next = old + 1;
        ic_change(other, GB_TRAY_ATTENTION, old, false);
        ic_drive(GB_IMAGE_BEGIN);
        uint64_t retired = ic_ack.image.resource;
        if (phase) {
            ic_complete();
            if (phase == 1)
                ic_drive(GB_IMAGE_APPEND);
            else
                ic_finish(old);
        }
        ic_change(other, GB_TRAY_ATTENTION, next, true);
        ic_complete();
        CHECK(client.icons.count == 1 && icon_drive(mock_monotonic_value, false) == 1 &&
              !ic_ack.operation);
        ic_drive(GB_IMAGE_DROP);
        CHECK(ic_ack.image.resource == retired);
        ic_complete();
        ic_drive(GB_IMAGE_BEGIN);
        ic_complete();
        ic_finish(next);
        ic_complete();
        CHECK(client.icons.count == 2 && client.icons.handles[0] == 101);
        CHECK(!gb_tray_items_invalidate(&client.items, other, 1u << GB_TRAY_ATTENTION_PIXMAP));
        ic_drive(GB_IMAGE_DROP);
        ic_complete();
    }
    ic_change(other, GB_TRAY_TOOLTIP_ICON, 47, false);
    ic_drive(GB_IMAGE_BEGIN);
    ic_complete();
    ic_finish(47);
    uint32_t replacement;
    CHECK(gb_tray_items_remove(&client.items, 5) == 1 &&
          gb_tray_items_add(&client.items, 7, 9, &replacement) == 1 && replacement == other);
    ic_change(replacement, GB_TRAY_TOOLTIP_ICON, 99, false);
    ic_complete();
    ic_drive(GB_IMAGE_DROP);
    ic_complete();
    ic_drive(GB_IMAGE_BEGIN);
    ic_complete();
    ic_finish(99);
    ic_complete();
    CHECK(client.icons.count == 2 &&
          client.icons.members[1] == client.items.items[replacement].icons[3]);
    client.icons.limit = client.icons.allocation;
    ic_change(replacement, GB_TRAY_OVERLAY, 27, false);
    CHECK(client.items.items[replacement].image_error == -GB_ENOSPC &&
          client.items.items[replacement].image_retry == 2 && client.icons.retry_at == 20 &&
          !icon_retries(19));
    CHECK(gb_tray_items_remove(&client.items, 3) == 1 && client.icons.count == 1 &&
          client.items.items[replacement].icons[3]->catalog == 0);
    ic_drive(GB_IMAGE_DROP);
    ic_complete();
    mock_monotonic_value = 20;
    while (icon_retries(mock_monotonic_value)) {
    }
    ic_drive(GB_IMAGE_BEGIN);
    ic_complete();
    ic_finish(27);
    ic_complete();
    CHECK(!client.items.items[replacement].image_error && client.icons.count == 2);

    client.icons.limit = 4096;
    uint32_t dual;
    CHECK(gb_tray_items_add(&client.items, 11, 9, &dual) == 1);
    ic_change_named_and_pixmap(dual, "theme-svg-app", 61);
    ic_drive(GB_IMAGE_BEGIN_ENCODED);
    ic_complete();
    while (ic_length < ic_total) {
        ic_drive(GB_IMAGE_APPEND);
        ic_complete();
    }
    CHECK(gb_get_u32(ic_wire) == GB_ICON_QUERY_MAGIC);
    ic_drive(GB_IMAGE_FINISH);
    ic_complete();
    CHECK(!client.items.items[dual].image_error && client.icons.count == 3);

    ic_change_named_and_pixmap(dual, "missing-in-theme", 73);
    ic_drive(GB_IMAGE_DROP);
    ic_complete();
    ic_drive(GB_IMAGE_BEGIN_ENCODED);
    ic_complete();
    while (ic_length < ic_total) {
        ic_drive(GB_IMAGE_APPEND);
        ic_complete();
    }
    ic_drive(GB_IMAGE_FINISH);
    ic_ack.status = -GB_ENOENT;
    ic_complete();
    ic_drive(GB_IMAGE_DROP);
    ic_complete();
    ic_drive(GB_IMAGE_BEGIN);
    ic_complete();
    ic_finish(73);
    ic_complete();
    CHECK(!client.items.items[dual].image_error &&
          (client.items.items[dual].query_missed & (1u << GB_TRAY_ICON)) &&
          client.icons.count == 3);
    ic_change(dual, GB_TRAY_ICON, 79, false);
    ic_drive(GB_IMAGE_DROP);
    ic_complete();
    ic_drive(GB_IMAGE_BEGIN);
    ic_complete();
    ic_finish(79);
    ic_complete();
    CHECK(!client.items.items[dual].image_error && client.icons.count == 3);

    gb_tray_items_release(&client.items);
    while (client.icons.first) {
        ic_drive(GB_IMAGE_DROP);
        ic_complete();
    }
    CHECK(ic_begun == ic_dropped && !client.icons.count);
    icon_shutdown();
}

static int cfg_read_config(const struct gb_config_value *values, uint32_t count)
{
    struct gb_config_value nodes[4] = {{.kind = GB_CONFIG_TABLE, .children = {1, count}}};
    CHECK(count <= 3);
    for (uint32_t i = 0; i < count; ++i)
        nodes[i + 1] = values[i];
    uint8_t bytes[1024];
    uint32_t length;
    struct gb_config config;
    CHECK(!gb_config_encode(bytes, sizeof(bytes), nodes, count + 1, 0, &length, nullptr) &&
          !gb_config_open(&config, (struct gb_bytes){bytes, length}, nullptr));
    mock_config = &config;
    int r = configure();
    mock_config = nullptr;
    return r;
}

static int cfg_one(const char *name, enum gb_config_kind kind, uint64_t bits, const char *text)
{
    struct gb_config_value v = {
        .key = {(const uint8_t *)name, (uint32_t)strlen(name)}, .kind = kind, .bits = bits};
    if (kind == GB_CONFIG_STRING)
        v.text = (struct gb_bytes){(const uint8_t *)text, (uint32_t)strlen(text)};
    return cfg_read_config(&v, 1);
}

static void run_tray_config(void)
{
    reset_alloc_faults();
    client = (typeof(client)){};
    mock_config = nullptr;
    CHECK(configure() == -GB_EINVAL && !cfg_read_config(nullptr, 0));
    CHECK(client.options.items_bytes == 4 << 20 &&
          client.options.item_bytes == client.options.items_bytes && client.options.work == 16 &&
          client.options.byte_work == 4096 && client.options.timeout == 2'000'000'000 &&
          client.options.retry == 500'000'000 && client.options.retry_min == 50'000'000 &&
          client.options.icon_size == 24 && client.options.icon_scale == 2 &&
          client.options.show_passive && client.options.sort == TRAY_SORT_REGISTRATION &&
          client.options.pinned_count == 0);

    const struct {
        const char *name;
        size_t offset, width;
    } sizes[] = {
#define SIZE_KEY(key, field)                                                                       \
    {key, offsetof(struct tray_options, field), sizeof(client.options.field)}
        SIZE_KEY("bus_bytes", bus_bytes),
        SIZE_KEY("calls_bytes", calls_bytes),
        SIZE_KEY("outbox_bytes", outbox_bytes),
        SIZE_KEY("owner_bytes", owner_bytes),
        SIZE_KEY("registry_bytes", registry_bytes),
        SIZE_KEY("hosts_bytes", hosts_bytes),
        SIZE_KEY("pending_bytes", pending_bytes),
        SIZE_KEY("items_bytes", items_bytes),
        SIZE_KEY("item_bytes", item_bytes),
        SIZE_KEY("image_meta_bytes", image_meta_bytes),
        SIZE_KEY("message_bytes", message_bytes),
        SIZE_KEY("decode_bytes", decode_bytes),
        SIZE_KEY("outgoing_bytes", outgoing_bytes),
        SIZE_KEY("authentication_bytes", auth_bytes),
        SIZE_KEY("owner_meta_bytes", owner_meta_bytes),
        SIZE_KEY("owner_rpc_bytes", owner_rpc_bytes),
        SIZE_KEY("snapshot_bytes", snapshot_bytes)
#undef SIZE_KEY
    };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(*sizes); ++i) {
        CHECK(!cfg_one(sizes[i].name, GB_CONFIG_STRING, 0, "32KiB"));
        const uint8_t *p = (const uint8_t *)&client.options + sizes[i].offset;
        uint64_t value;
        if (sizes[i].width == sizeof(uint32_t)) {
            uint32_t v;
            memcpy(&v, p, sizeof(v));
            value = v;
        } else {
            size_t v;
            memcpy(&v, p, sizeof(v));
            value = v;
        }
        CHECK(value == 32768);
        CHECK(cfg_one(sizes[i].name, GB_CONFIG_U64, 0, nullptr) < 0);
        CHECK(cfg_one(sizes[i].name, GB_CONFIG_I64, UINT64_MAX, nullptr) < 0);
        CHECK(cfg_one(sizes[i].name, GB_CONFIG_STRING, 0, "1.5B") < 0);
        if (sizes[i].width == sizeof(uint32_t))
            CHECK(cfg_one(sizes[i].name, GB_CONFIG_U64, UINT64_C(1) << 32, nullptr) == -GB_ERANGE);
    }
    const char *work[] = {"work", "byte_work"};
    for (size_t i = 0; i < 2; ++i) {
        CHECK(!cfg_one(work[i], GB_CONFIG_U64, UINT32_MAX, nullptr));
        CHECK(cfg_one(work[i], GB_CONFIG_U64, 0, nullptr) == -GB_ERANGE);
        CHECK(cfg_one(work[i], GB_CONFIG_U64, UINT64_C(1) << 32, nullptr) == -GB_ERANGE);
        CHECK(cfg_one(work[i], GB_CONFIG_STRING, 0, "16") == -GB_ERANGE);
    }
    const char *times[] = {"timeout", "retry", "retry_min"};
    for (size_t i = 0; i < 3; ++i) {
        CHECK(!cfg_one(times[i], GB_CONFIG_STRING, 0, "250ms"));
        CHECK(cfg_one(times[i], GB_CONFIG_U64, 0, nullptr) == -GB_ERANGE);
        CHECK(cfg_one(times[i], GB_CONFIG_U64, UINT64_MAX, nullptr) == -GB_ERANGE);
        CHECK(cfg_one(times[i], GB_CONFIG_STRING, 0, "0.1ns") == -GB_ERANGE);
    }
    CHECK(cfg_one("retry_min", GB_CONFIG_STRING, 0, "1s") == -GB_ERANGE);
    CHECK(cfg_one("retry", GB_CONFIG_STRING, 0, "1ms") == -GB_ERANGE);
    CHECK(cfg_one("decode_bytes", GB_CONFIG_U64, 1, nullptr) == -GB_ERANGE);
    CHECK(cfg_one("item_bytes", GB_CONFIG_U64, 1, nullptr) == -GB_ERANGE);
    CHECK(cfg_one("owner_meta_bytes", GB_CONFIG_U64, 1, nullptr) == -GB_ERANGE);
    CHECK(cfg_one("owner_rpc_bytes", GB_CONFIG_U64, 1, nullptr) == -GB_ERANGE);
    CHECK(!cfg_one("message_bytes", GB_CONFIG_U64, 1U << 27, nullptr));
    CHECK(cfg_one("message_bytes", GB_CONFIG_U64, (1U << 27) + 1, nullptr) == -GB_ERANGE);
    CHECK(cfg_one("unknown", GB_CONFIG_U64, 1, nullptr) == -GB_EINVAL);
    const struct gb_config_value values[] = {
        {.key = GB_BYTES_LITERAL("item_bytes"), .kind = GB_CONFIG_U64, .bits = 16384},
        {.key = GB_BYTES_LITERAL("items_bytes"), .kind = GB_CONFIG_U64, .bits = 8192}};
    CHECK(!cfg_read_config(values, 2) && client.options.items_bytes == 8192 &&
          client.options.item_bytes == 16384);
    CHECK(!cfg_one("items_bytes", GB_CONFIG_U64, 8192, nullptr) &&
          client.options.item_bytes == 8192);

    uint8_t cbuf[512];
    uint32_t clen = 0;
    struct gb_config cfg;
    const struct gb_config_value custom_nodes[] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 3}},
        {.key = GB_BYTES_LITERAL("pinned"), .kind = GB_CONFIG_ARRAY, .children = {4, 2}},
        {.key = GB_BYTES_LITERAL("show_passive"), .kind = GB_CONFIG_BOOL, .bits = 0},
        {.key = GB_BYTES_LITERAL("sort"),
         .kind = GB_CONFIG_STRING,
         .text = GB_BYTES_LITERAL("status")},
        {.kind = GB_CONFIG_STRING, .text = GB_BYTES_LITERAL("nm-applet")},
        {.kind = GB_CONFIG_STRING, .text = GB_BYTES_LITERAL("blueman")}};
    CHECK(!gb_config_encode(cbuf, sizeof(cbuf), custom_nodes, 6, 0, &clen, nullptr) &&
          !gb_config_open(&cfg, (struct gb_bytes){cbuf, clen}, nullptr));
    mock_config = &cfg;
    CHECK(!configure() && !client.options.show_passive && client.options.sort == TRAY_SORT_STATUS &&
          client.options.pinned_count == 2 && !strcmp(client.options.pinned[0], "nm-applet") &&
          !strcmp(client.options.pinned[1], "blueman"));
    mock_config = nullptr;
    CHECK(cfg_one("sort", GB_CONFIG_STRING, 0, "bogus") == -GB_EINVAL);
}

/* ========================================================================== *
 * 10. tray_actions suite                                                     *
 * ========================================================================== */

static void act_submit(unsigned op, uint64_t registration, uint64_t axis, int64_t delta)
{
    struct gb_config_value args[] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 3}},
        {.key = GB_BYTES_LITERAL("axis"), .kind = GB_CONFIG_U64, .bits = axis},
        {.key = GB_BYTES_LITERAL("delta"), .kind = GB_CONFIG_I64, .bits = (uint64_t)delta},
        {.key = GB_BYTES_LITERAL("registration"), .kind = GB_CONFIG_U64, .bits = registration},
    };
    uint8_t bytes[256];
    gb_put_u32(bytes, 6);
    memcpy(bytes + 4, "scroll", 6);
    uint32_t n;
    CHECK(!gb_config_encode(bytes + 10, sizeof(bytes) - 10, args, 4, 0, &n, nullptr));
    struct gb_record_view event = {
        .kind = GB_EVENT_ACTION, .operation = op, .payload = {bytes, n + 10}};
    CHECK(!action_admit(&event, 99));
}

static struct gb_bus_call act_front(void)
{
    struct gb_bus_call call;
    CHECK(gb_bus_calls_front(&client.calls, &call) == 1 && !call.offered && call.deadline == 149);
    return call;
}

static void act_click(unsigned op)
{
    struct gb_config_value args[] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 4}},
        {.key = GB_BYTES_LITERAL("registration"), .kind = GB_CONFIG_U64, .bits = act_registered.id},
        {.key = GB_BYTES_LITERAL("token"),
         .kind = GB_CONFIG_STRING,
         .text = GB_BYTES_LITERAL("test click")},
        {.key = GB_BYTES_LITERAL("x"), .kind = GB_CONFIG_I64, .bits = (uint64_t)(int64_t)INT32_MIN},
        {.key = GB_BYTES_LITERAL("y"), .kind = GB_CONFIG_U64, .bits = INT32_MAX}};
    uint8_t bytes[320];
    uint32_t n;
    gb_put_u32(bytes, 8);
    memcpy(bytes + 4, "activate", 8);
    CHECK(!gb_config_encode(bytes + 12, sizeof(bytes) - 12, args, 5, 0, &n, nullptr));
    struct gb_record_view e = {
        .kind = GB_EVENT_ACTION, .operation = op, .payload = {bytes, 12 + n}};
    CHECK(!action_admit(&e, 99));
    memset(bytes, 0, sizeof(bytes));
}

static void act_reply(uint32_t serial, const char *sender, const char *destination,
                      const char *error)
{
    struct gb_bus_call call;
    if (!gb_bus_calls_find(&client.calls, client.connection, serial, &call))
        return;
    CHECK(call.offered);
    uint8_t text[512];
    size_t a = strlen(sender), b = strlen(destination), c = strlen(error);
    CHECK(a + b + c <= sizeof(text));
    memcpy(text, sender, a);
    memcpy(text + a, destination, b);
    memcpy(text + a + b, error, c);
    struct gb_bus_header h = {.sender = {0, (uint32_t)a},
                              .destination = {(uint32_t)a, (uint32_t)b},
                              .error = {(uint32_t)(a + b), (uint32_t)c},
                              .reply = serial};
    struct gb_bus_packet p = {
        .kind = c ? 3 : 2, .generation = client.connection, .bytes = {text, (uint32_t)(a + b + c)}};
    CHECK(!action_response(&p, &h, &call));
}

static void run_tray_actions(void)
{
    reset_alloc_faults();
    codec_mode = CODEC_ACTIONS;
    mock_available = 4096;
    memset(act_results, 0, sizeof(act_results));
    act_encodes = act_offers = act_prefix_serial = act_effect_serial = act_pairs = 0;
    act_paused = act_split_pair = act_menu = act_refuse_effect = false;
    client = (typeof(client)){};

    client.bus.phase = GB_BUS_READY;
    client.connection = client.bus.generation = 1;
    client.options = (struct tray_options){
        .work = 8, .timeout = 50, .pending_actions = 3, .message_bytes = 1024};
    client.service.active = true;
    CHECK(!gb_bus_calls_init(&client.calls, 1 << 18) && !gb_bus_calls_begin(&client.calls, 1));
    act_registered = (struct gb_tray_item_view){
        .id = 11, .owner = GB_BYTES_LITERAL(":1.23"), .path = GB_BYTES_LITERAL("/Item")};
    act_submit(1, 11, 2, 3);
    act_submit(2, 11, 0, (int64_t)INT32_MAX + 1);
    act_submit(3, 12, 1, 24);
    CHECK(act_results[1].status == -GB_EINVAL && act_results[2].status == -GB_ERANGE &&
          act_results[3].outcome == GB_ACTION_NOT_SENT && act_results[3].status == -GB_ESTALE);
    act_submit(4, 11, 0, INT32_MIN);
    struct gb_bus_call first = act_front();
    act_paused = true;
    CHECK(action_offer(&first) == -GB_EAGAIN && action_offer(&first) == -GB_EAGAIN && !act_encodes);
    ++act_registered.id;
    CHECK(action_offer(&first) == 1 && !act_offers && !act_encodes);
    mock_available = 20;
    CHECK(!action_flush() && !act_results[4].outcome);
    mock_available = 4096;
    CHECK(!action_flush() && act_results[4].outcome == GB_ACTION_NOT_SENT &&
          act_results[4].status == -GB_ESTALE);
    const char *name = ":custom.connection.with.a.long.owner";
    act_registered.owner = (struct gb_bytes){(const uint8_t *)name, (uint32_t)strlen(name)};
    act_paused = false;
    for (unsigned i = 5; i <= 7; ++i)
        act_submit(i, 12, i & 1, (int32_t)i);
    act_submit(8, 12, 0, INT32_MAX);
    CHECK(act_results[8].status == -GB_ENOSPC);
    uint32_t serials[3];
    for (unsigned i = 0; i < 3; ++i) {
        struct gb_bus_call call = act_front();
        serials[i] = call.serial;
        CHECK(!action_offer(&call));
    }
    CHECK(act_offers == 3);
    ++act_registered.id;
    act_registered.owner = GB_BYTES_LITERAL(":1.25");
    act_reply(serials[0], ":1.25", ":1.2", "");
    act_reply(serials[0], name, ":1.99", "");
    CHECK(client.calls.count == 3 && !client.actions.done_head);
    act_reply(serials[2], name, ":1.2", "org.freedesktop.DBus.Error.Failed");
    act_reply(serials[1], "org.freedesktop.DBus", ":1.2", "org.freedesktop.DBus.Error.NoReply");
    act_reply(serials[0], name, ":1.2", "");
    act_reply(serials[0], name, ":1.2", "");
    mock_available = 52;
    CHECK(!action_flush() && act_results[7].outcome == GB_ACTION_FAILED &&
          !act_results[5].outcome && !act_results[6].outcome);
    mock_available = 4096;
    CHECK(!action_flush() && act_results[5].outcome == GB_ACTION_SUCCEEDED &&
          act_results[6].outcome == GB_ACTION_UNKNOWN);
    act_submit(9, 13, 0, INT32_MAX);
    first = act_front();
    CHECK(!action_offer(&first));
    act_reply(first.serial, "org.freedesktop.DBus", ":1.2",
              "org.freedesktop.DBus.Error.NameHasNoOwner");
    CHECK(!action_flush() && act_results[9].outcome == GB_ACTION_NOT_EXECUTED &&
          act_results[9].status == -GB_ENOENT && !client.calls.count && !client.actions.done_head);
    for (unsigned k = 0; k < 3; ++k) {
        act_split_pair = k != 0;
        act_menu = false;
        act_click(10 + k);
        first = act_front();
        uint32_t before = act_offers;
        CHECK(!action_offer(&first) && act_offers == before + 1 &&
              act_prefix_serial + 1 == first.serial && act_effect_serial == first.serial);
        if (k == 1) {
            ++act_registered.id;
            CHECK(act_front().serial == first.serial && action_offer(&first) == 1 &&
                  act_offers == before + 1 && !action_flush() &&
                  act_results[11].outcome == GB_ACTION_NOT_SENT);
            continue;
        }
        if (k == 2) {
            act_menu = true;
            CHECK(!action_offer(&first) && act_offers == before + 2);
        }
        act_reply(first.serial, ":1.25", ":1.2", "");
        CHECK(!action_flush() && act_results[10 + k].outcome == GB_ACTION_SUCCEEDED);
    }
    CHECK(act_pairs == 1);
    act_split_pair = false;
    act_refuse_effect = true;
    act_click(14);
    first = act_front();
    uint32_t before = act_offers;
    CHECK(!action_offer(&first) && !act_refuse_effect && act_offers == before + 1 &&
          act_front().serial == first.serial);
    CHECK(!action_offer(&first) && act_offers == before + 2);
    act_reply(first.serial, ":1.25", ":1.2", "");
    CHECK(!action_flush() && act_results[14].outcome == GB_ACTION_SUCCEEDED);
    gb_bus_calls_release(&client.calls);
    free(client.actions.slots);
}

/* ========================================================================== *
 * 11. tray_owner_clients suite                                               *
 * ========================================================================== */

static void oc_verify(void)
{
    struct owner_clients *m = &client.owners;
    uint32_t count = 0, retry = 0;
    for (uint32_t i = 0; i < m->capacity; ++i)
        if (m->records[i].request) {
            ++count;
            CHECK(owner_consumer(m->records[i].domain, m->records[i].request) == &m->records[i]);
            retry += m->records[i].queued_retry;
        }
    uint32_t seen = 0, previous = OWNER_CLIENT_NONE;
    uint64_t when = 0;
    for (uint32_t at = m->retry_head; at != OWNER_CLIENT_NONE; at = m->records[at].retry_next) {
        CHECK(at < m->capacity && m->records[at].request && m->records[at].queued_retry &&
              m->records[at].retry_previous == previous && m->records[at].retry >= when &&
              ++seen <= retry);
        previous = at;
        when = m->records[at].retry;
    }
    CHECK(previous == m->retry_tail && seen == retry && count == m->count &&
          m->allocation == sizeof(*m) + owner_clients_bytes(m->capacity) &&
          m->allocation <= m->peak && m->peak <= m->budget);
}

static void run_tray_owner_clients(void)
{
    reset_alloc_faults();
    sdk_clock_mode = SDK_CLOCK_INCREMENT;
    mock_monotonic_value = 0;
    client = (typeof(client)){};
    client.options.retry = 500;
    CHECK(!owner_clients_init(1 << 20));
    struct owner_query *q;
    CHECK(owner_client_get(OWNER_HOST, 1, &q) == 1);
    CHECK(owner_client_get(OWNER_SERVICE, 1, &q) == 1 && client.owners.count == 2);
    CHECK(!owner_client_get(OWNER_HOST, 1, &q));
    owner_client_retry_add(q);
    for (uint64_t id = 2; id < 300; ++id) {
        CHECK(owner_client_get(OWNER_HOST, id, &q) == 1);
        if (id % 2)
            owner_client_retry_add(q);
    }
    oc_verify();
    for (uint64_t id = 1; id < 300; id += 3)
        owner_client_remove(OWNER_HOST, id);
    CHECK(owner_consumer(OWNER_SERVICE, 1));
    oc_verify();
    while (client.owners.retry_head != OWNER_CLIENT_NONE) {
        q = &client.owners.records[client.owners.retry_head];
        owner_client_retry_remove(q);
        q->pending = true;
        q->deadline = 1000;
        oc_verify();
    }
    owner_clients_clear();
    CHECK(!client.owners.count && !client.owners.capacity &&
          client.owners.allocation == sizeof(client.owners));
    alloc_fault = 1;
    CHECK(owner_client_get(OWNER_HOST, 1, &q) == -GB_ENOMEM && !client.owners.count);
    CHECK(!alloc_fault && owner_client_get(OWNER_HOST, UINT64_MAX, &q) == 1);
    owner_client_retry_add(q);
    owner_client_retry_add(q);
    oc_verify();
    owner_clients_clear();
}

/* ========================================================================== *
 * 12. tray_watch suite                                                       *
 * ========================================================================== */

static const char tw_watcher_name[] = "org.kde.StatusNotifierWatcher";
static const char tw_bus_name[] = "org.freedesktop.DBus";

static struct gb_bytes tw_name_bytes(const struct gb_tray_name *name)
{
    return (struct gb_bytes){(const uint8_t *)name->bytes, name->length};
}

static struct gb_tray_control tw_command(struct gb_tray_watch *w, enum gb_tray_control_kind kind)
{
    struct gb_tray_control c;
    CHECK(gb_tray_watch_next(w, &c) == 1 && c.kind == kind && c.ticket);
    struct gb_bytes sender;
    CHECK(gb_tray_watch_current(w, c.ticket, &sender) == 1);
    CHECK(same(sender,
               kind >= GB_TRAY_REGISTER_HOST ? tw_name_bytes(&w->owner) : literal(tw_bus_name)));
    return c;
}

static void tw_setup(struct gb_tray_watch *w)
{
    gb_tray_watch_init(w);
    struct gb_tray_control hello = tw_command(w, GB_TRAY_HELLO), next;
    CHECK(!gb_tray_watch_next(w, &next));
    CHECK(!gb_tray_watch_finish(w, hello.ticket, (struct gb_bytes){}, GB_BYTES_LITERAL(":1.7"), 0));
    struct gb_tray_control pending[4];
    for (unsigned i = 0; i < 4; ++i)
        pending[i] = tw_command(w, (enum gb_tray_control_kind)(GB_TRAY_MATCH_OWNERS + i));
    CHECK(!gb_tray_watch_next(w, &next));
    CHECK(pending[3].body.kind == GB_BUS_BODY_SU && pending[3].body.value.su.number == 4);
    CHECK(!gb_tray_watch_finish(w, pending[3].ticket, (struct gb_bytes){}, (struct gb_bytes){}, 1));
    CHECK(!gb_tray_watch_finish(w, pending[2].ticket, (struct gb_bytes){},
                                GB_BYTES_LITERAL("0123456789ABCDEF0123456789abcdef"), 0));
    CHECK(!gb_tray_watch_finish(w, pending[1].ticket, (struct gb_bytes){}, (struct gb_bytes){}, 0));
    CHECK(w->role == GB_TRAY_STARTING);
    CHECK(!gb_tray_watch_finish(w, pending[0].ticket, (struct gb_bytes){}, (struct gb_bytes){}, 0));
    CHECK(w->role == GB_TRAY_WAITING);
}

static struct gb_tray_control tw_absent(struct gb_tray_watch *w)
{
    struct gb_tray_control c = tw_command(w, GB_TRAY_LOOKUP_WATCHER);
    CHECK(gb_tray_watch_finish(w, c.ticket,
                               GB_BYTES_LITERAL("org.freedesktop.DBus.Error.NameHasNoOwner"),
                               (struct gb_bytes){}, 0) == 1);
    c = tw_command(w, GB_TRAY_CLAIM_WATCHER);
    CHECK(c.body.kind == GB_BUS_BODY_SU && c.body.value.su.number == 5 &&
          !(c.body.value.su.number & 2));
    return c;
}

static void tw_existing_and_replacement(void)
{
    struct gb_tray_watch w;
    tw_setup(&w);
    struct gb_tray_control lookup = tw_command(&w, GB_TRAY_LOOKUP_WATCHER);
    CHECK(gb_tray_watch_finish(&w, lookup.ticket, (struct gb_bytes){}, GB_BYTES_LITERAL(":1.8"),
                               0) == 1);
    CHECK(w.role == GB_TRAY_HOST);
    struct gb_tray_control reg = tw_command(&w, GB_TRAY_REGISTER_HOST);
    CHECK(same(reg.message.destination, GB_BYTES_LITERAL(":1.8")));
    CHECK(!gb_tray_watch_finish(&w, reg.ticket, (struct gb_bytes){}, (struct gb_bytes){}, 0));
    struct gb_tray_control list = tw_command(&w, GB_TRAY_LIST_ITEMS);
    CHECK(list.body.kind == GB_BUS_BODY_SS &&
          same(list.body.value.texts[1], GB_BYTES_LITERAL("RegisteredStatusNotifierItems")));
    uint64_t generation = w.owner_generation;
    CHECK(gb_tray_watch_owner(&w, literal(tw_watcher_name), GB_BYTES_LITERAL(":1.8"),
                              GB_BYTES_LITERAL(":1.9")) == 1);
    CHECK(w.owner_generation > generation);
    struct gb_tray_control newer = tw_command(&w, GB_TRAY_REGISTER_HOST);
    struct gb_bytes sender;
    CHECK(!gb_tray_watch_current(&w, list.ticket, &sender));
    CHECK(!gb_tray_watch_finish(&w, list.ticket, (struct gb_bytes){}, (struct gb_bytes){}, 0));
    CHECK(gb_tray_watch_current(&w, newer.ticket, &sender) == 1 &&
          same(sender, GB_BYTES_LITERAL(":1.9")));
    CHECK(!gb_tray_watch_finish(&w, newer.ticket, (struct gb_bytes){}, (struct gb_bytes){}, 0));
    list = tw_command(&w, GB_TRAY_LIST_ITEMS);
    CHECK(!gb_tray_watch_finish(&w, list.ticket, (struct gb_bytes){}, (struct gb_bytes){}, 0));
    CHECK(!gb_tray_watch_next(&w, &newer));
    generation = w.owner_generation;
    CHECK(!gb_tray_watch_owner(&w, literal(tw_watcher_name), GB_BYTES_LITERAL(":1.8"),
                               GB_BYTES_LITERAL(":1.9")));
    CHECK(w.owner_generation == generation);
    CHECK(!gb_tray_watch_owner(&w, GB_BYTES_LITERAL("org.kde.OtherWatcher"),
                               GB_BYTES_LITERAL(":1.9"), (struct gb_bytes){}));
    CHECK(w.owner_generation == generation);
    CHECK(gb_tray_watch_owner(&w, literal(tw_watcher_name), GB_BYTES_LITERAL(":1.9"),
                              (struct gb_bytes){}) == 1);
    (void)tw_command(&w, GB_TRAY_CLAIM_WATCHER);
}

static void tw_owner_signal_beats_snapshot(void)
{
    struct gb_tray_watch w;
    tw_setup(&w);
    struct gb_tray_control lookup = tw_command(&w, GB_TRAY_LOOKUP_WATCHER);
    CHECK(gb_tray_watch_owner(&w, literal(tw_watcher_name), GB_BYTES_LITERAL(":1.8"),
                              GB_BYTES_LITERAL(":1.9")) == 1);
    CHECK(
        !gb_tray_watch_finish(&w, lookup.ticket, (struct gb_bytes){}, GB_BYTES_LITERAL(":1.8"), 0));
    CHECK(same(tw_name_bytes(&w.owner), GB_BYTES_LITERAL(":1.9")));
    (void)tw_command(&w, GB_TRAY_REGISTER_HOST);
}

static void tw_fallback_and_claim_races(void)
{
    for (unsigned order = 0; order < 3; ++order) {
        struct gb_tray_watch w;
        tw_setup(&w);
        struct gb_tray_control claim = tw_absent(&w);
        if (order == 0) {
            CHECK(gb_tray_watch_finish(&w, claim.ticket, (struct gb_bytes){}, (struct gb_bytes){},
                                       1) == 1);
            CHECK(w.role == GB_TRAY_WATCHER);
            CHECK(!gb_tray_watch_owner(&w, literal(tw_watcher_name), (struct gb_bytes){},
                                       GB_BYTES_LITERAL(":1.7")));
        } else if (order == 1) {
            CHECK(gb_tray_watch_owner(&w, literal(tw_watcher_name), (struct gb_bytes){},
                                      GB_BYTES_LITERAL(":1.7")) == 1);
            CHECK(!gb_tray_watch_finish(&w, claim.ticket, (struct gb_bytes){}, (struct gb_bytes){},
                                        1));
            CHECK(w.role == GB_TRAY_WATCHER);
        }
        CHECK(gb_tray_watch_owner(&w, literal(tw_watcher_name),
                                  order < 2 ? GB_BYTES_LITERAL(":1.7") : (struct gb_bytes){},
                                  GB_BYTES_LITERAL(":1.9")) == 1);
        CHECK(w.role == GB_TRAY_HOST);
        struct gb_tray_control reg = tw_command(&w, GB_TRAY_REGISTER_HOST);
        CHECK(!gb_tray_watch_finish(&w, claim.ticket, (struct gb_bytes){}, (struct gb_bytes){}, 1));
        struct gb_bytes sender;
        CHECK(gb_tray_watch_current(&w, reg.ticket, &sender) == 1 &&
              same(sender, GB_BYTES_LITERAL(":1.9")));
    }
}

static void tw_denied_claim_and_host_loss(void)
{
    struct gb_tray_watch w;
    tw_setup(&w);
    struct gb_tray_control c = tw_absent(&w), next;
    CHECK(!gb_tray_watch_finish(&w, c.ticket,
                                GB_BYTES_LITERAL("org.freedesktop.DBus.Error.AccessDenied"),
                                (struct gb_bytes){}, 0));
    CHECK(!gb_tray_watch_next(&w, &next) && w.role == GB_TRAY_WAITING);
    CHECK(gb_tray_watch_owner(&w, literal(tw_watcher_name), (struct gb_bytes){},
                              GB_BYTES_LITERAL(":1.9")) == 1);
    c = tw_command(&w, GB_TRAY_REGISTER_HOST);
    char old_name[sizeof(w.host)];
    memcpy(old_name, w.host, sizeof(old_name));
    uint64_t authority = w.owner_generation;
    CHECK(
        !gb_tray_watch_owner(&w, literal(old_name), GB_BYTES_LITERAL(":1.7"), (struct gb_bytes){}));
    CHECK(w.role == GB_TRAY_STARTING && w.owner_generation == authority &&
          strcmp(w.host, old_name));
    struct gb_bytes sender;
    CHECK(!gb_tray_watch_current(&w, c.ticket, &sender));
    c = tw_command(&w, GB_TRAY_HOST_NAME);
    CHECK(!gb_tray_watch_finish(&w, c.ticket, (struct gb_bytes){}, (struct gb_bytes){}, 3));
    c = tw_command(&w, GB_TRAY_HOST_NAME);
    CHECK(!gb_tray_watch_finish(&w, c.ticket, (struct gb_bytes){}, (struct gb_bytes){}, 1));
    CHECK(w.role == GB_TRAY_HOST);
    (void)tw_command(&w, GB_TRAY_REGISTER_HOST);
}

static void tw_boundaries(void)
{
    struct gb_tray_watch w;
    gb_tray_watch_init(&w);
    w.next_ticket = UINT64_MAX;
    struct gb_tray_control c;
    CHECK(gb_tray_watch_next(&w, &c) == -GB_EOVERFLOW);
    tw_setup(&w);
    c = tw_absent(&w);
    CHECK(gb_tray_watch_finish(&w, c.ticket, (struct gb_bytes){}, (struct gb_bytes){}, 2) ==
          -GB_EPROTO);
    tw_setup(&w);
    w.owner_generation = UINT64_MAX;
    CHECK(gb_tray_watch_owner(&w, literal(tw_watcher_name), (struct gb_bytes){},
                              GB_BYTES_LITERAL(":1.9")) == -GB_EOVERFLOW);
    CHECK(!w.owner_known);
    tw_setup(&w);
    w.host_nonce = UINT64_MAX - 1;
    char prev_host[sizeof(w.host)];
    memcpy(prev_host, w.host, sizeof(prev_host));
    CHECK(!gb_tray_watch_owner(&w, literal(prev_host), GB_BYTES_LITERAL(":1.7"),
                               (struct gb_bytes){}) &&
          w.host_nonce == UINT64_MAX && w.host_length == strlen(w.host) &&
          !strcmp(w.host + w.host_length - 20, "18446744073709551615"));
    c = tw_command(&w, GB_TRAY_HOST_NAME);
    CHECK(gb_tray_watch_finish(&w, c.ticket, (struct gb_bytes){}, (struct gb_bytes){}, 3) ==
          -GB_EOVERFLOW);
    tw_setup(&w);
    c = tw_command(&w, GB_TRAY_LOOKUP_WATCHER);
    CHECK(gb_tray_watch_finish(&w, c.ticket, (struct gb_bytes){}, GB_BYTES_LITERAL(":1.9"), 0) ==
          1);
    uint64_t generation = w.owner_generation;
    CHECK(!gb_tray_watch_owner(&w, GB_BYTES_LITERAL("org.example.Alias"), GB_BYTES_LITERAL(":1.9"),
                               (struct gb_bytes){}));
    CHECK(w.owner_generation == generation);
    CHECK(gb_tray_watch_owner(&w, GB_BYTES_LITERAL(":1.9"), GB_BYTES_LITERAL(":1.9"),
                              (struct gb_bytes){}) == 1);
    CHECK(!w.owner.length && w.owner_generation > generation);
    CHECK(gb_tray_watch_owner(&w, GB_BYTES_LITERAL(":1.7"), GB_BYTES_LITERAL(":1.7"),
                              (struct gb_bytes){}) == -GB_ECONNRESET);
}

static void tw_snapshot_observations(void)
{
    struct gb_tray_watch w;
    tw_setup(&w);
    struct gb_tray_control c = tw_command(&w, GB_TRAY_LOOKUP_WATCHER);
    CHECK(gb_tray_watch_finish(&w, c.ticket, (struct gb_bytes){}, GB_BYTES_LITERAL(":1.9"), 0) ==
          1);
    c = tw_command(&w, GB_TRAY_REGISTER_HOST);
    CHECK(gb_tray_watch_retry_items(&w, c.ticket) == -GB_EINVAL);
    CHECK(!gb_tray_watch_finish(&w, c.ticket, (struct gb_bytes){}, (struct gb_bytes){}, 0));
    c = tw_command(&w, GB_TRAY_LIST_ITEMS);
    uint64_t old = c.ticket;
    CHECK(gb_tray_watch_retry_items(&w, old) == 1 && !gb_tray_watch_retry_items(&w, old));
    c = tw_command(&w, GB_TRAY_LIST_ITEMS);
    CHECK(c.ticket > old && !gb_tray_watch_items_observed(&w, w.owner_generation + 1));
    struct gb_bytes sender;
    CHECK(gb_tray_watch_current(&w, c.ticket, &sender) == 1);
    CHECK(gb_tray_watch_items_observed(&w, w.owner_generation) == 1 &&
          !gb_tray_watch_current(&w, c.ticket, &sender) && (w.done & (1U << GB_TRAY_LIST_ITEMS)));
    CHECK(!gb_tray_watch_finish(&w, c.ticket, (struct gb_bytes){}, (struct gb_bytes){}, 0));
    gb_tray_watch_refresh(&w);
    CHECK(!(w.done & (1U << GB_TRAY_LIST_ITEMS)));
    (void)tw_command(&w, GB_TRAY_LIST_ITEMS);
}

static void run_tray_watch(void)
{
    reset_alloc_faults();
    tw_existing_and_replacement();
    tw_owner_signal_beats_snapshot();
    tw_fallback_and_claim_races();
    tw_denied_claim_and_host_loss();
    tw_boundaries();
    tw_snapshot_observations();
}

/* ========================================================================== *
 * 13. tray_service suite                                                     *
 * ========================================================================== */

struct svc_context {
    struct {
        uint64_t id, deadline;
        char service[256];
        struct gb_bytes borrowed;
    } lookups[128];
    unsigned count, cancelled;
    uint64_t lease;
};

static int svc_lookup(void *owner, uint64_t id, struct gb_bytes service, uint64_t deadline)
{
    struct svc_context *c = owner;
    CHECK(c->count < 128);
    c->lookups[c->count].id = id;
    c->lookups[c->count].deadline = deadline;
    c->lookups[c->count].borrowed = service;
    svc_copy_text(c->lookups[c->count++].service, 256, service);
    return 0;
}

static void svc_cancel(void *owner, uint64_t id)
{
    struct svc_context *c = owner;
    CHECK(id);
    for (unsigned i = 0; i < c->count; ++i)
        if (c->lookups[i].id == id && c->lookups[i].borrowed.data) {
            CHECK(c->lookups[i].borrowed.length == strlen(c->lookups[i].service) &&
                  !memcmp(c->lookups[i].borrowed.data, c->lookups[i].service,
                          c->lookups[i].borrowed.length));
            c->lookups[i].borrowed = (struct gb_bytes){};
        }
    ++c->cancelled;
}

static bool svc_current(void *owner, struct gb_bytes service, struct gb_bytes uniq, uint64_t lease)
{
    (void)uniq;
    CHECK(service.length);
    return ((struct svc_context *)owner)->lease == lease;
}

struct svc_fixture {
    struct gb_tray_service service;
    struct gb_tray_watch watch;
    struct gb_bus_outbox outbox;
    struct gb_bus_calls calls;
    struct svc_context context;
};

static void svc_initialize(struct svc_fixture *f, size_t items)
{
    *f = (struct svc_fixture){};
    CHECK(!gb_bus_calls_init(&f->calls, 1 << 20) && !gb_bus_calls_begin(&f->calls, 1) &&
          !gb_bus_outbox_init(&f->outbox, 4 << 20, 1 << 20));
    const struct gb_tray_service_options options = {items, 1 << 20, 1 << 20, 1 << 16, 500};
    const struct gb_tray_service_hooks hooks = {svc_lookup, svc_cancel, svc_current};
    f->context.lease = 7;
    CHECK(!gb_tray_service_init(&f->service, &f->outbox, &f->calls, &options, &hooks, &f->context));
    memcpy(f->watch.unique.bytes, ":1.bar", 6);
    f->watch.unique.length = 6;
    f->watch.owner = f->watch.unique;
    f->watch.owner_known = true;
    f->watch.owner_generation = 1;
    memcpy(f->watch.host, "org.kde.StatusNotifierHost-test", 30);
    f->watch.host_length = 30;
    memcpy(f->watch.machine, "0123456789abcdef0123456789abcdef", 32);
    f->watch.done = (1U << GB_TRAY_HOST_NAME) | (1U << GB_TRAY_MACHINE);
    CHECK(!gb_tray_service_sync(&f->service, 1, &f->watch) && f->service.active);
    gb_bus_outbox_clear(&f->outbox);
}

static void svc_release(struct svc_fixture *f)
{
    gb_tray_service_release(&f->service);
    gb_bus_outbox_release(&f->outbox);
    gb_bus_calls_release(&f->calls);
    CHECK(!svc_live_messages);
}

static struct gb_bus_span svc_append(const char *s)
{
    uint32_t n = (uint32_t)strlen(s);
    CHECK(n <= sizeof(svc_input.bytes) - svc_input.used);
    struct gb_bus_span sp = {svc_input.used, n};
    memcpy(svc_input.bytes + svc_input.used, s, n);
    svc_input.used += n;
    return sp;
}

static int svc_request(struct svc_fixture *f, const char *caller, const char *path,
                       const char *interface, const char *member, enum gb_bus_body_kind shape,
                       const char *a, const char *b, uint32_t serial, bool no_reply)
{
    svc_input = (struct svc_input){.shape = shape};
    svc_input.header.sender = svc_append(caller);
    svc_input.header.path = svc_append(path);
    svc_input.header.interface = svc_append(interface);
    svc_input.header.member = svc_append(member);
    svc_input.args.texts[0] = svc_append(a);
    svc_input.args.texts[1] = svc_append(b);
    svc_input.packet = (struct gb_bus_packet){.bytes = {svc_input.bytes, svc_input.used},
                                              .generation = 1,
                                              .serial = serial,
                                              .kind = 1,
                                              .flags = no_reply};
    return gb_tray_service_dispatch(&f->service, &svc_input.packet, &svc_input.header, 100);
}

static struct svc_notice svc_next(struct svc_fixture *f, uint32_t kind, const char *member)
{
    const struct gb_bus_outgoing *o = gb_bus_outbox_front(&f->outbox);
    CHECK(o && o->generation == 1 && o->message.length == sizeof(struct svc_notice));
    struct svc_notice result;
    memcpy(&result, o->message.data, sizeof(result));
    CHECK(result.kind == kind && (!member || !strcmp(result.member, member)) &&
          o->scope == (kind == 4 ? f->service.authority : 0));
    CHECK(!gb_bus_outbox_pop(&f->outbox));
    return result;
}

static uint64_t svc_register_item(struct svc_fixture *f, const char *caller, const char *argument,
                                  const char *owner, uint32_t serial)
{
    CHECK(!svc_request(f, caller, "/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher",
                       "RegisterStatusNotifierItem", GB_BUS_BODY_STRING, argument, "", serial,
                       false));
    uint64_t id = f->context.lookups[f->context.count - 1].id;
    memset(svc_input.bytes, 0xa5, sizeof(svc_input.bytes));
    CHECK(!gb_tray_service_resolved(
        &f->service, id, (struct gb_bytes){(const uint8_t *)owner, (uint32_t)strlen(owner)},
        f->context.lease, (struct gb_bytes){}, 101));
    return id;
}

static void svc_registrations_and_properties(void)
{
    struct svc_fixture f;
    svc_initialize(&f, 1 << 20);
    (void)svc_register_item(&f, ":1.proxy", "org.example.Item", ":1.app", 41);
    CHECK(f.service.items.count == 1);
    struct svc_notice n = svc_next(&f, 4, "StatusNotifierItemRegistered");
    CHECK(!strcmp(n.text, "org.example.Item/StatusNotifierItem"));
    CHECK(svc_next(&f, 4, "PropertiesChanged").shape == GB_BUS_BODY_WATCHER_INVALIDATED);
    n = svc_next(&f, 2, nullptr);
    CHECK(n.reply == 41 && !strcmp(n.destination, ":1.proxy"));
    struct gb_tray_item_view row;
    CHECK(gb_tray_roster_key(&f.service.items,
                             GB_BYTES_LITERAL("org.example.Item/StatusNotifierItem"), &row) == 1);
    uint64_t first = row.id;
    (void)svc_register_item(&f, ":1.proxy", "org.example.Item", ":1.app", 42);
    CHECK(svc_next(&f, 2, nullptr).reply == 42 && !f.outbox.count);
    (void)svc_register_item(&f, ":1.app", "/Custom", ":1.app", 43);
    CHECK(f.service.items.count == 2);
    CHECK(!strcmp(svc_next(&f, 4, "StatusNotifierItemRegistered").text, ":1.app/Custom"));
    (void)svc_next(&f, 4, "PropertiesChanged");
    (void)svc_next(&f, 2, nullptr);
    CHECK(!svc_request(&f, ":1.query", "/StatusNotifierWatcher", "org.freedesktop.DBus.Properties",
                       "GetAll", GB_BUS_BODY_STRING, "", "", 44, false));
    n = svc_next(&f, 2, nullptr);
    CHECK(n.shape == GB_BUS_BODY_WATCHER && n.count == 2 && n.number == 1 &&
          !strcmp(n.keys[0], "org.example.Item/StatusNotifierItem") &&
          !strcmp(n.keys[1], ":1.app/Custom"));
    CHECK(!svc_request(&f, ":1.query", "/StatusNotifierWatcher", "org.freedesktop.DBus.Properties",
                       "GetAll", GB_BUS_BODY_STRING, "org.freedesktop.DBus.Peer", "", 45, false));
    CHECK(svc_next(&f, 2, nullptr).shape == GB_BUS_BODY_EMPTY_DICT);
    CHECK(!svc_request(&f, ":1.query", "/StatusNotifierWatcher", "", "Get", GB_BUS_BODY_SS, "",
                       "ProtocolVersion", 46, false));
    n = svc_next(&f, 2, nullptr);
    CHECK(n.shape == GB_BUS_BODY_V_I32 && !n.number);
    CHECK(!svc_request(&f, ":1.query", "/StatusNotifierWatcher", "org.freedesktop.DBus.Properties",
                       "Set", GB_BUS_BODY_SSV, "org.kde.StatusNotifierWatcher", "ProtocolVersion",
                       47, false));
    CHECK(!strcmp(svc_next(&f, 3, nullptr).error, "org.freedesktop.DBus.Error.PropertyReadOnly"));
    CHECK(!svc_request(&f, ":1.query", "/StatusNotifierWatcher", "org.freedesktop.DBus.Properties",
                       "Get", GB_BUS_BODY_SS, "org.kde.StatusNotifierWatcher", "Absent", 48,
                       false));
    CHECK(!strcmp(svc_next(&f, 3, nullptr).error, "org.freedesktop.DBus.Error.UnknownProperty"));
    CHECK(!svc_request(&f, ":1.query", "/StatusNotifierWatcher", "org.freedesktop.DBus.Properties",
                       "GetAll", GB_BUS_BODY_STRING, "org.example.Unknown", "", 49, false));
    CHECK(!strcmp(svc_next(&f, 3, nullptr).error, "org.freedesktop.DBus.Error.UnknownInterface"));
    CHECK(!gb_tray_service_owner_lost(&f.service, GB_BYTES_LITERAL("org.example.Other"),
                                      GB_BYTES_LITERAL(":1.app")) &&
          !f.outbox.count);
    CHECK(!gb_tray_service_owner_lost(&f.service, GB_BYTES_LITERAL("org.example.Item"),
                                      GB_BYTES_LITERAL(":1.app")) &&
          f.service.items.count == 1);
    CHECK(!gb_tray_roster_id(&f.service.items, first, &row));
    CHECK(!strcmp(svc_next(&f, 4, "StatusNotifierItemUnregistered").text,
                  "org.example.Item/StatusNotifierItem"));
    (void)svc_next(&f, 4, "PropertiesChanged");
    CHECK(!gb_tray_service_owner_lost(&f.service, GB_BYTES_LITERAL(":1.app"),
                                      GB_BYTES_LITERAL(":1.app")) &&
          !f.service.items.count);
    (void)svc_next(&f, 4, "StatusNotifierItemUnregistered");
    (void)svc_next(&f, 4, "PropertiesChanged");
    svc_release(&f);
}

static void svc_leases_epochs_and_failures(void)
{
    struct svc_fixture f;
    svc_initialize(&f, 1 << 20);
    CHECK(!svc_request(&f, ":1.proxy", "/StatusNotifierWatcher", "", "RegisterStatusNotifierItem",
                       GB_BUS_BODY_STRING, "org.example.Item", "", 51, false));
    uint64_t ticket = f.context.lookups[0].id, deadline = f.context.lookups[0].deadline;
    ++f.context.lease;
    CHECK(!gb_tray_service_resolved(&f.service, ticket, GB_BYTES_LITERAL(":1.old"), 7,
                                    (struct gb_bytes){}, 101));
    CHECK(!f.service.items.count && f.context.count == 2 &&
          f.context.lookups[1].deadline == deadline && f.context.lookups[1].id == ticket);
    CHECK(!gb_tray_service_resolved(&f.service, ticket, GB_BYTES_LITERAL(":1.new"), 8,
                                    (struct gb_bytes){}, 102));
    CHECK(f.service.items.count == 1);
    gb_bus_outbox_clear(&f.outbox);
    CHECK(!svc_request(&f, ":1.proxy", "/StatusNotifierWatcher", "", "RegisterStatusNotifierItem",
                       GB_BUS_BODY_STRING, "org.example.Pending", "", 52, false));
    uint64_t stale = f.context.lookups[f.context.count - 1].id;
    CHECK(!gb_bus_outbox_begin(&f.outbox));
    f.watch.owner_generation = 2;
    memcpy(f.watch.owner.bytes, ":1.other", 8);
    f.watch.owner.length = 8;
    CHECK(gb_tray_service_sync(&f.service, 1, &f.watch) == -GB_EBUSY && f.service.authority == 1 &&
          f.service.items.count == 1);
    CHECK(!gb_bus_outbox_abort(&f.outbox) && !gb_tray_service_sync(&f.service, 1, &f.watch));
    CHECK(!f.service.active && !f.service.items.count && !f.service.count);
    CHECK(!strcmp(svc_next(&f, 3, nullptr).error, "org.freedesktop.DBus.Error.NameHasNoOwner"));
    CHECK(!gb_tray_service_resolved(&f.service, stale, GB_BYTES_LITERAL(":1.new"), 8,
                                    (struct gb_bytes){}, 103) &&
          !f.outbox.count);
    f.watch.owner = f.watch.unique;
    f.watch.owner_generation = 3;
    CHECK(!gb_tray_service_sync(&f.service, 1, &f.watch));
    gb_bus_outbox_clear(&f.outbox);
    svc_encoding_failure = 2;
    (void)svc_register_item(&f, ":1.proxy", "org.example.Item", ":1.new", 53);
    CHECK(!f.service.items.count && !f.service.count);
    CHECK(!strcmp(svc_next(&f, 3, nullptr).error, "org.freedesktop.DBus.Error.NoMemory") &&
          !f.outbox.count);
    (void)svc_register_item(&f, ":1.proxy", "org.example.Item", ":1.new", 54);
    gb_bus_outbox_clear(&f.outbox);
    CHECK(!gb_bus_outbox_begin(&f.outbox));
    const struct gb_bus_message_spec foreign = {.kind = 4,
                                                .path = GB_BYTES_LITERAL("/Test"),
                                                .interface = GB_BYTES_LITERAL("org.gaybar.Test"),
                                                .member = GB_BYTES_LITERAL("Foreign")};
    const struct gb_bus_body foreign_body = {.kind = GB_BUS_BODY_STRING,
                                             .value.texts = {GB_BYTES_LITERAL("retained")}};
    CHECK(
        !gb_bus_outbox_push(&f.outbox, &f.calls, &foreign, &foreign_body, 1, f.service.authority));
    CHECK(gb_tray_service_owner_lost(&f.service, GB_BYTES_LITERAL("org.example.Item"),
                                     GB_BYTES_LITERAL(":1.new")) == -GB_EBUSY);
    CHECK(!f.service.items.count && f.outbox.staging && f.outbox.count == 1);
    CHECK(!gb_bus_outbox_commit(&f.outbox));
    CHECK(!strcmp(svc_next(&f, 4, "Foreign").text, "retained"));
    CHECK(!svc_request(&f, ":1.proxy", "/StatusNotifierWatcher", "", "RegisterStatusNotifierItem",
                       GB_BUS_BODY_STRING, "org.example.Timeout", "", 55, false));
    CHECK(!gb_tray_service_expire(&f.service, 599) && f.service.count == 1);
    CHECK(!gb_tray_service_expire(&f.service, 600) && !f.service.count);
    CHECK(!strcmp(svc_next(&f, 3, nullptr).error, "org.freedesktop.DBus.Error.NoReply"));
    svc_release(&f);
    svc_initialize(&f, sizeof(struct gb_tray_roster));
    (void)svc_register_item(&f, ":1.proxy", "org.example.Item", ":1.app", 56);
    CHECK(!f.service.items.count &&
          !strcmp(svc_next(&f, 3, nullptr).error, "org.freedesktop.DBus.Error.LimitsExceeded"));
    svc_release(&f);
}

static void svc_hosts_peer_and_arguments(void)
{
    struct svc_fixture f;
    svc_initialize(&f, 1 << 20);
    CHECK(!svc_request(&f, ":1.query", "/any/path", "org.freedesktop.DBus.Peer", "Ping",
                       GB_BUS_BODY_EMPTY, "", "", 61, false));
    CHECK(svc_next(&f, 2, nullptr).shape == GB_BUS_BODY_EMPTY);
    CHECK(!svc_request(&f, ":1.query", "/any/path", "org.freedesktop.DBus.Peer", "GetMachineId",
                       GB_BUS_BODY_EMPTY, "", "", 62, false));
    CHECK(!strcmp(svc_next(&f, 2, nullptr).text, "0123456789abcdef0123456789abcdef"));
    CHECK(!svc_request(&f, ":1.query", "/StatusNotifierWatcher",
                       "org.freedesktop.DBus.Introspectable", "Introspect", GB_BUS_BODY_EMPTY, "",
                       "", 63, false));
    CHECK(strstr(svc_next(&f, 2, nullptr).text, "invalidates"));
    CHECK(!svc_request(&f, ":1.query", "/StatusNotifierWatcher", "", "RegisterStatusNotifierItem",
                       GB_BUS_BODY_EMPTY, "", "", 64, false));
    CHECK(!strcmp(svc_next(&f, 3, nullptr).error, "org.freedesktop.DBus.Error.InvalidArgs") &&
          !f.service.count);
    CHECK(!svc_request(&f, ":1.query", "/wrong", "", "Get", GB_BUS_BODY_SS, "", "ProtocolVersion",
                       65, false));
    CHECK(!strcmp(svc_next(&f, 3, nullptr).error, "org.freedesktop.DBus.Error.UnknownObject"));
    CHECK(!svc_request(&f, ":1.query", "/StatusNotifierWatcher", "", "Missing", GB_BUS_BODY_EMPTY,
                       "", "", 66, true) &&
          !f.outbox.count);
    CHECK(!svc_request(&f, ":1.query", "/StatusNotifierWatcher", "", "GetAll", GB_BUS_BODY_STRING,
                       "", "", 67, true) &&
          !f.outbox.count);
    f.watch.done &= (uint16_t)~(1U << GB_TRAY_HOST_NAME);
    CHECK(!gb_tray_service_sync(&f.service, 1, &f.watch));
    (void)svc_next(&f, 4, "StatusNotifierHostUnregistered");
    CHECK(!svc_next(&f, 4, "PropertiesChanged").number);
    CHECK(!svc_request(&f, ":1.proxy", "/StatusNotifierWatcher", "", "RegisterStatusNotifierHost",
                       GB_BUS_BODY_STRING, "org.example.Host", "", 68, false));
    uint64_t ticket = f.context.lookups[f.context.count - 1].id;
    CHECK(!gb_tray_service_resolved(&f.service, ticket, GB_BYTES_LITERAL(":1.host"), 7,
                                    (struct gb_bytes){}, 101) &&
          f.service.hosts.count == 1);
    (void)svc_next(&f, 4, "StatusNotifierHostRegistered");
    CHECK(svc_next(&f, 4, "PropertiesChanged").number == 1);
    (void)svc_next(&f, 2, nullptr);
    CHECK(!gb_tray_service_owner_lost(&f.service, GB_BYTES_LITERAL("org.example.Host"),
                                      GB_BYTES_LITERAL(":1.host")));
    (void)svc_next(&f, 4, "StatusNotifierHostUnregistered");
    CHECK(!svc_next(&f, 4, "PropertiesChanged").number);
    f.watch.done &= (uint16_t)~(1U << GB_TRAY_MACHINE);
    CHECK(!gb_tray_service_sync(&f.service, 1, &f.watch));
    CHECK(!svc_request(&f, ":1.query", "/any", "", "GetMachineId", GB_BUS_BODY_EMPTY, "", "", 69,
                       false) &&
          f.service.count == 1);
    f.watch.done |= 1U << GB_TRAY_MACHINE;
    CHECK(!gb_tray_service_sync(&f.service, 1, &f.watch) && !f.service.count);
    CHECK(svc_next(&f, 2, nullptr).reply == 69);
    svc_release(&f);
}

static void run_tray_service(void)
{
    reset_alloc_faults();
    codec_mode = CODEC_SERVICE;
    svc_encoding_failure = 0;
    svc_live_messages = 0;
    svc_registrations_and_properties();
    svc_leases_epochs_and_failures();
    svc_hosts_peer_and_arguments();
}

/* ========================================================================== *
 * 14. tray_menu_model suite                                                  *
 * ========================================================================== */

struct mm_pkt_builder {
    uint8_t buf[2048];
    uint32_t len;
};

static struct gb_bus_span mm_put_str(struct mm_pkt_builder *b, const char *s)
{
    uint32_t n = (uint32_t)strlen(s);
    CHECK(b->len + n <= sizeof(b->buf));
    uint32_t off = b->len;
    if (n)
        memcpy(b->buf + off, s, n);
    b->len += n;
    return (struct gb_bus_span){off, n};
}

static void run_tray_menu_model(void)
{
    reset_alloc_faults();
    struct mm_pkt_builder pb = {};
    struct gb_bus_span s_standard = mm_put_str(&pb, "standard");
    struct gb_bus_span s_separator = mm_put_str(&pb, "separator");
    struct gb_bus_span s_submenu = mm_put_str(&pb, "submenu");
    struct gb_bus_span s_checkmark = mm_put_str(&pb, "checkmark");
    struct gb_bus_span s_radio = mm_put_str(&pb, "radio");
    struct gb_bus_span s_lbl_vpn = mm_put_str(&pb, "_Connect__VPN");
    struct gb_bus_span s_lbl_hidden = mm_put_str(&pb, "Hidden Secret");
    struct gb_bus_span s_lbl_sep_noise = mm_put_str(&pb, "Ignored Separator Text");
    struct gb_bus_span s_lbl_sub = mm_put_str(&pb, "Sub_menu");
    struct gb_bus_span s_lbl_n1 = mm_put_str(&pb, "_Nested One");
    struct gb_bus_span s_lbl_n2 = mm_put_str(&pb, "Nested Hidden");
    struct gb_bus_span s_lbl_deep_sub = mm_put_str(&pb, "Deep Menu");
    struct gb_bus_span s_lbl_deep_leaf = mm_put_str(&pb, "Deep Leaf");
    struct gb_bus_span s_lbl_quit = mm_put_str(&pb, "_Quit");
    struct gb_bus_span s_icon_secret = mm_put_str(&pb, "secret-icon");

    struct gb_bus_menu_node nodes[] = {
        {.id = 0,
         .parent = 0,
         .usable = GB_MENU_PROP_CHILDREN_DISPLAY,
         .children_display = s_submenu,
         .enabled = true,
         .visible = true},
        {.id = 10,
         .parent = 0,
         .usable = GB_MENU_PROP_TYPE | GB_MENU_PROP_LABEL | GB_MENU_PROP_ENABLED |
                   GB_MENU_PROP_VISIBLE | GB_MENU_PROP_TOGGLE_TYPE | GB_MENU_PROP_TOGGLE_STATE,
         .kind_text = s_standard,
         .label = s_lbl_vpn,
         .toggle_type = s_checkmark,
         .toggle_state = 1,
         .enabled = true,
         .visible = true},
        {.id = 12,
         .parent = 0,
         .usable =
             GB_MENU_PROP_TYPE | GB_MENU_PROP_LABEL | GB_MENU_PROP_VISIBLE | GB_MENU_PROP_ICON_NAME,
         .kind_text = s_standard,
         .label = s_lbl_hidden,
         .icon_name = s_icon_secret,
         .enabled = true,
         .visible = false},
        {.id = 15,
         .parent = 0,
         .usable = GB_MENU_PROP_TYPE | GB_MENU_PROP_LABEL,
         .kind_text = s_separator,
         .label = s_lbl_sep_noise,
         .enabled = true,
         .visible = true},
        {.id = 20,
         .parent = 0,
         .usable = GB_MENU_PROP_TYPE | GB_MENU_PROP_LABEL | GB_MENU_PROP_CHILDREN_DISPLAY,
         .kind_text = s_standard,
         .label = s_lbl_sub,
         .children_display = s_submenu,
         .enabled = true,
         .visible = true},
        {.id = 21,
         .parent = 4,
         .usable = GB_MENU_PROP_TYPE | GB_MENU_PROP_LABEL | GB_MENU_PROP_TOGGLE_TYPE |
                   GB_MENU_PROP_TOGGLE_STATE,
         .kind_text = s_standard,
         .label = s_lbl_n1,
         .toggle_type = s_radio,
         .toggle_state = 1,
         .enabled = true,
         .visible = true},
        {.id = 22,
         .parent = 4,
         .usable = GB_MENU_PROP_TYPE | GB_MENU_PROP_LABEL | GB_MENU_PROP_VISIBLE,
         .kind_text = s_standard,
         .label = s_lbl_n2,
         .enabled = true,
         .visible = false},
        {.id = 23,
         .parent = 4,
         .usable = GB_MENU_PROP_TYPE | GB_MENU_PROP_LABEL | GB_MENU_PROP_CHILDREN_DISPLAY,
         .kind_text = s_standard,
         .label = s_lbl_deep_sub,
         .children_display = s_submenu,
         .enabled = true,
         .visible = true},
        {.id = 24,
         .parent = 7,
         .usable = GB_MENU_PROP_TYPE | GB_MENU_PROP_LABEL,
         .kind_text = s_standard,
         .label = s_lbl_deep_leaf,
         .enabled = true,
         .visible = true},
        {.id = 30,
         .parent = 0,
         .usable = GB_MENU_PROP_TYPE | GB_MENU_PROP_LABEL | GB_MENU_PROP_ENABLED,
         .kind_text = s_standard,
         .label = s_lbl_quit,
         .enabled = false,
         .visible = true},
    };
    struct gb_bus_menu_view view = {
        .revision = 42,
        .nodes = nodes,
        .node_count = sizeof(nodes) / sizeof(nodes[0]),
    };

    struct gb_tray_menu_store store;
    gb_tray_menu_store_init(&store, 1u << 20, nullptr, nullptr);
    CHECK(gb_tray_menu_store_apply_layout(&store, 0, pb.buf, &view) == 1);
    CHECK(gb_tray_menu_store_item_count(&store) == 9);
    CHECK(store.published_count == 4 && !store.published_has_icons);
    {
        struct gb_tray_menu_item_view sub20;
        CHECK(gb_tray_menu_store_find(&store, 20, &sub20));
        struct gb_bytes col_arrow = gb_tray_menu_submenu_arrow(sub20.has_submenu, sub20.expanded);
        CHECK(col_arrow.length == 3 && !memcmp(col_arrow.data, "\xe2\x96\xb8", 3));
    }
    CHECK(gb_tray_menu_store_set_expanded(&store, 20, true) && store.published_count == 6);
    CHECK(gb_tray_menu_store_set_expanded(&store, 23, true) && store.published_count == 7);
    CHECK(gb_tray_menu_store_set_expanded(&store, 20, false) && store.published_count == 4);
    CHECK(gb_tray_menu_store_set_expanded(&store, 20, true) && store.published_count == 7);

    view.revision = 43;
    CHECK(gb_tray_menu_store_apply_layout(&store, 0, pb.buf, &view) == 1 && store.revision == 43 &&
          store.published_count == 7);

    struct gb_bus_menu_node sub_nodes[] = {
        nodes[4],
        {.id = 21,
         .parent = 0,
         .usable = nodes[5].usable,
         .kind_text = s_standard,
         .label = s_lbl_n1,
         .toggle_type = s_radio,
         .toggle_state = 1,
         .enabled = true,
         .visible = true},
        {.id = 23,
         .parent = 0,
         .usable = nodes[7].usable,
         .kind_text = s_standard,
         .label = s_lbl_deep_sub,
         .children_display = s_submenu,
         .enabled = true,
         .visible = true},
        {.id = 24,
         .parent = 2,
         .usable = nodes[8].usable,
         .kind_text = s_standard,
         .label = s_lbl_deep_leaf,
         .enabled = true,
         .visible = true},
    };
    struct gb_bus_menu_view sub_view = {
        .revision = 44,
        .nodes = sub_nodes,
        .node_count = sizeof(sub_nodes) / sizeof(sub_nodes[0]),
    };
    CHECK(gb_tray_menu_store_apply_layout(&store, 20, pb.buf, &sub_view) == 1 &&
          store.revision == 44 && store.published_count == 7);

    const struct gb_column_spec fields[] = {
        {GB_BYTES_LITERAL("id"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("parent_id"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("depth"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("label"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("raw_label"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("mnemonic"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("shortcut"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("enabled"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("visible"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("is_separator"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("has_submenu"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("toggle_type"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("toggle_state"), {}, GB_VALUE_F64, false},
        {GB_BYTES_LITERAL("disposition"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("icon_name"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("icon"), {}, GB_VALUE_IMAGE, true},
        {GB_BYTES_LITERAL("revision"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("expanded"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("closes_menu"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("display_label"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("interactive"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("disabled_item"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("submenu_arrow"), {}, GB_VALUE_TEXT, false}};
    enum { COLUMNS = sizeof(fields) / sizeof(*fields) };

    uint32_t size = 0;
    CHECK(!gb_model_size(fields, COLUMNS, store.published_count,
                         (uint32_t)store.published_text_bytes, &size));
    uint8_t *raw = __real_malloc(size);
    CHECK(raw != nullptr);
    struct gb_model_writer writer;
    struct gb_write_column cols[COLUMNS];
    CHECK(!gb_model_write_begin(&writer, raw, size, fields, cols, COLUMNS, store.published_count,
                                (uint32_t)store.published_text_bytes, 1000, 1));

    struct gb_tray_menu_cursor cur = {};
    gb_tray_menu_cursor_begin(&store, &cur);
    uint8_t disp_buf[256];
    uint32_t row = 0;
    struct gb_tray_menu_item_view iv;
    while (gb_tray_menu_cursor_next(&store, &cur, &iv)) {
        if (!iv.publish_visible)
            continue;
        CHECK(!gb_model_write_id(&writer, row, row + 1u));
        CHECK(!gb_model_write_u64(&writer, row, 0, (uint64_t)(uint32_t)iv.id));
        CHECK(!gb_model_write_u64(&writer, row, 1,
                                  iv.parent_id >= 0 ? (uint64_t)(uint32_t)iv.parent_id : 0));
        CHECK(!gb_model_write_u64(&writer, row, 2, iv.depth));
        CHECK(!gb_model_write_text(&writer, row, 3, iv.label));
        CHECK(!gb_model_write_text(&writer, row, 4, iv.raw_label));
        uint8_t mch = iv.mnemonic;
        CHECK(!gb_model_write_text(&writer, row, 5,
                                   (struct gb_bytes){mch ? &mch : nullptr, mch ? 1u : 0u}));
        CHECK(!gb_model_write_text(&writer, row, 6, iv.shortcut));
        CHECK(!gb_model_write_bool(&writer, row, 7, iv.effective_enabled));
        CHECK(!gb_model_write_bool(&writer, row, 8, iv.effective_visible));
        CHECK(!gb_model_write_bool(&writer, row, 9, iv.is_separator));
        CHECK(!gb_model_write_bool(&writer, row, 10, iv.has_submenu));
        CHECK(!gb_model_write_text(&writer, row, 11, iv.toggle_type));
        CHECK(!gb_model_write_f64(&writer, row, 12, (double)iv.toggle_state));
        CHECK(!gb_model_write_text(&writer, row, 13, iv.disposition));
        CHECK(!gb_model_write_text(&writer, row, 14, iv.icon_name));
        CHECK(!gb_model_write_u64(&writer, row, 16, store.revision));
        CHECK(!gb_model_write_bool(&writer, row, 17, iv.expanded));
        CHECK(!gb_model_write_bool(&writer, row, 18,
                                   iv.effective_enabled && !iv.is_separator && !iv.has_submenu));
        uint32_t dlen = gb_tray_menu_format_display_label(&iv, disp_buf);
        CHECK(!gb_model_write_text(&writer, row, 19, (struct gb_bytes){disp_buf, dlen}));
        CHECK(!gb_model_write_bool(&writer, row, 20, iv.effective_enabled && !iv.is_separator));
        CHECK(!gb_model_write_bool(&writer, row, 21, !iv.effective_enabled && !iv.is_separator));
        CHECK(!gb_model_write_text(&writer, row, 22,
                                   gb_tray_menu_submenu_arrow(iv.has_submenu, iv.expanded)));
        ++row;
    }
    CHECK(row == 7);

    struct gb_model *model = nullptr;
    struct gb_model_error merr = {};
    CHECK(!gb_model_prepare_bounded(&model, raw, size, 1u << 20, &merr));
    __real_free(raw);

    const char *expected_labels[7] = {
        "\xe2\x9c\x93 Connect_VPN",
        ("\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
         "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
         "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"),
        "Submenu",
        "  \xe2\x80\xa2 Nested One",
        "  Deep Menu",
        "    Deep Leaf",
        "Quit",
    };
    const char *expected_arrows[7] = {"", "", "\xe2\x96\xbe", "", "\xe2\x96\xbe", "", ""};
    const bool expected_closes[7] = {true, false, false, true, false, true, false};
    const bool expected_expanded[7] = {false, false, true, false, true, false, false};
    const bool expected_interactive[7] = {true, false, true, true, true, true, false};
    const bool expected_disabled[7] = {false, false, false, false, false, false, true};

    uint32_t dl_col = 0, cm_col = 0, ex_col = 0, ia_col = 0, di_col = 0, sa_col = 0;
    CHECK(!gb_model_find_column(model, GB_BYTES_LITERAL("display_label"), &dl_col) &&
          !gb_model_find_column(model, GB_BYTES_LITERAL("closes_menu"), &cm_col) &&
          !gb_model_find_column(model, GB_BYTES_LITERAL("expanded"), &ex_col) &&
          !gb_model_find_column(model, GB_BYTES_LITERAL("interactive"), &ia_col) &&
          !gb_model_find_column(model, GB_BYTES_LITERAL("disabled_item"), &di_col) &&
          !gb_model_find_column(model, GB_BYTES_LITERAL("submenu_arrow"), &sa_col));

    for (uint32_t i = 0; i < 7; ++i) {
        struct gb_model_value dl, cm, ex, ia, di, sa;
        CHECK(!gb_model_get(model, i, dl_col, &dl) && dl.present);
        CHECK(dl.text.length == strlen(expected_labels[i]) &&
              !memcmp(dl.text.data, expected_labels[i], dl.text.length));
        CHECK(!gb_model_get(model, i, cm_col, &cm) && cm.boolean == expected_closes[i]);
        CHECK(!gb_model_get(model, i, ex_col, &ex) && ex.boolean == expected_expanded[i]);
        CHECK(!gb_model_get(model, i, ia_col, &ia) && ia.boolean == expected_interactive[i]);
        CHECK(!gb_model_get(model, i, di_col, &di) && di.boolean == expected_disabled[i]);
        CHECK(!gb_model_get(model, i, sa_col, &sa) && sa.present &&
              sa.text.length == strlen(expected_arrows[i]) &&
              (!sa.text.length || !memcmp(sa.text.data, expected_arrows[i], sa.text.length)));
    }
    gb_model_release(model);

    struct gb_bus_menu_node upd_node = {.id = 12, .usable = GB_MENU_PROP_VISIBLE, .visible = true};
    struct gb_bus_menu_view upd_view = {.nodes = &upd_node, .node_count = 1};
    CHECK(gb_tray_menu_store_update_props(&store, pb.buf, &upd_view, nullptr) == 1 &&
          store.published_count == 8 && store.published_has_icons);

    struct gb_bus_menu_removed rem_icon = {.id = 12, .mask = GB_MENU_PROP_ICON_NAME};
    struct gb_bus_menu_view rem_view = {.removed = &rem_icon, .removed_count = 1};
    CHECK(gb_tray_menu_store_update_props(&store, pb.buf, &rem_view, nullptr) == 1 &&
          !store.published_has_icons);

    gb_tray_menu_store_release(&store);
}

/* ========================================================================== *
 * 15. tray_theme suite (live gaybar-pixels worker)                           *
 * ========================================================================== */

static unsigned tt_descriptors(void)
{
    DIR *directory = opendir("/proc/self/fd");
    CHECK(directory);
    unsigned n = 0;
    while (readdir(directory))
        ++n;
    CHECK(!closedir(directory));
    return n;
}

enum tt_wait_for { TT_READY, TT_RESULT, TT_CLOSED };

static void tt_await(struct gb_reactor *reactor, struct gb_pixel_service *service,
                     enum tt_wait_for wanted)
{
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_pixel_service_status status;
        CHECK(test_now() < end && !gb_pixel_service_progress(service) &&
              !gb_pixel_service_status(service, &status));
        if (wanted == TT_READY    ? status.ready
            : wanted == TT_RESULT ? status.pending
                                  : status.closed)
            return;
        CHECK(!status.closed);
        struct gb_io_event events[32];
        size_t count;
        CHECK(!gb_reactor_poll(reactor, events, 32, end, &count));
        for (size_t i = 0; i < count; ++i)
            CHECK(!gb_event_dispatch(&events[i]));
    }
}

static struct gb_pixel_service_result tt_job(struct gb_reactor *r, struct gb_pixel_service *s,
                                             enum gb_pixel_job kind, gb_pixel_handle handle,
                                             uint64_t argument, struct gb_bytes bytes)
{
    uint64_t sequence;
    CHECK(!gb_pixel_service_submit(s, kind, handle, argument, bytes, test_deadline(), &sequence));
    tt_await(r, s, TT_RESULT);
    struct gb_pixel_service_result result;
    CHECK(gb_pixel_service_next(s, &result) == 1 && result.sequence == sequence);
    return result;
}

static struct gb_pixel_service_result tt_query_icon(struct gb_reactor *r,
                                                    struct gb_pixel_service *s, const char *theme,
                                                    const char *name, const char *extra_dir,
                                                    uint16_t size, uint16_t scale)
{
    uint8_t buf[2048];
    uint8_t tlen = theme ? (uint8_t)strlen(theme) : 0;
    uint16_t nlen = (uint16_t)strlen(name);
    uint16_t elen = extra_dir ? (uint16_t)strlen(extra_dir) : 0;
    uint32_t total = GB_ICON_QUERY_HEADER + tlen + nlen + elen;
    CHECK(total <= sizeof(buf));
    gb_put_u32(buf, GB_ICON_QUERY_MAGIC);
    buf[4] = (uint8_t)size;
    buf[5] = (uint8_t)(size >> 8);
    buf[6] = (uint8_t)scale;
    buf[7] = (uint8_t)(scale >> 8);
    buf[8] = 0;
    buf[9] = tlen;
    buf[10] = (uint8_t)nlen;
    buf[11] = (uint8_t)(nlen >> 8);
    buf[12] = (uint8_t)elen;
    buf[13] = (uint8_t)(elen >> 8);
    buf[14] = buf[15] = 0;
    uint32_t off = GB_ICON_QUERY_HEADER;
    if (tlen) {
        memcpy(buf + off, theme, tlen);
        off += tlen;
    }
    memcpy(buf + off, name, nlen);
    off += nlen;
    if (elen)
        memcpy(buf + off, extra_dir, elen);

    struct gb_pixel_service_result beg =
        tt_job(r, s, GB_PIXEL_BEGIN_ENCODED, 0, total, (struct gb_bytes){});
    CHECK(!beg.status && beg.handle);
    for (uint32_t i = 0; i < total;) {
        uint32_t chunk = total - i < 64 ? total - i : 64;
        struct gb_pixel_service_result app =
            tt_job(r, s, GB_PIXEL_APPEND, beg.handle, 0, (struct gb_bytes){buf + i, chunk});
        CHECK(!app.status);
        i += chunk;
    }
    return tt_job(r, s, GB_PIXEL_FINISH, beg.handle, 0, (struct gb_bytes){});
}

static void tt_write_file(const char *base, const char *rel, const void *data, size_t len)
{
    char path[1024];
    CHECK(snprintf(path, sizeof(path), "%s/%s", base, rel) > 0);
    for (char *p = path + strlen(base) + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            CHECK(!mkdir(path, 0700) || errno == EEXIST);
            *p = '/';
        }
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    CHECK(fd >= 0 && write(fd, data, len) == (ssize_t)len && !close(fd));
}

static void tt_rm_tree(const char *path)
{
    DIR *d = opendir(path);
    CHECK(d);
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        char sub[1024];
        CHECK(snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name) > 0);
        struct stat st;
        CHECK(!lstat(sub, &st));
        if (S_ISDIR(st.st_mode))
            tt_rm_tree(sub);
        else
            CHECK(!unlink(sub));
    }
    CHECK(!closedir(d) && !rmdir(path));
}

static void run_tray_theme(void)
{
    reset_alloc_faults();
    char pixels_bin[PATH_MAX];
    gb_test_build_path(pixels_bin, sizeof(pixels_bin), "libexec/gaybar-pixels");

    unsigned before = tt_descriptors();
    char root[] = "/tmp/gaybar-icon-theme-XXXXXX";
    CHECK(mkdtemp(root));
    char icons_dir[512], pixmaps_dir[512], app_dir[512], env_dirs[1200];
    CHECK(snprintf(icons_dir, sizeof(icons_dir), "%s/icons", root) > 0 &&
          snprintf(pixmaps_dir, sizeof(pixmaps_dir), "%s/pixmaps", root) > 0 &&
          snprintf(app_dir, sizeof(app_dir), "%s/app-icons", root) > 0 && !mkdir(icons_dir, 0700) &&
          !mkdir(pixmaps_dir, 0700) && !mkdir(app_dir, 0700));

    const char custom_idx[] = "[Icon Theme]\nName=Custom\nInherits=parent,custom\n"
                              "Directories=scalable/apps,24x24@2/apps\n\n"
                              "[scalable/apps]\nSize=24\nMinSize=16\nMaxSize=256\nType=Scalable\n\n"
                              "[24x24@2/apps]\nSize=24\nScale=2\nType=Fixed\n";
    const char parent_idx[] = "[Icon Theme]\nName=Parent\nInherits=custom\n"
                              "Directories=22x22/status\n\n"
                              "[22x22/status]\nSize=22\nThreshold=2\nType=Threshold\n";
    const char hicolor_idx[] = "[Icon Theme]\nName=Hicolor\nDirectories=16x16/apps\n\n"
                               "[16x16/apps]\nSize=16\nType=Fixed\n";
    tt_write_file(icons_dir, "custom/index.theme", custom_idx, sizeof(custom_idx) - 1);
    tt_write_file(icons_dir, "parent/index.theme", parent_idx, sizeof(parent_idx) - 1);
    tt_write_file(icons_dir, "hicolor/index.theme", hicolor_idx, sizeof(hicolor_idx) - 1);

    const char svg_green[] = "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 8 8\">"
                             "<rect width=\"8\" height=\"8\" fill=\"#00cc44\"/></svg>";
    const char svg_blue[] = "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 8 8\">"
                            "<rect width=\"8\" height=\"8\" fill=\"#2266ee\"/></svg>";
    tt_write_file(icons_dir, "custom/scalable/apps/vector-app.svg", svg_green,
                  sizeof(svg_green) - 1);
    tt_write_file(icons_dir, "parent/22x22/status/battery-good.svg", svg_blue,
                  sizeof(svg_blue) - 1);
    tt_write_file(icons_dir, "hicolor/16x16/apps/fallback-app.png", cover_png, sizeof(cover_png));
    tt_write_file(pixmaps_dir, "legacy-pixmap.png", cover_png, sizeof(cover_png));
    tt_write_file(app_dir, "private-tray.svg", svg_green, sizeof(svg_green) - 1);
    char fifo_path[600];
    CHECK(snprintf(fifo_path, sizeof(fifo_path), "%s/fifo-icon.svg", pixmaps_dir) > 0 &&
          !mkfifo(fifo_path, 0600));

    CHECK(snprintf(env_dirs, sizeof(env_dirs), "%s:%s", icons_dir, pixmaps_dir) > 0 &&
          !setenv("GAYBAR_ICON_THEME", "custom", 1) && !setenv("GAYBAR_ICON_DIRS", env_dirs, 1));

    struct gb_reactor *r;
    struct gb_ring_config cfg = gb_ring_default_config();
    struct gb_ring_diagnostic diag;
    CHECK(!gb_reactor_create(&r, &cfg, &diag));
    struct gb_pixel_pool *pool;
    CHECK(!gb_pixel_pool_create(&pool, 4 << 20, 16));
    size_t base_pool_bytes = gb_pixel_pool_usage(pool).bytes;
    struct gb_preparer_limits limits = {4 << 20, 128, GB_PIXEL_JOB_REPLY};
    struct gb_pixel_service *s;
    CHECK(!gb_pixel_service_start(&s, r, 301, pixels_bin, &limits, 16, pool, test_deadline()));
    tt_await(r, s, TT_READY);

    struct gb_pixel_service_result res = tt_query_icon(r, s, nullptr, "vector-app", nullptr, 24, 2);
    CHECK(!res.status && res.asset && gb_pixel_asset_family(res.asset)->count == 2);
    struct gb_pixel_representation rep;
    CHECK(!gb_pixels_at(gb_pixel_asset_family(res.asset), 0, &rep) && rep.width == 24 &&
          rep.height == 24 && rep.pixels[0] == 0x00 && rep.pixels[1] == 0xcc &&
          rep.pixels[2] == 0x44 && rep.pixels[3] == 0xff);
    CHECK(!gb_pixels_at(gb_pixel_asset_family(res.asset), 1, &rep) && rep.width == 48 &&
          rep.height == 48 && rep.pixels[0] == 0x00 && rep.pixels[1] == 0xcc &&
          rep.pixels[2] == 0x44 && rep.pixels[3] == 0xff);
    gb_pixel_asset_release(res.asset);

    res = tt_query_icon(r, s, nullptr, "battery-good-symbolic", nullptr, 24, 1);
    CHECK(!res.status && res.asset);
    CHECK(!gb_pixels_at(gb_pixel_asset_family(res.asset), 0, &rep) && rep.width == 24 &&
          rep.height == 24 && rep.pixels[0] == 0x22 && rep.pixels[1] == 0x66 &&
          rep.pixels[2] == 0xee && rep.pixels[3] == 0xff);
    gb_pixel_asset_release(res.asset);

    res = tt_query_icon(r, s, nullptr, "fallback-app.png", nullptr, 24, 1);
    CHECK(!res.status && res.asset);
    CHECK(!gb_pixels_at(gb_pixel_asset_family(res.asset), 0, &rep) && rep.width == 3 &&
          rep.height == 2 && !memcmp(rep.pixels, cover_rgba, sizeof(cover_rgba)));
    gb_pixel_asset_release(res.asset);

    res = tt_query_icon(r, s, nullptr, "legacy-pixmap", nullptr, 24, 1);
    CHECK(!res.status && res.asset);
    gb_pixel_asset_release(res.asset);

    res = tt_query_icon(r, s, nullptr, "private-tray", app_dir, 20, 1);
    CHECK(!res.status && res.asset);
    CHECK(!gb_pixels_at(gb_pixel_asset_family(res.asset), 0, &rep) && rep.width == 20 &&
          rep.height == 20);
    gb_pixel_asset_release(res.asset);

    const char legacy_xpm[] = "/* XPM */\nstatic char *x[] = {\n\"2 2 2 1\",\n\". c None\",\n"
                              "\"# c #cc4488\",\n\"#.\",\n\".#\"\n};\n";
    tt_write_file(pixmaps_dir, "legacy-xpm.xpm", legacy_xpm, sizeof(legacy_xpm) - 1);
    res = tt_query_icon(r, s, nullptr, "legacy-xpm", nullptr, 24, 1);
    CHECK(!res.status && res.asset);
    CHECK(!gb_pixels_at(gb_pixel_asset_family(res.asset), 0, &rep) && rep.width == 2 &&
          rep.height == 2 && rep.pixels[0] == 0xcc && rep.pixels[1] == 0x44 &&
          rep.pixels[2] == 0x88 && rep.pixels[3] == 0xff && rep.pixels[7] == 0x00);
    gb_pixel_asset_release(res.asset);

    char deep_rel[400], deep_abs[512];
    int dn = snprintf(deep_rel, sizeof(deep_rel),
                      "nix-store-0123456789abcdef0123456789abcdef-very-long-application-package-"
                      "name-for-desktop-tray-icons/share/icons/hicolor/scalable/apps/nested-subdir-"
                      "for-long-store-paths-beyond-255-bytes/"
                      "org.example.VeryLongApplicationIdentifierForWaylandTrayIcon.svg");
    CHECK(dn > 235 && (size_t)dn < sizeof(deep_rel));
    tt_write_file(root, deep_rel, svg_green, sizeof(svg_green) - 1);
    int an = snprintf(deep_abs, sizeof(deep_abs), "%s/%s", root, deep_rel);
    CHECK(an > 260 && (size_t)an < sizeof(deep_abs));
    res = tt_query_icon(r, s, nullptr, deep_abs, nullptr, 16, 2);
    CHECK(!res.status && res.asset && gb_pixel_asset_family(res.asset)->count == 2);
    CHECK(!gb_pixels_at(gb_pixel_asset_family(res.asset), 0, &rep) && rep.width == 16 &&
          rep.height == 16);
    CHECK(!gb_pixels_at(gb_pixel_asset_family(res.asset), 1, &rep) && rep.width == 32 &&
          rep.height == 32);
    gb_pixel_asset_release(res.asset);

    char music_dir[512];
    CHECK(snprintf(music_dir, sizeof(music_dir), "%s/music", root) > 0 && !mkdir(music_dir, 0700));
    tt_write_file(music_dir, "Artist/Album/cover.png", cover_png, sizeof(cover_png));
    {
        uint8_t cbuf[512];
        const char *song_uri = "Artist/Album/01 - Track.flac";
        uint16_t ulen = (uint16_t)strlen(song_uri), mlen = (uint16_t)strlen(music_dir);
        uint32_t ctotal = GB_ICON_QUERY_HEADER + ulen + mlen;
        gb_put_u32(cbuf, GB_ICON_QUERY_MAGIC);
        cbuf[4] = 24;
        cbuf[5] = 0;
        cbuf[6] = 1;
        cbuf[7] = 0;
        cbuf[8] = 1;
        cbuf[9] = 0;
        cbuf[10] = (uint8_t)ulen;
        cbuf[11] = (uint8_t)(ulen >> 8);
        cbuf[12] = (uint8_t)mlen;
        cbuf[13] = (uint8_t)(mlen >> 8);
        cbuf[14] = cbuf[15] = 0;
        memcpy(cbuf + GB_ICON_QUERY_HEADER, song_uri, ulen);
        memcpy(cbuf + GB_ICON_QUERY_HEADER + ulen, music_dir, mlen);
        struct gb_pixel_service_result beg =
            tt_job(r, s, GB_PIXEL_BEGIN_ENCODED, 0, ctotal, (struct gb_bytes){});
        CHECK(!beg.status && beg.handle);
        CHECK(
            !tt_job(r, s, GB_PIXEL_APPEND, beg.handle, 0, (struct gb_bytes){cbuf, ctotal}).status);
        res = tt_job(r, s, GB_PIXEL_FINISH, beg.handle, 0, (struct gb_bytes){});
        CHECK(!res.status && res.asset);
        CHECK(!gb_pixels_at(gb_pixel_asset_family(res.asset), 0, &rep) && rep.width == 3 &&
              rep.height == 2);
        gb_pixel_asset_release(res.asset);
    }

    res = tt_query_icon(r, s, nullptr, "fifo-icon", nullptr, 24, 1);
    CHECK(res.status == -ENOENT && !res.asset);
    res = tt_query_icon(r, s, nullptr, "../etc/passwd", nullptr, 24, 1);
    CHECK(res.status == -EINVAL && !res.asset);
    res = tt_query_icon(r, s, nullptr, "does-not-exist-anywhere", nullptr, 24, 1);
    CHECK(res.status == -ENOENT && !res.asset);

    CHECK(!gb_pixel_service_stop(s, test_deadline()));
    tt_await(r, s, TT_CLOSED);
    CHECK(!gb_pixel_service_destroy(&s));

    char cfg_dir[512];
    CHECK(snprintf(cfg_dir, sizeof(cfg_dir), "%s/xdg-config", root) > 0 && !mkdir(cfg_dir, 0700));
    const char gtk_ini[] = "[Settings]\ngtk-icon-theme-name = parent\n";
    tt_write_file(cfg_dir, "gtk-3.0/settings.ini", gtk_ini, sizeof(gtk_ini) - 1);
    CHECK(!unsetenv("GAYBAR_ICON_THEME") && !unsetenv("ICON_THEME") &&
          !setenv("XDG_CONFIG_HOME", cfg_dir, 1));
    CHECK(!gb_pixel_service_start(&s, r, 302, pixels_bin, &limits, 16, pool, test_deadline()));
    tt_await(r, s, TT_READY);
    res = tt_query_icon(r, s, nullptr, "battery-good", nullptr, 22, 1);
    CHECK(!res.status && res.asset);
    gb_pixel_asset_release(res.asset);
    CHECK(!gb_pixel_service_stop(s, test_deadline()));
    tt_await(r, s, TT_CLOSED);
    CHECK(!gb_pixel_service_destroy(&s));

    CHECK(!gb_pixel_service_start(&s, r, 303, pixels_bin, &limits, 16, pool, test_deadline()) &&
          !gb_pixel_service_set_theme(s, "custom", env_dirs));
    tt_await(r, s, TT_READY);
    res = tt_query_icon(r, s, nullptr, "vector-app", nullptr, 16, 1);
    CHECK(!res.status && res.asset);
    gb_pixel_asset_release(res.asset);

    CHECK(!gb_pixel_service_stop(s, test_deadline()));
    tt_await(r, s, TT_CLOSED);
    CHECK(!gb_pixel_service_destroy(&s) && !gb_pixel_pool_usage(pool).files &&
          gb_pixel_pool_usage(pool).bytes == base_pool_bytes);
    gb_pixel_pool_release(pool);
    CHECK(!gb_reactor_destroy(&r));
    (void)unsetenv("GAYBAR_ICON_DIRS");
    tt_rm_tree(root);
    CHECK(tt_descriptors() == before);
}

int main(void)
{
    run_bus_transport();
    run_bus_calls();
    run_bus_outbox();
    run_bus_owners();
    run_tray_roster();
    run_tray_state();
    run_tray_host();
    run_tray_items();
    run_tray_icons();
    run_tray_config();
    run_tray_actions();
    run_tray_owner_clients();
    run_tray_watch();
    run_tray_service();
    run_tray_menu_model();
    run_tray_theme();
    puts("tray unit suite: bus transport/calls/outbox/owners, roster/state/host/items, "
         "icons/config/actions/owner_clients/watch/service, menu model and XDG icon themes passed");
    return 0;
}
