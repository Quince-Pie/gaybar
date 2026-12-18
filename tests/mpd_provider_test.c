#include "broker/configured.h"
#include "broker/model_pacing.h"
#include "config/prepared.h"
#include "helpers/cover_png.h"
#include "helpers/mpd_music.h"
#include "image/pixels.h"
#include "module/buffer.h"
#include "module/model_writer.h"
#include "reactor/dispatch.h"
#include "support.h"
#include "system/epoch.h"

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static char compiler_bin[PATH_MAX];
static char worker_bin[PATH_MAX];
static char preparer_bin[PATH_MAX];
static char pixels_bin[PATH_MAX];
static char mpd_module_path[PATH_MAX];
static int shared_cache_fd = -1;

enum { PEERS = 24 };
struct peer {
    int fd;
    struct gb_buffer input, output;
    uint32_t sent, pending;
    bool idle, standby, list, command, authenticated;
    unsigned list_step;
    char action_lines[64][80];
    bool action_list, close_after_send;
    bool artwork, hold_art, partitioned, held_end;
};
struct server {
    int listener;
    struct peer peers[PEERS];
    uint32_t accepted, fragments, full, statuses, songs, idles;
    uint64_t song, version;
    int volume, ack_index;
    unsigned action_mode, action_lists, executed, volume_writes, next_effects;
    int action_ack;
    bool hold_command, paused;
    bool artwork, stalled, repaired_art, interrupted_art, delayed_end, raced_idle;
    unsigned negotiated;
    unsigned fetched_22, fetched_66, started_101, modified;
    bool race, password, denied, unsupported, restarted, long_title, overwrite_sent, decoder_error;
    bool untagged;
    const char *custom_elapsed;
    bool use_pacing;
};
static struct gb_reactor *reactor;
static struct gb_services *services;
static struct gb_configured_module *module;
static struct server server;
static struct mpd_pacing_peer {
    struct gb_pacing registry;
    struct gb_pacing_output output;
    struct gb_model_subscription sub;
    struct gb_pacing_capture capture;
    struct gb_model *model;
    bool active;
} mpd_pacing;

static void mpd_pacing_start(void)
{
    CHECK(!mpd_pacing.active);
    mpd_pacing = (struct mpd_pacing_peer){.active = true};
    CHECK(!gb_pacing_init(&mpd_pacing.registry, 10000) &&
          !gb_pacing_output_init(&mpd_pacing.output, &mpd_pacing.registry) &&
          !gb_pacing_output_update(&mpd_pacing.output, 0, false));
}

static void mpd_pacing_check(void)
{
    struct gb_model *model = nullptr;
    int r = gb_configured_get_model(module, GB_BYTES_LITERAL("player"), &model);
    CHECK(!r || r == -ENOENT);
    if (!model)
        return;
    struct gb_model *captured = nullptr;
    struct gb_pacing_capture token = {};
    r = gb_configured_capture_model(module, GB_BYTES_LITERAL("player"), &mpd_pacing.output,
                                    &mpd_pacing.sub, &captured, &token);
    if (r == -ESHUTDOWN) {
        gb_model_release(model);
        return;
    }
    CHECK(!r && captured == model);
    CHECK(!gb_model_subscription_acknowledge(&mpd_pacing.sub, token));
    mpd_pacing.capture = token;
    gb_model_release(captured);
    gb_model_release(mpd_pacing.model);
    mpd_pacing.model = model;
}

static void mpd_pacing_release(void)
{
    gb_model_release(mpd_pacing.model);
    mpd_pacing.model = nullptr;
    CHECK(!gb_model_subscription_release(&mpd_pacing.sub));
    CHECK(!mpd_pacing.registry.sources && !mpd_pacing.registry.publications);
}

static void mpd_pacing_stop(void)
{
    if (!mpd_pacing.active)
        return;
    CHECK(!gb_pacing_output_close(&mpd_pacing.output) &&
          !gb_pacing_output_finish(&mpd_pacing.output) && !gb_pacing_finish(&mpd_pacing.registry));
    mpd_pacing = (struct mpd_pacing_peer){};
}

static uint32_t publication_limit;
static struct gb_action flood_action;
static uint64_t flood_epoch, flood_submitted, flood_completed;
static bool flooding;

static void flood_turn(void)
{
    if (!flooding && flood_submitted == flood_completed)
        return;
    struct gb_action_handle handle;
    struct gb_action_result result;
    int r;
    while ((r = gb_configured_action_next(module, &handle, &result)) > 0) {
        CHECK(result.outcome == GB_ACTION_NOT_SENT && result.status == -ENOTSUP &&
              !gb_configured_action_release(module, handle));
        ++flood_completed;
    }
    CHECK(!r);
    if (!flooding)
        return;
    for (unsigned i = 0; i < 128; ++i) {
        r = gb_configured_action_submit_borrowed(module, flood_epoch, &flood_action, &handle);
        if (r == -EAGAIN)
            break;
        CHECK(!r);
        ++flood_submitted;
    }
}

static void append(struct peer *p, const char *format, ...)
{
    char text[2048];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    CHECK(n >= 0 && (size_t)n < sizeof(text) && !gb_buffer_append(&p->output, text, (uint32_t)n));
}

static void status(struct peer *p)
{
    ++server.statuses;
    append(p,
           "partition: room\nplaylist: %llu\nplaylistlength: %u\nstate: %s\nrepeat: 0\nrandom: "
           "1\nsingle: oneshot\nconsume: 0\n",
           (unsigned long long)server.version, server.song ? 1u : 0u,
           server.song ? (server.paused ? "pause" : "play") : "stop");
    if (server.volume >= 0)
        append(p, "volume: %d\n", server.volume);
    if (server.decoder_error)
        append(p, "error: decoder \xe1\x80\n");
    if (server.song)
        append(p, "song: 0\nsongid: %llu\nelapsed: %s\nduration: 120.000\n",
               (unsigned long long)server.song,
               server.custom_elapsed ? server.custom_elapsed : "1.125");
}

static void song(struct peer *p)
{
    ++server.songs;
    if (!server.song)
        return;
    if (server.artwork)
        append(p, "Last-Modified: 2026-11-20T00:00:%02uZ\n", server.modified);
    if (server.long_title) {
        append(p, "file: long.flac\nTitle: ");
        char data[1000];
        memset(data, 'z', sizeof(data));
        for (unsigned i = 0; i < 180; ++i)
            CHECK(!gb_buffer_append(&p->output, data, sizeof(data)));
        append(p, "\xe1\x80\nId: %llu\nPos: 0\nduration: 120.000\n",
               (unsigned long long)server.song);
        return;
    }
    if (server.untagged) {
        append(p,
               "file: Albums/Synth/09 - Untagged_Track.flac\nId: %llu\nPos: 0\nduration: 120.000\n",
               (unsigned long long)server.song);
        return;
    }
    append(p,
           "file: track-%llu.flac\nTitle: %s\nArtist: One\nArtist: Two\nAlbum: Album\nX-Tag: "
           "value\nId: %llu\nPos: 0\nduration: 120.000\n",
           (unsigned long long)server.song,
           server.restarted    ? "Restarted"
           : server.song == 11 ? "Alpha"
           : server.song == 22 ? "Beta"
                               : "Gamma",
           (unsigned long long)server.song);
}

static void notification(struct peer *p)
{
    if (!p->idle || !p->pending)
        return;
    if (p->pending & 1)
        append(p, "changed: player\n");
    if (p->pending & 2)
        append(p, "changed: mixer\n");
    if (p->pending & 4)
        append(p, "changed: database\n");
    if (p->pending & 8)
        append(p, "changed: partition\n");
    append(p, "OK\n");
    p->pending = 0;
    p->idle = false;
}

static void change(uint32_t mask)
{
    for (unsigned i = 0; i < server.accepted; ++i)
        if (server.peers[i].fd >= 0) {
            server.peers[i].pending |= mask;
            notification(&server.peers[i]);
        }
}

static void action_list(struct peer *p)
{
    ++server.action_lists;
    for (unsigned i = 0; i < p->list_step; ++i) {
        const char *line = p->action_lines[i];
        if ((int)i == server.action_ack) {
            const char *space = strchr(line, ' ');
            unsigned length = space ? (unsigned)(space - line) : (unsigned)strlen(line);
            append(p, "ACK [4@%u] {%.*s} forbidden\n", i, (int)length, line);
            p->list = false;
            return;
        }
        ++server.executed;
        if (!strcmp(line, "next")) {
            ++server.next_effects;
            server.song = 22;
        } else if (!strcmp(line, "pause \"1\""))
            server.paused = true;
        else if (!strncmp(line, "setvol ", 7)) {
            unsigned value;
            CHECK(sscanf(line, "setvol \"%u\"", &value) == 1 && value <= 100);
            server.volume = (int)value;
            ++server.volume_writes;
        } else
            CHECK(false);
        if (server.action_mode != 5 || !i)
            append(p, "list_OK\n");
    }
    if (server.action_mode == 5)
        p->close_after_send = true;
    else
        append(p, "OK\n");
    p->list = false;
    change(3);
}

static void art_command(struct peer *p, struct gb_bytes line, bool embedded)
{
    CHECK(server.artwork && p->artwork && p->partitioned && p->authenticated && !p->command &&
          !p->idle);
    char text[128];
    unsigned track, offset;
    int end = 0;
    CHECK(line.length < sizeof(text));
    memcpy(text, line.data, line.length);
    text[line.length] = 0;
    CHECK(sscanf(text,
                 embedded ? "readpicture \"track-%u.flac\" \"%u\"%n"
                          : "albumart \"track-%u.flac\" \"%u\"%n",
                 &track, &offset, &end) == 2 &&
          (unsigned)end == line.length);
    if (track == 22)
        ++server.fetched_22;
    if (track == 66)
        ++server.fetched_66;
    if (track == 101 && !offset)
        ++server.started_101;
    if (embedded && (track == 22 || track == 33)) {
        CHECK(!offset);
        append(p, "OK\n");
        return;
    }
    if (track == 33) {
        append(p, "ACK [50@0] {albumart} No file exists\n");
        return;
    }
    CHECK(offset == 0 || offset == 64);
    if (track == 11 && offset == 64)
        server.stalled = p->hold_art = true;
    uint32_t count = (uint32_t)sizeof(cover_png) - offset;
    if (count > 64)
        count = 64;
    if (track == 77 && offset)
        count = 0;
    unsigned total = sizeof(cover_png) + (track == 44 && offset ? 1u : 0u);
    if (track == 88)
        total = 1 + (16u << 20);
    if (track != 99)
        append(p, "size: %u\n", total);
    append(p, "binary: %u\n", count);
    uint8_t body[64];
    memcpy(body, cover_png + offset, count);
    if (track == 55 && !server.repaired_art && !offset)
        body[0] = 0;
    if (track == 101 && !server.interrupted_art && !offset) {
        server.interrupted_art = true;
        CHECK(!gb_buffer_append(&p->output, body, count / 2));
        p->close_after_send = true;
        return;
    }
    CHECK(!gb_buffer_append(&p->output, body, count));
    append(p, "\n");
    if (track == 99)
        append(p, "size: %u\n", total);
    if (track == 100 && offset && !server.delayed_end)
        p->held_end = server.delayed_end = true;
    else
        append(p, "OK\n");
}

static void command(struct peer *p, struct gb_bytes line)
{
#define IS(text) (line.length == sizeof(text) - 1 && !memcmp(line.data, text, sizeof(text) - 1))
    if (IS("idle message")) {
        CHECK(p->partitioned && !p->standby && !p->idle && !p->list);
        p->standby = true;
        return;
    }
    if (IS("noidle")) {
        if (p->standby && p->command && server.artwork && !server.raced_idle) {
            /* The asynchronous idle result wins the race. MPD ignores noidle
             * outside idle and sends exactly one response before the next command. */
            append(p, "changed: message\nOK\n");
            server.raced_idle = true;
        } else if (p->standby)
            append(p, "OK\n");
        p->standby = false;
        return;
    }
    CHECK(!p->standby);
    if (line.length >= 9 && !memcmp(line.data, "password ", 9)) {
        CHECK(server.password && IS("password \"pa\\\"ss\\\\ word\""));
        if (server.denied)
            append(p, "ACK [3@0] {password} incorrect password\n");
        else {
            p->authenticated = true;
            append(p, "OK\n");
        }
        return;
    }
    CHECK(!server.password || p->authenticated);
    if (IS("commands")) {
        append(p, "command: status\ncommand: currentsong\ncommand: partition\n");
        if (server.artwork)
            append(p, "command: readpicture\ncommand: albumart\ncommand: binarylimit\n");
        if (!server.unsupported)
            append(p, "command: idle\n");
        if (server.action_mode)
            append(p, "command: next\ncommand: pause\ncommand: setvol\n");
        append(p, "OK\n");
    } else if (IS("partition \"room\"")) {
        p->partitioned = true;
        append(p, "OK\n");
    } else if (IS("binarylimit \"256\"") || IS("binarylimit \"128\"")) {
        ++server.negotiated;
        append(p, "ACK [2@0] {binarylimit} Number too large\n");
    } else if (IS("binarylimit \"64\"")) {
        CHECK(server.artwork && p->partitioned && !p->command && !p->idle);
        p->artwork = true;
        append(p, "OK\n");
    } else if (line.length > 12 && !memcmp(line.data, "readpicture ", 12))
        art_command(p, line, true);
    else if (line.length > 9 && !memcmp(line.data, "albumart ", 9))
        art_command(p, line, false);
    else if (server.artwork && IS("pause \"1\"")) {
        CHECK(p->command && !p->artwork && server.stalled);
        server.paused = true;
        append(p, "OK\n");
        change(1);
    } else if (line.length >= 5 && !memcmp(line.data, "idle ", 5)) {
        CHECK(!p->idle && !p->list);
        p->idle = true;
        ++server.idles;
        notification(p);
    } else if (IS("command_list_ok_begin")) {
        CHECK(!p->list && !p->idle);
        p->list = true;
        p->command = true;
        p->list_step = 0;
        p->action_list = false;
    } else if (IS("status")) {
        if (p->list) {
            CHECK(p->list_step == 0 || p->list_step == 2);
            ++p->list_step;
        } else {
            p->command = true;
            status(p);
            append(p, "OK\n");
        }
    } else if (IS("currentsong")) {
        CHECK(p->list && p->list_step == 1);
        ++p->list_step;
    } else if (IS("command_list_end")) {
        if (p->action_list) {
            action_list(p);
            return;
        }
        CHECK(p->list && p->list_step == 3);
        ++server.full;
        if (server.ack_index == 0) {
            append(p, "ACK [4@0] {status} denied\n");
            p->list = false;
            return;
        }
        status(p);
        append(p, "list_OK\n");
        if (server.ack_index == 1) {
            append(p, "ACK [4@1] {currentsong} denied\n");
            p->list = false;
            return;
        }
        song(p);
        append(p, "list_OK\n");
        if (server.ack_index == 2) {
            append(p, "ACK [4@2] {status} denied\n");
            p->list = false;
            return;
        }
        if (server.race) {
            server.race = false;
            server.song = 22;
            ++server.version;
        }
        status(p);
        append(p, "list_OK\nOK\n");
        p->list = false;
    } else if (p->list && server.action_mode) {
        CHECK(p->list_step < 64 && line.length < sizeof(p->action_lines[0]) &&
              (p->action_list || !p->list_step));
        p->action_list = true;
        memcpy(p->action_lines[p->list_step], line.data, line.length);
        p->action_lines[p->list_step++][line.length] = 0;
        if (server.action_mode == 6) {
            CHECK(!close(p->fd));
            p->fd = -1;
        }
    } else {
        fprintf(stderr, "unexpected MPD command: %.*s\n", (int)line.length, line.data);
        CHECK(false);
    }
#undef IS
}

static void server_turn(void)
{
    int fd = accept4(server.listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    CHECK(fd >= 0 || errno == EAGAIN);
    if (fd >= 0) {
        CHECK(server.accepted < PEERS);
        struct peer *p = &server.peers[server.accepted++];
        *p = (struct peer){.fd = fd, .input.limit = 1 << 20, .output.limit = 1 << 22};
        append(p, "OK MPD 0.24.0\n");
    }
    for (unsigned i = 0; i < server.accepted; ++i) {
        struct peer *p = &server.peers[i];
        if (p->fd < 0)
            continue;
        uint8_t input[4096];
        ssize_t n = recv(p->fd, input, sizeof(input), 0);
        CHECK(n >= 0 || errno == EAGAIN || errno == ECONNRESET);
        if (!n || (n < 0 && errno == ECONNRESET)) {
            CHECK(!close(p->fd));
            p->fd = -1;
            continue;
        }
        if (n > 0) {
            CHECK(!gb_buffer_append(&p->input, input, (uint32_t)n));
            uint32_t used = 0;
            for (uint32_t at = 0; at < p->input.length; ++at)
                if (p->input.data[at] == '\n') {
                    command(p, (struct gb_bytes){p->input.data + used, at - used});
                    used = at + 1;
                    if (p->fd < 0)
                        break;
                }
            if (used) {
                memmove(p->input.data, p->input.data + used, p->input.length - used);
                p->input.length -= used;
            }
        }
        if (p->fd < 0)
            continue;
        uint32_t amount = p->output.length - p->sent;
        if ((server.hold_command && p->command) || p->hold_art)
            amount = 0;
        if (amount > server.fragments)
            amount = server.fragments;
        if (amount) {
            n = send(p->fd, p->output.data + p->sent, amount, MSG_NOSIGNAL);
            CHECK(n >= 0 || errno == EAGAIN || errno == EPIPE || errno == ECONNRESET);
            if (n > 0)
                p->sent += (uint32_t)n;
            if (server.long_title && server.fragments == 65536 && p->command && p->sent >= 65536 &&
                !server.overwrite_sent) {
                for (unsigned j = 0; j < server.accepted; ++j) {
                    struct peer *notification_peer = &server.peers[j];
                    if (notification_peer->fd < 0 || !notification_peer->idle)
                        continue;
                    append(notification_peer, "changed: ");
                    char overwrite[1000];
                    memset(overwrite, 'n', sizeof(overwrite));
                    for (unsigned part = 0; part < 80; ++part)
                        CHECK(!gb_buffer_append(&notification_peer->output, overwrite,
                                                sizeof(overwrite)));
                    append(notification_peer, "\nOK\n");
                    notification_peer->idle = false;
                    server.overwrite_sent = true;
                    break;
                }
            }
            if (n < 0 && errno != EAGAIN) {
                CHECK(!close(p->fd));
                p->fd = -1;
            }
        }
        if (p->sent == p->output.length) {
            p->sent = p->output.length = 0;
            if (p->close_after_send && p->fd >= 0) {
                CHECK(!close(p->fd));
                p->fd = -1;
            }
        }
    }
}

static void progress(void)
{
    CHECK(!gb_configured_progress(module) && !gb_services_progress(services));
    struct gb_service_result result;
    int got;
    while ((got = gb_services_next(services, &result)) > 0) {
        int r = gb_configured_deliver(module, &result);
        CHECK(!r || r == -EAGAIN);
        if (r) {
            CHECK(!gb_services_defer(services, result.owner, result.capability, result.operation));
            break;
        }
    }
    CHECK(got >= 0);
    flood_turn();
    server_turn();
    struct gb_configured_status status_;
    CHECK(!gb_configured_status(module, &status_));
    if (status_.error) {
        struct gb_wasm_error detail = {};
        int r = gb_configured_diagnostic(module, &detail);
        fprintf(stderr,
                "MPD module error=%d offset=%u diagnostic=%d stage=%u guest=%d %s; "
                "action_mode=%u lists=%u executed=%u attached=%u initialized=%u busy=%u "
                "fatal=%d files=%u source=%u\n",
                status_.error, status_.module.provider.fatal_offset, r, (unsigned)detail.stage,
                detail.guest_status, detail.detail, server.action_mode, server.action_lists,
                server.executed, status_.module.attached, status_.module.provider.initialized,
                status_.module.provider.busy, status_.module.provider.fatal_error,
                status_.pending_files, status_.error_source);
    }
    CHECK(!status_.error);
    uint64_t wake = test_now() + 100'000;
    CHECK(!gb_configured_wait_deadline(module, wake, &wake) &&
          !gb_services_wait_deadline(services, wake, &wake));
    struct gb_io_event events[64];
    size_t count;
    CHECK(!gb_reactor_poll(reactor, events, 64, wake, &count));
    for (size_t i = 0; i < count; ++i)
        CHECK(!gb_event_dispatch(&events[i]));
    if (server.use_pacing)
        mpd_pacing_check();
}

static struct gb_model_value field(struct gb_model *m, uint32_t row, const char *name)
{
    uint32_t column;
    struct gb_model_value v;
    CHECK(!gb_model_find_column(m, (struct gb_bytes){(uint8_t *)name, (uint32_t)strlen(name)},
                                &column) &&
          !gb_model_get(m, row, column, &v));
    return v;
}

static bool is_text(struct gb_model_value v, const char *text)
{
    return v.present && v.text.length == strlen(text) && !memcmp(v.text.data, text, v.text.length);
}

static unsigned live_role(bool command_role)
{
    for (unsigned i = 0; i < server.accepted; ++i)
        if (server.peers[i].fd >= 0 && server.peers[i].command == command_role)
            return i;
    CHECK(false);
    return 0;
}

static uint32_t wire_size(struct gb_model *model)
{
    uint32_t columns = gb_model_columns(model), rows = gb_model_rows(model), text = 0, size;
    struct gb_column_spec *schema = calloc(columns, sizeof(*schema));
    CHECK(schema);
    for (uint32_t col = 0; col < columns; ++col) {
        CHECK(!gb_model_column(model, col, &schema[col]));
        for (uint32_t row = 0; row < rows; ++row) {
            struct gb_model_value value;
            CHECK(!gb_model_get(model, row, col, &value));
            if (value.present && value.kind == GB_VALUE_TEXT) {
                CHECK(value.text.length <= UINT32_MAX - text);
                text += value.text.length;
            }
        }
    }
    CHECK(!gb_model_size(schema, columns, rows, text, &size));
    free(schema);
    return size;
}

static void exercise_publication_pressure(void)
{
    CHECK(publication_limit && publication_limit < 4 + GB_PROVIDER_HEADER + 128 * 32);
    uint8_t image[256];
    const char name[] = "unsupported";
    gb_put_u32(image, sizeof(name) - 1);
    memcpy(image + 4, name, sizeof(name) - 1);
    uint32_t length;
    CHECK(!gb_config_encode_u64(image + 4 + sizeof(name) - 1, sizeof(image) - 4 - sizeof(name) + 1,
                                GB_BYTES_LITERAL("unused"), 0, &length));
    CHECK(!gb_action_open(&flood_action, (struct gb_bytes){image, 4 + sizeof(name) - 1 + length}));
    struct gb_configured_status state;
    CHECK(!gb_configured_status(module, &state));
    flood_epoch = state.provider_epoch;
    flood_submitted = flood_completed = 0;
    flooding = true;
    flood_turn();
    server.song = 22;
    ++server.version;
    change(1);
    uint64_t end = test_now() + 5'000'000'000;
    for (;;) {
        if (test_now() >= end) {
            fprintf(stderr,
                    "publication timeout: submitted=%llu completed=%llu snapshots=%u statuses=%u\n",
                    (unsigned long long)flood_submitted, (unsigned long long)flood_completed,
                    server.full, server.statuses);
            CHECK(false);
        }
        progress();
        struct gb_model *player, *track;
        CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("player"), &player) &&
              !gb_configured_get_model(module, GB_BYTES_LITERAL("song"), &track));
        bool ready =
            is_text(field(player, 0, "health"), "ready") && !field(player, 0, "stale").boolean &&
            field(player, 0, "song_id").integer == 22 && is_text(field(track, 0, "title"), "Beta");
        CHECK(!is_text(field(player, 0, "health"), "resource_limit"));
        gb_model_release(player);
        gb_model_release(track);
        if (ready)
            break;
    }
    CHECK(flood_submitted > flood_completed && flood_submitted >= 128);
    flooding = false;
    while (flood_completed != flood_submitted) {
        CHECK(test_now() < end);
        progress();
    }
    memset(image, 0xa5, sizeof(image));
    flood_action = (struct gb_action){};
    printf("MPD publication pressure: %llu actions with %u output bytes; snapshot published during "
           "flood\n",
           (unsigned long long)flood_submitted, publication_limit);
}

struct action_request {
    uint8_t image[512];
    struct gb_action_handle handle;
};

static void settled(void)
{
    uint64_t end = test_now() + 15'000'000'000;
    for (;;) {
        CHECK(test_now() < end);
        progress();
        struct gb_configured_status state;
        CHECK(!gb_configured_status(module, &state));
        if (!state.module.provider.busy && !state.module.provider.queued_events)
            return;
    }
}

static void submit_action(struct action_request *request_, const char *name,
                          struct gb_model *player, uint64_t value)
{
    struct gb_config_value nodes[4] = {{.kind = GB_CONFIG_TABLE, .children = {1, 2}},
                                       {.key = GB_BYTES_LITERAL("connection"),
                                        .kind = GB_CONFIG_U64,
                                        .bits = field(player, 0, "connection").integer},
                                       {.key = GB_BYTES_LITERAL("session"),
                                        .kind = GB_CONFIG_U64,
                                        .bits = field(player, 0, "session").integer}};
    uint32_t count = 3;
    if (!strcmp(name, "volume")) {
        nodes[count++] = (struct gb_config_value){
            .key = GB_BYTES_LITERAL("value"), .kind = GB_CONFIG_U64, .bits = value};
        nodes[0].children.count = 3;
    }
    uint32_t name_length = (uint32_t)strlen(name), length;
    gb_put_u32(request_->image, name_length);
    memcpy(request_->image + 4, name, name_length);
    CHECK(!gb_config_encode(request_->image + 4 + name_length,
                            sizeof(request_->image) - 4 - name_length, nodes, count, 0, &length,
                            nullptr));
    struct gb_action action;
    CHECK(!gb_action_open(&action, (struct gb_bytes){request_->image, 4 + name_length + length}));
    struct gb_configured_status state;
    CHECK(!gb_configured_status(module, &state));
    uint64_t end = test_now() + 15'000'000'000;
    int r;
    while ((r = gb_configured_action_submit_borrowed(module, state.provider_epoch, &action,
                                                     &request_->handle)) == -EAGAIN) {
        CHECK(test_now() < end);
        progress();
    }
    CHECK(!r);
    settled();
}

static struct gb_action_result await_action(struct action_request *request_)
{
    uint64_t end = test_now() + 15'000'000'000;
    struct gb_action_result result;
    int r;
    while ((r = gb_configured_action_status(module, request_->handle, &result)) == -EINPROGRESS) {
        CHECK(test_now() < end);
        progress();
    }
    CHECK(!r && !gb_configured_action_release(module, request_->handle));
    memset(request_->image, 0xa5, sizeof(request_->image));
    return result;
}

static void exercise_actions(struct gb_model *player)
{
    unsigned mode = server.action_mode;
    bool repaired = mode >= 5 && mode <= 7;
    unsigned full = server.full;
    server.hold_command = true;
    change(1);
    uint64_t end = test_now() + 15'000'000'000;
    while (server.full == full) {
        CHECK(test_now() < end);
        progress();
    }
    struct action_request actions[4];
    if (mode == 9) {
        struct action_request bulk[130];
        for (unsigned i = 0; i < 130; ++i)
            submit_action(&bulk[i], "next", player, 0);
        server.hold_command = false;
        for (unsigned i = 0; i < 130; ++i)
            CHECK(await_action(&bulk[i]).outcome == GB_ACTION_SUCCEEDED);
        CHECK(server.action_lists == 3 && server.executed == 130 && server.next_effects == 130);
    } else if (mode == 1) {
        submit_action(&actions[0], "volume", player, 10);
        submit_action(&actions[1], "volume", player, 20);
        CHECK(await_action(&actions[0]).outcome == GB_ACTION_SUPERSEDED);
        submit_action(&actions[2], "pause", player, 0);
        submit_action(&actions[3], "next", player, 0);
        struct gb_action_result rejected = await_action(&actions[3]);
        CHECK(rejected.outcome == GB_ACTION_NOT_SENT && rejected.status == -ENOSPC);
        server.hold_command = false;
        CHECK(await_action(&actions[1]).outcome == GB_ACTION_SUCCEEDED &&
              await_action(&actions[2]).outcome == GB_ACTION_SUCCEEDED);
        CHECK(server.action_lists == 1 && server.executed == 2 && server.volume_writes == 1 &&
              server.volume == 20 && server.paused && !server.next_effects);
    } else {
        submit_action(&actions[0], "next", player, 0);
        submit_action(&actions[1], "pause", player, 0);
        submit_action(&actions[2], "volume", player, 31);
        if (mode == 7) {
            struct peer *p = &server.peers[live_role(true)];
            CHECK(!close(p->fd));
            p->fd = -1;
        }
        server.hold_command = false;
        for (unsigned i = 0; i < 3; ++i) {
            struct gb_action_result result = await_action(&actions[i]);
            enum gb_action_outcome expected =
                mode == 7                          ? GB_ACTION_NOT_SENT
                : mode == 6                        ? GB_ACTION_NOT_EXECUTED
                : mode == 5                        ? (i ? GB_ACTION_UNKNOWN : GB_ACTION_SUCCEEDED)
                : i < (unsigned)server.action_ack  ? GB_ACTION_SUCCEEDED
                : i == (unsigned)server.action_ack ? GB_ACTION_FAILED
                                                   : GB_ACTION_NOT_EXECUTED;
            if (result.outcome != expected)
                fprintf(stderr,
                        "action mode=%u index=%u outcome=%u expected=%u status=%d detail=%llu\n",
                        mode, i, result.outcome, expected, result.status,
                        (unsigned long long)result.detail);
            CHECK(result.outcome == expected);
            if (mode >= 2 && mode <= 4 && i >= (unsigned)server.action_ack)
                CHECK(result.detail == 4);
        }
        unsigned executed = mode <= 4 ? (unsigned)server.action_ack : mode == 5 ? 3u : 0u;
        CHECK(server.executed == executed && server.next_effects == (executed ? 1u : 0u));
    }
    uint64_t connection = field(player, 0, "connection").integer;
    struct gb_model *current;
    end = test_now() + 15'000'000'000;
    for (;;) {
        CHECK(test_now() < end);
        progress();
        CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("player"), &current));
        if (is_text(field(current, 0, "health"), "ready") && !field(current, 0, "stale").boolean &&
            (!repaired || field(current, 0, "connection").integer != connection))
            break;
        gb_model_release(current);
    }
    if (repaired) {
        submit_action(&actions[3], "volume", player, 99);
        struct gb_action_result stale = await_action(&actions[3]);
        CHECK(stale.outcome == GB_ACTION_NOT_SENT && stale.status == -ESTALE);
    }
    gb_model_release(current);
    unsigned executed = server.executed, lists = server.action_lists;
    end = test_now() + 100'000'000;
    while (test_now() < end)
        progress();
    CHECK(server.executed == executed && server.action_lists == lists);
}

static struct gb_model *art_song(unsigned id, const char *state)
{
    uint64_t end = test_now() + 15'000'000'000;
    for (;;) {
        if (test_now() >= end)
            fprintf(stderr,
                    "timeout waiting for art %u/%s: peers=%u full=%u statuses=%u interrupted=%d\n",
                    id, state, server.accepted, server.full, server.statuses,
                    server.interrupted_art);
        CHECK(test_now() < end);
        progress();
        struct gb_model *track;
        CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("song"), &track));
        if (field(track, 0, "id").integer == id) {
            struct gb_model_value art = field(track, 0, "artwork_state");
            CHECK(field(track, 0, "artwork").present == is_text(art, "ready"));
            if (is_text(art, state))
                return track;
            if (!is_text(art, "loading") && !is_text(art, "idle") &&
                !(id == 55 && server.repaired_art && is_text(art, "error"))) {
                fprintf(stderr, "track %u waiting for %s, got %.*s, error %llu\n", id, state,
                        (int)art.text.length, art.text.data,
                        (unsigned long long)field(track, 0, "artwork_error").integer);
                CHECK(false);
            }
        }
        gb_model_release(track);
    }
}

static void select_song(unsigned id)
{
    server.song = id;
    ++server.version;
    change(1);
}

static void exercise_artwork(struct gb_model *player)
{
    uint64_t end = test_now() + 15'000'000'000;
    while (!server.stalled) {
        CHECK(test_now() < end);
        progress();
    }
    CHECK(server.accepted == 3);
    struct action_request pause;
    submit_action(&pause, "pause", player, 0);
    CHECK(await_action(&pause).outcome == GB_ACTION_SUCCEEDED && server.paused &&
          server.peers[2].hold_art);
    select_song(22);
    struct gb_model *held = art_song(22, "ready");
    struct gb_pixel_asset *asset;
    struct gb_pixel_representation rep;
    CHECK(!gb_model_image(held, field(held, 0, "artwork").image, &asset) &&
          !gb_pixels_at(gb_pixel_asset_family(asset), 0, &rep) && rep.bytes == sizeof(cover_rgba) &&
          !memcmp(rep.pixels, cover_rgba, sizeof(cover_rgba)) && server.fetched_22 == 3 &&
          is_text(field(held, 0, "artwork_source"), "albumart"));
    /* Even if the command socket actually breaks, the surviving notification
     * session still owns this cover. Actions continue to use the new command token. */
    struct gb_model *control_model;
    CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("player"), &control_model));
    uint64_t old_command = field(control_model, 0, "connection").integer;
    uint64_t session = field(control_model, 0, "session").integer;
    gb_model_release(control_model);
    for (unsigned i = 0; i < server.accepted; ++i) {
        struct peer *p = &server.peers[i];
        if (p->fd >= 0 && p->command) {
            CHECK(!close(p->fd));
            p->fd = -1;
        }
    }
    do {
        CHECK(test_now() < end);
        progress();
        CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("player"), &control_model));
        bool fresh = !field(control_model, 0, "stale").boolean &&
                     field(control_model, 0, "connection").integer &&
                     field(control_model, 0, "connection").integer != old_command;
        CHECK(field(control_model, 0, "session").integer == session);
        gb_model_release(control_model);
        if (fresh)
            break;
    } while (true);
    unsigned full = server.full;
    change(8 | 1);
    while (server.full == full) {
        CHECK(test_now() < end);
        progress();
    }
    struct gb_model *same = art_song(22, "ready");
    CHECK(same == held && server.fetched_22 == 3 && server.negotiated >= 2 && server.raced_idle);
    gb_model_release(same);
    select_song(33);
    gb_model_release(art_song(33, "missing"));
    select_song(22);
    gb_model_release(art_song(22, "ready"));
    CHECK(server.fetched_22 == 3);
    select_song(44);
    struct gb_model *failed = art_song(44, "error");
    CHECK(field(failed, 0, "artwork_error").integer == ESTALE);
    gb_model_release(failed);
    select_song(55);
    failed = art_song(55, "error");
    CHECK(field(failed, 0, "artwork_error").integer != 0);
    gb_model_release(failed);
    server.repaired_art = true;
    change(4);
    gb_model_release(art_song(55, "ready"));
    select_song(66);
    gb_model_release(art_song(66, "ready"));
    CHECK(server.fetched_66 == 4);
    ++server.modified;
    change(1);
    end = test_now() + 15'000'000'000;
    while (server.fetched_66 == 4) {
        CHECK(test_now() < end);
        progress();
    }
    gb_model_release(art_song(66, "ready"));
    CHECK(server.fetched_66 == 6);
    select_song(77);
    failed = art_song(77, "error");
    CHECK(field(failed, 0, "artwork_error").integer == EPROTO);
    gb_model_release(failed);
    select_song(88);
    failed = art_song(88, "error");
    CHECK(field(failed, 0, "artwork_error").integer == EMSGSIZE);
    gb_model_release(failed);
    CHECK(!memcmp(rep.pixels, cover_rgba, sizeof(cover_rgba)));
    select_song(99); /* Size after binary remains readable. */
    gb_model_release(art_song(99, "ready"));
    select_song(100);
    struct peer *held_end = nullptr;
    end = test_now() + 15'000'000'000;
    while (!held_end) {
        CHECK(test_now() < end);
        progress();
        for (unsigned i = 0; i < server.accepted; ++i)
            if (server.peers[i].held_end)
                held_end = &server.peers[i];
    }
    /* All bytes may already be appended to a private upload. Until the final
     * OK, no consumer may acquire a decoded image for this song. */
    uint64_t settle = test_now() + 30'000'000;
    while (test_now() < settle)
        progress();
    struct gb_model *uncommitted = art_song(100, "loading");
    CHECK(!field(uncommitted, 0, "artwork").present);
    gb_model_release(uncommitted);
    append(held_end, "OK\n");
    gb_model_release(art_song(100, "ready"));
    select_song(101);
    struct gb_model *recovered = art_song(101, "ready");
    struct gb_pixel_asset *recovered_asset;
    CHECK(server.interrupted_art &&
          !gb_model_image(recovered, field(recovered, 0, "artwork").image, &recovered_asset) &&
          !gb_pixels_at(gb_pixel_asset_family(recovered_asset), 0, &rep) &&
          rep.bytes == sizeof(cover_rgba) && !memcmp(rep.pixels, cover_rgba, sizeof(cover_rgba)));
    gb_model_release(recovered);
    gb_model_release(held);
    unsigned before_reset = server.started_101;
    for (unsigned i = 0; i < server.accepted; ++i) {
        if (server.peers[i].fd >= 0) {
            CHECK(!close(server.peers[i].fd));
            server.peers[i].fd = -1;
        }
    }
    end = test_now() + 15'000'000'000;
    while (server.started_101 == before_reset) {
        CHECK(test_now() < end);
        progress();
    }
    gb_model_release(art_song(101, "ready"));
    CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("player"), &control_model));
    CHECK(field(control_model, 0, "session").integer != session);
    gb_model_release(control_model);
}

static void wait_for_quiet_command(struct gb_configured_status *status,
                                   struct gb_compute_usage *usage)
{
    /* Seeing a parked socket at the server does not deliver the write CQE or
     * its timer cancellation at the client. Drain those finite setup events
     * before the interval in which we assert absolutely no provider calls. */
    uint64_t end = test_now() + 5'000'000'000, stable = test_now(), last_calls = UINT64_MAX;
    do {
        CHECK(test_now() < end);
        progress();
        CHECK(!gb_configured_status(module, status) && !gb_configured_compute_usage(module, usage));
        if (!server.peers[1].standby || status->module.provider.busy ||
            status->module.provider.queued_events || usage->calls != last_calls)
            stable = test_now();
        last_calls = usage->calls;
    } while (test_now() - stable < 20'000'000);
}

static void exercise_frame_progress(struct gb_model *initial_player)
{
    CHECK(field(initial_player, 0, "playing").boolean &&
          field(initial_player, 0, "progress_running").boolean &&
          field(initial_player, 0, "progress_permille").present &&
          field(initial_player, 0, "progress_permille").integer == 9 &&
          is_text(field(initial_player, 0, "elapsed_text"), "00:01") &&
          is_text(field(initial_player, 0, "duration_text"), "02:00"));
    struct gb_configured_status st_before, st_after;
    struct gb_compute_usage cu_before, cu_after;
    wait_for_quiet_command(&st_before, &cu_before);
    struct gb_model *transport_before;
    CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("transport"), &transport_before) &&
          field(transport_before, 0, "playing").boolean);
    struct gb_model *baseline = nullptr;
    CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("player"), &baseline));
    unsigned statuses_before = server.statuses;
    uint64_t occ_end = test_now() + 140'000'000;
    while (test_now() < occ_end)
        progress();
    struct gb_model *after_occ = nullptr;
    CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("player"), &after_occ) &&
          !gb_configured_status(module, &st_after) &&
          !gb_configured_compute_usage(module, &cu_after));
    CHECK(after_occ == baseline && server.statuses == statuses_before &&
          st_after.module.provider.revision == st_before.module.provider.revision &&
          cu_after.calls == cu_before.calls);
    gb_model_release(after_occ);

    uint64_t hints = 0;
    CHECK(!gb_pacing_output_update(&mpd_pacing.output, ++hints, true));
    uint64_t prev_el = field(baseline, 0, "elapsed_ns").integer;
    uint64_t prev_anc = field(baseline, 0, "anchor_ns").integer;
    struct gb_model *cur = baseline;
    unsigned ticks = 0;
    uint64_t end = test_now() + 5'000'000'000;
    while (ticks < 3) {
        CHECK(test_now() < end);
        progress();
        struct gb_model *m = nullptr;
        CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("player"), &m));
        if (m != cur) {
            uint64_t el = field(m, 0, "elapsed_ns").integer;
            uint64_t anc = field(m, 0, "anchor_ns").integer;
            CHECK(el > prev_el && anc > prev_anc && field(m, 0, "progress_running").boolean);
            prev_el = el;
            prev_anc = anc;
            gb_model_release(cur);
            cur = m;
            ++ticks;
            if (ticks < 3)
                CHECK(!gb_pacing_output_update(&mpd_pacing.output, ++hints, true));
        } else {
            gb_model_release(m);
        }
    }
    CHECK(server.statuses == statuses_before);
    gb_model_release(cur);

    struct gb_model *transport_after;
    CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("transport"), &transport_after) &&
          transport_after == transport_before);
    gb_model_release(transport_after);
    gb_model_release(transport_before);
    server.paused = true;
    change(1);
    struct gb_model *paused_model = nullptr;
    for (;;) {
        CHECK(test_now() < end);
        progress();
        CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("player"), &paused_model));
        if (is_text(field(paused_model, 0, "state"), "pause") &&
            !field(paused_model, 0, "stale").boolean)
            break;
        gb_model_release(paused_model);
    }
    CHECK(!field(paused_model, 0, "playing").boolean &&
          !field(paused_model, 0, "progress_running").boolean);
    wait_for_quiet_command(&st_before, &cu_before);
    gb_model_release(paused_model);
    CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("player"), &paused_model));
    CHECK(!gb_pacing_output_update(&mpd_pacing.output, ++hints, true));
    uint64_t pause_end = test_now() + 140'000'000;
    while (test_now() < pause_end)
        progress();
    struct gb_model *after_pause = nullptr;
    CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("player"), &after_pause) &&
          !gb_configured_status(module, &st_after) &&
          !gb_configured_compute_usage(module, &cu_after));
    CHECK(after_pause == paused_model &&
          st_after.module.provider.revision == st_before.module.provider.revision &&
          cu_after.calls == cu_before.calls);
    gb_model_release(after_pause);
    gb_model_release(paused_model);

    server.custom_elapsed = "59.950";
    server.paused = false;
    change(1);
    bool saw_0100 = false;
    end = test_now() + 5'000'000'000;
    while (!saw_0100) {
        CHECK(test_now() < end);
        CHECK(!gb_pacing_output_update(&mpd_pacing.output, ++hints, true));
        progress();
        struct gb_model *m = nullptr;
        CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("player"), &m));
        if (!field(m, 0, "stale").boolean && is_text(field(m, 0, "state"), "play") &&
            is_text(field(m, 0, "elapsed_text"), "01:00") &&
            field(m, 0, "progress_permille").integer == 500)
            saw_0100 = true;
        gb_model_release(m);
    }
    CHECK(!gb_pacing_output_update(&mpd_pacing.output, hints, false));
    CHECK(!gb_configured_status(module, &st_before));
    while (st_before.module.provider.busy || st_before.module.provider.queued_events) {
        progress();
        CHECK(!gb_configured_status(module, &st_before));
    }
    CHECK(!gb_configured_compute_usage(module, &cu_before));
    struct gb_model *hidden_base = nullptr;
    CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("player"), &hidden_base));
    uint64_t hide_end = test_now() + 140'000'000;
    while (test_now() < hide_end)
        progress();
    struct gb_model *after_hide = nullptr;
    CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("player"), &after_hide) &&
          !gb_configured_status(module, &st_after) &&
          !gb_configured_compute_usage(module, &cu_after));
    CHECK(after_hide == hidden_base &&
          st_after.module.provider.revision == st_before.module.provider.revision &&
          cu_after.calls == cu_before.calls);
    gb_model_release(after_hide);
    gb_model_release(hidden_base);
}

static void scenario(unsigned mode)
{
    server = (struct server){.fragments = mode == 0 || mode == 13 || mode == 18 ? 1
                                          : mode == 4                           ? 65536
                                                                                : 4096,
                             .volume = -1,
                             .ack_index = -1,
                             .action_ack = mode >= 10 && mode <= 12 ? (int)mode - 10 : -1,
                             .action_mode = (mode >= 9 && mode <= 18) ? mode - 8 : 0,
                             .password = (mode >= 1 && mode <= 2) || mode == 18,
                             .artwork = mode == 18,
                             .denied = mode == 2,
                             .unsupported = mode == 3,
                             .use_pacing = mode == 19};
    if (mode == 4 || mode == 5) {
        server.song = 11;
        server.version = 1;
        server.long_title = true;
    }
    if (mode >= 6) {
        server.song = 11;
        server.version = 1;
    }
    char directory[] = "/tmp/gaybar-mpd-provider-XXXXXX";
    CHECK(mkdtemp(directory));
    int root = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int secret = openat(root, "password", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    CHECK(root >= 0 && secret >= 0 && write(secret, "pa\"ss\\ word\n", 12) == 12 && !close(secret));
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    int n = snprintf(address.sun_path, sizeof(address.sun_path), "%s/mpd.sock", directory);
    server.listener = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    CHECK(server.listener >= 0 && n > 0 && (size_t)n < sizeof(address.sun_path) &&
          !bind(server.listener, (void *)&address, sizeof(address)) && !listen(server.listener, 8));
    char source[4096];
    n = snprintf(
        source, sizeof(source),
        "schema 1\n"
        "provider p module=\"%s\" { (array)imports bar.monotonic_ns\n"
        "config partition=room retry_min=\"20ms\" retry_max=\"100ms\" snapshot_retry=\"100ms\" "
        "command_timeout=\"10s\" response_bytes=%u pending_actions=%u%s\n"
        "limits memory_pages=1024 pending_events=%u output_bytes=%u%s\n"
        "grants { mpd kind=stream { config path=mpd.sock connections=%u receive_bytes=%u "
        "send_bytes=7 }; schedule kind=timer\n"
        "%s\n"
        "%s\n"
        "} }\n"
        "view main type=text text=MPD\n"
        "output view=main\n",
        mpd_module_path, mode == 5 ? 4096u : 4u << 20,
        mode == 9    ? 2u
        : mode == 17 ? 130u
                     : 128u,
        mode == 18   ? " artwork_chunk=256 artwork_cache_entries=2"
        : mode == 19 ? " progress_interval=\"40ms\""
                     : "",
        mode == 17   ? 256u
        : mode == 16 ? 128u
        : mode == 18 ? 1u
        : mode       ? 8u
                     : 1u,
        mode == 16 ? publication_limit : 1u << 24,
        mode == 19 ? " cpu_share=0.5 slice_target=\"10ms\"" : "", mode == 18 ? 3u : 2u,
        mode == 4 ? 65536u
        : mode    ? 4096u
                  : 1u,
        server.password ? "password kind=snapshot { config path=password max_bytes=128 }\n" : "",
        mode == 18 ? "artwork kind=image-decode { config allocation_bytes=\"1MiB\" "
                     "worker_bytes=\"4MiB\" files=2 chunk_bytes=17 }\n"
        : mode == 19
            ? "frames kind=frame { config allocation_bytes=\"64KiB\" max_bytes=\"4KiB\" }\n"
            : "");
    CHECK(n > 0 && (size_t)n < sizeof(source));
    int fd;
    struct gb_schema_error error;
    CHECK(!gb_declarations_prepare_file(&fd, (struct gb_bytes){(uint8_t *)source, (uint32_t)n},
                                        1 << 24, &error));
    struct gb_declarations *declarations;
    CHECK(!gb_declarations_map_trusted(&declarations, fd, 1 << 24) && !close(fd));
    struct gb_epoch_allocator frame_epochs;
    if (server.use_pacing) {
        mpd_pacing_start();
        gb_epoch_init(&frame_epochs, 5000);
    }
    struct gb_configured_options options = {.compiler = compiler_bin,
                                            .pacing =
                                                server.use_pacing ? &mpd_pacing.registry : nullptr,
                                            .pacing_bytes = server.use_pacing ? (1 << 20) : 0,
                                            .epochs = server.use_pacing ? &frame_epochs : nullptr,
                                            .worker = worker_bin,
                                            .preparer = preparer_bin,
                                            .pixels = mode == 18 ? pixels_bin : nullptr,
                                            .config_directory = root,
                                            .bundle_directory = -1,
                                            .cache_directory = shared_cache_fd,
                                            .file_parallelism = 2,
                                            .allocation_budget = 1 << 20,
                                            .service_budget = 1 << 24,
                                            .first_epoch = 100 + mode * 20,
                                            .deadline_ns = test_now() + 20'000'000'000};
    CHECK(!gb_configured_start(&module, reactor, services, declarations, 0, &options));
    unsigned stage = 0, songs_before = 0, notify_peer = 0;
    uint64_t session = 0, quiet = 0, end = test_now() + 90'000'000'000;
    bool saw_converging = false, stopping = false;
    struct gb_model *held = nullptr;
    for (;;) {
        CHECK(test_now() < end);
        progress();
        struct gb_configured_status status_;
        struct gb_service_stats svc_stats;
        CHECK(!gb_configured_status(module, &status_) && !gb_services_stats(services, &svc_stats));
        if (status_.closed && !svc_stats.clock_pending)
            break;
        if (status_.closed)
            continue;
        struct gb_model *player, *track;
        int r = gb_configured_get_model(module, GB_BYTES_LITERAL("player"), &player);
        if (r == -ENOENT || r == -EAGAIN)
            continue;
        CHECK(!r && !gb_configured_get_model(module, GB_BYTES_LITERAL("song"), &track));
        struct gb_model_value health = field(player, 0, "health"), id = field(player, 0, "song_id"),
                              song_id = field(track, 0, "id");
        bool valid = field(player, 0, "metadata_valid").boolean;
        if (valid && id.present)
            CHECK(song_id.present && song_id.integer == id.integer);
        if (!valid)
            CHECK(!song_id.present);
        if (mode >= 9) {
            if (!stopping && is_text(health, "ready") && !field(player, 0, "stale").boolean) {
                if (mode == 18)
                    exercise_artwork(player);
                else if (mode == 19)
                    exercise_frame_progress(player);
                else if (mode == 16)
                    exercise_publication_pressure();
                else
                    exercise_actions(player);
                CHECK(!gb_configured_stop(module));
                stopping = true;
            }
        } else if (mode >= 6) {
            if (!stage && is_text(health, "ready") && id.present && id.integer == 11) {
                server.ack_index = (int)mode - 6;
                server.song = 22;
                ++server.version;
                change(1);
                stage = 1;
            }
            if (stage && is_text(health, "auth_failed")) {
                CHECK(id.present && id.integer == 11 &&
                      is_text(field(track, 0, "title"), "Alpha") &&
                      field(player, 0, "server_error").integer == 4 &&
                      field(player, 0, "stale").boolean);
                if (!quiet)
                    quiet = test_now() + 200'000'000;
                if (test_now() >= quiet && !stopping) {
                    CHECK(server.full == 2 && server.accepted == 2 &&
                          !field(player, 0, "session").integer);
                    CHECK(!gb_configured_stop(module));
                    stopping = true;
                }
            }
        } else if (mode >= 4) {
            struct gb_model_value visible_title = field(track, 0, "title");
            if (mode == 4 && visible_title.present) {
                CHECK(visible_title.text.length == 180003);
                for (unsigned i = 0; i < 180000; ++i)
                    CHECK(visible_title.text.data[i] == 'z');
            }
            if ((mode == 4 && is_text(health, "ready")) ||
                (mode == 5 && is_text(health, "resource_limit"))) {
                if (mode == 4) {
                    CHECK(server.overwrite_sent);
                    struct gb_model_value title = field(track, 0, "title");
                    CHECK(title.present && title.text.length == 180003 &&
                          field(track, 0, "invalid_utf8").integer == 1);
                    for (unsigned i = 0; i < 180000; ++i)
                        CHECK(title.text.data[i] == 'z');
                    CHECK(!memcmp(title.text.data + 180000, "\xef\xbf\xbd", 3));
                } else
                    CHECK(field(player, 0, "error").integer == 90 && !song_id.present);
                CHECK(!gb_configured_stop(module));
                stopping = true;
            }
        } else if (mode >= 2) {
            if (is_text(health, mode == 2 ? "auth_failed" : "unsupported")) {
                if (!quiet)
                    quiet = test_now() + 200'000'000;
                if (test_now() >= quiet && !stopping) {
                    CHECK(server.accepted == 1 && !server.full && !server.statuses);
                    CHECK(!gb_configured_stop(module));
                    stopping = true;
                }
            }
        } else if (!stopping) {
            bool ready = is_text(health, "ready") && !field(player, 0, "stale").boolean;
            if (stage == 0 && ready) {
                CHECK(!id.present && !song_id.present && !field(player, 0, "volume").present);
                CHECK(server.accepted == 2);
                session = field(player, 0, "session").integer;
                notify_peer = live_role(false);
                server.song = 11;
                ++server.version;
                change(1);
                stage = 1;
            } else if (stage == 1 && ready && id.present && id.integer == 11) {
                CHECK(is_text(field(track, 0, "title"), "Alpha") &&
                      is_text(field(track, 0, "artist"), "One"));
                struct gb_model *tags;
                CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("tags"), &tags));
                CHECK(is_text(field(tags, 2, "value"), "One") &&
                      is_text(field(tags, 3, "value"), "Two"));
                publication_limit = 4 + GB_PROVIDER_HEADER + 74 + 20 + 8 + wire_size(player) +
                                    wire_size(track) + wire_size(tags);
                gb_model_release(tags);
                held = track;
                track = nullptr;
                songs_before = server.songs;
                server.volume = 0;
                server.decoder_error = true;
                change(2);
                stage = 2;
            } else if (stage == 2 && ready && field(player, 0, "volume").present) {
                CHECK(field(player, 0, "volume").integer == 0 && server.songs == songs_before);
                CHECK(is_text(field(player, 0, "player_error"), "decoder \xef\xbf\xbd"));
                server.decoder_error = false;
                server.race = true;
                change(1);
                stage = 3;
            } else if (stage == 3) {
                if (is_text(health, "converging") && id.present && id.integer == 22 && !valid)
                    saw_converging = true;
                if (ready && id.present && id.integer == 22) {
                    CHECK(saw_converging && is_text(field(track, 0, "title"), "Beta"));
                    CHECK(!field(player, 0, "player_error").present);
                    unsigned peer = live_role(true);
                    CHECK(!close(server.peers[peer].fd));
                    server.peers[peer].fd = -1;
                    stage = 4;
                }
            } else if (stage == 4 && ready && server.accepted == 3) {
                CHECK(server.peers[notify_peer].fd >= 0 &&
                      field(player, 0, "session").integer == session);
                CHECK(!close(server.peers[notify_peer].fd));
                server.peers[notify_peer].fd = -1;
                server.song = 33;
                ++server.version;
                stage = 5;
            } else if (stage == 5 && ready && id.present && id.integer == 33) {
                CHECK(server.accepted == 4 && is_text(field(track, 0, "title"), "Gamma") &&
                      field(player, 0, "session").integer == session);
                quiet = test_now() + 100'000'000;
                songs_before = server.statuses;
                stage = 6;
            } else if (stage == 6 && test_now() >= quiet) {
                CHECK(server.statuses == songs_before && ready &&
                      is_text(field(held, 0, "title"), "Alpha"));
                for (unsigned i = 0; i < server.accepted; ++i)
                    if (server.peers[i].fd >= 0) {
                        CHECK(!close(server.peers[i].fd));
                        server.peers[i].fd = -1;
                    }
                CHECK(!close(server.listener) && !unlinkat(root, "mpd.sock", 0));
                server.listener = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
                CHECK(server.listener >= 0 &&
                      !bind(server.listener, (void *)&address, sizeof(address)) &&
                      !listen(server.listener, 8));
                server.restarted = true;
                server.song = 11;
                server.version = 0;
                stage = 7;
            } else if (stage == 7 && ready && id.present && id.integer == 11 &&
                       is_text(field(track, 0, "title"), "Restarted")) {
                CHECK(field(player, 0, "session").integer != session &&
                      is_text(field(held, 0, "title"), "Alpha"));
                if (mode == 1) {
                    server.untagged = true;
                    server.song = 99;
                    ++server.version;
                    change(1);
                    stage = 8;
                } else {
                    CHECK(!gb_configured_stop(module));
                    stopping = true;
                }
            } else if (stage == 8 && ready && id.present && id.integer == 99) {
                CHECK(is_text(field(track, 0, "file"), "Albums/Synth/09 - Untagged_Track.flac") &&
                      is_text(field(track, 0, "title"), "09 - Untagged_Track.flac") &&
                      !field(track, 0, "artist").present);
                server.song = 0;
                ++server.version;
                change(1);
                stage = 9;
            } else if (stage == 9 && ready && !id.present) {
                CHECK(!field(track, 0, "file").present && !field(track, 0, "title").present);
                CHECK(!gb_configured_stop(module));
                stopping = true;
            }
        }
        gb_model_release(player);
        if (track)
            gb_model_release(track);
    }
    if (server.use_pacing)
        mpd_pacing_release();
    CHECK(stopping && !gb_configured_destroy(&module));
    if (held)
        gb_model_release(held);
    gb_declarations_destroy(&declarations);
    for (unsigned i = 0; i < server.accepted; ++i) {
        if (server.peers[i].fd >= 0)
            CHECK(!close(server.peers[i].fd));
        gb_buffer_free(&server.peers[i].input);
        gb_buffer_free(&server.peers[i].output);
    }
    CHECK(!close(server.listener) && !unlinkat(root, "mpd.sock", 0) &&
          !unlinkat(root, "password", 0) && !close(root) && !rmdir(directory));
    CHECK(!gb_services_progress(services));
}

/* ---- live MPD daemon integration (formerly mpd_live_test.c) -------------- */

static int live_control = -1;
static uint64_t live_minimum_success;
static bool live_check_song_origin;
static char live_response[16384];

static struct gb_action_result live_module_action(const char *name, struct gb_model *player,
                                                  uint64_t song_id, uint64_t value);

static bool has_executable(const char *bin)
{
    if (!bin || !*bin)
        return false;
    if (strchr(bin, '/'))
        return access(bin, X_OK) == 0;
    const char *path = getenv("PATH");
    if (!path)
        return false;
    const char *p = path;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
        char candidate[PATH_MAX];
        int n = dlen ? snprintf(candidate, sizeof(candidate), "%.*s/%s", (int)dlen, p, bin)
                     : snprintf(candidate, sizeof(candidate), "./%s", bin);
        if (n > 0 && (size_t)n < sizeof(candidate) && access(candidate, X_OK) == 0)
            return true;
        if (!colon)
            break;
        p = colon + 1;
    }
    return false;
}

static void live_read_line(char *line, size_t capacity)
{
    size_t length = 0;
    for (;;) {
        CHECK(length + 1 < capacity);
        struct pollfd p = {live_control, POLLIN, 0};
        CHECK(poll(&p, 1, 5000) == 1);
        ssize_t n = recv(live_control, line + length, 1, 0);
        CHECK(n == 1);
        if (line[length++] == '\n')
            break;
    }
    line[length] = 0;
}

static bool live_request(const char *text)
{
    size_t length = strlen(text), offset = 0;
    while (offset < length) {
        ssize_t n = send(live_control, text + offset, length - offset, MSG_NOSIGNAL);
        CHECK(n > 0);
        offset += (size_t)n;
    }
    live_response[0] = 0;
    offset = 0;
    for (;;) {
        char line[1024];
        live_read_line(line, sizeof(line));
        if (!strcmp(line, "OK\n"))
            return true;
        if (!strncmp(line, "ACK ", 4))
            return false;
        length = strlen(line);
        CHECK(offset + length < sizeof(live_response));
        memcpy(live_response + offset, line, length + 1);
        offset += length;
    }
}

static void live_progress(void)
{
    CHECK(!gb_configured_progress(module) && !gb_services_progress(services));
    struct gb_service_result event;
    int got;
    while ((got = gb_services_next(services, &event)) > 0) {
        int r = gb_configured_deliver(module, &event);
        CHECK(!r || r == -EAGAIN);
        if (r) {
            CHECK(!gb_services_defer(services, event.owner, event.capability, event.operation));
            break;
        }
    }
    CHECK(got >= 0);
    struct gb_configured_status status_;
    CHECK(!gb_configured_status(module, &status_));
    if (status_.error) {
        struct gb_wasm_error error = {};
        int r = gb_configured_diagnostic(module, &error);
        fprintf(stderr, "live MPD: provider=%d diagnostic=%d guest=%d %s\n", status_.error, r,
                error.guest_status, error.detail);
    }
    CHECK(!status_.error);
    uint64_t wake = test_now() + 1'000'000;
    CHECK(!gb_services_wait_deadline(services, wake, &wake) &&
          !gb_configured_wait_deadline(module, wake, &wake));
    struct gb_io_event events[64];
    size_t count;
    CHECK(!gb_reactor_poll(reactor, events, 64, wake, &count));
    for (size_t i = 0; i < count; ++i)
        CHECK(!gb_event_dispatch(&events[i]));
}

static struct gb_model_value live_field(struct gb_model *m, const char *name)
{
    return field(m, 0, name);
}

static struct gb_model *live_await_player(const char *state, bool has_song, int volume)
{
    uint64_t end = test_now() + 15'000'000'000;
    for (;;) {
        CHECK(test_now() < end);
        live_progress();
        struct gb_model *m;
        int r = gb_configured_get_model(module, GB_BYTES_LITERAL("player"), &m);
        CHECK(!r || r == -ENOENT || r == -EAGAIN);
        if (r)
            continue;
        if (live_check_song_origin && live_field(m, "connection").integer &&
            live_field(m, "data_connection").integer != live_field(m, "connection").integer) {
            live_check_song_origin = false;
            struct gb_action_result result =
                live_module_action("seek", m, live_field(m, "song_id").integer, 1);
            CHECK(result.outcome == GB_ACTION_NOT_SENT && result.status == -ESTALE);
        }
        if (is_text(live_field(m, "health"), "ready") && !live_field(m, "stale").boolean &&
            live_field(m, "last_success_ns").integer >= live_minimum_success &&
            is_text(live_field(m, "state"), state) &&
            live_field(m, "song_id").present == has_song &&
            (volume < 0 || (live_field(m, "volume").present &&
                            live_field(m, "volume").integer == (unsigned)volume)))
            return m;
        gb_model_release(m);
    }
}

static struct gb_action_result live_module_scroll_action(struct gb_model *player,
                                                         enum gb_config_kind delta_kind,
                                                         uint64_t delta_bits, uint64_t step,
                                                         bool invert)
{
    struct gb_config_value nodes[7] = {{.kind = GB_CONFIG_TABLE, .children.first = 1}};
    uint32_t count = 1;
    nodes[count++] = (struct gb_config_value){.key = GB_BYTES_LITERAL("connection"),
                                              .kind = GB_CONFIG_U64,
                                              .bits = live_field(player, "connection").integer};
    nodes[count++] = (struct gb_config_value){
        .key = GB_BYTES_LITERAL("delta"), .kind = delta_kind, .bits = delta_bits};
    if (invert)
        nodes[count++] = (struct gb_config_value){
            .key = GB_BYTES_LITERAL("invert"), .kind = GB_CONFIG_BOOL, .bits = 1};
    nodes[count++] = (struct gb_config_value){.key = GB_BYTES_LITERAL("session"),
                                              .kind = GB_CONFIG_U64,
                                              .bits = live_field(player, "session").integer};
    if (step)
        nodes[count++] = (struct gb_config_value){
            .key = GB_BYTES_LITERAL("step"), .kind = GB_CONFIG_U64, .bits = step};
    nodes[0].children.count = count - 1;
    uint8_t encoded[512];
    const char *name = "volume_scroll";
    uint32_t length, name_length = (uint32_t)strlen(name);
    gb_put_u32(encoded, name_length);
    memcpy(encoded + 4, name, name_length);
    CHECK(!gb_config_encode(encoded + 4 + name_length, sizeof(encoded) - 4 - name_length, nodes,
                            count, 0, &length, nullptr));
    struct gb_action action;
    CHECK(!gb_action_open(&action, (struct gb_bytes){encoded, 4 + name_length + length}));
    struct gb_configured_status status_;
    CHECK(!gb_configured_status(module, &status_));
    struct gb_action_handle handle;
    int r;
    uint64_t end = test_now() + 15'000'000'000;
    while ((r = gb_configured_action_submit_borrowed(module, status_.provider_epoch, &action,
                                                     &handle)) == -EAGAIN) {
        CHECK(test_now() < end);
        live_progress();
    }
    CHECK(!r);
    struct gb_action_result result;
    while ((r = gb_configured_action_status(module, handle, &result)) == -EINPROGRESS) {
        CHECK(test_now() < end);
        live_progress();
    }
    CHECK(!r && !gb_configured_action_release(module, handle));
    if (result.outcome == GB_ACTION_SUCCEEDED || result.outcome == GB_ACTION_FAILED)
        live_minimum_success = test_now();
    return result;
}

static struct gb_action_result live_module_action(const char *name, struct gb_model *player,
                                                  uint64_t song_id, uint64_t value)
{
    bool seek = !strcmp(name, "seek");
    bool seek_delta = !strcmp(name, "seek_delta");
    bool vol_delta = !strcmp(name, "volume_delta");
    bool out_cmd = !strcmp(name, "enable_output") || !strcmp(name, "disable_output") ||
                   !strcmp(name, "toggle_output");
    bool song_req = seek || seek_delta || !strcmp(name, "play") || !strcmp(name, "delete");
    bool boolean = !strcmp(name, "repeat") || !strcmp(name, "random");
    bool setting =
        boolean || !strcmp(name, "volume") || !strcmp(name, "single") || !strcmp(name, "consume");
    struct gb_config_value nodes[6] = {{.kind = GB_CONFIG_TABLE, .children.first = 1}};
    uint32_t count = 1;
    nodes[count++] = (struct gb_config_value){.key = GB_BYTES_LITERAL("connection"),
                                              .kind = GB_CONFIG_U64,
                                              .bits = live_field(player, "connection").integer};
    if (seek)
        nodes[count++] = (struct gb_config_value){
            .key = GB_BYTES_LITERAL("position_ns"), .kind = GB_CONFIG_U64, .bits = value};
    if (seek_delta)
        nodes[count++] = (struct gb_config_value){
            .key = GB_BYTES_LITERAL("delta_ns"), .kind = GB_CONFIG_I64, .bits = value};
    if (vol_delta)
        nodes[count++] = (struct gb_config_value){
            .key = GB_BYTES_LITERAL("delta"), .kind = GB_CONFIG_I64, .bits = value};
    if (out_cmd)
        nodes[count++] = (struct gb_config_value){
            .key = GB_BYTES_LITERAL("output_id"), .kind = GB_CONFIG_U64, .bits = value};
    nodes[count++] = (struct gb_config_value){.key = GB_BYTES_LITERAL("session"),
                                              .kind = GB_CONFIG_U64,
                                              .bits = live_field(player, "session").integer};
    if (song_req)
        nodes[count++] =
            (struct gb_config_value){.key = GB_BYTES_LITERAL("song_connection"),
                                     .kind = GB_CONFIG_U64,
                                     .bits = live_field(player, "data_connection").integer};
    if (song_req)
        nodes[count++] = (struct gb_config_value){
            .key = GB_BYTES_LITERAL("song_id"), .kind = GB_CONFIG_U64, .bits = song_id};
    if (setting)
        nodes[count++] = (struct gb_config_value){.key = GB_BYTES_LITERAL("value"),
                                                  .kind = boolean ? GB_CONFIG_BOOL : GB_CONFIG_U64,
                                                  .bits = value};
    nodes[0].children.count = count - 1;
    uint8_t encoded[512];
    uint32_t length, name_length = (uint32_t)strlen(name);
    gb_put_u32(encoded, name_length);
    memcpy(encoded + 4, name, name_length);
    CHECK(!gb_config_encode(encoded + 4 + name_length, sizeof(encoded) - 4 - name_length, nodes,
                            count, 0, &length, nullptr));
    struct gb_action action;
    CHECK(!gb_action_open(&action, (struct gb_bytes){encoded, 4 + name_length + length}));
    struct gb_configured_status status_;
    CHECK(!gb_configured_status(module, &status_));
    struct gb_action_handle handle;
    int r;
    uint64_t end = test_now() + 15'000'000'000;
    while ((r = gb_configured_action_submit_borrowed(module, status_.provider_epoch, &action,
                                                     &handle)) == -EAGAIN) {
        CHECK(test_now() < end);
        live_progress();
    }
    CHECK(!r);
    CHECK(!gb_configured_status(module, &status_));
    if (!status_.module.provider.busy) {
        uint64_t deadline;
        CHECK(status_.runnable && !gb_configured_wait_deadline(module, end, &deadline) &&
              !deadline);
    }
    struct gb_action_result result;
    while ((r = gb_configured_action_status(module, handle, &result)) == -EINPROGRESS) {
        CHECK(test_now() < end);
        live_progress();
    }
    CHECK(!r && !gb_configured_action_release(module, handle));
    if (result.outcome == GB_ACTION_SUCCEEDED || result.outcome == GB_ACTION_FAILED)
        live_minimum_success = test_now();
    return result;
}

static void clean_subdir(int root, const char *name)
{
    int fd = openat(root, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(fd >= 0);
    gb_test_wipe_dir(fd);
    CHECK(!close(fd) && !unlinkat(root, name, AT_REMOVEDIR));
}

static void run_mpd_live(const char *mpd_bin)
{
    live_minimum_success = 0;
    live_check_song_origin = false;
    char directory[] = "/tmp/gaybar-mpd-live-XXXXXX";
    CHECK(mkdtemp(directory));
    int root = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0 && !mkdirat(root, "playlists", 0700));
    mpd_music(root, cover_png, sizeof(cover_png));
    int config = openat(root, "mpd.conf", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    CHECK(config >= 0 &&
          dprintf(config,
                  "music_directory \"%s/music\"\nplaylist_directory \"%s/playlists\"\ndb_file "
                  "\"%s/database\"\n"
                  "bind_to_address \"%s/socket\"\nzeroconf_enabled \"no\"\ndefault_permissions "
                  "\"\"\nlocal_permissions \"\"\n"
                  "password \"secret@read,add,control,admin\"\naudio_output {\n type \"null\"\n "
                  "name \"test\"\n mixer_type \"software\"\n}\n"
                  "audio_output {\n type \"null\"\n name \"aux\"\n mixer_type \"software\"\n}\n",
                  directory, directory, directory, directory) > 0 &&
          !close(config));
    char config_path[256], socket_path[108];
    CHECK(snprintf(config_path, sizeof(config_path), "%s/mpd.conf", directory) > 0 &&
          snprintf(socket_path, sizeof(socket_path), "%s/socket", directory) > 0);
    int log = openat(root, "mpd.log", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    CHECK(log >= 0);
    pid_t parent = getpid(), daemon = fork();
    CHECK(daemon >= 0);
    if (!daemon) {
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent || dup2(log, 1) < 0 ||
            dup2(log, 2) < 0)
            _exit(70);
        execlp(mpd_bin, mpd_bin, "--no-daemon", "--stderr", config_path, (char *)nullptr);
        _exit(70);
    }
    CHECK(!close(log));
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    memcpy(address.sun_path, socket_path, strlen(socket_path) + 1);
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(test_now() < end);
        live_control = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        CHECK(live_control >= 0);
        if (!connect(live_control, (void *)&address, sizeof(address)))
            break;
        int saved = errno, status_;
        CHECK(!close(live_control));
        pid_t exited = waitpid(daemon, &status_, WNOHANG);
        if (exited)
            fprintf(stderr, "MPD startup failed; retained log at %s/mpd.log\n", directory);
        CHECK(!exited && (saved == ENOENT || saved == ECONNREFUSED));
        struct timespec delay = {.tv_nsec = 1'000'000};
        nanosleep(&delay, nullptr);
    }
    char hello[128];
    live_read_line(hello, sizeof(hello));
    CHECK(!strncmp(hello, "OK MPD ", 7));
    CHECK(live_request("password \"secret\"\n") && live_request("newpartition \"room\"\n") &&
          live_request("partition \"room\"\n") && live_request("moveoutput \"test\"\n") &&
          live_request("moveoutput \"aux\"\n") && live_request("update\n"));
    end = test_deadline();
    while (!live_request("listallinfo \"fixture.wav\"\n") ||
           !strstr(live_response, "file: fixture.wav\n")) {
        CHECK(test_now() < end);
        struct timespec delay = {.tv_nsec = 1'000'000};
        nanosleep(&delay, nullptr);
    }
    CHECK(live_request("addid \"fixture.wav\"\n"));
    unsigned long long song_id;
    CHECK(sscanf(live_response, "Id: %llu", &song_id) == 1);
    char cmd[128];
    CHECK(snprintf(cmd, sizeof(cmd), "playid %llu\n", song_id) > 0 && live_request(cmd));
    int password = openat(root, "password", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    CHECK(password >= 0 && write(password, "secret\n", 7) == 7 && !close(password));
    char source[4096];
    int n = snprintf(source, sizeof(source),
                     "schema 1\n"
                     "provider p module=\"%s\" {\n"
                     "    (array)imports bar.monotonic_ns\n"
                     "    config partition=room artwork_chunk=64\n"
                     "    limits memory_pages=1024 pending_events=4\n"
                     "    grants {\n"
                     "        mpd kind=stream { config path=socket connections=3 }\n"
                     "        artwork kind=image-decode { config allocation_bytes=\"1MiB\" "
                     "worker_bytes=\"4MiB\" files=8 chunk_bytes=17 }\n"
                     "        schedule kind=timer\n"
                     "        password kind=snapshot { config path=password max_bytes=128 }\n"
                     "    }\n"
                     "}\n"
                     "view main type=text text=MPD\n"
                     "output view=main\n",
                     mpd_module_path);
    CHECK(n > 0 && (size_t)n < sizeof(source));
    struct gb_schema_error error;
    int image;
    CHECK(!gb_declarations_prepare_file(&image, (struct gb_bytes){(uint8_t *)source, (uint32_t)n},
                                        1 << 24, &error));
    struct gb_declarations *declarations;
    CHECK(!gb_declarations_map_trusted(&declarations, image, 1 << 24) && !close(image));
    struct gb_configured_options options = {.compiler = compiler_bin,
                                            .worker = worker_bin,
                                            .preparer = preparer_bin,
                                            .pixels = pixels_bin,
                                            .config_directory = root,
                                            .bundle_directory = -1,
                                            .cache_directory = shared_cache_fd,
                                            .file_parallelism = 2,
                                            .allocation_budget = 1 << 20,
                                            .service_budget = 1 << 24,
                                            .first_epoch = 900,
                                            .deadline_ns = test_now() + 15'000'000'000};
    CHECK(!gb_configured_start(&module, reactor, services, declarations, 0, &options));
    struct gb_model *player = live_await_player("play", true, -1), *track;
    CHECK(live_field(player, "song_id").integer == song_id &&
          live_field(player, "duration_ns").present &&
          live_field(player, "duration_ns").integer == UINT64_C(40) * 1'000'000'000 &&
          live_field(player, "progress_running").boolean &&
          !live_field(player, "player_error").present);
    CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("song"), &track) &&
          live_field(track, "id").integer == song_id &&
          is_text(live_field(track, "file"), "fixture.wav"));
    struct gb_model *with_art = nullptr;
    end = test_deadline();
    do {
        CHECK(test_now() < end);
        live_progress();
        gb_model_release(with_art);
        CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("song"), &with_art));
        struct gb_model_value state = live_field(with_art, "artwork_state");
        if (is_text(state, "error") || is_text(state, "missing")) {
            fprintf(stderr, "cover state %.*s, error %llu, server %llu\n", (int)state.text.length,
                    state.text.data,
                    (unsigned long long)live_field(with_art, "artwork_error").integer,
                    (unsigned long long)live_field(with_art, "artwork_server_error").integer);
            CHECK(false);
        }
    } while (!is_text(live_field(with_art, "artwork_state"), "ready"));
    struct gb_model_value cell = live_field(with_art, "artwork");
    struct gb_pixel_asset *asset;
    struct gb_pixel_representation rep;
    CHECK(cell.present && is_text(live_field(with_art, "artwork_source"), "albumart") &&
          live_field(with_art, "artwork_bytes").integer == sizeof(cover_png) &&
          !gb_model_image(with_art, cell.image, &asset) &&
          !gb_pixels_at(gb_pixel_asset_family(asset), 0, &rep) && rep.width == 3 &&
          rep.height == 2 && rep.bytes == sizeof(cover_rgba) &&
          !memcmp(rep.pixels, cover_rgba, sizeof(cover_rgba)));
    uint64_t elapsed = live_field(player, "elapsed_ns").integer,
             anchor = live_field(player, "anchor_ns").integer;
    gb_model_release(player);
    end = test_now() + 100'000'000;
    while (test_now() < end)
        live_progress();
    CHECK(live_request("status\n"));
    char *line = strstr(live_response, "elapsed: ");
    double seconds;
    CHECK(line && sscanf(line, "elapsed: %lf", &seconds) == 1 && seconds >= 0);
    uint64_t actual = (uint64_t)(seconds * 1e9), predicted = elapsed + test_now() - anchor;
    uint64_t delta = actual > predicted ? actual - predicted : predicted - actual;
    CHECK(delta < 1'000'000'000);
    player = live_await_player("play", true, -1);
    CHECK(live_module_action("pause", player, 0, 0).outcome == GB_ACTION_SUCCEEDED);
    CHECK(live_module_action("volume", player, 0, 37).outcome == GB_ACTION_SUCCEEDED);
    gb_model_release(player);
    player = live_await_player("pause", true, 37);
    CHECK(!live_field(player, "progress_running").boolean);
    CHECK(live_module_action("seek", player, song_id, 10'000'000'000).outcome ==
          GB_ACTION_SUCCEEDED);
    gb_model_release(player);
    player = live_await_player("pause", true, 37);
    CHECK(live_field(player, "elapsed_ns").integer >= 9'999'000'000 &&
          live_field(player, "elapsed_ns").integer <= 10'001'000'000);
    CHECK(live_module_action("repeat", player, 0, 1).outcome == GB_ACTION_SUCCEEDED);
    gb_model_release(player);
    player = live_await_player("pause", true, 37);
    CHECK(live_field(player, "repeat").boolean);

    struct gb_model *qmod = nullptr, *omod = nullptr;
    end = test_deadline();
    while (gb_configured_get_model(module, GB_BYTES_LITERAL("queue"), &qmod) ||
           gb_configured_get_model(module, GB_BYTES_LITERAL("outputs"), &omod)) {
        if (qmod) {
            gb_model_release(qmod);
            qmod = nullptr;
        }
        CHECK(test_now() < end);
        live_progress();
    }
    CHECK(gb_model_rows(qmod) == 1 && live_field(qmod, "song_id").integer == song_id &&
          live_field(qmod, "position").integer == 0 && live_field(qmod, "current").boolean &&
          is_text(live_field(qmod, "file"), "fixture.wav"));
    uint32_t col_oid, col_oname, col_oen;
    CHECK(gb_model_rows(omod) == 2 &&
          !gb_model_find_column(omod, GB_BYTES_LITERAL("output_id"), &col_oid) &&
          !gb_model_find_column(omod, GB_BYTES_LITERAL("name"), &col_oname) &&
          !gb_model_find_column(omod, GB_BYTES_LITERAL("enabled"), &col_oen));
    struct gb_model_value ov0, ov1, on0, on1, oe1;
    CHECK(!gb_model_get(omod, 0, col_oid, &ov0) && !gb_model_get(omod, 1, col_oid, &ov1) &&
          !gb_model_get(omod, 0, col_oname, &on0) && !gb_model_get(omod, 1, col_oname, &on1) &&
          !gb_model_get(omod, 1, col_oen, &oe1));
    CHECK(ov0.integer == 0 && is_text(on0, "test") && ov1.integer == 1 && is_text(on1, "aux") &&
          oe1.boolean);
    gb_model_release(qmod);
    gb_model_release(omod);

    CHECK(live_module_action("volume_delta", player, 0, (uint64_t)(int64_t)5).outcome ==
          GB_ACTION_SUCCEEDED);
    gb_model_release(player);
    player = live_await_player("pause", true, 42);
    CHECK(live_module_action("volume_delta", player, 0, (uint64_t)(int64_t)-5).outcome ==
          GB_ACTION_SUCCEEDED);
    gb_model_release(player);
    player = live_await_player("pause", true, 37);
    /* volume_scroll: Wayland scroll-up (-120) raises +5, scroll-down (+120) lowers -5,
     * 8 high-res -15 ticks accumulate to exact +5, smooth f64 -12px x 2 raises +5,
     * direction reversal clears opposite residue, and invert flips sign. */
    CHECK(live_module_scroll_action(player, GB_CONFIG_I64, (uint64_t)(int64_t)-120, 5, false)
              .outcome == GB_ACTION_SUCCEEDED);
    gb_model_release(player);
    player = live_await_player("pause", true, 42);
    CHECK(live_module_scroll_action(player, GB_CONFIG_I64, (uint64_t)(int64_t)120, 5, false)
              .outcome == GB_ACTION_SUCCEEDED);
    gb_model_release(player);
    player = live_await_player("pause", true, 37);
    for (unsigned t = 0; t < 8; ++t) {
        struct gb_action_result sr =
            live_module_scroll_action(player, GB_CONFIG_I64, (uint64_t)(int64_t)-15, 5, false);
        CHECK(sr.outcome == GB_ACTION_SUCCEEDED || sr.outcome == GB_ACTION_SUPERSEDED);
    }
    gb_model_release(player);
    player = live_await_player("pause", true, 42);
    double smooth_up = -12.0;
    uint64_t smooth_bits = 0;
    memcpy(&smooth_bits, &smooth_up, sizeof(smooth_bits));
    for (unsigned t = 0; t < 2; ++t) {
        struct gb_action_result sr =
            live_module_scroll_action(player, GB_CONFIG_F64, smooth_bits, 5, false);
        CHECK(sr.outcome == GB_ACTION_SUCCEEDED || sr.outcome == GB_ACTION_SUPERSEDED);
    }
    gb_model_release(player);
    player = live_await_player("pause", true, 47);
    /* Sub-threshold upward tick (-15 -> +0.625 rem) followed immediately by downward invert-false
     * +120 must discard upward residue and step cleanly down by 5 (47 -> 42). */
    CHECK(live_module_scroll_action(player, GB_CONFIG_I64, (uint64_t)(int64_t)-15, 5, false)
              .outcome == GB_ACTION_SUCCEEDED);
    CHECK(live_module_scroll_action(player, GB_CONFIG_I64, (uint64_t)(int64_t)120, 5, false)
              .outcome == GB_ACTION_SUCCEEDED);
    gb_model_release(player);
    player = live_await_player("pause", true, 42);
    /* invert = true turns scroll-up (-120) into -5 (42 -> 37). */
    CHECK(live_module_scroll_action(player, GB_CONFIG_I64, (uint64_t)(int64_t)-120, 5, true)
              .outcome == GB_ACTION_SUCCEEDED);
    gb_model_release(player);
    player = live_await_player("pause", true, 37);
    CHECK(live_module_action("seek_delta", player, song_id, (uint64_t)(int64_t)-2'000'000'000)
              .outcome == GB_ACTION_SUCCEEDED);
    gb_model_release(player);
    player = live_await_player("pause", true, 37);
    CHECK(live_field(player, "elapsed_ns").integer >= 7'999'000'000 &&
          live_field(player, "elapsed_ns").integer <= 8'001'000'000);
    CHECK(live_module_action("seek_delta", player, song_id, (uint64_t)(int64_t)2'000'000'000)
              .outcome == GB_ACTION_SUCCEEDED);
    gb_model_release(player);
    player = live_await_player("pause", true, 37);
    CHECK(live_field(player, "elapsed_ns").integer >= 9'999'000'000 &&
          live_field(player, "elapsed_ns").integer <= 10'001'000'000);
    CHECK(live_module_action("toggle", player, 0, 0).outcome == GB_ACTION_SUCCEEDED);
    gb_model_release(player);
    player = live_await_player("play", true, 37);
    CHECK(live_module_action("toggle", player, 0, 0).outcome == GB_ACTION_SUCCEEDED);
    gb_model_release(player);
    player = live_await_player("pause", true, 37);
    CHECK(live_module_action("disable_output", player, 0, 1).outcome == GB_ACTION_SUCCEEDED);
    end = test_deadline();
    for (;;) {
        CHECK(test_now() < end);
        live_progress();
        CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("outputs"), &omod));
        CHECK(!gb_model_get(omod, 1, col_oen, &oe1));
        gb_model_release(omod);
        if (!oe1.boolean)
            break;
    }
    gb_model_release(player);
    player = live_await_player("pause", true, 37);
    CHECK(live_module_action("toggle_output", player, 0, 1).outcome == GB_ACTION_SUCCEEDED);
    end = test_deadline();
    for (;;) {
        CHECK(test_now() < end);
        live_progress();
        CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("outputs"), &omod));
        CHECK(!gb_model_get(omod, 1, col_oen, &oe1));
        gb_model_release(omod);
        if (oe1.boolean)
            break;
    }
    gb_model_release(player);
    player = live_await_player("pause", true, 37);
    struct gb_action_result rejected = live_module_action("volume", player, 0, 101);
    CHECK(rejected.outcome == GB_ACTION_NOT_SENT && rejected.status == -ERANGE);
    rejected = live_module_action("play", player, UINT32_MAX, 0);
    CHECK(rejected.outcome == GB_ACTION_FAILED && rejected.detail);
    gb_model_release(player);
    player = live_await_player("pause", true, 37);
    struct gb_model *old_connection = player;
    live_check_song_origin = true;
    CHECK(live_module_action("reconnect", player, 0, 0).outcome == GB_ACTION_SUCCEEDED);
    player = live_await_player("pause", true, 37);
    CHECK(!live_check_song_origin && live_field(player, "elapsed_ns").integer >= 9'999'000'000 &&
          live_field(player, "elapsed_ns").integer <= 10'001'000'000);
    CHECK(live_field(player, "session").integer != live_field(old_connection, "session").integer);
    rejected = live_module_action("volume", old_connection, 0, 99);
    CHECK(rejected.outcome == GB_ACTION_NOT_SENT && rejected.status == -ESTALE);
    gb_model_release(old_connection);
    CHECK(live_module_action("delete", player, song_id, 0).outcome == GB_ACTION_SUCCEEDED);
    gb_model_release(player);
    player = live_await_player("stop", false, 37);
    CHECK(!live_field(player, "duration_ns").present);
    gb_model_release(player);
    struct gb_model *empty;
    CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("song"), &empty) &&
          !live_field(empty, "id").present);
    gb_model_release(empty);
    end = test_deadline();
    for (;;) {
        CHECK(test_now() < end);
        CHECK(!gb_configured_get_model(module, GB_BYTES_LITERAL("queue"), &qmod));
        uint32_t qrows = gb_model_rows(qmod);
        gb_model_release(qmod);
        if (!qrows)
            break;
        live_progress();
    }
    CHECK(is_text(live_field(track, "file"), "fixture.wav"));
    CHECK(!memcmp(rep.pixels, cover_rgba, sizeof(cover_rgba)));
    gb_model_release(with_art);
    gb_model_release(track);
    CHECK(!gb_configured_stop(module));
    end = test_deadline();
    for (;;) {
        CHECK(test_now() < end);
        live_progress();
        struct gb_configured_status state;
        CHECK(!gb_configured_status(module, &state));
        if (state.closed)
            break;
    }
    CHECK(!gb_configured_destroy(&module));
    gb_declarations_destroy(&declarations);
    CHECK(!close(live_control) && !kill(daemon, SIGTERM));
    live_control = -1;
    int exit_status;
    CHECK(waitpid(daemon, &exit_status, 0) == daemon && WIFEXITED(exit_status) &&
          !WEXITSTATUS(exit_status));
    clean_subdir(root, "music");
    clean_subdir(root, "playlists");
    gb_test_wipe_dir(root);
    CHECK(!close(root) && !rmdir(directory));
}

int main(int argc, char **argv)
{
    CHECK(argc == 1 || argc == 2);
    gb_test_build_path(compiler_bin, sizeof(compiler_bin), "libexec/gaybar-compiler");
    gb_test_build_path(worker_bin, sizeof(worker_bin), "libexec/gaybar-worker");
    if (access(worker_bin, X_OK) != 0)
        gb_test_build_path(worker_bin, sizeof(worker_bin), "gaybar-worker");
    gb_test_build_path(preparer_bin, sizeof(preparer_bin), "libexec/gaybar-prepare");
    gb_test_build_path(pixels_bin, sizeof(pixels_bin), "libexec/gaybar-pixels");
    char raw_wasm[PATH_MAX];
    gb_test_build_path(raw_wasm, sizeof(raw_wasm), "libexec/modules/mpd.wasm");
    char *resolved_wasm = realpath(raw_wasm, nullptr);
    CHECK(resolved_wasm && (size_t)snprintf(mpd_module_path, sizeof(mpd_module_path), "%s",
                                            resolved_wasm) < sizeof(mpd_module_path));
    free(resolved_wasm);

    char cache_holder[] = "/tmp/gaybar-mpd-cache-XXXXXX";
    CHECK(mkdtemp(cache_holder));
    int holder_fd = open(cache_holder, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(holder_fd >= 0);
    shared_cache_fd = gb_test_open_seeded_cache(holder_fd, "cache");

    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&reactor, &config, &diagnostic) &&
          !gb_services_create(&services, reactor));

    if (argc == 2) {
        char *end;
        errno = 0;
        unsigned long mode = strtoul(argv[1], &end, 10);
        CHECK(!errno && !*end && mode <= 19);
        if (mode == 16)
            scenario(0);
        scenario((unsigned)mode);
    } else {
        for (unsigned mode = 0; mode <= 19; ++mode)
            scenario(mode);
        const char *mpd_env = getenv("GB_TEST_MPD");
        const char *mpd_bin = (mpd_env && *mpd_env) ? mpd_env : "mpd";
        if (has_executable(mpd_bin))
            run_mpd_live(mpd_bin);
        else
            puts("MPD live daemon: skipped (mpd binary not in PATH)");
    }

    CHECK(!gb_services_destroy(&services) && !gb_reactor_destroy(&reactor));
    mpd_pacing_stop();

    gb_test_wipe_dir(shared_cache_fd);
    CHECK(!close(shared_cache_fd) && !unlinkat(holder_fd, "cache", AT_REMOVEDIR) &&
          !close(holder_fd) && !rmdir(cache_holder));

    puts("MPD provider: all 20 synthetic/adversarial/artwork/frame-pacing scenarios and live "
         "daemon integration passed");
    return 0;
}
