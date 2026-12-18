/* End-to-end WAMR + dbus-daemon + sd-bus + gaybar-pixels verification for:
 * 1. StatusNotifierItem XDG Icon Theme + sandboxed SVG icon resolution
 * 2. com.canonical.dbusmenu (GetLayout, AboutToShow, AboutToShowGroup,
 *    GetGroupProperties, Event, EventGroup; ItemsPropertiesUpdated,
 *    LayoutUpdated, ItemActivationRequested)
 * 3. Iterative tree normalization & structural repair (duplicates, cycles,
 *    negative IDs, mnemonics, shortcuts, PNG icon-data & SVG icon-name)
 * 4. Strict authority (revision fencing, disabled/separator guards, owner
 *    replacement / bus-name reuse invalidation)
 * 5. TRYS v1 .save / .restore state transfer codec across live module reload. */
#include "broker/configured.h"
#include "config/prepared.h"
#include "helpers/cover_png.h"
#include "image/pixels.h"
#include "protocol/provider.h"
#include "reactor/dispatch.h"
#include "support.h"
#include "system/epoch.h"
#include "worker/wire.h"
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <systemd/sd-bus.h>
#include <unistd.h>
extern char **environ;

static const char *sni_iface = "org.kde.StatusNotifierItem";
static const char *menu_iface = "com.canonical.dbusmenu";
static const char *watcher_name = "org.kde.StatusNotifierWatcher";

struct menu_peer {
    sd_bus *bus;
    sd_bus_slot *sni_slot, *menu_slot, *reg_slot;
    char unique[128];
    const char *menu_path;
    uint32_t revision;
    int root_ats_mode; /* 0=changed, 1=unchanged, 2=unsupported, 3=reversed replies, 4=invalidated
                        */
    sd_bus_message *pending_about;
    bool invalidate_read;
    bool root_prepared;
    bool submenu_expanded;
    bool broken_menu;
    bool no_icons;
    uint32_t get_layout_calls, about_to_show_calls, ats_group_calls, group_props_calls;
    uint32_t clicked_count, opened_count, closed_count, closed_root_count, event_group_count;
    uint32_t context_menu_calls, activation_tokens;
    int32_t last_ctx_x, last_ctx_y;
    char last_token[64];
    int32_t last_clicked_id;
    uint32_t last_clicked_ts;
};

static void append_sv_str(sd_bus_message *m, const char *k, const char *v)
{
    CHECK(
        sd_bus_message_open_container(m, 'e', "sv") >= 0 && sd_bus_message_append(m, "s", k) >= 0 &&
        sd_bus_message_open_container(m, 'v', "s") >= 0 && sd_bus_message_append(m, "s", v) >= 0 &&
        sd_bus_message_close_container(m) >= 0 && sd_bus_message_close_container(m) >= 0);
}
static void append_sv_bool(sd_bus_message *m, const char *k, int v)
{
    CHECK(
        sd_bus_message_open_container(m, 'e', "sv") >= 0 && sd_bus_message_append(m, "s", k) >= 0 &&
        sd_bus_message_open_container(m, 'v', "b") >= 0 && sd_bus_message_append(m, "b", v) >= 0 &&
        sd_bus_message_close_container(m) >= 0 && sd_bus_message_close_container(m) >= 0);
}
static void append_sv_i32(sd_bus_message *m, const char *k, int32_t v)
{
    CHECK(
        sd_bus_message_open_container(m, 'e', "sv") >= 0 && sd_bus_message_append(m, "s", k) >= 0 &&
        sd_bus_message_open_container(m, 'v', "i") >= 0 && sd_bus_message_append(m, "i", v) >= 0 &&
        sd_bus_message_close_container(m) >= 0 && sd_bus_message_close_container(m) >= 0);
}
static void append_sv_bytes(sd_bus_message *m, const char *k, const void *data, size_t len)
{
    CHECK(sd_bus_message_open_container(m, 'e', "sv") >= 0 &&
          sd_bus_message_append(m, "s", k) >= 0 &&
          sd_bus_message_open_container(m, 'v', "ay") >= 0 &&
          sd_bus_message_append_array(m, 'y', data, len) >= 0 &&
          sd_bus_message_close_container(m) >= 0 && sd_bus_message_close_container(m) >= 0);
}
static void append_sv_shortcut(sd_bus_message *m, const char *a, const char *b, const char *c)
{
    CHECK(sd_bus_message_open_container(m, 'e', "sv") >= 0 &&
          sd_bus_message_append(m, "s", "shortcut") >= 0 &&
          sd_bus_message_open_container(m, 'v', "aas") >= 0 &&
          sd_bus_message_open_container(m, 'a', "as") >= 0 &&
          sd_bus_message_open_container(m, 'a', "s") >= 0 &&
          sd_bus_message_append(m, "sss", a, b, c) >= 0 && sd_bus_message_close_container(m) >= 0 &&
          sd_bus_message_close_container(m) >= 0 && sd_bus_message_close_container(m) >= 0 &&
          sd_bus_message_close_container(m) >= 0);
}

static void append_leaf_variant(sd_bus_message *m, int32_t id, const char *lbl, bool sep,
                                bool enabled, const char *toggle_type, int32_t toggle_state,
                                const char *disp, const char *iname, bool with_png,
                                bool with_shortcut)
{
    CHECK(sd_bus_message_open_container(m, 'v', "(ia{sv}av)") >= 0 &&
          sd_bus_message_open_container(m, 'r', "ia{sv}av") >= 0 &&
          sd_bus_message_append(m, "i", id) >= 0 &&
          sd_bus_message_open_container(m, 'a', "{sv}") >= 0);
    if (sep) {
        append_sv_str(m, "type", "separator");
    } else {
        append_sv_str(m, "type", "standard");
        append_sv_str(m, "label", lbl);
        append_sv_bool(m, "enabled", enabled);
        append_sv_bool(m, "visible", 1);
        if (toggle_type && *toggle_type) {
            append_sv_str(m, "toggle-type", toggle_type);
            append_sv_i32(m, "toggle-state", toggle_state);
        }
        if (disp && *disp)
            append_sv_str(m, "disposition", disp);
        if (iname && *iname)
            append_sv_str(m, "icon-name", iname);
        if (with_png)
            append_sv_bytes(m, "icon-data", cover_png, sizeof(cover_png));
        if (with_shortcut)
            append_sv_shortcut(m, "Control", "Shift", "Q");
    }
    CHECK(sd_bus_message_close_container(m) >= 0 &&
          sd_bus_message_open_container(m, 'a', "v") >= 0 &&
          sd_bus_message_close_container(m) >= 0 && sd_bus_message_close_container(m) >= 0 &&
          sd_bus_message_close_container(m) >= 0);
}

static int sni_handler(sd_bus_message *msg, void *ctx, sd_bus_error *err)
{
    (void)err;
    struct menu_peer *p = ctx;
    if (sd_bus_message_is_method_call(msg, sni_iface, "ProvideXdgActivationToken")) {
        const char *tok = nullptr;
        CHECK(sd_bus_message_read(msg, "s", &tok) > 0 && strlen(tok) < sizeof(p->last_token));
        strcpy(p->last_token, tok);
        ++p->activation_tokens;
        return 1;
    }
    if (sd_bus_message_is_method_call(msg, sni_iface, "ContextMenu")) {
        int32_t x = 0, y = 0;
        CHECK(sd_bus_message_read(msg, "ii", &x, &y) > 0);
        p->last_ctx_x = x;
        p->last_ctx_y = y;
        ++p->context_menu_calls;
        CHECK(sd_bus_reply_method_return(msg, "") >= 0);
        return 1;
    }
    if (!sd_bus_message_is_method_call(msg, "org.freedesktop.DBus.Properties", "GetAll"))
        return 0;
    const char *iface;
    CHECK(sd_bus_message_read(msg, "s", &iface) > 0 && !strcmp(iface, sni_iface));
    sd_bus_message *rep;
    CHECK(sd_bus_message_new_method_return(msg, &rep) >= 0 &&
          sd_bus_message_open_container(rep, 'a', "{sv}") >= 0);
    append_sv_str(rep, "Category", "ApplicationStatus");
    append_sv_str(rep, "Id", "menu-test-app");
    append_sv_str(rep, "Title", "Menu App");
    append_sv_str(rep, "Status", "Active");
    append_sv_str(rep, "IconName", "vector-app");
    const char *mpath = p->menu_path ? p->menu_path : "/MenuBar";
    if (*mpath) {
        CHECK(sd_bus_message_open_container(rep, 'e', "sv") >= 0 &&
              sd_bus_message_append(rep, "s", "Menu") >= 0 &&
              sd_bus_message_open_container(rep, 'v', "o") >= 0 &&
              sd_bus_message_append(rep, "o", mpath) >= 0 &&
              sd_bus_message_close_container(rep) >= 0 && sd_bus_message_close_container(rep) >= 0);
    }
    append_sv_bool(rep, "ItemIsMenu", 1);
    CHECK(sd_bus_message_close_container(rep) >= 0 && sd_bus_send(nullptr, rep, nullptr) >= 0);
    sd_bus_message_unref(rep);
    return 1;
}

static int menu_handler(sd_bus_message *msg, void *ctx, sd_bus_error *err)
{
    (void)err;
    struct menu_peer *p = ctx;
    if (p->broken_menu) {
        CHECK(sd_bus_reply_method_errorf(msg, "org.freedesktop.DBus.Error.UnknownObject",
                                         "no menu object") >= 0);
        return 1;
    }
    if (sd_bus_message_is_method_call(msg, menu_iface, "AboutToShow")) {
        int32_t id;
        CHECK(sd_bus_message_read(msg, "i", &id) > 0);
        ++p->about_to_show_calls;
        if (id == 0) {
            if (p->root_ats_mode == 3) {
                p->pending_about = sd_bus_message_ref(msg);
                return 1;
            }
            p->root_prepared = true;
            p->invalidate_read = p->root_ats_mode == 4;
            if (p->root_ats_mode == 2) {
                CHECK(sd_bus_reply_method_errorf(msg, "org.freedesktop.DBus.Error.UnknownMethod",
                                                 "AboutToShow unsupported") >= 0);
                return 1;
            }
            CHECK(sd_bus_reply_method_return(msg, "b", p->root_ats_mode == 0 ? 1 : 0) >= 0);
            return 1;
        }
        int need = 0;
        if (id == 20 && !p->submenu_expanded) {
            p->submenu_expanded = true;
            ++p->revision;
            need = 1;
        }
        CHECK(sd_bus_reply_method_return(msg, "b", need) >= 0);
        return 1;
    }
    if (sd_bus_message_is_method_call(msg, menu_iface, "AboutToShowGroup")) {
        const int32_t *ids;
        size_t n = 0;
        CHECK(sd_bus_message_read_array(msg, 'i', (const void **)&ids, &n) >= 0);
        ++p->ats_group_calls;
        sd_bus_message *rep;
        CHECK(sd_bus_message_new_method_return(msg, &rep) >= 0 &&
              sd_bus_message_append_array(rep, 'i', nullptr, 0) >= 0 &&
              sd_bus_send(nullptr, rep, nullptr) >= 0);
        sd_bus_message_unref(rep);
        return 1;
    }
    if (sd_bus_message_is_method_call(msg, menu_iface, "GetGroupProperties")) {
        ++p->group_props_calls;
        sd_bus_message *rep;
        CHECK(sd_bus_message_new_method_return(msg, &rep) >= 0 &&
              sd_bus_message_open_container(rep, 'a', "(ia{sv})") >= 0 &&
              sd_bus_message_open_container(rep, 'r', "ia{sv}") >= 0 &&
              sd_bus_message_append(rep, "i", 10) >= 0 &&
              sd_bus_message_open_container(rep, 'a', "{sv}") >= 0);
        append_sv_str(rep, "label", "_Group Refreshed");
        CHECK(sd_bus_message_close_container(rep) >= 0 &&
              sd_bus_message_close_container(rep) >= 0 &&
              sd_bus_message_close_container(rep) >= 0 && sd_bus_send(nullptr, rep, nullptr) >= 0);
        sd_bus_message_unref(rep);
        return 1;
    }
    if (sd_bus_message_is_method_call(msg, menu_iface, "GetLayout")) {
        int32_t parent_id, depth;
        CHECK(sd_bus_message_read(msg, "ii", &parent_id, &depth) > 0);
        ++p->get_layout_calls;
        if (!parent_id && (p->pending_about || p->invalidate_read)) {
            if (p->invalidate_read) {
                CHECK(sd_bus_emit_signal(p->bus, p->menu_path, menu_iface, "LayoutUpdated", "ui",
                                         ++p->revision, 0) >= 0);
                p->invalidate_read = false;
            }
            CHECK(sd_bus_reply_method_errorf(msg, "org.freedesktop.DBus.Error.UnknownObject",
                                             "early snapshot unavailable") >= 0);
            if (p->pending_about) {
                p->root_prepared = true;
                CHECK(sd_bus_reply_method_return(p->pending_about, "b", 0) >= 0);
                p->pending_about = sd_bus_message_unref(p->pending_about);
            }
            return 1;
        }
        sd_bus_message *rep;
        CHECK(sd_bus_message_new_method_return(msg, &rep) >= 0 &&
              sd_bus_message_append(rep, "u", p->revision) >= 0 &&
              sd_bus_message_open_container(rep, 'r', "ia{sv}av") >= 0);

        if (parent_id == 20) {
            CHECK(sd_bus_message_append(rep, "i", 20) >= 0 &&
                  sd_bus_message_open_container(rep, 'a', "{sv}") >= 0);
            append_sv_str(rep, "label", "Sub_menu");
            append_sv_str(rep, "children-display", "submenu");
            CHECK(sd_bus_message_close_container(rep) >= 0 &&
                  sd_bus_message_open_container(rep, 'a', "v") >= 0);
            append_leaf_variant(rep, 21, "_Nested One", false, true, "radio", 1, "normal", "",
                                false, false);
            append_leaf_variant(rep, 22, "Nested _Two", false, true, "", -1, "normal", "", false,
                                false);
            CHECK(sd_bus_message_close_container(rep) >= 0 &&
                  sd_bus_message_close_container(rep) >= 0 &&
                  sd_bus_send(nullptr, rep, nullptr) >= 0);
            sd_bus_message_unref(rep);
            return 1;
        }

        CHECK(sd_bus_message_append(rep, "i", 0) >= 0 &&
              sd_bus_message_open_container(rep, 'a', "{sv}") >= 0);
        append_sv_str(rep, "children-display", "submenu");
        CHECK(sd_bus_message_close_container(rep) >= 0 &&
              sd_bus_message_open_container(rep, 'a', "v") >= 0);

        /* Lazy root population: empty unless AboutToShow(0) ran BEFORE GetLayout(0)! */
        if (!p->root_prepared) {
            CHECK(sd_bus_message_close_container(rep) >= 0 &&
                  sd_bus_message_close_container(rep) >= 0 &&
                  sd_bus_send(nullptr, rep, nullptr) >= 0);
            sd_bus_message_unref(rep);
            return 1;
        }

        append_leaf_variant(rep, 10, "_Connect__VPN", false, true, "checkmark", 1, "normal", "",
                            !p->no_icons, true);
        /* Hidden item (visible=false) must be filtered out of menu_items! */
        CHECK(sd_bus_message_open_container(rep, 'v', "(ia{sv}av)") >= 0 &&
              sd_bus_message_open_container(rep, 'r', "ia{sv}av") >= 0 &&
              sd_bus_message_append(rep, "i", 12) >= 0 &&
              sd_bus_message_open_container(rep, 'a', "{sv}") >= 0);
        append_sv_str(rep, "type", "standard");
        append_sv_str(rep, "label", "Hidden Item");
        append_sv_bool(rep, "visible", 0);
        CHECK(sd_bus_message_close_container(rep) >= 0 &&
              sd_bus_message_open_container(rep, 'a', "v") >= 0 &&
              sd_bus_message_close_container(rep) >= 0 &&
              sd_bus_message_close_container(rep) >= 0 && sd_bus_message_close_container(rep) >= 0);

        append_leaf_variant(rep, 10, "Duplicate Bad", false, true, "", -1, "normal", "", false,
                            false);
        append_leaf_variant(rep, 0, "Cycle Root", false, true, "", -1, "normal", "", false, false);
        append_leaf_variant(rep, -7, "Negative Bad", false, true, "", -1, "normal", "", false,
                            false);
        append_leaf_variant(rep, 15, "", true, true, "", -1, "", "", false, false);

        CHECK(sd_bus_message_open_container(rep, 'v', "(ia{sv}av)") >= 0 &&
              sd_bus_message_open_container(rep, 'r', "ia{sv}av") >= 0 &&
              sd_bus_message_append(rep, "i", 20) >= 0 &&
              sd_bus_message_open_container(rep, 'a', "{sv}") >= 0);
        append_sv_str(rep, "label", "Sub_menu");
        append_sv_str(rep, "children-display", "submenu");
        if (!p->no_icons)
            append_sv_str(rep, "icon-name", "vector-app");
        append_sv_str(rep, "disposition", "bogus-disposition");
        CHECK(sd_bus_message_close_container(rep) >= 0 &&
              sd_bus_message_open_container(rep, 'a', "v") >= 0);
        if (p->submenu_expanded) {
            append_leaf_variant(rep, 21, "_Nested One", false, true, "radio", 1, "normal", "",
                                false, false);
            append_leaf_variant(rep, 22, "Nested _Two", false, true, "", -1, "normal", "", false,
                                false);
        }
        CHECK(sd_bus_message_close_container(rep) >= 0 &&
              sd_bus_message_close_container(rep) >= 0 && sd_bus_message_close_container(rep) >= 0);

        append_leaf_variant(rep, 30, "_Quit", false, false, "", -1, "alert", "", false, false);

        CHECK(sd_bus_message_close_container(rep) >= 0 &&
              sd_bus_message_close_container(rep) >= 0 && sd_bus_send(nullptr, rep, nullptr) >= 0);
        sd_bus_message_unref(rep);
        return 1;
    }
    if (sd_bus_message_is_method_call(msg, menu_iface, "Event")) {
        int32_t id;
        const char *ev;
        uint32_t ts;
        CHECK(sd_bus_message_read(msg, "is", &id, &ev) > 0 && sd_bus_message_skip(msg, "v") >= 0 &&
              sd_bus_message_read(msg, "u", &ts) > 0);
        if (!strcmp(ev, "clicked")) {
            ++p->clicked_count;
            p->last_clicked_id = id;
            p->last_clicked_ts = ts;
        } else if (!strcmp(ev, "opened"))
            ++p->opened_count;
        else if (!strcmp(ev, "closed")) {
            ++p->closed_count;
            if (id == 0)
                ++p->closed_root_count;
        }
        CHECK(sd_bus_reply_method_return(msg, "") >= 0);
        return 1;
    }
    if (sd_bus_message_is_method_call(msg, menu_iface, "EventGroup")) {
        ++p->event_group_count;
        CHECK(sd_bus_message_enter_container(msg, 'a', "(isvu)") >= 0);
        while (sd_bus_message_enter_container(msg, 'r', "isvu") > 0) {
            int32_t id;
            const char *ev;
            uint32_t ts;
            CHECK(sd_bus_message_read(msg, "is", &id, &ev) > 0 &&
                  sd_bus_message_skip(msg, "v") >= 0 && sd_bus_message_read(msg, "u", &ts) > 0 &&
                  sd_bus_message_exit_container(msg) >= 0);
            if (!strcmp(ev, "clicked")) {
                ++p->clicked_count;
                p->last_clicked_id = id;
                p->last_clicked_ts = ts;
            } else if (!strcmp(ev, "closed")) {
                ++p->closed_count;
                if (id == 0)
                    ++p->closed_root_count;
            }
        }
        CHECK(sd_bus_message_exit_container(msg) >= 0);
        CHECK(sd_bus_reply_method_return(msg, "ai", 0) >= 0);
        return 1;
    }
    return 0;
}

static int dummy_reply(sd_bus_message *m, void *ctx, sd_bus_error *err)
{
    (void)m;
    (void)ctx;
    (void)err;
    return 1;
}

static void peer_register(struct menu_peer *p, const char *well_known)
{
    p->reg_slot = sd_bus_slot_unref(p->reg_slot);
    sd_bus_message *m;
    CHECK(sd_bus_message_new_method_call(p->bus, &m, watcher_name, "/StatusNotifierWatcher",
                                         watcher_name, "RegisterStatusNotifierItem") >= 0 &&
          sd_bus_message_append(m, "s", well_known) >= 0 &&
          sd_bus_call_async(p->bus, &p->reg_slot, m, dummy_reply, p, 5'000'000) >= 0);
    sd_bus_message_unref(m);
}

static void peer_start_ex(struct menu_peer *p, const char *socket, const char *well_known,
                          const char *menu_path, bool broken_menu)
{
    *p = (struct menu_peer){
        .revision = 10,
        .menu_path = menu_path,
        .broken_menu = broken_menu,
    };
    char addr[512];
    CHECK(snprintf(addr, sizeof(addr), "unix:path=%s", socket) > 0);
    const char *uniq = nullptr;
    const char *obj_path =
        (menu_path && *menu_path && menu_path[0] == '/' && strcmp(menu_path, "/NO_DBUSMENU") != 0)
            ? menu_path
            : "/MenuBar";
    CHECK(sd_bus_new(&p->bus) >= 0 && sd_bus_set_address(p->bus, addr) >= 0 &&
          sd_bus_set_bus_client(p->bus, 1) >= 0 && sd_bus_negotiate_fds(p->bus, 0) >= 0 &&
          sd_bus_add_object(p->bus, &p->sni_slot, "/StatusNotifierItem", sni_handler, p) >= 0 &&
          sd_bus_add_object(p->bus, &p->menu_slot, obj_path, menu_handler, p) >= 0 &&
          sd_bus_start(p->bus) >= 0 && sd_bus_get_unique_name(p->bus, &uniq) >= 0 &&
          sd_bus_request_name(p->bus, well_known, SD_BUS_NAME_REPLACE_EXISTING) > 0);
    strcpy(p->unique, uniq);
    peer_register(p, well_known);
}

static void peer_start(struct menu_peer *p, const char *socket, const char *well_known)
{
    peer_start_ex(p, socket, well_known, "/MenuBar", false);
}

static void peer_progress(struct menu_peer *p)
{
    if (!p->bus)
        return;
    int r;
    do {
        r = sd_bus_process(p->bus, nullptr);
    } while (r > 0);
    CHECK(r >= 0);
}

static void peer_stop(struct menu_peer *p)
{
    if (!p->bus)
        return;
    p->reg_slot = sd_bus_slot_unref(p->reg_slot);
    p->sni_slot = sd_bus_slot_unref(p->sni_slot);
    p->menu_slot = sd_bus_slot_unref(p->menu_slot);
    p->bus = sd_bus_flush_close_unref(p->bus);
}

static pid_t start_bus(const char *program, const char *configuration)
{
    int channel[2];
    CHECK(!pipe2(channel, O_CLOEXEC));
    posix_spawn_file_actions_t actions;
    CHECK(!posix_spawn_file_actions_init(&actions) &&
          !posix_spawn_file_actions_adddup2(&actions, channel[1], STDOUT_FILENO) &&
          !posix_spawn_file_actions_addclose(&actions, channel[0]));
    char *arguments[] = {(char *)program,       "--nofork",          "--config-file",
                         (char *)configuration, "--print-address=1", nullptr};
    pid_t child;
    CHECK(!posix_spawnp(&child, program, &actions, nullptr, arguments, environ) &&
          !posix_spawn_file_actions_destroy(&actions) && !close(channel[1]));
    char address[512];
    uint32_t len = 0;
    while (len < sizeof(address) - 1) {
        struct pollfd wait = {.fd = channel[0], .events = POLLIN};
        CHECK(poll(&wait, 1, 5000) == 1);
        CHECK(read(channel[0], address + len, 1) == 1);
        if (address[len++] == '\n')
            break;
    }
    CHECK(!close(channel[0]));
    return child;
}

static void stop_bus(pid_t child)
{
    CHECK(child > 0 && !kill(child, SIGTERM));
    int status;
    CHECK(waitpid(child, &status, 0) == child);
}

static struct gb_model_value cell(const struct gb_model *m, uint32_t row, const char *col)
{
    uint32_t idx;
    struct gb_model_value v;
    CHECK(!gb_model_find_column(m, (struct gb_bytes){(const uint8_t *)col, (uint32_t)strlen(col)},
                                &idx) &&
          !gb_model_get(m, row, idx, &v));
    return v;
}

static void write_file(const char *base, const char *rel, const void *data, size_t len)
{
    char path[1024];
    CHECK(snprintf(path, sizeof(path), "%s/%s", base, rel) > 0);
    for (char *p = path + strlen(base) + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            CHECK(!mkdir(path, 0700) || errno == EEXIST);
            *p = '/';
        }
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    CHECK(fd >= 0 && write(fd, data, len) == (ssize_t)len && !close(fd));
}

static void rm_tree(const char *path)
{
    DIR *d = opendir(path);
    if (!d)
        return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        char child[1024];
        CHECK(snprintf(child, sizeof(child), "%s/%s", path, e->d_name) > 0);
        struct stat st;
        CHECK(!lstat(child, &st));
        if (S_ISDIR(st.st_mode))
            rm_tree(child);
        else
            CHECK(!unlink(child));
    }
    CHECK(!closedir(d) && !rmdir(path));
}

static void pump(struct gb_reactor *reactor, struct gb_services *services,
                 struct gb_configured_module *module, struct menu_peer *p1, struct menu_peer *p2,
                 uint64_t end)
{
    if (p1)
        peer_progress(p1);
    if (p2)
        peer_progress(p2);
    CHECK(test_now() < end && !gb_configured_progress(module) && !gb_services_progress(services));
    struct gb_service_result ev;
    int got;
    while ((got = gb_services_next(services, &ev)) > 0) {
        int r = gb_configured_deliver(module, &ev);
        CHECK(!r || r == -EAGAIN);
        if (r) {
            CHECK(!gb_services_defer(services, ev.owner, ev.capability, ev.operation));
            break;
        }
    }
    CHECK(got >= 0);
    struct gb_configured_status st;
    CHECK(!gb_configured_status(module, &st) && !st.error);
    uint64_t wake = test_now() + 2'000'000;
    CHECK(!gb_configured_wait_deadline(module, wake, &wake) &&
          !gb_services_wait_deadline(services, wake, &wake));
    struct gb_io_event events[32];
    size_t count;
    CHECK(!gb_reactor_poll(reactor, events, 32, wake, &count));
    for (size_t i = 0; i < count; ++i)
        CHECK(!gb_event_dispatch(&events[i]));
}

static struct gb_action_handle submit_action(struct gb_configured_module *module, uint8_t *raw,
                                             size_t raw_cap, const char *name,
                                             const struct gb_config_value *nodes,
                                             uint32_t node_count)
{
    uint32_t nlen = (uint32_t)strlen(name);
    gb_put_u32(raw, nlen);
    memcpy(raw + 4, name, nlen);
    uint32_t clen = 0;
    CHECK(!gb_config_encode(raw + 4 + nlen, (uint32_t)(raw_cap - 4 - nlen), nodes, node_count, 0,
                            &clen, nullptr));
    struct gb_action act = {};
    CHECK(!gb_action_open(&act, (struct gb_bytes){raw, 4 + nlen + clen}));
    struct gb_configured_status st;
    CHECK(!gb_configured_status(module, &st));
    struct gb_action_handle handle = {};
    CHECK(!gb_configured_action_submit_borrowed(module, st.provider_epoch, &act, &handle));
    return handle;
}

static struct gb_action_result run_action(struct gb_reactor *reactor, struct gb_services *services,
                                          struct gb_configured_module *module, struct menu_peer *p1,
                                          struct menu_peer *p2, const char *name,
                                          const struct gb_config_value *nodes, uint32_t node_count,
                                          uint64_t end)
{
    uint8_t raw[640];
    struct gb_action_handle handle =
        submit_action(module, raw, sizeof(raw), name, nodes, node_count);
    for (;;) {
        struct gb_action_result res = {};
        int r = gb_configured_action_status(module, handle, &res);
        if (!r) {
            CHECK(!gb_configured_action_release(module, handle));
            return res;
        }
        CHECK(r == -EINPROGRESS);
        pump(reactor, services, module, p1, p2, end);
    }
}

static int ext_watcher_handler(sd_bus_message *msg, void *ctx, sd_bus_error *err)
{
    (void)ctx;
    (void)err;
    if (sd_bus_message_is_method_call(msg, watcher_name, "RegisterStatusNotifierHost")) {
        CHECK(sd_bus_reply_method_return(msg, "") >= 0);
        return 1;
    }
    if (sd_bus_message_is_method_call(msg, "org.freedesktop.DBus.Properties", "Get")) {
        const char *iface = nullptr, *prop = nullptr;
        CHECK(sd_bus_message_read(msg, "ss", &iface, &prop) > 0 && !strcmp(iface, watcher_name) &&
              !strcmp(prop, "RegisteredStatusNotifierItems"));
        sd_bus_message *rep = nullptr;
        CHECK(sd_bus_message_new_method_return(msg, &rep) >= 0 &&
              sd_bus_message_open_container(rep, 'v', "as") >= 0 &&
              sd_bus_message_open_container(rep, 'a', "s") >= 0 &&
              sd_bus_message_close_container(rep) >= 0 &&
              sd_bus_message_close_container(rep) >= 0 && sd_bus_send(nullptr, rep, nullptr) >= 0);
        sd_bus_message_unref(rep);
        return 1;
    }
    return 0;
}

int main(void)
{
    char compiler_bin[PATH_MAX], worker_bin[PATH_MAX], preparer_bin[PATH_MAX];
    char resolver_bin[PATH_MAX], pixels_bin[PATH_MAX], tray_wasm[PATH_MAX];
    gb_test_build_path(compiler_bin, sizeof(compiler_bin), "libexec/gaybar-compiler");
    gb_test_build_path(worker_bin, sizeof(worker_bin), "libexec/gaybar-worker");
    if (access(worker_bin, X_OK) != 0)
        gb_test_build_path(worker_bin, sizeof(worker_bin), "gaybar-worker");
    gb_test_build_path(preparer_bin, sizeof(preparer_bin), "libexec/gaybar-prepare");
    gb_test_build_path(resolver_bin, sizeof(resolver_bin), "libexec/gaybar-resolve");
    gb_test_build_path(pixels_bin, sizeof(pixels_bin), "libexec/gaybar-pixels");
    gb_test_build_path(tray_wasm, sizeof(tray_wasm), "libexec/modules/tray.wasm");
    const char *dbus_bin = getenv("GB_TEST_DBUS");
    if (!dbus_bin || !*dbus_bin)
        dbus_bin = "dbus-daemon";

    char dir[] = "/tmp/gaybar-tray-menu-live-XXXXXX";
    CHECK(mkdtemp(dir));
    char icons_dir[512], bus_conf[512], socket_path[512];
    CHECK(snprintf(icons_dir, sizeof(icons_dir), "%s/icons", dir) > 0 &&
          snprintf(bus_conf, sizeof(bus_conf), "%s/bus.conf", dir) > 0 &&
          snprintf(socket_path, sizeof(socket_path), "%s/socket", dir) > 0 &&
          !mkdir(icons_dir, 0700));

    const char theme_ini[] = "[Icon Theme]\nName=MenuTheme\nDirectories=scalable/apps\n\n"
                             "[scalable/apps]\nSize=24\nMinSize=8\nMaxSize=512\nType=Scalable\n";
    const char svg_icon[] = "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 8 8\">"
                            "<rect width=\"8\" height=\"8\" fill=\"#11aaee\"/></svg>";
    write_file(icons_dir, "menutheme/index.theme", theme_ini, sizeof(theme_ini) - 1);
    write_file(icons_dir, "menutheme/scalable/apps/vector-app.svg", svg_icon, sizeof(svg_icon) - 1);
    CHECK(!setenv("GAYBAR_ICON_THEME", "menutheme", 1) &&
          !setenv("GAYBAR_ICON_DIRS", icons_dir, 1));

    FILE *cf = fopen(bus_conf, "w");
    CHECK(cf &&
          fprintf(cf,
                  "<busconfig><type>session</type><listen>unix:path=%s</listen>"
                  "<auth>EXTERNAL</auth><policy context='default'><allow send_destination='*'/>"
                  "<allow receive_sender='*'/><allow own='*'/></policy></busconfig>\n",
                  socket_path) > 0 &&
          !fclose(cf));

    pid_t daemon = start_bus(dbus_bin, bus_conf);
    int root = open(dir, O_PATH | O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0);
    int cache = gb_test_open_seeded_cache(root, "cache");

    char *wasm_abs = realpath(tray_wasm, nullptr);
    CHECK(wasm_abs);
    char kdl[4096];
    int tlen = snprintf(kdl, sizeof(kdl),
                        "schema 1\n"
                        "provider tray module=\"%s\" {\n"
                        "    (array)imports bar.monotonic_ns\n"
                        "    limits memory_pages=256 pending_events=16 input_bytes=\"256KiB\" "
                        "output_bytes=\"256KiB\" call_timeout=\"30s\"\n"
                        "    grants {\n"
                        "        bus kind=stream { config path=socket connections=1 "
                        "receive_bytes=\"16KiB\" send_bytes=\"16KiB\" }\n"
                        "        schedule kind=timer { config minimum_period=\"1ms\" }\n"
                        "        pixels kind=image-decode { config allocation_bytes=\"8MiB\" "
                        "worker_bytes=\"8MiB\" files=64 chunk_bytes=\"64KiB\" }\n"
                        "    }\n"
                        "}\n"
                        "view main type=text text=tray\n"
                        "output view=main\n",
                        wasm_abs);
    free(wasm_abs);
    CHECK(tlen > 0 && (size_t)tlen < sizeof(kdl));

    struct gb_schema_error serr;
    int decl_fd;
    CHECK(!gb_declarations_prepare_file(&decl_fd, (struct gb_bytes){(uint8_t *)kdl, (uint32_t)tlen},
                                        1 << 24, &serr));
    struct gb_declarations *decls;
    CHECK(!gb_declarations_map_trusted(&decls, decl_fd, 1 << 24) && !close(decl_fd));

    struct gb_reactor *reactor;
    struct gb_services *services;
    struct gb_ring_config ring = gb_ring_default_config();
    struct gb_ring_diagnostic rdiag;
    CHECK(!gb_reactor_create(&reactor, &ring, &rdiag) && !gb_services_create(&services, reactor));

    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 200);
    uint64_t first_ep;
    CHECK(!gb_epoch_reserve(&epochs, 8, &first_ep));
    uint64_t end = test_now() + UINT64_C(60'000'000'000);
    struct gb_configured_options opts = {.compiler = compiler_bin,
                                         .worker = worker_bin,
                                         .preparer = preparer_bin,
                                         .resolver = resolver_bin,
                                         .pixels = pixels_bin,
                                         .epochs = &epochs,
                                         .config_directory = root,
                                         .bundle_directory = -1,
                                         .cache_directory = cache,
                                         .file_parallelism = 2,
                                         .allocation_budget = 2 << 20,
                                         .service_budget = 32 << 20,
                                         .first_epoch = first_ep,
                                         .deadline_ns = end};
    struct gb_configured_module *mod;
    CHECK(!gb_configured_start(&mod, reactor, services, decls, 0, &opts));

    for (;;) {
        pump(reactor, services, mod, nullptr, nullptr, end);
        struct gb_model *st = nullptr;
        if (!gb_configured_get_model(mod, GB_BYTES_LITERAL("tray_state"), &st)) {
            bool ready = cell(st, 0, "ready").boolean;
            uint64_t role = cell(st, 0, "role").integer;
            gb_model_release(st);
            if (ready && role == 3)
                break;
        }
    }

    /* Verify live StatusNotifierWatcher -> StatusNotifierHost -> StatusNotifierWatcher handoff */
    {
        char addr[560];
        CHECK(snprintf(addr, sizeof(addr), "unix:path=%s", socket_path) > 0);
        sd_bus *ext_bus = nullptr;
        sd_bus_slot *ext_slot = nullptr;
        CHECK(sd_bus_new(&ext_bus) >= 0 && sd_bus_set_address(ext_bus, addr) >= 0 &&
              sd_bus_set_bus_client(ext_bus, 1) >= 0 && sd_bus_negotiate_fds(ext_bus, 0) >= 0 &&
              sd_bus_add_object(ext_bus, &ext_slot, "/StatusNotifierWatcher", ext_watcher_handler,
                                nullptr) >= 0 &&
              sd_bus_start(ext_bus) >= 0 &&
              sd_bus_request_name(ext_bus, watcher_name,
                                  SD_BUS_NAME_REPLACE_EXISTING | SD_BUS_NAME_ALLOW_REPLACEMENT) >
                  0);
        for (;;) {
            while (sd_bus_process(ext_bus, nullptr) > 0) {
            }
            pump(reactor, services, mod, nullptr, nullptr, end);
            struct gb_model *st = nullptr;
            if (!gb_configured_get_model(mod, GB_BYTES_LITERAL("tray_state"), &st)) {
                bool ready = cell(st, 0, "ready").boolean;
                uint64_t role = cell(st, 0, "role").integer;
                gb_model_release(st);
                if (ready && role == 2)
                    break;
            }
        }
        ext_slot = sd_bus_slot_unref(ext_slot);
        ext_bus = sd_bus_flush_close_unref(ext_bus);
        for (;;) {
            pump(reactor, services, mod, nullptr, nullptr, end);
            struct gb_model *st = nullptr;
            if (!gb_configured_get_model(mod, GB_BYTES_LITERAL("tray_state"), &st)) {
                bool ready = cell(st, 0, "ready").boolean;
                uint64_t role = cell(st, 0, "role").integer;
                gb_model_release(st);
                if (ready && role == 3)
                    break;
            }
        }
    }

    struct menu_peer p1 = {}, p2 = {};
    peer_start(&p1, socket_path, "org.example.MenuApp");

    /* Verify SNI IconName="vector-app" resolves via XDG index.theme + Skia SVG into RGBA8! */
    uint64_t reg_id = 0;
    for (;;) {
        pump(reactor, services, mod, &p1, nullptr, end);
        struct gb_model *items = nullptr;
        if (!gb_configured_get_model(mod, GB_BYTES_LITERAL("tray_items"), &items)) {
            if (gb_model_rows(items) == 1) {
                struct gb_model_value img = cell(items, 0, "icon_pixmap");
                struct gb_pixel_asset *asset = nullptr;
                if (img.present && !gb_model_image(items, img.image, &asset) && asset) {
                    struct gb_pixel_representation rep;
                    CHECK(!gb_pixels_at(gb_pixel_asset_family(asset), 0, &rep) && rep.width == 24 &&
                          rep.height == 24 && rep.pixels[0] == 0x11 && rep.pixels[1] == 0xaa &&
                          rep.pixels[2] == 0xee && rep.pixels[3] == 0xff);
                    CHECK(cell(items, 0, "has_menu").boolean &&
                          cell(items, 0, "item_is_menu").boolean &&
                          cell(items, 0, "primary_opens_menu").boolean);
                    reg_id = gb_model_row_id(items, 0);
                    CHECK(reg_id > 0);
                    gb_model_release(items);
                    break;
                }
            }
            gb_model_release(items);
        }
    }

    /* 1. Open menu via menu-open */
    const struct gb_config_value open_args[] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 2}},
        {.key = GB_BYTES_LITERAL("registration"), .kind = GB_CONFIG_U64, .bits = reg_id},
        {.key = GB_BYTES_LITERAL("timestamp"), .kind = GB_CONFIG_U64, .bits = 1234}};
    struct gb_action_result ar =
        run_action(reactor, services, mod, &p1, nullptr, "menu-open", open_args, 3, end);
    CHECK(ar.outcome == GB_ACTION_SUCCEEDED && !ar.status);

    /* Wait until both menu item icons (PNG icon-data on 10, SVG icon-name on 20) finish decoding */
    for (;;) {
        pump(reactor, services, mod, &p1, nullptr, end);
        struct gb_model *mhdr = nullptr, *mitems = nullptr;
        if (!gb_configured_get_model(mod, GB_BYTES_LITERAL("menu"), &mhdr) &&
            !gb_configured_get_model(mod, GB_BYTES_LITERAL("menu_items"), &mitems)) {
            if (cell(mhdr, 0, "loading").boolean) {
                gb_model_release(mhdr);
                gb_model_release(mitems);
                continue;
            }
            if (cell(mhdr, 0, "revision").integer != 10 || cell(mhdr, 0, "repaired").integer != 4 ||
                cell(mhdr, 0, "item_count").integer != 4) {
                fprintf(stderr, "menu hdr: open=%d rev=%llu rep=%llu cnt=%llu err=%llu rows=%u\n",
                        cell(mhdr, 0, "open").boolean,
                        (unsigned long long)cell(mhdr, 0, "revision").integer,
                        (unsigned long long)cell(mhdr, 0, "repaired").integer,
                        (unsigned long long)cell(mhdr, 0, "item_count").integer,
                        (unsigned long long)cell(mhdr, 0, "error").integer, gb_model_rows(mitems));
            }
            CHECK(cell(mhdr, 0, "open").boolean && cell(mhdr, 0, "ready").boolean &&
                  cell(mhdr, 0, "has_icons").boolean && cell(mhdr, 0, "revision").integer == 10 &&
                  cell(mhdr, 0, "repaired").integer == 4 &&
                  cell(mhdr, 0, "item_count").integer == 4 && gb_model_rows(mitems) == 4);
            struct gb_model_value ic0 = cell(mitems, 0, "icon");
            struct gb_model_value ic2 = cell(mitems, 2, "icon");
            struct gb_pixel_asset *a0 = nullptr, *a2 = nullptr;
            if (ic0.present && !gb_model_image(mitems, ic0.image, &a0) && a0 && ic2.present &&
                !gb_model_image(mitems, ic2.image, &a2) && a2) {
                struct gb_pixel_representation r0, r2;
                CHECK(!gb_pixels_at(gb_pixel_asset_family(a0), 0, &r0) && r0.width == 3 &&
                      r0.height == 2);
                CHECK(!gb_pixels_at(gb_pixel_asset_family(a2), 0, &r2) && r2.width == 24 &&
                      r2.height == 24 && r2.pixels[0] == 0x11);
                struct gb_model_value lbl0 = cell(mitems, 0, "label");
                CHECK(lbl0.text.length == 11 && !memcmp(lbl0.text.data, "Connect_VPN", 11));
                struct gb_model_value mn0 = cell(mitems, 0, "mnemonic");
                CHECK(mn0.text.length == 1 && mn0.text.data[0] == 'C');
                struct gb_model_value sc0 = cell(mitems, 0, "shortcut");
                CHECK(sc0.text.length == 15 && !memcmp(sc0.text.data, "Control+Shift+Q", 15));
                CHECK(cell(mitems, 0, "toggle_state").real == 1.0);
                CHECK(cell(mitems, 0, "closes_menu").boolean &&
                      !cell(mitems, 0, "expanded").boolean &&
                      cell(mitems, 0, "interactive").boolean &&
                      !cell(mitems, 0, "disabled_item").boolean &&
                      cell(mitems, 0, "submenu_arrow").text.length == 0);
                struct gb_model_value dl0 = cell(mitems, 0, "display_label");
                CHECK(dl0.text.length == sizeof("\xe2\x9c\x93 Connect_VPN") - 1 &&
                      !memcmp(dl0.text.data, "\xe2\x9c\x93 Connect_VPN", dl0.text.length));
                CHECK(cell(mitems, 1, "is_separator").boolean &&
                      !cell(mitems, 1, "enabled").boolean &&
                      !cell(mitems, 1, "closes_menu").boolean &&
                      !cell(mitems, 1, "interactive").boolean &&
                      !cell(mitems, 1, "disabled_item").boolean &&
                      cell(mitems, 1, "submenu_arrow").text.length == 0);
                struct gb_model_value dl1 = cell(mitems, 1, "display_label");
                CHECK(dl1.text.length == 36 &&
                      !memcmp(dl1.text.data,
                              "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
                              "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
                              "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80",
                              36));
                struct gb_model_value disp2 = cell(mitems, 2, "disposition");
                CHECK(disp2.text.length == 6 && !memcmp(disp2.text.data, "normal", 6));
                CHECK(cell(mitems, 2, "has_submenu").boolean &&
                      !cell(mitems, 2, "closes_menu").boolean &&
                      !cell(mitems, 2, "expanded").boolean &&
                      cell(mitems, 2, "interactive").boolean &&
                      !cell(mitems, 2, "disabled_item").boolean);
                struct gb_model_value sa2 = cell(mitems, 2, "submenu_arrow");
                CHECK(sa2.text.length == 3 && !memcmp(sa2.text.data, "\xe2\x96\xb8", 3));
                struct gb_model_value dl2 = cell(mitems, 2, "display_label");
                CHECK(dl2.text.length == sizeof("Submenu") - 1 &&
                      !memcmp(dl2.text.data, "Submenu", dl2.text.length));
                CHECK(!cell(mitems, 3, "enabled").boolean &&
                      !cell(mitems, 3, "closes_menu").boolean &&
                      !cell(mitems, 3, "interactive").boolean &&
                      cell(mitems, 3, "disabled_item").boolean &&
                      cell(mitems, 3, "submenu_arrow").text.length == 0);
                gb_model_release(mhdr);
                gb_model_release(mitems);
                break;
            }
        }
        if (mhdr)
            gb_model_release(mhdr);
        if (mitems)
            gb_model_release(mitems);
    }

    /* 2. Toggle submenu 20 via menu-click (even with close=true, menu stays open!) */
    const struct gb_config_value sub_toggle_click[] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 4}},
        {.key = GB_BYTES_LITERAL("close"), .kind = GB_CONFIG_BOOL, .bits = 1},
        {.key = GB_BYTES_LITERAL("id"), .kind = GB_CONFIG_I64, .bits = 20},
        {.key = GB_BYTES_LITERAL("registration"), .kind = GB_CONFIG_U64, .bits = reg_id},
        {.key = GB_BYTES_LITERAL("revision"), .kind = GB_CONFIG_U64, .bits = 10}};
    ar = run_action(reactor, services, mod, &p1, nullptr, "menu-click", sub_toggle_click, 5, end);
    CHECK(ar.outcome == GB_ACTION_SUCCEEDED && p1.revision == 11 && p1.clicked_count == 0);

    for (;;) {
        pump(reactor, services, mod, &p1, nullptr, end);
        struct gb_model *mhdr = nullptr, *mitems = nullptr;
        if (!gb_configured_get_model(mod, GB_BYTES_LITERAL("menu"), &mhdr) &&
            !gb_configured_get_model(mod, GB_BYTES_LITERAL("menu_items"), &mitems)) {
            if (gb_model_rows(mitems) == 6) {
                CHECK(cell(mhdr, 0, "open").boolean && cell(mhdr, 0, "ready").boolean &&
                      cell(mitems, 2, "expanded").boolean);
                struct gb_model_value sa2 = cell(mitems, 2, "submenu_arrow");
                CHECK(sa2.text.length == 3 && !memcmp(sa2.text.data, "\xe2\x96\xbe", 3));
                struct gb_model_value dl2 = cell(mitems, 2, "display_label");
                CHECK(dl2.text.length == sizeof("Submenu") - 1 &&
                      !memcmp(dl2.text.data, "Submenu", dl2.text.length));
                struct gb_model_value dl3 = cell(mitems, 3, "display_label");
                CHECK(dl3.text.length == sizeof("  \xe2\x80\xa2 Nested One") - 1 &&
                      !memcmp(dl3.text.data, "  \xe2\x80\xa2 Nested One", dl3.text.length));
                gb_model_release(mhdr);
                gb_model_release(mitems);
                break;
            }
        }
        if (mhdr)
            gb_model_release(mhdr);
        if (mitems)
            gb_model_release(mitems);
    }

    /* Collapse submenu 20 via menu-click -> hides 21 & 22 while keeping menu open! */
    const struct gb_config_value sub_collapse_click[] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 4}},
        {.key = GB_BYTES_LITERAL("close"), .kind = GB_CONFIG_BOOL, .bits = 1},
        {.key = GB_BYTES_LITERAL("id"), .kind = GB_CONFIG_I64, .bits = 20},
        {.key = GB_BYTES_LITERAL("registration"), .kind = GB_CONFIG_U64, .bits = reg_id},
        {.key = GB_BYTES_LITERAL("revision"), .kind = GB_CONFIG_U64, .bits = 11}};
    ar = run_action(reactor, services, mod, &p1, nullptr, "menu-click", sub_collapse_click, 5, end);
    CHECK(ar.outcome == GB_ACTION_SUCCEEDED && p1.clicked_count == 0);

    for (;;) {
        pump(reactor, services, mod, &p1, nullptr, end);
        struct gb_model *mhdr = nullptr, *mitems = nullptr;
        if (!gb_configured_get_model(mod, GB_BYTES_LITERAL("menu"), &mhdr) &&
            !gb_configured_get_model(mod, GB_BYTES_LITERAL("menu_items"), &mitems)) {
            if (gb_model_rows(mitems) == 4) {
                CHECK(cell(mhdr, 0, "open").boolean && !cell(mitems, 2, "expanded").boolean);
                gb_model_release(mhdr);
                gb_model_release(mitems);
                break;
            }
        }
        if (mhdr)
            gb_model_release(mhdr);
        if (mitems)
            gb_model_release(mitems);
    }

    /* Re-expand submenu 20 via explicit menu-submenu -> GetLayout(20) splice! */
    const struct gb_config_value sub_args[] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 3}},
        {.key = GB_BYTES_LITERAL("id"), .kind = GB_CONFIG_I64, .bits = 20},
        {.key = GB_BYTES_LITERAL("registration"), .kind = GB_CONFIG_U64, .bits = reg_id},
        {.key = GB_BYTES_LITERAL("revision"), .kind = GB_CONFIG_U64, .bits = 11}};
    ar = run_action(reactor, services, mod, &p1, nullptr, "menu-submenu", sub_args, 4, end);
    CHECK(ar.outcome == GB_ACTION_SUCCEEDED && p1.revision == 11);

    for (;;) {
        pump(reactor, services, mod, &p1, nullptr, end);
        struct gb_model *mitems = nullptr;
        if (!gb_configured_get_model(mod, GB_BYTES_LITERAL("menu_items"), &mitems)) {
            if (gb_model_rows(mitems) == 6) {
                CHECK(cell(mitems, 3, "id").integer == 21 &&
                      cell(mitems, 3, "parent_id").integer == 20 &&
                      cell(mitems, 3, "depth").integer == 2 && cell(mitems, 5, "id").integer == 30);
                gb_model_release(mitems);
                break;
            }
            gb_model_release(mitems);
        }
    }

    /* 3. Exercise AboutToShowGroup & GetGroupProperties */
    const struct gb_config_value grp_args[] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 2}},
        {.key = GB_BYTES_LITERAL("ids"), .kind = GB_CONFIG_ARRAY, .children = {3, 1}},
        {.key = GB_BYTES_LITERAL("registration"), .kind = GB_CONFIG_U64, .bits = reg_id},
        {.kind = GB_CONFIG_I64, .bits = 10}};
    ar = run_action(reactor, services, mod, &p1, nullptr, "menu-about-to-show-group", grp_args, 4,
                    end);
    CHECK(ar.outcome == GB_ACTION_SUCCEEDED && p1.ats_group_calls == 1);
    ar = run_action(reactor, services, mod, &p1, nullptr, "menu-group-props", grp_args, 4, end);
    CHECK(ar.outcome == GB_ACTION_SUCCEEDED && p1.group_props_calls == 1);

    /* 4. Emit ItemsPropertiesUpdated & ItemActivationRequested signals from peer */
    {
        sd_bus_message *sig;
        CHECK(sd_bus_message_new_signal(p1.bus, &sig, "/MenuBar", menu_iface,
                                        "ItemsPropertiesUpdated") >= 0 &&
              sd_bus_message_open_container(sig, 'a', "(ia{sv})") >= 0 &&
              sd_bus_message_open_container(sig, 'r', "ia{sv}") >= 0 &&
              sd_bus_message_append(sig, "i", 10) >= 0 &&
              sd_bus_message_open_container(sig, 'a', "{sv}") >= 0);
        append_sv_str(sig, "label", "_Live Signal");
        append_sv_i32(sig, "toggle-state", 0);
        CHECK(sd_bus_message_close_container(sig) >= 0 &&
              sd_bus_message_close_container(sig) >= 0 &&
              sd_bus_message_close_container(sig) >= 0 &&
              sd_bus_message_open_container(sig, 'a', "(ias)") >= 0 &&
              sd_bus_message_open_container(sig, 'r', "ias") >= 0 &&
              sd_bus_message_append(sig, "i", 10) >= 0 &&
              sd_bus_message_append(sig, "as", 1, "shortcut") >= 0 &&
              sd_bus_message_close_container(sig) >= 0 &&
              sd_bus_message_close_container(sig) >= 0 && sd_bus_send(p1.bus, sig, nullptr) >= 0);
        sd_bus_message_unref(sig);
        CHECK(sd_bus_emit_signal(p1.bus, "/MenuBar", menu_iface, "ItemActivationRequested", "iu",
                                 21, 7777u) >= 0);
    }

    for (;;) {
        pump(reactor, services, mod, &p1, nullptr, end);
        struct gb_model *mhdr = nullptr, *mitems = nullptr;
        if (!gb_configured_get_model(mod, GB_BYTES_LITERAL("menu"), &mhdr) &&
            !gb_configured_get_model(mod, GB_BYTES_LITERAL("menu_items"), &mitems)) {
            if (cell(mhdr, 0, "activation_timestamp").integer == 7777 &&
                cell(mitems, 0, "shortcut").text.length == 0) {
                CHECK(cell(mhdr, 0, "activation_id").real == 21.0 &&
                      cell(mitems, 0, "toggle_state").real == 0.0 &&
                      !memcmp(cell(mitems, 0, "label").text.data, "Live Signal", 11));
                gb_model_release(mhdr);
                gb_model_release(mitems);
                break;
            }
        }
        if (mhdr)
            gb_model_release(mhdr);
        if (mitems)
            gb_model_release(mitems);
    }

    /* 5. Adversarial authority checks: stale revision, separator, disabled item */
    const struct gb_config_value stale_click[] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 3}},
        {.key = GB_BYTES_LITERAL("id"), .kind = GB_CONFIG_I64, .bits = 10},
        {.key = GB_BYTES_LITERAL("registration"), .kind = GB_CONFIG_U64, .bits = reg_id},
        {.key = GB_BYTES_LITERAL("revision"), .kind = GB_CONFIG_U64, .bits = 10}};
    ar = run_action(reactor, services, mod, &p1, nullptr, "menu-click", stale_click, 4, end);
    CHECK(ar.outcome == GB_ACTION_NOT_SENT && ar.status == -ESTALE && p1.clicked_count == 0);

    const struct gb_config_value sep_click[] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 3}},
        {.key = GB_BYTES_LITERAL("id"), .kind = GB_CONFIG_I64, .bits = 15},
        {.key = GB_BYTES_LITERAL("registration"), .kind = GB_CONFIG_U64, .bits = reg_id},
        {.key = GB_BYTES_LITERAL("revision"), .kind = GB_CONFIG_U64, .bits = 11}};
    ar = run_action(reactor, services, mod, &p1, nullptr, "menu-click", sep_click, 4, end);
    CHECK(ar.outcome == GB_ACTION_NOT_SENT && ar.status == -EPERM && p1.clicked_count == 0);

    const struct gb_config_value dis_click[] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 3}},
        {.key = GB_BYTES_LITERAL("id"), .kind = GB_CONFIG_I64, .bits = 30},
        {.key = GB_BYTES_LITERAL("registration"), .kind = GB_CONFIG_U64, .bits = reg_id},
        {.key = GB_BYTES_LITERAL("revision"), .kind = GB_CONFIG_U64, .bits = 11}};
    ar = run_action(reactor, services, mod, &p1, nullptr, "menu-click", dis_click, 4, end);
    CHECK(ar.outcome == GB_ACTION_NOT_SENT && ar.status == -EPERM && p1.clicked_count == 0);

    /* 6. Valid click + EventGroup close=true + back-to-back menu-close BEFORE pumping sd-bus!
     *    Both actions must succeed with status 0 (no -ECANCELED race) and closed(0) must be
     *    delivered to the D-Bus peer exactly once. */
    const struct gb_config_value ok_click[] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 5}},
        {.key = GB_BYTES_LITERAL("close"), .kind = GB_CONFIG_BOOL, .bits = 1},
        {.key = GB_BYTES_LITERAL("id"), .kind = GB_CONFIG_I64, .bits = 21},
        {.key = GB_BYTES_LITERAL("registration"), .kind = GB_CONFIG_U64, .bits = reg_id},
        {.key = GB_BYTES_LITERAL("revision"), .kind = GB_CONFIG_U64, .bits = 11},
        {.key = GB_BYTES_LITERAL("timestamp"), .kind = GB_CONFIG_U64, .bits = 8888}};
    const struct gb_config_value close_args[] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 1}},
        {.key = GB_BYTES_LITERAL("registration"), .kind = GB_CONFIG_U64, .bits = reg_id}};
    {
        uint32_t closed_before = p1.closed_count;
        uint32_t root_closed_before = p1.closed_root_count;
        uint8_t raw_click[640], raw_close[640];
        struct gb_action_handle h_click =
            submit_action(mod, raw_click, sizeof(raw_click), "menu-click", ok_click, 6);
        struct gb_action_handle h_close =
            submit_action(mod, raw_close, sizeof(raw_close), "menu-close", close_args, 2);
        /* Let tray.wasm admit BOTH actions while p1 has not yet read or replied on sd-bus */
        for (int i = 0; i < 4; ++i)
            pump(reactor, services, mod, nullptr, nullptr, end);
        struct gb_action_result r_click = {}, r_close = {};
        bool done_click = false, done_close = false;
        while (!done_click || !done_close) {
            if (!done_click) {
                int r = gb_configured_action_status(mod, h_click, &r_click);
                if (!r) {
                    CHECK(!gb_configured_action_release(mod, h_click));
                    done_click = true;
                } else
                    CHECK(r == -EINPROGRESS);
            }
            if (!done_close) {
                int r = gb_configured_action_status(mod, h_close, &r_close);
                if (!r) {
                    CHECK(!gb_configured_action_release(mod, h_close));
                    done_close = true;
                } else
                    CHECK(r == -EINPROGRESS);
            }
            if (!done_click || !done_close)
                pump(reactor, services, mod, &p1, nullptr, end);
        }
        CHECK(r_click.outcome == GB_ACTION_SUCCEEDED && !r_click.status);
        CHECK(r_close.outcome == GB_ACTION_SUCCEEDED && !r_close.status);
        CHECK(p1.event_group_count == 1 && p1.clicked_count == 1 && p1.last_clicked_id == 21 &&
              p1.last_clicked_ts == 8888 && p1.closed_count == closed_before + 1 &&
              p1.closed_root_count == root_closed_before + 1);

        /* 6b. Idempotent menu-close after menu is already closed, plus AboutToShow(0)
         *     needUpdate=false & UnknownMethod modes! */
        ar = run_action(reactor, services, mod, &p1, nullptr, "menu-close", close_args, 2, end);
        CHECK(ar.outcome == GB_ACTION_SUCCEEDED && !ar.status &&
              p1.closed_count == closed_before + 1 &&
              p1.closed_root_count == root_closed_before + 1);
    }

    for (int ats_mode = 1; ats_mode <= 4; ++ats_mode) {
        p1.root_ats_mode = ats_mode;
        p1.no_icons = (ats_mode == 2);
        p1.root_prepared = false;
        uint32_t reads_before = p1.get_layout_calls, native_before = p1.context_menu_calls;
        ar = run_action(reactor, services, mod, &p1, nullptr, "menu-open", open_args, 3, end);
        CHECK(ar.outcome == GB_ACTION_SUCCEEDED && p1.root_prepared);
        CHECK(p1.context_menu_calls == native_before);
        if (ats_mode == 1 || ats_mode >= 3)
            CHECK(p1.get_layout_calls - reads_before == (ats_mode == 1 ? 1u : 2u));
        for (;;) {
            pump(reactor, services, mod, &p1, nullptr, end);
            struct gb_model *mhdr = nullptr, *mitems = nullptr;
            if (!gb_configured_get_model(mod, GB_BYTES_LITERAL("menu"), &mhdr) &&
                !gb_configured_get_model(mod, GB_BYTES_LITERAL("menu_items"), &mitems)) {
                bool open_now = cell(mhdr, 0, "open").boolean;
                bool load_now = cell(mhdr, 0, "loading").boolean;
                bool ready_now = cell(mhdr, 0, "ready").boolean;
                bool icons_now = cell(mhdr, 0, "has_icons").boolean;
                uint32_t nrows = gb_model_rows(mitems);
                gb_model_release(mhdr);
                gb_model_release(mitems);
                if (open_now && !load_now && nrows == 4) {
                    CHECK(ready_now && icons_now == !p1.no_icons);
                    break;
                }
            } else {
                if (mhdr)
                    gb_model_release(mhdr);
                if (mitems)
                    gb_model_release(mitems);
            }
        }
        /* Mismatched registration on menu-close succeeds idempotently WITHOUT closing p1! */
        const struct gb_config_value other_close[] = {{.kind = GB_CONFIG_TABLE, .children = {1, 1}},
                                                      {.key = GB_BYTES_LITERAL("registration"),
                                                       .kind = GB_CONFIG_U64,
                                                       .bits = reg_id + 999u}};
        ar = run_action(reactor, services, mod, &p1, nullptr, "menu-close", other_close, 2, end);
        CHECK(ar.outcome == GB_ACTION_SUCCEEDED && !ar.status);
        struct gb_model *mhdr_chk = nullptr;
        CHECK(!gb_configured_get_model(mod, GB_BYTES_LITERAL("menu"), &mhdr_chk));
        CHECK(cell(mhdr_chk, 0, "open").boolean && cell(mhdr_chk, 0, "ready").boolean);
        gb_model_release(mhdr_chk);

        ar = run_action(reactor, services, mod, &p1, nullptr, "menu-close", close_args, 2, end);
        CHECK(ar.outcome == GB_ACTION_SUCCEEDED && !ar.status);
        for (;;) {
            pump(reactor, services, mod, &p1, nullptr, end);
            struct gb_model *mhdr = nullptr;
            if (!gb_configured_get_model(mod, GB_BYTES_LITERAL("menu"), &mhdr)) {
                bool closed_clean = !cell(mhdr, 0, "open").boolean &&
                                    !cell(mhdr, 0, "ready").boolean &&
                                    !cell(mhdr, 0, "has_icons").boolean;
                gb_model_release(mhdr);
                if (closed_clean)
                    break;
            }
        }
    }
    p1.root_ats_mode = 0;
    p1.no_icons = false;
    p1.root_prepared = false;

    /* 6c. Non-DBusMenu ContextMenu(x, y) fallback: /NO_DBUSMENU and UnknownObject GetLayout(0)! */
    {
        struct menu_peer p_nomenu = {};
        peer_start_ex(&p_nomenu, socket_path, "org.example.NoMenuApp", "/NO_DBUSMENU", false);
        uint64_t nm_reg = 0;
        for (;;) {
            pump(reactor, services, mod, &p1, &p_nomenu, end);
            struct gb_model *items = nullptr;
            if (!gb_configured_get_model(mod, GB_BYTES_LITERAL("tray_items"), &items)) {
                if (gb_model_rows(items) == 2 && !cell(items, 1, "loading").boolean) {
                    CHECK(!cell(items, 1, "has_menu").boolean &&
                          cell(items, 1, "item_is_menu").boolean &&
                          !cell(items, 1, "primary_opens_menu").boolean);
                    nm_reg = gb_model_row_id(items, 1);
                    gb_model_release(items);
                    break;
                }
                gb_model_release(items);
            }
        }
        const struct gb_config_value fb_open[] = {
            {.kind = GB_CONFIG_TABLE, .children = {1, 4}},
            {.key = GB_BYTES_LITERAL("registration"), .kind = GB_CONFIG_U64, .bits = nm_reg},
            {.key = GB_BYTES_LITERAL("token"),
             .kind = GB_CONFIG_STRING,
             .text = GB_BYTES_LITERAL("xdg-tok-nomenu")},
            {.key = GB_BYTES_LITERAL("x"), .kind = GB_CONFIG_I64, .bits = 320},
            {.key = GB_BYTES_LITERAL("y"), .kind = GB_CONFIG_I64, .bits = 24}};
        ar = run_action(reactor, services, mod, &p1, &p_nomenu, "menu-open", fb_open, 5, end);
        CHECK(ar.outcome == GB_ACTION_SUCCEEDED && p_nomenu.context_menu_calls == 1 &&
              p_nomenu.last_ctx_x == 320 && p_nomenu.last_ctx_y == 24 &&
              p_nomenu.activation_tokens == 1 && !strcmp(p_nomenu.last_token, "xdg-tok-nomenu"));
        peer_stop(&p_nomenu);

        struct menu_peer p_broken = {};
        peer_start_ex(&p_broken, socket_path, "org.example.BrokenMenuApp", "/BrokenMenu", true);
        uint64_t br_reg = 0;
        for (;;) {
            pump(reactor, services, mod, &p1, &p_broken, end);
            struct gb_model *items = nullptr;
            if (!gb_configured_get_model(mod, GB_BYTES_LITERAL("tray_items"), &items)) {
                if (gb_model_rows(items) == 2 && gb_model_row_id(items, 1) > nm_reg &&
                    !cell(items, 1, "loading").boolean) {
                    CHECK(cell(items, 1, "has_menu").boolean);
                    br_reg = gb_model_row_id(items, 1);
                    gb_model_release(items);
                    break;
                }
                gb_model_release(items);
            }
        }
        const struct gb_config_value br_open[] = {
            {.kind = GB_CONFIG_TABLE, .children = {1, 4}},
            {.key = GB_BYTES_LITERAL("registration"), .kind = GB_CONFIG_U64, .bits = br_reg},
            {.key = GB_BYTES_LITERAL("token"),
             .kind = GB_CONFIG_STRING,
             .text = GB_BYTES_LITERAL("xdg-tok-broken")},
            {.key = GB_BYTES_LITERAL("x"), .kind = GB_CONFIG_I64, .bits = 512},
            {.key = GB_BYTES_LITERAL("y"), .kind = GB_CONFIG_I64, .bits = 30}};
        ar = run_action(reactor, services, mod, &p1, &p_broken, "menu-open", br_open, 5, end);
        CHECK(ar.outcome == GB_ACTION_SUCCEEDED && p_broken.context_menu_calls == 1 &&
              p_broken.last_ctx_x == 512 && p_broken.last_ctx_y == 30 &&
              p_broken.activation_tokens == 1 && !strcmp(p_broken.last_token, "xdg-tok-broken"));
        for (;;) {
            pump(reactor, services, mod, &p1, &p_broken, end);
            struct gb_model *mhdr = nullptr, *items = nullptr;
            if (!gb_configured_get_model(mod, GB_BYTES_LITERAL("menu"), &mhdr) &&
                !gb_configured_get_model(mod, GB_BYTES_LITERAL("tray_items"), &items)) {
                bool open_now = cell(mhdr, 0, "open").boolean;
                bool has_menu_now = cell(items, 1, "has_menu").boolean;
                gb_model_release(mhdr);
                gb_model_release(items);
                if (!open_now && !has_menu_now)
                    break;
            } else {
                if (mhdr)
                    gb_model_release(mhdr);
                if (items)
                    gb_model_release(items);
            }
        }
        peer_stop(&p_broken);
        for (;;) {
            pump(reactor, services, mod, &p1, nullptr, end);
            struct gb_model *items = nullptr;
            if (!gb_configured_get_model(mod, GB_BYTES_LITERAL("tray_items"), &items)) {
                uint32_t nrows = gb_model_rows(items);
                gb_model_release(items);
                if (nrows == 1)
                    break;
            }
        }
    }

    /* 7. Re-open menu on p1, then replace bus owner with p2 -> old menu invalidated, click denied
     */
    ar = run_action(reactor, services, mod, &p1, nullptr, "menu-open", open_args, 3, end);
    CHECK(ar.outcome == GB_ACTION_SUCCEEDED);
    peer_stop(&p1);
    peer_start(&p2, socket_path, "org.example.MenuApp");

    for (;;) {
        pump(reactor, services, mod, nullptr, &p2, end);
        struct gb_model *mhdr = nullptr;
        if (!gb_configured_get_model(mod, GB_BYTES_LITERAL("menu"), &mhdr)) {
            bool is_open = cell(mhdr, 0, "open").boolean;
            uint64_t err_code = cell(mhdr, 0, "error").integer;
            gb_model_release(mhdr);
            if (!is_open && err_code == ESTALE)
                break;
        }
    }

    ar = run_action(reactor, services, mod, nullptr, &p2, "menu-click", sep_click, 4, end);
    CHECK(ar.outcome == GB_ACTION_NOT_SENT && ar.status == -ESTALE && p2.clicked_count == 0);

    /* Wait until p2 is registered in tray_items so max_id >= 2 */
    uint64_t reg_id_2 = 0;
    for (;;) {
        pump(reactor, services, mod, nullptr, &p2, end);
        struct gb_model *items = nullptr;
        if (!gb_configured_get_model(mod, GB_BYTES_LITERAL("tray_items"), &items)) {
            if (gb_model_rows(items) == 1) {
                reg_id_2 = gb_model_row_id(items, 0);
                gb_model_release(items);
                if (reg_id_2 > reg_id)
                    break;
            } else
                gb_model_release(items);
        }
    }

    /* 8. Save state via gb_configured_save_begin / gb_configured_save_poll, reload into mod2,
     *    and verify TRYS v1 state preserves high-water registration ID across reload! */
    CHECK(!gb_configured_save_begin(mod));
    struct gb_checkpoint *checkpoint = nullptr;
    for (;;) {
        int sr = gb_configured_save_poll(mod, &checkpoint);
        if (sr == 1) {
            struct gb_bytes state_view = gb_checkpoint_bytes(checkpoint);
            CHECK(state_view.length == 40 && gb_get_u32(state_view.data) == 0x53595254u &&
                  gb_get_u64(state_view.data + 16) >= reg_id_2 &&
                  gb_get_u64(state_view.data + 32) == 1u);
            break;
        }
        CHECK(sr == 0);
        pump(reactor, services, mod, nullptr, &p2, end);
    }

    CHECK(!gb_configured_stop(mod));
    for (;;) {
        pump(reactor, services, mod, nullptr, &p2, end);
        struct gb_configured_status st;
        CHECK(!gb_configured_status(mod, &st));
        if (st.closed)
            break;
    }
    CHECK(!gb_configured_destroy(&mod));

    uint64_t second_ep;
    CHECK(!gb_epoch_reserve(&epochs, 8, &second_ep));
    opts.first_epoch = second_ep;
    opts.restore_state = gb_checkpoint_bytes(checkpoint);
    opts.has_restore = true;
    CHECK(!gb_configured_start(&mod, reactor, services, decls, 0, &opts));

    for (;;) {
        pump(reactor, services, mod, nullptr, &p2, end);
        struct gb_configured_status st;
        CHECK(!gb_configured_status(mod, &st) && !st.restore_rejected);
        struct gb_model *ts = nullptr;
        if (!gb_configured_get_model(mod, GB_BYTES_LITERAL("tray_state"), &ts)) {
            bool ready = cell(ts, 0, "ready").boolean;
            gb_model_release(ts);
            if (ready && st.module.restore_completed)
                break;
        }
    }

    gb_checkpoint_release(checkpoint);
    peer_register(&p2, "org.example.MenuApp");
    for (;;) {
        pump(reactor, services, mod, nullptr, &p2, end);
        struct gb_model *items = nullptr;
        if (!gb_configured_get_model(mod, GB_BYTES_LITERAL("tray_items"), &items)) {
            if (gb_model_rows(items) == 1) {
                uint64_t post_reload_id = gb_model_row_id(items, 0);
                gb_model_release(items);
                /* Restored roster high-water mark guarantees no ID reuse across reload! */
                CHECK(post_reload_id > reg_id_2);
                break;
            }
            gb_model_release(items);
        }
    }

    CHECK(!gb_configured_stop(mod));
    for (;;) {
        pump(reactor, services, mod, nullptr, &p2, end);
        struct gb_configured_status st;
        CHECK(!gb_configured_status(mod, &st));
        if (st.closed)
            break;
    }
    CHECK(!gb_configured_destroy(&mod));

    for (;;) {
        CHECK(!gb_services_progress(services));
        if (!gb_services_destroy(&services))
            break;
        struct gb_io_event ev[16];
        size_t c;
        CHECK(!gb_reactor_poll(reactor, ev, 16, end, &c));
        for (size_t i = 0; i < c; ++i)
            CHECK(!gb_event_dispatch(&ev[i]));
    }
    CHECK(!gb_reactor_destroy(&reactor));
    gb_declarations_destroy(&decls);
    peer_stop(&p2);
    stop_bus(daemon);
    CHECK(!close(cache) && !close(root));
    rm_tree(dir);

    puts("tray menu: WAMR DBusMenu GetLayout/AboutToShow/AboutToShowGroup/GetGroupProperties/"
         "Event/EventGroup, live signals, iterative structural repair, PNG icon-data + XDG SVG "
         "theme icons, revision/owner authority boundaries and TRYS save/restore passed");
    return 0;
}
