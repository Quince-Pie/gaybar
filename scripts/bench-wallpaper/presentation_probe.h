/* Benchmark instrumentation for Gaybar's existing wallpaper surface commits. */
#include "protocols/presentation-time.h"

struct present_sample {
    struct wl_list link;
    struct wallpaper_state *session;
    struct wp_presentation_feedback *feedback;
    uint64_t commit;
    bool terminal;
};

static FILE *present_log;
static struct wp_presentation *present_manager;
static uint32_t present_manager_id;
static uint64_t present_commit_id;
static clockid_t present_clock_id;
static bool present_clock_known;
static struct wl_list present_samples;

static uint32_t present_id(void *object)
{
    return object ? wl_proxy_get_id((struct wl_proxy *)object) : 0;
}

static uint64_t present_now(clockid_t clock)
{
    struct timespec t;
    if (clock_gettime(clock, &t) || t.tv_sec < 0)
        return 0;
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}

static void present_init(void)
{
    const char *path = getenv("GAYBAR_WALLPAPER_PRESENT_LOG");
    if (!path || !path[0])
        return;
    int fd = open(path, O_CLOEXEC | O_CREAT | O_WRONLY | O_APPEND | O_NOFOLLOW, 0600);
    if (fd >= 0) {
        present_log = fdopen(fd, "a");
        if (!present_log)
            close(fd);
    }
    if (!present_log) {
        fprintf(stderr, "Could not open wallpaper presentation benchmark log: %s\n",
                strerror(errno));
        return;
    }
    wl_list_init(&present_samples);
    fprintf(present_log, "start\t%ld\t%" PRIu64 "\n", (long)getpid(), present_now(CLOCK_MONOTONIC));
    fflush(present_log);
}

static void present_clock(void *data, struct wp_presentation *manager, uint32_t clock)
{
    (void)data;
    (void)manager;
    present_clock_id = (clockid_t)clock;
    present_clock_known = true;
    fprintf(present_log, "clock\t%ld\t%" PRIu32 "\n", (long)getpid(), clock);
    fflush(present_log);
}

static const struct wp_presentation_listener present_listener = {.clock_id = present_clock};

static void present_global(struct wl_registry *registry, uint32_t name, const char *interface,
                           uint32_t version)
{
    if (!present_log || present_manager || strcmp(interface, wp_presentation_interface.name))
        return;
    present_manager =
        wl_registry_bind(registry, name, &wp_presentation_interface, version < 2 ? version : 2);
    if (present_manager &&
        wp_presentation_add_listener(present_manager, &present_listener, NULL) == 0) {
        present_manager_id = name;
        fprintf(present_log, "manager\t%ld\t%" PRIu32 "\t%" PRIu32 "\n", (long)getpid(), name,
                version < 2 ? version : 2);
    } else {
        if (present_manager)
            wp_presentation_destroy(present_manager);
        present_manager = NULL;
        fprintf(present_log, "error\t%ld\t0\tmanager\n", (long)getpid());
    }
}

static void present_remove(uint32_t name)
{
    if (present_manager && present_manager_id == name) {
        wp_presentation_destroy(present_manager);
        present_manager = NULL;
        present_manager_id = 0;
        present_clock_known = false;
    }
}

static void present_sync(void *data, struct wp_presentation_feedback *feedback,
                         struct wl_output *actual)
{
    (void)feedback;
    struct present_sample *sample = data;
    struct wallpaper_output *output;
    wl_list_for_each(output, &sample->session->outputs, link)
    {
        if (output->wl_output == actual) {
            fprintf(present_log, "sync\t%ld\t%" PRIu64 "\t%" PRIu32 "\t%" PRIu32 "\t%s\n",
                    (long)getpid(), sample->commit, present_id(actual), output->wl_output_name,
                    output->name ? output->name : "-");
            return;
        }
    }
    fprintf(present_log, "sync\t%ld\t%" PRIu64 "\t%" PRIu32 "\t0\t-\n", (long)getpid(),
            sample->commit, present_id(actual));
}

static void present_release(struct present_sample *sample)
{
    if (sample->terminal)
        fflush(present_log);
    wl_list_remove(&sample->link);
    wp_presentation_feedback_destroy(sample->feedback);
    free(sample);
}

static void present_show(void *data, struct wp_presentation_feedback *feedback, uint32_t sec_hi,
                         uint32_t sec_lo, uint32_t ns, uint32_t refresh, uint32_t seq_hi,
                         uint32_t seq_lo, uint32_t flags)
{
    (void)feedback;
    struct present_sample *sample = data;
    fprintf(present_log,
            "presented\t%ld\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu32 "\t%" PRIu32 "\t%" PRIu64
            "\t%" PRIu32 "\n",
            (long)getpid(), sample->commit, ((uint64_t)sec_hi << 32) | sec_lo, ns, refresh,
            ((uint64_t)seq_hi << 32) | seq_lo, flags);
    present_release(sample);
}

static void present_discard(void *data, struct wp_presentation_feedback *feedback)
{
    (void)feedback;
    struct present_sample *sample = data;
    fprintf(present_log, "discarded\t%ld\t%" PRIu64 "\n", (long)getpid(), sample->commit);
    present_release(sample);
}

static const struct wp_presentation_feedback_listener present_feedback = {
    .sync_output = present_sync, .presented = present_show, .discarded = present_discard};

static void present_commit(struct wallpaper_output *output, const char *phase, double progress)
{
    if (!present_log) {
        wl_surface_commit(output->surface);
        return;
    }
    const uint64_t id = ++present_commit_id;
    const bool terminal = strcmp(phase, "motion") && strcmp(phase, "retry");
    struct present_sample *sample = NULL;
    const char *error = NULL;
    if (!present_manager) {
        error = "presentation-unavailable";
    } else if (!(sample = malloc(sizeof(*sample)))) {
        error = "allocation";
    } else {
        *sample = (struct present_sample){
            .session = output->render.state,
            .commit = id,
            .feedback = wp_presentation_feedback(present_manager, output->surface),
            .terminal = terminal};
        if (!sample->feedback ||
            wp_presentation_feedback_add_listener(sample->feedback, &present_feedback, sample)) {
            if (sample->feedback)
                wp_presentation_feedback_destroy(sample->feedback);
            free(sample);
            error = "feedback";
        } else {
            wl_list_insert(&present_samples, &sample->link);
        }
    }
    const uint64_t mono = present_now(CLOCK_MONOTONIC);
    const uint64_t submit =
        !present_clock_known
            ? 0
            : (present_clock_id == CLOCK_MONOTONIC ? mono : present_now(present_clock_id));
    wl_surface_commit(output->surface);
    fprintf(present_log,
            "submit\t%ld\t%" PRIu64 "\t%" PRIu32 "\t%" PRIu32 "\t%" PRIu32
            "\t%s\t%d\t%d\t%s\t%.9f\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\n",
            (long)getpid(), id, output->wl_output_name, present_id(output->wl_output),
            present_id(output->surface), output->name ? output->name : "-", output->render.width,
            output->render.height, phase, progress, output->render.anim_start_ns, mono, submit);
    uint32_t extent[4] = {};
    uint64_t attachments = gb_probe_coverage(output->render.vk_output, extent);
    fprintf(present_log, "coverage\t%ld\t%" PRIu64 "\t%" PRIu64 "\t%u\t%u\t%u\t%u\n",
            (long)getpid(), id, attachments, extent[0], extent[1], extent[2], extent[3]);
    if (error)
        fprintf(present_log, "error\t%ld\t%" PRIu64 "\t%s\n", (long)getpid(), id, error);
    if (terminal)
        fflush(present_log);
}

static void present_close(void)
{
    if (!present_log)
        return;
    struct present_sample *sample, *tmp;
    wl_list_for_each_safe(sample, tmp, &present_samples, link)
    {
        fprintf(present_log, "pending\t%ld\t%" PRIu64 "\n", (long)getpid(), sample->commit);
        present_release(sample);
    }
    present_remove(present_manager_id);
    fclose(present_log);
    present_log = NULL;
}
