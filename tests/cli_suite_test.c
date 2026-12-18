#include "app/configuration.h"
#include "app/inspect.h"
#include "app/preview.h"
#include "app/run.h"
#include "cli/args.h"
#include "cli/color.h"
#include "cli/completions.h"
#include "cli/diag.h"
#include "cli/help.h"
#include "cli/init.h"
#include "cli/suggest.h"
#include "config/export.h"
#include "config/prepared.h"
#include "config/templates.h"
#include "protocol/configuration.h"
#include "reactor/dispatch.h"
#include "reactor/reactor.h"
#include "reactor/ring.h"
#include "reactor/syscalls.h"
#include "scene/image.h"
#include "support.h"
#include "system/paths.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

/* -------------------------------------------------------------------------- *
 * 1. Command boundary status reporting (INT_MIN opaque & ordinary errno)     *
 * -------------------------------------------------------------------------- */

static int mock_reported_status;

static int mock_gb_inspect(const struct gb_inspect_options *options)
{
    (void)options;
    return mock_reported_status;
}

static int mock_gb_preview(const struct gb_preview_options *options)
{
    (void)options;
    return mock_reported_status;
}

static int mock_gb_run(const struct gb_run_options *options)
{
    CHECK(options->path && options->buffers);
    return mock_reported_status;
}

static int mock_gb_check_configuration(const struct gb_configuration_options *options)
{
    CHECK(options->input_limit && options->budget && options->timeout_ns);
    return mock_reported_status;
}

int command_entry(int argc, char **argv);
#define main command_entry
#define gb_inspect mock_gb_inspect
#define gb_preview mock_gb_preview
#define gb_run mock_gb_run
#define gb_check_configuration mock_gb_check_configuration
#include "main.c"
#undef gb_check_configuration
#undef gb_run
#undef gb_preview
#undef gb_inspect
#undef main

static void test_command_boundary_errors(void)
{
    FILE *capture = tmpfile();
    CHECK(capture != nullptr);
    int saved = dup(STDERR_FILENO);
    CHECK(saved >= 0 && dup2(fileno(capture), STDERR_FILENO) == STDERR_FILENO);
    struct sigaction previous;
    CHECK(sigaction(SIGPIPE, nullptr, &previous) == 0);
    gb_cli_set_color_when(GB_COLOR_WHEN_NEVER);
    gb_diag_reset();

    char *inspect[] = {"gaybar", "inspect", "memory", "1", nullptr};
    char *preview[] = {"gaybar", "preview", "--software-sdr", nullptr};
    char *configuration[] = {"gaybar", "check-config", "example.kdl", nullptr};
    char *run[] = {"gaybar", "run", "--software-sdr", "example.kdl", nullptr};
    mock_reported_status = INT_MIN;
    CHECK(command_entry(4, inspect) == 1 && command_entry(3, preview) == 1 &&
          command_entry(3, configuration) == 1 && command_entry(4, run) == 1);
    mock_reported_status = -ENOENT;
    CHECK(command_entry(4, inspect) == 1);

    CHECK(fflush(stderr) == 0 && dup2(saved, STDERR_FILENO) == STDERR_FILENO && close(saved) == 0);
    CHECK(sigaction(SIGPIPE, &previous, nullptr) == 0 && fseek(capture, 0, SEEK_SET) == 0);
    char output[1024] = {};
    size_t n = fread(output, 1, sizeof(output) - 1, capture);
    CHECK(n > 0 && !ferror(capture) && fclose(capture) == 0);
    CHECK(strstr(output, "module error (-2147483648)") != nullptr &&
          strstr(output, "renderer error (-2147483648)") != nullptr &&
          strstr(output, "(-2)") != nullptr);
    CHECK(strstr(output, "native error (-2147483648)") != nullptr);
    gb_cli_set_color_when(GB_COLOR_WHEN_AUTO);
    gb_diag_reset();
}

/* -------------------------------------------------------------------------- *
 * 2. Pure in-process unit checks (typo matcher, units, TTY sanitizer, spans) *
 * -------------------------------------------------------------------------- */

static void test_suggest_and_units(void)
{
    static const char *const cmds[] = {"run", "check", "reload", "inspect", "init", "completions"};
    CHECK(gb_cli_edit_distance("chck", 4, "check", 5) == 1);
    CHECK(gb_cli_edit_distance("relaod", 6, "reload", 6) == 1);
    CHECK(strcmp(gb_cli_suggest("chck", cmds, 6), "check") == 0);
    CHECK(strcmp(gb_cli_suggest("relaod", cmds, 6), "reload") == 0);
    CHECK(strcmp(gb_cli_suggest("inspec", cmds, 6), "inspect") == 0);
    CHECK(gb_cli_suggest("completely-unrelated-token", cmds, 6) == nullptr);

    static const char *const opts[] = {"--config", "--output", "--winners", "--no-preflight"};
    CHECK(strcmp(gb_cli_suggest("--outptu", opts, 4), "--output") == 0);
    CHECK(strcmp(gb_cli_suggest("--outp", opts, 4), "--output") == 0);
    CHECK(strcmp(gb_cli_suggest("--winnrs", opts, 4), "--winners") == 0);

    uint64_t val = 0;
    CHECK(gb_parse_size_bytes(GB_BYTES_LITERAL("64MiB"), false, &val) == 0 &&
          val == (UINT64_C(64) << 20));
    CHECK(gb_parse_size_bytes(GB_BYTES_LITERAL("1.5MiB"), true, &val) == 0 && val == 1572864u);
    CHECK(gb_parse_size_bytes(GB_BYTES_LITERAL("512kib"), true, &val) == 0 && val == 524288u);
    CHECK(gb_parse_size_bytes(GB_BYTES_LITERAL("512kib"), false, &val) == -EINVAL);
    CHECK(gb_parse_size_bytes(GB_BYTES_LITERAL("1.5B"), true, &val) == -ERANGE);
    CHECK(gb_parse_size_bytes(GB_BYTES_LITERAL("99999999999999999999GiB"), true, &val) == -ERANGE);

    CHECK(gb_parse_duration_ns(GB_BYTES_LITERAL("5s"), false, &val) == 0 &&
          val == UINT64_C(5'000'000'000));
    CHECK(gb_parse_duration_ns(GB_BYTES_LITERAL("250ms"), true, &val) == 0 &&
          val == UINT64_C(250'000'000));
    CHECK(gb_parse_duration_ns(GB_BYTES_LITERAL("1.5s"), true, &val) == 0 &&
          val == UINT64_C(1'500'000'000));
    CHECK(gb_parse_duration_ns(GB_BYTES_LITERAL("2M"), true, &val) == 0 &&
          val == UINT64_C(120'000'000'000));
    CHECK(gb_parse_duration_ns(GB_BYTES_LITERAL("0.5ns"), true, &val) == -ERANGE);

    char *bad_asset = nullptr;
    CHECK(gb_bundle_asset_path(nullptr, &bad_asset) == -EINVAL);
    CHECK(gb_bundle_asset_path("", &bad_asset) == -EINVAL);
    CHECK(gb_bundle_asset_path("/etc/passwd", &bad_asset) == -EINVAL);
    CHECK(gb_bundle_asset_path("../escape", &bad_asset) == -EINVAL);
    CHECK(gb_bundle_asset_path("workspace/../escape", &bad_asset) == -EINVAL);
}

static void test_tty_sanitizer_and_ring_diag(void)
{
    static const uint8_t payload[] = "ok\t🌙\x1b]52;c;evil\x07\rspoof\xc2\x9b"
                                     "31m\xe2\x80\xae"
                                     "bidi\xe2\x80\x8b"
                                     "zw\xff";
    struct gb_bytes raw = {payload, (uint32_t)(sizeof(payload) - 1)};

    char *tty_buf = nullptr, *pipe_buf = nullptr;
    size_t tty_len = 0, pipe_len = 0;

    FILE *f_tty = open_memstream(&tty_buf, &tty_len);
    CHECK(f_tty != nullptr);
    gb_term_write_sanitized(f_tty, raw, true);
    CHECK(fclose(f_tty) == 0);
    CHECK(memchr(tty_buf, '\x1b', tty_len) == nullptr);
    CHECK(memchr(tty_buf, '\x07', tty_len) == nullptr);
    CHECK(memchr(tty_buf, '\r', tty_len) == nullptr);
    CHECK(strstr(tty_buf, "ok\t🌙") != nullptr);
    CHECK(strstr(tty_buf, "\\x1B]52;c;evil\\x07\\x0Dspoof") != nullptr);
    CHECK(strstr(tty_buf, "\\u{009B}") != nullptr);
    CHECK(strstr(tty_buf, "\\u{202E}") != nullptr);
    CHECK(strstr(tty_buf, "\\u{200B}") != nullptr);
    CHECK(strstr(tty_buf, "\\xFF") != nullptr);
    free(tty_buf);

    FILE *f_pipe = open_memstream(&pipe_buf, &pipe_len);
    CHECK(f_pipe != nullptr);
    gb_term_write_sanitized(f_pipe, raw, false);
    CHECK(fclose(f_pipe) == 0);
    CHECK(pipe_len == raw.length && memcmp(pipe_buf, raw.data, raw.length) == 0);
    free(pipe_buf);

    FILE *cap = tmpfile();
    CHECK(cap != nullptr);
    int saved_err = dup(STDERR_FILENO);
    CHECK(saved_err >= 0 && dup2(fileno(cap), STDERR_FILENO) == STDERR_FILENO);
    gb_cli_set_color_when(GB_COLOR_WHEN_NEVER);
    gb_diag_reset();

    struct gb_ring_diagnostic d_probe = {
        .stage = GB_RING_PROBE, .error = -ENOTSUP, .missing_opcode = IORING_OP_OPENAT2};
    gb_diag_ring_refusal("run", &d_probe);
    CHECK(gb_diag_was_emitted());

    struct gb_ring_diagnostic d_setup = {.stage = GB_RING_SETUP, .error = -EPERM};
    gb_diag_ring_refusal("check", &d_setup);

    CHECK(fflush(stderr) == 0 && dup2(saved_err, STDERR_FILENO) == STDERR_FILENO &&
          close(saved_err) == 0);
    CHECK(fseek(cap, 0, SEEK_SET) == 0);
    char diag_out[2048] = {};
    size_t n = fread(diag_out, 1, sizeof(diag_out) - 1, cap);
    CHECK(n > 0 && fclose(cap) == 0);
    CHECK(strstr(diag_out, "IORING_OP_OPENAT2") != nullptr);
    CHECK(strstr(diag_out, "kernel.io_uring_disabled") != nullptr);
    gb_cli_set_color_when(GB_COLOR_WHEN_AUTO);
    gb_diag_reset();
}

static struct gb_declarations *compile_source(struct gb_bytes src)
{
    int fd = -1;
    struct gb_schema_error err = {};
    CHECK(gb_declarations_prepare_file(&fd, src, 16u << 20, &err) == 0 && fd >= 0);
    struct gb_declarations *d = nullptr;
    CHECK(gb_declarations_map_trusted(&d, fd, 16u << 20) == 0 && d != nullptr);
    CHECK(close(fd) == 0);
    return d;
}

static void test_line_index_and_provenance(void)
{
    static const char sample[] = "schema 1\n"
                                 "theme font_size=14 foreground=\"#eaf0f8\"\n"
                                 "view main type=text text=\"é編🌙\"\n"
                                 "output view=main edge=top height=28 { style font_size=12 }\n"
                                 "output height=34 scale=1.5 { match name=DP-* make=LG* }\n"
                                 "output height=40 {\n"
                                 "    match name=DP-1 description=\"é編🌙\"\n"
                                 "    style font_size=16\n"
                                 "}\n";

    struct gb_bytes raw = {(const uint8_t *)sample, (uint32_t)strlen(sample)};
    struct gb_line_index idx = {};
    CHECK(gb_line_index_init(&idx, raw, 8) == -ENOSPC && !idx.lines);
    CHECK(gb_line_index_init(&idx, raw, 4096) == 0 && idx.count == 10);

    for (uint32_t a = 0; a <= raw.length; a += 7) {
        uint32_t b = a + 11 <= raw.length ? a + 11 : raw.length;
        struct gb_source_span s1 = {}, s2 = {};
        CHECK(gb_line_index_locate(&idx, a, b, &s1) == 0);
        CHECK(gb_source_locate(raw, a, b, &s2) == 0);
        CHECK(s1.start.line == s2.start.line && s1.start.column == s2.start.column);
        CHECK(s1.end.line == s2.end.line && s1.end.column == s2.end.column);
    }

    const char *moon = strstr(sample, "🌙");
    CHECK(moon != nullptr);
    uint32_t moon_off = (uint32_t)(moon - sample);
    struct gb_source_span mspan = {};
    CHECK(gb_line_index_locate(&idx, moon_off, moon_off + 4, &mspan) == 0);
    CHECK(mspan.start.line == 3 && mspan.start.column == 29 && mspan.end.column == 30);

    struct gb_declarations *d = compile_source(GB_BYTES_LITERAL(sample));
    struct gb_glob_workspace *ws = nullptr;
    struct gb_output_effective eff = {};
    struct gb_output_identity id = {.name = GB_BYTES_LITERAL("DP-1"),
                                    .description = GB_BYTES_LITERAL("é編🌙"),
                                    .make = GB_BYTES_LITERAL("LG Display")};
    CHECK(gb_declarations_resolve(d, GB_BYTES_LITERAL("main"), &id, &ws, 1u << 20, &eff) == 0);

    struct gb_output_winner w_view = {}, w_height = {}, w_scale = {}, w_layer = {};
    CHECK(gb_output_winner_inspect(&eff, GB_WIN_VIEW, &w_view) == 0);
    CHECK(w_view.from_rule && w_view.rule.rule == 0 &&
          w_view.rule.specificity == GB_RULE_UNIVERSAL);

    CHECK(gb_output_winner_inspect(&eff, GB_WIN_SCALE, &w_scale) == 0);
    CHECK(w_scale.from_rule && w_scale.rule.rule == 1 &&
          w_scale.rule.specificity == GB_RULE_PATTERN);
    CHECK(w_scale.rule.patterns[0].length == 4 &&
          !memcmp(w_scale.rule.patterns[0].data, "DP-*", 4));

    CHECK(gb_output_winner_inspect(&eff, GB_WIN_HEIGHT, &w_height) == 0);
    CHECK(w_height.from_rule && w_height.rule.rule == 2 &&
          w_height.rule.specificity == GB_RULE_EXACT);
    struct gb_source_span hspan = {};
    CHECK(gb_line_index_locate(&idx, w_height.field_start, w_height.field_end, &hspan) == 0);
    CHECK(hspan.start.line == 6);

    CHECK(gb_output_winner_inspect(&eff, GB_WIN_LAYER, &w_layer) == 0);
    CHECK(!w_layer.from_rule && w_layer.rule.rule == GB_SCHEMA_NONE);

    CHECK(eff.style_count == 3);
    struct gb_style_layer_info s0 = {}, s1_info = {}, s2_info = {};
    CHECK(gb_output_style_inspect(&eff, 0, &s0) == 0 && s0.is_theme);
    CHECK(gb_output_style_inspect(&eff, 1, &s1_info) == 0 && !s1_info.is_theme &&
          s1_info.rule.rule == 0);
    CHECK(gb_output_style_inspect(&eff, 2, &s2_info) == 0 && !s2_info.is_theme &&
          s2_info.rule.rule == 2);

    gb_output_effective_destroy(&eff);
    gb_glob_workspace_destroy(&ws);
    gb_declarations_destroy(&d);
    gb_line_index_destroy(&idx);
}

/* -------------------------------------------------------------------------- *
 * 3. Shared process & filesystem helpers                                     *
 * -------------------------------------------------------------------------- */

static char *resolve_gaybar_binary(int argc, char **argv)
{
    if (argc >= 2 && argv[1] && *argv[1])
        return strdup(argv[1]);

    char cand[PATH_MAX];
    const char *env_dir = getenv("GB_TEST_BUILD_DIR");
    if (env_dir && *env_dir) {
        (void)gb_test_build_path(cand, sizeof(cand), "gaybar");
        if (access(cand, X_OK) == 0)
            return strdup(cand);
    }

    char self[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n > 0) {
        self[n] = '\0';
        char *slash = strrchr(self, '/');
        if (slash) {
            *slash = '\0';
            int w = snprintf(cand, sizeof(cand), "%s/../gaybar", self);
            if (w > 0 && (size_t)w < sizeof(cand) && access(cand, X_OK) == 0)
                return strdup(cand);
            w = snprintf(cand, sizeof(cand), "%s/gaybar", self);
            if (w > 0 && (size_t)w < sizeof(cand) && access(cand, X_OK) == 0)
                return strdup(cand);
        }
    }

    (void)gb_test_build_path(cand, sizeof(cand), "gaybar");
    if (access(cand, X_OK) == 0)
        return strdup(cand);
    return nullptr;
}

static int run_cli_env(const char *bin, char *const *args, char *const *envp, char *out_buf,
                       size_t out_cap, char *err_buf, size_t err_cap)
{
    int out_pipe[2], err_pipe[2];
    CHECK(pipe2(out_pipe, O_CLOEXEC) == 0 && pipe2(err_pipe, O_CLOEXEC) == 0);
    posix_spawn_file_actions_t fa;
    CHECK(posix_spawn_file_actions_init(&fa) == 0);
    CHECK(posix_spawn_file_actions_adddup2(&fa, out_pipe[1], STDOUT_FILENO) == 0);
    CHECK(posix_spawn_file_actions_adddup2(&fa, err_pipe[1], STDERR_FILENO) == 0);
    pid_t pid = 0;
    CHECK(posix_spawn(&pid, bin, &fa, nullptr, args, envp ? envp : environ) == 0);
    CHECK(posix_spawn_file_actions_destroy(&fa) == 0);
    CHECK(close(out_pipe[1]) == 0 && close(err_pipe[1]) == 0);

    size_t olen = 0, elen = 0;
    while (olen + 1 < out_cap) {
        ssize_t r = read(out_pipe[0], out_buf + olen, out_cap - 1 - olen);
        if (r <= 0)
            break;
        olen += (size_t)r;
    }
    out_buf[olen] = '\0';
    while (elen + 1 < err_cap) {
        ssize_t r = read(err_pipe[0], err_buf + elen, err_cap - 1 - elen);
        if (r <= 0)
            break;
        elen += (size_t)r;
    }
    err_buf[elen] = '\0';
    CHECK(close(out_pipe[0]) == 0 && close(err_pipe[0]) == 0);
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status));
    return WEXITSTATUS(status);
}

static int run_cli(const char *bin, char *const *args, char *out_buf, size_t out_cap, char *err_buf,
                   size_t err_cap)
{
    return run_cli_env(bin, args, environ, out_buf, out_cap, err_buf, err_cap);
}

static void write_text_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    size_t n = strlen(text);
    CHECK(fd >= 0 && write(fd, text, n) == (ssize_t)n && close(fd) == 0);
}

static void remove_tree_recursive(const char *dir)
{
    int root = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root < 0)
        return;
    DIR *d = fdopendir(root);
    if (!d) {
        (void)close(root);
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) != nullptr) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        struct stat st;
        if (fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode)) {
            char sub[512];
            (void)snprintf(sub, sizeof(sub), "%s/%s", dir, e->d_name);
            CHECK(fchmodat(dirfd(d), e->d_name, 0700, 0) == 0);
            remove_tree_recursive(sub);
        } else {
            (void)unlinkat(dirfd(d), e->d_name, 0);
        }
    }
    (void)closedir(d);
    (void)rmdir(dir);
}

static void copy_binary_file(const char *src, const char *dst, mode_t mode)
{
    int sfd = open(src, O_RDONLY | O_CLOEXEC);
    int dfd = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    CHECK(sfd >= 0 && dfd >= 0);
    uint8_t buf[65536];
    for (;;) {
        ssize_t n = read(sfd, buf, sizeof(buf));
        CHECK(n >= 0);
        if (n == 0)
            break;
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(dfd, buf + off, (size_t)(n - off));
            CHECK(w > 0);
            off += w;
        }
    }
    CHECK(close(sfd) == 0 && close(dfd) == 0);
}

static void link_or_copy_file(const char *src, const char *dst, mode_t mode)
{
    if (link(src, dst) == 0)
        return;
    copy_binary_file(src, dst, mode);
}

static char *prepare_workspace_test_bin(const char *bin, const char *tmp_root)
{
    char real_exe[PATH_MAX];
    CHECK(realpath(bin, real_exe) != nullptr);
    char *slash = strrchr(real_exe, '/');
    CHECK(slash != nullptr);
    *slash = '\0';

    char probe_disk[4200], probe_fw[4200], probe_img[4200];
    (void)snprintf(probe_disk, sizeof(probe_disk), "%s/workspace/workspace.ext4", real_exe);
    (void)snprintf(probe_fw, sizeof(probe_fw), "%s/workspace/fw_jump.bin", real_exe);
    (void)snprintf(probe_img, sizeof(probe_img), "%s/workspace/Image", real_exe);
    if (access(probe_disk, R_OK) == 0 && access(probe_fw, R_OK) == 0 &&
        access(probe_img, R_OK) == 0) {
        return strdup(bin);
    }

    char mirror[512], ws_dir[544], mod_dst_dir[544], mod_src_dir[4200], mirror_bin[544];
    (void)snprintf(mirror, sizeof(mirror), "%s/ws-bundle", tmp_root);
    (void)snprintf(ws_dir, sizeof(ws_dir), "%s/workspace", mirror);
    (void)snprintf(mod_dst_dir, sizeof(mod_dst_dir), "%s/modules", mirror);
    (void)snprintf(mod_src_dir, sizeof(mod_src_dir), "%s/modules", real_exe);
    CHECK(mkdir(mirror, 0755) == 0 && mkdir(ws_dir, 0755) == 0 && mkdir(mod_dst_dir, 0755) == 0);

    DIR *d = opendir(real_exe);
    CHECK(d != nullptr);
    struct dirent *e;
    while ((e = readdir(d)) != nullptr) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") ||
            !strcmp(e->d_name, "workspace") || !strcmp(e->d_name, "modules"))
            continue;
        char src_ent[4400], dst_ent[900];
        int n1 = snprintf(src_ent, sizeof(src_ent), "%s/%s", real_exe, e->d_name);
        int n2 = snprintf(dst_ent, sizeof(dst_ent), "%s/%s", mirror, e->d_name);
        CHECK(n1 > 0 && (size_t)n1 < sizeof(src_ent) && n2 > 0 && (size_t)n2 < sizeof(dst_ent));
        if (!strcmp(e->d_name, "gaybar"))
            copy_binary_file(src_ent, dst_ent, 0755);
        else
            CHECK(symlink(src_ent, dst_ent) == 0);
    }
    CHECK(closedir(d) == 0);

    /* Materialize module .wasm files inside mirror/modules for openat2(RESOLVE_BENEATH). */
    DIR *md = opendir(mod_src_dir);
    CHECK(md != nullptr);
    while ((e = readdir(md)) != nullptr) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        char src_m[4500], dst_m[900];
        int n1 = snprintf(src_m, sizeof(src_m), "%s/%s", mod_src_dir, e->d_name);
        int n2 = snprintf(dst_m, sizeof(dst_m), "%s/%s", mod_dst_dir, e->d_name);
        CHECK(n1 > 0 && (size_t)n1 < sizeof(src_m) && n2 > 0 && (size_t)n2 < sizeof(dst_m));
        link_or_copy_file(src_m, dst_m, 0444);
    }
    CHECK(closedir(md) == 0);

    char fw_path[600], img_path[600], disk_path[600];
    (void)snprintf(fw_path, sizeof(fw_path), "%s/fw_jump.bin", ws_dir);
    (void)snprintf(img_path, sizeof(img_path), "%s/Image", ws_dir);
    (void)snprintf(disk_path, sizeof(disk_path), "%s/workspace.ext4", ws_dir);

    uint8_t page[4096];
    memset(page, 0xA5, sizeof(page));
    int fd = open(fw_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0444);
    CHECK(fd >= 0 && write(fd, page, sizeof(page)) == (ssize_t)sizeof(page) && close(fd) == 0);
    fd = open(img_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0444);
    CHECK(fd >= 0 && write(fd, page, sizeof(page)) == (ssize_t)sizeof(page) && close(fd) == 0);

    fd = open(disk_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0444);
    CHECK(fd >= 0 && ftruncate(fd, 64 * 1024 * 1024) == 0);
    memcpy(page, "SEED_SUPERBLOCK_V1", 18);
    CHECK(pwrite(fd, page, sizeof(page), 0) == (ssize_t)sizeof(page));
    CHECK(pwrite(fd, page, sizeof(page), 32 * 1024 * 1024) == (ssize_t)sizeof(page));
    CHECK(close(fd) == 0);

    (void)snprintf(mirror_bin, sizeof(mirror_bin), "%s/gaybar", mirror);
    return strdup(mirror_bin);
}

static unsigned count_lines(const char *s)
{
    unsigned n = 0;
    for (const char *p = s; *p; ++p)
        if (*p == '\n')
            ++n;
    return n;
}

/* -------------------------------------------------------------------------- *
 * 4. Configuration preflight & provenance CLI checks                         *
 * -------------------------------------------------------------------------- */

static void test_configuration_preflight(const char *bin, const char *tmp)
{
    char cfg_ok[320], cfg_bad_style[320], cfg_bad_grid[320], cfg_bad_wasm[320],
        cfg_bad_autohide[320], cfg_missing_vol[320];

    (void)snprintf(cfg_ok, sizeof(cfg_ok), "%s/ok.kdl", tmp);
    write_text_file(
        cfg_ok, "schema 1\n"
                "runtime renderer=skia-software-sdr\n"
                "theme font_size=13 foreground=\"#eaf0f8\" background=\"#161a22\"\n"
                "provider mem module=\"bundle:modules/memory.wasm\" {\n"
                "    (array)imports bar.monotonic_ns\n"
                "    config interval=\"1s\"\n"
                "    grants {\n"
                "        stats kind=snapshot { config path=\"/proc/meminfo\" max_bytes=65536 }\n"
                "        schedule kind=timer\n"
                "    }\n"
                "}\n"
                "view main layout=row {\n"
                "    text {\n"
                "        source provider=mem table=summary row=0\n"
                "        parts { - column=used fallback=- }\n"
                "    }\n"
                "}\n"
                "output view=main height=30\n"
                "output height=34 { match name=DP-* }\n"
                "output height=38 {\n"
                "    match name=DP-1\n"
                "    style font_size=15\n"
                "}\n");

    char out[16384], err[4096];
    char *ok_args[] = {(char *)bin, "check-config", cfg_ok, "--output", "DP-1", nullptr};
    CHECK(run_cli(bin, ok_args, out, sizeof(out), err, sizeof(err)) == 0);
    CHECK(strstr(out, "Declaration structure valid:") != nullptr);
    CHECK(strstr(out, "Resolved bar 'main': view 'main', edge top, height 38") != nullptr);
    CHECK(strstr(out, "Winning declarations:") != nullptr);
    CHECK(strstr(out, "outputs[2] (exact match: name=\"DP-1\")") != nullptr);
    CHECK(strstr(out, "Style cascade (2 layers, weak to strong):") != nullptr);
    CHECK(strstr(out, "Preflight valid: 1/1 providers AOT-compiled") != nullptr);

    char *nw_args[] = {(char *)bin, "check-config", cfg_ok, "--output",
                       "DP-1",      "--no-winners", nullptr};
    CHECK(run_cli(bin, nw_args, out, sizeof(out), err, sizeof(err)) == 0);
    CHECK(strstr(out, "Winning declarations:") == nullptr &&
          strstr(out, "Preflight valid:") != nullptr);

    (void)snprintf(cfg_bad_style, sizeof(cfg_bad_style), "%s/cfg-bad-style.kdl", tmp);
    write_text_file(cfg_bad_style, "schema 1\n"
                                   "theme nonexistent_style_prop=42\n"
                                   "view main type=text text=hi\n"
                                   "output view=main height=30\n");
    char *bs_args[] = {(char *)bin, "check-config", cfg_bad_style, nullptr};
    CHECK(run_cli(bin, bs_args, out, sizeof(out), err, sizeof(err)) == 1);
    CHECK(strstr(err, "unsupported or invalid presentation style property") != nullptr);

    char *bs_skip[] = {(char *)bin, "check-config", cfg_bad_style, "--no-preflight", nullptr};
    CHECK(run_cli(bin, bs_skip, out, sizeof(out), err, sizeof(err)) == 0);

    (void)snprintf(cfg_bad_grid, sizeof(cfg_bad_grid), "%s/grid-and-popup.kdl", tmp);
    write_text_file(cfg_bad_grid, "schema 1\n"
                                  "view main layout=grid { overlay { scroll { text x } } }\n"
                                  "output view=main height=30\n");
    char *bg_ok_args[] = {(char *)bin, "check-config", cfg_bad_grid, nullptr};
    CHECK(run_cli(bin, bg_ok_args, out, sizeof(out), err, sizeof(err)) == 0);

    write_text_file(cfg_bad_grid, "schema 1\n"
                                  "view main layout=popup { text x }\n"
                                  "output view=main height=30\n");
    char *bg_args[] = {(char *)bin, "check-config", cfg_bad_grid, nullptr};
    CHECK(run_cli(bin, bg_args, out, sizeof(out), err, sizeof(err)) == 1);
    CHECK(strstr(err, "unsupported container layout kind") != nullptr);

    (void)snprintf(cfg_bad_wasm, sizeof(cfg_bad_wasm), "%s/bad-wasm.kdl", tmp);
    write_text_file(cfg_bad_wasm, "schema 1\n"
                                  "provider bad module=\"bundle:modules/does-not-exist.wasm\"\n"
                                  "view main type=text text=x\n"
                                  "output view=main height=30\n");
    char *bw_args[] = {(char *)bin, "check-config", cfg_bad_wasm, nullptr};
    CHECK(run_cli(bin, bw_args, out, sizeof(out), err, sizeof(err)) == 1);
    CHECK(strstr(err, "cannot open provider WebAssembly module") != nullptr);

    (void)snprintf(cfg_bad_autohide, sizeof(cfg_bad_autohide), "%s/autohide-and-edge.kdl", tmp);
    write_text_file(
        cfg_bad_autohide,
        "schema 1\n"
        "provider clock module=\"bundle:modules/datetime.wasm\" {\n"
        "    (array)imports bar.calendar\n"
        "    config sampling=interval minimum_interval=\"1s\" { formats { local pattern=HH:mm } }\n"
        "    grants {\n"
        "        time kind=clock { config timezone=#true locale=#true }\n"
        "        changes kind=clock { config timezone=#true locale=#true }\n"
        "    }\n"
        "}\n"
        "provider tray module=\"bundle:modules/tray.wasm\" {\n"
        "    (array)imports bar.monotonic_ns\n"
        "    grants {\n"
        "        bus kind=bus { config service=status-notifier menus=#true }\n"
        "        schedule kind=timer\n"
        "        pixels kind=image-decode { config theme=hicolor }\n"
        "    }\n"
        "}\n"
        "view main type=text text=x\n"
        "output view=main height=30 { autohide enabled=#true reveal_delay=\"80ms\" "
        "hide_delay=\"500ms\" }\n");
    char *ah_ok_args[] = {(char *)bin, "check-config", cfg_bad_autohide, nullptr};
    CHECK(run_cli(bin, ah_ok_args, out, sizeof(out), err, sizeof(err)) == 0);

    write_text_file(cfg_bad_autohide,
                    "schema 1\n"
                    "view main type=text text=x\n"
                    "output view=main edge=top width=200 height=30 exclusive_edge=bottom\n");
    char *ba_args[] = {(char *)bin, "check-config", cfg_bad_autohide, nullptr};
    CHECK(run_cli(bin, ba_args, out, sizeof(out), err, sizeof(err)) == 1);
    CHECK(strstr(err, "exclusive_edge") != nullptr);

    (void)snprintf(cfg_missing_vol, sizeof(cfg_missing_vol), "%s/missing-vol.kdl", tmp);
    write_text_file(
        cfg_missing_vol,
        "schema 1\n"
        "provider mem module=\"bundle:modules/memory.wasm\" {\n"
        "    (array)imports bar.monotonic_ns\n"
        "    grants { stats kind=snapshot { config path=uncreated.snap max_bytes=4096 } }\n"
        "}\n"
        "view main type=text text=x\n"
        "output view=main height=30\n");
    char *mv_strict[] = {(char *)bin, "check-config", cfg_missing_vol, nullptr};
    CHECK(run_cli(bin, mv_strict, out, sizeof(out), err, sizeof(err)) == 1);
    char *mv_allow[] = {(char *)bin, "check-config", cfg_missing_vol, "--allow-missing-files",
                        nullptr};
    CHECK(run_cli(bin, mv_allow, out, sizeof(out), err, sizeof(err)) == 0);
}

/* -------------------------------------------------------------------------- *
 * 5. CLI UX, two-tier help, XDG discovery, templates, workspace & sockets    *
 * -------------------------------------------------------------------------- */

/* Shipped KDL files are standalone. Test identical definitions in the
 * embedded artifacts, including all actions, properties and row bindings. */
static struct gb_bytes template_view(struct gb_bytes source, const char *name)
{
    const char *start = strstr((const char *)source.data, name);
    CHECK(start);
    const char *end = strstr(start + 1, "\n}\n");
    CHECK(end);
    return (struct gb_bytes){(const uint8_t *)start, (uint32_t)(end + 2 - start)};
}
static void check_template_material_surfaces(enum gb_config_template kind)
{
    struct gb_declarations *decls = compile_source(gb_config_template_source(kind));
    const struct gb_config *config = gb_declarations_input(decls);
    unsigned surfaces = 0;
    for (uint32_t i = 0; i < gb_declarations_node_count(decls); ++i) {
        uint32_t style = gb_declarations_node(decls, i)->style, property;
        if (style == GB_SCHEMA_NONE)
            continue;
        int found = gb_config_find(config, style, GB_BYTES_LITERAL("glass"), &property);
        if (found == -ENOENT)
            continue;
        CHECK(!found);
        ++surfaces;
        CHECK(
            gb_config_find(config, style, GB_BYTES_LITERAL("background"), &property) == -ENOENT &&
            gb_config_find(config, style, GB_BYTES_LITERAL("border_width"), &property) == -ENOENT &&
            gb_config_find(config, style, GB_BYTES_LITERAL("border_color"), &property) == -ENOENT);
    }
    CHECK(surfaces > 0);
    gb_declarations_destroy(&decls);
}

static void test_cli_ux_and_templates(const char *bin, const char *tmp)
{
    char out[32768], err[16384];

    char *h_short[] = {(char *)bin, "-h", nullptr};
    CHECK(run_cli(bin, h_short, out, sizeof(out), err, sizeof(err)) == 0 && err[0] == '\0');
    unsigned short_lines = count_lines(out);
    CHECK(short_lines >= 15 && short_lines <= 32);
    CHECK(strstr(out, "Usage:") != nullptr && strstr(out, "Run 'gaybar --help'") != nullptr);

    char *h_long[] = {(char *)bin, "--help", nullptr};
    CHECK(run_cli(bin, h_long, out, sizeof(out), err, sizeof(err)) == 0 && err[0] == '\0');
    CHECK(count_lines(out) > short_lines + 15);
    CHECK(strstr(out, "Configuration Discovery:") != nullptr);
    CHECK(strstr(out, "64 MiB") != nullptr);
    CHECK(strstr(out, "67108864") == nullptr && strstr(out, "16777216") == nullptr &&
          strstr(out, "1048576") == nullptr);

    static const char *const subcmds[] = {"run",     "check", "check-config", "reload",
                                          "inspect", "init",  "preview",      "completions"};
    for (size_t i = 0; i < sizeof(subcmds) / sizeof(subcmds[0]); ++i) {
        char *sh[] = {(char *)bin, (char *)subcmds[i], "-h", nullptr};
        CHECK(run_cli(bin, sh, out, sizeof(out), err, sizeof(err)) == 0 &&
              strstr(out, "Usage:") != nullptr);
        char *lh[] = {(char *)bin, (char *)subcmds[i], "--help", nullptr};
        CHECK(run_cli(bin, lh, out, sizeof(out), err, sizeof(err)) == 0 &&
              strstr(out, "Usage:") != nullptr);
        CHECK(strstr(out, "67108864") == nullptr && strstr(out, "16777216") == nullptr &&
              strstr(out, "1048576") == nullptr);
    }

    char *ver_short[] = {(char *)bin, "-V", nullptr};
    CHECK(run_cli(bin, ver_short, out, sizeof(out), err, sizeof(err)) == 0 &&
          strstr(out, "gaybar 0.1.0") != nullptr);

    char *bad_cmd[] = {(char *)bin, "chck", nullptr};
    CHECK(run_cli(bin, bad_cmd, out, sizeof(out), err, sizeof(err)) == 2 &&
          strstr(err, "'check'") != nullptr);

    char *bad_opt[] = {(char *)bin, "check", "--outpt", "DP-1", nullptr};
    CHECK(run_cli(bin, bad_opt, out, sizeof(out), err, sizeof(err)) == 2 &&
          strstr(err, "'--output'") != nullptr);

    char *bad_topic[] = {(char *)bin, "inspect", "sttaus", nullptr};
    CHECK(run_cli(bin, bad_topic, out, sizeof(out), err, sizeof(err)) == 2 &&
          strstr(err, "'status'") != nullptr);

    char *kdl_pos[] = {(char *)bin, "bar.kdl", nullptr};
    CHECK(run_cli(bin, kdl_pos, out, sizeof(out), err, sizeof(err)) == 2 &&
          strstr(err, "gaybar run bar.kdl") != nullptr);

    char *color_on[] = {(char *)bin, "--color=always", "chck", nullptr};
    CHECK(run_cli(bin, color_on, out, sizeof(out), err, sizeof(err)) == 2 &&
          strchr(err, '\x1b') != nullptr);

    char *force_env[] = {"CLICOLOR_FORCE=1", "TERM=xterm-256color", nullptr};
    CHECK(run_cli_env(bin, bad_cmd, force_env, out, sizeof(out), err, sizeof(err)) == 2 &&
          strchr(err, '\x1b') != nullptr);

    char *nocolor_env[] = {"NO_COLOR=1", "CLICOLOR_FORCE=1", "TERM=xterm-256color", nullptr};
    CHECK(run_cli_env(bin, bad_cmd, nocolor_env, out, sizeof(out), err, sizeof(err)) == 2 &&
          strchr(err, '\x1b') == nullptr);

    char *color_never[] = {(char *)bin, "--color=never", "chck", nullptr};
    CHECK(run_cli_env(bin, color_never, force_env, out, sizeof(out), err, sizeof(err)) == 2 &&
          strchr(err, '\x1b') == nullptr);

    char xdg_home[256];
    (void)snprintf(xdg_home, sizeof(xdg_home), "%s/xdg", tmp);
    CHECK(setenv("XDG_CONFIG_HOME", xdg_home, 1) == 0);

    char *chk_zero[] = {(char *)bin, "check", nullptr};
    CHECK(run_cli(bin, chk_zero, out, sizeof(out), err, sizeof(err)) == 0);
    CHECK(strstr(out, "Declaration structure valid:") != nullptr &&
          strstr(out, "Preflight valid:") != nullptr &&
          strstr(err, "verified built-in default configuration") != nullptr);

    char *init_default[] = {(char *)bin, "init", nullptr};
    CHECK(run_cli(bin, init_default, out, sizeof(out), err, sizeof(err)) == 0 &&
          strstr(out, "Created '") != nullptr);
    CHECK(run_cli(bin, init_default, out, sizeof(out), err, sizeof(err)) == 1 &&
          strstr(err, "already exists") != nullptr && strstr(err, "--force") != nullptr);

    char *init_min[] = {(char *)bin, "init", "-f", "-t", "minimal", nullptr};
    CHECK(run_cli(bin, init_min, out, sizeof(out), err, sizeof(err)) == 0);
    char *chk_units[] = {(char *)bin,     "check", "-oDP-1", "--winners", "--budget-bytes=128MiB",
                         "--timeout=10s", nullptr};
    CHECK(run_cli(bin, chk_units, out, sizeof(out), err, sizeof(err)) == 0 &&
          strstr(out, "Winning declarations:") != nullptr &&
          strstr(err, "verified built-in default") == nullptr);

    static const enum gb_config_template tray_tpls[] = {GB_TEMPLATE_DEFAULT, GB_TEMPLATE_MPD,
                                                        GB_TEMPLATE_WORKSPACE};
    for (size_t i = 0; i < sizeof(tray_tpls) / sizeof(tray_tpls[0]); ++i) {
        struct gb_bytes src = gb_config_template_source(tray_tpls[i]);
        const char *txt = (const char *)src.data;
        CHECK(src.length > 0 && txt[src.length] == '\0');
        const char *shared[] = {"view calendar_popup ", "view tray_menu_popup ", "view tray_item "};
        for (size_t j = 0; j < sizeof(shared) / sizeof(*shared); ++j) {
            struct gb_bytes expected =
                template_view(gb_config_template_source(GB_TEMPLATE_DEFAULT), shared[j]);
            struct gb_bytes actual = template_view(src, shared[j]);
            CHECK(actual.length == expected.length &&
                  !memcmp(actual.data, expected.data, expected.length));
        }
        CHECK(strstr(txt, "table=calendar_header row=0") &&
              strstr(txt, "registration @cell=registration") &&
              strstr(txt, "glass style=regular appearance=dark elements=view interactive=#true\n"));
        CHECK(strstr(txt, "input_bytes \"1MiB\"") != nullptr &&
              strstr(txt, "output_bytes \"1MiB\"") != nullptr &&
              strstr(txt, "pending_events 32") != nullptr);
        CHECK(strstr(txt, "secondary-press") != nullptr &&
              strstr(txt, "primary-press") != nullptr &&
              strstr(txt, "primary_opens_menu") != nullptr && strstr(txt, "has_menu") != nullptr);
        CHECK(strstr(txt, "action=menu-open") != nullptr &&
              strstr(txt, "action=menu-close") != nullptr && strstr(txt, "open_while") != nullptr &&
              strstr(txt, "ready_when") != nullptr && strstr(txt, "size=auto") != nullptr &&
              strstr(txt, "width max-content") != nullptr &&
              strstr(txt, "height max-content") != nullptr &&
              strstr(txt, "is_separator") != nullptr && strstr(txt, "interactive") != nullptr &&
              strstr(txt, "disabled_item") != nullptr && strstr(txt, "has_icons") != nullptr &&
              strstr(txt, "submenu_arrow") != nullptr && strstr(txt, "display_label") != nullptr &&
              strstr(txt, "is_today") != nullptr && strstr(txt, "regular_in_month") != nullptr &&
              strstr(txt, "out_of_month") != nullptr && strstr(txt, "size 296 auto") != nullptr &&
              strstr(txt, "ui_scale auto") != nullptr && strstr(txt, "close_popup") != nullptr &&
              strstr(txt, "closes_menu") != nullptr && strstr(txt, "hover_bg") != nullptr &&
              strstr(txt, "active_bg") != nullptr &&
              strstr(txt, "hover background=\"${hover_bg}\"") != nullptr &&
              strstr(txt, "active background=\"${active_bg}\"") != nullptr &&
              strstr(txt, "action=secondary-activate") != nullptr &&
              strstr(txt, "action=context-menu") != nullptr);
        CHECK(strstr(txt, "press:272") == nullptr);
    }

    char *ws_bin = prepare_workspace_test_bin(bin, tmp);
    static const char *const tpls[] = {"default", "mpd", "workspace", "minimal"};
    static const char *const expected_prov[] = {
        "4/4 providers AOT-compiled", "5/5 providers AOT-compiled", "5/5 providers AOT-compiled",
        "3/3 providers AOT-compiled"};
    for (size_t i = 0; i < sizeof(tpls) / sizeof(tpls[0]); ++i) {
        enum gb_config_template kind;
        CHECK(gb_config_template_parse(tpls[i], &kind));
        check_template_material_surfaces(kind);
        char tpl_path[320];
        (void)snprintf(tpl_path, sizeof(tpl_path), "%s/tpl-%s.kdl", tmp, tpls[i]);
        char *init_tpl[] = {ws_bin, "init", "-t", (char *)tpls[i], tpl_path, nullptr};
        CHECK(run_cli(ws_bin, init_tpl, out, sizeof(out), err, sizeof(err)) == 0);
        char *chk_tpl[] = {ws_bin, "check", "-c", tpl_path, nullptr};
        CHECK(run_cli(ws_bin, chk_tpl, out, sizeof(out), err, sizeof(err)) == 0 &&
              strstr(out, expected_prov[i]) != nullptr);
    }

    char ws_xdg[320], ws_disk[384];
    (void)snprintf(ws_xdg, sizeof(ws_xdg), "%s/ws-xdg", tmp);
    (void)snprintf(ws_disk, sizeof(ws_disk), "%s/gaybar/guest/workspace.ext4", ws_xdg);
    CHECK(mkdir(ws_xdg, 0700) == 0 && setenv("XDG_CONFIG_HOME", ws_xdg, 1) == 0);

    char *init_ws[] = {ws_bin, "init", "-t", "workspace", nullptr};
    CHECK(run_cli(ws_bin, init_ws, out, sizeof(out), err, sizeof(err)) == 0);
    CHECK(strstr(out, "Provisioned sparse guest disk") != nullptr);

    struct stat disk_st = {};
    CHECK(stat(ws_disk, &disk_st) == 0 && S_ISREG(disk_st.st_mode));
    CHECK((disk_st.st_mode & 0777) == 0600);
    CHECK(disk_st.st_size >= (off_t)(1 << 20) && (disk_st.st_size % 512) == 0);
    CHECK((uint64_t)disk_st.st_blocks * 512u < (uint64_t)disk_st.st_size / 2u);

    char *chk_ws[] = {ws_bin, "check", nullptr};
    CHECK(run_cli(ws_bin, chk_ws, out, sizeof(out), err, sizeof(err)) == 0 &&
          strstr(out, "Preflight valid: 5/5 providers AOT-compiled") != nullptr);

    CHECK(unlink(ws_disk) == 0);
    CHECK(run_cli(ws_bin, chk_ws, out, sizeof(out), err, sizeof(err)) == 0 &&
          strstr(out, "Preflight valid: 5/5 providers AOT-compiled") != nullptr);

    char eager_seed_ok[320], eager_seed_bad[320];
    (void)snprintf(eager_seed_ok, sizeof(eager_seed_ok), "%s/eager-seed-ok.kdl", tmp);
    write_text_file(
        eager_seed_ok,
        "schema 1\n"
        "provider ws module=\"bundle:modules/cpu.wasm\" start=eager {\n"
        "    (array)imports bar.monotonic_ns\n"
        "    grants { disk kind=block { config path=uncreated-eager.ext4 "
        "seed=\"bundle:workspace/workspace.ext4\" writable=#true chunk_bytes=\"64KiB\" } }\n"
        "}\n"
        "view main type=text text=x\n"
        "output view=main height=30\n");
    char *chk_eager_ok[] = {ws_bin, "check", eager_seed_ok, nullptr};
    CHECK(run_cli(ws_bin, chk_eager_ok, out, sizeof(out), err, sizeof(err)) == 0);

    (void)snprintf(eager_seed_bad, sizeof(eager_seed_bad), "%s/eager-seed-bad.kdl", tmp);
    write_text_file(
        eager_seed_bad,
        "schema 1\n"
        "provider ws module=\"bundle:modules/cpu.wasm\" start=on-demand {\n"
        "    (array)imports bar.monotonic_ns\n"
        "    grants { disk kind=block { config path=uncreated.ext4 "
        "seed=\"bundle:workspace/missing-seed.ext4\" writable=#true chunk_bytes=\"64KiB\" } }\n"
        "}\n"
        "view main type=text text=x\n"
        "output view=main height=30\n");
    char *chk_eager_bad[] = {ws_bin, "check", eager_seed_bad, nullptr};
    CHECK(run_cli(ws_bin, chk_eager_bad, out, sizeof(out), err, sizeof(err)) == 1 &&
          strstr(err, "missing-seed.ext4") != nullptr && strchr(err, '^') != nullptr);

    char *init_ws_force[] = {ws_bin, "init", "-t", "workspace", "--force", nullptr};
    CHECK(run_cli(ws_bin, init_ws_force, out, sizeof(out), err, sizeof(err)) == 0 &&
          strstr(out, "Provisioned sparse guest disk") != nullptr);
    static const char marker[] = "USER_GUEST_FILES_MUST_SURVIVE_FORCE";
    int mfd = open(ws_disk, O_RDWR | O_CLOEXEC);
    CHECK(mfd >= 0 && pwrite(mfd, marker, sizeof(marker), 512) == (ssize_t)sizeof(marker) &&
          close(mfd) == 0);
    struct stat st_before = {}, st_after = {};
    CHECK(stat(ws_disk, &st_before) == 0);

    CHECK(run_cli(ws_bin, init_ws_force, out, sizeof(out), err, sizeof(err)) == 0);
    CHECK(strstr(out, "Preserved existing guest disk") != nullptr &&
          strstr(out, "--reset-disk") != nullptr);
    CHECK(stat(ws_disk, &st_after) == 0 && st_after.st_ino == st_before.st_ino);
    char verify_buf[sizeof(marker)] = {};
    mfd = open(ws_disk, O_RDONLY | O_CLOEXEC);
    CHECK(mfd >= 0 && pread(mfd, verify_buf, sizeof(verify_buf), 512) == (ssize_t)sizeof(marker) &&
          close(mfd) == 0);
    CHECK(memcmp(verify_buf, marker, sizeof(marker)) == 0);

    char *init_ws_reset[] = {ws_bin, "init", "-t", "workspace", "--force", "--reset-disk", nullptr};
    CHECK(run_cli(ws_bin, init_ws_reset, out, sizeof(out), err, sizeof(err)) == 0 &&
          strstr(out, "Provisioned sparse guest disk") != nullptr);
    CHECK(stat(ws_disk, &st_after) == 0 &&
          (uint64_t)st_after.st_blocks * 512u < (uint64_t)st_after.st_size / 2u);
    mfd = open(ws_disk, O_RDONLY | O_CLOEXEC);
    CHECK(mfd >= 0 && pread(mfd, verify_buf, sizeof(verify_buf), 512) == (ssize_t)sizeof(marker) &&
          close(mfd) == 0);
    CHECK(memcmp(verify_buf, marker, sizeof(marker)) != 0);

    char mpd_unix_cfg[320];
    (void)snprintf(mpd_unix_cfg, sizeof(mpd_unix_cfg), "%s/mpd-unix-ux.kdl", tmp);
    write_text_file(
        mpd_unix_cfg,
        "schema 1\n"
        "provider music module=\"bundle:modules/mpd.wasm\" {\n"
        "    (array)imports bar.monotonic_ns\n"
        "    grants {\n"
        "        mpd_tilde kind=stream { config socket=\"~/.config/mpd/socket\" connections=3 }\n"
        "        mpd_host_path kind=stream { config host=\"/tmp/mpd-user.sock\" port=6600 "
        "connections=3 }\n"
        "        schedule kind=timer\n"
        "    }\n"
        "}\n"
        "view main type=text text=x\n"
        "output view=main height=30\n");
    char *chk_mpd_unix[] = {ws_bin, "check", mpd_unix_cfg, nullptr};
    CHECK(run_cli(ws_bin, chk_mpd_unix, out, sizeof(out), err, sizeof(err)) == 0 &&
          strstr(out, "Preflight valid: 1/1 providers AOT-compiled") != nullptr);

    CHECK(setenv("XDG_CONFIG_HOME", xdg_home, 1) == 0);
    free(ws_bin);

    char xdg_cfg[320];
    (void)snprintf(xdg_cfg, sizeof(xdg_cfg), "%s/gaybar/config.kdl", xdg_home);
    CHECK(unlink(xdg_cfg) == 0 && mkdir(xdg_cfg, 0700) == 0);
    CHECK(run_cli(bin, chk_zero, out, sizeof(out), err, sizeof(err)) == 1 &&
          strstr(err, "invalid XDG configuration candidate") != nullptr);
    CHECK(rmdir(xdg_cfg) == 0);

    char bad_syntax[320], bad_style[320];
    (void)snprintf(bad_syntax, sizeof(bad_syntax), "%s/bad-syntax.kdl", tmp);
    write_text_file(bad_syntax, "schema 1\n"
                                "view main type=text {\n"
                                "    text \"unclosed\n");
    char *chk_syn[] = {(char *)bin, "check", bad_syntax, nullptr};
    CHECK(run_cli(bin, chk_syn, out, sizeof(out), err, sizeof(err)) == 1);
    CHECK(strstr(err, "bad-syntax.kdl:3:") != nullptr && strchr(err, '^') != nullptr);

    (void)snprintf(bad_style, sizeof(bad_style), "%s/bad-style.kdl", tmp);
    write_text_file(bad_style, "schema 1\n"
                               "theme font_size=13 bogus_key=99\n"
                               "view main type=text text=x\n"
                               "output view=main height=30\n");
    char *chk_sty[] = {(char *)bin, "check", bad_style, nullptr};
    CHECK(run_cli(bin, chk_sty, out, sizeof(out), err, sizeof(err)) == 1);
    CHECK(strstr(err, "bad-style.kdl:2:") != nullptr && strstr(err, "bogus_key=99") != nullptr &&
          strchr(err, '^') != nullptr && strstr(err, "help:") != nullptr);

    static const char *const shells[] = {"bash", "zsh", "fish"};
    for (size_t i = 0; i < sizeof(shells) / sizeof(shells[0]); ++i) {
        char *comp[] = {(char *)bin, "completions", (char *)shells[i], nullptr};
        CHECK(run_cli(bin, comp, out, sizeof(out), err, sizeof(err)) == 0 && strlen(out) > 200);
    }
    char bash_file[320];
    (void)snprintf(bash_file, sizeof(bash_file), "%s/gaybar.bash", tmp);
    char *comp_bash[] = {(char *)bin, "completions", "bash", nullptr};
    CHECK(run_cli(bin, comp_bash, out, sizeof(out), err, sizeof(err)) == 0);
    write_text_file(bash_file, out);
    char *bash_chk[] = {"/bin/sh", "-c", "bash -n \"$1\"", "sh", bash_file, nullptr};
    CHECK(run_cli("/bin/sh", bash_chk, out, sizeof(out), err, sizeof(err)) == 0);
}

/* -------------------------------------------------------------------------- *
 * 6. Standalone provider inspect, output backpressure & live GBI1 IPC server *
 * -------------------------------------------------------------------------- */

struct execution {
    pid_t pid;
    int output;
    int capacity;
    char *const *arguments;
};

static struct execution start_kind(const char *program, char *const *arguments, unsigned kind)
{
    int pipes[2];
    int capacity = 4096;
    if (kind == 1) {
        CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pipes) == 0);
        int bytes = 4096;
        CHECK(setsockopt(pipes[1], SOL_SOCKET, SO_SNDBUF, &bytes, sizeof(bytes)) == 0);
    } else {
        if (kind == 2) {
            char path[] = "/tmp/gaybar-inspect-fifo-XXXXXX";
            int fd = mkstemp(path);
            CHECK(fd >= 0 && close(fd) == 0 && unlink(path) == 0 && mkfifo(path, 0600) == 0);
            pipes[0] = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            pipes[1] = open(path, O_WRONLY | O_CLOEXEC);
            CHECK(pipes[0] >= 0 && pipes[1] >= 0 && unlink(path) == 0);
        } else {
            CHECK(pipe2(pipes, O_CLOEXEC) == 0);
        }
        capacity = fcntl(pipes[0], F_SETPIPE_SZ, 4096);
        CHECK(capacity >= 4096);
    }
    CHECK(fcntl(pipes[0], F_SETFL, O_NONBLOCK) == 0);
    posix_spawn_file_actions_t actions;
    CHECK(posix_spawn_file_actions_init(&actions) == 0);
    CHECK(posix_spawn_file_actions_adddup2(&actions, pipes[1], STDOUT_FILENO) == 0);
    pid_t pid;
    CHECK(posix_spawn(&pid, program, &actions, nullptr, arguments, environ) == 0);
    CHECK(posix_spawn_file_actions_destroy(&actions) == 0 && close(pipes[1]) == 0);
    return (struct execution){pid, pipes[0], capacity, arguments};
}

static struct execution start(const char *program, char *const *arguments)
{
    return start_kind(program, arguments, 0);
}

static void fail_timeout(struct execution *execution, const char *phase)
{
    fprintf(stderr, "inspection timeout: phase=%s pid=%ld command=", phase, (long)execution->pid);
    for (char *const *arg = execution->arguments; *arg; ++arg)
        fprintf(stderr, "%s ", *arg);
    fputc('\n', stderr);
    fflush(stderr);
    CHECK(kill(execution->pid, SIGKILL) == 0);
    CHECK(waitpid(execution->pid, nullptr, 0) == execution->pid);
    CHECK(false);
}

static unsigned finish_capture(struct execution *execution, int expected, char *captured,
                               size_t cap)
{
    uint64_t end = test_now() + 20'000'000'000;
    unsigned lines = 0;
    size_t used = 0;
    bool eof = false, exited = false;
    int status = 0;
    while (!eof || !exited) {
        char bytes[8192];
        ssize_t count = read(execution->output, bytes, sizeof(bytes));
        if (count > 0) {
            for (ssize_t i = 0; i < count; ++i)
                lines += bytes[i] == '\n';
            if (captured && used + 1 < cap) {
                size_t copy = (size_t)count < cap - 1 - used ? (size_t)count : cap - 1 - used;
                memcpy(captured + used, bytes, copy);
                used += copy;
            }
        } else if (!count) {
            eof = true;
        } else {
            CHECK(errno == EINTR || errno == EAGAIN);
        }
        if (!exited) {
            pid_t pid = waitpid(execution->pid, &status, WNOHANG);
            CHECK(pid == 0 || pid == execution->pid);
            exited = pid != 0;
        }
        if (eof && exited)
            break;
        if (test_now() >= end)
            fail_timeout(execution, "finish");
        struct pollfd fd = {execution->output, POLLIN, 0};
        CHECK(poll(&fd, 1, 10) >= 0 || errno == EINTR);
    }
    if (captured && cap)
        captured[used] = 0;
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == expected);
    CHECK(close(execution->output) == 0);
    return lines;
}

static unsigned finish(struct execution *execution, int expected)
{
    return finish_capture(execution, expected, nullptr, 0);
}

static void await_full_pipe(struct execution *execution)
{
    uint64_t end = test_now() + 10'000'000'000;
    int last_available = -1;
    uint64_t stable_since = test_now();
    for (;;) {
        int available;
        CHECK(ioctl(execution->output, FIONREAD, &available) == 0);
        if (available >= execution->capacity)
            break;
        uint64_t now = test_now();
        if (available != last_available) {
            last_available = available;
            stable_since = now;
        } else if (available > execution->capacity / 2 && now - stable_since >= 50'000'000) {
            break;
        }
        if (now >= end)
            fail_timeout(execution, "await-full-pipe");
        if (available > 0) {
            struct timespec step = {.tv_nsec = 5'000'000};
            CHECK(nanosleep(&step, nullptr) == 0 || errno == EINTR);
        } else {
            struct pollfd fd = {execution->output, POLLIN, 0};
            CHECK(poll(&fd, 1, 10) >= 0 || errno == EINTR);
        }
    }
}

static void pressured_signal(struct execution *execution, int signal)
{
    await_full_pipe(execution);
    CHECK(kill(execution->pid, signal) == 0);
    uint64_t end = test_deadline();
    for (;;) {
        int status;
        pid_t pid = waitpid(execution->pid, &status, WNOHANG);
        CHECK(pid == 0 || pid == execution->pid);
        if (pid) {
            CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 128 + signal);
            break;
        }
        if (test_now() >= end)
            fail_timeout(execution, "pressured-signal");
        struct timespec delay = {.tv_nsec = 1'000'000};
        CHECK(nanosleep(&delay, nullptr) == 0 || errno == EINTR);
    }
    CHECK(close(execution->output) == 0);
}

struct mock_bar {
    struct gb_declarations *decl;
    struct gb_output_effective eff;
    struct gb_inspect_frame_window frames;
    struct gb_inspect_server *srv;
    _Atomic bool stop_flag;
    _Atomic bool ready_flag;
    _Atomic bool fail_next_reload;
    uint64_t reload_req_seq;
    uint64_t pending_reload_id;
    char sock_path[128];
};

static int request_mock_reload(void *owner, uint64_t *out_req_id,
                               struct gb_reload_report *immediate_out)
{
    struct mock_bar *m = owner;
    uint64_t id = ++m->reload_req_seq;
    if (atomic_exchange_explicit(&m->fail_next_reload, false, memory_order_acq_rel)) {
        *immediate_out = (struct gb_reload_report){.ok = false,
                                                   .error = -EINVAL,
                                                   .generation = 3,
                                                   .config_path = "examples/broken.kdl",
                                                   .span_start = 12,
                                                   .span_end = 20,
                                                   .message = "unknown output view 'missing'"};
        return 0;
    }
    *out_req_id = id;
    m->pending_reload_id = id;
    return 1;
}

static int collect_mock_bar(void *owner, uint32_t topics, struct gb_bytes bar_filter,
                            struct gb_bytes out_filter, struct gb_inspect_builder *b)
{
    struct mock_bar *m = owner;
    if (topics & GB_INSPECT_STATUS) {
        struct gb_inspect_status_entry st = {.config_path = "examples/software.kdl",
                                             .renderer = "skia-graphite-vulkan",
                                             .pid = (uint64_t)getpid(),
                                             .uptime_ns = 42'000'000'000,
                                             .reload_generation = 3,
                                             .reload_failures = 0,
                                             .active_outputs = 1,
                                             .active_bars = 1,
                                             .active_popups = 1,
                                             .active_providers = 2};
        int r = gb_inspect_emit_status(b, &st);
        if (r < 0)
            return r;
    }
    bool match_bar =
        !bar_filter.length || (bar_filter.length == 4 && !memcmp(bar_filter.data, "main", 4));
    bool match_out =
        !out_filter.length || (out_filter.length == 4 && !memcmp(out_filter.data, "DP-1", 4));
    if ((topics & GB_INSPECT_OUTPUTS) && match_bar && match_out) {
        struct gb_inspect_output_entry oe = {.output_name = "DP-1",
                                             .description = "Primary HDR Display",
                                             .make = "LG",
                                             .model = "27GP950",
                                             .config_path = "examples/software.kdl",
                                             .effective = &m->eff,
                                             .pixel_width = 3840,
                                             .pixel_height = 68,
                                             .attached_buffers = 2,
                                             .commits = 100,
                                             .frames = 100,
                                             .releases = 99,
                                             .configured = true,
                                             .graphite = true};
        int r = gb_inspect_emit_output(b, &oe);
        if (r < 0)
            return r;
    }
    if (topics & GB_INSPECT_PROVIDERS) {
        struct gb_inspect_provider_entry p1 = {.name = GB_BYTES_LITERAL("cpu"),
                                               .module_path =
                                                   GB_BYTES_LITERAL("bundle:modules/cpu.wasm"),
                                               .scope = GB_SCOPE_GLOBAL,
                                               .epoch = 11,
                                               .revision = 99,
                                               .published_ns = 41'500'000'000,
                                               .now_ns = 42'000'000'000,
                                               .tables = 1,
                                               .queued_events = 0,
                                               .pending_limit = 64,
                                               .memory_pages = 4,
                                               .max_memory_pages = 4096,
                                               .model_bytes_used = 4096,
                                               .model_bytes_limit = 67108864,
                                               .service_bytes_used = 65536,
                                               .service_bytes_limit = 1048576,
                                               .calls = 100,
                                               .steps = 100,
                                               .cpu_ns = 2'500'000,
                                               .cpu_share = 0.05,
                                               .restart_budget = 3,
                                               .initialized = true};
        struct gb_inspect_provider_entry p2 = p1;
        p2.name = GB_BYTES_LITERAL("mpd");
        p2.stale = true;
        p2.failures = 1;
        p2.error = -ECONNREFUSED;
        int r = gb_inspect_emit_provider(b, &p1);
        if (!r)
            r = gb_inspect_emit_provider(b, &p2);
        if (r < 0)
            return r;
    }
    if ((topics & GB_INSPECT_FRAMES) && match_bar && match_out) {
        int r = gb_inspect_emit_frames(b, "DP-1", GB_BYTES_LITERAL("main"), &m->frames);
        if (r < 0)
            return r;
    }
    if ((topics & GB_INSPECT_SEMANTICS) && match_bar && match_out) {
        struct gb_semantic_node nodes[2] = {{.node = 0,
                                             .role = GB_ROLE_BAR,
                                             .accessibility_id = GB_BYTES_LITERAL("root-bar"),
                                             .label = GB_BYTES_LITERAL("Primary status bar")},
                                            {.node = 3,
                                             .role = GB_ROLE_BUTTON,
                                             .accessibility_id = GB_BYTES_LITERAL("clock-chip"),
                                             .label = GB_BYTES_LITERAL("Open calendar")}};
        int r = gb_inspect_emit_semantics(b, "DP-1", GB_BYTES_LITERAL("main"), 7, nodes, 2);
        if (r < 0)
            return r;
    }
    return 0;
}

static void *server_thread_fn(void *arg)
{
    struct mock_bar *m = arg;
    struct gb_ring_config rcfg = gb_ring_default_config();
    struct gb_ring_diagnostic rdiag = {};
    struct gb_reactor *reactor = nullptr;
    CHECK(gb_reactor_create(&reactor, &rcfg, &rdiag) == 0);

    struct gb_inspect_source src = {.reactor = reactor,
                                    .owner = m,
                                    .collect = collect_mock_bar,
                                    .request_reload = request_mock_reload};
    struct gb_inspect_server *srv = nullptr;
    CHECK(gb_inspect_server_start(&srv, reactor, 50, m->sock_path, &src) == 0);
    m->srv = srv;

    struct gb_inspect_server *dup_srv = nullptr;
    CHECK(gb_inspect_server_start(&dup_srv, reactor, 80, m->sock_path, &src) == -EADDRINUSE &&
          dup_srv == nullptr);

    struct stat st = {};
    CHECK(lstat(m->sock_path, &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0600);
    atomic_store_explicit(&m->ready_flag, true, memory_order_release);

    while (!atomic_load_explicit(&m->stop_flag, memory_order_acquire) ||
           !gb_inspect_server_closed(srv)) {
        if (m->pending_reload_id) {
            uint64_t done_id = m->pending_reload_id;
            m->pending_reload_id = 0;
            struct gb_reload_report rep = {.ok = true,
                                           .redraw = true,
                                           .generation = 4,
                                           .retained = 2,
                                           .started = 1,
                                           .retired = 0,
                                           .config_path = "examples/software.kdl"};
            gb_inspect_server_complete_reload(srv, done_id, &rep);
        }
        if (atomic_load_explicit(&m->stop_flag, memory_order_acquire))
            gb_inspect_server_stop(srv);
        CHECK(gb_inspect_server_progress(srv) == 0);
        if (gb_inspect_server_closed(srv))
            break;
        uint64_t wait = 0;
        CHECK(gb_sys_monotonic(&wait) == 0);
        wait += 10'000'000;
        struct gb_io_event ev[32];
        size_t n = 0;
        int pr = gb_reactor_poll(reactor, ev, 32, wait, &n);
        CHECK(pr == 0);
        for (size_t i = 0; i < n; ++i)
            CHECK(gb_event_dispatch(&ev[i]) == 0);
    }
    CHECK(gb_inspect_server_destroy(&srv) == 0 && srv == nullptr);
    CHECK(gb_reactor_destroy(&reactor) == 0);
    return nullptr;
}

static void test_live_runtime_inspector(const char *program)
{
    static const char cfg[] = "schema 1\n"
                              "theme font_size=14\n"
                              "view main type=text text=bar\n"
                              "output view=main height=30\n"
                              "output height=34 scale=2.0 { match name=DP-1 }\n";
    int fd = -1;
    struct gb_schema_error serr = {};
    CHECK(gb_declarations_prepare_file(
              &fd, (struct gb_bytes){(const uint8_t *)cfg, (uint32_t)strlen(cfg)}, 4u << 20,
              &serr) == 0);
    struct mock_bar bar = {};
    CHECK(gb_declarations_map_trusted(&bar.decl, fd, 4u << 20) == 0 && close(fd) == 0);

    struct gb_glob_workspace *ws = nullptr;
    struct gb_output_identity id = {.name = GB_BYTES_LITERAL("DP-1")};
    CHECK(gb_declarations_resolve(bar.decl, GB_BYTES_LITERAL("main"), &id, &ws, 1u << 20,
                                  &bar.eff) == 0);
    gb_glob_workspace_destroy(&ws);

    for (uint32_t i = 1; i <= 100; ++i) {
        gb_inspect_frame_record(&bar.frames, (uint64_t)i * 100'000, 16'666'667,
                                (uint64_t)i * 10'000, 16'666'667, 0x7u, 1u, (i % 2) == 0);
    }
    gb_inspect_frame_discard(&bar.frames, true);

    struct gb_inspect_quantiles lat = {}, iv = {}, prep = {};
    gb_inspect_frame_summarize(&bar.frames, &lat, &iv, &prep);
    CHECK(lat.count == 100 && lat.min_ns == 100'000 && lat.p50_ns == 5'000'000 &&
          lat.p95_ns == 9'500'000 && lat.p99_ns == 9'900'000 && lat.max_ns == 10'000'000);

    char rdir[] = "/tmp/gaybar-live-inspect-XXXXXX";
    CHECK(mkdtemp(rdir) != nullptr);
    (void)snprintf(bar.sock_path, sizeof(bar.sock_path), "%s/control.sock", rdir);

    pthread_t th;
    CHECK(pthread_create(&th, nullptr, server_thread_fn, &bar) == 0);
    while (!atomic_load_explicit(&bar.ready_flag, memory_order_acquire)) {
        struct timespec ts = {.tv_nsec = 1'000'000};
        (void)nanosleep(&ts, nullptr);
    }

    int bad_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    memcpy(addr.sun_path, bar.sock_path, strlen(bar.sock_path) + 1);
    CHECK(bad_fd >= 0 && connect(bad_fd, (const struct sockaddr *)&addr, sizeof(addr)) == 0);
    uint8_t garbage[16] = {1, 2, 3, 4};
    CHECK(send(bad_fd, garbage, sizeof(garbage), MSG_NOSIGNAL) == 16);
    uint8_t eof_probe = 0;
    CHECK(recv(bad_fd, &eof_probe, 1, 0) == 0 && close(bad_fd) == 0);

    int slow_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(slow_fd >= 0 && connect(slow_fd, (const struct sockaddr *)&addr, sizeof(addr)) == 0);

    char out[32768];
    char *all_json[] = {(char *)program, "inspect", "--socket", bar.sock_path,
                        "--json",        "all",     nullptr};
    struct execution ex = start(program, all_json);
    CHECK(finish_capture(&ex, 0, out, sizeof(out)) == 1);
    CHECK(strstr(out, "\"renderer\":\"skia-graphite-vulkan\"") != nullptr);
    CHECK(strstr(out, "\"sq_entries\":64") != nullptr);
    CHECK(strstr(out, "\"sq_high_water\":") != nullptr);
    CHECK(strstr(out, "\"specificity\":\"exact\"") != nullptr);
    CHECK(strstr(out, "\"stale\":true") != nullptr);
    CHECK(strstr(out, "\"p99_ns\":\"9900000\"") != nullptr);
    CHECK(strstr(out, "\"role\":\"bar\"") != nullptr);
    CHECK(strstr(out, "\"label\":\"Primary status bar\"") != nullptr);

    const char *topics[] = {"status", "outputs", "providers", "frames", "ring", "semantics"};
    for (unsigned i = 0; i < sizeof(topics) / sizeof(*topics); ++i) {
        char *targs[] = {(char *)program, "inspect",         "--socket",
                         bar.sock_path,   (char *)topics[i], nullptr};
        ex = start(program, targs);
        CHECK(finish_capture(&ex, 0, out, sizeof(out)) >= 2);
        CHECK(strstr(out, "Gaybar Live Runtime Inspection") != nullptr);
    }

    char *rld_wait[] = {(char *)program, "reload", "--socket", bar.sock_path, nullptr};
    ex = start(program, rld_wait);
    CHECK(finish_capture(&ex, 0, out, sizeof(out)) == 1);
    CHECK(strstr(out, "Reloaded 'examples/software.kdl'") != nullptr &&
          strstr(out, "generation 4") != nullptr);

    char *rld_async[] = {(char *)program, "reload",      "--async", "--json",
                         "--socket",      bar.sock_path, nullptr};
    ex = start(program, rld_async);
    CHECK(finish_capture(&ex, 0, out, sizeof(out)) == 1);
    CHECK(strstr(out, "\"queued\":true") != nullptr);

    atomic_store_explicit(&bar.fail_next_reload, true, memory_order_release);
    char *rld_fail[] = {(char *)program, "reload", "--socket", bar.sock_path, nullptr};
    ex = start(program, rld_fail);
    CHECK(finish_capture(&ex, 1, out, sizeof(out)) == 0);

    atomic_store_explicit(&bar.stop_flag, true, memory_order_release);
    CHECK(pthread_join(th, nullptr) == 0);
    CHECK(close(slow_fd) == 0);
    CHECK(access(bar.sock_path, F_OK) == -1 && errno == ENOENT);
    CHECK(rmdir(rdir) == 0);
    gb_output_effective_destroy(&bar.eff);
    gb_declarations_destroy(&bar.decl);
}

static void test_standalone_inspect(const char *bin, const char *tmp, const char *warm_cache_dir)
{
    char *finite[] = {(char *)bin, "inspect", "memory", "2", "--interval-ms", "50", nullptr};
    struct execution execution = start(bin, finite);
    CHECK(finish(&execution, 0) == 2);

    char *resume[] = {(char *)bin, "inspect", "memory", "6", "--interval-ms", "1", nullptr};
    execution = start(bin, resume);
    await_full_pipe(&execution);
    struct timespec delay = {.tv_nsec = 100'000'000};
    CHECK(nanosleep(&delay, nullptr) == 0);
    CHECK(finish(&execution, 0) == 6);

    char *pressure[] = {(char *)bin, "inspect", "memory", "9999", "--interval-ms", "1", nullptr};
    execution = start(bin, pressure);
    pressured_signal(&execution, SIGTERM);
    execution = start(bin, pressure);
    pressured_signal(&execution, SIGINT);

    for (unsigned kind = 1; kind <= 2; ++kind) {
        execution = start_kind(bin, finite, kind);
        CHECK(finish(&execution, 0) == 2);
        execution = start_kind(bin, pressure, kind);
        pressured_signal(&execution, SIGTERM);
    }

    char *quota[] = {(char *)bin, "inspect", "memory", "1", "--snapshot-bytes", "1", nullptr};
    execution = start(bin, quota);
    CHECK(finish(&execution, 1) == 0);

    char *memory[] = {(char *)bin, "inspect", "memory", "1", "--memory-pages", "1", nullptr};
    execution = start(bin, memory);
    CHECK(finish(&execution, 1) == 0);

    /* Non-private 0777 cache directory refusal tested on an isolated directory so the
     * shared warm AOT cache stays untouched. */
    char bad_cache[320], bad_cache_bar[352];
    (void)snprintf(bad_cache, sizeof(bad_cache), "%s/bad-cache", tmp);
    (void)snprintf(bad_cache_bar, sizeof(bad_cache_bar), "%s/gaybar", bad_cache);
    CHECK(mkdir(bad_cache, 0700) == 0 && mkdir(bad_cache_bar, 0700) == 0 &&
          chmod(bad_cache_bar, 0777) == 0);
    CHECK(setenv("XDG_CACHE_HOME", bad_cache, 1) == 0);
    execution = start(bin, finite);
    CHECK(finish(&execution, 1) == 0);
    CHECK(chmod(bad_cache_bar, 0700) == 0 && setenv("XDG_CACHE_HOME", warm_cache_dir, 1) == 0);

    test_live_runtime_inspector(bin);
}

int main(int argc, char **argv)
{
    test_command_boundary_errors();
    test_suggest_and_units();
    test_tty_sanitizer_and_ring_diag();
    test_line_index_and_provenance();

    char *bin = resolve_gaybar_binary(argc, argv);
    CHECK(bin != nullptr);

    char tmp[] = "/tmp/gaybar-cli-suite-XXXXXX";
    CHECK(mkdtemp(tmp) != nullptr);

    char cache_dir[256], cache_bar[288], cache_aot[320];
    char run_dir[256], xdg_home[256], fake_home[256], sys_xdg[256];
    (void)snprintf(cache_dir, sizeof(cache_dir), "%s/cache", tmp);
    (void)snprintf(cache_bar, sizeof(cache_bar), "%s/gaybar", cache_dir);
    (void)snprintf(cache_aot, sizeof(cache_aot), "%s/aot", cache_bar);
    (void)snprintf(run_dir, sizeof(run_dir), "%s/run", tmp);
    (void)snprintf(xdg_home, sizeof(xdg_home), "%s/xdg", tmp);
    (void)snprintf(fake_home, sizeof(fake_home), "%s/home", tmp);
    (void)snprintf(sys_xdg, sizeof(sys_xdg), "%s/etc-xdg", tmp);

    CHECK(mkdir(cache_dir, 0700) == 0 && mkdir(cache_bar, 0700) == 0 &&
          mkdir(cache_aot, 0700) == 0 && mkdir(run_dir, 0700) == 0 && mkdir(xdg_home, 0700) == 0 &&
          mkdir(fake_home, 0700) == 0 && mkdir(sys_xdg, 0700) == 0);

    /* Seed our isolated cache directory from the Makefile's pre-warmed $XDG_CACHE_HOME
     * BEFORE overriding XDG_CACHE_HOME so zero cold wamrc compilations occur. */
    int aot_fd = open(cache_aot, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    CHECK(aot_fd >= 0);
    gb_test_seed_cache(aot_fd);
    CHECK(close(aot_fd) == 0);

    CHECK(setenv("XDG_CACHE_HOME", cache_dir, 1) == 0 &&
          setenv("XDG_RUNTIME_DIR", run_dir, 1) == 0 &&
          setenv("XDG_CONFIG_HOME", xdg_home, 1) == 0 && setenv("HOME", fake_home, 1) == 0 &&
          setenv("XDG_CONFIG_DIRS", sys_xdg, 1) == 0);

    test_configuration_preflight(bin, tmp);
    test_cli_ux_and_templates(bin, tmp);
    test_standalone_inspect(bin, tmp, cache_dir);

    free(bin);
    remove_tree_recursive(tmp);
    puts("cli suite: command boundaries, typo & unit UX, TTY sanitization, provenance spans, "
         "preflight, templates, sparse workspace init, standalone & live GBI1 inspector passed");
    return 0;
}
