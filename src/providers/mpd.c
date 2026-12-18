#include "module/model_writer.h"
#include "module/sdk.h"
#include "mpd_control.h"
#include "mpd_data.h"
#include <math.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

enum role { NOTIFY, COMMAND, ART, LINKS };
enum phase { DOWN, OPENING, LIVE, DRAINING };
enum query {
    NO_QUERY,
    HELLO,
    PASSWORD,
    COMMANDS,
    PARTITION,
    IDLE,
    STANDBY,
    SNAPSHOT,
    STATUS,
    QUEUE,
    OUTPUTS,
    ACTIONS,
    BINARY_LIMIT,
    PICTURE
};
enum { HAVE_IDLE = 1, HAVE_STATUS = 2, HAVE_SONG = 4, HAVE_PARTITION = 8 };
enum {
    HAVE_PICTURE = 1u << 24,
    HAVE_ALBUMART = 1u << 25,
    HAVE_BINARY_LIMIT = 1u << 26,
    HAVE_PLAYLISTINFO = 1u << 27,
    HAVE_OUTPUTS = 1u << 28,
    HAVE_LOCAL_DIR = 1u << 29
};
static_assert(GB_MPD_RECONNECT + 4 < 24);
enum art_state { ART_IDLE, ART_LOADING, ART_READY, ART_MISSING, ART_ERROR };
enum resume_state : uint8_t { DIRECT, EXPECT_IDLE_END, IDLE_ENDED };
static const char noidle[] = "noidle\n";
enum art_policy {
    EMBEDDED_FIRST,
    EXTERNAL_FIRST,
    EMBEDDED_ONLY,
    EXTERNAL_ONLY,
    LOCAL_FIRST,
    LOCAL_ONLY
};
struct art_entry {
    struct art_entry *next;
    uint64_t session, revision, handle, size;
    uint32_t length, modified_length, method, ack;
    int error;
    enum art_state state;
    uint8_t uri[];
};
struct artwork {
    struct gb_module_grant grant;
    struct gb_bytes music_dir;
    struct art_entry *cache, *job, *dropping;
    struct gb_buffer chunk;
    uint64_t revision, max_bytes, offset, request_offset, reported, pending, upload, peer_session,
        drop_retry;
    uint32_t count, limit, tried, chunk_at, sent, local_query_len, wire_limit, binary_read;
    enum gb_image_command command;
    enum art_policy policy;
    bool changed, retired, have_size, binary, ended, staged, settled, local_query_active;
    int local_error, reclaim_error;
    uint8_t local_query[1664];
};
enum { DIRTY_STATUS = 1, DIRTY_FULL = 2, DIRTY_QUEUE = 4, DIRTY_OUTPUTS = 8 };
enum health {
    CONNECTING,
    HEALTHY,
    CONVERGING,
    DISCONNECTED,
    AUTH_FAILED,
    UNSUPPORTED,
    RESOURCE_LIMIT,
    BAD_PROTOCOL
};
struct link {
    struct gb_module_stream_connection connection;
    struct gb_mpd_wire wire;
    struct gb_buffer input, output;
    const uint8_t *read_view;
    uint32_t input_at, received, written, writing, commands, callbacks, notifications;
    uint32_t batch_start, batch_count, batch_done;
    uint64_t input_observed, read_id, write_id, close_id, deadline, retry_at, backoff;
    enum phase phase;
    enum query query;
    enum resume_state resume;
    int failure;
    bool response_done, setup, idle_written, closed, ack_seen;
};
enum intent_state : uint8_t { INTENT_QUEUED, INTENT_BATCH, INTENT_DONE };
struct intent {
    uint64_t operation;
    union {
        struct gb_mpd_control control;
        struct gb_action_result result;
    };
    enum intent_state state;
};
struct mpd_frames {
    struct gb_module_grant grant;
    struct gb_clock_observation obs;
    uint64_t pending, cancel_op, cancel_target;
    uint64_t cookie, armed_deadline, sent_generation;
    bool have_obs, armed, started, dirty, replace;
};
/* Stable bindings for a compact bar. The detailed player table independently
 * owns frame-paced elapsed time while a consumer of that table is visible. */
struct transport_state {
    uint64_t session, connection;
    int32_t volume;
    uint32_t flags;
};
static_assert(sizeof(struct transport_state) == 24);
struct mpd_client {
    struct gb_module_grant endpoint, timer, password;
    struct mpd_frames frames;
    struct transport_state transport;
    bool have_transport, transport_dirty;
    struct artwork art;
    struct gb_bytes partition;
    struct link links[LINKS];
    struct gb_buffer secret;
    struct gb_mpd_status_data first, last, current_status, queue_status;
    struct gb_mpd_song candidate, current_song;
    struct gb_mpd_queue queue, queue_candidate;
    struct gb_mpd_outputs outputs, outputs_candidate;
    uint64_t queue_session, outputs_session;
    uint64_t operation, session, data_session, data_connection, notification_epoch;
    uint64_t last_success, reconnects, rng, snapshot_due, drift_due;
    uint64_t timeout, retry_min, retry_max, snapshot_retry, drift_interval, progress_interval;
    uint64_t open_id, open_cancel, open_cancel_target, password_id, password_deadline,
        password_cancel, password_cancel_target;
    uint64_t timer_id, timer_due, timer_cancel, timer_cancel_target, last_timer;
    uint32_t response_bytes, ack_error, queue_window;
    struct intent *actions;
    uint32_t action_head, action_count, action_limit;
    double volume_scroll_rem;
    unsigned opening, parse_turn;
    uint8_t dirty;
    int error;
    enum health health;
    bool trim_password, secret_loaded, blocked, changed, candidate_ready, candidate_full,
        more_requested;
    bool status_valid, metadata_valid, stale;
    bool want_outputs, queue_valid, queue_changed, outputs_valid, outputs_changed;
    bool refresh_after_actions, publication_deferred;
};
static struct mpd_client client;
static void art_invalidate(void);
static bool equal(struct gb_bytes a, const char *b)
{
    size_t n = strlen(b);
    return a.length == n && !memcmp(a.data, b, n);
}
static uint64_t after(uint64_t now, uint64_t delay)
{
    uint64_t result;
    return ckd_add(&result, now, delay) ? UINT64_MAX - 1 : result;
}
static uint64_t next_id(void)
{
    return client.operation == UINT64_MAX ? 0 : ++client.operation;
}
static uint64_t random_value(void)
{
    uint64_t z = (client.rng += UINT64_C(0x9e3779b97f4a7c15));
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    return z ^ (z >> 31);
}
static void art_fail(int error, uint32_t ack)
{
    struct artwork *a = &client.art;
    if (a->job && !a->retired && a->job->state == ART_LOADING) {
        a->job->state = ART_ERROR;
        a->job->error = error;
        a->job->ack = ack;
        a->changed = true;
    }
}
static void invalidate(uint8_t domains)
{
    if (client.notification_epoch != UINT64_MAX)
        ++client.notification_epoch;
    else
        client.blocked = true;
    client.dirty |= domains;
    if (domains & (DIRTY_STATUS | DIRTY_FULL))
        client.stale = client.changed = true;
}
static void stop_link(unsigned index, int error, uint64_t now)
{
    struct link *link = &client.links[index];
    if (link->phase == DRAINING || link->phase == DOWN)
        return;
    if (index != ART)
        invalidate(DIRTY_FULL);
    if (index == COMMAND) {
        client.candidate_ready = false;
        gb_mpd_song_reset(&client.candidate);
        /* The notification connection still identifies the database. Abort a
         * transfer bound to the lost command peer, leaving decoded assets live. */
        client.art.retired = client.art.job != nullptr;
        if (client.art.retired)
            client.art.peer_session = 0;
        /* A newly authenticated peer may expose different methods. Only
         * successful decoded images can survive this permission recheck. */
        for (struct art_entry *e = client.art.cache; e; e = e->next)
            if (!e->handle)
                e->session = 0;
        client.art.settled = false;
    } else if (index == NOTIFY && link->setup && client.art.grant.capability) {
        art_invalidate(); /* Changes during a notification gap cannot be observed. */
    }
    bool retry_art = index == ART &&
                     (error == -GB_ETIMEDOUT || error == -GB_ECONNRESET || error == -GB_EPIPE ||
                      error == -GB_ECONNREFUSED) &&
                     client.art.job && !client.art.retired && client.art.job->state == ART_LOADING;
    if (index == ART) {
        if (retry_art) {
            client.art.retired = true; /* Never stitch bytes from two sockets into one upload. */
            client.art.settled = false;
        } else if (error != -GB_ECANCELED)
            art_fail(error, 0);
    } else {
        client.error = error;
        if (!client.blocked)
            client.health = DISCONNECTED;
    }
    link->backoff = !link->backoff                         ? client.retry_min
                    : link->backoff > client.retry_max / 2 ? client.retry_max
                                                           : link->backoff * 2;
    uint64_t half = link->backoff / 2;
    link->retry_at = index == ART && !retry_art
                         ? 0
                         : after(now, half + random_value() % (link->backoff - half + 1));
    link->phase = DRAINING;
    link->failure = error;
    link->deadline = 0;
    if (link->query != ACTIONS) {
        link->input.length = link->input_at = link->received = 0;
        link->read_view = nullptr;
    }
    link->setup = link->idle_written = false;
}
static void block(enum health health, int error, uint32_t ack, uint64_t now)
{
    client.blocked = true;
    client.health = health;
    client.ack_error = ack;
    client.error = error;
    client.stale = client.changed = true;
    for (unsigned i = 0; i < LINKS; ++i)
        stop_link(i, error, now);
}
static void down(struct link *link)
{
    uint64_t due = link->retry_at, backoff = link->backoff;
    gb_mpd_wire_destroy(&link->wire);
    gb_buffer_free(&link->input);
    gb_buffer_free(&link->output);
    *link = (struct link){.retry_at = due, .backoff = backoff};
    gb_mpd_wire_init(&link->wire, client.response_bytes);
    if (link == &client.links[COMMAND])
        client.volume_scroll_rem = 0.0;
    if (link != &client.links[ART] && client.links[NOTIFY].phase == DOWN &&
        client.links[COMMAND].phase == DOWN) {
        if (client.session) {
            client.changed = true;
            client.art.changed = client.art.grant.capability != 0;
            client.art.settled = false;
        }
        client.session = 0;
        client.volume_scroll_rem = 0.0;
        client.secret_loaded = !client.password.capability;
    }
}
static bool desired_queue_window(const struct gb_mpd_status_data *s, uint64_t *start,
                                 uint64_t *end);
static int prepare_actions(struct link *link, uint64_t now);
static bool available(const struct link *l)
{
    return (l->query == NO_QUERY || l->query == STANDBY) && !l->write_id && !l->received &&
           !l->response_done && l->written == l->output.length;
}
static int register_response(struct link *link)
{
    enum query q = link->query;
    bool batch = q == ACTIONS && link->batch_count > 1;
    enum gb_mpd_plan plan = q == HELLO                             ? GB_MPD_GREETING
                            : q == SNAPSHOT || q == QUEUE || batch ? GB_MPD_LIST
                                                                   : GB_MPD_SINGLE;
    return gb_mpd_wire_begin(&link->wire, plan,
                             q == SNAPSHOT ? 3
                             : q == QUEUE  ? 2
                             : batch       ? link->batch_count
                                           : 1);
}
static int begin_query(struct link *link, enum query query, uint64_t now)
{
    if (!available(link))
        return -GB_EBUSY;
    bool waking = link->query == STANDBY;
    link->resume = waking ? EXPECT_IDLE_END : DIRECT;
    link->output.length = link->written = 0;
    link->response_done = false;
    link->ack_seen = false;
    if (!waking)
        link->notifications = 0;
    link->query = query;
    link->deadline = after(now, client.timeout);
    int r = waking ? gb_buffer_append(&link->output, noidle, sizeof(noidle) - 1) : 0;
    if (!r && query == ACTIONS)
        r = prepare_actions(link, now);
    if (r || (query == ACTIONS && !link->batch_count)) {
        if (!r) {
            link->query = waking ? STANDBY : NO_QUERY;
            link->output.length = 0;
            link->resume = DIRECT;
            link->deadline = 0;
        }
        return r;
    }
    r = waking ? 0 : register_response(link);
    if (r || query == HELLO)
        return r;
    if (query == STANDBY) {
        /* This connection subscribes to no message channels. MPD suspends
         * its inactivity timeout in idle, while NOTIFY monitors the player. */
        r = gb_buffer_append(&link->output, "idle message\n", sizeof("idle message\n") - 1);
    } else if (query == BINARY_LIMIT) {
        uint8_t text[32];
        struct gb_bytes n = gb_mpd_decimal(text, client.art.wire_limit);
        r = gb_mpd_command(&link->output, GB_BYTES_LITERAL("binarylimit"), &n, 1);
    } else if (query == PICTURE) {
        struct artwork *a = &client.art;
        uint8_t text[32];
        struct gb_bytes args[] = {{a->job->uri, a->job->length}, gb_mpd_decimal(text, a->offset)};
        a->have_size = a->binary = a->ended = false;
        a->request_offset = a->offset;
        a->binary_read = 0;
        a->chunk.length = a->chunk_at = 0;
        r = gb_mpd_command(&link->output,
                           a->job->method == HAVE_PICTURE ? GB_BYTES_LITERAL("readpicture")
                                                          : GB_BYTES_LITERAL("albumart"),
                           args, 2);
    } else if (query == PASSWORD) {
        struct gb_bytes secret = {client.secret.data, client.secret.length};
        r = gb_mpd_command(&link->output, GB_BYTES_LITERAL("password"), &secret, 1);
    } else if (query == PARTITION)
        r = gb_mpd_command(&link->output, GB_BYTES_LITERAL("partition"), &client.partition, 1);
    else if (query == COMMANDS) {
        link->commands = 0;
        r = gb_mpd_command(&link->output, GB_BYTES_LITERAL("commands"), nullptr, 0);
    } else if (query == IDLE) {
        static const struct gb_bytes subsystems[] = {
            GB_BYTES_INITIALIZER("player"),   GB_BYTES_INITIALIZER("playlist"),
            GB_BYTES_INITIALIZER("mixer"),    GB_BYTES_INITIALIZER("options"),
            GB_BYTES_INITIALIZER("database"), GB_BYTES_INITIALIZER("partition"),
            GB_BYTES_INITIALIZER("output")};
        link->idle_written = false;
        r = gb_mpd_command(&link->output, GB_BYTES_LITERAL("idle"), subsystems,
                           sizeof(subsystems) / sizeof(*subsystems));
    } else if (query == SNAPSHOT || query == STATUS) {
        static const char request[] =
            "command_list_ok_begin\nstatus\ncurrentsong\nstatus\ncommand_list_end\n";
        gb_mpd_status_reset(&client.first);
        gb_mpd_status_reset(&client.last);
        if (query == SNAPSHOT)
            gb_mpd_song_reset(&client.candidate);
        client.dirty &= (uint8_t)~(DIRTY_STATUS | DIRTY_FULL);
        r = query == SNAPSHOT
                ? gb_buffer_append(&link->output, request, sizeof(request) - 1)
                : gb_mpd_command(&link->output, GB_BYTES_LITERAL("status"), nullptr, 0);
    } else if (query == QUEUE) {
        uint64_t w_start = 0, w_end = 0;
        if (!desired_queue_window(&client.current_status, &w_start, &w_end) || !w_end)
            return -GB_EPROTO;
        gb_mpd_queue_reset(&client.queue_candidate);
        client.queue_candidate.version = client.current_status.queue;
        client.queue_candidate.start = w_start;
        client.queue_candidate.end = w_end;
        gb_mpd_status_reset(&client.queue_status);
        client.dirty &= (uint8_t)~DIRTY_QUEUE;
        uint8_t a_buf[32], b_buf[32], range_buf[66];
        struct gb_bytes sa = gb_mpd_decimal(a_buf, w_start);
        struct gb_bytes sb = gb_mpd_decimal(b_buf, w_end);
        memcpy(range_buf, sa.data, sa.length);
        range_buf[sa.length] = ':';
        memcpy(range_buf + sa.length + 1, sb.data, sb.length);
        struct gb_bytes range = {range_buf, sa.length + 1 + sb.length};
        static const char prefix[] = "command_list_ok_begin\n";
        static const char suffix[] = "status\ncommand_list_end\n";
        r = gb_buffer_append(&link->output, prefix, sizeof(prefix) - 1);
        if (!r)
            r = gb_mpd_command(&link->output, GB_BYTES_LITERAL("playlistinfo"), &range, 1);
        if (!r)
            r = gb_buffer_append(&link->output, suffix, sizeof(suffix) - 1);
    } else if (query == OUTPUTS) {
        gb_mpd_outputs_reset(&client.outputs_candidate);
        client.dirty &= (uint8_t)~DIRTY_OUTPUTS;
        r = gb_mpd_command(&link->output, GB_BYTES_LITERAL("outputs"), nullptr, 0);
    }
    return r;
}
#include "mpd_actions.h"
#include "mpd_art.h"
static int record(void *context, const struct gb_mpd_record *r)
{
    struct link *link = context;
    ++link->callbacks;
    if (link->query == STANDBY || link->resume == EXPECT_IDLE_END) {
        if (r->kind == GB_MPD_OK)
            return link->resume == EXPECT_IDLE_END || link->notifications ? 0 : -GB_EPROTO;
        if (r->kind != GB_MPD_PAIR || !equal(r->key, "changed") || !equal(r->value, "message"))
            return -GB_EPROTO;
        ++link->notifications;
        return 0;
    }
    if (link->query == PICTURE)
        return art_record(r);
    if (link->query == ACTIONS)
        return action_record(link, r);
    if (link->query == BINARY_LIMIT && r->kind == GB_MPD_ACK && r->error == 2 &&
        equal(r->key, "binarylimit") && client.art.wire_limit > 64) {
        link->ack_seen = true;
        return 0;
    }
    if (r->kind == GB_MPD_ACK) {
        if (link == &client.links[ART])
            art_fail(-GB_EPERM, r->error);
        else
            client.ack_error = r->error;
        link->ack_seen = true;
        return -GB_EPERM;
    }
    if (r->kind == GB_MPD_HELLO)
        return link->query == HELLO ? 0 : -GB_EPROTO;
    if (r->kind == GB_MPD_OK)
        return 0;
    if (r->kind == GB_MPD_LIST_OK) {
        if (link->query == QUEUE)
            return r->command == 0 ? gb_mpd_queue_finish(&client.queue_candidate)
                                   : gb_mpd_status_finish(&client.queue_status);
        if (link->query != SNAPSHOT)
            return -GB_EPROTO;
        return r->command == 0   ? gb_mpd_status_finish(&client.first)
               : r->command == 2 ? gb_mpd_status_finish(&client.last)
                                 : gb_mpd_song_finish(&client.candidate);
    }
    if (r->kind != GB_MPD_PAIR)
        return -GB_EPROTO;
    if (link->query == COMMANDS) {
        if (equal(r->key, "command")) {
            for (unsigned i = 0; i < GB_MPD_RECONNECT; ++i) {
                struct gb_bytes name = gb_mpd_control_command((enum gb_mpd_control_kind)i);
                if (r->value.length == name.length &&
                    !memcmp(r->value.data, name.data, name.length))
                    link->commands |= 1u << (i + 4);
            }
            if (equal(r->value, "idle"))
                link->commands |= HAVE_IDLE;
            else if (equal(r->value, "status"))
                link->commands |= HAVE_STATUS;
            else if (equal(r->value, "currentsong"))
                link->commands |= HAVE_SONG;
            else if (equal(r->value, "partition"))
                link->commands |= HAVE_PARTITION;
            else if (equal(r->value, "readpicture"))
                link->commands |= HAVE_PICTURE;
            else if (equal(r->value, "albumart"))
                link->commands |= HAVE_ALBUMART;
            else if (equal(r->value, "binarylimit"))
                link->commands |= HAVE_BINARY_LIMIT;
            else if (equal(r->value, "playlistinfo"))
                link->commands |= HAVE_PLAYLISTINFO;
            else if (equal(r->value, "outputs"))
                link->commands |= HAVE_OUTPUTS;
        }
        return 0;
    }
    if (link->query == IDLE) {
        if (equal(r->key, "changed")) {
            ++link->notifications;
            /* An update job starting/finishing and a partition inventory change
             * say nothing about cover bytes. MPD reports a modified database separately. */
            if (equal(r->value, "update"))
                return 0;
            if (client.art.grant.capability && equal(r->value, "database"))
                art_invalidate();
            uint8_t dom =
                equal(r->value, "mixer") || equal(r->value, "options") || equal(r->value, "output")
                    ? DIRTY_STATUS
                    : DIRTY_FULL;
            if ((equal(r->value, "output") || equal(r->value, "partition")) &&
                client.want_outputs && (client.links[COMMAND].commands & HAVE_OUTPUTS))
                dom |= DIRTY_OUTPUTS;
            invalidate(dom);
        }
        return 0;
    }
    if (link->query == STATUS)
        return gb_mpd_status_pair(&client.last, r->key, r->value, link->input_observed,
                                  client.partition);
    if (link->query == QUEUE)
        return r->command == 0   ? gb_mpd_queue_pair(&client.queue_candidate, r->key, r->value)
               : r->command == 1 ? gb_mpd_status_pair(&client.queue_status, r->key, r->value,
                                                      link->input_observed, client.partition)
                                 : -GB_EPROTO;
    if (link->query == OUTPUTS)
        return gb_mpd_outputs_pair(&client.outputs_candidate, r->key, r->value);
    if (link->query != SNAPSHOT)
        return -GB_EPROTO;
    if (r->command == 0 || r->command == 2)
        return gb_mpd_status_pair(r->command ? &client.last : &client.first, r->key, r->value,
                                  link->input_observed, client.partition);
    if (r->command == 1)
        return gb_mpd_song_pair(&client.candidate, r->key, r->value);
    return -GB_EPROTO;
}
static void query_failure(unsigned index, int error, uint64_t now)
{
    struct link *link = &client.links[index];
    if (index == ART) {
        stop_link(index, error, now);
        return;
    }
    if (error == -GB_EPERM && link->ack_seen) {
        if (client.ack_error == 52 || client.ack_error == 55)
            stop_link(index, -GB_EIO, now);
        else {
            enum health health =
                link->query == PASSWORD || client.ack_error == 3 || client.ack_error == 4
                    ? AUTH_FAILED
                    : UNSUPPORTED;
            block(health, error, client.ack_error, now);
        }
    } else if (error == -GB_EMSGSIZE || error == -GB_ENOMEM)
        block(RESOURCE_LIMIT, error, 0, now);
    else {
        stop_link(index, error, now);
        client.health = BAD_PROTOCOL;
    }
}
static int finish_query(unsigned index, uint64_t now)
{
    struct link *link = &client.links[index];
    enum query old = link->query;
    link->query = NO_QUERY;
    link->deadline = 0;
    link->response_done = false;
    link->output.length = link->written = 0;
    if (old == HELLO)
        return begin_query(link, client.password.capability ? PASSWORD : COMMANDS, now);
    if (old == PASSWORD)
        return begin_query(link, COMMANDS, now);
    if (old == COMMANDS) {
        unsigned needed = HAVE_PARTITION | (index == NOTIFY ? HAVE_IDLE
                                            : index == ART  ? HAVE_BINARY_LIMIT
                                                            : HAVE_STATUS | HAVE_SONG);
        if ((link->commands & needed) != needed) {
            if (index == ART)
                return -GB_ENOTSUP;
            block(UNSUPPORTED, -GB_ENOTSUP, 0, now);
            return 0;
        }
        return begin_query(link, PARTITION, now);
    }
    if (old == PARTITION) {
        if (index == ART) {
            uint64_t n = client.art.chunk.limit;
            if (n > client.art.max_bytes)
                n = client.art.max_bytes;
            client.art.wire_limit = n < 64 ? 64 : (uint32_t)n;
            return begin_query(link, BINARY_LIMIT, now);
        }
        link->setup = true;
        client.changed = true;
        if (index == NOTIFY)
            return begin_query(link, IDLE, now);
        client.dirty |= DIRTY_FULL;
        if (client.want_outputs && (link->commands & HAVE_OUTPUTS))
            client.dirty |= DIRTY_OUTPUTS;
    } else if (old == BINARY_LIMIT) {
        if (link->ack_seen) {
            /* MPD bounds binarylimit by its configured output buffer. */
            uint32_t half = client.art.wire_limit / 2;
            client.art.wire_limit = half < 64 ? 64 : half;
            return begin_query(link, BINARY_LIMIT, now);
        }
        link->setup = true;
    } else if (old == PICTURE)
        return art_finish_response();
    else if (old == IDLE) {
        if (!link->notifications) {
            stop_link(index, -GB_EPROTO, now);
            return 0;
        }
        return begin_query(link, IDLE, now);
    } else if (old == SNAPSHOT || old == STATUS) {
        int r = gb_mpd_status_finish(&client.last);
        if (r)
            return r;
        client.candidate_ready = true;
        client.candidate_full = old == SNAPSHOT;
        client.refresh_after_actions = false;
        link->backoff = 0;
        client.drift_due = client.drift_interval ? after(now, client.drift_interval) : 0;
    } else if (old == QUEUE) {
        int r = gb_mpd_queue_finish(&client.queue_candidate);
        if (!r)
            r = gb_mpd_status_finish(&client.queue_status);
        if (r)
            return r;
        if (client.queue_status.queue != client.queue_candidate.version) {
            client.dirty |= DIRTY_FULL | DIRTY_QUEUE;
            client.stale = client.changed = true;
        } else {
            struct gb_mpd_queue prev = client.queue;
            client.queue = client.queue_candidate;
            client.queue_candidate = prev;
            client.queue_session = client.session;
            client.queue_valid = true;
            client.queue_changed = true;
        }
    } else if (old == OUTPUTS) {
        int r = gb_mpd_outputs_finish(&client.outputs_candidate);
        if (r)
            return r;
        struct gb_mpd_outputs prev = client.outputs;
        client.outputs = client.outputs_candidate;
        client.outputs_candidate = prev;
        client.outputs_session = client.session;
        client.outputs_valid = true;
        client.outputs_changed = true;
    } else if (old == ACTIONS) {
        client.refresh_after_actions = true;
    }
    return 0;
}
static int process_input(unsigned index, uint64_t now, uint32_t *bytes_left, uint32_t *records_left)
{
    struct link *link = &client.links[index];
    if ((link->phase != LIVE && !(link->phase == DRAINING && link->query == ACTIONS)) ||
        link->input_at == link->received || !*bytes_left || !*records_left)
        return 0;
    int r = 0;
    /* noidle and the next command share one write. MPD sends exactly one end
     * for the idle request, even if a notification raced its cancellation. */
    while (link->input_at < link->received && *bytes_left && *records_left) {
        if (link->query == NO_QUERY ||
            (link->resume != EXPECT_IDLE_END && link->query == ACTIONS &&
             link->written < link->output.length &&
             (!link->write_id || link->writing < link->output.length - link->written))) {
            r = -GB_EPROTO;
            break;
        }
        uint32_t n = link->received - link->input_at;
        if (n > *bytes_left)
            n = *bytes_left;
        bool picture = link->query == PICTURE && link->resume != EXPECT_IDLE_END;
        struct artwork *art = &client.art;
        uint32_t window = link->connection.receive_bytes;
        if (picture) {
            if (art->staged)
                break;
            if (art->grant.limit < window)
                window = (uint32_t)art->grant.limit;
            /* With MPD's size header, only one broker window needs staging.
             * A reordered size field can still follow a complete binary block. */
            uint32_t room =
                art->have_size && art->chunk.length < window ? window - art->chunk.length : window;
            if (n > room)
                n = room;
        }
        uint32_t consumed;
        link->callbacks = 0;
        r = gb_mpd_wire_feed(&link->wire, (struct gb_bytes){link->read_view + link->input_at, n},
                             *records_left, record, link, &consumed);
        link->input_at += consumed;
        *bytes_left -= consumed;
        *records_left -= link->callbacks;
        if (r >= 0 && picture && art->have_size && art->chunk.length &&
            (art->ended || art->chunk.length >= window))
            art->staged = true;
        if (r != 1)
            break;
        if (link->resume != EXPECT_IDLE_END) {
            if (link->input_at != link->received)
                r = -GB_EPROTO;
            else
                link->response_done = true;
            break;
        }
        link->resume = IDLE_ENDED;
        r = register_response(link);
        if (r)
            break;
    }
    if (r < 0) {
        query_failure(index, r, now);
        link->input_at = link->received;
    }
    if (link->input_at == link->received) {
        link->input_at = link->input.length = link->received = 0;
        link->read_view = nullptr;
    }
    return 0;
}
static void retain_input(uint64_t now)
{
    for (unsigned i = 0; i < LINKS; ++i) {
        struct link *l = &client.links[i];
        if (!l->received || l->read_view == l->input.data)
            continue;
        struct gb_bytes tail = {l->read_view + l->input_at, l->received - l->input_at};
        l->input.length = 0;
        int r = gb_buffer_append(&l->input, tail.data, tail.length);
        if (r) {
            query_failure(i, r, now);
            l->input.length = l->input_at = l->received = 0;
            l->read_view = nullptr;
            continue;
        }
        l->read_view = l->input.data;
        l->received = l->input.length;
        l->input_at = 0;
    }
}

#include "mpd_config.h"
#include "mpd_frame.h"
#include "mpd_model.h"

static uint64_t desired_timer(uint64_t now)
{
    if (client.blocked)
        return client.art.drop_retry > now ? client.art.drop_retry : UINT64_MAX;
    uint64_t due = client.art.drop_retry > now ? client.art.drop_retry : UINT64_MAX;
    if (client.password_id && client.password_deadline < due)
        due = client.password_deadline;
    for (unsigned i = 0; i < LINKS; ++i) {
        const struct link *l = &client.links[i];
        if (l->phase == LIVE && l->deadline && l->deadline < due)
            due = l->deadline;
        if (l->phase == DOWN && l->retry_at > now && l->retry_at < due)
            due = l->retry_at;
    }
    if (client.links[COMMAND].setup && client.links[NOTIFY].idle_written) {
        if ((client.dirty & (DIRTY_STATUS | DIRTY_FULL)) && client.snapshot_due > now &&
            client.snapshot_due < due)
            due = client.snapshot_due;
        if (!(client.dirty & (DIRTY_STATUS | DIRTY_FULL)) && client.drift_due &&
            client.drift_due < due)
            due = client.drift_due;
    }
    if (due != UINT64_MAX && client.last_timer && client.timer.limit) {
        uint64_t earliest = after(client.last_timer, client.timer.limit);
        if (due < earliest)
            due = earliest;
    }
    return due;
}
static int emit_timer(uint64_t due)
{
    if (client.timer_id && client.timer_due != due && !client.timer_cancel &&
        client.timer_cancel_target != client.timer_id) {
        uint64_t id = next_id();
        if (!id)
            return -GB_EOVERFLOW;
        int r = gb_module_cancel(client.timer.capability, id, client.timer_id);
        if (!r) {
            client.timer_cancel = id;
            client.timer_cancel_target = client.timer_id;
        }
        return r ? r : 1;
    }
    if (!client.timer_id && !client.timer_cancel && due != UINT64_MAX) {
        uint64_t id = next_id();
        if (!id)
            return -GB_EOVERFLOW;
        int r = gb_module_timer(client.timer.capability, id, due);
        if (!r) {
            client.timer_id = id;
            client.timer_due = due;
        }
        return r ? r : 1;
    }
    return 0;
}
static bool needs_read(const struct link *l)
{
    return !l->read_id && !l->response_done && !l->received &&
           !(l->query == PICTURE && client.art.staged) &&
           (l != &client.links[ART] || l->query != NO_QUERY);
}
static int emit_link(unsigned index)
{
    struct link *link = &client.links[index];
    if (link->phase == DRAINING && link->connection.control && !link->closed && !link->close_id) {
        uint64_t id = next_id();
        if (!id)
            return -GB_EOVERFLOW;
        int r = gb_module_stream_close(link->connection.control, id);
        if (!r)
            link->close_id = id;
        return r ? r : 1;
    }
    if (link->phase != LIVE)
        return 0;
    if (needs_read(link)) {
        uint64_t id = next_id();
        if (!id)
            return -GB_EOVERFLOW;
        int r = gb_module_stream_read(link->connection.read, id);
        if (!r)
            link->read_id = id;
        return r ? r : 1;
    }
    if (!link->write_id && link->written < link->output.length) {
        uint32_t n = link->output.length - link->written;
        if (n > link->connection.send_bytes)
            n = link->connection.send_bytes;
        uint32_t available = gb_module_output_available();
        if (available <= 44)
            return -GB_EAGAIN;
        if (n > available - 44)
            n = available - 44;
        uint64_t id = next_id();
        if (!id)
            return -GB_EOVERFLOW;
        int r = gb_module_stream_write(link->connection.write, id,
                                       (struct gb_bytes){link->output.data + link->written, n});
        if (!r) {
            link->write_id = id;
            link->writing = n;
        }
        return r ? r : 1;
    }
    return 0;
}
static int open_link(unsigned index)
{
    unsigned other = index == ART ? COMMAND : index ^ 1u;
    struct link *link = &client.links[index], *peer = &client.links[other];
    uint64_t id = next_id();
    if (!id)
        return -GB_EOVERFLOW;
    uint64_t control = peer->phase == LIVE ? peer->connection.control : 0;
    int r = gb_module_stream_open_peer(client.endpoint.capability, control, id);
    if (!r) {
        client.open_id = id;
        client.opening = index;
        link->phase = OPENING;
        if (index == ART)
            client.art.peer_session = client.session;
        else {
            client.health = CONNECTING;
            client.changed = true;
            ++client.reconnects;
        }
    }
    return r ? r : 1;
}
static int advance(uint64_t now)
{
    if (client.password_id && !client.blocked && now >= client.password_deadline)
        block(AUTH_FAILED, -GB_ETIMEDOUT, 0, now);
    uint32_t bytes = 16384, records = 128;
    unsigned links = client.art.grant.capability ? LINKS : ART;
    for (unsigned step = 0; step < links; ++step) {
        unsigned i = (step + client.parse_turn) % links;
        struct link *l = &client.links[i];
        if (l->phase == LIVE && l->deadline && now >= l->deadline)
            stop_link(i, -GB_ETIMEDOUT, now);
        int r = process_input(i, now, &bytes, &records);
        if (r)
            return r;
        if (l->phase == LIVE && l->response_done && !l->write_id &&
            l->written == l->output.length) {
            r = finish_query(i, now);
            if (r)
                query_failure(i, r, now);
        }
        if (l->phase == LIVE && (l->query == IDLE || l->query == STANDBY) && !l->write_id &&
            l->written == l->output.length) {
            l->idle_written = l->query == IDLE;
            l->deadline = 0;
            l->backoff = 0;
        }
        if (l->phase == DRAINING && l->query == ACTIONS && !l->received && !l->read_id &&
            !l->write_id)
            fail_actions(l);
        if (l->phase == DRAINING && l->closed && !l->read_id && !l->write_id && !l->close_id &&
            !l->received)
            down(l);
    }
    client.parse_turn = (client.parse_turn + 1) % links;
    if (client.drift_due && now >= client.drift_due) {
        client.dirty |= DIRTY_STATUS;
        client.drift_due = 0;
    }
    if (!client.blocked && !client.candidate_ready && client.links[COMMAND].phase == LIVE &&
        client.links[COMMAND].setup && available(&client.links[COMMAND])) {
        int r = start_actions(now);
        if (!r && available(&client.links[COMMAND]) && client.links[NOTIFY].idle_written &&
            (client.dirty & (DIRTY_STATUS | DIRTY_FULL)) && now >= client.snapshot_due) {
            enum query kind =
                (client.dirty & DIRTY_FULL) || !client.metadata_valid ? SNAPSHOT : STATUS;
            r = begin_query(&client.links[COMMAND], kind, now);
        }
        if (!r && available(&client.links[COMMAND]) && client.links[NOTIFY].idle_written &&
            !client.stale && (client.dirty & DIRTY_QUEUE)) {
            uint64_t w_start = 0, w_end = 0;
            if (desired_queue_window(&client.current_status, &w_start, &w_end) && w_end)
                r = begin_query(&client.links[COMMAND], QUEUE, now);
            else
                client.dirty &= (uint8_t)~DIRTY_QUEUE;
        }
        if (!r && available(&client.links[COMMAND]) && client.links[NOTIFY].idle_written &&
            (client.dirty & DIRTY_OUTPUTS))
            r = begin_query(&client.links[COMMAND], OUTPUTS, now);
        if (r > 0)
            r = 0;
        if (r)
            query_failure(COMMAND, r, now);
    }
    return 0;
}
static int requests(uint64_t now)
{
    bool work = false;
    for (unsigned turn = 0; turn < 16; ++turn) {
        bool art_work = art_advance(now);
        for (unsigned i = COMMAND; i <= ART; ++i) {
            struct link *l = &client.links[i];
            if (!client.blocked && l->phase == LIVE && l->setup && (l->commands & HAVE_IDLE) &&
                l->query == NO_QUERY && available(l) &&
                (i == ART ? !client.art.job
                          : !client.candidate_ready && !client.action_count &&
                                !(client.dirty &
                                  (DIRTY_STATUS | DIRTY_FULL | DIRTY_QUEUE | DIRTY_OUTPUTS)))) {
                int r = begin_query(l, STANDBY, now);
                if (r)
                    query_failure(i, r, now);
            }
        }
        enum gb_image_command image = art_image_want(now);
        bool frame_work = mpd_frame_want(now);
        uint64_t due = desired_timer(now);
        bool timer_work = (client.timer_id && client.timer_due != due && !client.timer_cancel &&
                           client.timer_cancel_target != client.timer_id) ||
                          (!client.timer_id && !client.timer_cancel && due != UINT64_MAX);
        bool cancel_open = client.open_id && client.links[client.opening].phase == DRAINING &&
                           !client.open_cancel && client.open_cancel_target != client.open_id;
        bool cancel_password = client.blocked && client.password_id && !client.password_cancel &&
                               client.password_cancel_target != client.password_id;
        bool password = !client.blocked && !client.secret_loaded && !client.password_id;
        int open = -1;
        if (!client.blocked && client.secret_loaded && !client.open_id && !client.open_cancel) {
            if (client.links[NOTIFY].phase == DOWN && now >= client.links[NOTIFY].retry_at &&
                client.links[COMMAND].phase != DRAINING && client.links[COMMAND].phase != OPENING)
                open = NOTIFY;
            else if (client.links[COMMAND].phase == DOWN && now >= client.links[COMMAND].retry_at &&
                     client.links[NOTIFY].phase == LIVE && client.links[NOTIFY].idle_written)
                open = COMMAND;
            else if (client.art.job && !client.art.retired &&
                     client.art.job->state == ART_LOADING && client.art.policy != LOCAL_ONLY &&
                     !(client.art.policy == LOCAL_FIRST && !(client.art.tried & HAVE_LOCAL_DIR)) &&
                     client.art.job->method != HAVE_LOCAL_DIR && client.links[ART].phase == DOWN &&
                     now >= client.links[ART].retry_at && client.links[COMMAND].phase == LIVE &&
                     client.links[COMMAND].setup)
                open = ART;
        }
        work = art_work || image || frame_work || timer_work || cancel_open || cancel_password ||
               password || open >= 0;
        for (unsigned i = 0; i < LINKS; ++i) {
            const struct link *l = &client.links[i];
            work |= (l->phase == DRAINING && l->connection.control && !l->closed && !l->close_id) ||
                    (l->phase == LIVE &&
                     (needs_read(l) || (!l->write_id && l->written < l->output.length)));
        }
        if (!work || !gb_module_request_credits() || gb_module_output_available() < 52)
            break;
        int r;
        if (cancel_open) {
            uint64_t id = next_id();
            if (!id)
                return -GB_EOVERFLOW;
            r = gb_module_cancel(client.endpoint.capability, id, client.open_id);
            if (!r) {
                client.open_cancel = id;
                client.open_cancel_target = client.open_id;
            }
        } else if (cancel_password) {
            uint64_t id = next_id();
            if (!id)
                return -GB_EOVERFLOW;
            r = gb_module_cancel(client.password.capability, id, client.password_id);
            if (!r) {
                client.password_cancel = id;
                client.password_cancel_target = client.password_id;
            }
        } else if (timer_work) {
            r = emit_timer(due);
            if (r > 0)
                r = 0;
        } else if (password) {
            uint64_t id = next_id();
            if (!id)
                return -GB_EOVERFLOW;
            r = gb_module_snapshot(client.password.capability, id);
            if (!r) {
                client.password_id = id;
                client.password_deadline = after(now, client.timeout);
            }
        } else if (open >= 0 && open != ART) {
            r = open_link((unsigned)open);
            if (r > 0)
                r = 0;
        } else {
            r = emit_link(NOTIFY);
            if (!r)
                r = emit_link(COMMAND);
            if (!r)
                r = open == ART ? open_link(ART) : emit_link(ART);
            if (!r && image)
                r = art_emit(image);
            if (!r && frame_work)
                r = mpd_frame_emit(now);
            if (r > 0)
                r = 0;
        }
        if (r == -GB_EAGAIN || r == -GB_EMSGSIZE)
            break;
        if (r)
            return r;
    }
    bool requests_pending = work;
    for (unsigned i = 0; i < LINKS; ++i)
        work |= (client.links[i].phase == LIVE ||
                 (client.links[i].phase == DRAINING && client.links[i].query == ACTIONS)) &&
                client.links[i].received != 0 &&
                !(client.links[i].query == PICTURE && client.art.staged);
    work |= actions_runnable();
    work |= client.art.changed || client.queue_changed || client.outputs_changed;
    work |= !client.blocked && !client.candidate_ready && client.links[COMMAND].phase == LIVE &&
            client.links[COMMAND].setup && available(&client.links[COMMAND]) &&
            client.links[NOTIFY].idle_written &&
            ((client.dirty & DIRTY_OUTPUTS) || (!client.stale && (client.dirty & DIRTY_QUEUE)));
    if (work && !client.more_requested) {
        bool pressure = gb_module_output_available() < 52 || !gb_module_request_credits();
        int r = pressure ? gb_module_continue(requests_pending) : gb_module_more();
        client.more_requested = !r;
        return r;
    }
    return 0;
}
static int stream_event(const struct gb_module_stream_result *r, uint64_t now)
{
    if (r->kind == GB_EVENT_STREAM_OPEN) {
        if (!client.open_id || r->operation != client.open_id ||
            r->capability != client.endpoint.capability)
            return -GB_EPROTO;
        struct link *l = &client.links[client.opening];
        unsigned index = client.opening;
        client.open_id = 0;
        if (r->status) {
            if (l->phase != DRAINING)
                stop_link(index, r->status, now);
            l->closed = true;
            return 0;
        }
        l->connection = r->connection;
        if (l->phase == DRAINING)
            return 0;
        l->phase = LIVE;
        l->input.limit = l->connection.receive_bytes;
        uint32_t request_limit = client.secret.length > client.partition.length
                                     ? client.secret.length
                                     : client.partition.length;
        if (ckd_mul(&request_limit, request_limit, 2) ||
            ckd_add(&l->output.limit, request_limit, 256))
            return -GB_EOVERFLOW;
        if (l->output.limit < ACTION_WIRE_BYTES)
            l->output.limit = ACTION_WIRE_BYTES;
        if (!client.session && index != ART)
            client.session = l->connection.control;
        int result = begin_query(l, HELLO, now);
        if (result)
            query_failure(index, result, now);
        return 0;
    }
    unsigned index;
    for (index = 0; index < LINKS; ++index) {
        const struct gb_module_stream_connection *connection = &client.links[index].connection;
        uint64_t capability = r->kind == GB_EVENT_STREAM_READ    ? connection->read
                              : r->kind == GB_EVENT_STREAM_WRITE ? connection->write
                              : r->kind == GB_EVENT_STREAM_CLOSE ? connection->control
                                                                 : 0;
        if (capability && capability == r->capability)
            break;
    }
    if (index == LINKS)
        return -GB_EPROTO;
    struct link *l = &client.links[index];
    /* A synthetic admission error can follow native connection retirement and
     * carry source=0. Its exact capability generation and operation still bind
     * it to this request. A supplied source must agree, including on failure. */
    if (r->source && r->source != l->connection.control)
        return -GB_EPROTO;
    if (r->kind == GB_EVENT_STREAM_READ) {
        if (!l->read_id || r->operation != l->read_id || r->capability != l->connection.read)
            return -GB_EPROTO;
        l->read_id = 0;
        if (l->phase == DRAINING && l->query != ACTIONS)
            return 0;
        if (r->status || !r->bytes.length) {
            stop_link(index, r->status ? r->status : -GB_ECONNRESET, now);
            return 0;
        }
        if (l->received)
            return -GB_EPROTO;
        l->read_view = r->bytes.data;
        l->received = r->bytes.length;
        l->input_at = 0;
        l->input_observed = r->observed_ns;
    } else if (r->kind == GB_EVENT_STREAM_WRITE) {
        if (!l->write_id || r->operation != l->write_id || r->capability != l->connection.write ||
            r->transferred > l->writing)
            return -GB_EPROTO;
        l->write_id = 0;
        l->written += (uint32_t)r->transferred;
        if (l->phase == DRAINING)
            return 0;
        if (r->status || r->transferred != l->writing) {
            stop_link(index, r->status ? r->status : -GB_EIO, now);
            return 0;
        }
    } else if (r->kind == GB_EVENT_STREAM_CLOSE) {
        if (!l->close_id || r->operation != l->close_id || r->capability != l->connection.control)
            return -GB_EPROTO;
        l->close_id = 0;
        l->closed = true;
    } else
        return -GB_EPROTO;
    return 0;
}
static int events(const struct gb_module_call *call)
{
    client.more_requested = false;
    uint64_t now = gb_module_monotonic();
    for (uint32_t i = 1; i < call->header.records; ++i) {
        const struct gb_record_view *record_ = &call->records[i];
        int r = 0;
        if (record_->kind == GB_EVENT_ACTION) {
            r = accept_action(record_, now);
            if (r)
                return r;
        } else if (record_->kind == GB_EVENT_IMAGE) {
            r = art_result(record_, now);
            if (r)
                return r;
        } else if (record_->kind == GB_EVENT_FRAME) {
            r = mpd_frame_event(record_, &now);
            if (r)
                return r;
        } else if (record_->kind == GB_EVENT_TIMER) {
            const uint8_t *p = record_->payload.data;
            if (record_->payload.length != 20 || gb_get_u64(p) != client.timer.capability ||
                !client.timer_id || record_->operation != client.timer_id)
                return -GB_EPROTO;
            int status = (int32_t)gb_get_u32(p + 16);
            client.timer_id = 0;
            if (!status)
                client.last_timer = gb_get_u64(p + 8);
            if (status &&
                !(status == -GB_ECANCELED && record_->operation == client.timer_cancel_target))
                block(BAD_PROTOCOL, status, 0, now);
        } else if (record_->kind == GB_EVENT_CANCEL) {
            struct gb_module_cancel_result result;
            r = gb_module_cancel_event(record_, &result);
            if (r)
                return r;
            if (result.capability == client.timer.capability &&
                result.operation == client.timer_cancel &&
                result.target == client.timer_cancel_target)
                client.timer_cancel = 0;
            else if (result.capability == client.endpoint.capability &&
                     result.operation == client.open_cancel &&
                     result.target == client.open_cancel_target)
                client.open_cancel = 0;
            else if (result.capability == client.password.capability &&
                     result.operation == client.password_cancel &&
                     result.target == client.password_cancel_target)
                client.password_cancel = 0;
            else if (client.frames.grant.capability &&
                     result.capability == client.frames.grant.capability &&
                     client.frames.cancel_op && result.operation == client.frames.cancel_op &&
                     result.target == client.frames.cancel_target) {
                client.frames.cancel_op = 0;
                if (result.status && result.status != -GB_ENOENT && result.status != -GB_ESTALE)
                    return result.status;
            } else
                return -GB_EPROTO;
        } else if (record_->kind == GB_EVENT_SNAPSHOT) {
            const uint8_t *p = record_->payload.data;
            if (!client.password_id || record_->operation != client.password_id ||
                record_->payload.length < 32 || gb_get_u64(p) != client.password.capability ||
                gb_get_u32(p + 28) != record_->payload.length - 32)
                return -GB_EPROTO;
            client.password_id = 0;
            int status = (int32_t)gb_get_u32(p + 24);
            if (status > 0 || (status && gb_get_u32(p + 28)) ||
                (!status && gb_get_u64(p + 8) != client.password.source))
                return -GB_EPROTO;
            if (client.blocked)
                continue;
            if (status)
                block(AUTH_FAILED, status, 0, now);
            else {
                uint32_t length = gb_get_u32(p + 28);
                if (client.trim_password && length && p[32 + length - 1] == '\n')
                    --length;
                if (memchr(p + 32, 0, length) || memchr(p + 32, '\n', length))
                    block(AUTH_FAILED, -GB_EINVAL, 0, now);
                else {
                    client.secret.length = 0;
                    r = gb_buffer_append(&client.secret, p + 32, length);
                    if (r)
                        block(RESOURCE_LIMIT, r, 0, now);
                    else
                        client.secret_loaded = true;
                }
            }
        } else {
            struct gb_module_stream_result result;
            r = gb_module_stream_event(record_, &result);
            if (!r)
                r = stream_event(&result, now);
            if (r)
                return r;
        }
    }
    bool publication_first = client.publication_deferred && call->header.records == 1;
    int r = publication_first ? 0 : flush_actions();
    if (!r)
        r = advance(now);
    if (!r)
        retain_input(now);
    if (!r && publication_first)
        r = publish(now);
    if (!r)
        r = flush_actions();
    if (!r && !publication_first)
        r = publish(now);
    return r ? r : requests(now);
}
static int init(const struct gb_module_call *call)
{
    client = (struct mpd_client){
        .partition = GB_BYTES_LITERAL("default"),
        .art = {.limit = 8, .max_bytes = 16u << 20, .chunk.limit = (8u << 20) - 4096},
        .response_bytes = 4 << 20,
        .queue_window = 64,
        .want_outputs = true,
        .action_limit = 128,
        .timeout = 5'000'000'000,
        .retry_min = 250'000'000,
        .retry_max = 30'000'000'000,
        .snapshot_retry = 100'000'000,
        .progress_interval = 1'000'000'000,
        .trim_password = true,
        .changed = true,
        .dirty = DIRTY_FULL,
        .stale = true};
    int r = configure(call);
    if (r)
        return r;
    if (client.action_limit) {
        client.actions = calloc(client.action_limit, sizeof(*client.actions));
        if (!client.actions)
            return -GB_ENOMEM;
    }
    client.rng = call->header.epoch ^ gb_module_monotonic();
    gb_mpd_song_init(&client.current_song, client.response_bytes);
    gb_mpd_song_init(&client.candidate, client.response_bytes);
    gb_mpd_status_init(&client.first, client.response_bytes);
    gb_mpd_status_init(&client.last, client.response_bytes);
    gb_mpd_status_init(&client.current_status, client.response_bytes);
    gb_mpd_status_init(&client.queue_status, client.response_bytes);
    if (client.queue_window) {
        gb_mpd_queue_init(&client.queue, client.queue_window, client.response_bytes);
        gb_mpd_queue_init(&client.queue_candidate, client.queue_window, client.response_bytes);
    }
    if (client.want_outputs) {
        gb_mpd_outputs_init(&client.outputs, 64, client.response_bytes);
        gb_mpd_outputs_init(&client.outputs_candidate, 64, client.response_bytes);
    }
    for (unsigned i = 0; i < LINKS; ++i)
        gb_mpd_wire_init(&client.links[i].wire, client.response_bytes);
    uint64_t now = gb_module_monotonic();
    r = publish(now);
    return r ? r : requests(now);
}
enum : uint32_t { MPD_STATE_MAGIC = 0x5344504du, MPD_STATE_VERSION = 1u };
static int save(const struct gb_module_call *call)
{
    (void)call;
    uint32_t full_len = 24;
    bool save_meta = client.status_valid && client.metadata_valid;
    uint32_t saved_tags = 0;
    if (client.status_valid) {
        const struct gb_mpd_status_data *st = &client.current_status;
        uint64_t need = 24u + 4u + (uint64_t)client.partition.length + 80u + st->error.length;
        if (save_meta) {
            saved_tags = client.current_song.count;
            need += 4u;
            for (uint32_t i = 0; i < saved_tags; ++i) {
                const struct gb_mpd_tag *t = &client.current_song.tags[i];
                uint32_t vlen = (i + 1 == client.current_song.file) ? client.current_song.uri.length
                                                                    : t->value.length;
                need += UINT64_C(8) + t->key.length + vlen;
            }
        }
        if (need > UINT32_MAX - GB_RECORD_HEADER)
            return -GB_EOVERFLOW;
        if (need + GB_RECORD_HEADER > gb_module_output_available())
            return -GB_EMSGSIZE;
        full_len = (uint32_t)need;
    }
    uint8_t *p = nullptr;
    int r = gb_module_record(GB_COMMAND_STATE, 0, full_len, &p);
    if (r)
        return r;
    gb_put_u32(p, MPD_STATE_MAGIC);
    gb_put_u32(p + 4, MPD_STATE_VERSION);
    gb_put_u64(p + 8, client.rng);
    gb_put_u64(p + 16, client.reconnects);
    if (!client.status_valid)
        return 0;
    uint32_t off = 24;
    gb_put_u32(p + off, client.partition.length);
    off += 4;
    if (client.partition.length)
        memcpy(p + off, client.partition.data, client.partition.length);
    off += client.partition.length;
    const struct gb_mpd_status_data *st = &client.current_status;
    gb_put_u32(p + off, st->present);
    p[off + 4] = (uint8_t)st->state;
    p[off + 5] = st->volume;
    p[off + 6] = st->single;
    p[off + 7] = st->consume;
    p[off + 8] = (uint8_t)((st->repeat ? 1u : 0u) | (st->random ? 2u : 0u) | (save_meta ? 4u : 0u));
    p[off + 9] = p[off + 10] = p[off + 11] = 0;
    gb_put_u64(p + off + 12, st->queue);
    gb_put_u64(p + off + 20, st->queue_length);
    gb_put_u64(p + off + 28, st->song_id);
    gb_put_u64(p + off + 36, st->position);
    gb_put_u64(p + off + 44, st->elapsed_ns);
    gb_put_u64(p + off + 52, st->duration_ns);
    gb_put_u64(p + off + 60, st->observed_ns);
    gb_put_u64(p + off + 68, client.last_success);
    gb_put_u32(p + off + 76, st->error.length);
    off += 80;
    if (st->error.length) {
        memcpy(p + off, st->error.data, st->error.length);
        off += st->error.length;
    }
    if (save_meta) {
        gb_put_u32(p + off, saved_tags);
        off += 4;
        for (uint32_t i = 0; i < saved_tags; ++i) {
            const struct gb_mpd_tag *t = &client.current_song.tags[i];
            struct gb_bytes kb = gb_mpd_song_text(&client.current_song, t->key);
            struct gb_bytes vb =
                (i + 1 == client.current_song.file)
                    ? gb_mpd_song_text(&client.current_song, client.current_song.uri)
                    : gb_mpd_song_text(&client.current_song, t->value);
            gb_put_u32(p + off, kb.length);
            gb_put_u32(p + off + 4, vb.length);
            off += 8;
            if (kb.length)
                memcpy(p + off, kb.data, kb.length);
            off += kb.length;
            if (vb.length)
                memcpy(p + off, vb.data, vb.length);
            off += vb.length;
        }
    }
    return 0;
}
static int restore(const struct gb_module_call *call)
{
    if (call->header.records != 2 || call->records[1].kind != GB_COMMAND_STATE)
        return -GB_EPROTO;
    struct gb_bytes s = call->records[1].payload;
    if (s.length < 4)
        return -GB_EPROTO;
    if (gb_get_u32(s.data) != MPD_STATE_MAGIC ||
        (s.length >= 8 && gb_get_u32(s.data + 4) != MPD_STATE_VERSION))
        return -GB_ENOTSUP;
    if (s.length < 24)
        return -GB_EPROTO;
    uint64_t rng = gb_get_u64(s.data + 8);
    uint64_t reconnects = gb_get_u64(s.data + 16);
    if (s.length == 24) {
        if (rng)
            client.rng = rng;
        client.reconnects = reconnects;
        return 0;
    }
    uint32_t off = 24;
    if (s.length - off < 4)
        return -GB_EPROTO;
    uint32_t part_len = gb_get_u32(s.data + off);
    off += 4;
    if (part_len > s.length - off || s.length - off - part_len < 80)
        return -GB_EPROTO;
    struct gb_bytes part = {s.data + off, part_len};
    off += part_len;
    uint32_t present = gb_get_u32(s.data + off);
    uint8_t state = s.data[off + 4], vol = s.data[off + 5], single = s.data[off + 6],
            consume = s.data[off + 7], flags = s.data[off + 8];
    if (state > GB_MPD_PAUSED || vol > 100 || single > 2 || consume > 2 || (flags & ~7u) ||
        s.data[off + 9] || s.data[off + 10] || s.data[off + 11])
        return -GB_EPROTO;
    uint64_t qv = gb_get_u64(s.data + off + 12), qlen = gb_get_u64(s.data + off + 20),
             sid = gb_get_u64(s.data + off + 28), pos = gb_get_u64(s.data + off + 36),
             el = gb_get_u64(s.data + off + 44), dur = gb_get_u64(s.data + off + 52),
             obs = gb_get_u64(s.data + off + 60), succ = gb_get_u64(s.data + off + 68);
    uint32_t err_len = gb_get_u32(s.data + off + 76);
    off += 80;
    if (err_len > s.length - off || ((present & GB_MPD_PLAYER_ERROR) == 0 && err_len != 0))
        return -GB_EPROTO;
    struct gb_bytes err_bytes = {s.data + off, err_len};
    off += err_len;
    bool has_meta = (flags & 4u) != 0;
    bool same_partition = part.length == client.partition.length &&
                          (!part.length || !memcmp(part.data, client.partition.data, part.length));
    uint32_t budget = same_partition ? client.response_bytes : UINT32_MAX;
    struct gb_mpd_status_data restored = {.present = present,
                                          .state = (enum gb_mpd_playback)state,
                                          .volume = vol,
                                          .single = single,
                                          .consume = consume,
                                          .repeat = (flags & 1u) != 0,
                                          .random = (flags & 2u) != 0,
                                          .queue = qv,
                                          .queue_length = qlen,
                                          .song_id = sid,
                                          .position = pos,
                                          .elapsed_ns = el,
                                          .duration_ns = dur,
                                          .observed_ns = obs,
                                          .error.limit = budget};
    struct gb_mpd_song song;
    gb_mpd_song_init(&song, budget);
    int result = gb_mpd_status_finish(&restored);
    if (!result && (present & ~(uint32_t)(2u * GB_MPD_PLAYER_ERROR - 1u)))
        result = -GB_EPROTO;
    if (!result && (present & GB_MPD_PLAYER_ERROR))
        result = gb_mpd_display_text(&restored.error, err_bytes);
    if (!result && has_meta) {
        uint32_t count = 0;
        if (s.length - off < 4)
            result = -GB_EPROTO;
        else {
            count = gb_get_u32(s.data + off);
            off += 4;
        }
        for (uint32_t i = 0; !result && i < count; ++i) {
            if (s.length - off < 8) {
                result = -GB_EPROTO;
                break;
            }
            uint32_t kl = gb_get_u32(s.data + off), vl = gb_get_u32(s.data + off + 4);
            off += 8;
            if (!kl || kl > s.length - off || vl > s.length - off - kl) {
                result = -GB_EPROTO;
                break;
            }
            result = gb_mpd_song_pair(&song, (struct gb_bytes){s.data + off, kl},
                                      (struct gb_bytes){s.data + off + kl, vl});
            off += kl + vl;
        }
        if (!result && !gb_mpd_snapshot_coherent(&restored, &song, &restored))
            result = -GB_EPROTO;
    }
    if (!result && off != s.length)
        result = -GB_EPROTO;
    if (!result) {
        if (rng)
            client.rng = rng;
        client.reconnects = reconnects;
    }
    if (result || !same_partition) {
        gb_mpd_song_destroy(&song);
        gb_mpd_status_destroy(&restored);
        return result;
    }
    gb_mpd_status_destroy(&client.current_status);
    gb_mpd_song_destroy(&client.current_song);
    client.current_status = restored;
    client.current_song = song;
    client.status_valid = true;
    client.metadata_valid = has_meta;
    client.last_success = succ;
    client.data_session = 0;
    client.data_connection = 0;
    client.stale = true;
    client.health = CONNECTING;
    client.changed = true;
    uint64_t now = gb_module_monotonic();
    int r = publish(now);
    return r ? r : requests(now);
}
static int shutdown(const struct gb_module_call *call)
{
    (void)call;
    for (unsigned i = 0; i < LINKS; ++i) {
        gb_mpd_wire_destroy(&client.links[i].wire);
        gb_buffer_free(&client.links[i].input);
        gb_buffer_free(&client.links[i].output);
    }
    gb_mpd_song_destroy(&client.candidate);
    gb_mpd_song_destroy(&client.current_song);
    gb_mpd_queue_destroy(&client.queue);
    gb_mpd_queue_destroy(&client.queue_candidate);
    gb_mpd_outputs_destroy(&client.outputs);
    gb_mpd_outputs_destroy(&client.outputs_candidate);
    gb_mpd_status_destroy(&client.first);
    gb_mpd_status_destroy(&client.last);
    gb_mpd_status_destroy(&client.current_status);
    gb_mpd_status_destroy(&client.queue_status);
    if (client.secret.data)
        memset(client.secret.data, 0, client.secret.capacity);
    gb_buffer_free(&client.secret);
    art_shutdown();
    free(client.actions);
    client = (struct mpd_client){};
    return 0;
}
const struct gb_module_hooks gb_module_hooks = {
    .init = init, .events = events, .save = save, .restore = restore, .shutdown = shutdown};
