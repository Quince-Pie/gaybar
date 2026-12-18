/* Compare a live terminal or phase string with independently drawn literal
 * text on the same surface. Fixed logical widths yield integral pixel origins
 * at both fractional scales, including the one-pixel extent rounding. */
static struct {
    bool off, shell, marker, halted, memory;
    uint32_t width;
} display_result[3];
static uint64_t workspace_held_hash(struct server_surface *view)
{
    struct held_buffer *held = wl_container_of(view->held.next, held, link);
    struct wl_shm_buffer *b = wl_shm_buffer_get(held->resource);
    CHECK(b);
    wl_shm_buffer_begin_access(b);
    const uint8_t *p = wl_shm_buffer_get_data(b);
    size_t n = (size_t)wl_shm_buffer_get_stride(b) * (size_t)wl_shm_buffer_get_height(b);
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < n; ++i)
        hash = (hash ^ p[i]) * UINT64_C(1099511628211);
    wl_shm_buffer_end_access(b);
    return hash;
}
static bool equal_cells(struct wl_shm_buffer *b, uint32_t left, uint32_t right, uint32_t logical,
                        uint32_t scale)
{
    unsigned a = left * scale / 120, z = right * scale / 120, n = logical * scale / 120;
    const uint8_t *data = wl_shm_buffer_get_data(b);
    uint32_t ink = 0;
    int h = wl_shm_buffer_get_height(b), stride = wl_shm_buffer_get_stride(b);
    for (int y = 2; y < h - 2; ++y) {
        const uint8_t *row = data + (size_t)y * (size_t)stride;
        for (unsigned j = 0; j < n - 2; ++j) {
            uint32_t x, q;
            memcpy(&x, row + 4 * (a + j), 4);
            memcpy(&q, row + 4 * (z + j), 4);
            if (x != q)
                return false;
            ink += x != expected_background;
        }
    }
    return ink >= 6;
}
static void workspace_pixels(struct server_surface *view, struct wl_shm_buffer *buffer)
{
    unsigned i = !strcmp(view->output->name, "C") ? 2u : (unsigned)!strcmp(view->output->name, "B");
    uint32_t w = (uint32_t)wl_shm_buffer_get_width(buffer), scale = w == 962 ? 180u : 150u;
    CHECK(w == 802 || w == 962);
    display_result[i].width = w;
    display_result[i].off = equal_cells(buffer, 0, 96, 48, scale);
    display_result[i].halted = equal_cells(buffer, 48, 96, 48, scale);
    display_result[i].shell = equal_cells(buffer, 144, 256, 112, scale);
    display_result[i].marker = equal_cells(buffer, 368, 480, 112, scale);
    display_result[i].memory = equal_cells(buffer, 592, 616, 24, scale);
}
static void workspace_click(struct input_seat *seat, uint32_t code)
{
    button(seat, code, true);
    button(seat, code, false);
}
#include "helpers/ime_server.h"
#include "helpers/keyboard_layout.h"
#include "workspace_capture.h"
#include <limits.h>
#include <linux/input-event-codes.h>
static struct keyboard_layout workspace_layout;
static void workspace_setup_keyboard(struct input_seat *s)
{
    wl_keyboard_send_keymap(s->keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, workspace_layout.fd,
                            workspace_layout.extent);
    wl_keyboard_send_repeat_info(s->keyboard, 0, 0);
}
static unsigned workspace_type(struct input_seat *s, struct server_surface *v, const char *text)
{
    struct wl_array held;
    wl_array_init(&held);
    static uint32_t serial = 1000;
    uint32_t mask = 0;
    if (v)
        wl_keyboard_send_enter(s->keyboard, serial++, v->resource, &held);
    wl_keyboard_send_modifiers(s->keyboard, serial++, 0, 0, 0, 0);
    unsigned events = 0;
    while (*text) {
        uint32_t cp = (uint8_t)*text++;
        xkb_keysym_t sym = cp == '\r' ? XKB_KEY_Return : xkb_utf32_to_keysym(cp);
        xkb_keycode_t code = 0;
        uint32_t mods = 0;
        for (unsigned level = 0; !code && level < 2; ++level) {
            for (xkb_keycode_t i = xkb_keymap_min_keycode(workspace_layout.keymap);
                 i <= xkb_keymap_max_keycode(workspace_layout.keymap); ++i) {
                const xkb_keysym_t *syms;
                if (xkb_keymap_key_get_syms_by_level(workspace_layout.keymap, i, 0, level, &syms) ==
                        1 &&
                    syms[0] == sym) {
                    code = i;
                    mods = level ? workspace_layout.shift : 0;
                    break;
                }
            }
        }
        CHECK(code >= 8);
        if (mods != mask) {
            mask = mods;
            wl_keyboard_send_modifiers(s->keyboard, serial++, mask, 0, 0, 0);
        }
        wl_keyboard_send_key(s->keyboard, serial, serial, code - 8, WL_KEYBOARD_KEY_STATE_PRESSED);
        ++serial;
        wl_keyboard_send_key(s->keyboard, serial, serial, code - 8, WL_KEYBOARD_KEY_STATE_RELEASED);
        ++serial;
        events += 2;
    }
    wl_array_release(&held);
    return events;
}
static void workspace_key_pair(struct input_seat *s, uint32_t code, uint32_t mask, bool repeat)
{
    static uint32_t serial = 9000;
    wl_keyboard_send_modifiers(s->keyboard, serial++, mask, 0, 0, 0);
    wl_keyboard_send_key(s->keyboard, serial, serial, code, WL_KEYBOARD_KEY_STATE_PRESSED);
    ++serial;
    if (repeat) {
        wl_keyboard_send_key(s->keyboard, serial, serial, code, WL_KEYBOARD_KEY_STATE_REPEATED);
        ++serial;
    }
    wl_keyboard_send_key(s->keyboard, serial, serial, code, WL_KEYBOARD_KEY_STATE_RELEASED);
    ++serial;
}
static const char workspace_memory_sample[] =
    "MemTotal: 8192 kB\nMemAvailable: 4096 kB\nSwapTotal: 8 kB\nSwapFree: 1 kB\n";
static int make_oracle_configuration(const char *source, const char *config, int directory)
{
    FILE *in = fopen(source, "re"), *out = fopen(config, "wxe");
    CHECK(in && out);
    char *line = nullptr;
    size_t len = 0;
    bool found = false;
    while (getline(&line, &len, in) >= 0) {
        if (!strncmp(line, "view ", 5)) {
            found = true;
            break;
        }
        CHECK(fputs(line, out) >= 0);
    }
    free(line);
    CHECK(found && !fclose(in));
    /* cmd is a literal argument supplied by this test. The guest clears the
     * VT and emits the marker only after the ordinary Linux sync completes. */
    int mem = openat(directory, "display-meminfo", O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    CHECK(directory >= 0 && mem >= 0 &&
          write(mem, workspace_memory_sample, sizeof(workspace_memory_sample) - 1) ==
              sizeof(workspace_memory_sample) - 1);
    CHECK(fputs("provider mem module=\"bundle:modules/memory.wasm\" start=on-demand {\n"
                "    (array)imports bar.monotonic_ns\n"
                "    config interval=\"40ms\"\n"
                "    grants {\n"
                "        stats kind=snapshot { config path=display-meminfo max_bytes=512 }\n"
                "        schedule kind=timer\n"
                "    }\n"
                "}\n"
                "view main layout=row {\n"
                "    style gap=0 padding=0\n"
                "    actions {\n"
                "        key provider=workspace action=key {\n"
                "            args {\n"
                "                keycode @event=keycode\n"
                "                state @event=state\n"
                "                keysym @event=keysym\n"
                "                modifiers @event=modifiers\n"
                "                consumed @event=consumed\n"
                "                base_codepoint @event=base_codepoint\n"
                "                composing @event=composing\n"
                "                text @event=text\n"
                "            }\n"
                "        }\n"
                "        click provider=workspace action=start\n"
                "        secondary-click provider=workspace action=input { args text=\"printf "
                "'bar-owned guest volume' > /workspace/wayland-persisted; sync; printf "
                "'\\\\033[2J\\\\033[HWORKSPACE-LIVE\\\\r\\\\n'; sleep 120\\r\" }\n"
                "        middle-click provider=workspace action=shutdown\n"
                "    }\n",
                out) >= 0);
    const char *labels[] = {"off",   "halted",         nullptr, "workspace #",
                            nullptr, "WORKSPACE-LIVE", nullptr};
    for (unsigned i = 0; i < 7; ++i) {
        if (labels[i])
            CHECK(fprintf(out, "text \"%s\" { style width=%u }\n", labels[i], i < 3 ? 48 : 112) >
                  0);
        else
            CHECK(fprintf(out,
                          "text {\n"
                          "    source provider=workspace table=\"%s\" row=%u\n"
                          "    parts { - column=\"%s\" fallback=\"\" }\n"
                          "    style width=%u\n"
                          "}\n",
                          i == 2 ? "summary" : "console", i == 4 ? 23 : 0,
                          i == 2 ? "phase" : "text", i == 2 ? 48 : 112) > 0);
    }
    CHECK(fputs("text \"0\" { style width=24 }\n"
                "text {\n"
                "    source provider=mem table=summary row=0\n"
                "    parts { - column=swap_free fallback=\"\" }\n"
                "    style width=24\n"
                "}\n"
                "}\n"
                "output view=main height=31 keyboard=on-demand\n",
                out) >= 0 &&
          !fclose(out));
    return mem;
}
static int workspace_wayland(char **argv, bool sample, bool reload)
{
    char *source = nullptr, *config = nullptr, *fonts = nullptr;
    CHECK(asprintf(&source, "%s/gaybar.kdl", argv[4]) > 0 &&
          asprintf(&config, "%s/display-test.kdl", argv[4]) > 0 &&
          asprintf(&fonts, "%s/fonts-test.conf", argv[4]) > 0);
    int directory = open(argv[4], O_DIRECTORY | O_CLOEXEC);
    CHECK(directory >= 0);
    int mem = sample ? -1 : make_oracle_configuration(source, config, directory);
    if (sample)
        fixture_height = 440;
    char control_sock[1024];
    CHECK(snprintf(control_sock, sizeof(control_sock), "%s/control.sock", argv[4]) > 0);
    if (mkdirat(directory, "gaybar", 0700) < 0)
        CHECK(errno == EEXIST);
    int gb_fd = openat(directory, "gaybar", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    CHECK(gb_fd >= 0);
    int aot_fd = gb_test_open_seeded_cache(gb_fd, "aot");
    CHECK(!close(aot_fd) && !close(gb_fd));
    if (argv[3] && argv[3][0]) {
        FILE *out = fopen(fonts, "wxe");
        CHECK(out &&
              fprintf(out,
                      "<fontconfig><dir>%s</dir><cachedir "
                      "prefix=\"xdg\">fontconfig</cachedir></fontconfig>",
                      argv[3]) > 0 &&
              !fclose(out) && !setenv("FONTCONFIG_FILE", fonts, 1));
    } else {
        CHECK(getenv("FONTCONFIG_FILE") != nullptr);
    }
    CHECK(!setenv("XDG_CACHE_HOME", argv[4], 1) &&
          !setenv("GAYBAR_CONTROL_SOCKET", control_sock, 1));
    automatic_server = true;
    expected_namespace = "gaybar";
    inspect_pixels = sample ? template_pixels : workspace_pixels;
    expected_background = UINT32_C(0xff171b20);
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
                           bind_fractional) &&
          wl_global_create(server, &wp_cursor_shape_manager_v1_interface, 2, nullptr,
                           input_bind_cursor));
    struct output_fixture outputs[3] = {{.name = "A"}, {.name = "B"}, {.name = "C"}};
    for (unsigned i = 0; i < 2; ++i)
        CHECK((outputs[i].global =
                   wl_global_create(server, &wl_output_interface, 4, &outputs[i], bind_output)));
    workspace_layout = keyboard_layout_create("us", nullptr);
    struct input_seat seat = {.name = "workspace-seat",
                              .configure_keyboard = workspace_setup_keyboard};
    /* Use the installed locale tables, independently of local desktop preferences. */
    char *compose = nullptr;
    CHECK(asprintf(&compose, "%s/test-compose", argv[4]) > 0);
    FILE *table = fopen(compose, "wxe");
    CHECK(table && fputs("include \"%L\"\n", table) >= 0 && !fclose(table) &&
          !setenv("XCOMPOSEFILE", compose, 1) && !setenv("LC_ALL", "en_US.UTF-8", 1));
    unsigned keyboard_actions = 0;
    struct ime_fixture ime = {}, second_ime = {};
    struct input_seat second = {
        .name = "software keyboard", .ime = &second_ime, .no_pointer = true};
    if (sample) {
        seat.ime = &ime;
        tracked_methods[0] = &ime;
        tracked_methods[1] = &second_ime;
        inspect_commit = ime_fixture_surface_commit;
        CHECK(wl_global_create(server, &zwp_text_input_manager_v3_interface, 2, nullptr,
                               ime_fixture_bind) &&
              wl_global_create(server, &wl_seat_interface, 11, &second, input_bind_seat));
    }
    uint8_t *baseline = nullptr, *first_image = nullptr;
    uint64_t other_hash = 0;
    uint32_t second_activation = 0, second_enables = 0;
    uint32_t activation = 0, ack = 0, base_commits = 0;
    struct gb_cursor_rect initial = {};
    CHECK(wl_global_create(server, &wl_seat_interface, 11, &seat, input_bind_seat));
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
    struct wl_client *client = wl_client_create(server, pair[1]);
    CHECK(client);
    client_alive = true;
    client_death.notify = client_destroyed;
    wl_client_add_destroy_listener(client, &client_death);
    CHECK(!setenv("WAYLAND_SOCKET", "3", 1));
    FILE *errors = tmpfile(), *capture = tmpfile();
    posix_spawn_file_actions_t actions;
    CHECK(errors && capture && !posix_spawn_file_actions_init(&actions) &&
          !posix_spawn_file_actions_adddup2(&actions, pair[0], 3) &&
          !posix_spawn_file_actions_adddup2(&actions, fileno(capture), STDOUT_FILENO) &&
          !posix_spawn_file_actions_adddup2(&actions, fileno(errors), STDERR_FILENO));
    char *args[] = {argv[1], "run", "--software-sdr", sample ? source : config, nullptr};
    pid_t pid;
    int status = 0;
    CHECK(!posix_spawn(&pid, argv[1], &actions, nullptr, args, environ) &&
          !posix_spawn_file_actions_destroy(&actions) && !close(pair[0]));
    uint64_t end = test_now() + UINT64_C(160000000000);
    unsigned stage = 0, held = 0, observed_stage = UINT_MAX;
    uint64_t started = 0, memory_seen = 0, shell_seen = 0;
    uint64_t held_pixels = 0;
    bool whole_exit = sample || (!reload && getenv("GB_WORKSPACE_TEST_EXIT") != nullptr);
    bool reloaded = false;
    enum { WAIT_RELOAD_SURFACES = 100 };
    struct server_surface *blocked_a = nullptr, *previous_b = nullptr;
    struct server_surface *a = nullptr, *b = nullptr;
    for (;;) {
        CHECK(!wl_event_loop_dispatch(wl_display_get_event_loop(server), 2));
        if (sample && observed_stage != stage) {
            fprintf(stderr, "template stage %u enables %u/%u serial %u rect %d,%d %dx%d\n", stage,
                    ime.enables, second_ime.enables, ime.serial, ime.rect.x, ime.rect.y,
                    ime.rect.width, ime.rect.height);
            observed_stage = stage;
        }
        wl_display_flush_clients(server);
        for (unsigned i = 0; i < view_count; ++i)
            if (views[i].output && views[i].fractional) {
                if (views[i].output == &outputs[0])
                    a = &views[i];
                else if (views[i].output == &outputs[1])
                    b = &views[i];
            }
        if (sample && a && seat.pointer && template_view.groups == 7) {
            uint64_t now = test_now();
            if (!stage && second_ime.text) {
                ime_fixture_enter(&second_ime, a);
                template_click(&seat, a, 1);
                started = now;
                stage = 1;
            } else if (stage == 1 && b && template_other.hash && template_view.lines >= 12 &&
                       now - started > UINT64_C(10000000000) &&
                       now - template_view.last > UINT64_C(1000000000)) {
                CHECK(seat.keyboard && ime.text && second_ime.text);
                CHECK(!workspace_type(&seat, a, ""));
                ime_fixture_enter(&ime, a);
                stage = 11;
            } else if (stage == 11 && ime.enabled && second_ime.enabled && ime.rect.height > 0 &&
                       second_ime.rect.height > 0) {
                CHECK(ime.purpose == ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_TERMINAL &&
                      (ime.hints & ZWP_TEXT_INPUT_V3_CONTENT_HINT_PREEDIT_SHOWN) &&
                      (second_ime.hints & ZWP_TEXT_INPUT_V3_CONTENT_HINT_PREEDIT_SHOWN));
                activation = ime.serial;
                initial = ime.rect;
                second_activation = second_ime.serial;
                second_enables = second_ime.enables;
                other_hash = template_other.hash;
                baseline = malloc(template_view.bytes);
                CHECK(baseline);
                memcpy(baseline, template_view.rgb, template_view.bytes);
                base_commits = a->commits;
                zwp_text_input_v3_send_preedit_string(ime.text, "候補é", 0, 8);
                zwp_text_input_v3_send_preedit_hint(ime.text, 0, 6,
                                                    ZWP_TEXT_INPUT_V3_PREEDIT_HINT_SELECTION);
                zwp_text_input_v3_send_preedit_hint(ime.text, 3, 8,
                                                    ZWP_TEXT_INPUT_V3_PREEDIT_HINT_SPELLING_ERROR);
                zwp_text_input_v3_send_done(ime.text, activation);
                stage = 12;
            } else if (stage == 12 && a->commits > base_commits && ime.serial > activation &&
                       ime.rect.x > initial.x) {
                CHECK(ime.attached && memcmp(baseline, template_view.rgb, template_view.bytes) &&
                      !memcmp(baseline, template_view.rgb, (size_t)template_view.width * 28 * 3) &&
                      template_other.hash == other_hash);
                char *saved = nullptr;
                CHECK(asprintf(&saved, "%s.preedit.ppm", argv[5]) > 0);
                save_template(saved);
                free(saved);
                first_image = malloc(template_view.bytes);
                CHECK(first_image);
                memcpy(first_image, template_view.rgb, template_view.bytes);
                zwp_text_input_v3_send_preedit_string(second_ime.text, "β", 2, 2);
                zwp_text_input_v3_send_done(second_ime.text, second_ime.serial);
                stage = 16;
            } else if (stage == 16 && second_ime.serial > second_activation &&
                       memcmp(first_image, template_view.rgb, template_view.bytes)) {
                CHECK(ime.rect.x != second_ime.rect.x && ime.rect.height > 0 &&
                      second_ime.rect.height > 0 && template_other.hash == other_hash);
                ime_fixture_leave(&second_ime, a);
                ime_fixture_enter(&second_ime, b);
                stage = 17;
            } else if (stage == 17 && second_ime.enables > second_enables &&
                       !memcmp(first_image, template_view.rgb, template_view.bytes)) {
                zwp_text_input_v3_send_commit_string(second_ime.text, "STALE");
                zwp_text_input_v3_send_done(second_ime.text, second_activation);
                zwp_text_input_v3_send_preedit_string(second_ime.text, "β", 2, 2);
                zwp_text_input_v3_send_done(second_ime.text, second_ime.serial);
                stage = 18;
            } else if (stage == 18 && template_other.hash != other_hash) {
                CHECK(!memcmp(first_image, template_view.rgb, template_view.bytes));
                zwp_text_input_v3_send_done(second_ime.text, second_ime.serial);
                stage = 19;
            } else if (stage == 19 && template_other.hash == other_hash) {
                ack = ime.serial;
                /* An older serial of this activation still clears the preedit. */
                zwp_text_input_v3_send_done(ime.text, activation);
                stage = 13;
            } else if (stage == 13 && !memcmp(baseline, template_view.rgb, template_view.bytes)) {
                CHECK(ime.serial == ack);
                zwp_text_input_v3_send_done(ime.text, ack);
                stage = 14;
            } else if (stage == 14 && ime.serial > ack && ime.rect.x == initial.x) {
                ime_fixture_leave(&ime, a);
                ime_fixture_enter(&ime, a);
                stage = 15;
            } else if (stage == 15 && ime.enables == 2) {
                zwp_text_input_v3_send_commit_string(ime.text, "STALE");
                zwp_text_input_v3_send_done(ime.text, activation);
                keyboard_actions += workspace_type(&seat, nullptr, "printf '%s' 'A");
                zwp_text_input_v3_send_commit_string(ime.text, "編é🌙");
                zwp_text_input_v3_send_done(ime.text, ime.serial);
                zwp_text_input_v3_send_done(ime.text, ime.serial);
                ++keyboard_actions;
                keyboard_actions += workspace_type(
                    &seat, nullptr, "Z' > /workspace/ime-input; sync; uname -rm; pwd\r");
                shell_seen = now;
                stage = 2;
            } else if (stage == 2 && template_view.last > shell_seen &&
                       now - template_view.last > UINT64_C(700000000)) {
                zwp_text_input_v3_send_commit_string(
                    second_ime.text, "printf '%s' '別' > /workspace/ime-osk; sync\r");
                zwp_text_input_v3_send_done(second_ime.text, second_ime.serial);
                ++keyboard_actions;
                shell_seen = now;
                stage = 20;
            } else if (stage == 20 && template_view.last > shell_seen &&
                       now - template_view.last > UINT64_C(700000000)) {
                save_template(argv[5]);
                CHECK(!kill(pid, SIGTERM));
                stage = 7;
            }
        } else if (!sample && a && b && seat.pointer) {
            if (!stage && display_result[0].off && display_result[1].off) {
                wp_fractional_scale_v1_send_preferred_scale(b->fractional, 180);
                stage = 1;
            } else if (stage == 1 && display_result[1].width == 962 && display_result[1].off) {
                wl_pointer_send_enter(seat.pointer, 71, b->resource, 10 * 256, 10 * 256);
                wl_pointer_send_frame(seat.pointer);
                CHECK(!display_result[1].memory);
                hold_output = "A";
                workspace_click(&seat, 272);
                started = test_now();
                stage = 2;
            } else if (stage == 2 && a->frame && !wl_list_empty(&a->held)) {
                CHECK(pwrite(mem, "0", 1,
                             (off_t)(strstr(workspace_memory_sample, "SwapFree: 1") -
                                     workspace_memory_sample + 10)) == 1);
                held = a->commits;
                held_pixels = workspace_held_hash(a);
                stage = 3;
            } else if (stage == 3 && !memory_seen && display_result[1].memory) {
                CHECK(!display_result[1].shell && held == a->commits);
                memory_seen = test_now();
            } else if (stage == 3 && memory_seen && display_result[1].shell && reload &&
                       !reloaded) {
                CHECK(held == a->commits && a->frame && !wl_list_empty(&a->held));
                blocked_a = a;
                hold_after_destroy = a;
                previous_b = b;
                FILE *replacement = fopen(config, "ae");
                CHECK(replacement &&
                      fputs("view reloaded type=text text=\"new generation\"\n", replacement) >=
                          0 &&
                      !fclose(replacement) && !kill(pid, SIGHUP));
                stage = WAIT_RELOAD_SURFACES;
            } else if (stage == WAIT_RELOAD_SURFACES && a != blocked_a && b != previous_b &&
                       a->commits && b->commits && display_result[0].shell &&
                       display_result[1].shell) {
                uint64_t still =
                    wl_list_empty(&blocked_a->held) ? 0 : workspace_held_hash(blocked_a);
                fprintf(stderr, "reload held output commits=%u/%u buffers=%d hash=%llu/%llu\n",
                        blocked_a->commits, held, wl_list_length(&blocked_a->held),
                        (unsigned long long)still, (unsigned long long)held_pixels);
                CHECK(blocked_a->commits == held && !wl_list_empty(&blocked_a->held) &&
                      held_pixels == workspace_held_hash(blocked_a));
                hold_after_destroy = nullptr;
                while (!wl_list_empty(&blocked_a->held))
                    release_oldest(blocked_a);
                held = a->commits;
                held_pixels = workspace_held_hash(a);
                wl_pointer_send_enter(seat.pointer, 872, b->resource, 10 * 256, 10 * 256);
                wl_pointer_send_frame(seat.pointer);
                reloaded = true;
                stage = 3;
            } else if (stage == 3 && memory_seen && display_result[1].shell) {
                CHECK(held == a->commits);
                shell_seen = test_now();
                if (whole_exit)
                    workspace_click(&seat, 273);
                else {
                    CHECK(seat.keyboard);
                    struct wl_array held_keys;
                    wl_array_init(&held_keys);
                    uint32_t *held_key = wl_array_add(&held_keys, sizeof(*held_key));
                    CHECK(held_key);
                    *held_key = KEY_ENTER;
                    wl_keyboard_send_enter(seat.keyboard, 880, a->resource, &held_keys);
                    wl_keyboard_send_modifiers(seat.keyboard, 881, 0, 0, 0, 0);
                    wl_keyboard_send_leave(seat.keyboard, 882, a->resource);
                    wl_array_release(&held_keys);
                    keyboard_actions = workspace_type(
                        &seat, b,
                        "printf 'bar-owned guest volume' > /workspace/wayland-persisted; sync; "
                        "stty raw -echo; printf "
                        "'\\033[?1h\\033[?1036h\\033[2J\\033[HWORKSPACE-LIVE'; "
                        "dd bs=1 count=8 of=/workspace/key-bytes 2>/dev/null; "
                        "printf '\\033[>11u\\033[24;1Hworkspace #'; "
                        "dd bs=1 count=23 of=/workspace/kitty-bytes 2>/dev/null; "
                        "stty sane; sync; printf '\\033[<u\\033[2J\\033[HWORKSPACE-LIVE'; sleep "
                        "120\r");
                }
                stage = 4;
            } else if (stage == 4 && !whole_exit && display_result[1].marker &&
                       !display_result[1].shell) {
                struct keyboard_layout intl = keyboard_layout_create("us", "intl");
                wl_keyboard_send_keymap(seat.keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, intl.fd,
                                        intl.extent);
                xkb_mod_index_t alt = xkb_keymap_mod_get_index(intl.keymap, XKB_MOD_NAME_ALT);
                CHECK(alt < 32);
                workspace_key_pair(&seat, KEY_UP, 0, false);
                workspace_key_pair(&seat, KEY_C, intl.ctrl, false);
                workspace_key_pair(&seat, KEY_APOSTROPHE, 0, false);
                workspace_key_pair(&seat, KEY_E, 0, false);
                workspace_key_pair(&seat, KEY_X, 1u << alt, false);
                keyboard_layout_close(&intl);
                keyboard_actions += 10;
                stage = 9;
            } else if (stage == 9 && display_result[1].marker && display_result[1].shell) {
                workspace_key_pair(&seat, KEY_A, 0, true);
                keyboard_actions += 3;
                stage = 10;
            } else if (((stage == 4 && whole_exit) || (stage == 10 && !display_result[1].shell)) &&
                       display_result[1].marker) {
                CHECK(held == a->commits && a->frame && !display_result[0].marker &&
                      held_pixels == workspace_held_hash(a));
                hold_output = nullptr;
                while (!wl_list_empty(&a->held))
                    release_oldest(a);
                wl_callback_send_done(a->frame, 23);
                wl_resource_destroy(a->frame);
                a->frame = nullptr;
                stage = 5;
            } else if (stage == 5 && display_result[0].marker && display_result[1].marker) {
                if (whole_exit) {
                    CHECK(!kill(pid, SIGTERM));
                    stage = 7;
                } else {
                    wl_global_destroy(outputs[0].global);
                    outputs[0].global = nullptr;
                    outputs[2].global =
                        wl_global_create(server, &wl_output_interface, 4, &outputs[2], bind_output);
                    CHECK(outputs[2].global);
                    stage = 8;
                }
            } else if (stage == 8 && display_result[2].marker && display_result[1].marker) {
                workspace_click(&seat, 274);
                stage = 6;
            } else if (stage == 6 && display_result[2].halted && display_result[1].halted) {
                CHECK(!kill(pid, SIGTERM));
                stage = 7;
            }
        }
        pid_t done = waitpid(pid, &status, WNOHANG);
        CHECK(done >= 0);
        if (done == pid || test_now() >= end) {
            if (done != pid || stage != 7 || !WIFEXITED(status) ||
                WEXITSTATUS(status) != 128 + SIGTERM) {
                if (sample && template_view.rgb && stage != 7) {
                    fprintf(stderr, "template controls=%u terminal ink bands=%u\n",
                            template_view.groups, template_view.lines);
                    fprintf(stderr,
                            "input methods enabled %u/%u serials %u/%u caret %d,%d %dx%d initial "
                            "%d,%d\n",
                            ime.enables, second_ime.enables, ime.serial, second_ime.serial,
                            ime.rect.x, ime.rect.y, ime.rect.width, ime.rect.height, initial.x,
                            initial.y);
                    save_template(argv[5]);
                }
                fprintf(stderr, "workspace display stage %u A %d/%d/%d/%u B %d/%d/%d/%u\n", stage,
                        display_result[0].off, display_result[0].shell, display_result[0].marker,
                        display_result[0].width, display_result[1].off, display_result[1].shell,
                        display_result[1].marker, display_result[1].width);
                if (!done) {
                    CHECK(!kill(pid, SIGTERM));
                    CHECK(waitpid(pid, &status, 0) == pid);
                }
                dump(errors);
                dump(capture);
                CHECK(false);
            }
            break;
        }
    }
    CHECK(!fseek(capture, 0, SEEK_SET));
    char summary[512];
    unsigned surfaces, renders, commits, submitted, completed, failed;
    CHECK(fgets(summary, sizeof(summary), capture) &&
          sscanf(summary,
                 "run: surfaces=%u renders=%u commits=%u actions=%u completed=%u failed=%u",
                 &surfaces, &renders, &commits, &submitted, &completed, &failed) == 6 &&
          surfaces == (sample       ? 2u
                       : whole_exit ? 2u
                       : reload     ? 5u
                                    : 3u) &&
          renders >= 2 && commits >= 2 && submitted == (sample ? 1u : 2u) + keyboard_actions &&
          completed == submitted && !failed);
    fputs(summary, stdout);
    if (reload) {
        CHECK(reloaded && !fseek(errors, 0, SEEK_SET));
        char line[1024];
        bool published = false;
        while (fgets(line, sizeof(line), errors))
            if (strstr(line, "reload 1 published retained=2 started=0 retired=0 redraw=1")) {
                published = true;
                fputs(line, stdout);
            }
        CHECK(published);
        puts("Both replacement outputs displayed the running RV64 shell before the old output "
             "received frame or release credit.");
    }
    if (sample) {
        CHECK(!fseek(errors, 0, SEEK_SET));
        char *line = nullptr;
        size_t cap = 0;
        while (getline(&line, &cap, errors) >= 0) {
            if (strstr(line, "missing glyphs")) {
                fputs(line, stderr);
                CHECK(false);
            }
        }
        CHECK(feof(errors));
        free(line);
        puts("Configured CJK and emoji corpus rendered with zero unresolved glyph reports");
    }
    if (!sample)
        printf("memory_after_start_ns=%llu shell_after_start_ns=%llu\n",
               (unsigned long long)(memory_seen - started),
               (unsigned long long)(shell_seen - started));
    CHECK(!fclose(capture) && !fclose(errors));
    wl_display_destroy_clients(server);
    wl_protocol_logger_destroy(logger);
    wl_display_destroy(server);
    keyboard_layout_close(&workspace_layout);
    free(baseline);
    free(first_image);
    CHECK(!unlink(compose));
    free(compose);
    CHECK(!unlink(fonts));
    if (!sample)
        CHECK(!unlink(config) && !close(mem) && !unlinkat(directory, "display-meminfo", 0));
    CHECK(!close(directory));
    free(template_view.rgb);
    free(source);
    free(config);
    free(fonts);
    if (sample)
        puts("Shipped workspace received ordered physical and IME text, composed independently on "
             "two seats and outputs, and restored the original pixels");
    else
        puts("Wayland workspace: real Linux console glyphs on both fractional outputs, independent "
             "frame progress, configured input and clean foreground-independent shutdown passed");
    return 0;
}
