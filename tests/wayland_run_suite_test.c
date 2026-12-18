/* Consolidated Wayland end-to-end run suite:
 * - run_test (14 modes: reference, main, early-stop, images, mpd-art, mpd-example,
 *   mpd-reload, scale-policy, scale-pressure,
 * configure-{wait,hotplug,supersede,stop,retime,policy})
 * - datetime_run_test (3 modes: frame, interval, color-isolation)
 * - frame_run_test (frame_probe 1-credit pacing, blocked output, idle hints)
 * - input_run_test (4 modes: input_probe, fixed-density, authenticated MPD volume, 21-stage popups)
 * - Preserves `--workspace-popup` and `--workspace*` CLI modes for
 * `checks.workspace-provider-boot`. */
#include "config/prepared.h"
#include "helpers/input_server.h"
#include "helpers/mpd_daemon.h"
#include "helpers/mpd_music.h"
#include "render/api.h"
#include "render/protocol.h"
#include "scene/geometry.h"
#include "scene/hit.h"
#include "scene/image.h"
#include "scene/paint.h"
#include "system/address_space.h"
#include "worker/wire.h"
#include <dirent.h>
#include <inttypes.h>
#include <math.h>
#include <spawn.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>

extern char **environ;

static void rm_tree_fd(int dir_fd)
{
    DIR *dir = fdopendir(dir_fd);
    CHECK(dir != nullptr);
    struct dirent *de;
    while ((de = readdir(dir)) != nullptr) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        struct stat st = {};
        CHECK(fstatat(dir_fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0);
        if (S_ISDIR(st.st_mode)) {
            int sub = openat(dir_fd, de->d_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            CHECK(sub >= 0);
            rm_tree_fd(sub);
            CHECK(unlinkat(dir_fd, de->d_name, AT_REMOVEDIR) == 0);
        } else {
            CHECK(unlinkat(dir_fd, de->d_name, 0) == 0);
        }
    }
    CHECK(closedir(dir) == 0);
}

static void rm_tree_path(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    CHECK(fd >= 0);
    rm_tree_fd(fd);
    CHECK(rmdir(path) == 0);
}

static void seed_dir_files(int dst_parent_fd, const char *sub_name, const char *src_xdg)
{
    if (!src_xdg || src_xdg[0] != '/')
        return;
    char src_path[PATH_MAX];
    int n = snprintf(src_path, sizeof(src_path), "%s/%s", src_xdg, sub_name);
    if (n <= 0 || (size_t)n >= sizeof(src_path))
        return;
    int sdir = open(src_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (sdir < 0)
        return;
    if (mkdirat(dst_parent_fd, sub_name, 0700) < 0 && errno != EEXIST) {
        (void)close(sdir);
        return;
    }
    int ddir = openat(dst_parent_fd, sub_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (ddir < 0) {
        (void)close(sdir);
        return;
    }
    DIR *dir = fdopendir(sdir);
    if (!dir) {
        (void)close(sdir);
        (void)close(ddir);
        return;
    }
    struct dirent *de;
    while ((de = readdir(dir)) != nullptr) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        struct stat st = {};
        if (fstatat(sdir, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode))
            continue;
        char full_src[PATH_MAX];
        if (snprintf(full_src, sizeof(full_src), "%s/%s", src_path, de->d_name) > 0)
            gb_test_copy_fd_into(ddir, de->d_name, full_src, 0600);
    }
    (void)closedir(dir);
    (void)close(ddir);
}

static void prepare_isolated_run_env(int root_fd, const char *root_path, const char *font_dir,
                                     const char *fonts_conf_path)
{
    const char *orig_xdg = getenv("XDG_CACHE_HOME");
    if (mkdirat(root_fd, "gaybar", 0700) < 0)
        CHECK(errno == EEXIST);
    int gb_fd = openat(root_fd, "gaybar", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    CHECK(gb_fd >= 0);
    int aot_fd = gb_test_open_seeded_cache(gb_fd, "aot");
    CHECK(!close(aot_fd) && !close(gb_fd));
    seed_dir_files(root_fd, "fontconfig", orig_xdg);

    if (font_dir && font_dir[0]) {
        int ffd = open(fonts_conf_path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        CHECK(ffd >= 0 &&
              dprintf(ffd,
                      "<fontconfig><dir>%s</dir><cachedir "
                      "prefix=\"xdg\">fontconfig</cachedir></fontconfig>",
                      font_dir) > 0 &&
              !close(ffd) && !setenv("FONTCONFIG_FILE", fonts_conf_path, 1));
    } else {
        CHECK(getenv("FONTCONFIG_FILE") != nullptr);
    }
    char ctrl_sock[PATH_MAX];
    CHECK(snprintf(ctrl_sock, sizeof(ctrl_sock), "%s/control.sock", root_path) > 0);
    CHECK(!setenv("XDG_CACHE_HOME", root_path, 1) &&
          !setenv("GAYBAR_CONTROL_SOCKET", ctrl_sock, 1));
}

extern char **environ;
static uint64_t hashes[8];
static bool image_mode, mpd_art, mpd_reload, image_seen[8];
static const char *mpd_example;
static uint32_t buffer_width[8];
#include "scale_run.h"
static unsigned blended(unsigned source, unsigned background)
{
    double s = source / 255.0, b = background / 255.0;
    s = s <= 0.04045 ? s / 12.92 : pow((s + 0.055) / 1.055, 2.4);
    b = b <= 0.04045 ? b / 12.92 : pow((b + 0.055) / 1.055, 2.4);
    double linear = (s * 128 + b * 127) / 255;
    return (unsigned)lround(
        255 * (linear <= 0.0031308 ? 12.92 * linear : 1.055 * pow(linear, 1.0 / 2.4) - 0.055));
}
static void inspect_image(struct server_surface *view, struct wl_shm_buffer *buffer)
{
    unsigned index = (unsigned)(view - views);
    uint32_t width = (uint32_t)wl_shm_buffer_get_width(buffer);
    uint32_t height = (uint32_t)wl_shm_buffer_get_height(buffer);
    size_t stride = (size_t)wl_shm_buffer_get_stride(buffer);
    const uint8_t *data = wl_shm_buffer_get_data(buffer);
    bool opaque = !strcmp(view->output->name, "A");
    uint32_t x = (opaque ? 24u : 16u) * width / (uint32_t)view->viewport_width;
    uint32_t y = 15 * height / (uint32_t)view->viewport_height;
    uint32_t sample, edge;
    memcpy(&sample, data + y * stride + x * 4, 4);
    memcpy(&edge,
           data + y * stride + ((mpd_art ? 2u : 40u) * width / (uint32_t)view->viewport_width) * 4,
           4);
    buffer_width[index] = width;
    uint32_t background = mpd_example ? 0xff161a22 : 0xff203040;
    CHECK(edge == background);
    if (sample == background) {
        CHECK(!image_seen[index]);
        return;
    }
    if (mpd_art)
        CHECK(sample == 0xff1987cf);
    else if (opaque)
        CHECK(sample == 0xff010203);
    else {
        CHECK((sample >> 24) == 255);
        const unsigned src[] = {20, 0, 255}, bg[] = {64, 48, 32};
        for (unsigned i = 0; i < 3; ++i) {
            int channel = (int)((sample >> (i * 8)) & 255);
            CHECK(abs(channel - (int)blended(src[i], bg[i])) <= 2);
        }
    }
    image_seen[index] = true;
    if (opaque && !mpd_reload)
        hold_output = "A";
}
static void pixels(struct server_surface *view, struct wl_shm_buffer *buffer)
{
    const uint8_t *data = wl_shm_buffer_get_data(buffer);
    size_t n = (size_t)wl_shm_buffer_get_stride(buffer) * (size_t)wl_shm_buffer_get_height(buffer);
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < n; ++i)
        hash = (hash ^ data[i]) * UINT64_C(1099511628211);
    hashes[view - views] = hash;
    if (scale_mode)
        scale_pixels(view, buffer);
    else if (image_mode)
        inspect_image(view, buffer);
}
static void fixture(int fd, const char *text)
{
    size_t n = strlen(text);
    CHECK(pwrite(fd, text, n, 0) == (ssize_t)n && ftruncate(fd, (off_t)n) == 0);
}
static uint64_t precomputed_run_ref;
static void example_configuration(FILE *file)
{
    FILE *input = fopen(mpd_example, "re");
    CHECK(input && !fseek(input, 0, SEEK_END));
    long size = ftell(input);
    CHECK(size > 0 && (unsigned long)size < UINT32_MAX && !fseek(input, 0, SEEK_SET));
    char *kdl = malloc((size_t)size + 1);
    CHECK(kdl && fread(kdl, 1, (size_t)size, input) == (size_t)size && !fclose(input));
    kdl[size] = 0;
    struct gb_declarations *declarations;
    struct gb_schema_error error;
    int fd;
    CHECK(!gb_declarations_prepare_file(
              &fd, (struct gb_bytes){(const uint8_t *)kdl, (uint32_t)size}, 1u << 24, &error) &&
          !gb_declarations_map_trusted(&declarations, fd, 1u << 24) && !close(fd));
    const struct gb_decl_provider_plan *plan = gb_declarations_provider_plan(declarations, 0);
    CHECK(plan && plan->service_bytes <= (1u << 26));
    printf("shipped MPD TCP provider reserves %llu bytes\n",
           (unsigned long long)plan->service_bytes);
    gb_declarations_destroy(&declarations);
    const char endpoint[] = "host=localhost port=6600";
    char *at = strstr(kdl, endpoint);
    char *grant = strstr(kdl, "        mpd kind=stream");
    char *datetime = strstr(kdl, "provider datetime ");
    CHECK(at && grant && grant < at && datetime && at < datetime);
    char *body = strchr(datetime, '{');
    CHECK(body);
    *grant = 0;
    *at = 0;
    *body = 0;
    fprintf(file,
            "%s        password kind=snapshot { config path=password max_bytes=128 }\n"
            "        mpd kind=stream { config path=socket",
            kdl);
    CHECK(fputs(at + sizeof(endpoint) - 1, file) >= 0 && fputs("{\n", file) >= 0);
    uint64_t footprint = 0;
    CHECK(!gb_address_space_current(&footprint));
    if (footprint > (UINT64_C(256) << 20))
        CHECK(fprintf(file, "    limits address_space_bytes=\"%" PRIu64 "B\"\n",
                      footprint + (UINT64_C(512) << 20)) > 0);
    CHECK(fputs(body + 1, file) >= 0);
    free(kdl);
}
static void configuration(int fd, bool literal, const char *images)
{
    FILE *file = fdopen(fd, "w");
    CHECK(file);
    if (mpd_example) {
        example_configuration(file);
        CHECK(!fclose(file));
        return;
    }
    fputs("schema 1\n"
          "runtime renderer=skia-software-sdr\n"
          "theme font_size=14 foreground=\"#eaf0f8\" background=\"#203040\" { (array)font_family "
          "\"Noto Sans\" }\n",
          file);
    if (scale_mode) {
        scale_configuration(file);
        CHECK(!fclose(file));
        return;
    }
    if (images) {
        if (mpd_art)
            fputs("provider music module=\"bundle:modules/mpd.wasm\" {\n"
                  "    (array)imports bar.monotonic_ns\n"
                  "    config partition=room artwork_chunk=64\n"
                  "    limits memory_pages=1024 pending_events=1\n"
                  "    grants {\n"
                  "        mpd kind=stream { config path=socket connections=3 }\n"
                  "        password kind=snapshot { config path=password max_bytes=128 }\n"
                  "        schedule kind=timer\n"
                  "        artwork kind=image-decode { config allocation_bytes=\"1MiB\" "
                  "worker_bytes=\"4MiB\" files=8 chunk_bytes=17 }\n"
                  "    }\n"
                  "}\n",
                  file);
        else
            fprintf(file,
                    "provider icons module=\"%s\" scope=global start=on-demand {\n"
                    "    limits memory_pages=32 pending_events=1 input_bytes=\"1KiB\" "
                    "output_bytes=\"512B\"\n"
                    "    grants { pixels kind=image-decode { config allocation_bytes=\"1MiB\" "
                    "worker_bytes=\"1MiB\" files=4 chunk_bytes=17 } }\n"
                    "}\n",
                    images);
        fputs("provider memory module=\"bundle:modules/memory.wasm\" start=on-demand {\n"
              "    (array)imports bar.monotonic_ns\n"
              "    config interval=\"40ms\"\n"
              "    grants {\n"
              "        stats kind=snapshot { config path=memory max_bytes=1024 }\n"
              "        schedule kind=timer\n"
              "    }\n"
              "}\n",
              file);
        for (unsigned i = 0; i < 2; ++i)
            fprintf(file,
                    "view \"%s\" layout=row {\n"
                    "    style align=center gap=8 { padding 0 12 }\n"
                    "    image {\n"
                    "        source provider=\"%s\" table=\"%s\" row=%u\n"
                    "        config column=\"%s\" representation=%u\n"
                    "        style width=%u height=16\n"
                    "    }\n"
                    "    text format=\"{used}\" { source provider=memory table=summary }\n"
                    "}\n",
                    i ? "square" : "wide", mpd_art ? "music" : "icons",
                    mpd_art ? "song" : "image_probe", mpd_art ? 0u : 1u,
                    mpd_art ? "artwork" : "image", mpd_art ? 0u : i,
                    mpd_art ? (i ? 24u : 12u) : 32u);
        fputs("output view=wide height=31 exclusive_zone=height\n"
              "output view=square { match name=A }\n",
              file);
        CHECK(!fclose(file));
        return;
    }
    if (!literal) {
        const char *names[] = {"cpu", "memory"};
        for (unsigned i = 0; i < 2; ++i)
            fprintf(
                file,
                "provider \"%s\" module=\"bundle:modules/%s.wasm\" scope=\"%s\" start=on-demand {\n"
                "    (array)imports bar.monotonic_ns\n"
                "    config interval=\"40ms\"\n"
                "    limits memory_pages=64 output_bytes=\"64KiB\" model_bytes=\"1MiB\"\n"
                "    grants {\n"
                "        stats kind=snapshot { config path=\"%s\" max_bytes=1024 }\n"
                "        schedule kind=timer\n"
                "    }\n"
                "}\n",
                names[i], names[i], i ? "output" : "global", names[i]);
    }
    fputs("view main layout=row {\n"
          "    style gap=12 align=center { padding 0 12 }\n",
          file);
    if (literal)
        fputs("text \"CPU —\"\n"
              "text \"Memory 4.0 MiB / 8.0 MiB\"\n",
              file);
    else
        fputs("text {\n"
              "    source provider=cpu table=cpu row=0\n"
              "    parts {\n"
              "        - text=\"CPU \"\n"
              "        - column=busy format=percent precision=0 fallback=\"—\"\n"
              "    }\n"
              "}\n"
              "text {\n"
              "    source provider=memory table=summary row=0\n"
              "    parts {\n"
              "        - text=\"Memory \"\n"
              "        - column=used format=iec fallback=\"—\"\n"
              "        - text=\" / \"\n"
              "        - column=total format=iec fallback=\"—\"\n"
              "        - stale=\" !\"\n"
              "    }\n"
              "}\n",
              file);
    fputs("}\n"
          "view secondary layout=column { style { padding 0 12 }; text Monitor\n",
          file);
    if (literal)
        fputs("text \"Second 8.0 MiB\"\n}\n", file);
    else
        fputs("text {\n"
              "    source provider=memory table=summary row=0\n"
              "    parts {\n"
              "        - text=\"Second \"\n"
              "        - column=total format=iec fallback=\"8.0 MiB\"\n"
              "    }\n"
              "}\n"
              "}\n",
              file);
    fputs("output view=main height=31 exclusive_zone=height\n"
          "output bar=secondary view=secondary height=27 edge=bottom\n"
          "output {\n"
          "    match name=B\n"
          "    style font_size=16\n"
          "}\n"
          "output height=29 {\n"
          "    match description=\"Changed panel\"\n"
          "    style font_size=18\n"
          "}\n",
          file);
    CHECK(fclose(file) == 0);
}
static unsigned find_view(const char *name, int32_t height, unsigned first)
{
    for (unsigned i = first; i < view_count; ++i)
        if (views[i].output && !strcmp(views[i].output->name, name) && views[i].height == height)
            return i;
    return UINT32_MAX;
}
static unsigned mpd_connections(int root, pid_t bar)
{
    int fd = openat(root, "mpd.log", O_RDONLY | O_CLOEXEC);
    FILE *log = fd >= 0 ? fdopen(fd, "r") : nullptr;
    CHECK(log);
    unsigned count = 0;
    char line[1024];
    char prefix[64];
    CHECK(snprintf(prefix, sizeof(prefix), "client: [pid=%jd ", (intmax_t)bar) > 0);
    while (fgets(line, sizeof(line), log))
        count += strstr(line, prefix) && strstr(line, "] client connected");
    CHECK(!ferror(log) && !fclose(log));
    return count;
}
struct mpd_reload_state {
    uint64_t before[2];
    unsigned connections;
};
static bool mpd_reload_step(unsigned *stage, struct mpd_reload_state *s, struct mpd_daemon *daemon,
                            int root, pid_t bar)
{
    unsigned first = *stage ? 2 : 0;
    unsigned a = find_view("A", 32, first), b = find_view("B", 32, first);
    if (a >= 8 || b >= 8 || !image_seen[a] || !image_seen[b])
        return false;
    if (!*stage) {
        s->connections = mpd_connections(root, bar);
        CHECK(s->connections == 3); /* Query, idle and artwork connections from this bar. */
        int fd = openat(root, "bar.kdl", O_WRONLY | O_APPEND | O_CLOEXEC);
        CHECK(fd >= 0 && dprintf(fd, "view library type=text text=Music\n") > 0 && !close(fd) &&
              !kill(bar, SIGHUP));
        *stage = 1;
    } else if (*stage == 1) {
        CHECK(mpd_connections(root, bar) == s->connections);
        s->before[0] = hashes[a];
        s->before[1] = hashes[b];
        mpd_request(daemon, "setvol 39\n");
        mpd_request(daemon, "status\n");
        CHECK(strstr(daemon->response, "volume: 39\n"));
        *stage = 2;
    } else if (hashes[a] != s->before[0] && hashes[b] != s->before[1]) {
        unsigned after = mpd_connections(root, bar);
        CHECK(after == s->connections);
        printf("MPD accepted %u bar connections before reload and %u in total after the mixer "
               "update. Both replacement outputs changed.\n",
               s->connections, after);
        *stage = 4;
        return true;
    }
    return false;
}
#include "configure_run.h"
static uint64_t run_test_entry(int argc, char **argv)
{
    if (argc == 4) {
        static const char *const cases[] = {"--configure-wait",      "--configure-hotplug",
                                            "--configure-supersede", "--configure-stop",
                                            "--configure-retime",    "--configure-policy"};
        for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); ++i)
            if (!strcmp(argv[3], cases[i]))
                configure_case = (enum configure_case)(i + 1);
    }
    mpd_reload = argc == 6 && !strcmp(argv[3], "--mpd-reload");
    mpd_example =
        argc == 6 && (!strcmp(argv[3], "--mpd-example") || mpd_reload) ? argv[5] : nullptr;
    scale_pressure = argc == 4 && !strcmp(argv[3], "--scale-pressure");
    scale_mode = scale_pressure || (argc == 4 && !strcmp(argv[3], "--scale-policy"));
    mpd_art = mpd_example || (argc == 5 && !strcmp(argv[3], "--mpd-art"));
    image_mode = mpd_art || (argc == 5 && !strcmp(argv[3], "--images"));
    CHECK(configure_case || scale_mode || image_mode || argc == 3 ||
          (argc == 4 && (!strcmp(argv[3], "--reference") || !strcmp(argv[3], "--early-stop"))));
    bool literal = argc == 4 && !strcmp(argv[3], "--reference");
    bool early = argc == 4 && !strcmp(argv[3], "--early-stop");
    uint64_t expected =
        literal || early || image_mode || scale_mode || configure_case ? 0 : precomputed_run_ref;
    char path[] = "/tmp/gaybar-run-XXXXXX";
    CHECK(mkdtemp(path) != nullptr);
    int root = open(path, O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0);
    struct mpd_daemon daemon = {};
    if (mpd_art) {
        static const uint8_t solid[] = {
            137, 80,  78, 71,  13,  10, 26,  10,  0,  0,  0,  13, 73,  72, 68, 82, 0,   0,  0,
            3,   0,   0,  0,   2,   8,  2,   0,   0,  0,  18, 22, 241, 77, 0,  0,  0,   16, 73,
            68,  65,  84, 120, 156, 99, 144, 108, 63, 15, 65, 12, 112, 22, 0,  81, 212, 8,  155,
            155, 208, 42, 140, 0,   0,  0,   0,   73, 69, 78, 68, 174, 66, 96, 130};
        mpd_music(root, solid, sizeof(solid));
        daemon = mpd_start(root, path, argv[4], true, mpd_reload);
        if (mpd_example) {
            mpd_request(&daemon, "stop\n");
            mpd_request(&daemon, "partition \"default\"\n");
            mpd_request(&daemon, "moveoutput \"controls\"\n");
            mpd_request(&daemon, "add \"fixture.wav\"\n");
            mpd_request(&daemon, "play\n");
            if (mpd_reload)
                mpd_request(&daemon, "pause 1\n");
        }
    }
    int cpu = openat(root, "cpu", O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    int memory = openat(root, "memory", O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    int config = openat(root, "bar.kdl", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    CHECK(cpu >= 0 && memory >= 0 && config >= 0);
    fixture(cpu, "cpu 10 0 0 90 0 0 0 0 0 0\n");
    fixture(memory, "MemTotal: 8192 kB\nMemAvailable: 4096 kB\n");
    char *image_module = mpd_art      ? strdup("bundle:modules/mpd.wasm")
                         : image_mode ? realpath(argv[4], nullptr)
                                      : nullptr;
    CHECK(!image_mode || image_module);
    if (configure_case)
        handshake_document(config, 0);
    else
        configuration(config, literal, image_module);
    free(image_module);
    char *config_path = nullptr, *font_path = nullptr;
    CHECK(asprintf(&config_path, "%s/bar.kdl", path) > 0 &&
          asprintf(&font_path, "%s/fonts.conf", path) > 0);
    prepare_isolated_run_env(root, path, argv[2], font_path);
    automatic_server = true;
    expected_namespace = "gaybar";
    if (mpd_example)
        expected_background = 0xff161a22;
    hold_output = literal || image_mode || configure_case ? nullptr : "A";
    if (configure_case)
        defer_initial_configure = hold_configure;
    inspect_pixels = configure_case == CONFIGURE_HOTPLUG ? handshake_pixels : pixels;
    server = wl_display_create();
    CHECK(server && wl_display_init_shm(server) == 0);
    CHECK(test_color_global());
    struct wl_protocol_logger *logger = wl_display_add_protocol_logger(
        server, configure_case == CONFIGURE_HOTPLUG ? handshake_protocol : record_protocol,
        nullptr);
    CHECK(logger);
    CHECK(wl_global_create(server, &wl_compositor_interface, 6, nullptr, bind_compositor));
    CHECK(wl_global_create(server, &zwlr_layer_shell_v1_interface, 5, nullptr, bind_layer));
    CHECK(wl_global_create(server, &wp_viewporter_interface, 1, nullptr, bind_viewporter));
    CHECK(wl_global_create(server, &wp_fractional_scale_manager_v1_interface, 1, nullptr,
                           bind_fractional));
    struct input_seat seat = {.name = "artwork"};
    if (mpd_example)
        CHECK(wl_global_create(server, &wp_cursor_shape_manager_v1_interface, 2, nullptr,
                               input_bind_cursor) &&
              wl_global_create(server, &wl_seat_interface, 11, &seat, input_bind_seat));
    struct output_fixture a = {.name = "A"}, b = {.name = "B"}, replacement = {.name = "A"};
    if (configure_case == CONFIGURE_HOTPLUG)
        replacement.description = "Replacement panel";
    struct output_fixture extra[] = {{.name = "C"}, {.name = "D"}, {.name = "E"}, {.name = "F"}};
    if (scale_pressure)
        for (unsigned i = 0; i < 4; ++i)
            CHECK((extra[i].global =
                       wl_global_create(server, &wl_output_interface, 4, &extra[i], bind_output)));
    a.global = wl_global_create(server, &wl_output_interface, 4, &a, bind_output);
    b.global = wl_global_create(server, &wl_output_interface, 4, &b, bind_output);
    CHECK(a.global && b.global);
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    struct wl_client *client = wl_client_create(server, pair[1]);
    CHECK(client);
    client_alive = true;
    client_death.notify = client_destroyed;
    wl_client_add_destroy_listener(client, &client_death);
    CHECK(setenv("WAYLAND_SOCKET", "3", 1) == 0);
    posix_spawn_file_actions_t actions;
    CHECK(posix_spawn_file_actions_init(&actions) == 0 &&
          posix_spawn_file_actions_adddup2(&actions, pair[0], 3) == 0 &&
          posix_spawn_file_actions_adddup2(&actions, STDERR_FILENO, STDOUT_FILENO) == 0);
    if (scale_mode || configure_case) {
        scale_log = tmpfile();
        CHECK(scale_log &&
              !posix_spawn_file_actions_adddup2(&actions, fileno(scale_log), STDERR_FILENO));
    }
    char *args[] = {argv[1],
                    "run",
                    "--software-sdr",
                    config_path,
                    scale_mode ? "--arena-bytes" : nullptr,
                    scale_pressure ? "147456" : "280000",
                    nullptr};
    pid_t pid;
    CHECK(posix_spawn(&pid, argv[1], &actions, nullptr, args, environ) == 0 &&
          posix_spawn_file_actions_destroy(&actions) == 0 && close(pair[0]) == 0);
    uint64_t end = test_now() + 45'000'000'000, quiet = 0, good = 0;
    unsigned stage = 0, baseline = 0, main_b = UINT32_MAX, main_a = UINT32_MAX;
    bool signalled = false;
    struct mpd_reload_state music = {};
    int status;
    for (;;) {
        CHECK(wl_event_loop_dispatch(wl_display_get_event_loop(server), 1) == 0);
        wl_display_flush_clients(server);
        if (early && view_count && !signalled) {
            CHECK(kill(pid, SIGTERM) == 0);
            signalled = true;
        }
        if (configure_case) {
            if (!signalled && handshake_step(root, pid, &stage, &a, &b, &replacement)) {
                CHECK(!kill(pid, SIGTERM));
                signalled = true;
            }
        } else if (scale_mode) {
            if (!signalled && scale_step(&a, &b, &stage)) {
                CHECK(!kill(pid, SIGTERM));
                signalled = true;
            }
        } else if (mpd_reload && !signalled) {
            if (mpd_reload_step(&stage, &music, &daemon, root, pid)) {
                CHECK(!kill(pid, SIGTERM));
                signalled = true;
            }
        } else if (image_mode && view_count >= 2 && !signalled) {
            main_a = find_view("A", mpd_example ? 32 : 31, 0);
            main_b = find_view("B", mpd_example ? 32 : 31, 0);
            CHECK(main_a < 8 && main_b < 8);
            struct server_surface *av = &views[main_a], *bv = &views[main_b];
            if (mpd_example && image_seen[main_a] && image_seen[main_b]) {
                CHECK(!kill(pid, SIGTERM));
                signalled = true;
                stage = 4;
            } else if (!stage && image_seen[main_a] && image_seen[main_b]) {
                CHECK(av->frame && buffer_width[main_b] == 802);
                baseline = av->commits;
                wp_fractional_scale_v1_send_preferred_scale(bv->fractional, 180);
                stage = 1;
            } else if (stage == 1 && buffer_width[main_b] == 962) {
                good = hashes[main_b];
                fixture(memory, "MemTotal: 8192 kB\nMemAvailable: 1024 kB\n");
                stage = 2;
            } else if (stage == 2 && hashes[main_b] != good) {
                CHECK(av->commits == baseline && av->frame && image_seen[main_b]);
                while (!wl_list_empty(&av->held))
                    release_oldest(av);
                wl_callback_send_done(av->frame, 7);
                wl_resource_destroy(av->frame);
                av->frame = nullptr;
                wl_global_destroy(a.global);
                a.global = nullptr;
                replacement.global =
                    wl_global_create(server, &wl_output_interface, 4, &replacement, bind_output);
                CHECK(replacement.global);
                stage = 3;
            } else if (stage == 3 && view_count == 3 && image_seen[2] && av->destroyed) {
                CHECK(views[2].output == &replacement && buffer_width[2] == 802 &&
                      !kill(pid, SIGTERM));
                signalled = true;
                stage = 4;
            }
        } else if (!image_mode && view_count >= 4 && !early) {
            if (main_b == UINT32_MAX) {
                main_b = find_view("B", 31, 0);
                main_a = find_view("A", 31, 0);
                CHECK(main_b != UINT32_MAX && main_a != UINT32_MAX);
            }
            struct server_surface *v = &views[main_b];
            bool complete = true;
            for (unsigned i = 0; i < 4; ++i)
                complete &= views[i].commits != 0;
            if (literal && complete && !signalled) {
                CHECK(kill(pid, SIGTERM) == 0);
                signalled = true;
            } else if (!literal && complete) {
                if (!stage && hashes[main_b] == expected) {
                    quiet = test_now();
                    baseline = v->commits;
                    stage = 1;
                } else if (stage == 1 && test_now() - quiet > 300'000'000) {
                    CHECK(v->commits == baseline);
                    fixture(memory, "MemTotal: 8192 kB\nMemAvailable: 1024 kB\n");
                    stage = 2;
                } else if (stage == 2 && hashes[main_b] != expected && v->commits > baseline) {
                    CHECK(views[main_a].commits == 1);
                    good = hashes[main_b];
                    baseline = v->commits;
                    quiet = test_now();
                    stage = 3;
                } else if (stage == 3 && test_now() - quiet > 300'000'000) {
                    CHECK(v->commits == baseline);
                    fixture(memory, "invalid meminfo\n");
                    stage = 4;
                } else if (stage == 4 && hashes[main_b] != good && v->commits > baseline) {
                    CHECK(v->commits == baseline + 1);
                    fixture(memory, "MemTotal: 8192 kB\nMemAvailable: 1024 kB\n");
                    stage = 5;
                } else if (stage == 5 && hashes[main_b] == good) {
                    CHECK(v->commits == baseline + 2);
                    fixture(cpu, "cpu 20 0 0 100 0 0 0 0 0 0\n");
                    stage = 6;
                } else if (stage == 6 && hashes[main_b] != good) {
                    good = hashes[main_b];
                    wl_global_destroy(a.global);
                    a.global = nullptr;
                    replacement.global = wl_global_create(server, &wl_output_interface, 4,
                                                          &replacement, bind_output);
                    CHECK(replacement.global);
                    stage = 7;
                } else if (stage == 7 && view_count == 6 && views[4].commits && views[5].commits) {
                    wl_output_send_description(b.resource, "Changed panel");
                    wl_output_send_done(b.resource);
                    stage = 8;
                } else if (stage == 8 && view_count == 7 && views[6].commits) {
                    CHECK(views[6].height == 29 && hashes[6] != good && v->destroyed);
                    for (unsigned i = 0; i < view_count; ++i)
                        if (views[i].height == 27)
                            CHECK(views[i].commits == 1);
                    CHECK(kill(pid, SIGTERM) == 0);
                    signalled = true;
                    stage = 9;
                }
            }
        }
        pid_t exited = waitpid(pid, &status, WNOHANG);
        CHECK(exited == 0 || exited == pid);
        if (exited)
            break;
        if (test_now() >= end) {
            fprintf(stderr,
                    "run test timeout: stage=%u views=%u main=%u hash=%016" PRIx64
                    " expected=%016" PRIx64 "\n",
                    stage, view_count, main_b, main_b < 8 ? hashes[main_b] : 0, expected);
            CHECK(kill(pid, SIGKILL) == 0 && waitpid(pid, nullptr, 0) == pid);
            CHECK(false);
        }
    }
    if (scale_log) {
        CHECK(!fseek(scale_log, 0, SEEK_SET));
        char line[512];
        bool rejected = false, published = false;
        while (fgets(line, sizeof(line), scale_log)) {
            fputs(line, stderr);
            if (configure_case)
                handshake_log(line, config_path, &rejected, &published);
        }
        if (configure_case)
            CHECK(rejected ==
                      (configure_case == CONFIGURE_EXPIRE || configure_case == CONFIGURE_RETIME) &&
                  published == (configure_case != CONFIGURE_STOP));
        if (configure_case == CONFIGURE_POLICY)
            CHECK(handshake.policy_publications == 2);
        CHECK(!fclose(scale_log));
    }
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 128 + SIGTERM && signalled);
    if (configure_case) {
        unsigned roles = 6;
        if (configure_case == CONFIGURE_STOP || configure_case == CONFIGURE_POLICY)
            roles = 4;
        else if (configure_case == CONFIGURE_HOTPLUG)
            roles = 7;
        CHECK(view_count == roles);
    } else if (scale_mode) {
        CHECK(stage == (scale_pressure ? 3u : 10u) && view_count == (scale_pressure ? 6u : 2u));
    } else if (image_mode) {
        unsigned roles = mpd_example ? 2u : 3u;
        CHECK(stage == 4 && view_count == (mpd_reload ? 4u : roles));
    } else if (!early)
        CHECK((literal || stage == 9) && view_count == (literal ? 4u : 7u));
    for (unsigned i = 0; i < view_count; ++i)
        CHECK((early || configure_case || views[i].commits) && views[i].destroyed);
    wl_display_destroy_clients(server);
    wl_protocol_logger_destroy(logger);
    wl_display_destroy(server);
    if (mpd_art)
        mpd_stop(&daemon);
    CHECK(close(cpu) == 0 && close(memory) == 0 && close(root) == 0);
    rm_tree_path(path);
    free(config_path);
    free(font_path);
    if (configure_case)
        puts("layer-shell configure lifecycle and cleanup passed");
    else if (scale_pressure)
        puts("six outputs: pinned range preserved, five exact victims released across bounded "
             "turns, waiting view presented");
    else if (scale_mode)
        puts("configured density: exact custom raster and crop, same surfaces on selector changes, "
             "independent frame and release credit, pressure recovery and viewport reuse passed");
    else if (mpd_example)
        puts("shipped MPD example: original resource plan admitted, cover presented on both "
             "outputs");
    else if (mpd_art)
        puts("private MPD cover presented on two independent Wayland outputs, including blocked "
             "frame, scale change and replacement");
    else if (image_mode)
        puts("configured image Wayland run passed with a real AOT provider, distinct image "
             "representations, fractional scales, alpha oracle, blocked output and replacement");
    else if (literal)
        return hashes[main_b];
    else if (early)
        puts("configured bars: shutdown during initial provider/scene admission drains all "
             "process, encoder and compositor leases");
    else
        puts("configured bars: real WAMR global CPU/output-scoped memory, known reference pixels, "
             "unchanged-data idling, stale/recovery, independent output credit, multiple bars "
             "sharing output providers, hotplug and selector changes passed");
    return 0;
}

extern char **environ;

static uint64_t dt_hashes[8];
static void dt_pixels(struct server_surface *view, struct wl_shm_buffer *buffer)
{
    const uint8_t *bytes = wl_shm_buffer_get_data(buffer);
    size_t size =
        (size_t)wl_shm_buffer_get_stride(buffer) * (size_t)wl_shm_buffer_get_height(buffer);
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < size; ++i)
        hash = (hash ^ bytes[i]) * UINT64_C(1099511628211);
    dt_hashes[view - views] = hash;
}
static uint64_t precomputed_dt_ref;
static unsigned dt_find_view(const char *output, int32_t height)
{
    for (unsigned i = 0; i < view_count; ++i)
        if (views[i].output && !strcmp(views[i].output->name, output) && views[i].height == height)
            return i;
    return UINT32_MAX;
}
static uint64_t datetime_run_entry(int argc, char **argv)
{
    bool color_isolation = argc == 4 && !strcmp(argv[3], "--color-isolation");
    CHECK(color_isolation || argc == 3 ||
          (argc == 4 && (!strcmp(argv[3], "--reference") || !strcmp(argv[3], "--interval"))));
    bool literal = color_isolation || (argc == 4 && !strcmp(argv[3], "--reference"));
    bool interval = argc == 4 && !strcmp(argv[3], "--interval");
    uint64_t expected = literal ? 0 : precomputed_dt_ref;
    char path[] = "/tmp/gaybar-datetime-run-XXXXXX";
    CHECK(mkdtemp(path) != nullptr);
    int root = open(path, O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0);
    int fd = openat(root, "bar.kdl", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    FILE *config = fdopen(fd, "w");
    CHECK(config);
    uint64_t footprint;
    CHECK(!gb_address_space_current(&footprint));
    fputs("schema 1\n"
          "runtime renderer=skia-software-sdr\n"
          "theme font_size=14 foreground=\"#eaf0f8\" background=\"#203040\" { (array)font_family "
          "\"Noto Sans\" }\n",
          config);
    if (!literal) {
        fprintf(config,
                "provider clock module=\"bundle:modules/datetime.wasm\" scope=global "
                "start=on-demand {\n"
                "    (array)imports bar.calendar\n"
                "    limits memory_pages=128 output_bytes=\"64KiB\" address_space_bytes=\"%" PRIu64
                "B\"\n"
                "    grants {\n"
                "        time kind=clock { config allocation_bytes=\"4KiB\" }\n"
                "        changes kind=clock { config allocation_bytes=\"4KiB\" }\n"
                "        %s\n"
                "    }\n"
                "    config work=1 { %s\n\n"
                "        formats {\n"
                "            fast pattern=ss.S locale=en-US zone=UTC text_bytes=64\n"
                "            stable pattern=\"'steady'\" locale=en-US zone=UTC text_bytes=64\n"
                "        }\n"
                "    }\n"
                "}\n",
                footprint + (UINT64_C(512) << 20),
                interval ? ""
                         : "frames kind=frame { config allocation_bytes=\"64KiB\" max_bytes="
                           "\"4KiB\" }\n",
                interval ? "sampling interval\nminimum_interval \"25ms\"" : "sampling frame");
    }
    fputs("view stable type=text { style { padding 0 12 }\n", config);
    if (literal)
        fputs("text steady }\n", config);
    else
        fputs("source provider=clock table=stable row=0\n"
              "format \"{text}\" }\n"
              "view fast type=text format=\"{text}\" {\n"
              "    style { padding 0 12 }\n"
              "    source provider=clock table=fast row=0\n"
              "}\n"
              "output view=fast height=31 exclusive_zone=height\n",
              config);
    fprintf(config, "output bar=stable view=stable height=27 edge=bottom%s\n",
            color_isolation ? " color_policy=sdr-managed" : "");
    if (color_isolation)
        fputs("output bar=stable color_policy=compositor-default { match name=B }\n", config);
    CHECK(!fclose(config));
    char *config_path = nullptr, *font_path = nullptr;
    CHECK(asprintf(&config_path, "%s/bar.kdl", path) > 0 &&
          asprintf(&font_path, "%s/fonts.conf", path) > 0);
    prepare_isolated_run_env(root, path, argv[2], font_path);
    automatic_server = true;
    expected_namespace = "gaybar";
    hold_output = literal ? nullptr : "A";
    inspect_pixels = dt_pixels;
    server = wl_display_create();
    CHECK(server && !wl_display_init_shm(server));
    bool color_announced = !color_isolation;
    if (color_announced)
        CHECK(test_color_global());
    struct wl_protocol_logger *logger =
        wl_display_add_protocol_logger(server, record_protocol, nullptr);
    CHECK(logger &&
          wl_global_create(server, &wl_compositor_interface, 6, nullptr, bind_compositor) &&
          wl_global_create(server, &zwlr_layer_shell_v1_interface, 5, nullptr, bind_layer) &&
          wl_global_create(server, &wp_viewporter_interface, 1, nullptr, bind_viewporter) &&
          wl_global_create(server, &wp_fractional_scale_manager_v1_interface, 1, nullptr,
                           bind_fractional));
    struct output_fixture a = {.name = "A"}, b = {.name = "B"};
    a.global = wl_global_create(server, &wl_output_interface, 4, &a, bind_output);
    b.global = wl_global_create(server, &wl_output_interface, 4, &b, bind_output);
    CHECK(a.global && b.global);
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
    struct wl_client *connection = wl_client_create(server, pair[1]);
    CHECK(connection);
    client_alive = true;
    client_death.notify = client_destroyed;
    wl_client_add_destroy_listener(connection, &client_death);
    CHECK(!setenv("WAYLAND_SOCKET", "3", 1));
    posix_spawn_file_actions_t actions;
    CHECK(!posix_spawn_file_actions_init(&actions) &&
          !posix_spawn_file_actions_adddup2(&actions, pair[0], 3) &&
          !posix_spawn_file_actions_adddup2(&actions, STDERR_FILENO, STDOUT_FILENO));
    char *args[] = {argv[1], "run", "--software-sdr", config_path, nullptr};
    pid_t pid;
    CHECK(!posix_spawn(&pid, argv[1], &actions, nullptr, args, environ) &&
          !posix_spawn_file_actions_destroy(&actions) && !close(pair[0]));
    uint64_t end = test_now() + 30'000'000'000, last = 0;
    unsigned changes = 0, stable_commits = 0, stable = UINT32_MAX;
    bool signalled = false;
    int status;
    for (;;) {
        CHECK(!wl_event_loop_dispatch(wl_display_get_event_loop(server), 1));
        wl_display_flush_clients(server);
        if (!color_announced && view_count == 1 && views[0].commits) {
            CHECK(views[0].output && !strcmp(views[0].output->name, "B") &&
                  !views[0].color_committed && test_color_global());
            color_announced = true;
        }
        if (view_count == (literal ? 2u : 4u) && !signalled) {
            stable = dt_find_view("B", 27);
            CHECK(stable != UINT32_MAX);
            bool all_committed = true;
            for (unsigned i = 0; i < view_count; ++i)
                all_committed &= views[i].commits != 0;
            if (literal && all_committed) {
                CHECK(!kill(pid, SIGTERM));
                signalled = true;
            } else if (!literal && dt_hashes[stable] == expected) {
                unsigned fast = dt_find_view("B", 31), held = dt_find_view("A", 31);
                CHECK(fast != UINT32_MAX && held != UINT32_MAX);
                if (!stable_commits)
                    stable_commits = views[stable].commits;
                CHECK(views[stable].commits == stable_commits && views[held].commits <= 1);
                if (views[fast].commits && dt_hashes[fast] != last) {
                    last = dt_hashes[fast];
                    ++changes;
                }
                if (changes >= 4 && views[held].commits) {
                    CHECK(!kill(pid, SIGTERM));
                    signalled = true;
                }
            }
        }
        pid_t exited = waitpid(pid, &status, WNOHANG);
        CHECK(exited == 0 || exited == pid);
        if (exited)
            break;
        if (test_now() >= end) {
            fprintf(stderr, "datetime render timeout: views=%u changes=%u stable=%u\n", view_count,
                    changes, stable_commits);
            CHECK(!kill(pid, SIGKILL) && waitpid(pid, nullptr, 0) == pid);
            CHECK(false);
        }
    }
    CHECK(signalled && WIFEXITED(status) && WEXITSTATUS(status) == 128 + SIGTERM);
    if (color_isolation)
        CHECK(color_announced && color_test.applied == 1 && view_count == 2);
    while (client_alive) {
        CHECK(test_now() < end && !wl_event_loop_dispatch(wl_display_get_event_loop(server), 1));
    }
    for (unsigned i = 0; i < view_count; ++i)
        CHECK(views[i].commits && views[i].destroyed);
    wl_display_destroy_clients(server);
    wl_protocol_logger_destroy(logger);
    wl_display_destroy(server);
    CHECK(!close(root));
    rm_tree_path(path);
    free(config_path);
    free(font_path);
    if (literal)
        return dt_hashes[stable];
    else
        puts("datetime Wayland: real configured WAMR/ICU/Fontations pipeline, reference pixels, "
             "independent blocked output, changing fractional text and unchanged-table idling "
             "passed");
    return 0;
}

extern char **environ;

static uint64_t frm_hashes[8];
static void frm_pixels(struct server_surface *v, struct wl_shm_buffer *buffer)
{
    const uint8_t *bytes = wl_shm_buffer_get_data(buffer);
    size_t size =
        (size_t)wl_shm_buffer_get_stride(buffer) * (size_t)wl_shm_buffer_get_height(buffer);
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < size; ++i)
        hash = (hash ^ bytes[i]) * UINT64_C(1099511628211);
    frm_hashes[v - views] = hash;
}
static unsigned frm_output_view(const char *name)
{
    for (unsigned i = 0; i < view_count; ++i)
        if (views[i].output && !strcmp(views[i].output->name, name))
            return i;
    return UINT32_MAX;
}
static void frm_finish_hint(struct server_surface *v)
{
    CHECK(v->frame);
    wl_callback_send_done(v->frame, 7);
    wl_resource_destroy(v->frame);
    v->frame = nullptr;
}
static void frame_run_entry(int argc, char **argv)
{
    CHECK(argc == 4);
    char path[] = "/tmp/gaybar-frame-run-XXXXXX";
    CHECK(mkdtemp(path) != nullptr);
    int root = open(path, O_DIRECTORY | O_CLOEXEC);
    char *module = realpath(argv[3], nullptr);
    CHECK(root >= 0 && module);
    int fd = openat(root, "bar.kdl", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    CHECK(fd >= 0 &&
          dprintf(fd,
                  "schema 1\n"
                  "runtime renderer=skia-software-sdr\n"
                  "theme font_size=14 foreground=\"#eaf0f8\" background=\"#203040\" { "
                  "(array)font_family \"Noto Sans\" }\n"
                  "provider p module=\"%s\" start=on-demand {\n"
                  "    limits pending_events=1 input_bytes=\"8KiB\" output_bytes=\"8KiB\"\n"
                  "    grants { frames kind=frame { config allocation_bytes=\"64KiB\" "
                  "max_bytes=\"4KiB\" } }\n"
                  "}\n"
                  "view alpha type=text format=\"{value}\" {\n"
                  "    style { padding 0 12 }\n"
                  "    source provider=p table=alpha row=0\n"
                  "}\n"
                  "view zulu type=text format=\"{value}\" {\n"
                  "    style { padding 0 12 }\n"
                  "    source provider=p table=zulu row=0\n"
                  "}\n"
                  "output view=zulu height=31 exclusive_zone=height\n"
                  "output view=alpha { match name=B }\n",
                  module) > 0 &&
          !close(fd));
    free(module);
    char *config_path, *font_path;
    CHECK(asprintf(&config_path, "%s/bar.kdl", path) > 0 &&
          asprintf(&font_path, "%s/fonts.conf", path) > 0);
    prepare_isolated_run_env(root, path, argv[2], font_path);
    automatic_server = true;
    hold_output = "A";
    expected_namespace = "gaybar";
    inspect_pixels = frm_pixels;
    server = wl_display_create();
    CHECK(server && !wl_display_init_shm(server));
    CHECK(test_color_global());
    struct wl_protocol_logger *logger =
        wl_display_add_protocol_logger(server, record_protocol, nullptr);
    CHECK(logger &&
          wl_global_create(server, &wl_compositor_interface, 6, nullptr, bind_compositor) &&
          wl_global_create(server, &zwlr_layer_shell_v1_interface, 5, nullptr, bind_layer) &&
          wl_global_create(server, &wp_viewporter_interface, 1, nullptr, bind_viewporter) &&
          wl_global_create(server, &wp_fractional_scale_manager_v1_interface, 1, nullptr,
                           bind_fractional));
    struct output_fixture a = {.name = "A"}, b = {.name = "B"};
    a.global = wl_global_create(server, &wl_output_interface, 4, &a, bind_output);
    b.global = wl_global_create(server, &wl_output_interface, 4, &b, bind_output);
    CHECK(a.global && b.global);
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
    struct wl_client *connection = wl_client_create(server, pair[1]);
    CHECK(connection && !setenv("WAYLAND_SOCKET", "3", 1));
    client_alive = true;
    client_death.notify = client_destroyed;
    wl_client_add_destroy_listener(connection, &client_death);
    posix_spawn_file_actions_t actions;
    CHECK(!posix_spawn_file_actions_init(&actions) &&
          !posix_spawn_file_actions_adddup2(&actions, pair[0], 3));
    char *args[] = {argv[1], "run", "--software-sdr", config_path, nullptr};
    pid_t pid;
    CHECK(!posix_spawn(&pid, argv[1], &actions, nullptr, args, environ) &&
          !posix_spawn_file_actions_destroy(&actions) && !close(pair[0]));
    uint64_t end = test_now() + 30'000'000'000, held_at = 0, held_hash = 0;
    unsigned phase = 0, held_commits = 0, held_empty = 0;
    bool signalled = false;
    int status;
    for (;;) {
        CHECK(!wl_event_loop_dispatch(wl_display_get_event_loop(server), 1));
        if (view_count == 2 && !signalled) {
            unsigned ai = frm_output_view("A"), bi = frm_output_view("B");
            CHECK(ai != UINT32_MAX && bi != UINT32_MAX);
            struct server_surface *av = &views[ai], *bv = &views[bi];
            CHECK(av->commits <= 1);
            if (!phase && bv->commits >= 3 && bv->empty_commits >= 2 && av->commits) {
                hold_output = "B";
                phase = 1;
            }
            if (phase == 1 && bv->frame) {
                held_at = test_now();
                held_commits = bv->commits;
                held_empty = bv->empty_commits;
                held_hash = frm_hashes[bi];
                phase = 2;
            }
            if (phase == 2) {
                while (!wl_list_empty(&bv->held))
                    release_oldest(bv); /* Releases do not stand in for a compositor hint. */
                CHECK(bv->commits == held_commits && bv->empty_commits == held_empty &&
                      frm_hashes[bi] == held_hash);
                if (test_now() - held_at >= 250'000'000) {
                    frm_finish_hint(bv);
                    hold_output = "A";
                    phase = 3;
                }
            } else if ((phase == 0 || phase == 3) && bv->frame)
                frm_finish_hint(bv); /* Includes callback-only renewal after an unchanged result. */
            if (phase == 3 && bv->commits >= held_commits + 2 && frm_hashes[bi] != held_hash) {
                CHECK(!kill(pid, SIGTERM));
                signalled = true;
            }
        }
        wl_display_flush_clients(server);
        pid_t exited = waitpid(pid, &status, WNOHANG);
        CHECK(!exited || exited == pid);
        if (exited)
            break;
        if (test_now() >= end) {
            fprintf(stderr, "frame run timeout: phase=%u views=%u\n", phase, view_count);
            for (unsigned i = 0; i < view_count; ++i)
                fprintf(stderr, "output %s commits=%u idle=%u hint=%u\n",
                        views[i].output ? views[i].output->name : "?", views[i].commits,
                        views[i].empty_commits, views[i].frame != nullptr);
            CHECK(!kill(pid, SIGKILL) && waitpid(pid, nullptr, 0) == pid);
            CHECK(false);
        }
    }
    CHECK(signalled && WIFEXITED(status) && WEXITSTATUS(status) == 128 + SIGTERM);
    for (unsigned i = 0; i < view_count; ++i)
        CHECK(views[i].commits && views[i].destroyed);
    wl_display_destroy_clients(server);
    wl_protocol_logger_destroy(logger);
    wl_display_destroy(server);
    CHECK(!close(root));
    rm_tree_path(path);
    free(config_path);
    free(font_path);
    puts("frame Wayland: actual AOT module and Fontations rendering, canonical table IDs, "
         "one-credit delivery, independent blocked monitor, unchanged-result idle hints, "
         "withheld callbacks despite buffer release, resume and teardown passed");
}

extern char **environ;
static bool inrun_visible, inrun_fixed_density;
static void inrun_inspect(struct server_surface *view, struct wl_shm_buffer *buffer)
{
    if (inrun_fixed_density) {
        CHECK(view->viewport_width == 641 && view->viewport_height == 31 &&
              wl_shm_buffer_get_width(buffer) == 792 && wl_shm_buffer_get_height(buffer) == 39);
    }
    const uint8_t *data = wl_shm_buffer_get_data(buffer);
    int width = wl_shm_buffer_get_width(buffer), height = wl_shm_buffer_get_height(buffer),
        stride = wl_shm_buffer_get_stride(buffer);
    /* Fractional right/bottom edges can blend the configured background with
     * the clear color. Readiness requires an interior glyph, not that edge. */
    for (int y = 2; y < height - 2; ++y)
        for (int x = 2; x < width - 2; ++x) {
            uint32_t pixel;
            memcpy(&pixel, data + (size_t)y * (size_t)stride + (size_t)x * 4, 4);
            if (pixel != UINT32_C(0xff203040))
                inrun_visible = true;
        }
}
static void button(struct input_seat *seat, uint32_t code, bool down)
{
    static uint32_t serial;
    ++serial;
    wl_pointer_send_button(seat->pointer, serial, serial, code, down ? 1u : 0u);
    wl_pointer_send_frame(seat->pointer);
}
static void dump(FILE *file)
{
    CHECK(fseek(file, 0, SEEK_SET) == 0);
    char bytes[4096];
    size_t n;
    while ((n = fread(bytes, 1, sizeof(bytes), file)))
        CHECK(fwrite(bytes, 1, n, stderr) == n);
}
#include "workspace_wayland.h"
/* The popup fixture uses keyboard entry and terminal capture from workspace_wayland. */
#include "popup_run.h"
static void input_run_entry(int argc, char **argv)
{
    CHECK(argc == 4 || argc == 5);
    inrun_fixed_density = argc == 5 && !strcmp(argv[4], "--fixed-density");
    bool mpd = argc == 5 && !inrun_fixed_density;
    char directory[] = "/tmp/gaybar-input-run-XXXXXX";
    CHECK(mkdtemp(directory) != nullptr);
    int root = open(directory, O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0);
    struct mpd_daemon daemon = {};
    if (mpd)
        daemon = mpd_start(root, directory, argv[4], false, false);
    char *config = nullptr, *fonts = nullptr, *module = realpath(argv[2], nullptr);
    CHECK(module && asprintf(&config, "%s/bar.kdl", directory) > 0 &&
          asprintf(&fonts, "%s/fonts.conf", directory) > 0);
    FILE *f = fopen(config, "we");
    CHECK(f && fprintf(f,
                       "schema 1\n"
                       "runtime renderer=skia-software-sdr\n"
                       "theme font_size=14 background=\"#203040\" foreground=\"#ffffff\" { "
                       "(array)font_family \"Noto Sans\" }\n"
                       "provider p module=\"%s\" start=on-demand {\n",
                       module) > 0);
    if (mpd)
        CHECK(fputs("(array)imports bar.monotonic_ns\n"
                    "config partition=room\n"
                    "grants {\n"
                    "    mpd kind=stream { config path=socket connections=2 }\n"
                    "    schedule kind=timer\n"
                    "    password kind=snapshot { config path=password max_bytes=128 }\n"
                    "}\n"
                    "}\nview main layout=row {\n"
                    "    style { padding 0 12 }\n"
                    "    actions {\n"
                    "        click provider=p action=volume {\n"
                    "            source provider=p table=player row=0\n"
                    "            args {\n"
                    "                session @cell=session\n"
                    "                connection @cell=connection\n"
                    "                value @cell=volume\n"
                    "            }\n"
                    "        }\n"
                    "        secondary-click provider=p action=volume {\n"
                    "            source provider=p table=player row=0\n"
                    "            args value=37 {\n"
                    "                session @cell=session\n"
                    "                connection @cell=connection\n"
                    "            }\n"
                    "        }\n"
                    "    }\n"
                    "    text {\n"
                    "        source provider=p table=player row=0\n"
                    "        parts { - column=volume fallback=\"\" }\n"
                    "    }\n"
                    "}\n",
                    f) >= 0);
    else
        CHECK(fputs("limits memory_pages=64 output_bytes=\"64KiB\" model_bytes=\"1MiB\"\n"
                    "}\nview main layout=row {\n"
                    "    style { padding 0 12 }\n"
                    "    actions {\n"
                    "        click provider=p action=check {\n"
                    "            source provider=p table=state row=0\n"
                    "            args {\n"
                    "                value @cell=value\n"
                    "                seat @event=seat\n"
                    "                x @event=x\n"
                    "            }\n"
                    "        }\n"
                    "        secondary-click provider=p action=set { args value=99 }\n"
                    "        middle-click provider=p action=set-silent { args value=41 }\n"
                    "        click:275 provider=p action=check-old {\n"
                    "            source provider=p table=state row=0\n"
                    "            args {\n"
                    "                value @cell=value\n"
                    "                seat @event=seat\n"
                    "                x @event=x\n"
                    "            }\n"
                    "        }\n"
                    "    }\n"
                    "    text {\n"
                    "        source provider=p table=state row=0\n"
                    "        parts { - column=count fallback=\"\" }\n"
                    "    }\n"
                    "}\n",
                    f) >= 0);
    CHECK(fputs("output view=main height=31", f) >= 0 &&
          (!inrun_fixed_density || fputs(" scale=1.234567", f) >= 0) && !fclose(f));
    prepare_isolated_run_env(root, directory, argv[3], fonts);
    automatic_server = true;
    expected_namespace = "gaybar";
    inspect_pixels = inrun_inspect;
    server = wl_display_create();
    CHECK(server && wl_display_init_shm(server) == 0);
    CHECK(test_color_global());
    struct wl_protocol_logger *logger =
        wl_display_add_protocol_logger(server, record_protocol, nullptr);
    CHECK(logger &&
          wl_global_create(server, &wl_compositor_interface, 6, nullptr, bind_compositor) &&
          wl_global_create(server, &zwlr_layer_shell_v1_interface, 5, nullptr, bind_layer) &&
          wl_global_create(server, &wp_viewporter_interface, 1, nullptr, bind_viewporter) &&
          wl_global_create(server, &wp_fractional_scale_manager_v1_interface, 1, nullptr,
                           bind_fractional) &&
          wl_global_create(server, &wp_cursor_shape_manager_v1_interface, 2, nullptr,
                           input_bind_cursor));
    struct output_fixture output = {.name = "A"};
    output.global = wl_global_create(server, &wl_output_interface, 4, &output, bind_output);
    struct input_seat seats[2] = {{.name = "first"}, {.name = "second"}};
    for (unsigned i = 0; i < 2; ++i)
        CHECK(wl_global_create(server, &wl_seat_interface, 11, &seats[i], input_bind_seat));
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    struct wl_client *client = wl_client_create(server, pair[1]);
    CHECK(client);
    client_alive = true;
    client_death.notify = client_destroyed;
    wl_client_add_destroy_listener(client, &client_death);
    CHECK(setenv("WAYLAND_SOCKET", "3", 1) == 0);
    FILE *capture = tmpfile(), *errors = tmpfile();
    CHECK(capture && errors && fcntl(fileno(capture), F_SETFD, FD_CLOEXEC) == 0 &&
          fcntl(fileno(errors), F_SETFD, FD_CLOEXEC) == 0);
    posix_spawn_file_actions_t actions;
    CHECK(posix_spawn_file_actions_init(&actions) == 0 &&
          posix_spawn_file_actions_adddup2(&actions, pair[0], 3) == 0 &&
          posix_spawn_file_actions_adddup2(&actions, fileno(capture), STDOUT_FILENO) == 0 &&
          posix_spawn_file_actions_adddup2(&actions, fileno(errors), STDERR_FILENO) == 0);
    char *args[] = {argv[1], "run", "--software-sdr", config, nullptr};
    pid_t pid;
    CHECK(posix_spawn(&pid, argv[1], &actions, nullptr, args, environ) == 0 &&
          posix_spawn_file_actions_destroy(&actions) == 0 && close(pair[0]) == 0);
    unsigned stage = 0, before = 0;
    bool stopped = false;
    int status;
    uint64_t deadline = test_now() + 45'000'000'000, quiet = 0;
    for (;;) {
        CHECK(wl_event_loop_dispatch(wl_display_get_event_loop(server), 1) == 0);
        wl_display_flush_clients(server);
        if (view_count && inrun_visible && seats[0].cursor && seats[1].cursor) {
            if (!stage) {
                for (unsigned i = 0; i < 2; ++i) {
                    wl_pointer_send_enter(seats[i].pointer, 0, views[0].resource, 10 * 256,
                                          10 * 256);
                    wl_pointer_send_frame(seats[i].pointer);
                }
                button(&seats[0], 272, true);
                button(&seats[1], 272, false); /* A different seat cannot complete this click. */
                before = views[0].commits;
                button(&seats[0], 273, true);
                button(&seats[0], 273, false);
                stage = 1;
            } else if (stage == 1 && views[0].commits > before) {
                before = views[0].commits;
                button(&seats[0], 272, false); /* Uses the newly committed model value. */
                quiet = test_now();
                stage = 2;
            } else if (stage == 2 && !mpd && views[0].commits > before) {
                before = views[0].commits;
                button(&seats[0], 272, true);
                button(&seats[0], 274, true);
                button(&seats[0], 274, false);
                quiet = test_now();
                stage = 6;
            } else if (stage == 6 && test_now() - quiet >= 300'000'000) {
                CHECK(views[0].commits == before); /* Model-only updates require no new pixels. */
                hold_output = "A";
                button(&seats[0], 272, false); /* Must capture the semantic-only value=41. */
                stage = 7;
            } else if (stage == 7 && views[0].commits > before) {
                CHECK(views[0].frame);
                before = views[0].commits;
                button(&seats[0], 273, true);
                button(&seats[0], 273, false); /* New value=99 cannot commit without credit. */
                quiet = test_now();
                stage = 8;
            } else if (stage == 8 && test_now() - quiet >= 300'000'000) {
                CHECK(views[0].commits == before && views[0].frame);
                button(&seats[0], 275, true);
                button(&seats[0], 275, false); /* Still captures committed value=41. */
                quiet = test_now();
                stage = 9;
            } else if (stage == 9 && test_now() - quiet >= 300'000'000) {
                CHECK(views[0].commits == before && views[0].frame);
                hold_output = nullptr;
                wl_callback_send_done(views[0].frame, 7);
                wl_resource_destroy(views[0].frame);
                views[0].frame = nullptr;
                while (!wl_list_empty(&views[0].held))
                    release_oldest(&views[0]);
                stage = 10;
            } else if (stage == 10 && views[0].commits > before) {
                before = views[0].commits;
                for (unsigned i = 0; i < 2; ++i) {
                    button(&seats[0], 272, true);
                    button(&seats[0], 272, false); /* Both capture newly committed value=99. */
                }
                quiet = test_now();
                stage = 11;
            } else if (stage == 11 && views[0].commits != before) {
                before = views[0].commits;
                quiet = test_now();
            } else if ((stage == 2 && mpd && test_now() - quiet >= 300'000'000) ||
                       (stage == 11 && test_now() - quiet >= 300'000'000)) {
                before = views[0].commits;
                button(&seats[0], 272, true);
                wl_seat_send_capabilities(seats[0].seat, 0);
                wl_seat_send_capabilities(seats[0].seat, WL_SEAT_CAPABILITY_POINTER);
                stage = 3;
            } else if (stage == 3 && seats[0].generations == 2 && seats[0].cursor) {
                wl_pointer_send_enter(seats[0].pointer, 0, views[0].resource, 10 * 256, 10 * 256);
                wl_pointer_send_frame(seats[0].pointer);
                button(&seats[0], 272, false); /* Old device generation's press was canceled. */
                quiet = test_now();
                stage = 4;
            } else if (stage == 4 && test_now() - quiet >= 300'000'000) {
                CHECK(views[0].commits == before);
                CHECK(kill(pid, SIGTERM) == 0);
                stopped = true;
                stage = 5;
            }
        }
        pid_t waited = waitpid(pid, &status, WNOHANG);
        CHECK(waited >= 0);
        if (waited)
            break;
        if (test_now() >= deadline) {
            dump(errors);
            CHECK(!kill(pid, SIGKILL) && waitpid(pid, nullptr, 0) == pid);
            CHECK(false);
        }
    }
    if (!stopped || !WIFEXITED(status) || WEXITSTATUS(status) != 128 + SIGTERM)
        dump(errors);
    CHECK(stopped && WIFEXITED(status) && WEXITSTATUS(status) == 128 + SIGTERM);
    CHECK(fseek(capture, 0, SEEK_SET) == 0);
    char summary[512];
    CHECK(fgets(summary, sizeof(summary), capture));
    unsigned long long surfaces, renders, commits, submitted, completed, failed;
    CHECK(
        sscanf(
            summary,
            "run: surfaces=%llu renders=%llu commits=%llu actions=%llu completed=%llu failed=%llu",
            &surfaces, &renders, &commits, &submitted, &completed, &failed) == 6);
    unsigned expected = mpd ? 2u : 8u;
    if (submitted != expected || completed != expected || failed)
        dump(errors);
    CHECK(surfaces == 1 && submitted == expected && completed == expected && !failed);
    if (mpd) {
        mpd_request(&daemon, "status\n");
        CHECK(strstr(daemon.response, "volume: 37\n"));
        mpd_stop(&daemon);
    }
    CHECK(fclose(capture) == 0 && fclose(errors) == 0);
    wl_display_destroy_clients(server);
    for (unsigned i = 0; i < 2; ++i)
        CHECK(!seats[i].seat && !seats[i].pointer && !seats[i].cursor && !seats[i].keyboard);
    wl_protocol_logger_destroy(logger);
    wl_display_destroy(server);
    CHECK(!close(root));
    rm_tree_path(directory);
    free(config);
    free(fonts);
    free(module);
    puts(mpd ? "configured MPD input: authenticated private partition, actual volume commands, "
               "release-time provenance/value, two-seat isolation and device cancellation passed"
             : "configured input: real Wayland and WAMR, typed model/coordinate arguments, "
               "release-time, semantic-only and held-frame snapshots, two-seat isolation, device "
               "cancellation "
               "and terminal "
               "result draining passed");
}

/* ---- Wave 2c E2E: Inline GSP2 + -ESTALE/-EPROTO Fallback, Atomic sp120 Regions & Zero-Memfd
 *      GB_INSPECT_SEMANTICS via In-Binary Mock Renderer ---- */
static int mock_recv_exact(void *buf, size_t len, int *out_fd)
{
    uint8_t *p = buf;
    bool got_fd = false;
    if (out_fd)
        *out_fd = -1;
    while (len) {
        struct iovec iov = {p, len};
        alignas(struct cmsghdr) uint8_t cbuf[CMSG_SPACE(sizeof(int) * 4)] = {};
        struct msghdr msg = {
            .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf)};
        ssize_t n;
        do {
            n = recvmsg(3, &msg, MSG_CMSG_CLOEXEC);
        } while (n < 0 && errno == EINTR);
        if (n <= 0)
            return n < 0 ? -errno : -ECONNRESET;
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
                size_t nfds = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                int fds[4];
                if (nfds > 4)
                    nfds = 4;
                memcpy(fds, CMSG_DATA(c), nfds * sizeof(int));
                for (size_t i = 0; i < nfds; ++i) {
                    if (out_fd && !got_fd) {
                        *out_fd = fds[i];
                        got_fd = true;
                    } else
                        (void)close(fds[i]);
                }
            }
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int mock_send_exact(const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len) {
        ssize_t n;
        do {
            n = send(3, p, len, MSG_NOSIGNAL);
        } while (n < 0 && errno == EINTR);
        if (n <= 0)
            return n < 0 ? -errno : -EIO;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int mock_send_reply_fd(struct gb_worker_header *hdr, const uint8_t *body, uint32_t len,
                              int fd)
{
    hdr->type = fd >= 0 ? GB_WORKER_RESOURCE : GB_WORKER_RESULT;
    hdr->status = 0;
    hdr->length = len;
    uint8_t enc[GB_WORKER_HEADER_BYTES];
    gb_worker_encode(enc, hdr);
    if (fd < 0) {
        int r = mock_send_exact(enc, sizeof(enc));
        return (!r && len) ? mock_send_exact(body, len) : r;
    }
    struct iovec iov = {enc, sizeof(enc)};
    alignas(struct cmsghdr) uint8_t cbuf[CMSG_SPACE(sizeof(fd))] = {};
    struct msghdr msg = {
        .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf)};
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(fd));
    memcpy(CMSG_DATA(c), &fd, sizeof(fd));
    ssize_t sent;
    do {
        sent = sendmsg(3, &msg, MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    if (sent <= 0 || (size_t)sent > sizeof(enc))
        return -EIO;
    int r =
        (size_t)sent < sizeof(enc) ? mock_send_exact(enc + sent, sizeof(enc) - (size_t)sent) : 0;
    return (!r && len) ? mock_send_exact(body, len) : r;
}

static int mock_send_reply(struct gb_worker_header *hdr, const uint8_t *body, uint32_t len)
{
    return mock_send_reply_fd(hdr, body, len, -1);
}

static int mock_build_hit_fd(struct gb_scene_image *simg, const struct gb_text_geometry *target,
                             uint64_t geom_id, int *out_fd)
{
    *out_fd = -1;
    struct gb_geometry_state *gs = nullptr;
    int r = gb_geometry_state_create(&gs, gb_scene_image_layout(simg), 1 << 22);
    if (r)
        return r;
    r = gb_geometry_begin(gs, nullptr, (double)target->width, (double)target->height,
                          target->scale);
    while (!r) {
        struct gb_geometry_query q;
        int gr = gb_geometry_progress(gs, 256, &q);
        if (gr < 0) {
            r = gr;
            break;
        }
        if (gr == 2)
            break;
        if (gr == 1) {
            struct gb_geometry_measurement m = {
                .content = {{120.0, 120.0, 120.0},
                            {(double)target->height, (double)target->height,
                             (double)target->height}},
                .baseline = {0.0, 12.0}};
            r = gb_geometry_answer(gs, &q, &m);
        }
    }
    struct gb_geometry_frame *gf = r ? nullptr : gb_geometry_snapshot(gs);
    gb_geometry_state_destroy(&gs);
    if (!gf)
        return r ? r : -EINVAL;
    struct gb_paint_source psrc = gb_scene_image_paint(simg);
    struct gb_paint_frame *pf = nullptr;
    r = gb_paint_prepare(gf, &psrc, target->identity, geom_id, 1 << 20, &pf, nullptr);
    gb_geometry_frame_release(gf);
    if (r)
        return r;
    r = gb_hit_image_prepare(out_fd, pf, geom_id, GB_HIT_ORDERED, 1 << 22);
    gb_paint_frame_release(pf);
    return r;
}

static int proxy_recv_exact(int sock, void *buf, size_t len, int *out_fd)
{
    uint8_t *p = buf;
    bool got_fd = false;
    if (out_fd)
        *out_fd = -1;
    while (len) {
        struct iovec iov = {p, len};
        alignas(struct cmsghdr) uint8_t cbuf[CMSG_SPACE(sizeof(int) * 4)] = {};
        struct msghdr msg = {
            .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf)};
        ssize_t n;
        do {
            n = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) {
            if (out_fd && *out_fd >= 0) {
                (void)close(*out_fd);
                *out_fd = -1;
            }
            return n < 0 ? -errno : -ECONNRESET;
        }
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
                size_t nfds = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                int fds[4];
                if (nfds > 4)
                    nfds = 4;
                memcpy(fds, CMSG_DATA(c), nfds * sizeof(int));
                for (size_t i = 0; i < nfds; ++i) {
                    if (out_fd && !got_fd) {
                        *out_fd = fds[i];
                        got_fd = true;
                    } else
                        (void)close(fds[i]);
                }
            }
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int proxy_send_exact(int sock, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len) {
        ssize_t n;
        do {
            n = send(sock, p, len, MSG_NOSIGNAL);
        } while (n < 0 && errno == EINTR);
        if (n <= 0)
            return n < 0 ? -errno : -EIO;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int proxy_send_msg(int sock, const uint8_t hdr_enc[GB_WORKER_HEADER_BYTES],
                          const uint8_t *body, uint32_t len, int fd)
{
    if (fd < 0) {
        int r = proxy_send_exact(sock, hdr_enc, GB_WORKER_HEADER_BYTES);
        return (!r && len) ? proxy_send_exact(sock, body, len) : r;
    }
    struct iovec iov = {(void *)hdr_enc, GB_WORKER_HEADER_BYTES};
    alignas(struct cmsghdr) uint8_t cbuf[CMSG_SPACE(sizeof(fd))] = {};
    struct msghdr msg = {
        .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf)};
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(fd));
    memcpy(CMSG_DATA(c), &fd, sizeof(fd));
    ssize_t sent;
    do {
        sent = sendmsg(sock, &msg, MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    if (sent <= 0 || (size_t)sent > GB_WORKER_HEADER_BYTES)
        return -EIO;
    int r = (size_t)sent < GB_WORKER_HEADER_BYTES
                ? proxy_send_exact(sock, hdr_enc + sent, GB_WORKER_HEADER_BYTES - (size_t)sent)
                : 0;
    return (!r && len) ? proxy_send_exact(sock, body, len) : r;
}

/* Transparent wire tap forwarding 100% verbatim to the REAL gaybar-render binary so E2E tests
 * execute the real Skia/Fontations/geometry/paint/region worker while recording wire metrics. */
static int live_render_proxy_main(const char *real_bin, int argc, char **argv)
{
    if (argc != 2)
        return 70;
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
    int sp[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sp) != 0)
        return 70;
    posix_spawn_file_actions_t acts;
    if (fcntl(4, F_SETFD, 0) < 0 || posix_spawn_file_actions_init(&acts) != 0 ||
        posix_spawn_file_actions_adddup2(&acts, sp[1], 3) != 0)
        return 70;
    char self_pid[32];
    if (snprintf(self_pid, sizeof(self_pid), "%lld", (long long)getpid()) <= 0)
        return 70;
    char *cargs[] = {(char *)real_bin, self_pid, nullptr};
    pid_t child = -1;
    if (posix_spawn(&child, real_bin, &acts, nullptr, cargs, environ) != 0)
        return 70;
    (void)posix_spawn_file_actions_destroy(&acts);
    (void)close(sp[1]);

    uint8_t *buf = nullptr;
    uint32_t cap = 0;
    uint32_t gsl = 0, gsl_after_gsp = 0, gsl_after_gsf2 = 0, gsp = 0, gsp_ok = 0, gsp_err = 0,
             gsf = 0, gsf_reg = 0, gsf_anim = 0;

    /* Forward INIT -> real worker, READY <- real worker. */
    uint8_t enc[GB_WORKER_HEADER_BYTES];
    struct gb_worker_header hdr = {};
    int fd = -1;
    if (proxy_recv_exact(3, enc, sizeof(enc), &fd) || gb_worker_decode(enc, &hdr))
        return 70;
    if (hdr.length > cap) {
        buf = realloc(buf, hdr.length);
        if (!buf)
            return 70;
        cap = hdr.length;
    }
    if (hdr.length && proxy_recv_exact(3, buf, hdr.length, nullptr))
        return 70;
    int sr = proxy_send_msg(sp[0], enc, buf, hdr.length, fd);
    if (fd >= 0)
        (void)close(fd);
    if (sr)
        return 70;

    fd = -1;
    if (proxy_recv_exact(sp[0], enc, sizeof(enc), &fd) || gb_worker_decode(enc, &hdr))
        return 70;
    if (hdr.length > cap) {
        buf = realloc(buf, hdr.length);
        if (!buf)
            return 70;
        cap = hdr.length;
    }
    if (hdr.length && proxy_recv_exact(sp[0], buf, hdr.length, nullptr))
        return 70;
    sr = proxy_send_msg(3, enc, buf, hdr.length, fd);
    if (fd >= 0)
        (void)close(fd);
    if (sr)
        return 70;

    for (;;) {
        fd = -1;
        if (proxy_recv_exact(3, enc, sizeof(enc), &fd) || gb_worker_decode(enc, &hdr))
            return 70;
        if (hdr.length > cap) {
            uint8_t *g = realloc(buf, hdr.length);
            if (!g)
                return 70;
            buf = g;
            cap = hdr.length;
        }
        if (hdr.length && proxy_recv_exact(3, buf, hdr.length, nullptr)) {
            if (fd >= 0)
                (void)close(fd);
            return 70;
        }
        uint32_t op = hdr.length >= 4 ? gb_get_u32(buf) : 0;
        bool is_stop = hdr.type == GB_WORKER_STOP;
        if (!is_stop) {
            if (op == GB_RENDER_SCENE_LOAD) {
                ++gsl;
                if (gsp > 0)
                    ++gsl_after_gsp;
                if (gsf >= 2)
                    ++gsl_after_gsf2;
            } else if (op == GB_RENDER_SCENE_PATCH)
                ++gsp;
            else if (op == GB_RENDER_SCENE_FRAME)
                ++gsf;
        }
        sr = proxy_send_msg(sp[0], enc, buf, hdr.length, fd);
        if (fd >= 0)
            (void)close(fd);
        if (sr)
            return 70;
        if (is_stop)
            break;

        fd = -1;
        struct gb_worker_header rhdr = {};
        if (proxy_recv_exact(sp[0], enc, sizeof(enc), &fd) || gb_worker_decode(enc, &rhdr))
            return 70;
        if (rhdr.length > cap) {
            uint8_t *g = realloc(buf, rhdr.length);
            if (!g)
                return 70;
            buf = g;
            cap = rhdr.length;
        }
        if (rhdr.length && proxy_recv_exact(sp[0], buf, rhdr.length, nullptr)) {
            if (fd >= 0)
                (void)close(fd);
            return 70;
        }
        struct gb_render_result rr = {};
        if (!gb_render_result_read(buf, rhdr.length, rhdr.sequence, &rr)) {
            if (op == GB_RENDER_SCENE_PATCH) {
                if (rr.error == 0)
                    ++gsp_ok;
                else
                    ++gsp_err;
            } else if (op == GB_RENDER_SCENE_FRAME && rr.error == 0) {
                if (rr.flags & GB_RENDER_REGIONS)
                    ++gsf_reg;
                if (rr.flags & GB_RENDER_ANIMATING)
                    ++gsf_anim;
            }
        }
        sr = proxy_send_msg(3, enc, buf, rhdr.length, fd);
        if (fd >= 0)
            (void)close(fd);
        if (sr)
            return 70;
    }

    (void)close(sp[0]);
    int cst = 0;
    (void)waitpid(child, &cst, 0);
    const char *slash = strrchr(argv[0], '/');
    if (slash) {
        char spath[PATH_MAX];
        int n = snprintf(spath, sizeof(spath), "%.*s/live_render_stats.txt", (int)(slash - argv[0]),
                         argv[0]);
        if (n > 0 && (size_t)n < sizeof(spath)) {
            FILE *sf = fopen(spath, "w");
            if (sf) {
                fprintf(sf,
                        "gsl=%u gsl_after_gsp=%u gsl_after_gsf2=%u gsp=%u gsp_ok=%u gsp_err=%u "
                        "gsf=%u gsf_reg=%u gsf_anim=%u\n",
                        gsl, gsl_after_gsp, gsl_after_gsf2, gsp, gsp_ok, gsp_err, gsf, gsf_reg,
                        gsf_anim);
                (void)fclose(sf);
            }
        }
    }
    free(buf);
    return (WIFEXITED(cst) && WEXITSTATUS(cst) == 0) ? 0 : 71;
}

static int mock_render_main(int argc, char **argv)
{
    if (argc >= 1 && argv[0]) {
        const char *slash = strrchr(argv[0], '/');
        if (slash) {
            char real_bin[PATH_MAX];
            int n = snprintf(real_bin, sizeof(real_bin), "%.*s/real-gaybar-render",
                             (int)(slash - argv[0]), argv[0]);
            if (n > 0 && (size_t)n < sizeof(real_bin) && access(real_bin, X_OK) == 0)
                return live_render_proxy_main(real_bin, argc, argv);
        }
    }
    if (argc != 2)
        return 70;
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
    uint8_t enc[GB_WORKER_HEADER_BYTES];
    struct gb_worker_header hdr = {};
    if (mock_recv_exact(enc, sizeof(enc), nullptr) || gb_worker_decode(enc, &hdr) ||
        hdr.type != GB_WORKER_INIT || hdr.length > 128)
        return 70;
    uint8_t init_body[128];
    if (hdr.length && mock_recv_exact(init_body, hdr.length, nullptr))
        return 70;
    struct stat st = {};
    if (fstat(4, &st) < 0 || st.st_size <= 0)
        return 70;
    size_t arena_size = (size_t)st.st_size;
    uint8_t *arena = mmap(nullptr, arena_size, PROT_READ | PROT_WRITE, MAP_SHARED, 4, 0);
    if (arena == MAP_FAILED)
        return 70;
    hdr.type = GB_WORKER_READY;
    hdr.length = 0;
    hdr.status = 0;
    gb_worker_encode(enc, &hdr);
    if (mock_send_exact(enc, sizeof(enc)))
        return 70;

    uint64_t active_scene = 0, active_rev = 0, hit_geom_seq = 0;
    struct gb_scene_image *scene_img = nullptr;
    uint32_t gsl_count = 0, gsp_count = 0, gsp_ok = 0, gsp_estale = 0, gsf_regions = 0;
    uint8_t *in_buf = nullptr;
    uint32_t in_cap = 0;
    for (;;) {
        int res_fd = -1;
        if (mock_recv_exact(enc, sizeof(enc), &res_fd) || gb_worker_decode(enc, &hdr)) {
            if (res_fd >= 0)
                (void)close(res_fd);
            return 70;
        }
        if (hdr.type == GB_WORKER_STOP) {
            if (res_fd >= 0)
                (void)close(res_fd);
            break;
        }
        if (hdr.length > in_cap) {
            uint8_t *grown = realloc(in_buf, hdr.length);
            if (!grown)
                return 70;
            in_buf = grown;
            in_cap = hdr.length;
        }
        if (hdr.length && mock_recv_exact(in_buf, hdr.length, nullptr)) {
            if (res_fd >= 0)
                (void)close(res_fd);
            return 70;
        }
        uint32_t op = hdr.length >= 4 ? gb_get_u32(in_buf) : 0;
        if (op == GB_RENDER_SCENE_LOAD) {
            struct gb_scene_image *mapped = nullptr;
            if (res_fd >= 0) {
                if (gb_scene_image_map(&mapped, res_fd, 1 << 24, nullptr) != 0)
                    return 77;
                (void)close(res_fd);
                res_fd = -1;
            }
            gb_scene_image_release(scene_img);
            scene_img = mapped;
            ++gsl_count;
            struct gb_render_result res = {.sequence = hdr.sequence,
                                           .scene = gb_get_u64(in_buf + 8),
                                           .revision = gb_get_u64(in_buf + 16)};
            uint8_t rep[GB_RENDER_REPLY_BYTES];
            gb_render_result_write(rep, &res);
            if (mock_send_reply(&hdr, rep, sizeof(rep)))
                return 70;
        } else if (op == GB_RENDER_SCENE_PATCH) {
            if (res_fd >= 0)
                (void)close(res_fd);
            struct gb_render_patch_header phdr = {};
            if (gb_render_patch_validate(in_buf, hdr.length, &phdr) != 0 || phdr.op_count < 1)
                return 71;
            struct gb_render_patch_op pop = {};
            uint32_t cons = 0;
            if (gb_render_patch_op_read(in_buf + GB_RENDER_PATCH_BYTES,
                                        hdr.length - GB_RENDER_PATCH_BYTES, &pop, &cons) != 0 ||
                pop.kind != GB_PATCH_TEXT)
                return 72;
            ++gsp_count;
            struct gb_render_result res = {.sequence = hdr.sequence};
            if (gsp_count == 2) {
                res.scene = phdr.scene;
                res.revision = phdr.revision;
                res.error = -ESTALE;
                ++gsp_estale;
            } else {
                if (phdr.scene != active_scene || phdr.base_revision != active_rev)
                    return 73;
                active_rev = phdr.revision;
                res.scene = phdr.scene;
                res.revision = phdr.revision;
                res.error = 0;
                ++gsp_ok;
            }
            uint8_t rep[GB_RENDER_REPLY_BYTES];
            gb_render_result_write(rep, &res);
            if (mock_send_reply(&hdr, rep, sizeof(rep)))
                return 70;
        } else if (op == GB_RENDER_SCENE_FRAME) {
            if (res_fd >= 0)
                (void)close(res_fd);
            if (gb_render_frame_flags(in_buf) != 0)
                return 74;
            ++gsf_regions;
            struct gb_text_geometry target = {};
            if (gb_render_frame_target(in_buf, &target) != 0)
                return 75;
            uint64_t rev = gb_get_u64(in_buf + 16);
            active_scene = target.identity;
            active_rev = rev;
            uint64_t pbytes = (uint64_t)target.stride * target.pixel_height;
            if (target.offset + GB_RENDER_CONTROL + pbytes > arena_size)
                return 76;
            uint32_t px = 0xff203040u ^ (uint32_t)(rev * 0x010305u);
            uint8_t *dst = arena + target.offset + GB_RENDER_CONTROL;
            for (uint32_t y = 0; y < target.pixel_height; ++y) {
                uint32_t *row = (uint32_t *)(void *)(dst + (size_t)y * target.stride);
                for (uint32_t x = 0; x < target.pixel_width; ++x)
                    row[x] = (x == 0 && y == 0) ? 0xff203040u : px;
            }
            gb_render_publish(arena + target.offset, hdr.sequence);
            int hit_fd = -1;
            uint32_t rflags = GB_RENDER_REGIONS;
            uint64_t hit_geom = 0;
            if (scene_img && gb_scene_image_paint(scene_img).hit_test) {
                hit_geom = ++hit_geom_seq;
                if (mock_build_hit_fd(scene_img, &target, hit_geom, &hit_fd) != 0)
                    return 78;
                rflags |= GB_RENDER_HIT_IMAGE;
            }
            /* Frames 1..4: exact sp120 input [10..100]x[1..30] + opaque [2..200]x[2..28].
             * Frame 5+: GB_RENDER_REGIONS_INPUT_OVERFLOW with in_count=0 (tests conservative
             * full-surface input synthesis while preserving atomic opaque region!). */
            bool overflow = gsf_regions >= 5;
            uint32_t in_cnt = overflow ? 0u : 1u;
            uint32_t op_cnt = 1u;
            uint32_t rep_len = GB_RENDER_REPLY_BYTES +
                               (in_cnt + op_cnt) * GB_RENDER_REGION_RECT_BYTES +
                               GB_RENDER_REGIONS_FOOTER_BYTES;
            uint8_t rep[GB_RENDER_REPLY_BYTES + 2 * GB_RENDER_REGION_RECT_BYTES +
                        GB_RENDER_REGIONS_FOOTER_BYTES] = {};
            struct gb_render_result res = {.sequence = hdr.sequence,
                                           .scene = target.identity,
                                           .revision = rev,
                                           .hit_geometry = hit_geom,
                                           .flags = rflags};
            gb_render_result_write(rep, &res);
            gb_put_u32(rep, rep_len - 4u);
            uint8_t *reg = rep + GB_RENDER_REPLY_BYTES;
            if (!overflow) {
                gb_render_region_rect_write(reg,
                                            (struct gb_render_region_rect){1200, 120, 12000, 3600});
                reg += GB_RENDER_REGION_RECT_BYTES;
            }
            gb_render_region_rect_write(reg, (struct gb_render_region_rect){240, 240, 24000, 3360});
            uint8_t *ftr = reg + GB_RENDER_REGION_RECT_BYTES;
            gb_put_u32(ftr, in_cnt);
            gb_put_u32(ftr + 4, op_cnt);
            gb_put_u32(ftr + 8, overflow ? GB_RENDER_REGIONS_INPUT_OVERFLOW : 0u);
            int sr = mock_send_reply_fd(&hdr, rep, rep_len, hit_fd);
            if (hit_fd >= 0)
                (void)close(hit_fd);
            if (sr)
                return 70;
        } else {
            if (res_fd >= 0)
                (void)close(res_fd);
            struct gb_render_result res = {.sequence = hdr.sequence};
            if (op == GB_RENDER_SCENE_DROP || op == GB_RENDER_SCENE_ABORT) {
                res.scene = gb_get_u64(in_buf + 8);
                res.revision = gb_get_u64(in_buf + 16);
            }
            uint8_t rep[GB_RENDER_REPLY_BYTES];
            gb_render_result_write(rep, &res);
            if (mock_send_reply(&hdr, rep, sizeof(rep)))
                return 70;
        }
    }
    gb_scene_image_release(scene_img);
    const char *slash = strrchr(argv[0], '/');
    if (slash) {
        char spath[PATH_MAX];
        int n = snprintf(spath, sizeof(spath), "%.*s/mock_render_stats.txt", (int)(slash - argv[0]),
                         argv[0]);
        if (n > 0 && (size_t)n < sizeof(spath)) {
            FILE *sf = fopen(spath, "w");
            if (sf) {
                fprintf(sf, "gsl=%u gsp=%u ok=%u estale=%u reg=%u\n", gsl_count, gsp_count, gsp_ok,
                        gsp_estale, gsf_regions);
                (void)fclose(sf);
            }
        }
    }
    free(in_buf);
    (void)munmap(arena, arena_size);
    return 0;
}

static void wave2c_pixels(struct server_surface *v, struct wl_shm_buffer *buffer)
{
    size_t idx = (size_t)(v - views);
    CHECK(idx < 8);
    int32_t w = wl_shm_buffer_get_width(buffer), h = wl_shm_buffer_get_height(buffer);
    int32_t stride = wl_shm_buffer_get_stride(buffer);
    CHECK(w > 0 && h > 0 && stride >= w * 4);
    const uint8_t *data = wl_shm_buffer_get_data(buffer);
    uint64_t acc = UINT64_C(0xcbf29ce484222325);
    for (int32_t y = 0; y < h; ++y) {
        const uint32_t *row = (const uint32_t *)(const void *)(data + (size_t)y * (size_t)stride);
        acc = (acc ^ row[w > 1 ? 1 : 0]) * UINT64_C(0x100000001b3);
    }
    hashes[idx] = acc;
}

static void wave2c_e2e_entry(const char *self_exe, const char *font_dir)
{
    char self_real[PATH_MAX];
    CHECK(realpath(self_exe, self_real) != nullptr);
    char libexec_dir[PATH_MAX];
    gb_test_build_path(libexec_dir, sizeof(libexec_dir), "libexec");

    char path[] = "/tmp/gaybar-wave2c-XXXXXX";
    CHECK(mkdtemp(path) != nullptr);
    int root = open(path, O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0);

    /* Stage private bundle dir with real gaybar binary + mock gaybar-render symlinked to self */
    CHECK(mkdirat(root, "bundle", 0700) == 0);
    int bfd = openat(root, "bundle", O_DIRECTORY | O_CLOEXEC);
    CHECK(bfd >= 0);
    char src_path[PATH_MAX];
    CHECK(snprintf(src_path, sizeof(src_path), "%s/gaybar", libexec_dir) > 0);
    gb_test_copy_fd_into(bfd, "gaybar", src_path, 0700);
    static const char *const bundle_links[] = {
        "gaybar-worker",   "gaybar-compiler",      "gaybar-prepare",
        "gaybar-pixels",   "gaybar-configure",     "gaybar-resolve",
        "gaybar-keyboard", "libgaybar-codegen.so", "libgaybar-civil.so"};
    for (size_t i = 0; i < sizeof(bundle_links) / sizeof(*bundle_links); ++i) {
        CHECK(snprintf(src_path, sizeof(src_path), "%s/%s", libexec_dir, bundle_links[i]) > 0);
        CHECK(symlinkat(src_path, bfd, bundle_links[i]) == 0);
    }
    CHECK(mkdirat(bfd, "modules", 0700) == 0);
    int mfd = openat(bfd, "modules", O_DIRECTORY | O_CLOEXEC);
    CHECK(mfd >= 0);
    CHECK(snprintf(src_path, sizeof(src_path), "%s/modules/memory.wasm", libexec_dir) > 0);
    gb_test_copy_fd_into(mfd, "memory.wasm", src_path, 0444);
    CHECK(close(mfd) == 0);
    CHECK(symlinkat(self_real, bfd, "gaybar-render") == 0);
    CHECK(close(bfd) == 0);

    char *font_path = nullptr, *cfg_path = nullptr, *gaybar_copy = nullptr, *stats_path = nullptr;
    CHECK(asprintf(&font_path, "%s/fonts.conf", path) > 0 &&
          asprintf(&cfg_path, "%s/bar.kdl", path) > 0 &&
          asprintf(&gaybar_copy, "%s/bundle/gaybar", path) > 0 &&
          asprintf(&stats_path, "%s/bundle/mock_render_stats.txt", path) > 0);
    prepare_isolated_run_env(root, path, font_dir, font_path);

    int mem_fd = openat(root, "meminfo", O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    CHECK(mem_fd >= 0);
    fixture(mem_fd, "MemTotal: 8192 kB\nMemAvailable: 4096 kB\n");

    FILE *cf = fopen(cfg_path, "w");
    CHECK(cf);
    fprintf(cf,
            "schema 1\n"
            "runtime renderer=skia-software-sdr\n"
            "provider memory module=\"bundle:modules/memory.wasm\" scope=output start=on-demand {\n"
            "    (array)imports bar.monotonic_ns\n"
            "    config interval=\"30ms\"\n"
            "    limits memory_pages=64 output_bytes=\"64KiB\" model_bytes=\"1MiB\"\n"
            "    grants {\n"
            "        stats kind=snapshot { config path=meminfo max_bytes=1024 }\n"
            "        schedule kind=timer\n"
            "    }\n"
            "}\n"
            "view main layout=row {\n"
            "    style role=bar accessibility_id=mem-bar label=\"Memory Bar\"\n"
            "    text {\n"
            "        source provider=memory table=summary row=0\n"
            "        parts {\n"
            "            - text=\"Mem \"\n"
            "            - column=used format=iec fallback=\"0\"\n"
            "        }\n"
            "        style role=status accessibility_id=mem-val label=\"Memory Usage\"\n"
            "        actions { click provider=memory action=noop }\n"
            "    }\n"
            "}\n"
            "output view=main height=31 exclusive_zone=height input_region=interactive\n");
    CHECK(fclose(cf) == 0);

    memset(views, 0, sizeof(views));
    view_count = 0;
    memset(hashes, 0, sizeof(hashes));
    inspect_pixels = wave2c_pixels;
    inspect_commit = nullptr;
    automatic_server = true;
    hold_output = nullptr;
    defer_initial_configure = nullptr;
    expected_namespace = "gaybar";

    server = wl_display_create();
    CHECK(server);
    struct wl_protocol_logger *logger =
        wl_display_add_protocol_logger(server, record_protocol, nullptr);
    CHECK(logger && wl_display_init_shm(server) == 0 && test_color_global() &&
          wl_global_create(server, &wl_compositor_interface, 6, nullptr, bind_compositor) &&
          wl_global_create(server, &zwlr_layer_shell_v1_interface, 5, nullptr, bind_layer) &&
          wl_global_create(server, &wp_viewporter_interface, 1, nullptr, bind_viewporter) &&
          wl_global_create(server, &wp_fractional_scale_manager_v1_interface, 1, nullptr,
                           bind_fractional));
    struct input_seat seat = {.name = "wave2c"};
    CHECK(wl_global_create(server, &wp_cursor_shape_manager_v1_interface, 2, nullptr,
                           input_bind_cursor) &&
          wl_global_create(server, &wl_seat_interface, 11, &seat, input_bind_seat));
    struct output_fixture a = {.name = "A", .description = "Wave2c Panel"};
    a.global = wl_global_create(server, &wl_output_interface, 4, &a, bind_output);
    CHECK(a.global);

    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    struct wl_client *client = wl_client_create(server, pair[1]);
    CHECK(client);
    client_alive = true;
    client_death.notify = client_destroyed;
    wl_client_add_destroy_listener(client, &client_death);
    CHECK(setenv("WAYLAND_SOCKET", "3", 1) == 0);

    FILE *err_f = tmpfile();
    CHECK(err_f && fcntl(fileno(err_f), F_SETFD, FD_CLOEXEC) == 0);
    posix_spawn_file_actions_t acts;
    CHECK(posix_spawn_file_actions_init(&acts) == 0 &&
          posix_spawn_file_actions_adddup2(&acts, pair[0], 3) == 0 &&
          posix_spawn_file_actions_adddup2(&acts, fileno(err_f), STDERR_FILENO) == 0);
    char *args[] = {gaybar_copy, "run", "--software-sdr", cfg_path, nullptr};
    pid_t pid;
    CHECK(posix_spawn(&pid, gaybar_copy, &acts, nullptr, args, environ) == 0 &&
          posix_spawn_file_actions_destroy(&acts) == 0 && close(pair[0]) == 0);

    unsigned stage = 0;
    uint64_t last_hash = 0;
    bool stopped = false;
    int status = 0;
    uint64_t deadline = test_now() + UINT64_C(30000000000);
    for (;;) {
        CHECK(wl_event_loop_dispatch(wl_display_get_event_loop(server), 1) == 0);
        wl_display_flush_clients(server);
        if (view_count >= 1 && views[0].commits >= 1) {
            if (stage == 0) {
                /* Frame 1: atomic single-commit input + opaque regions (ZERO extra commit!) */
                CHECK(views[0].commits == 1 && views[0].total_commits == 2);
                CHECK(views[0].has_committed_input && views[0].committed_input.count == 1 &&
                      views[0].committed_input.rects[0].x == 10 &&
                      views[0].committed_input.rects[0].y == 1 &&
                      views[0].committed_input.rects[0].width == 90 &&
                      views[0].committed_input.rects[0].height == 29);
                CHECK(views[0].has_committed_opaque && views[0].committed_opaque.count == 1 &&
                      views[0].committed_opaque.rects[0].x == 2 &&
                      views[0].committed_opaque.rects[0].y == 2 &&
                      views[0].committed_opaque.rects[0].width == 198 &&
                      views[0].committed_opaque.rects[0].height == 26);

                /* Query live zero-memfd GB_INSPECT_SEMANTICS over GAYBAR_CONTROL_SOCKET */
                FILE *ins_out = tmpfile();
                CHECK(ins_out && fcntl(fileno(ins_out), F_SETFD, FD_CLOEXEC) == 0);
                posix_spawn_file_actions_t iacts;
                CHECK(posix_spawn_file_actions_init(&iacts) == 0 &&
                      posix_spawn_file_actions_adddup2(&iacts, fileno(ins_out), STDOUT_FILENO) ==
                          0);
                char *iargs[] = {gaybar_copy, "inspect", "semantics", "--json", nullptr};
                pid_t ipid;
                CHECK(posix_spawn(&ipid, gaybar_copy, &iacts, nullptr, iargs, environ) == 0 &&
                      posix_spawn_file_actions_destroy(&iacts) == 0);
                int ist = 0;
                while (waitpid(ipid, &ist, WNOHANG) == 0) {
                    CHECK(wl_event_loop_dispatch(wl_display_get_event_loop(server), 1) == 0);
                    wl_display_flush_clients(server);
                    CHECK(test_now() < deadline);
                }
                CHECK(WIFEXITED(ist) && WEXITSTATUS(ist) == 0);
                CHECK(fseek(ins_out, 0, SEEK_SET) == 0);
                char json[4096] = {};
                size_t jn = fread(json, 1, sizeof(json) - 1, ins_out);
                CHECK(jn > 0 && fclose(ins_out) == 0);
                CHECK(strstr(json, "mem-bar") && strstr(json, "Memory Bar") &&
                      strstr(json, "mem-val") && strstr(json, "Memory Usage"));

                /* Tick 2 -> exercises GSP2 inline patch success! */
                last_hash = hashes[0];
                fixture(mem_fd, "MemTotal: 8192 kB\nMemAvailable: 3072 kB\n");
                stage = 1;
            } else if (stage == 1 && hashes[0] != last_hash) {
                /* Interactive bar with v->committed_input != nullptr MUST NOT clobber sp120 input
                 * regions or emit a spurious standalone commit during refresh_semantics! */
                CHECK(views[0].empty_commits == 0 && views[0].commits == 2 &&
                      views[0].input_region_requests == 1 && views[0].has_committed_input &&
                      views[0].committed_input.count == 1 &&
                      views[0].committed_input.rects[0].x == 10 &&
                      views[0].committed_input.rects[0].width == 90);
                /* Tick 3 -> exercises GSP2 -ESTALE -> transparent GSL1 fallback! */
                last_hash = hashes[0];
                fixture(mem_fd, "MemTotal: 8192 kB\nMemAvailable: 2048 kB\n");
                stage = 2;
            } else if (stage == 2 && hashes[0] != last_hash) {
                CHECK(views[0].empty_commits == 0 && views[0].commits == 3 &&
                      views[0].input_region_requests == 1 && views[0].committed_input.count == 1 &&
                      views[0].committed_input.rects[0].x == 10 &&
                      views[0].committed_input.rects[0].width == 90);
                /* Tick 4 -> exercises GSP2 recovery after transient -ESTALE! */
                last_hash = hashes[0];
                fixture(mem_fd, "MemTotal: 8192 kB\nMemAvailable: 1024 kB\n");
                stage = 3;
            } else if (stage == 3 && hashes[0] != last_hash) {
                CHECK(views[0].empty_commits == 0 && views[0].commits == 4 &&
                      views[0].input_region_requests == 1 && views[0].committed_input.count == 1 &&
                      views[0].committed_input.rects[0].x == 10 &&
                      views[0].committed_input.rects[0].width == 90);
                /* Tick 5 -> GSP2 + GB_RENDER_REGIONS_INPUT_OVERFLOW with in_count=0! */
                last_hash = hashes[0];
                fixture(mem_fd, "MemTotal: 8192 kB\nMemAvailable: 512 kB\n");
                stage = 4;
            } else if (stage == 4 && hashes[0] != last_hash) {
                /* Overflow must synthesize conservative full-surface input rect (never
                 * click-through), preserve atomic opaque rect, and still emit 0 extra commits! */
                CHECK(views[0].empty_commits == 0 && views[0].commits == 5 &&
                      views[0].input_region_requests == 2 && views[0].has_committed_input &&
                      views[0].committed_input.count == 1 &&
                      views[0].committed_input.rects[0].x == 0 &&
                      views[0].committed_input.rects[0].y == 0 &&
                      views[0].committed_input.rects[0].width == views[0].viewport_width &&
                      views[0].committed_input.rects[0].height == views[0].viewport_height &&
                      views[0].has_committed_opaque && views[0].committed_opaque.count == 1 &&
                      views[0].committed_opaque.rects[0].x == 2 &&
                      views[0].committed_opaque.rects[0].width == 198);
                CHECK(kill(pid, SIGTERM) == 0);
                stopped = true;
                stage = 5;
            }
        }
        pid_t w = waitpid(pid, &status, WNOHANG);
        CHECK(w >= 0);
        if (w)
            break;
        if (test_now() >= deadline) {
            dump(err_f);
            CHECK(!kill(pid, SIGKILL) && waitpid(pid, nullptr, 0) == pid);
            CHECK(false);
        }
    }
    if (!stopped || !WIFEXITED(status) || WEXITSTATUS(status) != 128 + SIGTERM)
        dump(err_f);
    CHECK(stopped && WIFEXITED(status) && WEXITSTATUS(status) == 128 + SIGTERM);
    CHECK(fclose(err_f) == 0);

    FILE *sf = fopen(stats_path, "r");
    CHECK(sf);
    unsigned gsl = 0, gsp = 0, ok = 0, estale = 0, reg = 0;
    CHECK(fscanf(sf, "gsl=%u gsp=%u ok=%u estale=%u reg=%u", &gsl, &gsp, &ok, &estale, &reg) == 5);
    CHECK(fclose(sf) == 0);
    /* Initial GSL1 + -ESTALE fallback GSL1 = 2; subsequent ticks continue using GSP2! */
    CHECK(gsl == 2 && gsp == 4 && ok == 3 && estale == 1 && reg >= 5);

    wl_display_destroy_clients(server);
    wl_protocol_logger_destroy(logger);
    wl_display_destroy(server);
    CHECK(close(mem_fd) == 0 && close(root) == 0);
    rm_tree_path(path);
    free(stats_path);
    free(gaybar_copy);
    free(cfg_path);
    free(font_path);
    puts("Wave 2c E2E: inline GSP2 patch, -ESTALE recovery, unconditional atomic single-commit "
         "sp120 regions, and live zero-memfd GB_INSPECT_SEMANTICS passed");
}

static uint32_t live_e2e_buf_w, live_e2e_buf_h;
static int32_t live_e2e_magenta_x;
static bool live_e2e_seam_ok;

static void live_e2e_pixels(struct server_surface *v, struct wl_shm_buffer *buffer)
{
    size_t idx = (size_t)(v - views);
    CHECK(idx < 8);
    uint32_t w = (uint32_t)wl_shm_buffer_get_width(buffer);
    uint32_t h = (uint32_t)wl_shm_buffer_get_height(buffer);
    size_t stride = (size_t)wl_shm_buffer_get_stride(buffer);
    CHECK(w > 0 && h > 0 && stride >= (size_t)w * 4u);
    const uint8_t *data = wl_shm_buffer_get_data(buffer);
    live_e2e_buf_w = w;
    live_e2e_buf_h = h;

    /* Hash entire committed frame. */
    uint64_t acc = UINT64_C(14695981039346656037);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t *row = data + (size_t)y * stride;
        for (uint32_t x = 0; x < w * 4u; ++x)
            acc = (acc ^ row[x]) * UINT64_C(1099511628211);
    }
    hashes[idx] = acc;

    /* Root background must cover bottom-right fringe (w-1, h-1) at fractional scales! */
    uint32_t br_px = gb_get_u32(data + (size_t)(h - 1u) * stride + (size_t)(w - 1u) * 4u);
    CHECK(br_px == UINT32_C(0xff203040));

    /* Mid-row scan: verify abutting #ff0000 / #00ff00 siblings have ZERO seam pixel between them
     * and track leftmost x of the #ff2080 follower indicator pill! */
    const uint8_t *mid = data + (size_t)(h / 2u) * stride;
    int32_t last_red = -1, first_green = -1, mag_x = -1;
    uint32_t red_cnt = 0, green_cnt = 0;
    for (uint32_t x = 0; x < w; ++x) {
        uint32_t px = gb_get_u32(mid + (size_t)x * 4u);
        if (px == UINT32_C(0xffff2080) && mag_x < 0)
            mag_x = (int32_t)x;
        if (px == UINT32_C(0xffff0000)) {
            ++red_cnt;
            last_red = (int32_t)x;
        } else if (px == UINT32_C(0xff00ff00)) {
            ++green_cnt;
            if (first_green < 0)
                first_green = (int32_t)x;
        }
    }
    live_e2e_magenta_x = mag_x;
    live_e2e_seam_ok = (red_cnt >= 25 && green_cnt >= 25 && first_green == last_red + 1);
}

/* Full end-to-end test against the REAL gaybar-render binary (NO mock!):
 * triband + tabular firewall + fits + follower + interactive input_region + opaque/rounded pills
 * at fractional scales 150/120 (1.25x) and 160/120 (4/3), live GSP2 ticks (0 GSL1 fallback),
 * single-commit atomic regions, zero seams, and 0-relayout follower animation! */
static void live_render_pipeline_e2e_entry(const char *self_exe, const char *font_dir)
{
    char self_real[PATH_MAX];
    CHECK(realpath(self_exe, self_real) != nullptr);
    char libexec_dir[PATH_MAX], real_renderer[PATH_MAX];
    gb_test_build_path(libexec_dir, sizeof(libexec_dir), "libexec");
    CHECK(snprintf(real_renderer, sizeof(real_renderer), "%s/gaybar-render", libexec_dir) > 0);
    CHECK(access(real_renderer, X_OK) == 0);

    char path[] = "/tmp/gaybar-live-e2e-XXXXXX";
    CHECK(mkdtemp(path) != nullptr);
    int root = open(path, O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0);

    CHECK(mkdirat(root, "bundle", 0700) == 0);
    int bfd = openat(root, "bundle", O_DIRECTORY | O_CLOEXEC);
    CHECK(bfd >= 0);
    char src_path[PATH_MAX];
    CHECK(snprintf(src_path, sizeof(src_path), "%s/gaybar", libexec_dir) > 0);
    gb_test_copy_fd_into(bfd, "gaybar", src_path, 0700);
    static const char *const bundle_links[] = {
        "gaybar-worker",   "gaybar-compiler",      "gaybar-prepare",
        "gaybar-pixels",   "gaybar-configure",     "gaybar-resolve",
        "gaybar-keyboard", "libgaybar-codegen.so", "libgaybar-civil.so"};
    for (size_t i = 0; i < sizeof(bundle_links) / sizeof(*bundle_links); ++i) {
        CHECK(snprintf(src_path, sizeof(src_path), "%s/%s", libexec_dir, bundle_links[i]) > 0);
        CHECK(symlinkat(src_path, bfd, bundle_links[i]) == 0);
    }
    CHECK(mkdirat(bfd, "modules", 0700) == 0);
    int mfd = openat(bfd, "modules", O_DIRECTORY | O_CLOEXEC);
    CHECK(mfd >= 0);
    CHECK(snprintf(src_path, sizeof(src_path), "%s/modules/memory.wasm", libexec_dir) > 0);
    gb_test_copy_fd_into(mfd, "memory.wasm", src_path, 0444);
    CHECK(close(mfd) == 0);
    /* Wire-tap forwards 100% verbatim to REAL gaybar-render symlinked as real-gaybar-render. */
    CHECK(symlinkat(real_renderer, bfd, "real-gaybar-render") == 0);
    CHECK(symlinkat(self_real, bfd, "gaybar-render") == 0);
    CHECK(close(bfd) == 0);

    char *font_path = nullptr, *cfg_path = nullptr, *gaybar_copy = nullptr, *stats_path = nullptr;
    CHECK(asprintf(&font_path, "%s/fonts.conf", path) > 0 &&
          asprintf(&cfg_path, "%s/bar.kdl", path) > 0 &&
          asprintf(&gaybar_copy, "%s/bundle/gaybar", path) > 0 &&
          asprintf(&stats_path, "%s/bundle/live_render_stats.txt", path) > 0);
    prepare_isolated_run_env(root, path, font_dir, font_path);

    int mem_fd = openat(root, "meminfo", O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    CHECK(mem_fd >= 0);
    fixture(mem_fd, "MemTotal: 8192 kB\nMemAvailable: 4096 kB\n");

    FILE *cf = fopen(cfg_path, "w");
    CHECK(cf);
    fprintf(cf,
            "schema 1\n"
            "runtime renderer=skia-software-sdr\n"
            "theme font_size=13 foreground=\"#eef2f9\" { (array)font_family \"Noto Sans\" }\n"
            "provider memory module=\"bundle:modules/memory.wasm\" scope=output start=on-demand {\n"
            "    (array)imports bar.monotonic_ns\n"
            "    config interval=\"30ms\"\n"
            "    limits memory_pages=64 output_bytes=\"64KiB\" model_bytes=\"1MiB\"\n"
            "    grants {\n"
            "        stats kind=snapshot { config path=meminfo max_bytes=1024 }\n"
            "        schedule kind=timer\n"
            "    }\n"
            "}\n"
            "view main layout=triband {\n"
            "    style background=\"#203040\" align=center { padding 0 4 }\n"
            "    row {\n"
            "        style gap=6 align=center\n"
            "        row {\n"
            "            style width=52 height=22 background=\"#304058\" { padding 0 6 }\n"
            "            actions { click provider=memory action=noop }\n"
            "            text Tab1\n"
            "        }\n"
            "        row {\n"
            "            style width=52 height=22 background=\"#304058\" { padding 0 6 }\n"
            "            actions { click provider=memory action=noop }\n"
            "            text Tab2\n"
            "        }\n"
            "        row {\n"
            "            style width=36 height=22 background=\"#ff2080\" follower=#true "
            "follower_tau=\"25ms\"\n"
            "            (array)children\n"
            "        }\n"
            "    }\n"
            "    fits {\n"
            "        row {\n"
            "            style gap=0 align=center\n"
            "            row {\n"
            "                style width=31 height=22 background=\"#ff0000\"\n"
            "                (array)children\n"
            "            }\n"
            "            row {\n"
            "                style width=29 height=22 background=\"#00ff00\"\n"
            "                (array)children\n"
            "            }\n"
            "        }\n"
            "        text Mini\n"
            "    }\n"
            "    row {\n"
            "        style gap=6 align=center\n"
            "        row {\n"
            "            style border_radius=6 background=\"#26384c\" { padding 2 8 }\n"
            "            actions { click provider=memory action=noop }\n"
            "            text {\n"
            "                source provider=memory table=summary row=0\n"
            "                parts {\n"
            "                    - text=\"Mem \"\n"
            "                    - column=used format=iec fallback=\"0\"\n"
            "                }\n"
            "                style firewall=tabular\n"
            "            }\n"
            "        }\n"
            "        row {\n"
            "            style width=28 height=22 background=\"#186040\"\n"
            "            actions { click provider=memory action=noop }\n"
            "            (array)children\n"
            "        }\n"
            "    }\n"
            "}\n"
            "output view=main height=31 exclusive_zone=height input_region=interactive\n");
    CHECK(fclose(cf) == 0);

    memset(views, 0, sizeof(views));
    view_count = 0;
    memset(hashes, 0, sizeof(hashes));
    live_e2e_buf_w = live_e2e_buf_h = 0;
    live_e2e_magenta_x = -1;
    live_e2e_seam_ok = false;
    expected_background = UINT32_C(0xff203040);
    inspect_pixels = live_e2e_pixels;
    inspect_commit = nullptr;
    automatic_server = true;
    hold_output = nullptr;
    defer_initial_configure = nullptr;
    expected_namespace = "gaybar";

    server = wl_display_create();
    CHECK(server);
    struct wl_protocol_logger *logger =
        wl_display_add_protocol_logger(server, record_protocol, nullptr);
    CHECK(logger && wl_display_init_shm(server) == 0 && test_color_global() &&
          wl_global_create(server, &wl_compositor_interface, 6, nullptr, bind_compositor) &&
          wl_global_create(server, &zwlr_layer_shell_v1_interface, 5, nullptr, bind_layer) &&
          wl_global_create(server, &wp_viewporter_interface, 1, nullptr, bind_viewporter) &&
          wl_global_create(server, &wp_fractional_scale_manager_v1_interface, 1, nullptr,
                           bind_fractional));
    struct input_seat seat = {.name = "live-e2e"};
    CHECK(wl_global_create(server, &wp_cursor_shape_manager_v1_interface, 2, nullptr,
                           input_bind_cursor) &&
          wl_global_create(server, &wl_seat_interface, 11, &seat, input_bind_seat));
    struct output_fixture a = {.name = "A", .description = "Live Render Pipeline Panel"};
    a.global = wl_global_create(server, &wl_output_interface, 4, &a, bind_output);
    CHECK(a.global);

    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    struct wl_client *client = wl_client_create(server, pair[1]);
    CHECK(client);
    client_alive = true;
    client_death.notify = client_destroyed;
    wl_client_add_destroy_listener(client, &client_death);
    CHECK(setenv("WAYLAND_SOCKET", "3", 1) == 0);

    FILE *err_f = tmpfile();
    CHECK(err_f && fcntl(fileno(err_f), F_SETFD, FD_CLOEXEC) == 0);
    posix_spawn_file_actions_t acts;
    CHECK(posix_spawn_file_actions_init(&acts) == 0 &&
          posix_spawn_file_actions_adddup2(&acts, pair[0], 3) == 0 &&
          posix_spawn_file_actions_adddup2(&acts, fileno(err_f), STDERR_FILENO) == 0);
    char *args[] = {gaybar_copy, "run", "--software-sdr", cfg_path, nullptr};
    pid_t pid;
    CHECK(posix_spawn(&pid, gaybar_copy, &acts, nullptr, args, environ) == 0 &&
          posix_spawn_file_actions_destroy(&acts) == 0 && close(pair[0]) == 0);

    unsigned stage = 0, follower_moves = 0;
    uint64_t last_hash = 0, settle_start = 0;
    int32_t last_mag_x = -1, init_mag_x = -1;
    bool stopped = false;
    int status = 0;
    uint64_t deadline = test_now() + UINT64_C(30000000000);
    for (;;) {
        CHECK(wl_event_loop_dispatch(wl_display_get_event_loop(server), 1) == 0);
        wl_display_flush_clients(server);
        if (view_count >= 1 && views[0].commits >= 1) {
            if (stage == 0 && live_e2e_buf_w == 802 && live_e2e_buf_h == 39) {
                /* Stage 0: 1.25x (150/120) atomic regions, zero seams, 0 empty commits! */
                CHECK(views[0].empty_commits == 0 && live_e2e_seam_ok);
                CHECK(views[0].has_committed_opaque && views[0].committed_opaque.count >= 1);
                CHECK(views[0].has_committed_input && views[0].committed_input.count >= 1);
                /* Switch compositor fractional scale to 4/3 (160/120 -> 855x42). */
                wp_fractional_scale_v1_send_preferred_scale(views[0].fractional, 160);
                stage = 1;
            } else if (stage == 1 && live_e2e_buf_w == 855 && live_e2e_buf_h == 42) {
                /* Stage 1: 4/3 (160/120) zero seams + bottom-right fringe coverage! */
                CHECK(views[0].empty_commits == 0 && live_e2e_seam_ok);
                CHECK(views[0].has_committed_opaque && views[0].committed_opaque.count >= 1);
                CHECK(views[0].has_committed_input && views[0].committed_input.count >= 1);
                last_hash = hashes[0];
                fixture(mem_fd, "MemTotal: 8192 kB\nMemAvailable: 3072 kB\n");
                stage = 2;
            } else if (stage == 2 && hashes[0] != last_hash) {
                CHECK(views[0].empty_commits == 0 && live_e2e_seam_ok);
                last_hash = hashes[0];
                fixture(mem_fd, "MemTotal: 8192 kB\nMemAvailable: 2048 kB\n");
                stage = 3;
            } else if (stage == 3 && hashes[0] != last_hash) {
                CHECK(views[0].empty_commits == 0 && live_e2e_seam_ok);
                last_hash = hashes[0];
                fixture(mem_fd, "MemTotal: 8192 kB\nMemAvailable: 1024 kB\n");
                stage = 4;
            } else if (stage == 4 && hashes[0] != last_hash && seat.pointer != nullptr) {
                /* Stage 4: Press Tab 1 (x=24, y=15) to drive real GSP2 follower animation! */
                CHECK(views[0].empty_commits == 0 && live_e2e_seam_ok);
                init_mag_x = last_mag_x = live_e2e_magenta_x;
                CHECK(init_mag_x > 120);
                wl_pointer_send_enter(seat.pointer, 100, views[0].resource, wl_fixed_from_int(24),
                                      wl_fixed_from_int(15));
                wl_pointer_send_frame(seat.pointer);
                button(&seat, 0x110u, true);
                stage = 5;
            } else if (stage == 5) {
                CHECK(views[0].empty_commits == 0);
                if (live_e2e_magenta_x >= 0 && live_e2e_magenta_x < last_mag_x) {
                    ++follower_moves;
                    last_mag_x = live_e2e_magenta_x;
                }
                if (live_e2e_magenta_x >= 0 && live_e2e_magenta_x <= 24) {
                    if (!settle_start)
                        settle_start = test_now();
                    else if (test_now() - settle_start >= UINT64_C(120000000)) {
                        CHECK(follower_moves >= 1);
                        CHECK(kill(pid, SIGTERM) == 0);
                        stopped = true;
                        stage = 6;
                    }
                }
            }
        }
        pid_t w = waitpid(pid, &status, WNOHANG);
        CHECK(w >= 0);
        if (w)
            break;
        if (test_now() >= deadline) {
            dump(err_f);
            CHECK(!kill(pid, SIGKILL) && waitpid(pid, nullptr, 0) == pid);
            CHECK(false);
        }
    }
    if (!stopped || !WIFEXITED(status) || WEXITSTATUS(status) != 128 + SIGTERM)
        dump(err_f);
    CHECK(stopped && WIFEXITED(status) && WEXITSTATUS(status) == 128 + SIGTERM);
    CHECK(fclose(err_f) == 0);

    FILE *sf = fopen(stats_path, "r");
    CHECK(sf);
    unsigned gsl = 0, gsl_after_gsp = 0, gsl_after_gsf2 = 0, gsp = 0, gsp_ok = 0, gsp_err = 0,
             gsf = 0, gsf_reg = 0, gsf_anim = 0;
    CHECK(fscanf(sf,
                 "gsl=%u gsl_after_gsp=%u gsl_after_gsf2=%u gsp=%u gsp_ok=%u gsp_err=%u gsf=%u "
                 "gsf_reg=%u gsf_anim=%u",
                 &gsl, &gsl_after_gsp, &gsl_after_gsf2, &gsp, &gsp_ok, &gsp_err, &gsf, &gsf_reg,
                 &gsf_anim) == 9);
    CHECK(fclose(sf) == 0);
    /* Real gaybar-render: at most initial fallback + initial provider boot GSL1 before active,
     * 0 GSL1 fallback once live GSP2 streaming starts or after scale settle, every GSF4 returns
     * unconditional GB_RENDER_REGIONS, and real follower emits GB_RENDER_ANIMATING! */
    if (!(gsl >= 1 && gsl <= 2 && gsl_after_gsp == 0 && gsl_after_gsf2 == 0 && gsp >= 4 &&
          gsp_ok == gsp && gsp_err == 0 && gsf >= 6 && gsf_reg == gsf && gsf_anim >= 1)) {
        fprintf(stderr,
                "live-render-pipeline stats mismatch: gsl=%u gsl_after_gsp=%u gsl_after_gsf2=%u "
                "gsp=%u gsp_ok=%u gsp_err=%u gsf=%u gsf_reg=%u gsf_anim=%u\n",
                gsl, gsl_after_gsp, gsl_after_gsf2, gsp, gsp_ok, gsp_err, gsf, gsf_reg, gsf_anim);
        CHECK(false);
    }

    wl_display_destroy_clients(server);
    wl_protocol_logger_destroy(logger);
    wl_display_destroy(server);
    CHECK(close(mem_fd) == 0 && close(root) == 0);
    rm_tree_path(path);
    free(stats_path);
    free(gaybar_copy);
    free(cfg_path);
    free(font_path);
    puts("Live real gaybar-render E2E: triband + fits + tabular firewall + 0-fallback GSP2 + "
         "atomic regions + fractional 4/3 & 1.25x zero seams + 240Hz follower passed");
}

/* ---- Zero-Arg Parallel E2E Orchestrator + Workspace CLI Modes ------------- */
struct e2e_case {
    const char *name;
    int kind;
    const char *flag;
    const char *extra1;
    const char *extra2;
};

int main(int argc, char **argv)
{
    if (argc >= 1 && argv[0]) {
        const char *base = strrchr(argv[0], '/');
        if (!strcmp(base ? base + 1 : argv[0], "gaybar-render"))
            return mock_render_main(argc, argv);
    }
    char gaybar_bin[PATH_MAX], img_probe[PATH_MAX], frm_probe[PATH_MAX], inp_probe[PATH_MAX],
        mpd_mod[PATH_MAX];
    gb_test_build_path(gaybar_bin, sizeof(gaybar_bin), "gaybar");
    gb_test_build_path(img_probe, sizeof(img_probe), "tests/wasm/image_probe.wasm");
    gb_test_build_path(frm_probe, sizeof(frm_probe), "tests/wasm/frame_probe.wasm");
    gb_test_build_path(inp_probe, sizeof(inp_probe), "tests/wasm/input_probe.wasm");
    gb_test_build_path(mpd_mod, sizeof(mpd_mod), "libexec/modules/mpd.wasm");

    /* External CLI modes for `checks.workspace-provider-boot` (both legacy 5/6-arg
     * `<gaybar> --workspace* ...` and new 4/5-arg `--workspace* ...` forms). */
    if (argc >= 5 && argv[2][0] == '-') {
        if (argc == 5 && !strcmp(argv[2], "--popups"))
            return popup_run(argv, false, nullptr);
        if ((argc == 5 || argc == 6) && !strcmp(argv[2], "--workspace-popup"))
            return popup_run(argv, true, argc == 6 ? argv[5] : nullptr);
        if (argc == 5 && !strcmp(argv[2], "--workspace"))
            return workspace_wayland(argv, false, false);
        if (argc == 5 && !strcmp(argv[2], "--workspace-reload"))
            return workspace_wayland(argv, false, true);
        if (argc == 6 && !strcmp(argv[2], "--workspace-template"))
            return workspace_wayland(argv, true, false);
    }
    if (argc >= 4 && argv[1][0] == '-') {
        char *compat[] = {
            argv[0], gaybar_bin, argv[1], argv[2], argv[3], argc >= 5 ? argv[4] : nullptr, nullptr};
        if (argc == 4 && !strcmp(argv[1], "--popups"))
            return popup_run(compat, false, nullptr);
        if ((argc == 4 || argc == 5) && !strcmp(argv[1], "--workspace-popup"))
            return popup_run(compat, true, argc == 5 ? argv[4] : nullptr);
        if (argc == 4 && !strcmp(argv[1], "--workspace"))
            return workspace_wayland(compat, false, false);
        if (argc == 4 && !strcmp(argv[1], "--workspace-reload"))
            return workspace_wayland(compat, false, true);
        if (argc == 5 && !strcmp(argv[1], "--workspace-template"))
            return workspace_wayland(compat, true, false);
    }
    CHECK(argc == 1);

    const char *font_env = getenv("GB_TEST_FONT_DIR");
    const char *font_dir = (font_env && font_env[0]) ? font_env : "";
    const char *mpd_env = getenv("GB_TEST_MPD");
    const char *mpd_bin = (mpd_env && mpd_env[0]) ? mpd_env : "mpd";
    const char *src_env = getenv("GB_TEST_SOURCE_DIR");
    char mpd_kdl[PATH_MAX];
    if (src_env && src_env[0])
        CHECK(snprintf(mpd_kdl, sizeof(mpd_kdl), "%s/examples/mpd.kdl", src_env) > 0);
    else
        CHECK(snprintf(mpd_kdl, sizeof(mpd_kdl), "examples/mpd.kdl") > 0);

    /* Compute both pixel-oracle reference hashes in parallel first */
    int rpipe[2][2];
    pid_t rpids[2];
    for (int i = 0; i < 2; ++i) {
        CHECK(!pipe2(rpipe[i], O_CLOEXEC));
        fflush(stdout);
        fflush(stderr);
        rpids[i] = fork();
        CHECK(rpids[i] >= 0);
        if (!rpids[i]) {
            CHECK(!close(rpipe[i][0]));
            char *args[] = {argv[0], gaybar_bin, (char *)font_dir, "--reference", nullptr};
            uint64_t h = i ? datetime_run_entry(4, args) : run_test_entry(4, args);
            CHECK(write(rpipe[i][1], &h, sizeof(h)) == (ssize_t)sizeof(h));
            _exit(0);
        }
        CHECK(!close(rpipe[i][1]));
    }
    for (int i = 0; i < 2; ++i) {
        uint64_t h = 0;
        int st = 0;
        CHECK(read(rpipe[i][0], &h, sizeof(h)) == (ssize_t)sizeof(h) && !close(rpipe[i][0]));
        CHECK(waitpid(rpids[i], &st, 0) == rpids[i] && WIFEXITED(st) && !WEXITSTATUS(st));
        if (i)
            precomputed_dt_ref = h;
        else
            precomputed_run_ref = h;
    }

    const struct e2e_case cases[] = {
        /* 0: run_test modes */
        {"run:main", 0, nullptr, nullptr, nullptr},
        {"run:early-stop", 0, "--early-stop", nullptr, nullptr},
        {"run:images", 0, "--images", img_probe, nullptr},
        {"run:mpd-art", 0, "--mpd-art", mpd_bin, nullptr},
        {"run:mpd-example", 0, "--mpd-example", mpd_bin, mpd_kdl},
        {"run:mpd-reload", 0, "--mpd-reload", mpd_bin, mpd_kdl},
        {"run:scale-policy", 0, "--scale-policy", nullptr, nullptr},
        {"run:scale-pressure", 0, "--scale-pressure", nullptr, nullptr},
        {"run:configure-wait", 0, "--configure-wait", nullptr, nullptr},
        {"run:configure-hotplug", 0, "--configure-hotplug", nullptr, nullptr},
        {"run:configure-supersede", 0, "--configure-supersede", nullptr, nullptr},
        {"run:configure-stop", 0, "--configure-stop", nullptr, nullptr},
        {"run:configure-retime", 0, "--configure-retime", nullptr, nullptr},
        {"run:configure-policy", 0, "--configure-policy", nullptr, nullptr},
        /* 1: datetime_run_test modes */
        {"datetime:frame", 1, nullptr, nullptr, nullptr},
        {"datetime:interval", 1, "--interval", nullptr, nullptr},
        {"datetime:color-isolation", 1, "--color-isolation", nullptr, nullptr},
        /* 2: frame_run_test */
        {"frame:run", 2, frm_probe, nullptr, nullptr},
        /* 3: input_run_test modes */
        {"input:probe", 3, inp_probe, nullptr, nullptr},
        {"input:fixed-density", 3, inp_probe, "--fixed-density", nullptr},
        {"input:mpd", 3, mpd_mod, mpd_bin, nullptr},
        /* 4: popup_run 21-stage E2E suite */
        {"input:popups", 4, nullptr, nullptr, nullptr},
        /* 5: Wave 2c host GSP2 + fallback + atomic regions + zero-memfd semantics E2E */
        {"run:wave2c-host", 5, nullptr, nullptr, nullptr},
        /* 6: Real live gaybar-render triband/fits/firewall/follower/fractional E2E */
        {"run:live-render-pipeline", 6, nullptr, nullptr, nullptr},
    };
    const size_t ncases = sizeof(cases) / sizeof(*cases);

    enum { MAX_JOBS = 6 };
    pid_t pids[32] = {};
    size_t active = 0, next = 0;
    while (next < ncases || active > 0) {
        while (next < ncases && active < MAX_JOBS) {
            fflush(stdout);
            fflush(stderr);
            pid_t child = fork();
            CHECK(child >= 0);
            if (!child) {
                const struct e2e_case *c = &cases[next];
                if (c->kind == 0) {
                    char *a[] = {argv[0],         gaybar_bin,        (char *)font_dir,
                                 (char *)c->flag, (char *)c->extra1, (char *)c->extra2,
                                 nullptr};
                    int ac = c->extra2 ? 6 : c->extra1 ? 5 : c->flag ? 4 : 3;
                    (void)run_test_entry(ac, a);
                } else if (c->kind == 1) {
                    char *a[] = {argv[0], gaybar_bin, (char *)font_dir, (char *)c->flag, nullptr};
                    (void)datetime_run_entry(c->flag ? 4 : 3, a);
                } else if (c->kind == 2) {
                    char *a[] = {argv[0], gaybar_bin, (char *)font_dir, (char *)c->flag, nullptr};
                    frame_run_entry(4, a);
                } else if (c->kind == 3) {
                    char *a[] = {argv[0],          gaybar_bin,        (char *)c->flag,
                                 (char *)font_dir, (char *)c->extra1, nullptr};
                    input_run_entry(c->extra1 ? 5 : 4, a);
                } else if (c->kind == 4) {
                    char pdir[] = "/tmp/gaybar-popups-XXXXXX";
                    CHECK(mkdtemp(pdir) != nullptr);
                    char *a[] = {argv[0], gaybar_bin, "--popups", (char *)font_dir, pdir, nullptr};
                    CHECK(popup_run(a, false, nullptr) == 0);
                    rm_tree_path(pdir);
                } else if (c->kind == 5) {
                    wave2c_e2e_entry(argv[0], font_dir);
                } else {
                    live_render_pipeline_e2e_entry(argv[0], font_dir);
                }
                exit(0);
            }
            pids[next++] = child;
            ++active;
        }
        int st = 0;
        pid_t done = waitpid(-1, &st, 0);
        CHECK(done > 0);
        --active;
        size_t idx = SIZE_MAX;
        for (size_t i = 0; i < next; ++i)
            if (pids[i] == done) {
                idx = i;
                break;
            }
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            fprintf(stderr, "wayland_run_suite_test: scenario %s failed (status=%d)\n",
                    idx < ncases ? cases[idx].name : "?", st);
            CHECK(false);
        }
    }
    puts("wayland_run_suite_test: all 24 end-to-end Wayland/provider/popup scenarios passed");
    return 0;
}
