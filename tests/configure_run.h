/* Drive genuine layer requests, buffer commits and catalog changes through
 * gaybar run. All times here are observations on the private compositor. */
#include "render/api.h"
#include <sys/stat.h>
enum configure_case {
    CONFIGURE_OFF,
    CONFIGURE_EXPIRE,
    CONFIGURE_HOTPLUG,
    CONFIGURE_SUPERSEDE,
    CONFIGURE_STOP,
    CONFIGURE_RETIME,
    CONFIGURE_POLICY
};
static enum configure_case configure_case;
static struct configure_run_state {
    uint64_t since, last_metadata, begin, rejected_after, tightened;
    uint64_t quiet_start, cpu_start;
    uint32_t change, first_b_commits, timeout_start, timeout_end;
    struct server_surface *old_a, *old_b, *next_a, *next_b;
    struct server_surface *guard;
    struct wl_client *client;
    uint32_t prepared_buffer, prepared_creations;
    uint64_t prepared_sequence, prepared_hash;
    bool prepared_attached;
    unsigned policy_publications;
} handshake;

static bool hold_configure(struct server_surface *v)
{
    return v->height != 30 && (!strcmp(v->output->name, "A") || v->height == 45);
}
static void handshake_protocol(void *ctx, enum wl_protocol_logger_type direction,
                               const struct wl_protocol_logger_message *m)
{
    record_protocol(ctx, direction, m);
    if (direction == WL_PROTOCOL_LOGGER_REQUEST &&
        !strcmp(wl_resource_get_class(m->resource), "wl_shm_pool") &&
        !strcmp(m->message->name, "create_buffer") && m->arguments[2].i == 1122) {
        handshake.client = wl_resource_get_client(m->resource);
        handshake.prepared_buffer = m->arguments[0].n;
        ++handshake.prepared_creations;
    }
}
static bool observe_prepared(void)
{
    if (!handshake.prepared_buffer)
        return false;
    struct wl_resource *resource =
        wl_client_get_object(handshake.client, handshake.prepared_buffer);
    struct wl_shm_buffer *b = resource ? wl_shm_buffer_get(resource) : nullptr;
    if (!b)
        return false;
    wl_shm_buffer_begin_access(b);
    const uint8_t *data = wl_shm_buffer_get_data(b);
    handshake.prepared_sequence = gb_render_observe(data - GB_RENDER_CONTROL);
    if (handshake.prepared_sequence) {
        size_t n = (size_t)wl_shm_buffer_get_stride(b) * (size_t)wl_shm_buffer_get_height(b);
        uint64_t hash = UINT64_C(14695981039346656037);
        for (size_t i = 0; i < n; ++i)
            hash = (hash ^ data[i]) * UINT64_C(1099511628211);
        handshake.prepared_hash = hash;
    }
    wl_shm_buffer_end_access(b);
    return handshake.prepared_sequence != 0;
}
static void handshake_pixels(struct server_surface *v, struct wl_shm_buffer *b)
{
    pixels(v, b);
    if (v == handshake.next_b && handshake.prepared_sequence && !handshake.prepared_attached) {
        CHECK(handshake.prepared_creations == 1 &&
              wl_resource_get_id(v->buffer) == handshake.prepared_buffer &&
              hashes[v - views] == handshake.prepared_hash &&
              gb_render_observe((const uint8_t *)wl_shm_buffer_get_data(b) - GB_RENDER_CONTROL) ==
                  handshake.prepared_sequence);
        handshake.prepared_attached = true;
    }
}
static void handshake_document(int fd, unsigned generation)
{
    FILE *f = fdopen(fd, "w");
    CHECK(f);
    if (configure_case == CONFIGURE_POLICY) {
        fputs("schema 1\n"
              "runtime renderer=skia-software-sdr\n"
              "theme background=\"#203040\"\n"
              "view main type=text text=\"same pixels\"\n"
              "output view=main height=30",
              f);
        if (generation == 1)
            fputs(" configure_timeout=\"125ms\"", f);
        fputs("\noutput height=46 { match description=Wide }\n", f);
        CHECK(!fclose(f));
        return;
    }
    fprintf(f,
            "schema 1\n"
            "runtime renderer=skia-software-sdr\n"
            "theme background=\"#203040\"\n"
            "view main type=text text=\"generation %u\"\n"
            "output view=main height=%u configure_timeout=\"0s\"\n",
            generation, generation ? 40 + generation : 30);
    if (generation) {
        fputs("output ", f);
        long begin = generation == 1 ? ftell(f) : 0;
        const char *setting =
            generation == 1 ? "configure_timeout=\"350ms\"" : "configure_timeout=\"0s\"";
        CHECK((generation != 1 || begin > 0) && fputs(setting, f) >= 0 &&
              fputs(" { match name=A description=\"Test panel\" }\n", f) >= 0);
        if (generation == 1) {
            handshake.timeout_start = (uint32_t)begin;
            handshake.timeout_end = (uint32_t)begin + (uint32_t)strlen(setting);
            if (configure_case == CONFIGURE_RETIME) {
                CHECK(fputs("output ", f) >= 0);
                begin = ftell(f);
                setting = "configure_timeout=\"600ms\"";
                CHECK(begin > 0 && fputs(setting, f) >= 0 &&
                      fputs(" { match name=A description=Tight }\n", f) >= 0);
                handshake.timeout_start = (uint32_t)begin;
                handshake.timeout_end = (uint32_t)begin + (uint32_t)strlen(setting);
            }
        }
        if (configure_case != CONFIGURE_HOTPLUG)
            fputs("output configure_timeout=\"100ms\" { match name=B }\n", f);
        else
            fputs("output scale=1.75 { match name=B }\n"
                  "output bar=guard view=main height=45 configure_timeout=0 { match name=B }\n",
                  f);
    }
    CHECK(!fclose(f));
}
static void handshake_reload(int root, pid_t bar, unsigned generation)
{
    int fd = openat(root, "new.kdl", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    handshake_document(fd, generation);
    CHECK(!renameat(root, "new.kdl", root, "bar.kdl") && !kill(bar, SIGHUP));
}
static struct server_surface *handshake_surface(struct output_fixture *output, int32_t height)
{
    for (unsigned i = 0; i < view_count; ++i)
        if (views[i].output == output && views[i].height == height && views[i].initial &&
            !views[i].destroyed)
            return &views[i];
    return nullptr;
}
static void send_layer_configure(struct server_surface *v)
{
    CHECK(v && !v->destroyed && !v->commits);
    zwlr_layer_surface_v1_send_configure(v->layer, v->serial, 641, fixture_height);
}
static void supersede_with_late_configure(int root, pid_t bar, struct server_surface *old)
{
    CHECK(!mkfifoat(root, "next-fifo", 0600) && !renameat(root, "next-fifo", root, "bar.kdl") &&
          !kill(bar, SIGHUP));
    /* The second source is opened only after rollback. Keep the server side
     * of the old role alive by leaving client requests queued during this
     * rendezvous. Its configure can legitimately still be in flight. */
    int fd;
    uint64_t end = test_deadline();
    while ((fd = openat(root, "bar.kdl", O_WRONLY | O_CLOEXEC | O_NONBLOCK)) < 0) {
        CHECK(errno == ENXIO && test_now() < end);
        struct timespec delay = {.tv_nsec = 1'000'000};
        CHECK(!nanosleep(&delay, nullptr) || errno == EINTR);
    }
    send_layer_configure(old);
    wl_display_flush_clients(server);
    handshake_document(fd, 2);
    puts("old role configure sent after rollback and before the replacement source reached EOF");
}
static bool policy_published(unsigned generation)
{
    char log[4096], expected[128];
    ssize_t n = pread(fileno(scale_log), log, sizeof(log) - 1, 0);
    CHECK(n >= 0);
    log[n] = 0;
    snprintf(expected, sizeof(expected),
             "reload %u published retained=0 started=0 retired=0 redraw=0", generation);
    return strstr(log, expected) != nullptr;
}
static bool policy_step(int root, pid_t bar, unsigned *stage, struct output_fixture *a,
                        struct output_fixture *b)
{
    struct configure_run_state *s = &handshake;
    if (!*stage) {
        s->old_a = handshake_surface(a, 30);
        s->old_b = handshake_surface(b, 30);
        if (s->old_a && s->old_b && s->old_a->commits && s->old_b->commits) {
            handshake_reload(root, bar, 1);
            *stage = 1;
        }
    } else if (*stage == 1 && policy_published(1)) {
        CHECK(view_count == 2);
        wl_output_send_description(a->resource, "Other");
        wl_output_send_done(a->resource);
        wl_output_send_description(b->resource, "Wide");
        wl_output_send_done(b->resource);
        *stage = 2;
    } else if (*stage == 2) {
        s->next_b = handshake_surface(b, 46);
        if (s->next_b && s->next_b->commits && s->old_b->destroyed) {
            CHECK(view_count == 3 && !s->old_a->destroyed);
            handshake_reload(root, bar, 2);
            *stage = 3;
        }
    } else if (*stage == 3 && policy_published(2)) {
        CHECK(view_count == 3);
        wl_output_send_description(b->resource, "Test panel");
        wl_output_send_done(b->resource);
        *stage = 4;
    } else if (*stage == 4) {
        struct server_surface *restored = handshake_surface(b, 30);
        if (restored && restored->commits && s->next_b->destroyed) {
            CHECK(view_count == 4 && !s->old_a->destroyed && restored != s->old_b);
            puts("adding and removing the configure budget kept both surfaces. Only B acquired a "
                 "new role for each matching geometry change.");
            return true;
        }
    }
    return false;
}
static uint64_t bar_cpu(pid_t bar)
{
    clockid_t clock;
    struct timespec t;
    CHECK(!clock_getcpuclockid(bar, &clock) && !clock_gettime(clock, &t));
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint32_t)t.tv_nsec;
}
static bool handshake_step(int root, pid_t bar, unsigned *stage, struct output_fixture *a,
                           struct output_fixture *b, struct output_fixture *replacement)
{
    struct configure_run_state *s = &handshake;
    if (configure_case == CONFIGURE_POLICY)
        return policy_step(root, bar, stage, a, b);
    uint64_t now = test_now();
    if (*stage == 4 && !s->quiet_start && now - s->since >= 125'000'000) {
        s->quiet_start = now;
        s->cpu_start = bar_cpu(bar);
    }
    if (!*stage) {
        s->old_a = handshake_surface(a, 30);
        s->old_b = handshake_surface(b, 30);
        if (!s->old_a || !s->old_b || !s->old_a->commits || !s->old_b->commits)
            return false;
        s->first_b_commits = s->old_b->commits;
        handshake_reload(root, bar, 1);
        *stage = 1;
    } else if (*stage == 1) {
        s->next_a = handshake_surface(a, 41);
        s->next_b = handshake_surface(b, 41);
        if (!s->next_a || !s->next_b)
            return false;
        if (configure_case == CONFIGURE_HOTPLUG) {
            s->guard = handshake_surface(b, 45);
            if (!s->guard || !observe_prepared())
                return false;
        }
        CHECK(!s->next_a->commits && !s->next_b->commits);
        s->since = s->begin = now;
        wp_fractional_scale_v1_send_preferred_scale(s->old_b->fractional, 180);
        if (configure_case == CONFIGURE_STOP)
            return true;
        if (configure_case == CONFIGURE_HOTPLUG) {
            wl_global_destroy(a->global);
            a->global = nullptr;
            replacement->global =
                wl_global_create(server, &wl_output_interface, 4, replacement, bind_output);
            CHECK(replacement->global);
        } else if (configure_case == CONFIGURE_RETIME) {
            wl_output_send_description(a->resource, "Paused");
            wl_output_send_done(a->resource);
        } else if (configure_case == CONFIGURE_SUPERSEDE)
            supersede_with_late_configure(root, bar, s->next_a);
        *stage = 2;
    } else if (*stage == 2) {
        if (configure_case == CONFIGURE_HOTPLUG) {
            struct server_surface *fresh = handshake_surface(replacement, 41);
            if (!fresh)
                return false;
            CHECK(fresh != s->next_a && s->next_a->destroyed && !s->next_a->commits);
            /* Both B roles survive topology changes, including a complete
             * unpublished frame and a second role still awaiting configure. */
            CHECK(!s->next_b->destroyed && !s->next_b->commits);
            s->next_a = fresh;
            s->since = now;
            *stage = 4;
        } else if (s->next_a->destroyed && s->next_b->destroyed) {
            CHECK(!s->next_a->commits && !s->next_b->commits && !s->old_a->destroyed &&
                  !s->old_b->destroyed);
            if (configure_case == CONFIGURE_EXPIRE || configure_case == CONFIGURE_RETIME) {
                CHECK(view_count == 4 && s->old_b->commits > s->first_b_commits);
                if (configure_case == CONFIGURE_RETIME)
                    CHECK(s->tightened);
                s->rejected_after = now - s->begin;
                handshake_reload(root, bar, 2);
            }
            *stage = 3;
        } else if (configure_case == CONFIGURE_RETIME && !s->tightened &&
                   now - s->begin > 900'000'000) {
            CHECK(view_count == 4 && !s->next_a->commits);
            s->tightened = now;
            wl_output_send_description(a->resource, "Tight");
            wl_output_send_done(a->resource);
        } else if (configure_case == CONFIGURE_EXPIRE && s->change < 4 &&
                   now - s->last_metadata > 25'000'000) {
            char label[48];
            snprintf(label, sizeof(label), "independent B metadata %u", ++s->change);
            wl_output_send_description(b->resource, label);
            wl_output_send_done(b->resource);
            s->last_metadata = now;
        }
    } else if (*stage == 3) {
        s->next_a = handshake_surface(a, 42);
        s->next_b = handshake_surface(b, 42);
        if (s->next_a && s->next_b) {
            s->since = now;
            *stage = 4;
        }
    } else if (*stage == 4 && s->quiet_start && now - s->quiet_start > 400'000'000) {
        uint64_t cpu = bar_cpu(bar) - s->cpu_start, wall = now - s->quiet_start;
        printf("pending proposal with no input: CPU %" PRIu64 " ns in %" PRIu64 " ns wall time\n",
               cpu, wall);
        CHECK(cpu < wall / 2);
        CHECK(view_count == (configure_case == CONFIGURE_HOTPLUG ? 7u : 6u) &&
              !s->next_a->destroyed && !s->next_a->commits && !s->next_b->destroyed &&
              !s->next_b->commits);
        send_layer_configure(s->next_a);
        if (configure_case == CONFIGURE_HOTPLUG)
            send_layer_configure(s->guard);
        *stage = 5;
    } else if (*stage == 5 && s->next_a->commits && s->next_b->commits && s->old_a->destroyed &&
               s->old_b->destroyed) {
        printf("initial configure case %u completed, roles=%u, first proposal wait=%" PRIu64
               " ns, unrelated output updates=%u\n",
               (unsigned)configure_case, view_count, s->rejected_after, s->change);
        if (configure_case == CONFIGURE_HOTPLUG) {
            CHECK(s->prepared_attached && s->prepared_creations == 1);
            printf(
                "unchanged output B attached its prepared buffer %u with render sequence %" PRIu64
                " and pixel hash %" PRIx64 "\n",
                s->prepared_buffer, s->prepared_sequence, s->prepared_hash);
        }
        return true;
    }
    return false;
}
static void handshake_log(const char *line, const char *path, bool *rejected, bool *published)
{
    if (configure_case == CONFIGURE_POLICY) {
        CHECK(!strstr(line, " rejected "));
        if (strstr(line, " published ")) {
            ++handshake.policy_publications;
            CHECK(handshake.policy_publications <= 2 && strstr(line, "redraw=0"));
            *published = true;
        }
        return;
    }
    if (strstr(line, "reload 1 rejected")) {
        const char *at = strstr(line, path);
        unsigned start, end;
        CHECK((configure_case == CONFIGURE_EXPIRE || configure_case == CONFIGURE_RETIME) &&
              !*rejected && at && sscanf(at + strlen(path), ":%u-%u:", &start, &end) == 2 &&
              start >= handshake.timeout_start && end <= handshake.timeout_end && end > start &&
              strstr(line, "first layer configure for output A (") && strstr(line, "bar main:") &&
              strstr(line, "(-110)"));
        *rejected = true;
        if (configure_case == CONFIGURE_RETIME) {
            unsigned long long observed, budget;
            const char *timing = strstr(line, "[wait ");
            CHECK(timing &&
                  sscanf(timing, "[wait %llu ns, budget %llu ns]", &observed, &budget) == 2 &&
                  budget == 600'000'000 && observed >= handshake.tightened - handshake.begin);
        }
    }
    if (strstr(line, " published ")) {
        CHECK(!*published &&
              strstr(line, configure_case == CONFIGURE_HOTPLUG ? "reload 1 published"
                                                               : "reload 2 published"));
        *published = true;
    }
}
