#include "protocol/error.h"
#include "protocol/mpd.h"
#include "protocol/utf8.h"
#include "providers/mpd.c"
#include "providers/mpd_control.h"
#include "providers/mpd_data.h"
#include "support.h"
#include "worker/wire.h"

#include <stdlib.h>
#include <string.h>

/* ---- allocator wrap for mpd_data_fault ----------------------------------- */

void *__real_malloc(size_t size);
void *__real_calloc(size_t nmemb, size_t size);
void *__real_realloc(void *ptr, size_t size);
void __real_free(void *ptr);

void *__wrap_malloc(size_t size);
void *__wrap_calloc(size_t nmemb, size_t size);
void *__wrap_realloc(void *ptr, size_t size);
void __wrap_free(void *ptr);

static bool fault_tracking;
static struct {
    void *pointer;
    size_t size;
} fault_allocations[16];
static size_t fault_retained, fault_ceiling;
static unsigned fault_calls, fault_fail_at;

void *__wrap_malloc(size_t size)
{
    if (!fault_tracking)
        return __real_malloc(size);
    return __wrap_realloc(nullptr, size);
}

void *__wrap_calloc(size_t nmemb, size_t size)
{
    if (!fault_tracking)
        return __real_calloc(nmemb, size);
    void *p = __wrap_realloc(nullptr, nmemb * size);
    if (p)
        memset(p, 0, nmemb * size);
    return p;
}

void *__wrap_realloc(void *old, size_t size)
{
    if (!fault_tracking)
        return __real_realloc(old, size);
    CHECK(size > 0);
    if (++fault_calls == fault_fail_at)
        return nullptr;
    unsigned slot = 0;
    while (slot < 16 && fault_allocations[slot].pointer != old)
        ++slot;
    CHECK(slot < 16);
    void *next = __real_realloc(old, size);
    CHECK(next);
    fault_retained = fault_retained - fault_allocations[slot].size + size;
    CHECK(fault_retained <= fault_ceiling);
    fault_allocations[slot].pointer = next;
    fault_allocations[slot].size = size;
    return next;
}

void __wrap_free(void *pointer)
{
    if (!fault_tracking) {
        __real_free(pointer);
        return;
    }
    if (!pointer)
        return;
    unsigned slot = 0;
    while (slot < 16 && fault_allocations[slot].pointer != pointer)
        ++slot;
    CHECK(slot < 16);
    fault_retained -= fault_allocations[slot].size;
    fault_allocations[slot].pointer = nullptr;
    fault_allocations[slot].size = 0;
    __real_free(pointer);
}

/* ---- Wasm host import stubs for mpd.c whitebox unit ---------------------- */

int32_t gb_import_emit(const void *bytes, uint32_t length);
uint64_t gb_import_clock(void);

int32_t gb_import_emit(const void *bytes, uint32_t length)
{
    (void)bytes;
    (void)length;
    return -GB_ENOTSUP;
}

uint64_t gb_import_clock(void)
{
    return test_now();
}

/* ---- 1. mpd_wire_test ---------------------------------------------------- */

struct wire_capture {
    struct gb_buffer text, binary;
    uint32_t pairs, lists, done, hello, begin, end, ack;
    uint32_t owner, error;
    uint64_t binary_size;
    struct gb_mpd_wire *wire;
};

static int wire_collect(void *owner, const struct gb_mpd_record *record)
{
    struct wire_capture *c = owner;
    if (c->wire) {
        uint32_t consumed;
        CHECK(gb_mpd_wire_reset(c->wire) == -GB_EBUSY &&
              gb_mpd_wire_feed(c->wire, (struct gb_bytes){}, 1, nullptr, nullptr, &consumed) ==
                  -GB_EBUSY);
    }
    if (record->kind == GB_MPD_HELLO) {
        CHECK(record->version.major == 0 && record->version.minor == 24 &&
              record->version.patch == 18);
        ++c->hello;
    } else if (record->kind == GB_MPD_PAIR) {
        CHECK(record->command == c->lists);
        CHECK(gb_buffer_append(&c->text, record->key.data, record->key.length) == 0 &&
              gb_buffer_append(&c->text, "=", 1) == 0 &&
              gb_buffer_append(&c->text, record->value.data, record->value.length) == 0 &&
              gb_buffer_append(&c->text, "\n", 1) == 0);
        ++c->pairs;
    } else if (record->kind == GB_MPD_BINARY_BEGIN) {
        ++c->begin;
        c->binary_size = record->binary.size;
    } else if (record->kind == GB_MPD_BINARY_DATA) {
        CHECK(record->binary.size == c->binary_size && record->binary.offset == c->binary.length &&
              gb_buffer_append(&c->binary, record->value.data, record->value.length) == 0);
    } else if (record->kind == GB_MPD_BINARY_END) {
        CHECK(record->binary.size == c->binary_size && record->binary.offset == c->binary.length);
        ++c->end;
    } else if (record->kind == GB_MPD_LIST_OK) {
        CHECK(record->command == c->lists);
        ++c->lists;
    } else if (record->kind == GB_MPD_OK) {
        CHECK(record->command == c->lists);
        ++c->done;
    } else {
        CHECK(record->kind == GB_MPD_ACK);
        ++c->ack;
        c->owner = record->command;
        c->error = record->error;
    }
    return 0;
}

static void wire_hello(struct gb_mpd_wire *w)
{
    uint32_t used;
    CHECK(gb_mpd_wire_begin(w, GB_MPD_GREETING, 1) == 0 &&
          gb_mpd_wire_feed(w, GB_BYTES_LITERAL("OK MPD 0.24.18\n"), 16, nullptr, nullptr, &used) ==
              1 &&
          used == 15);
}

static void wire_split(bool list, const uint8_t *input, uint32_t length, uint32_t split_at)
{
    struct gb_mpd_wire w;
    gb_mpd_wire_init(&w, 1 << 20);
    wire_hello(&w);
    struct wire_capture c = {.text.limit = 1 << 20, .binary.limit = 1 << 20, .wire = &w};
    CHECK(gb_mpd_wire_begin(&w, list ? GB_MPD_LIST : GB_MPD_SINGLE, list ? 3 : 1) == 0);
    uint32_t at = 0;
    int result = 0;
    while (at < length) {
        uint32_t size = at < split_at ? split_at - at : length - at;
        uint32_t used;
        result =
            gb_mpd_wire_feed(&w, (struct gb_bytes){input + at, size}, 1, wire_collect, &c, &used);
        CHECK(result >= 0 && used && used <= size);
        at += used;
        CHECK((result == 1) == (at == length));
    }
    CHECK(result == 1 && c.done == 1 && !c.ack && gb_mpd_wire_eof(&w) == 0 &&
          c.lists == (list ? 3u : 0u));
    if (list) {
        CHECK(c.pairs == 4 &&
              c.text.length == sizeof("songid=7\nArtist=A\nArtist=B\nsongid=7\n") - 1 &&
              !memcmp(c.text.data, "songid=7\nArtist=A\nArtist=B\nsongid=7\n", c.text.length));
    } else {
        CHECK(c.pairs == 2 && c.begin == 1 && c.end == 1 && c.binary_size == 12 &&
              c.binary.length == 12 && !memcmp(c.binary.data, "OK\nACK\0\nxyz!", 12));
    }
    gb_buffer_free(&c.text);
    gb_buffer_free(&c.binary);
    gb_mpd_wire_destroy(&w);
}

static void wire_invalid(const char *text, enum gb_mpd_plan plan, uint32_t count)
{
    struct gb_mpd_wire w;
    gb_mpd_wire_init(&w, 1 << 20);
    if (plan != GB_MPD_GREETING)
        wire_hello(&w);
    CHECK(gb_mpd_wire_begin(&w, plan, count) == 0);
    uint32_t used;
    CHECK(gb_mpd_wire_feed(&w, (struct gb_bytes){(const uint8_t *)text, (uint32_t)strlen(text)},
                           100, nullptr, nullptr, &used) < 0);
    CHECK(w.error && gb_mpd_wire_eof(&w) == w.error && gb_mpd_wire_reset(&w) == 0);
    wire_hello(&w);
    gb_mpd_wire_destroy(&w);
}

static void run_mpd_wire(void)
{
    static const uint8_t snapshot[] =
        "songid: 7\nlist_OK\nArtist: A\nArtist: B\nlist_OK\nsongid: 7\nlist_OK\nOK\n";
    static const uint8_t art[] = "size: 12\nbinary: 12\nOK\nACK\0\nxyz!\ntype: image/test\nOK\n";
    for (uint32_t i = 0; i < sizeof(snapshot); ++i)
        wire_split(true, snapshot, sizeof(snapshot) - 1, i);
    for (uint32_t i = 0; i < sizeof(art); ++i)
        wire_split(false, art, sizeof(art) - 1, i);

    for (unsigned failed = 0; failed < 3; ++failed) {
        char text[256] = {0};
        for (unsigned i = 0; i < failed; ++i)
            strcat(text, "list_OK\n");
        CHECK(snprintf(text + strlen(text), sizeof(text) - strlen(text),
                       "ACK [50@%u] {currentsong} missing\n", failed) > 0);
        size_t n = strlen(text);
        for (size_t split_at = 0; split_at < n; ++split_at) {
            struct gb_mpd_wire w;
            gb_mpd_wire_init(&w, 1024);
            wire_hello(&w);
            CHECK(gb_mpd_wire_begin(&w, GB_MPD_LIST, 3) == 0);
            struct wire_capture c = {0};
            uint32_t used;
            int r = 0;
            if (split_at) {
                r = gb_mpd_wire_feed(&w, (struct gb_bytes){(uint8_t *)text, (uint32_t)split_at},
                                     100, wire_collect, &c, &used);
                CHECK(!r && used == split_at);
            }
            r = gb_mpd_wire_feed(
                &w, (struct gb_bytes){(uint8_t *)text + split_at, (uint32_t)(n - split_at)}, 100,
                wire_collect, &c, &used);
            CHECK(r == 1 && c.ack == 1 && c.owner == failed && c.lists == failed && c.error == 50 &&
                  !c.done);
            gb_mpd_wire_destroy(&w);
        }
    }

    {
        struct gb_buffer output = {.limit = 1024};
        struct gb_bytes args[] = {GB_BYTES_LITERAL("a\"b\\c"), GB_BYTES_LITERAL(""),
                                  GB_BYTES_LITERAL("λ\t\r")};
        CHECK(gb_mpd_command(&output, GB_BYTES_LITERAL("command"), args, 3) == 0);
        const char expected[] = "command \"a\\\"b\\\\c\" \"\" \"λ\t\r\"\n";
        CHECK(output.length == sizeof(expected) - 1 &&
              !memcmp(output.data, expected, output.length));
        uint32_t old = output.length;
        CHECK(gb_mpd_command(&output, GB_BYTES_LITERAL("bad name"), nullptr, 0) == -GB_EINVAL &&
              output.length == old);
        struct gb_bytes bad[] = {GB_BYTES_LITERAL("new\ncommand"), GB_BYTES_LITERAL("nul\0inside")};
        for (unsigned i = 0; i < 2; ++i)
            CHECK(gb_mpd_command(&output, GB_BYTES_LITERAL("password"), &bad[i], 1) == -GB_EINVAL &&
                  output.length == old);
        struct gb_bytes alias = {output.data, 3};
        CHECK(gb_mpd_command(&output, GB_BYTES_LITERAL("x"), &alias, 1) == -GB_EINVAL &&
              output.length == old);
        output.limit = old + 4;
        CHECK(gb_mpd_command(&output, GB_BYTES_LITERAL("test"), nullptr, 0) == -GB_EMSGSIZE &&
              output.length == old);
        gb_buffer_free(&output);
    }

    {
        const uint8_t bytes[] = "binary: 12\nOK\nACK\0\nxyz!\nOK\n";
        for (uint32_t end = 0; end < sizeof(bytes); ++end) {
            struct gb_mpd_wire w;
            gb_mpd_wire_init(&w, 1024);
            wire_hello(&w);
            CHECK(gb_mpd_wire_begin(&w, GB_MPD_SINGLE, 1) == 0);
            uint32_t used;
            int r =
                gb_mpd_wire_feed(&w, (struct gb_bytes){bytes, end}, 100, nullptr, nullptr, &used);
            CHECK(r == (end == sizeof(bytes) - 1) && used == end);
            CHECK(gb_mpd_wire_eof(&w) == (end == sizeof(bytes) - 1 ? 0 : -GB_EPROTO));
            gb_mpd_wire_destroy(&w);
        }
        for (unsigned byte = 0; byte < 12; ++byte) {
            for (unsigned value = 0; value < 256; ++value) {
                uint8_t altered[sizeof(bytes) - 1];
                memcpy(altered, bytes, sizeof(altered));
                altered[sizeof("binary: 12\n") - 1 + byte] = (uint8_t)value;
                struct gb_mpd_wire w;
                gb_mpd_wire_init(&w, 1024);
                wire_hello(&w);
                struct wire_capture c = {.binary.limit = 12};
                CHECK(gb_mpd_wire_begin(&w, GB_MPD_SINGLE, 1) == 0);
                for (uint32_t i = 0; i < sizeof(altered); ++i) {
                    uint32_t used;
                    CHECK(gb_mpd_wire_feed(&w, (struct gb_bytes){altered + i, 1}, 1, wire_collect,
                                           &c, &used) == (i + 1 == sizeof(altered)) &&
                          used == 1);
                }
                CHECK(c.binary.length == 12 &&
                      !memcmp(c.binary.data, altered + sizeof("binary: 12\n") - 1, 12));
                gb_buffer_free(&c.binary);
                gb_mpd_wire_destroy(&w);
            }
        }
        const char long_line[] = "Artist: 1234567890123456789\n";
        for (uint32_t split_at = 0; split_at < sizeof(long_line) - 1; ++split_at) {
            struct gb_mpd_wire w;
            gb_mpd_wire_init(&w, 14);
            wire_hello(&w);
            CHECK(gb_mpd_wire_begin(&w, GB_MPD_SINGLE, 1) == 0);
            uint64_t start = w.offset;
            uint32_t used;
            int r = 0;
            if (split_at)
                r = gb_mpd_wire_feed(&w, (struct gb_bytes){(const uint8_t *)long_line, split_at},
                                     100, nullptr, nullptr, &used);
            if (!r)
                r = gb_mpd_wire_feed(&w,
                                     (struct gb_bytes){(const uint8_t *)long_line + split_at,
                                                       (uint32_t)sizeof(long_line) - 1 - split_at},
                                     100, nullptr, nullptr, &used);
            CHECK(r == -GB_EMSGSIZE && w.error_offset == start);
            gb_mpd_wire_destroy(&w);
        }
        struct gb_mpd_wire w;
        gb_mpd_wire_init(&w, 32);
        wire_hello(&w);
        CHECK(!w.line.capacity && gb_mpd_wire_begin(&w, GB_MPD_SINGLE, 1) == 0);
        uint32_t used;
        CHECK(gb_mpd_wire_feed(&w, GB_BYTES_LITERAL("binary: 0\n\nOK\n"), 10, nullptr, nullptr,
                               &used) == 1 &&
              !w.line.capacity);
        CHECK(gb_mpd_wire_begin(&w, GB_MPD_SINGLE, 1) == 0 &&
              gb_mpd_wire_feed(&w, GB_BYTES_LITERAL("OK\n"), 0, nullptr, nullptr, &used) ==
                  -GB_EINVAL &&
              !used && !w.error);
        CHECK(gb_mpd_wire_feed(&w, GB_BYTES_LITERAL("OK\n"), 1, nullptr, nullptr, &used) == 1);
        gb_mpd_wire_destroy(&w);
    }

    wire_invalid("OK\n", GB_MPD_LIST, 3);
    wire_invalid("list_OK\nlist_OK\n", GB_MPD_LIST, 1);
    wire_invalid("list_OK\nArtist: unexpected\n", GB_MPD_LIST, 1);
    wire_invalid("list_OK\nACK [50@0] {x} wrong owner\n", GB_MPD_LIST, 3);
    wire_invalid("ACK [2@3] {x} nonexistent owner\n", GB_MPD_LIST, 3);
    wire_invalid("ACK [2x0] {x} invalid\n", GB_MPD_SINGLE, 1);
    wire_invalid("ACK [4294967296@0] {x} overflow\n", GB_MPD_SINGLE, 1);
    wire_invalid("binary: 18446744073709551616\n", GB_MPD_SINGLE, 1);
    wire_invalid("binary: 0\nx", GB_MPD_SINGLE, 1);
    wire_invalid("binary: 1\nx!", GB_MPD_SINGLE, 1);
    wire_invalid("list_OK\n", GB_MPD_SINGLE, 1);
    wire_invalid("OK MPD 0.24\n", GB_MPD_GREETING, 1);
    wire_invalid("OK MPD 0.24.1junk\n", GB_MPD_GREETING, 1);
    wire_invalid("OK\r\n", GB_MPD_SINGLE, 1);

    struct gb_mpd_wire w;
    gb_mpd_wire_init(&w, 1 << 20);
    wire_hello(&w);
    uint32_t used;
    CHECK(gb_mpd_wire_begin(&w, GB_MPD_SINGLE, 1) == 0 &&
          gb_mpd_wire_feed(&w, GB_BYTES_LITERAL("ACKnowledged: ordinary\nOK\nOK\n"), 100, nullptr,
                           nullptr, &used) == 1 &&
          used == 26);
    CHECK(gb_mpd_wire_begin(&w, GB_MPD_SINGLE, 1) == 0 &&
          gb_mpd_wire_feed(&w, GB_BYTES_LITERAL("binary: 9\nabc"), 100, nullptr, nullptr, &used) ==
              0 &&
          gb_mpd_wire_eof(&w) == -GB_EPROTO);
    CHECK(gb_mpd_wire_reset(&w) == 0);
    wire_hello(&w);
    CHECK(gb_mpd_wire_begin(&w, GB_MPD_LIST, 0) == 0 &&
          gb_mpd_wire_feed(&w, GB_BYTES_LITERAL("OK\n"), 1, nullptr, nullptr, &used) == 1);
    CHECK(gb_mpd_wire_begin(&w, GB_MPD_SINGLE, 1) == 0);
    w.offset = UINT64_MAX - 3;
    CHECK(gb_mpd_wire_feed(&w, GB_BYTES_LITERAL("OK\ntrailing"), 10, nullptr, nullptr, &used) ==
              1 &&
          used == 3 && w.offset == UINT64_MAX);
    gb_mpd_wire_destroy(&w);
}

/* ---- 2. mpd_control_test ------------------------------------------------- */

static uint8_t ctrl_image[1024];
static uint64_t ctrl_observed_connection = 41;

static struct gb_action ctrl_make(const char *name, enum gb_mpd_control_kind kind, uint64_t value,
                                  enum gb_config_kind value_kind, bool extra)
{
    struct gb_config_value nodes[7] = {{.kind = GB_CONFIG_TABLE, .children.first = 1}};
    uint32_t count = 1;
    nodes[count++] = (struct gb_config_value){
        .key = GB_BYTES_LITERAL("connection"), .kind = GB_CONFIG_U64, .bits = 41};
    if (kind == GB_MPD_VOLUME_DELTA || kind == GB_MPD_VOLUME_SCROLL)
        nodes[count++] = (struct gb_config_value){
            .key = GB_BYTES_LITERAL("delta"), .kind = value_kind, .bits = value};
    if (kind == GB_MPD_SEEK_DELTA)
        nodes[count++] = (struct gb_config_value){
            .key = GB_BYTES_LITERAL("delta_ns"), .kind = value_kind, .bits = value};
    if (gb_mpd_control_has_output(kind))
        nodes[count++] = (struct gb_config_value){
            .key = GB_BYTES_LITERAL("output_id"), .kind = value_kind, .bits = value};
    if (kind == GB_MPD_SEEK_ID)
        nodes[count++] = (struct gb_config_value){
            .key = GB_BYTES_LITERAL("position_ns"), .kind = value_kind, .bits = value};
    nodes[count++] = (struct gb_config_value){
        .key = GB_BYTES_LITERAL("session"), .kind = GB_CONFIG_U64, .bits = 37};
    if (gb_mpd_control_has_song(kind))
        nodes[count++] = (struct gb_config_value){.key = GB_BYTES_LITERAL("song_connection"),
                                                  .kind = GB_CONFIG_U64,
                                                  .bits = ctrl_observed_connection};
    if (gb_mpd_control_has_song(kind))
        nodes[count++] = (struct gb_config_value){
            .key = GB_BYTES_LITERAL("song_id"), .kind = GB_CONFIG_U64, .bits = UINT64_MAX};
    if (kind >= GB_MPD_SET_VOLUME && kind <= GB_MPD_SET_CONSUME)
        nodes[count++] = (struct gb_config_value){
            .key = GB_BYTES_LITERAL("value"), .kind = value_kind, .bits = value};
    if (extra)
        nodes[count++] =
            (struct gb_config_value){.key = GB_BYTES_LITERAL("wrong"), .kind = GB_CONFIG_BOOL};
    nodes[0].children.count = count - 1;
    uint32_t length, name_length = (uint32_t)strlen(name);
    gb_put_u32(ctrl_image, name_length);
    memcpy(ctrl_image + 4, name, name_length);
    CHECK(gb_config_encode(ctrl_image + 4 + name_length, sizeof(ctrl_image) - 4 - name_length,
                           nodes, count, 0, &length, nullptr) == 0);
    struct gb_action action;
    CHECK(gb_action_open(&action, (struct gb_bytes){ctrl_image, 4 + name_length + length}) == 0);
    return action;
}

static void run_mpd_control(void)
{
    static const struct {
        const char *name, *wire;
        uint64_t value;
    } cases[] = {
        {"pause", "pause \"1\"\n", 0},
        {"resume", "pause \"0\"\n", 0},
        {"toggle", "play\n", 0},
        {"stop", "stop\n", 0},
        {"next", "next\n", 0},
        {"previous", "previous\n", 0},
        {"play", "playid \"18446744073709551615\"\n", 0},
        {"seek", "seekid \"18446744073709551615\" \"18446744073.709551615\"\n", UINT64_MAX},
        {"delete", "deleteid \"18446744073709551615\"\n", 0},
        {"volume", "setvol \"100\"\n", 100},
        {"repeat", "repeat \"1\"\n", 1},
        {"random", "random \"1\"\n", 1},
        {"single", "single \"oneshot\"\n", 2},
        {"consume", "consume \"oneshot\"\n", 2},
        {"enable_output", "enableoutput \"3\"\n", 3},
        {"disable_output", "disableoutput \"4\"\n", 4},
        {"toggle_output", "toggleoutput \"5\"\n", 5},
        {"reconnect", "", 0},
        {"volume_delta", "", (uint64_t)(int64_t)-15},
        {"seek_delta", "", (uint64_t)(int64_t)-5'000'000'000},
        {"volume_scroll", "", (uint64_t)(int64_t)-120}};
    static_assert(sizeof(cases) / sizeof(*cases) == GB_MPD_CONTROL_COUNT);
    struct gb_buffer output = {.limit = 4096};
    for (unsigned i = 0; i < GB_MPD_CONTROL_COUNT; ++i) {
        enum gb_mpd_control_kind kind = (enum gb_mpd_control_kind)i;
        enum gb_config_kind type = kind == GB_MPD_SET_REPEAT || kind == GB_MPD_SET_RANDOM
                                       ? GB_CONFIG_BOOL
                                   : kind == GB_MPD_VOLUME_DELTA || kind == GB_MPD_SEEK_DELTA ||
                                           kind == GB_MPD_VOLUME_SCROLL
                                       ? GB_CONFIG_I64
                                       : GB_CONFIG_U64;
        struct gb_action action = ctrl_make(cases[i].name, kind, cases[i].value, type, false);
        struct gb_mpd_control control;
        CHECK(gb_mpd_control_parse(&action, &control) == 0 && control.kind == kind &&
              control.session == 37 && control.connection == 41);
        output.length = 0;
        int r = gb_mpd_control_encode(&output, &control);
        CHECK(r == (kind >= GB_MPD_RECONNECT ? -GB_EINVAL : 0));
        CHECK(output.length == strlen(cases[i].wire) &&
              (!output.length || !memcmp(output.data, cases[i].wire, output.length)));
        if (output.length) {
            output.limit = output.length - 1;
            output.length = 0;
            CHECK(gb_mpd_control_encode(&output, &control) == -GB_EMSGSIZE && !output.length);
            output.limit = 4096;
        }
        for (unsigned j = 0; j < GB_MPD_CONTROL_COUNT; ++j) {
            struct gb_mpd_control other = control;
            other.kind = (enum gb_mpd_control_kind)j;
            CHECK(gb_mpd_control_coalesces(&control, &other) ==
                  (i == j && (kind == GB_MPD_SET_VOLUME || kind == GB_MPD_SEEK_ID ||
                              kind == GB_MPD_VOLUME_DELTA || kind == GB_MPD_SEEK_DELTA)));
            ++other.connection;
            CHECK(!gb_mpd_control_coalesces(&control, &other));
        }
        action = ctrl_make(cases[i].name, kind, cases[i].value, type, true);
        CHECK(gb_mpd_control_parse(&action, &control) == -GB_EINVAL && control.kind == kind);
    }
    struct gb_mpd_control vd1 = {.kind = GB_MPD_VOLUME_DELTA, .delta = 40},
                          vd2 = {.kind = GB_MPD_VOLUME_DELTA, .delta = 80};
    gb_mpd_control_merge(&vd1, &vd2);
    CHECK(vd1.delta == 100);
    vd2.delta = -250;
    gb_mpd_control_merge(&vd1, &vd2);
    CHECK(vd1.delta == -100);
    struct gb_mpd_control control = {.kind = GB_MPD_PAUSE, .session = 999};
    struct gb_action action = ctrl_make("volume", GB_MPD_SET_VOLUME, 101, GB_CONFIG_U64, false);
    CHECK(gb_mpd_control_parse(&action, &control) == -GB_ERANGE && control.session == 999);
    action = ctrl_make("single", GB_MPD_SET_SINGLE, 3, GB_CONFIG_U64, false);
    CHECK(gb_mpd_control_parse(&action, &control) == -GB_ERANGE && control.session == 999);
    action = ctrl_make("repeat", GB_MPD_SET_REPEAT, 1, GB_CONFIG_U64, false);
    CHECK(gb_mpd_control_parse(&action, &control) == -GB_EINVAL && control.session == 999);
    action = ctrl_make("seek", GB_MPD_SEEK_ID, 1, GB_CONFIG_U64, false);
    CHECK(gb_mpd_control_parse(&action, &control) == 0);
    ctrl_observed_connection = 42;
    struct gb_action stale = ctrl_make("seek", GB_MPD_SEEK_ID, 1, GB_CONFIG_U64, false);
    CHECK(gb_mpd_control_parse(&stale, &control) == -GB_ESTALE && control.connection == 41);
    ctrl_observed_connection = 41;
    output.length = 0;
    CHECK(gb_mpd_control_encode(&output, &control) == 0 &&
          output.length == strlen("seekid \"18446744073709551615\" \"0.000000001\"\n") &&
          !memcmp(output.data, "seekid \"18446744073709551615\" \"0.000000001\"\n", output.length));
    action = ctrl_make("pause\nnext", GB_MPD_PAUSE, 0, GB_CONFIG_U64, false);
    CHECK(gb_mpd_control_parse(&action, &control) == -GB_ENOTSUP);
    /* volume_scroll parsing: value120 i64, smooth f64, custom step/unit/invert, range checks */
    {
        struct gb_mpd_control sc = {};
        action = ctrl_make("volume_scroll", GB_MPD_VOLUME_SCROLL, (uint64_t)(int64_t)-120,
                           GB_CONFIG_I64, false);
        CHECK(gb_mpd_control_parse(&action, &sc) == 0 && sc.kind == GB_MPD_VOLUME_SCROLL &&
              fabs(sc.scroll_delta - 5.0) < 1e-9);
        action = ctrl_make("volume_scroll", GB_MPD_VOLUME_SCROLL, (uint64_t)(int64_t)120,
                           GB_CONFIG_I64, false);
        CHECK(gb_mpd_control_parse(&action, &sc) == 0 && fabs(sc.scroll_delta + 5.0) < 1e-9);
        action = ctrl_make("volume_scroll", GB_MPD_VOLUME_SCROLL, (uint64_t)(int64_t)-15,
                           GB_CONFIG_I64, false);
        CHECK(gb_mpd_control_parse(&action, &sc) == 0 && fabs(sc.scroll_delta - 0.625) < 1e-9);
        double fpx = -12.0;
        uint64_t fbits = 0;
        memcpy(&fbits, &fpx, sizeof(fbits));
        action = ctrl_make("volume_scroll", GB_MPD_VOLUME_SCROLL, fbits, GB_CONFIG_F64, false);
        CHECK(gb_mpd_control_parse(&action, &sc) == 0 && fabs(sc.scroll_delta - 2.5) < 1e-9);
        /* Custom step = 10, unit = 60, invert = true */
        struct gb_config_value snodes[7] = {
            {.kind = GB_CONFIG_TABLE, .children = {1, 6}},
            {.key = GB_BYTES_LITERAL("connection"), .kind = GB_CONFIG_U64, .bits = 41},
            {.key = GB_BYTES_LITERAL("delta"),
             .kind = GB_CONFIG_I64,
             .bits = (uint64_t)(int64_t)-120},
            {.key = GB_BYTES_LITERAL("invert"), .kind = GB_CONFIG_BOOL, .bits = 1},
            {.key = GB_BYTES_LITERAL("session"), .kind = GB_CONFIG_U64, .bits = 37},
            {.key = GB_BYTES_LITERAL("step"), .kind = GB_CONFIG_U64, .bits = 10},
            {.key = GB_BYTES_LITERAL("unit"), .kind = GB_CONFIG_U64, .bits = 60}};
        uint32_t slen = 0;
        const char *sname = "volume_scroll";
        uint32_t snlen = (uint32_t)strlen(sname);
        gb_put_u32(ctrl_image, snlen);
        memcpy(ctrl_image + 4, sname, snlen);
        CHECK(gb_config_encode(ctrl_image + 4 + snlen, sizeof(ctrl_image) - 4 - snlen, snodes, 7, 0,
                               &slen, nullptr) == 0);
        CHECK(gb_action_open(&action, (struct gb_bytes){ctrl_image, 4 + snlen + slen}) == 0);
        CHECK(gb_mpd_control_parse(&action, &sc) == 0 && fabs(sc.scroll_delta + 20.0) < 1e-9);
        /* Out-of-range step = 0 and unit = 0 reject with -GB_ERANGE */
        snodes[5].bits = 0;
        CHECK(gb_config_encode(ctrl_image + 4 + snlen, sizeof(ctrl_image) - 4 - snlen, snodes, 7, 0,
                               &slen, nullptr) == 0 &&
              gb_action_open(&action, (struct gb_bytes){ctrl_image, 4 + snlen + slen}) == 0 &&
              gb_mpd_control_parse(&action, &sc) == -GB_ERANGE);
        snodes[5].bits = 5;
        snodes[6].bits = 0;
        CHECK(gb_config_encode(ctrl_image + 4 + snlen, sizeof(ctrl_image) - 4 - snlen, snodes, 7, 0,
                               &slen, nullptr) == 0 &&
              gb_action_open(&action, (struct gb_bytes){ctrl_image, 4 + snlen + slen}) == 0 &&
              gb_mpd_control_parse(&action, &sc) == -GB_ERANGE);
        double nanv = (double)NAN;
        memcpy(&fbits, &nanv, sizeof(fbits));
        action = ctrl_make("volume_scroll", GB_MPD_VOLUME_SCROLL, fbits, GB_CONFIG_F64, false);
        CHECK(gb_mpd_control_parse(&action, &sc) == -GB_ERANGE);
    }
    gb_buffer_free(&output);
}

/* ---- 3. mpd_data_test & mpd_data_fault_test ------------------------------ */

static struct gb_bytes data_text(const char *s)
{
    return (struct gb_bytes){(const uint8_t *)s, (uint32_t)strlen(s)};
}

static void data_pair(struct gb_mpd_status_data *s, const char *key, const char *value)
{
    CHECK(!gb_mpd_status_pair(s, data_text(key), data_text(value), 1000, GB_BYTES_LITERAL("room")));
}

static struct gb_mpd_status_data data_status(void)
{
    struct gb_mpd_status_data s = {};
    data_pair(&s, "partition", "room");
    data_pair(&s, "state", "play");
    data_pair(&s, "playlist", "17");
    data_pair(&s, "playlistlength", "2");
    data_pair(&s, "songid", "0");
    data_pair(&s, "song", "0");
    data_pair(&s, "elapsed", "2.125");
    data_pair(&s, "duration", "120.000");
    data_pair(&s, "single", "oneshot");
    data_pair(&s, "consume", "0");
    CHECK(!gb_mpd_status_finish(&s));
    return s;
}

static void data_song_pair(struct gb_mpd_song *s, const char *key, const char *value)
{
    CHECK(!gb_mpd_song_pair(s, data_text(key), data_text(value)));
}

static void run_mpd_data(void)
{
    struct gb_mpd_song lhs, rhs;
    gb_mpd_song_init(&lhs, 4096);
    gb_mpd_song_init(&rhs, 4096);
    data_song_pair(&lhs, "xy", "z");
    data_song_pair(&rhs, "x", "yz");
    CHECK(!gb_mpd_song_equal(&lhs, &rhs)); /* Equal text bytes, distinct tag boundaries. */
    gb_mpd_song_reset(&rhs);
    data_song_pair(&rhs, "xy", "z");
    CHECK(gb_mpd_song_equal(&lhs, &rhs));
    const uint8_t raw_a[] = {'a', 0xfc}, raw_b[] = {'a', 0xfd};
    CHECK(!gb_mpd_song_pair(&lhs, GB_BYTES_LITERAL("file"), (struct gb_bytes){raw_a, 2}));
    CHECK(!gb_mpd_song_pair(&rhs, GB_BYTES_LITERAL("file"), (struct gb_bytes){raw_b, 2}));
    CHECK(!gb_mpd_song_equal(&lhs, &rhs)); /* Same display replacement, different MPD URI. */
    gb_mpd_song_destroy(&lhs);
    gb_mpd_song_destroy(&rhs);
    uint64_t n = 99;
    CHECK(!gb_mpd_seconds(GB_BYTES_LITERAL("18446744073.709551615"), &n) && n == UINT64_MAX);
    CHECK(gb_mpd_seconds(GB_BYTES_LITERAL("18446744073.709551616"), &n) == -GB_EOVERFLOW &&
          n == UINT64_MAX);
    CHECK(!gb_mpd_seconds(GB_BYTES_LITERAL("0.000000001000"), &n) && n == 1);
    const char *invalid[] = {"", ".5", "1.", "-1", "1e3", "NaN", "1.0000000001", "1.2.3"};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        n = 771;
        CHECK(gb_mpd_seconds(data_text(invalid[i]), &n) < 0 && n == 771);
    }
    struct gb_mpd_status_data a = data_status(), b = a;
    CHECK(a.song_id == 0 && !(a.present & GB_MPD_VOLUME) && a.single == 2 &&
          a.elapsed_ns == 2'125'000'000);
    CHECK(gb_mpd_elapsed(&a, 1000 + 1'000'000'000) == 3'125'000'000 &&
          gb_mpd_elapsed(&a, 999) == a.elapsed_ns);
    CHECK(gb_mpd_elapsed(&a, UINT64_MAX) == a.duration_ns);
    b.state = GB_MPD_PAUSED;
    CHECK(gb_mpd_elapsed(&b, UINT64_MAX) == a.elapsed_ns);
    CHECK(gb_mpd_status_pair(&a, GB_BYTES_LITERAL("partition"), GB_BYTES_LITERAL("wrong"), 1000,
                             GB_BYTES_LITERAL("room")) == -GB_EPROTO);
    CHECK(gb_mpd_status_finish(&a) == -GB_EPROTO);
    a = data_status();
    CHECK(gb_mpd_status_pair(&a, GB_BYTES_LITERAL("volume"), GB_BYTES_LITERAL("-1"), 1000,
                             GB_BYTES_LITERAL("room")) < 0 &&
          !(a.present & GB_MPD_VOLUME));
    a = data_status();
    CHECK(!gb_mpd_status_pair(&a, GB_BYTES_LITERAL("volume"), GB_BYTES_LITERAL("0"), 1000,
                              GB_BYTES_LITERAL("room")) &&
          (a.present & GB_MPD_VOLUME) && !a.volume);
    CHECK(gb_mpd_status_pair(&a, GB_BYTES_LITERAL("volume"), GB_BYTES_LITERAL("90"), 1000,
                             GB_BYTES_LITERAL("room")) == -GB_EPROTO &&
          !a.volume);
    a = data_status();
    data_pair(&a, "volume", "0");
    struct gb_mpd_song song;
    gb_mpd_song_init(&song, 4096);
    data_song_pair(&song, "Title", "Track");
    data_song_pair(&song, "Id", "0");
    data_song_pair(&song, "Artist", "First");
    data_song_pair(&song, "file", "song.ogg");
    data_song_pair(&song, "Pos", "0");
    data_song_pair(&song, "Artist", "Second");
    CHECK(gb_mpd_snapshot_coherent(&a, &song, &b));
    CHECK(song.count == 6 && song.title == 1 && song.artist == 3 && song.file == 4 && !song.album);
    CHECK(gb_mpd_song_tag(&song, song.artist).length == 5 &&
          !memcmp(gb_mpd_song_tag(&song, 6).data, "Second", 6));
    b.song_id = 2;
    CHECK(!gb_mpd_snapshot_coherent(&a, &song, &b));
    b = a;
    ++b.queue;
    CHECK(!gb_mpd_snapshot_coherent(&a, &song, &b));
    b = a;
    b.position = 1;
    CHECK(!gb_mpd_snapshot_coherent(&a, &song, &b));
    uint32_t count = song.count, length = song.text.length;
    CHECK(gb_mpd_song_pair(&song, GB_BYTES_LITERAL("Id"), GB_BYTES_LITERAL("1")) == -GB_EPROTO &&
          song.count == count && song.text.length == length);
    gb_mpd_song_reset(&song);
    struct gb_bytes broken = GB_BYTES_LITERAL("x\xe1\x80"
                                              "y\xf0\x90\x80");
    CHECK(!gb_mpd_song_pair(&song, GB_BYTES_LITERAL("file"), broken));
    struct gb_bytes raw = gb_mpd_song_text(&song, song.uri),
                    repaired = gb_mpd_song_tag(&song, song.file);
    CHECK(raw.length == broken.length && !memcmp(raw.data, broken.data, raw.length));
    CHECK(repaired.length == 8 &&
          !memcmp(repaired.data,
                  "x\xef\xbf\xbd"
                  "y\xef\xbf\xbd",
                  8) &&
          song.invalid_utf8 == 2);
    CHECK(gb_utf8_portable_prefix(repaired.data, repaired.length) == repaired.length);
    gb_mpd_song_destroy(&song);
    for (uint32_t budget = 18; budget < 2048; ++budget) {
        gb_mpd_song_init(&song, budget);
        uint32_t records = budget / (2 + sizeof(struct gb_mpd_tag));
        for (uint32_t i = 0; i < records; ++i)
            CHECK(!gb_mpd_song_pair(&song, GB_BYTES_LITERAL("x"), GB_BYTES_LITERAL("y")));
        CHECK(song.count == records &&
              song.text.capacity + song.capacity * sizeof(*song.tags) <= budget);
        CHECK(gb_mpd_song_pair(&song, GB_BYTES_LITERAL("x"), GB_BYTES_LITERAL("y")) ==
                  -GB_EMSGSIZE &&
              song.count == records);
        gb_mpd_song_destroy(&song);
    }
    gb_mpd_song_init(&song, 512);
    char large[400];
    memset(large, 'z', sizeof(large));
    CHECK(!gb_mpd_song_pair(&song, GB_BYTES_LITERAL("x"),
                            (struct gb_bytes){(uint8_t *)large, sizeof(large)}));
    for (unsigned i = 0; i < 5; ++i)
        CHECK(!gb_mpd_song_pair(&song, GB_BYTES_LITERAL("x"), GB_BYTES_LITERAL("y")));
    CHECK(song.count == 6 && song.text.length == 411);
    gb_mpd_song_destroy(&song);
    a = (struct gb_mpd_status_data){};
    data_pair(&a, "partition", "room");
    data_pair(&a, "state", "stop");
    data_pair(&a, "playlist", "0");
    data_pair(&a, "playlistlength", "0");
    CHECK(!gb_mpd_status_finish(&a) && gb_mpd_snapshot_coherent(&a, &song, &a));
    a.present &= ~GB_MPD_PARTITION;
    CHECK(gb_mpd_status_finish(&a) == -GB_EPROTO);
    struct gb_mpd_status_data error_status;
    gb_mpd_status_init(&error_status, 128);
    CHECK(!gb_mpd_status_pair(&error_status, GB_BYTES_LITERAL("error"),
                              GB_BYTES_LITERAL("decoder \xe1\x80"), 1000,
                              GB_BYTES_LITERAL("room")));
    CHECK((error_status.present & GB_MPD_PLAYER_ERROR) && error_status.error.length == 11 &&
          !memcmp(error_status.error.data, "decoder \xef\xbf\xbd", 11));
    CHECK(gb_mpd_status_pair(&error_status, GB_BYTES_LITERAL("error"), GB_BYTES_LITERAL("again"),
                             1000, GB_BYTES_LITERAL("room")) == -GB_EPROTO);
    gb_mpd_status_reset(&error_status);
    CHECK(!error_status.present && !error_status.error.length);
    gb_mpd_status_destroy(&error_status);

    struct gb_mpd_queue q;
    gb_mpd_queue_init(&q, 4, 4096);
    CHECK(!gb_mpd_queue_pair(&q, data_text("file"), data_text("a.flac")) &&
          !gb_mpd_queue_pair(&q, data_text("Title"), data_text("Song A")) &&
          !gb_mpd_queue_pair(&q, data_text("Artist"), data_text("Art 1")) &&
          !gb_mpd_queue_pair(&q, data_text("Pos"), data_text("0")) &&
          !gb_mpd_queue_pair(&q, data_text("Id"), data_text("50")) &&
          !gb_mpd_queue_pair(&q, data_text("duration"), data_text("180.500")) &&
          !gb_mpd_queue_pair(&q, data_text("file"), data_text("b.flac")) &&
          !gb_mpd_queue_pair(&q, data_text("Pos"), data_text("1")) &&
          !gb_mpd_queue_pair(&q, data_text("Id"), data_text("10")) && !gb_mpd_queue_finish(&q));
    CHECK(q.count == 2 && q.items[0].song_id == 50 && q.items[1].song_id == 10 &&
          q.items[0].duration_ns == UINT64_C(180'500'000'000));
    CHECK(q.fallback_bytes == 6 && equal(gb_mpd_queue_text(&q, q.items[1].title), "b.flac"));
    CHECK(!gb_mpd_queue_finish(&q) && q.fallback_bytes == 6);
    CHECK(!gb_mpd_queue_pair(&q, data_text("Title"), data_text("Explicit")) &&
          !gb_mpd_queue_finish(&q) && !q.fallback_bytes &&
          equal(gb_mpd_queue_text(&q, q.items[1].title), "Explicit"));
    gb_mpd_queue_destroy(&q);

    struct gb_mpd_outputs outs;
    gb_mpd_outputs_init(&outs, 8, 2048);
    CHECK(!gb_mpd_outputs_pair(&outs, data_text("outputid"), data_text("2")) &&
          !gb_mpd_outputs_pair(&outs, data_text("outputname"), data_text("HDMI")) &&
          !gb_mpd_outputs_pair(&outs, data_text("plugin"), data_text("pipewire")) &&
          !gb_mpd_outputs_pair(&outs, data_text("outputenabled"), data_text("0")) &&
          !gb_mpd_outputs_pair(&outs, data_text("outputid"), data_text("0")) &&
          !gb_mpd_outputs_pair(&outs, data_text("outputname"), data_text("DAC")) &&
          !gb_mpd_outputs_pair(&outs, data_text("outputenabled"), data_text("1")) &&
          !gb_mpd_outputs_finish(&outs));
    CHECK(outs.count == 2 && outs.items[0].id == 0 && outs.items[0].enabled &&
          outs.items[1].id == 2 && !outs.items[1].enabled);
    gb_mpd_outputs_destroy(&outs);
}

static int fault_populate(struct gb_mpd_song *song)
{
    int r = gb_mpd_song_pair(song, GB_BYTES_LITERAL("file"), GB_BYTES_LITERAL("track.flac"));
    if (!r)
        r = gb_mpd_song_pair(song, GB_BYTES_LITERAL("Id"), GB_BYTES_LITERAL("9"));
    if (!r)
        r = gb_mpd_song_pair(song, GB_BYTES_LITERAL("Pos"), GB_BYTES_LITERAL("0"));
    for (unsigned i = 0; !r && i < 33; ++i)
        r = gb_mpd_song_pair(song, GB_BYTES_LITERAL("Artist"), GB_BYTES_LITERAL("caf\xc3\xa9"));
    char large[1600];
    memset(large, 'x', sizeof(large));
    if (!r)
        r = gb_mpd_song_pair(song, GB_BYTES_LITERAL("X-Long"),
                             (struct gb_bytes){(uint8_t *)large, sizeof(large)});
    return r;
}

static void run_mpd_data_fault(void)
{
    memset(fault_allocations, 0, sizeof(fault_allocations));
    fault_retained = 0;
    fault_ceiling = 4096;
    fault_calls = 0;
    fault_fail_at = 0;
    fault_tracking = true;

    struct gb_mpd_song song;
    gb_mpd_song_init(&song, (uint32_t)fault_ceiling);
    CHECK(!fault_populate(&song));
    unsigned count = fault_calls;
    gb_mpd_song_destroy(&song);
    CHECK(!fault_retained);

    struct gb_mpd_status_data status = {.queue = 1,
                                        .queue_length = 1,
                                        .song_id = 9,
                                        .present = GB_MPD_STATE | GB_MPD_PARTITION | GB_MPD_QUEUE |
                                                   GB_MPD_QUEUE_LENGTH | GB_MPD_SONG_ID |
                                                   GB_MPD_POSITION};
    for (unsigned failure = 1; failure <= count; ++failure) {
        fault_calls = 0;
        fault_fail_at = failure;
        gb_mpd_song_init(&song, (uint32_t)fault_ceiling);
        CHECK(fault_populate(&song) == -GB_ENOMEM && song.parse_error == -GB_ENOMEM &&
              !gb_mpd_snapshot_coherent(&status, &song, &status));
        unsigned prior = fault_calls;
        CHECK(gb_mpd_song_pair(&song, GB_BYTES_LITERAL("Id"), GB_BYTES_LITERAL("9")) ==
                  -GB_ENOMEM &&
              fault_calls == prior);
        for (uint32_t i = 3; i < song.count; ++i) {
            struct gb_bytes value = gb_mpd_song_tag(&song, i + 1);
            CHECK(value.length == 5 && !memcmp(value.data, "caf\xc3\xa9", 5));
        }
        fault_fail_at = 0;
        gb_mpd_song_reset(&song);
        CHECK(!fault_populate(&song) && gb_mpd_snapshot_coherent(&status, &song, &status));
        gb_mpd_song_destroy(&song);
        CHECK(!fault_retained);
    }
    fault_ceiling = 128;
    fault_calls = 0;
    fault_fail_at = 1;
    gb_mpd_status_init(&status, 128);
    CHECK(gb_mpd_status_pair(&status, GB_BYTES_LITERAL("error"), GB_BYTES_LITERAL("bad\xe1\x80"), 1,
                             GB_BYTES_LITERAL("default")) == -GB_ENOMEM &&
          gb_mpd_status_finish(&status) == -GB_ENOMEM);
    fault_fail_at = 0;
    gb_mpd_status_reset(&status);
    CHECK(!gb_mpd_status_pair(&status, GB_BYTES_LITERAL("error"), GB_BYTES_LITERAL("bad\xe1\x80"),
                              1, GB_BYTES_LITERAL("default")));
    gb_mpd_status_destroy(&status);
    CHECK(!fault_retained);

    fault_tracking = false;
}

/* ---- 4. mpd_action_failure_test (whitebox mpd.c) ------------------------- */

static struct {
    uint64_t operation;
    struct gb_action_result result;
} af_completions[4];
static unsigned af_completed;

static unsigned af_capture(void)
{
    struct gb_module_mark mark = gb_module_mark();
    CHECK(mark.records <= 4 && mark.length == mark.records * 32);
    uint8_t *end;
    CHECK(!gb_module_record(GB_COMMAND_MORE, 0, 0, &end));
    const uint8_t *bytes = end - GB_RECORD_HEADER - mark.length;
    af_completed = mark.records;
    for (unsigned i = 0; i < af_completed; ++i) {
        const uint8_t *record_ = bytes + 32 * i;
        CHECK(gb_get_u32(record_) == 32 &&
              ((uint16_t)record_[4] | (uint16_t)record_[5] << 8) == GB_COMMAND_ACTION_RESULT);
        af_completions[i].operation = gb_get_u64(record_ + 8);
        CHECK(
            !gb_action_result_read(&af_completions[i].result, (struct gb_bytes){record_ + 16, 16}));
    }
    gb_module_rollback(mark);
    return af_completed;
}

static int af_hello(void *context, const struct gb_mpd_record *r)
{
    (void)context;
    CHECK(r->kind == GB_MPD_HELLO);
    return 0;
}

static struct link *af_setup(void)
{
    af_completed = 0;
    gb_module_rollback((struct gb_module_mark){});
    client = (struct mpd_client){.session = 7,
                                 .timeout = 1000,
                                 .response_bytes = 4096,
                                 .retry_min = 10,
                                 .retry_max = 100,
                                 .action_limit = 3,
                                 .action_count = 3};
    client.actions = calloc(3, sizeof(*client.actions));
    CHECK(client.actions);
    enum gb_mpd_control_kind kinds[] = {GB_MPD_NEXT, GB_MPD_PAUSE, GB_MPD_SET_VOLUME};
    for (unsigned i = 0; i < 3; ++i)
        client.actions[i] = (struct intent){
            .operation = 101 + i,
            .control = {.session = 7, .connection = 9, .value = 31, .kind = kinds[i]},
            .state = INTENT_QUEUED};
    struct link *link = &client.links[COMMAND];
    *link = (struct link){.connection = {9, 10, 11, 512, 7},
                          .phase = LIVE,
                          .commands = UINT32_MAX,
                          .setup = true,
                          .input.limit = 512,
                          .output.limit = ACTION_WIRE_BYTES};
    gb_mpd_wire_init(&link->wire, 4096);
    CHECK(!gb_mpd_wire_begin(&link->wire, GB_MPD_GREETING, 1));
    uint32_t consumed;
    CHECK(gb_mpd_wire_feed(&link->wire, GB_BYTES_LITERAL("OK MPD 0.24.0\n"), 1, af_hello, nullptr,
                           &consumed) == 1);
    CHECK(!begin_query(link, ACTIONS, 100) && link->batch_count == 3);
    return link;
}

static void af_cleanup(void)
{
    for (unsigned i = 0; i < LINKS; ++i) {
        gb_mpd_wire_destroy(&client.links[i].wire);
        gb_buffer_free(&client.links[i].input);
        gb_buffer_free(&client.links[i].output);
    }
    free(client.actions);
    client = (struct mpd_client){};
}

static void run_mpd_action_failure(void)
{
    for (unsigned mode = 0; mode < 8; ++mode) {
        struct link *link = af_setup();
        link->written = link->output.length;
        uint8_t reply[] = "list_OK\nACK [4@1] {next} wrong owner\n";
        if (mode == 0 || mode == 1 || mode == 5 || mode == 6 || mode == 7) {
            link->read_id = 1;
            struct gb_module_stream_result event = {
                .capability = 10,
                .operation = 1,
                .source = 9,
                .observed_ns = 120,
                .kind = GB_EVENT_STREAM_READ,
                .bytes = {reply, mode == 5 ? sizeof(reply) - 1 : 8}};
            CHECK(!stream_event(&event, 130));
        }
        if (mode == 0) {
            CHECK(!advance(2000));
        } else if (mode == 1) {
            link->written -= 7;
            link->writing = 7;
            link->write_id = 2;
            link->close_id = 3;
            stop_link(COMMAND, -GB_ECANCELED, 140);
            retain_input(140);
            memset(reply, 'x', sizeof(reply));
            CHECK(!advance(150) && !flush_actions() && af_capture() == 1);
            struct gb_module_stream_result closed = {.capability = 9,
                                                     .operation = 3,
                                                     .kind = GB_EVENT_STREAM_CLOSE,
                                                     .status = -GB_EPERM};
            CHECK(!stream_event(&closed, 155) && !advance(160) && af_capture() == 1 &&
                  link->phase == DRAINING && link->write_id == 2);
            struct gb_module_stream_result sent = {.capability = 11,
                                                   .operation = 2,
                                                   .source = 9,
                                                   .kind = GB_EVENT_STREAM_WRITE,
                                                   .transferred = 7};
            CHECK(!stream_event(&sent, 170) && !advance(180));
        } else if (mode == 2) {
            link->written = 10;
            link->write_id = 2;
            link->writing = 7;
            struct gb_module_stream_result sent = {.capability = 11,
                                                   .operation = 2,
                                                   .source = 9,
                                                   .kind = GB_EVENT_STREAM_WRITE,
                                                   .transferred = 3,
                                                   .status = -GB_EIO};
            CHECK(!stream_event(&sent, 140) && link->written == 13 && !advance(150));
        } else if (mode == 3) {
            link->written = 0;
            stop_link(COMMAND, -GB_ECANCELED, 140);
            CHECK(!advance(150));
        } else if (mode == 4) {
            client.links[NOTIFY] =
                (struct link){.phase = LIVE, .setup = true, .connection = {99, 100, 101, 512, 7}};
            stop_link(COMMAND, -GB_ECANCELED, 140);
            link->close_id = 3;
            struct gb_module_stream_result closed = {.capability = 9,
                                                     .operation = 3,
                                                     .source = 99,
                                                     .kind = GB_EVENT_STREAM_CLOSE,
                                                     .status = -GB_EPERM};
            CHECK(stream_event(&closed, 150) == -GB_EPROTO && link->close_id == 3);
            closed.source = 0;
            closed.operation = 4;
            CHECK(stream_event(&closed, 150) == -GB_EPROTO && link->close_id == 3);
            closed.operation = 3;
            CHECK(!stream_event(&closed, 150) && !advance(160));
        } else if (mode == 6) {
            CHECK(!advance(140) && !flush_actions() && af_capture() == 1);
            CHECK(client.action_head == 1 && client.action_count == 2);
            uint8_t image[192];
            gb_put_u32(image, 4);
            memcpy(image + 4, "next", 4);
            const struct gb_config_value args[] = {
                {.kind = GB_CONFIG_TABLE, .children = {1, 2}},
                {.key = GB_BYTES_LITERAL("connection"), .kind = GB_CONFIG_U64, .bits = 9},
                {.key = GB_BYTES_LITERAL("session"), .kind = GB_CONFIG_U64, .bits = 7}};
            uint32_t length;
            CHECK(!gb_config_encode(image + 8, sizeof(image) - 8, args, 3, 0, &length, nullptr));
            struct gb_record_view request_ = {
                .kind = GB_EVENT_ACTION, .operation = 104, .payload = {image, length + 8}};
            CHECK(!accept_action(&request_, 145) && client.action_count == 3 &&
                  client.actions[0].operation == 104 && client.actions[0].state == INTENT_QUEUED);
            link->read_id = 2;
            struct gb_module_stream_result ack = {
                .capability = 10,
                .operation = 2,
                .source = 9,
                .kind = GB_EVENT_STREAM_READ,
                .bytes = GB_BYTES_LITERAL("ACK [4@1] {pause} denied\n")};
            CHECK(!stream_event(&ack, 150) && !advance(160) && !flush_actions() &&
                  af_capture() == 3);
            CHECK(client.action_count == 1 && client.action_head == 0 &&
                  client.actions[0].state == INTENT_QUEUED);
            CHECK(!advance(170) && link->query == ACTIONS && link->batch_count == 1 &&
                  link->output.length == 5 && !memcmp(link->output.data, "next\n", 5));
            link->written = link->output.length;
            link->read_id = 3;
            struct gb_module_stream_result ok = {.capability = 10,
                                                 .operation = 3,
                                                 .source = 9,
                                                 .kind = GB_EVENT_STREAM_READ,
                                                 .bytes = GB_BYTES_LITERAL("OK\n")};
            CHECK(!stream_event(&ok, 180) && !advance(190));
        } else if (mode == 7) {
            link->written = 0;
            CHECK(!advance(140) && client.health == BAD_PROTOCOL);
        } else {
            CHECK(!advance(140));
        }
        unsigned count = mode == 6 ? 4u : 3u;
        CHECK(!flush_actions() && af_capture() == count && !client.action_count);
        for (unsigned i = 0; i < count; ++i) {
            enum gb_action_outcome expected = mode == 6                ? (i == 1   ? GB_ACTION_FAILED
                                                                          : i == 2 ? GB_ACTION_NOT_EXECUTED
                                                                                   : GB_ACTION_SUCCEEDED)
                                              : mode == 2              ? GB_ACTION_NOT_EXECUTED
                                              : mode == 3 || mode == 7 ? GB_ACTION_NOT_SENT
                                              : !i && (mode == 0 || mode == 1 || mode == 5)
                                                  ? GB_ACTION_SUCCEEDED
                                                  : GB_ACTION_UNKNOWN;
            CHECK(af_completions[i].operation == 101 + i &&
                  af_completions[i].result.outcome == expected);
        }
        af_cleanup();
    }

    struct gb_module_mark before = gb_module_mark();
    client.changed = true;
    client.current_status.error.length = UINT32_MAX;
    CHECK(publish(100) == -GB_EOVERFLOW);
    struct gb_module_mark after_failure = gb_module_mark();
    CHECK(before.length == after_failure.length && before.records == after_failure.records);
    client = (struct mpd_client){};

    gb_module_rollback((struct gb_module_mark){});
    client = (struct mpd_client){.partition = GB_BYTES_LITERAL("room"),
                                 .response_bytes = 4096,
                                 .rng = 0x123456789abcdef0ULL,
                                 .reconnects = 5,
                                 .last_success = 9000,
                                 .status_valid = true,
                                 .metadata_valid = true};
    gb_mpd_status_init(&client.current_status, 4096);
    gb_mpd_song_init(&client.current_song, 4096);
    CHECK(!gb_mpd_status_pair(&client.current_status, GB_BYTES_LITERAL("partition"),
                              GB_BYTES_LITERAL("room"), 8000, GB_BYTES_LITERAL("room")) &&
          !gb_mpd_status_pair(&client.current_status, GB_BYTES_LITERAL("state"),
                              GB_BYTES_LITERAL("pause"), 8000, GB_BYTES_LITERAL("room")) &&
          !gb_mpd_status_pair(&client.current_status, GB_BYTES_LITERAL("playlist"),
                              GB_BYTES_LITERAL("3"), 8000, GB_BYTES_LITERAL("room")) &&
          !gb_mpd_status_pair(&client.current_status, GB_BYTES_LITERAL("playlistlength"),
                              GB_BYTES_LITERAL("1"), 8000, GB_BYTES_LITERAL("room")) &&
          !gb_mpd_status_pair(&client.current_status, GB_BYTES_LITERAL("songid"),
                              GB_BYTES_LITERAL("42"), 8000, GB_BYTES_LITERAL("room")) &&
          !gb_mpd_status_pair(&client.current_status, GB_BYTES_LITERAL("song"),
                              GB_BYTES_LITERAL("0"), 8000, GB_BYTES_LITERAL("room")) &&
          !gb_mpd_status_pair(&client.current_status, GB_BYTES_LITERAL("volume"),
                              GB_BYTES_LITERAL("75"), 8000, GB_BYTES_LITERAL("room")) &&
          !gb_mpd_status_finish(&client.current_status));
    CHECK(!gb_mpd_song_pair(&client.current_song, GB_BYTES_LITERAL("file"),
                            GB_BYTES_LITERAL("saved.flac")) &&
          !gb_mpd_song_pair(&client.current_song, GB_BYTES_LITERAL("Title"),
                            GB_BYTES_LITERAL("Saved Song")) &&
          !gb_mpd_song_pair(&client.current_song, GB_BYTES_LITERAL("Id"), GB_BYTES_LITERAL("42")) &&
          !gb_mpd_song_pair(&client.current_song, GB_BYTES_LITERAL("Pos"), GB_BYTES_LITERAL("0")) &&
          !gb_mpd_song_finish(&client.current_song));
    struct gb_module_call dummy_call = {};
    CHECK(!save(&dummy_call));
    struct gb_module_mark saved_mark = gb_module_mark();
    CHECK(saved_mark.records == 1 && saved_mark.length > 24 + GB_RECORD_HEADER);
    uint8_t *end_ptr;
    CHECK(!gb_module_record(GB_COMMAND_MORE, 0, 0, &end_ptr));
    const uint8_t *rec_base = end_ptr - GB_RECORD_HEADER - saved_mark.length;
    uint32_t payload_len = gb_get_u32(rec_base) - GB_RECORD_HEADER;
    uint8_t saved_buf[512];
    CHECK(payload_len <= sizeof(saved_buf));
    memcpy(saved_buf, rec_base + GB_RECORD_HEADER, payload_len);
    gb_mpd_song_destroy(&client.current_song);
    gb_mpd_status_destroy(&client.current_status);

    gb_module_rollback((struct gb_module_mark){});
    client = (struct mpd_client){.partition = GB_BYTES_LITERAL("room"), .response_bytes = 4096};
    gb_mpd_status_init(&client.current_status, 4096);
    gb_mpd_song_init(&client.current_song, 4096);
    struct gb_record_view restore_recs[2] = {
        {.kind = GB_EVENT_LIMITS}, {.kind = GB_COMMAND_STATE, .payload = {saved_buf, payload_len}}};
    struct gb_module_call restore_call = {.header = {.records = 2}, .records = restore_recs};
    uint8_t *status_wire = saved_buf + 28 + gb_get_u32(saved_buf + 24);
    gb_put_u64(status_wire + 28, 43);
    CHECK(restore(&restore_call) == -GB_EPROTO && !client.status_valid && !client.reconnects);
    gb_put_u64(status_wire + 28, 42);
    client.response_bytes = 8;
    CHECK(restore(&restore_call) == -GB_EMSGSIZE && !client.metadata_valid);
    client.partition = GB_BYTES_LITERAL("other");
    uint32_t present = gb_get_u32(status_wire);
    gb_put_u32(status_wire, present & ~(uint32_t)GB_MPD_STATE);
    CHECK(restore(&restore_call) == -GB_EPROTO && !client.reconnects);
    gb_put_u32(status_wire, present);
    CHECK(!restore(&restore_call) && client.reconnects == 5 && !client.status_valid);
    client.partition = GB_BYTES_LITERAL("room");
    client.response_bytes = 4096;
    CHECK(!restore(&restore_call) && client.status_valid && client.metadata_valid && client.stale &&
          client.reconnects == 5 && client.current_status.song_id == 42 &&
          client.current_status.volume == 75 && !client.data_session && !client.data_connection &&
          equal(gb_mpd_song_tag(&client.current_song, client.current_song.title), "Saved Song"));
    gb_mpd_song_destroy(&client.current_song);
    gb_mpd_status_destroy(&client.current_status);
    gb_module_rollback((struct gb_module_mark){});
    client = (struct mpd_client){};

    client = (struct mpd_client){
        .progress_interval = UINT64_C(1'000'000'000),
        .status_valid = true,
        .frames = {.grant = {.capability = 30, .source = 77},
                   .pending = 55,
                   .armed = true,
                   .cookie = 55,
                   .have_obs = true,
                   .obs = {.realtime = UINT64_C(100'000'000'000),
                           .monotonic_before = UINT64_C(10'000'000'000),
                           .monotonic_after = UINT64_C(10'000'000'100),
                           .boottime = UINT64_C(11'000'000'100),
                           .generation = 1}},
        .links = {[COMMAND] = {.phase = LIVE, .setup = true}},
    };
    gb_mpd_status_init(&client.current_status, 4096);
    CHECK(!gb_mpd_status_pair(&client.current_status, GB_BYTES_LITERAL("partition"),
                              GB_BYTES_LITERAL("default"), UINT64_C(10'000'000'100),
                              GB_BYTES_LITERAL("default")) &&
          !gb_mpd_status_pair(&client.current_status, GB_BYTES_LITERAL("state"),
                              GB_BYTES_LITERAL("play"), UINT64_C(10'000'000'100),
                              GB_BYTES_LITERAL("default")) &&
          !gb_mpd_status_pair(&client.current_status, GB_BYTES_LITERAL("playlist"),
                              GB_BYTES_LITERAL("3"), UINT64_C(10'000'000'100),
                              GB_BYTES_LITERAL("default")) &&
          !gb_mpd_status_pair(&client.current_status, GB_BYTES_LITERAL("playlistlength"),
                              GB_BYTES_LITERAL("1"), UINT64_C(10'000'000'100),
                              GB_BYTES_LITERAL("default")) &&
          !gb_mpd_status_pair(&client.current_status, GB_BYTES_LITERAL("songid"),
                              GB_BYTES_LITERAL("42"), UINT64_C(10'000'000'100),
                              GB_BYTES_LITERAL("default")) &&
          !gb_mpd_status_pair(&client.current_status, GB_BYTES_LITERAL("song"),
                              GB_BYTES_LITERAL("0"), UINT64_C(10'000'000'100),
                              GB_BYTES_LITERAL("default")) &&
          !gb_mpd_status_pair(&client.current_status, GB_BYTES_LITERAL("elapsed"),
                              GB_BYTES_LITERAL("12.000"), UINT64_C(10'000'000'100),
                              GB_BYTES_LITERAL("default")) &&
          !gb_mpd_status_pair(&client.current_status, GB_BYTES_LITERAL("duration"),
                              GB_BYTES_LITERAL("120.000"), UINT64_C(10'000'000'100),
                              GB_BYTES_LITERAL("default")) &&
          !gb_mpd_status_finish(&client.current_status));
    uint8_t frame_bytes[32 + GB_FRAME_RESULT_HEADER + GB_FRAME_RESULT_BYTES] = {};
    gb_put_u64(frame_bytes, 30);
    gb_put_u64(frame_bytes + 8, 77);
    const struct gb_clock_observation post_suspend = {
        .realtime = UINT64_C(131'000'000'000),
        .monotonic_before = UINT64_C(11'000'000'000),
        .monotonic_after = UINT64_C(11'000'000'100),
        .boottime = UINT64_C(42'000'000'100),
        .generation = 1,
    };
    struct gb_frame_result_entry frame_entry = {.table = 0, .tag = 0, .cookie = 55, .status = 0};
    gb_put_u64(frame_bytes + 16, post_suspend.monotonic_after);
    gb_put_u32(frame_bytes + 28, GB_FRAME_RESULT_HEADER + GB_FRAME_RESULT_BYTES);
    gb_clock_observation_write(frame_bytes + 32, &post_suspend);
    gb_put_u32(frame_bytes + 32 + GB_CLOCK_OBSERVATION_BYTES, 1);
    gb_frame_result_entry_write(frame_bytes + 32 + GB_FRAME_RESULT_HEADER, &frame_entry);
    struct gb_record_view frame_rec = {
        .kind = GB_EVENT_FRAME, .operation = 55, .payload = {frame_bytes, sizeof(frame_bytes)}};
    uint64_t frame_now = UINT64_C(10'500'000'000);
    CHECK(!mpd_frame_event(&frame_rec, &frame_now) && frame_now == post_suspend.monotonic_after &&
          (client.dirty & DIRTY_STATUS) && client.stale && client.changed &&
          !client.frames.pending && !client.frames.cookie);
    gb_mpd_status_destroy(&client.current_status);
    client = (struct mpd_client){};
}

int main(void)
{
    run_mpd_wire();
    run_mpd_control();
    run_mpd_data();
    run_mpd_data_fault();
    run_mpd_action_failure();
    puts("MPD units: wire framing, typed controls/coalescing, data & UTF-8 repair, OOM fault "
         "recovery, action failure boundaries, MPDS save/restore and suspend reconciliation "
         "passed");
    return 0;
}
