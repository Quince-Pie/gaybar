#include "broker/files.h"
#include "broker/scopes.h"
#include "config/prepared.h"
#include "reactor/dispatch.h"
#include "scene/presentation.h"
#include "support.h"
#include "worker/wire.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static struct gb_reactor *reactor;
static struct gb_services *services;
static struct gb_scopes *scopes;
static uint64_t scan_owner;

static unsigned descriptor_count(void)
{
    DIR *d = opendir("/proc/self/fd");
    CHECK(d);
    unsigned n = 0;
    while (readdir(d))
        ++n;
    CHECK(closedir(d) == 0);
    return n;
}

static struct gb_declarations *prepare_decl(const char *text)
{
    struct gb_schema_error err = {};
    int fd = -1;
    int r = gb_declarations_prepare_file(
        &fd, (struct gb_bytes){(const uint8_t *)text, (uint32_t)strlen(text)}, 1 << 22, &err);
    if (r)
        fprintf(stderr, "schema error %d: %s\n", r, err.message);
    CHECK(r == 0);
    struct gb_declarations *d = nullptr;
    CHECK(gb_declarations_map_trusted(&d, fd, 1 << 22) == 0 && close(fd) == 0);
    return d;
}

static void progress_all(void)
{
    if (scopes)
        CHECK(gb_scopes_progress(scopes, 16) == 0);
    CHECK(gb_services_progress(services) == 0);
    for (unsigned j = 0; j < 64; ++j) {
        struct gb_service_result ev;
        int got = gb_services_next(services, &ev);
        CHECK(got >= 0);
        if (!got)
            break;
        int handled = scopes ? gb_scopes_deliver(scopes, &ev) : -ENOENT;
        CHECK(handled == 0 || handled == -EAGAIN || handled == -ENOENT);
        if (handled == -EAGAIN)
            CHECK(gb_services_defer(services, ev.owner, ev.capability, ev.operation) == 0);
    }
    struct gb_scope_notice notice;
    while (scopes && gb_scopes_next(scopes, &notice) > 0) {
    }
}

static void turn(uint64_t end)
{
    uint64_t wake = end;
    CHECK(gb_services_wait_deadline(services, wake, &wake) == 0);
    if (scopes)
        CHECK(gb_scopes_wait_deadline(scopes, wake, &wake) == 0);
    struct gb_io_event events[32];
    size_t count = 0;
    CHECK(gb_reactor_poll(reactor, events, 32, wake, &count) == 0);
    for (size_t j = 0; j < count; ++j) {
        int handled = scopes ? gb_scopes_dispatch(scopes, &events[j]) : -ENOENT;
        if (handled == -ENOENT)
            handled = gb_event_dispatch(&events[j]);
        CHECK(handled == 0);
    }
    progress_all();
}

static uint64_t submit_action(const struct gb_scope_lease *lease, const char *name,
                              const struct gb_config_value *nodes, uint32_t node_count)
{
    uint32_t nlen = (uint32_t)strlen(name), clen = 0;
    uint8_t img[4096];
    gb_put_u32(img, nlen);
    memcpy(img + 4, name, nlen);
    CHECK(gb_config_encode(img + 4 + nlen, (uint32_t)sizeof(img) - 4 - nlen, nodes, node_count, 0,
                           &clen, nullptr) == 0);
    struct gb_configured_status inst_st = {};
    CHECK(gb_scopes_instance_status(lease, &inst_st) == 0);
    struct gb_action act;
    CHECK(gb_action_open(&act, (struct gb_bytes){img, 4 + nlen + clen}) == 0);
    struct gb_scope_action handle = {};
    CHECK(gb_scopes_action_submit_borrowed(lease, inst_st.provider_epoch, &act, &handle) == 0);
    uint64_t end = test_now() + UINT64_C(20000000000);
    for (;;) {
        progress_all();
        struct gb_action_result out = {};
        int r = gb_scopes_action_status(&handle, &out);
        if (!r) {
            if (out.outcome != GB_ACTION_SUCCEEDED || out.status)
                fprintf(stderr, "workspace action %s failed with outcome %u and status %d\n", name,
                        out.outcome, out.status);
            CHECK(out.outcome == GB_ACTION_SUCCEEDED && out.status == 0);
            CHECK(gb_scopes_action_release(&handle) == 0);
            return out.detail;
        }
        CHECK(r == -EINPROGRESS && test_now() < end);
        turn(end);
    }
}

static void submit_text_action(const struct gb_scope_lease *lease, const char *name,
                               const char *text)
{
    struct gb_config_value nodes[2] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, text ? 1u : 0u}},
        {.key = GB_BYTES_LITERAL("text"),
         .kind = GB_CONFIG_STRING,
         .text = {(const uint8_t *)text, text ? (uint32_t)strlen(text) : 0}}};
    (void)submit_action(lease, name, nodes, text ? 2 : 1);
}

static bool model_has_substring(struct gb_model *m, const char *column, const char *needle)
{
    uint32_t col = 0;
    CHECK(gb_model_find_column(
              m, (struct gb_bytes){(const uint8_t *)column, (uint32_t)strlen(column)}, &col) == 0);
    uint32_t rows = gb_model_rows(m);
    size_t nlen = strlen(needle);
    for (uint32_t i = 0; i < rows; ++i) {
        struct gb_model_value v = {};
        CHECK(gb_model_get(m, i, col, &v) == 0 && v.present && v.kind == GB_VALUE_TEXT);
        if (v.text.length >= nlen && memmem(v.text.data, v.text.length, needle, nlen))
            return true;
    }
    return false;
}

static void await_table_text(const struct gb_scope_lease *lease, const char *table,
                             const char *column, const char *needle)
{
    uint64_t end = test_now() + UINT64_C(120000000000);
    for (;;) {
        progress_all();
        struct gb_model *m = nullptr;
        bool stale = false;
        if (gb_scopes_model(lease,
                            (struct gb_bytes){(const uint8_t *)table, (uint32_t)strlen(table)}, &m,
                            &stale) == 0) {
            bool match = !stale && model_has_substring(m, column, needle);
            gb_model_release(m);
            if (match)
                return;
        }
        struct gb_configured_status st = {};
        if (gb_scopes_instance_status(lease, &st) != 0 || st.error || st.closed ||
            test_now() >= end) {
            fprintf(stderr, "await_table_text(%s.%s ~ '%s') failed: init=%d err=%d closed=%d\n",
                    table, column, needle, st.initialized, st.error, st.closed);
            struct gb_model *dm = nullptr;
            bool ds = false;
            if (gb_scopes_model(lease, GB_BYTES_LITERAL("console"), &dm, &ds) == 0) {
                uint32_t tc = 0;
                if (gb_model_find_column(dm, GB_BYTES_LITERAL("text"), &tc) == 0) {
                    for (uint32_t r = 0; r < gb_model_rows(dm); ++r) {
                        struct gb_model_value tv = {};
                        if (gb_model_get(dm, r, tc, &tv) == 0 && tv.text.length)
                            fprintf(stderr, "  row[%u]: %.*s\n", r, (int)tv.text.length,
                                    (const char *)tv.text.data);
                    }
                }
                gb_model_release(dm);
            }
            CHECK(false);
        }
        turn(end);
    }
}

static void await_cursor_row(const struct gb_scope_lease *lease, uint32_t row, uint32_t x)
{
    uint64_t end = test_now() + UINT64_C(30000000000);
    for (;;) {
        struct gb_model *model = nullptr;
        bool stale;
        if (!gb_scopes_model(lease, GB_BYTES_LITERAL("console"), &model, &stale)) {
            uint32_t column;
            struct gb_model_value cell;
            CHECK(!gb_model_find_column(model, GB_BYTES_LITERAL("cursor"), &column));
            bool found = !stale && row < gb_model_rows(model) &&
                         !gb_model_get(model, row, column, &cell) && cell.present &&
                         cell.integer == x && model_has_substring(model, "text", "CURSOR_READY");
            gb_model_release(model);
            if (found)
                return;
        }
        CHECK(test_now() < end);
        turn(end);
    }
}

static void verify_cursor_only(const struct gb_scope_lease *lease)
{
    submit_text_action(lease, "input",
                       "printf '\\033[2J\\033[HCURSOR_READY\\033[6;11H'; IFS= read -r k; "
                       "printf '\\033[7;52H'; IFS= read -r k\r");
    await_cursor_row(lease, 5, 10);
    struct gb_model *before = nullptr, *after = nullptr;
    bool stale;
    CHECK(!gb_scopes_model(lease, GB_BYTES_LITERAL("console_spans"), &before, &stale) && !stale);
    submit_text_action(lease, "input", "\r");
    await_cursor_row(lease, 6, 51);
    CHECK(!gb_scopes_model(lease, GB_BYTES_LITERAL("console_spans"), &after, &stale) && !stale);
    CHECK(before == after);
    gb_model_release(before);
    gb_model_release(after);
    submit_text_action(lease, "input", "\r");
}

static void verify_dense_screen(const struct gb_scope_lease *lease, unsigned width, unsigned height,
                                const char *marker)
{
    struct gb_config_value size[] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 2}},
        {.key = GB_BYTES_LITERAL("columns"), .kind = GB_CONFIG_U64, .bits = width},
        {.key = GB_BYTES_LITERAL("rows"), .kind = GB_CONFIG_U64, .bits = height}};
    CHECK(submit_action(lease, "resize", size, 3) == ((uint64_t)width << 16 | height));
    char command[512];
    int n = snprintf(command, sizeof(command),
                     "printf '\\033[2J\\033[H'; row=''; p=$(printf '\\033[31;44mA\\033[32;45mB'); "
                     "i=0; while [ \"$i\" -lt %u ]; do row=\"$row$p\"; i=$((i+1)); done; "
                     "i=0; while [ \"$i\" -lt %u ]; do printf '%%s\\033[0m\\r\\n' \"$row\"; "
                     "i=$((i+1)); done; printf '%s'; IFS= read -r k; printf '\\033[2J\\033[H'\r",
                     width / 2 - 5, height - 9, marker);
    CHECK(n > 0 && (size_t)n < sizeof(command));
    submit_text_action(lease, "input", command);
    await_table_text(lease, "console", "text", marker);
    struct gb_model *plain = nullptr, *styled = nullptr;
    bool stale;
    CHECK(!gb_scopes_model(lease, GB_BYTES_LITERAL("console"), &plain, &stale) && !stale &&
          !gb_scopes_model(lease, GB_BYTES_LITERAL("console_spans"), &styled, &stale) && !stale);
    CHECK(model_has_substring(styled, "text", marker) &&
          gb_model_rows(styled) >= (height - 9) * (width - 10) &&
          gb_model_observed(plain) == gb_model_observed(styled));
    uint32_t colored = (height - 9) * (width - 10);
    struct gb_provider_model_options options = {.columns = width,
                                                .rows = height,
                                                .cell_width = 8,
                                                .line_height = 16,
                                                .has_cursor = true,
                                                .cursor_row = height - 9,
                                                .cursor_col = (uint32_t)strlen(marker)};
    uint8_t *bytes = nullptr;
    uint32_t length = 0;
    CHECK(!gb_provider_subtree_from_model(styled, &options, &bytes, &length));
    struct gb_bytes blob = {bytes, length};
    struct gb_geometry_measurement measure;
    float caret[4];
    CHECK(!gb_provider_subtree_measure(blob, &measure));
    CHECK(measure.content[0].preferred == width * 8 && measure.content[1].preferred == height * 16);
    CHECK(gb_provider_subtree_caret(blob, caret) == 1 && caret[0] == (float)strlen(marker) * 8 &&
          caret[1] == (float)(height - 9) * 16 && caret[2] == 8 && caret[3] == 16);
    uint32_t cmds = gb_get_u32(bytes + 44);
    CHECK(gb_get_u32(bytes + 40) == 1 && cmds == 2 * colored + 1);
    const uint8_t *draws = bytes + GB_PROVIDER_SUBTREE_HEADER + sizeof(struct gb_provider_node);
    const uint8_t *text = draws + (size_t)cmds * sizeof(struct gb_provider_cmd);
    for (uint32_t i = 0; i < cmds; ++i) {
        struct gb_provider_cmd cmd;
        memcpy(&cmd, draws + (size_t)i * sizeof(cmd), sizeof(cmd));
        uint32_t op = cmd.kind & GB_PROV_CMD_KIND_MASK;
        if (i < colored)
            CHECK(op == GB_PROV_CMD_RECT);
        else if (i < cmds - 1)
            CHECK(op == GB_PROV_CMD_TEXT && cmd.text_len == 1 &&
                  text[cmd.text_offset] == "AB"[(i - colored) % 2]);
        else
            CHECK(op == GB_PROV_CMD_TEXT && cmd.text_len == strlen(marker) &&
                  !memcmp(text + cmd.text_offset, marker, cmd.text_len));
    }
    free(bytes);
    gb_model_release(plain);
    gb_model_release(styled);
    submit_text_action(lease, "input", "\r");
}

static struct gb_file_scan *scan_guest(struct gb_epoch_allocator *epochs, struct gb_declarations *d,
                                       int root)
{
    struct gb_file_scan *scan = nullptr;
    CHECK(gb_epoch_reserve(epochs, 1, &scan_owner) == 0 &&
          gb_file_scan_start(&scan, reactor, scan_owner, d, root, root, 2, 1 << 20,
                             UINT64_C(10000000000), gb_test_preparer(), false) == 0);
    uint64_t end = test_now() + UINT64_C(30000000000);
    while (gb_file_scan_result(scan, nullptr) != 1) {
        CHECK(test_now() < end && gb_file_scan_progress(scan) >= 0);
        if (gb_file_scan_result(scan, nullptr) != 1)
            turn(end);
    }
    return scan;
}

static void await_refusal(const struct gb_scope_lease *lease, int error)
{
    uint64_t end = test_now() + UINT64_C(30000000000);
    for (;;) {
        progress_all();
        struct gb_configured_status st = {};
        CHECK(!gb_scopes_instance_status(lease, &st) && !st.initialized && test_now() < end);
        if (st.closed) {
            CHECK(st.error == error);
            return;
        }
        turn(end);
    }
}

static void drain_instance(uint64_t instance)
{
    uint64_t end = test_now() + UINT64_C(30000000000);
    struct gb_configured_status st;
    for (;;) {
        progress_all();
        int r = gb_scopes_status_by_id(scopes, instance, &st);
        if (r == -ESTALE)
            return;
        CHECK(!r && test_now() < end);
        turn(end);
    }
}
static void discard_guest(struct gb_scope_lease *lease, struct gb_scope_catalog *catalog)
{
    uint64_t id = lease->instance;
    CHECK(!gb_scopes_release(lease) && !gb_scopes_discard(scopes, catalog));
    drain_instance(id);
}

static struct gb_scope_lease stage_guest(struct gb_declarations *d, struct gb_file_scan *scan,
                                         struct gb_scope_catalog **cat)
{
    CHECK(!gb_scopes_stage(scopes, d, scan, cat));
    struct gb_scope_lease lease = {};
    int r;
    uint64_t end = test_now() + UINT64_C(30000000000);
    while ((r = gb_scopes_acquire_from(scopes, *cat, 0, (struct gb_scope_contexts){}, &lease)) ==
           -EAGAIN) {
        CHECK(test_now() < end);
        turn(end);
    }
    CHECK(!r);
    return lease;
}

static struct gb_model *clipboard(const struct gb_scope_lease *lease, struct gb_bytes *bytes)
{
    struct gb_model *model = nullptr;
    struct gb_model_value cell;
    uint32_t col;
    bool stale;
    CHECK(!gb_scopes_model(lease, GB_BYTES_LITERAL("clipboard"), &model, &stale) && !stale);
    CHECK(!gb_model_find_column(model, GB_BYTES_LITERAL("text"), &col) &&
          !gb_model_get(model, 0, col, &cell) && cell.present);
    *bytes = cell.text;
    return model;
}

static bool build_fixture(char path[static PATH_MAX], const char *relative)
{
    gb_test_build_path(path, PATH_MAX, relative);
    if (access(path, R_OK) == 0)
        return true;
    CHECK(errno == ENOENT);
    return false;
}

int main(void)
{
    unsigned fds_before = descriptor_count();
    char compiler_bin[PATH_MAX], worker_bin[PATH_MAX], preparer_bin[PATH_MAX];
    char wasm_raw[PATH_MAX], fw_raw[PATH_MAX], kern_raw[PATH_MAX], disk_path[PATH_MAX];
    gb_test_build_path(compiler_bin, sizeof(compiler_bin), "libexec/gaybar-compiler");
    gb_test_build_path(worker_bin, sizeof(worker_bin), "libexec/gaybar-worker");
    if (access(worker_bin, X_OK) != 0)
        gb_test_build_path(worker_bin, sizeof(worker_bin), "gaybar-worker");
    gb_test_build_path(preparer_bin, sizeof(preparer_bin), "libexec/gaybar-prepare");

    bool firmware = build_fixture(fw_raw, "libexec/workspace/fw_jump.bin");
    bool kernel = build_fixture(kern_raw, "libexec/workspace/Image");
    bool disk = build_fixture(disk_path, "libexec/workspace/workspace.ext4");
    if (!firmware && !kernel && !disk) {
        puts("workspace terminal: skipped (build has no RV64 guest images)");
        return 0;
    }
    CHECK(firmware && kernel && disk);
    gb_test_build_path(wasm_raw, sizeof(wasm_raw), "libexec/modules/linux-rv64.wasm");
    char *wasm_path = realpath(wasm_raw, nullptr);
    char *fw_path = realpath(fw_raw, nullptr);
    char *kern_path = realpath(kern_raw, nullptr);
    CHECK(wasm_path && fw_path && kern_path);

    char run_dir[] = "/tmp/gaybar-ws-term-XXXXXX";
    CHECK(mkdtemp(run_dir) != nullptr);
    int root = open(run_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0 && mkdirat(root, "guest", 0700) == 0);
    int guest_fd = openat(root, "guest", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(guest_fd >= 0);
    gb_test_copy_fd_into(guest_fd, "workspace.ext4", disk_path, 0600);
    CHECK(close(guest_fd) == 0);
    int cache = gb_test_open_seeded_cache(root, "cache");

    struct gb_ring_config rc = gb_ring_default_config();
    struct gb_ring_diagnostic diag = {};
    CHECK(gb_reactor_create(&reactor, &rc, &diag) == 0 &&
          gb_services_create(&services, reactor) == 0);

    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 2000);
    struct gb_scope_budget budget;
    gb_scope_budget_init(&budget, (struct gb_scope_limits){16, 64ULL << 20, 1024ULL << 20});
    struct gb_scopes_options opts = {.backend = {.compiler = compiler_bin,
                                                 .worker = worker_bin,
                                                 .preparer = preparer_bin,
                                                 .epochs = &epochs,
                                                 .config_directory = root,
                                                 .bundle_directory = -1,
                                                 .cache_directory = cache,
                                                 .file_parallelism = 2,
                                                 .service_budget = 8u << 20,
                                                 .allocation_budget = 8u << 20},
                                     .epochs = &epochs,
                                     .budget = &budget,
                                     .metadata_bytes = 4u << 20,
                                     .starting_limit = 2,
                                     .admission_timeout_ns = UINT64_C(90000000000)};

    char kdl1[16384];
    snprintf(kdl1, sizeof(kdl1),
             "schema 1\n"
             "provider guest module=\"%s\" scope=global start=eager {\n"
             "    imports bar.monotonic_ns bar.entropy\n"
             "    config rows=24 columns=80 publish_interval=\"20ms\"\n"
             "    limits cpu_share=0.8 slice_target=\"2ms\" memory_pages=8192 "
             "input_bytes=\"272KiB\" output_bytes=\"256KiB\" pending_events=2 call_timeout=\"10s\" "
             "startup_timeout=\"90s\" shutdown_grace=\"45s\"\n"
             "    grants {\n"
             "        disk kind=block { config path=\"guest/workspace.ext4\" writable=#true }\n"
             "        firmware kind=asset { config path=\"%s\" chunk_bytes=\"32KiB\" }\n"
             "        kernel kind=asset { config path=\"%s\" chunk_bytes=\"256KiB\" }\n"
             "        time kind=clock\n"
             "    }\n"
             "}\n"
             "view v type=text text=ws\n"
             "output view=v\n",
             wasm_path, fw_path, kern_path);

    struct gb_declarations *d1 = prepare_decl(kdl1);
    CHECK(gb_scopes_create(&scopes, reactor, services, d1, &opts) == 0);

    struct gb_scope_lease lease1 = {};
    CHECK(gb_scopes_acquire(scopes, 0, (struct gb_scope_contexts){}, &lease1) == 0);
    await_table_text(&lease1, "summary", "phase", "off");

    submit_text_action(&lease1, "start", nullptr);
    await_table_text(&lease1, "console", "text", "workspace #");
    submit_text_action(&lease1, "input", "stty -echo\r");
    verify_cursor_only(&lease1);
    verify_dense_screen(&lease1, 160, 36, "DENSE_READY");
    verify_dense_screen(&lease1, 240, 52, "STREAM_READY");

    submit_text_action(
        &lease1, "input",
        "printf '\\033[2J\\033[H\\033[1;3;4;38;2;255;64;128;48;2;16;32;48mSGRSPAN\\033[0m "
        "\\033[2;7mDIMINV\\033[0m\\r\\nSCROLLLINE1\\r\\n'\r");
    await_table_text(&lease1, "console", "text", "SGRSPAN DIMINV");

    struct gb_model *spans = nullptr;
    bool stale = false;
    CHECK(gb_scopes_model(&lease1, GB_BYTES_LITERAL("console_spans"), &spans, &stale) == 0 &&
          !stale);
    uint32_t c_text, c_fg, c_bg, c_bold, c_italic, c_under, c_dim, c_inv, c_hasbg;
    CHECK(gb_model_find_column(spans, GB_BYTES_LITERAL("text"), &c_text) == 0 &&
          gb_model_find_column(spans, GB_BYTES_LITERAL("fg"), &c_fg) == 0 &&
          gb_model_find_column(spans, GB_BYTES_LITERAL("bg"), &c_bg) == 0 &&
          gb_model_find_column(spans, GB_BYTES_LITERAL("bold"), &c_bold) == 0 &&
          gb_model_find_column(spans, GB_BYTES_LITERAL("italic"), &c_italic) == 0 &&
          gb_model_find_column(spans, GB_BYTES_LITERAL("underline"), &c_under) == 0 &&
          gb_model_find_column(spans, GB_BYTES_LITERAL("dim"), &c_dim) == 0 &&
          gb_model_find_column(spans, GB_BYTES_LITERAL("inverse"), &c_inv) == 0 &&
          gb_model_find_column(spans, GB_BYTES_LITERAL("has_bg"), &c_hasbg) == 0);

    bool found_sgr = false, found_diminv = false;
    for (uint32_t i = 0; i < gb_model_rows(spans); ++i) {
        struct gb_model_value vt_val, vfg, vbg, vb, vi, vu, vd, vinv, vhb;
        CHECK(gb_model_get(spans, i, c_text, &vt_val) == 0 &&
              gb_model_get(spans, i, c_fg, &vfg) == 0 && gb_model_get(spans, i, c_bg, &vbg) == 0 &&
              gb_model_get(spans, i, c_bold, &vb) == 0 &&
              gb_model_get(spans, i, c_italic, &vi) == 0 &&
              gb_model_get(spans, i, c_under, &vu) == 0 &&
              gb_model_get(spans, i, c_dim, &vd) == 0 &&
              gb_model_get(spans, i, c_inv, &vinv) == 0 &&
              gb_model_get(spans, i, c_hasbg, &vhb) == 0);
        if (vt_val.text.length == 7 && !memcmp(vt_val.text.data, "SGRSPAN", 7)) {
            CHECK(vfg.text.length == 7 && !memcmp(vfg.text.data, "#ff4080", 7));
            CHECK(vbg.text.length == 7 && !memcmp(vbg.text.data, "#102030", 7));
            CHECK(vb.boolean && vi.boolean && vu.boolean && !vd.boolean && !vinv.boolean &&
                  vhb.boolean);
            found_sgr = true;
        } else if (vt_val.text.length == 6 && !memcmp(vt_val.text.data, "DIMINV", 6)) {
            CHECK(vfg.text.length == 7 && !memcmp(vfg.text.data, "#161821", 7));
            CHECK(vbg.text.length == 7 && !memcmp(vbg.text.data, "#f1f1f1", 7));
            CHECK(vd.boolean && vinv.boolean && vhb.boolean);
            found_diminv = true;
        }
    }
    gb_model_release(spans);
    CHECK(found_sgr && found_diminv);

    struct gb_config_value sel_nodes[5] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 4}},
        {.key = GB_BYTES_LITERAL("end_col"), .kind = GB_CONFIG_U64, .bits = 13},
        {.key = GB_BYTES_LITERAL("end_row"), .kind = GB_CONFIG_U64, .bits = 0},
        {.key = GB_BYTES_LITERAL("start_col"), .kind = GB_CONFIG_U64, .bits = 0},
        {.key = GB_BYTES_LITERAL("start_row"), .kind = GB_CONFIG_U64, .bits = 0}};
    CHECK(submit_action(&lease1, "select", sel_nodes, 5) == 1);

    struct gb_config_value empty_table[1] = {{.kind = GB_CONFIG_TABLE, .children = {1, 0}}};
    uint64_t copied = submit_action(&lease1, "copy_selection", empty_table, 1);
    CHECK(copied == 14);
    await_table_text(&lease1, "clipboard", "text", "SGRSPAN DIMINV");

    struct gb_config_value clamp_nodes[3] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 2}},
        {.key = GB_BYTES_LITERAL("columns"), .kind = GB_CONFIG_U64, .bits = 999},
        {.key = GB_BYTES_LITERAL("rows"), .kind = GB_CONFIG_U64, .bits = 2}};
    uint64_t clamped_detail = submit_action(&lease1, "resize", clamp_nodes, 3);
    CHECK(clamped_detail == ((500ULL << 16) | 4ULL));

    struct gb_config_value resize_nodes[3] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 2}},
        {.key = GB_BYTES_LITERAL("columns"), .kind = GB_CONFIG_U64, .bits = 132},
        {.key = GB_BYTES_LITERAL("rows"), .kind = GB_CONFIG_U64, .bits = 43}};
    uint64_t resize_detail = submit_action(&lease1, "resize", resize_nodes, 3);
    CHECK(resize_detail == ((132ULL << 16) | 43ULL));

    submit_text_action(&lease1, "input",
                       "for i in 1 2 3 4 5 6 7 8 9 10; do s=$(stty size </dev/ttyS0); "
                       "[ \"$s\" = '43 132' ] && break; sleep 0.05; done; printf 'WINSZ=%s\\n' "
                       "\"$(stty size </dev/ttyS0)\"\r");
    await_table_text(&lease1, "console", "text", "WINSZ=43 132");

    submit_text_action(&lease1, "input",
                       "printf '\\033[3J\\033[2J\\033[HKEEPCLIP\\n'; "
                       "awk 'BEGIN{srand(17); for(i=0;i<2000;i++){for(j=0;j<12;j++) "
                       "printf \"%09d\",int(rand()*1000000000); print \"\"}}'; "
                       "echo READYCLIP; IFS= read -r k; "
                       "printf '\\033[3J\\033[2J\\033[HCLIP_CLEARED\\n'\r");
    await_table_text(&lease1, "console", "text", "READYCLIP");
    struct gb_config_value all[] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 1}},
        {.key = GB_BYTES_LITERAL("all"), .kind = GB_CONFIG_BOOL, .bits = 1}};
    uint64_t copied_all = submit_action(&lease1, "copy_selection", all, 2);
    CHECK(copied_all > (128u << 10) && copied_all < (250u << 10));
    await_table_text(&lease1, "clipboard", "text", "KEEPCLIP");
    struct gb_bytes original;
    struct gb_model *saved_clipboard = clipboard(&lease1, &original);
    CHECK(original.length == copied_all);

    char kdl2[16384];
    snprintf(kdl2, sizeof(kdl2),
             "schema 1\n"
             "provider guest module=\"%s\" scope=global start=eager {\n"
             "    imports bar.monotonic_ns bar.entropy\n"
             "    config rows=43 columns=132 publish_interval=\"25ms\"\n"
             "    limits cpu_share=0.8 slice_target=\"2ms\" memory_pages=8192 "
             "input_bytes=\"272KiB\" output_bytes=\"256KiB\" pending_events=2 call_timeout=\"10s\" "
             "startup_timeout=\"90s\" shutdown_grace=\"45s\"\n"
             "    grants {\n"
             "        disk kind=block { config path=\"guest/workspace.ext4\" writable=#true }\n"
             "        firmware kind=asset { config path=\"%s\" chunk_bytes=\"32KiB\" }\n"
             "        kernel kind=asset { config path=\"%s\" chunk_bytes=\"256KiB\" }\n"
             "        time kind=clock\n"
             "    }\n"
             "}\n"
             "view v type=text text=ws2\n"
             "output view=v\n",
             wasm_path, fw_path, kern_path);
    free(wasm_path);
    free(fw_path);
    free(kern_path);

    struct gb_declarations *d2 = prepare_decl(kdl2);
    struct gb_file_scan *scan = scan_guest(&epochs, d2, root);
    uint64_t end;
    struct gb_scope_catalog *cat = nullptr;
    struct gb_scope_catalog *active = gb_scopes_current(scopes);
    struct gb_scope_lease rejected = stage_guest(d2, scan, &cat);
    CHECK(gb_scopes_publish(scopes, cat, nullptr) == -EAGAIN &&
          gb_scopes_current(scopes) == active);
    await_refusal(&rejected, -EMSGSIZE);
    CHECK(gb_scopes_publish(scopes, cat, nullptr) == -EMSGSIZE &&
          gb_scopes_current(scopes) == active);
    discard_guest(&rejected, cat);
    uint64_t requested;
    CHECK(!gb_scopes_checkpoint(&lease1, &requested) && gb_scopes_retire(&lease1) == -EAGAIN);
    end = test_now() + UINT64_C(30000000000);
    int save_result;
    while ((save_result = gb_scopes_checkpoint_status(&lease1, requested)) == -EINPROGRESS) {
        CHECK(test_now() < end);
        turn(end);
    }
    CHECK(save_result == -EMSGSIZE);
    /* Copy from the live terminal again. The failed SAVE must preserve its history. */
    CHECK(submit_action(&lease1, "copy_selection", all, 2) == copied_all);
    submit_text_action(&lease1, "input", "\r");
    await_table_text(&lease1, "console", "text", "CLIP_CLEARED");
    submit_text_action(&lease1, "shutdown", nullptr);
    await_table_text(&lease1, "summary", "phase", "halted");
    /* A fitting SAVE can still exceed the successor's input quota. Its INIT must
     * never admit it as a replacement or turn this failure into a cold start. */
    char small_kdl[sizeof(kdl2)];
    strcpy(small_kdl, kdl2);
    char *input = strstr(small_kdl, "272KiB");
    char *chunk = strstr(small_kdl, "chunk_bytes=\"256KiB");
    CHECK(input && chunk);
    memcpy(input, "128KiB", 6);
    memcpy(chunk + strlen("chunk_bytes=\""), "100KiB", 6);
    struct gb_declarations *narrow = prepare_decl(small_kdl);
    struct gb_file_scan *narrow_scan = scan_guest(&epochs, narrow, root);
    struct gb_scope_lease small = stage_guest(narrow, narrow_scan, &cat);
    await_refusal(&small, -EMSGSIZE);
    CHECK(gb_scopes_publish(scopes, cat, nullptr) == -EMSGSIZE &&
          gb_scopes_current(scopes) == active);
    discard_guest(&small, cat);
    CHECK(!gb_file_scan_destroy(&narrow_scan));
    gb_declarations_destroy(&narrow);
    char auto_kdl[sizeof(kdl2) + 32];
    const char *settings = strstr(kdl2, "rows=43");
    CHECK(settings);
    CHECK(snprintf(auto_kdl, sizeof(auto_kdl), "%.*sauto_start=#true %s", (int)(settings - kdl2),
                   kdl2, settings) > 0);
    char *out_limit = strstr(auto_kdl, "output_bytes=\"256KiB");
    CHECK(out_limit);
    out_limit += strlen("output_bytes=\"");
    memcpy(out_limit, "128KiB", 6);
    struct gb_declarations *small_output = prepare_decl(auto_kdl);
    struct gb_file_scan *output_scan = scan_guest(&epochs, small_output, root);
    struct gb_scope_lease parked = stage_guest(small_output, output_scan, &cat);
    await_refusal(&parked, -EMSGSIZE);
    CHECK(gb_scopes_publish(scopes, cat, nullptr) == -EMSGSIZE &&
          gb_scopes_current(scopes) == active);
    discard_guest(&parked, cat);
    CHECK(!gb_file_scan_destroy(&output_scan));
    gb_declarations_destroy(&small_output);
    memcpy(out_limit, "256KiB", 6);
    struct gb_scope_lease lease2 = stage_guest(d2, scan, &cat);
    CHECK(lease2.instance != lease1.instance);
    end = test_now() + UINT64_C(30000000000);
    for (;;) {
        progress_all();
        struct gb_configured_status st = {};
        CHECK(gb_scopes_instance_status(&lease2, &st) == 0 && !st.error && test_now() < end);
        if (st.initialized && st.module.restore_completed)
            break;
        turn(end);
    }
    struct gb_scope_change ch = {};
    CHECK(gb_scopes_publish(scopes, cat, &ch) == 0 && ch.started == 1);
    CHECK(gb_file_scan_destroy(&scan) == 0);
    uint64_t old_instance = lease1.instance;
    CHECK(gb_scopes_release(&lease1) == 0);
    drain_instance(old_instance);

    await_table_text(&lease2, "summary", "phase", "halted");
    await_table_text(&lease2, "console", "text", "CLIP_CLEARED");
    await_table_text(&lease2, "clipboard", "text", "KEEPCLIP");
    struct gb_bytes restored;
    struct gb_model *restored_clipboard = clipboard(&lease2, &restored);
    CHECK(original.length == restored.length &&
          !memcmp(original.data, restored.data, original.length));
    gb_model_release(saved_clipboard);
    gb_model_release(restored_clipboard);

    struct gb_declarations *autostart = prepare_decl(auto_kdl);
    struct gb_file_scan *auto_scan = scan_guest(&epochs, autostart, root);
    struct gb_scope_lease booting = stage_guest(autostart, auto_scan, &cat);
    end = test_now() + UINT64_C(30000000000);
    for (;;) {
        progress_all();
        struct gb_configured_status st;
        CHECK(!gb_scopes_instance_status(&booting, &st) && !st.error && test_now() < end);
        if (st.initialized) {
            CHECK(st.module.restore_completed);
            break;
        }
        turn(end);
    }
    CHECK(!gb_scopes_publish(scopes, cat, nullptr) && !gb_file_scan_destroy(&auto_scan));
    CHECK(gb_scopes_release(&lease2) == 0);
    await_table_text(&booting, "summary", "phase", "running");
    await_table_text(&booting, "console", "text", "Run /sbin/init as init process");
    await_table_text(&booting, "console", "text", "workspace #");
    submit_text_action(&booting, "input", "printf 'RESTORE_REPLAY_%s\\n' OK\r");
    await_table_text(&booting, "console", "text", "RESTORE_REPLAY_OK");
    submit_text_action(&booting, "shutdown", nullptr);
    await_table_text(&booting, "summary", "phase", "halted");
    CHECK(!gb_scopes_release(&booting));
    gb_declarations_destroy(&autostart);
    end = test_now() + UINT64_C(30000000000);
    CHECK(gb_scopes_stop(scopes) == 0);
    for (;;) {
        progress_all();
        struct gb_scopes_status st = {};
        CHECK(gb_scopes_status(scopes, &st) == 0 && test_now() < end);
        if (st.closed)
            break;
        turn(end);
    }
    CHECK(gb_scopes_destroy(&scopes) == 0);
    gb_declarations_destroy(&d2);
    gb_declarations_destroy(&d1);
    CHECK(gb_services_destroy(&services) == 0 && gb_reactor_destroy(&reactor) == 0);

    gb_test_wipe_dir(cache);
    CHECK(close(cache) == 0 && unlinkat(root, "cache", AT_REMOVEDIR) == 0);
    CHECK(unlinkat(root, "guest/workspace.ext4", 0) == 0 &&
          unlinkat(root, "guest", AT_REMOVEDIR) == 0 && close(root) == 0 && rmdir(run_dir) == 0);
    CHECK(descriptor_count() == fds_before);
    printf("workspace terminal passed with 19781 draw commands, %u clipboard bytes restored "
           "and an interactive second boot\n",
           original.length);
    return 0;
}
