#include "helpers/popup_server.h"
#include "system/address_space.h"
#include <inttypes.h>
#include <sys/file.h>
#include <sys/stat.h>
static bool row_visible[24], row_matches[24], kp_ready[24], key_97_matches[24], ime_123_matches[24],
    mem_matches[24], mem_bar_matches[24], four_rows;
static struct ime_fixture popup_ime[2];
static void popup_pixels(struct server_surface *v, struct wl_shm_buffer *b)
{
    unsigned i = (unsigned)(v - views);
    int w = wl_shm_buffer_get_width(b), h = wl_shm_buffer_get_height(b);
    if (workspace_popup && v->popup) {
        /* Both test outputs configure the terminal at the same raster density. */
        template_capture(v, b, true);
        row_visible[i] = template_view.groups == 7;
        return;
    }
    if (!workspace_popup && v->popup) {
        if (v->viewport_width == 220) {
            key_97_matches[i] = equal_cells(b, 0, 48, 32, 150);
            ime_123_matches[i] = equal_cells(b, 0, 96, 36, 150);
            kp_ready[i] = equal_cells(b, 0, 144, 24, 150);
        } else if (v->viewport_width == 208) {
            mem_matches[i] = equal_cells(b, 0, 80, 64, 150);
        } else {
            row_matches[i] = equal_cells(b, 0, 48, 32, 150);
        }
        row_visible[i] = true;
        return;
    }
    const uint8_t *data = wl_shm_buffer_get_data(b);
    int stride = wl_shm_buffer_get_stride(b);
    unsigned at = workspace_popup ? 8 : 64;
    for (int y = 2; y < h - 2; ++y)
        for (int x = (int)at * 5 / 4; x < (int)(at + 44) * 5 / 4 && x < w - 2; ++x) {
            uint32_t pixel;
            memcpy(&pixel, data + (size_t)y * (unsigned)stride + (size_t)x * 4, 4);
            if (pixel != expected_background)
                row_visible[i] = true;
        }
    if (!workspace_popup && !v->popup) {
        for (int y = 2; y < h - 2; ++y)
            for (int x = 240; x < 290 && x < w - 2; ++x) {
                uint32_t pixel;
                memcpy(&pixel, data + (size_t)y * (unsigned)stride + (size_t)x * 4, 4);
                if (pixel != expected_background)
                    four_rows = true;
            }
        mem_bar_matches[i] = equal_cells(b, 368, 464, 64, 150);
    }
}
static void popup_press(struct input_seat *seat, struct server_surface **focus,
                        struct server_surface *to, int32_t x, int32_t y, uint32_t code,
                        uint32_t serial)
{
    CHECK(seat->pointer && to->resource);
    if (*focus != to) {
        if (*focus && (*focus)->resource)
            wl_pointer_send_leave(seat->pointer, serial - 2, (*focus)->resource);
        wl_pointer_send_enter(seat->pointer, serial - 1, to->resource, x, y);
        wl_pointer_send_frame(seat->pointer);
        *focus = to;
    }
    wl_pointer_send_motion(seat->pointer, 117, x, y);
    wl_pointer_send_button(seat->pointer, serial, 118, code, 1);
    wl_pointer_send_button(seat->pointer, serial + 1, 119, code, 0);
    wl_pointer_send_frame(seat->pointer);
}
static void popup_cpus(const char *state, unsigned variant)
{
    char path[1024];
    CHECK(snprintf(path, sizeof(path), "%s/stat", state) > 0);
    FILE *f = fopen(path, variant ? "r+e" : "we");
    CHECK(f);
    char buf[160];
    int n = snprintf(buf, sizeof(buf), "cpu 100 0 0 200 0 0 0 0 0 0\n%s%s%s",
                     variant >= 2 ? "cpu1 17 0 0 80 0 0 0 0 0 0\n" : "",
                     variant >= 1 ? "cpu2 18 0 0 80 0 0 0 0 0 0\n" : "",
                     variant == 3 ? "" : "cpu5 33 0 0 80 0 0 0 0 0 0\n");
    CHECK(n > 0 && n + 7 < (int)sizeof(buf));
    /* The snapshot service reads through EOF across reactor turns. Keep both
     * the admitted inode and the EOF fixed, including when CPUs appear or
     * disappear between the first read and its EOF probe. */
    int room = (int)sizeof(buf) - n;
    CHECK(snprintf(buf + n, (size_t)room, "intr %*u\n", room - 7, 0u) == room - 1);
    CHECK(pwrite(fileno(f), buf, sizeof(buf) - 1, 0) == (ssize_t)sizeof(buf) - 1 && !fclose(f));
}
static void popup_meminfo(const char *state, bool fail_worker)
{
    char path[1024];
    CHECK(snprintf(path, sizeof(path), "%s/meminfo", state) > 0);
    FILE *f = fopen(path, "r+e");
    if (!f)
        f = fopen(path, "wxe");
    CHECK(f);
    char buf[3584];
    size_t len = 0;
    int n = snprintf(buf, sizeof(buf), "MemTotal: 8192 kB\nMemAvailable: 4096 kB\n");
    CHECK(n > 0);
    len = (size_t)n;
    if (fail_worker) {
        for (unsigned i = 0; i < 120; ++i) {
            n = snprintf(buf + len, sizeof(buf) - len, "Extra%03u: 1 kB\n", i);
            CHECK(n > 0 && len + (size_t)n < sizeof(buf));
            len += (size_t)n;
        }
    }
    CHECK(pwrite(fileno(f), buf, len, 0) == (ssize_t)len && !ftruncate(fileno(f), (off_t)len) &&
          !fclose(f));
}
static char *popup_probe_module(const char *runner)
{
    char build_probe[PATH_MAX];
    gb_test_build_path(build_probe, sizeof(build_probe), "tests/wasm/input_probe.wasm");
    if (!access(build_probe, R_OK)) {
        char *resolved_probe = realpath(build_probe, nullptr);
        CHECK(resolved_probe);
        return resolved_probe;
    }
    char *resolved = realpath(runner, nullptr);
    CHECK(resolved);
    char *slash = strrchr(resolved, '/');
    CHECK(slash);
    *slash = 0;
    char *candidate = nullptr;
    CHECK(asprintf(&candidate, "%s/input_probe.wasm", resolved) > 0);
    if (access(candidate, R_OK)) {
        free(candidate);
        CHECK(asprintf(&candidate, "%s/wasm/input_probe.wasm", resolved) > 0);
        CHECK(!access(candidate, R_OK));
    }
    free(resolved);
    return candidate;
}
static void popup_config(const char *path, const char *probe_module)
{
    uint64_t vm = 0;
    CHECK(!gb_address_space_current(&vm));
    uint64_t addr_bytes = vm + (UINT64_C(128) << 20);
    uint64_t total_addr_bytes = addr_bytes * 4;
    FILE *f = fopen(path, "wxe");
    CHECK(f);
    CHECK(fprintf(
              f,
              "schema 1\n"
              "runtime renderer=skia-software-sdr { keyboard address_bytes=%" PRIu64
              " total_address_bytes=%" PRIu64 " }\n"
              "theme font_size=14 background=\"#203040\" { (array)font_family \"Noto Sans\" }\n"
              "provider cpu module=\"bundle:modules/cpu.wasm\" scope=global {\n"
              "    (array)imports bar.monotonic_ns\n"
              "    config interval=\"30ms\"\n"
              "    grants {\n"
              "        stats kind=snapshot { config path=stat max_bytes=1024 }\n"
              "        schedule kind=timer { config minimum_period=\"1ms\" }\n"
              "    }\n"
              "}\n"
              "provider mem module=\"bundle:modules/memory.wasm\" scope=global {\n"
              "    (array)imports bar.monotonic_ns\n"
              "    limits model_bytes=\"4KiB\"\n"
              "    config interval=\"30ms\"\n"
              "    grants {\n"
              "        stats kind=snapshot { config path=meminfo max_bytes=4096 }\n"
              "        schedule kind=timer { config minimum_period=\"1ms\" }\n"
              "    }\n"
              "}\n"
              "provider probe module=\"%s\"\n"
              "view main layout=row {\n"
              "    row {\n"
              "        style width=320 height=31\n"
              "        repeat {\n"
              "            source provider=cpu table=cpu\n"
              "            use entry\n"
              "        }\n"
              "    }\n"
              "    text Key {\n"
              "        style width=48 height=31\n"
              "        actions {\n"
              "            primary-press popup=key_popup anchor=pointer {\n"
              "                size 220 48\n"
              "                on_open provider=probe action=set { args value=7 }\n"
              "                on_close provider=probe action=set { args value=7 }\n"
              "            }\n"
              "        }\n"
              "    }\n"
              "    repeat {\n"
              "        source provider=mem table=summary\n"
              "        text {\n"
              "            source provider=mem table=summary row=current\n"
              "            parts { - column=used }\n"
              "            style width=96 height=31\n"
              "            actions { primary-press popup=mem_popup row=current { size 208 44 } }\n"
              "        }\n"
              "    }\n"
              "    text \"4194304\" { style width=96 height=31 }\n"
              "}\n"
              "view entry type=text {\n"
              "    source provider=cpu table=cpu row=current\n"
              "    parts { - column=user }\n"
              "    style width=64 height=31\n"
              "    actions {\n"
              "        primary-press popup=detail row=current configure_timeout=\"700ms\" {\n"
              "            size 192 48\n"
              "            offset 7 -3\n"
              "        }\n"
              "        secondary-press popup=leaf row=current grab=#false reactive=#false "
              "anchor=top-right gravity=left {\n"
              "            size 180 40\n"
              "            (array)adjust slide-x\n"
              "        }\n"
              "    }\n"
              "}\n"
              "view detail layout=row {\n"
              "    text {\n"
              "        source provider=cpu table=cpu row=current\n"
              "        parts { - column=user }\n"
              "        style width=48\n"
              "    }\n"
              "    text \"33\" { style width=48 }\n"
              "    text More {\n"
              "        style width=64\n"
              "        actions { press:272 popup=leaf row=current { size 180 40 } }\n"
              "    }\n"
              "}\n"
              "view leaf layout=row {\n"
              "    text {\n"
              "        source provider=cpu table=cpu row=current\n"
              "        parts { - column=user }\n"
              "        style width=48\n"
              "    }\n"
              "    text \"33\" { style width=48 }\n"
              "}\n"
              "view key_popup layout=row {\n"
              "    actions {\n"
              "        key:30 provider=probe action=set { args { value @event=keysym } }\n"
              "        text-commit provider=probe action=set purpose=normal { args value=123 }\n"
              "        press:272 provider=probe action=set { args value=999 }\n"
              "    }\n"
              "    text ime_cursor=end {\n"
              "        source provider=probe table=state row=0\n"
              "        parts { - column=value }\n"
              "        style width=48\n"
              "    }\n"
              "    text \"97\" { style width=48 }\n"
              "    text \"123\" { style width=48 }\n"
              "    text \"7\" { style width=48 }\n"
              "}\n"
              "view mem_popup layout=row {\n"
              "    text {\n"
              "        source provider=mem table=summary row=current\n"
              "        parts { - column=used }\n"
              "        style width=80\n"
              "    }\n"
              "    text \"4194304\" { style width=80 }\n"
              "}\n"
              "output view=main height=31\n",
              addr_bytes, total_addr_bytes, probe_module) > 0 &&
          !fclose(f));
}
static struct server_surface *popup_child(struct server_surface *parent, struct wl_resource *seat,
                                          uint32_t serial)
{
    for (unsigned i = 0; i < view_count; ++i) {
        struct popup_probe *p = views[i].popup;
        if (p && p->parent == parent && p->seat == seat && p->serial == serial)
            return &views[i];
    }
    return nullptr;
}
static struct server_surface *popup_floating_latest(struct server_surface *parent)
{
    struct server_surface *found = nullptr;
    for (unsigned i = 0; i < view_count; ++i) {
        struct popup_probe *p = views[i].popup;
        if (p && p->parent == parent && !p->seat && !p->serial)
            found = &views[i];
    }
    return found;
}
static void popup_trace(void)
{
    for (unsigned i = 0; i < view_count; ++i) {
        struct popup_probe *p = views[i].popup;
        if (p)
            printf("popup %u parent=%td output=%s serial=%u anchor=%d,%d,%d,%d moves=%u commits=%u "
                   "destroy=%u\n",
                   i, p->parent - views, p->parent->output->name, p->serial, p->pos.x, p->pos.y,
                   p->pos.w, p->pos.h, p->moves, views[i].commits, p->destroyed_order);
    }
}
static bool popup_generic_step(unsigned *stage, const char *state, struct server_surface *a,
                               struct server_surface *b, struct input_seat *one,
                               struct input_seat *two)
{
    static struct server_surface *focus[2], *pa, *pb, *nested, *sibling, *late, *floating, *kp, *mp,
        *cb;
    static int32_t kp_initial_x;
    static uint32_t kp_commits, a_commits, b_commits;
    if (!*stage && a && b && one->pointer && two->pointer && row_visible[a - views] &&
        row_visible[b - views] && mem_bar_matches[a - views] && mem_bar_matches[b - views]) {
        CHECK(a->keyboard_interactivity_set && !a->keyboard_interactivity &&
              b->keyboard_interactivity_set && !b->keyboard_interactivity && !one->keyboard &&
              !two->keyboard && !popup_ime[0].text && !popup_ime[1].text);
        popup_press(one, &focus[0], a, 72 * 256, 10 * 256, 272, 40);
        popup_press(two, &focus[1], b, 10 * 256, 10 * 256, 272, 40);
        *stage = 1;
    } else if (*stage == 1 && (pa = popup_child(a, one->seat, 40)) &&
               (pb = popup_child(b, two->seat, 40)) && pa->commits && pb->commits) {
        CHECK(row_matches[pa - views] && !row_matches[pb - views] && pa->popup->pos.x == 64 &&
              pa->popup->pos.w == 64 && !pb->popup->pos.x && pa->popup->pos.anchor == 6 &&
              pa->popup->pos.gravity == 8 && pa->popup->pos.adjust == 63 &&
              pa->popup->pos.dx == 7 && pa->popup->pos.dy == -3 && (pa->popup->pos.bits & 64));
        popup_hold_move = true;
        popup_cpus(state, 1);
        *stage = 2;
    } else if (*stage == 2 && pa->popup->moves == 1) {
        CHECK(pa->popup->pos.x == 128 && !pb->popup->moves);
        popup_cpus(state, 2);
        *stage = 3;
    } else if (*stage == 3 && four_rows) {
        CHECK(pa->popup->moves == 1);
        popup_geometry_only(pa->popup, 174, 41);
        *stage = 11;
    } else if (*stage == 11 && pa->ack == pa->serial) {
        CHECK(pa->popup->moves == 1);
        popup_hold_move = false;
        popup_send(pa->popup, 176, 40);
        *stage = 4;
    } else if (*stage == 4 && pa->popup->moves == 2 && pa->popup->pos.x == 192 &&
               pa->ack == pa->serial) {
        popup_press(one, &focus[0], pa, 105 * 256, 10 * 256, 272, 60);
        *stage = 5;
    } else if (*stage == 5 && (nested = popup_child(pa, one->seat, 60)) && nested->commits) {
        CHECK(row_matches[nested - views] && nested->popup->pos.anchor == 7);
        popup_press(two, &focus[1], pa, 105 * 256, 10 * 256, 272, 60);
        popup_press(two, &focus[1], pb, 105 * 256, 10 * 256, 272, 62);
        *stage = 6;
    } else if (*stage == 6 && (sibling = popup_child(pb, two->seat, 62)) && sibling->commits) {
        CHECK(!popup_child(pa, two->seat, 60) && !row_matches[sibling - views] && !pa->destroyed &&
              !nested->destroyed);
        popup_cpus(state, 3);
        *stage = 7;
    } else if (*stage == 7 && nested->destroyed && pa->destroyed) {
        CHECK(nested->popup->destroyed_order < pa->popup->destroyed_order && !pb->destroyed &&
              !sibling->destroyed);
        xdg_popup_send_popup_done(sibling->popup->role);
        xdg_popup_send_popup_done(pb->popup->role);
        popup_withhold = true;
        popup_press(one, &focus[0], a, 9 * 256, 10 * 256, 272, 80);
        *stage = 8;
    } else if (*stage == 8 && (late = popup_child(a, one->seat, 80)) && late->destroyed) {
        CHECK(!late->commits && !late->ack && sibling->destroyed && pb->destroyed);
        popup_withhold = false;
        popup_press(one, &focus[0], a, 9 * 256, 10 * 256, 273, 92);
        *stage = 9;
    } else if (*stage == 9 && (floating = popup_floating_latest(a)) && floating->commits) {
        CHECK(floating->popup->pos.anchor == 7 && floating->popup->pos.gravity == 3 &&
              floating->popup->pos.adjust == 1 && !(floating->popup->pos.bits & 64) &&
              !b->destroyed && !popup_ime[0].text && !popup_ime[1].text);
        popup_press(one, &focus[0], a, 340 * 256 + 192, 10 * 256 + 128, 272, 110);
        *stage = 12;
    } else if (*stage == 12 && floating->destroyed && (kp = popup_child(a, one->seat, 110)) &&
               kp->commits && kp_ready[kp - views] && one->keyboard && two->keyboard &&
               popup_ime[0].text && popup_ime[1].text) {
        CHECK(kp->popup->pos.x == 340 && kp->popup->pos.y == 10 && kp->popup->pos.w == 1 &&
              kp->popup->pos.h == 1 && kp->popup->pos.anchor == 0 && kp->popup->pos.gravity == 2);
        CHECK(!popup_ime[0].enables && !popup_ime[1].enables && !key_97_matches[kp - views] &&
              !ime_123_matches[kp - views]);
        /* Neither the keyboard='none' bar nor Seat 2 on Seat 1's grabbed popup accepts input. */
        CHECK(workspace_type(one, a, "a") == 2);
        ime_fixture_enter(&popup_ime[0], a);
        ime_fixture_leave(&popup_ime[0], a);
        popup_press(two, &focus[1], kp, 20 * 256, 10 * 256, 272, 110);
        CHECK(workspace_type(two, kp, "a") == 2);
        ime_fixture_enter(&popup_ime[1], kp);
        /* Seat 1 owns the popup grab and delivers physical keyboard input despite bar
         * keyboard='none'. */
        CHECK(workspace_type(one, kp, "a") == 2);
        *stage = 13;
    } else if (*stage == 13 && key_97_matches[kp - views]) {
        CHECK(!popup_ime[1].enables && !popup_ime[1].enabled && !ime_123_matches[kp - views]);
        ime_fixture_leave(&popup_ime[1], kp);
        ime_fixture_enter(&popup_ime[0], kp);
        *stage = 14;
    } else if (*stage == 14 && popup_ime[0].enabled && popup_ime[0].rect.height > 0) {
        CHECK(!popup_ime[1].enables);
        kp_initial_x = popup_ime[0].rect.x;
        kp_commits = kp->commits;
        zwp_text_input_v3_send_preedit_string(popup_ime[0].text, "éü", 4, 4);
        zwp_text_input_v3_send_done(popup_ime[0].text, popup_ime[0].serial);
        *stage = 15;
    } else if (*stage == 15 && kp->commits > kp_commits && popup_ime[0].rect.x > kp_initial_x) {
        CHECK(!key_97_matches[kp - views] && !popup_ime[1].enables);
        zwp_text_input_v3_send_commit_string(popup_ime[0].text, "äö");
        zwp_text_input_v3_send_done(popup_ime[0].text, popup_ime[0].serial);
        *stage = 16;
    } else if (*stage == 16 && ime_123_matches[kp - views]) {
        CHECK(!popup_ime[1].enables && a->keyboard_interactivity == 2);
        ime_fixture_leave(&popup_ime[0], kp);
        /* Dismiss grabbed popup via physical Escape key (KEY_ESC = 1) -> fires on_close! */
        struct wl_array held;
        wl_array_init(&held);
        wl_keyboard_send_enter(one->keyboard, 2000, kp->resource, &held);
        wl_keyboard_send_modifiers(one->keyboard, 2001, 0, 0, 0, 0);
        wl_keyboard_send_key(one->keyboard, 2002, 130, 1, 1);
        wl_keyboard_send_key(one->keyboard, 2003, 131, 1, 0);
        wl_array_release(&held);
        *stage = 21;
    } else if (*stage == 21 && kp->destroyed && a->keyboard_interactivity == 0) {
        popup_press(one, &focus[0], a, 400 * 256, 10 * 256, 272, 130);
        popup_press(two, &focus[1], b, 10 * 256, 10 * 256, 272, 132);
        *stage = 17;
    } else if (*stage == 17 && kp->destroyed && (mp = popup_child(a, one->seat, 130)) &&
               mp->commits && mem_matches[mp - views] && (cb = popup_child(b, two->seat, 132)) &&
               cb->commits) {
        a_commits = a->commits;
        b_commits = b->commits;
        four_rows = false;
        /* Exceed providers.mem model_bytes during live running state to kill its WAMR worker. */
        popup_meminfo(state, true);
        *stage = 18;
    } else if (*stage == 18 && mp->destroyed) {
        CHECK(!a->destroyed && !b->destroyed && !cb->destroyed && mem_bar_matches[a - views] &&
              mem_bar_matches[b - views]);
        popup_cpus(state, 2);
        *stage = 19;
    } else if (*stage == 19 && four_rows && a->commits > a_commits && b->commits > b_commits) {
        CHECK(!a->destroyed && !b->destroyed && !cb->destroyed && mem_bar_matches[a - views] &&
              mem_bar_matches[b - views]);
        xdg_popup_send_popup_done(cb->popup->role);
        popup_press(one, &focus[0], a, 9 * 256, 10 * 256, 273, 150);
        *stage = 20;
    } else if (*stage == 20 && cb->destroyed && (floating = popup_floating_latest(a)) &&
               floating != views && floating->commits && !floating->destroyed) {
        wl_global_destroy(a->output->global);
        a->output->global = nullptr;
        *stage = 10;
    } else if (*stage == 10 && a->destroyed && floating->destroyed && !b->destroyed)
        return true;
    return false;
}
static bool popup_marker(int fd, uint64_t sector, const char *prefix, char id[37])
{
    char buf[513] = {};
    CHECK(pread(fd, buf, 512, (off_t)sector * 512) == 512);
    size_t n = strlen(prefix);
    if (strncmp(buf, prefix, n) || buf[n] != ' ')
        return false;
    CHECK(strlen(buf + n + 1) >= 36 && buf[n + 37] == '\n');
    memcpy(id, buf + n + 1, 36);
    id[36] = 0;
    return true;
}
static bool popup_workspace_step(unsigned *stage, struct server_surface *a,
                                 struct server_surface *b, struct input_seat *one,
                                 struct input_seat *two, int fd, uint64_t sector,
                                 const char *picture)
{
    static struct server_surface *focus[2], *first, *second;
    static char boot[37];
    char id[37];
    if (!*stage && a && b && one->pointer && two->pointer && row_visible[a - views] &&
        row_visible[b - views]) {
        popup_press(one, &focus[0], a, 18 * 256, 12 * 256, 272, 42);
        *stage = 1;
    } else if (*stage == 1 && (first = popup_child(a, one->seat, 42)) && first->commits &&
               template_view.groups == 7) {
        CHECK(first->popup->pos.width == 720 && first->popup->pos.height == 440 &&
              first->viewport_width == 641);
        popup_press(one, &focus[0], first, template_view.x[1], 12 * 256, 272, 56);
        *stage = 2;
    } else if (*stage == 2 && one->keyboard && template_view.lines >= 6 &&
               popup_marker(fd, sector, "READY", boot)) {
        CHECK(workspace_type(one, first, "popup-one\r") > 0);
        *stage = 3;
    } else if (*stage == 3 && popup_marker(fd, sector + 1, "FIRST", id)) {
        CHECK(!strcmp(boot, id) && flock(fd, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);
        xdg_popup_send_popup_done(first->popup->role);
        *stage = 4;
    } else if (*stage == 4 && first->destroyed) {
        CHECK(!a->destroyed && !b->destroyed && flock(fd, LOCK_EX | LOCK_NB) == -1 &&
              errno == EWOULDBLOCK);
        template_view.groups = 0;
        popup_press(two, &focus[1], b, 18 * 256, 12 * 256, 272, 42);
        *stage = 5;
    } else if (*stage == 5 && (second = popup_child(b, two->seat, 42)) && second->commits &&
               template_view.groups == 7 && template_view.lines >= 6) {
        CHECK(two->keyboard && workspace_type(two, second, "popup-two\r") > 0);
        *stage = 6;
    } else if (*stage == 6 && popup_marker(fd, sector + 2, "SECOND", id)) {
        CHECK(!strcmp(id, boot) && flock(fd, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);
        if (picture)
            save_template(picture);
        popup_press(two, &focus[1], second, template_view.x[6], 12 * 256, 272, 70);
        *stage = 7;
    } else if (*stage == 7 && popup_marker(fd, sector + 3, "STOP", id)) {
        CHECK(!strcmp(id, boot));
        printf("popup workspace boot=%s first=%u second=%u keyboard=2 disk_locked=1\n", boot,
               first->commits, second->commits);
        return true;
    }
    return false;
}
static int popup_run(char **argv, bool workspace, const char *picture)
{
    workspace_popup = workspace;
    fixture_height = workspace ? 32 : 31;
    expected_background = workspace ? 0xff171b20 : 0xff203040;
    char *state = realpath(argv[4], nullptr);
    CHECK(state);
    char config[1024], fonts[1024], disk[1024];
    CHECK(snprintf(config, sizeof(config), "%s/%s", state,
                   workspace ? "popup.kdl" : "popup-test.kdl") > 0 &&
          snprintf(fonts, sizeof(fonts), "%s/popup-fonts.conf", state) > 0);
    if (!workspace) {
        char *probe = popup_probe_module(argv[0]);
        popup_config(config, probe);
        free(probe);
        popup_cpus(state, 0);
        popup_meminfo(state, false);
    }
    int fd = -1;
    uint64_t sector = 0;
    if (workspace) {
        CHECK(snprintf(disk, sizeof(disk), "%s/guest/workspace.ext4", state) > 0);
        fd = open(disk, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        struct stat st;
        CHECK(fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size >= 4096 &&
              st.st_size % 512 == 0);
        sector = (uint64_t)(st.st_size - 4096) / 512;
    }
    char control_sock[1024];
    CHECK(snprintf(control_sock, sizeof(control_sock), "%s/control.sock", state) > 0);
    int state_fd = open(state, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(state_fd >= 0);
    if (mkdirat(state_fd, "gaybar", 0700) < 0)
        CHECK(errno == EEXIST);
    int gb_fd = openat(state_fd, "gaybar", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    CHECK(gb_fd >= 0);
    int aot_fd = gb_test_open_seeded_cache(gb_fd, "aot");
    CHECK(!close(aot_fd) && !close(gb_fd) && !close(state_fd));
    if (argv[3] && argv[3][0]) {
        FILE *f = fopen(fonts, "wxe");
        CHECK(f &&
              fprintf(f,
                      "<fontconfig><dir>%s</dir><cachedir prefix=\"xdg\">fontconfig</cachedir>"
                      "</fontconfig>\n",
                      argv[3]) > 0 &&
              !fclose(f) && !setenv("FONTCONFIG_FILE", fonts, 1));
    } else {
        CHECK(getenv("FONTCONFIG_FILE") != nullptr);
    }
    CHECK(!setenv("XDG_CACHE_HOME", state, 1) && !setenv("GAYBAR_CONTROL_SOCKET", control_sock, 1));
    automatic_server = true;
    expected_namespace = "gaybar";
    inspect_pixels = popup_pixels;
    popup_initial = popup_first;
    popup_parent_layer = layer_parents_popup;
    server = wl_display_create();
    CHECK(server && !wl_display_init_shm(server) && test_color_global());
    struct wl_protocol_logger *logger =
        wl_display_add_protocol_logger(server, record_protocol, nullptr);
    CHECK(logger &&
          wl_global_create(server, &wl_compositor_interface, 6, nullptr, bind_compositor) &&
          wl_global_create(server, &zwlr_layer_shell_v1_interface, 5, nullptr, bind_layer) &&
          wl_global_create(server, &wp_viewporter_interface, 1, nullptr, bind_viewporter) &&
          wl_global_create(server, &wp_fractional_scale_manager_v1_interface, 1, nullptr,
                           bind_fractional) &&
          wl_global_create(server, &wp_cursor_shape_manager_v1_interface, 2, nullptr,
                           input_bind_cursor) &&
          wl_global_create(server, &xdg_wm_base_interface, 7, nullptr, bind_wm));
    struct output_fixture out[2] = {{.name = "A"}, {.name = "B"}};
    struct input_seat seats[2] = {{.name = "popup-one"}, {.name = "popup-two"}};
    workspace_layout = keyboard_layout_create("us", nullptr);
    seats[0].configure_keyboard = seats[1].configure_keyboard = workspace_setup_keyboard;
    if (!workspace) {
        popup_ime[0] = (struct ime_fixture){};
        popup_ime[1] = (struct ime_fixture){};
        seats[0].ime = &popup_ime[0];
        seats[1].ime = &popup_ime[1];
        tracked_methods[0] = &popup_ime[0];
        tracked_methods[1] = &popup_ime[1];
        inspect_commit = ime_fixture_surface_commit;
        CHECK(wl_global_create(server, &zwp_text_input_manager_v3_interface, 2, nullptr,
                               ime_fixture_bind));
    }
    for (unsigned i = 0; i < 2; ++i)
        CHECK((out[i].global =
                   wl_global_create(server, &wl_output_interface, 4, &out[i], bind_output)) &&
              wl_global_create(server, &wl_seat_interface, 11, &seats[i], input_bind_seat));
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
    struct wl_client *connection = wl_client_create(server, pair[1]);
    CHECK(connection);
    client_alive = true;
    client_death.notify = client_destroyed;
    wl_client_add_destroy_listener(connection, &client_death);
    CHECK(!setenv("WAYLAND_SOCKET", "3", 1));
    FILE *capture = tmpfile(), *errors = tmpfile();
    posix_spawn_file_actions_t spawn;
    CHECK(capture && errors && !posix_spawn_file_actions_init(&spawn) &&
          !posix_spawn_file_actions_adddup2(&spawn, pair[0], 3) &&
          !posix_spawn_file_actions_adddup2(&spawn, fileno(errors), STDERR_FILENO) &&
          !posix_spawn_file_actions_adddup2(&spawn, fileno(capture), STDOUT_FILENO));
    char *args[] = {argv[1], "run", config, nullptr};
    pid_t pid;
    CHECK(!posix_spawn(&pid, argv[1], &spawn, nullptr, args, environ) &&
          !posix_spawn_file_actions_destroy(&spawn) && !close(pair[0]));
    unsigned stage = 0, last = UINT_MAX;
    bool stopping = false;
    int status;
    uint64_t end = test_now() + (workspace ? UINT64_C(150000000000) : UINT64_C(45000000000));
    for (;;) {
        CHECK(!wl_event_loop_dispatch(wl_display_get_event_loop(server), 2));
        struct server_surface *a = nullptr, *b = nullptr;
        for (unsigned i = 0; i < view_count; ++i)
            if (!views[i].popup && views[i].output) {
                if (views[i].output == &out[0])
                    a = &views[i];
                else if (views[i].output == &out[1])
                    b = &views[i];
            }
        if (!stopping &&
            (workspace
                 ? popup_workspace_step(&stage, a, b, &seats[0], &seats[1], fd, sector, picture)
                 : popup_generic_step(&stage, state, a, b, &seats[0], &seats[1]))) {
            CHECK(!kill(pid, SIGTERM));
            stopping = true;
        }
        if (stage != last) {
            fprintf(stderr, "popup fixture stage=%u roles=%u\n", stage, view_count);
            last = stage;
        }
        wl_display_flush_clients(server);
        pid_t exited = waitpid(pid, &status, WNOHANG);
        CHECK(exited >= 0);
        if (exited || test_now() > end) {
            if (!exited) {
                CHECK(!kill(pid, SIGKILL) && waitpid(pid, &status, 0) == pid);
            }
            dump(errors);
            dump(capture);
            if (!stopping || !WIFEXITED(status) || WEXITSTATUS(status) != 143) {
                fprintf(stderr, "popup fixture stopped stage=%u roles=%u status=%d\n", stage,
                        view_count, status);
                popup_trace();
                fflush(stdout);
                CHECK(false);
            }
            break;
        }
    }
    CHECK(popup_pongs == 2 && popup_destructions == view_count - 2);
    popup_trace();
    keyboard_layout_close(&workspace_layout);
    if (workspace) {
        CHECK(!flock(fd, LOCK_EX | LOCK_NB) && !close(fd));
        free(template_view.rgb);
        template_view.rgb = nullptr;
    }
    CHECK(!fclose(errors) && !fclose(capture));
    wl_display_destroy_clients(server);
    wl_protocol_logger_destroy(logger);
    wl_display_destroy(server);
    free(state);
    printf("Wayland popup %s passed pongs=%u roles=%u popup_destructions=%u\n",
           workspace ? "RV64 terminal" : "row ownership", popup_pongs, view_count,
           popup_destructions);
    return 0;
}
