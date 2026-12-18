/* StatusNotifier com.canonical.dbusmenu client, authority guard & GBM2 publisher. */

static uint16_t tray_icon_target_size(void)
{
    return client.options.icon_size ? client.options.icon_size : 24;
}
static uint16_t tray_icon_target_scale(void)
{
    return client.options.icon_scale ? client.options.icon_scale : 1;
}
static struct gb_bytes tray_icon_target_theme(void)
{
    return (struct gb_bytes){(const uint8_t *)client.options.icon_theme,
                             client.options.icon_theme_len};
}
static void tray_menu_retire_icon_cb(void *ctx, struct tray_icon_task *task)
{
    (void)ctx;
    icon_retire_task(task, false);
}
static bool menu_item_current_path(uint64_t registration, struct gb_bytes *out_path)
{
    const struct gb_tray_item *q = property_find(registration);
    struct gb_tray_saved_property val;
    if (!q || !(q->state.usable & (1U << GB_TRAY_MENU)) ||
        gb_tray_state_get(&q->state, GB_TRAY_MENU, &val) != 1 || !val.text[0].length)
        return false;
    *out_path = val.text[0];
    return true;
}
static bool tray_menu_icon_borrow(uint32_t item_id, struct gb_bytes *name,
                                  struct gb_bytes *theme_path, struct gb_bytes *png_data)
{
    if (!client.menu.open)
        return false;
    struct gb_tray_menu_item_view v;
    if (!gb_tray_menu_store_find(&client.menu.store, (int32_t)item_id, &v))
        return false;
    *name = v.icon_name;
    *png_data = v.icon_data;
    *theme_path = (struct gb_bytes){};
    const struct gb_tray_item *q = property_find(client.menu.registration);
    struct gb_tray_saved_property prop;
    if (q && (q->state.usable & (1U << GB_TRAY_ICON_THEME_PATH)) &&
        gb_tray_state_get(&q->state, GB_TRAY_ICON_THEME_PATH, &prop) == 1)
        *theme_path = prop.text[0];
    return true;
}
static void tray_menu_icon_published(struct tray_icon_task *t)
{
    (void)t;
    if (client.menu.open)
        client.menu.changed = true;
}
static void tray_menu_icon_failed(struct tray_icon_task *t, int error)
{
    if (client.menu.open) {
        (void)gb_tray_menu_store_set_icon(&client.menu.store, (int32_t)t->slot, nullptr);
        client.menu.error = error;
        client.menu.changed = true;
    }
    icon_retire_task(t, false);
}
static void menu_sync_icons(void)
{
    if (!client.menu.open)
        return;
    uint32_t n = gb_tray_menu_store_item_count(&client.menu.store);
    for (uint32_t i = 0; i < n; ++i) {
        struct gb_tray_menu_item_view v;
        if (!gb_tray_menu_store_at(&client.menu.store, i, &v) || !v.publish_visible ||
            v.icon_task || v.id <= 0)
            continue;
        struct tray_icon_task *t = nullptr;
        if (v.icon_data.length)
            t = icon_want_menu((uint32_t)v.id, TRAY_ICON_SRC_ENCODED);
        else if (v.icon_name.length && v.icon_name.length <= 512)
            t = icon_want_menu((uint32_t)v.id, TRAY_ICON_SRC_QUERY);
        if (t)
            (void)gb_tray_menu_store_set_icon(&client.menu.store, v.id, t);
    }
}

static struct gb_bytes menu_owner_bytes(void)
{
    return (struct gb_bytes){client.menu.owner, client.menu.owner_len};
}
static struct gb_bytes menu_path_bytes(void)
{
    return (struct gb_bytes){(const uint8_t *)client.menu.path, client.menu.path_len};
}

static int menu_check_authority(bool require_layout, bool check_rev, uint32_t expected_rev)
{
    if (!client.menu.open || client.connection != client.menu.connection)
        return -GB_ESTALE;
    uint64_t cur_auth = client.service.active ? UINT64_MAX : client.host.authority;
    if (cur_auth != client.menu.watcher_authority)
        return -GB_ESTALE;
    struct gb_tray_item_view item;
    int r = action_target(client.menu.registration, &item);
    if (r)
        return r;
    if (!same(item.owner, menu_owner_bytes()))
        return -GB_ESTALE;
    struct gb_bytes cur_path;
    if (!menu_item_current_path(client.menu.registration, &cur_path) ||
        !same(cur_path, menu_path_bytes()))
        return -GB_ESTALE;
    if (require_layout && (!client.menu.has_layout || client.menu.layout_stale))
        return -GB_ESTALE;
    if (check_rev && client.menu.store.revision != expected_rev)
        return -GB_ESTALE;
    return 0;
}

static int menu_alloc_rpc_slot(uint32_t *out_slot)
{
    for (uint32_t i = 0; i < TRAY_MENU_MAX_RPCS; ++i) {
        if (client.menu.rpcs[i].kind == MENU_RPC_NONE) {
            *out_slot = i;
            return 0;
        }
    }
    return -GB_ENOSPC;
}

static void menu_release_rpc_slot(uint32_t slot, bool cancel_call, enum gb_action_outcome outcome,
                                  int error)
{
    struct tray_menu_rpc *rpc = &client.menu.rpcs[slot];
    if (rpc->kind == MENU_RPC_NONE)
        return;
    struct gb_bus_call removed = {};
    bool had_call = false;
    if (cancel_call && rpc->serial)
        had_call =
            gb_bus_calls_remove(&client.calls, client.connection, rpc->serial, &removed) == 1;
    if (rpc->action_slot != UINT32_MAX) {
        enum gb_action_outcome final_out = outcome;
        if (cancel_call && had_call && removed.offered && outcome == GB_ACTION_NOT_SENT)
            final_out = GB_ACTION_UNKNOWN;
        action_enqueue_done(rpc->action_slot, final_out, error);
    }
    gb_bus_message_release(&rpc->message);
    *rpc = (struct tray_menu_rpc){.action_slot = UINT32_MAX};
}

static int menu_queue_match(bool add, uint64_t now)
{
    if (!client.menu.match_rule || !client.menu.match_rule_len)
        return 0;
    if (!add && !client.menu.match_active)
        return 0;
    uint32_t slot;
    if (menu_alloc_rpc_slot(&slot))
        return 0;
    uint32_t serial;
    int r = gb_bus_calls_add(&client.calls, MENU_TAG | slot,
                             tray_after(now, client.options.timeout), &serial);
    if (r)
        return r;
    const struct gb_bus_message_spec spec = {
        .kind = 1,
        .flags = 2,
        .serial = serial,
        .path = GB_BYTES_LITERAL("/org/freedesktop/DBus"),
        .interface = GB_BYTES_LITERAL("org.freedesktop.DBus"),
        .destination = GB_BYTES_LITERAL("org.freedesktop.DBus"),
        .member = add ? GB_BYTES_LITERAL("AddMatch") : GB_BYTES_LITERAL("RemoveMatch")};
    const struct gb_bus_body body = {
        .kind = GB_BUS_BODY_STRING,
        .value.texts = {{(const uint8_t *)client.menu.match_rule, client.menu.match_rule_len}}};
    struct gb_bus_message msg = {};
    r = gb_bus_message_encode(&spec, &body, client.options.message_bytes, &msg);
    if (r) {
        struct gb_bus_call disc;
        (void)gb_bus_calls_remove(&client.calls, client.connection, serial, &disc);
        return r;
    }
    client.menu.rpcs[slot] =
        (struct tray_menu_rpc){.message = msg,
                               .session = client.menu.session,
                               .serial = serial,
                               .action_slot = UINT32_MAX,
                               .kind = add ? MENU_RPC_ADD_MATCH : MENU_RPC_REMOVE_MATCH};
    client.menu.match_active = add;
    return 0;
}

static void menu_close_internal(int reason, bool send_remove_match, uint64_t now)
{
    bool was_open = client.menu.open;
    for (uint32_t i = 0; i < TRAY_MENU_MAX_RPCS; ++i) {
        enum tray_menu_rpc_kind k = client.menu.rpcs[i].kind;
        if (k == MENU_RPC_NONE)
            continue;
        if (send_remove_match && (k == MENU_RPC_ADD_MATCH || k == MENU_RPC_REMOVE_MATCH))
            continue;
        menu_release_rpc_slot(i, true, GB_ACTION_NOT_SENT, reason ? reason : -GB_ECANCELED);
    }
    if (send_remove_match && client.menu.match_active && client.bus.phase == GB_BUS_READY)
        (void)menu_queue_match(false, now);
    else
        client.menu.match_active = false;

    gb_tray_menu_store_clear(&client.menu.store);
    free(client.menu.open_token);
    client.menu.open_token = nullptr;
    client.menu.open_coords[0] = client.menu.open_coords[1] = 0;
    client.menu.open_timestamp = 0;
    client.menu.open = false;
    client.menu.loading = false;
    client.menu.has_layout = false;
    client.menu.layout_stale = false;
    client.menu.registration = 0;
    client.menu.owner_len = 0;
    client.menu.path_len = 0;
    client.menu.activation_id = 0;
    client.menu.activation_timestamp = 0;
    client.menu.error = reason;
    if (was_open || client.menu.ever_published)
        client.menu.changed = true;
}

static void menu_clear_connection(void)
{
    for (uint32_t i = 0; i < TRAY_MENU_MAX_RPCS; ++i) {
        if (client.menu.rpcs[i].kind == MENU_RPC_NONE)
            continue;
        gb_bus_message_release(&client.menu.rpcs[i].message);
        client.menu.rpcs[i] = (struct tray_menu_rpc){.action_slot = UINT32_MAX};
    }
    client.menu.match_active = false;
    free(client.menu.open_token);
    client.menu.open_token = nullptr;
    if (client.menu.open) {
        gb_tray_menu_store_clear(&client.menu.store);
        client.menu.open = false;
        client.menu.loading = false;
        client.menu.has_layout = false;
        client.menu.layout_stale = false;
        client.menu.registration = 0;
        client.menu.owner_len = 0;
        client.menu.path_len = 0;
        client.menu.error = -GB_ECONNRESET;
        client.menu.changed = true;
    }
}

static void menu_on_item_removed(uint64_t id)
{
    if (client.menu.open && client.menu.registration == id)
        menu_close_internal(-GB_ESTALE, true, gb_module_monotonic());
}

static void menu_on_item_changed(uint64_t id)
{
    if (client.menu.open && client.menu.registration == id) {
        if (menu_check_authority(false, false, 0) != 0)
            menu_close_internal(-GB_ESTALE, true, gb_module_monotonic());
    }
}

static int menu_queue_get_layout(int32_t parent_id, uint32_t action_slot, uint64_t now,
                                 enum tray_menu_rpc_kind kind)
{
    /* Coalesce background layout fetches for the same parent if no action_slot */
    if (kind == MENU_RPC_GET_LAYOUT && action_slot == UINT32_MAX) {
        for (uint32_t i = 0; i < TRAY_MENU_MAX_RPCS; ++i) {
            if (client.menu.rpcs[i].kind == MENU_RPC_GET_LAYOUT &&
                client.menu.rpcs[i].session == client.menu.session &&
                (client.menu.rpcs[i].target_id == 0 || client.menu.rpcs[i].target_id == parent_id))
                return 0;
        }
    }
    uint32_t slot;
    int r = menu_alloc_rpc_slot(&slot);
    if (r)
        return r;
    uint32_t serial;
    r = gb_bus_calls_add(&client.calls, MENU_TAG | slot, tray_after(now, client.options.timeout),
                         &serial);
    if (r)
        return r;
    const struct gb_bus_message_spec spec = {.kind = 1,
                                             .flags = 2,
                                             .serial = serial,
                                             .path = menu_path_bytes(),
                                             .destination = menu_owner_bytes(),
                                             .interface =
                                                 GB_BYTES_LITERAL("com.canonical.dbusmenu"),
                                             .member = GB_BYTES_LITERAL("GetLayout")};
    const struct gb_bus_body body = {.kind = GB_BUS_BODY_MENU_GET_LAYOUT,
                                     .value.menu_layout = {parent_id, -1, {}}};
    struct gb_bus_message msg = {};
    r = gb_bus_message_encode(&spec, &body, client.options.message_bytes, &msg);
    if (r) {
        struct gb_bus_call disc;
        (void)gb_bus_calls_remove(&client.calls, client.connection, serial, &disc);
        return r;
    }
    client.menu.rpcs[slot] = (struct tray_menu_rpc){.message = msg,
                                                    .session = client.menu.session,
                                                    .serial = serial,
                                                    .action_slot = action_slot,
                                                    .target_id = parent_id,
                                                    .kind = kind};
    return 0;
}

static uint32_t menu_pending_root(enum tray_menu_rpc_kind kind)
{
    for (uint32_t i = 0; i < TRAY_MENU_MAX_RPCS; ++i) {
        const struct tray_menu_rpc *rpc = &client.menu.rpcs[i];
        if (rpc->kind == kind && !rpc->target_id && rpc->session == client.menu.session)
            return i;
    }
    return UINT32_MAX;
}

static int menu_queue_about_to_show(int32_t id, uint32_t action_slot, uint64_t now)
{
    uint32_t slot;
    int r = menu_alloc_rpc_slot(&slot);
    if (r)
        return r;
    uint32_t serial;
    r = gb_bus_calls_add(&client.calls, MENU_TAG | slot, tray_after(now, client.options.timeout),
                         &serial);
    if (r)
        return r;
    const struct gb_bus_message_spec spec = {.kind = 1,
                                             .flags = 2,
                                             .serial = serial,
                                             .path = menu_path_bytes(),
                                             .destination = menu_owner_bytes(),
                                             .interface =
                                                 GB_BYTES_LITERAL("com.canonical.dbusmenu"),
                                             .member = GB_BYTES_LITERAL("AboutToShow")};
    const struct gb_bus_body body = {.kind = GB_BUS_BODY_I32, .value.number = (uint32_t)id};
    struct gb_bus_message msg = {};
    r = gb_bus_message_encode(&spec, &body, client.options.message_bytes, &msg);
    if (r) {
        struct gb_bus_call disc;
        (void)gb_bus_calls_remove(&client.calls, client.connection, serial, &disc);
        return r;
    }
    client.menu.rpcs[slot] = (struct tray_menu_rpc){.message = msg,
                                                    .session = client.menu.session,
                                                    .serial = serial,
                                                    .action_slot = action_slot,
                                                    .target_id = id,
                                                    .kind = MENU_RPC_ABOUT_TO_SHOW};
    return 0;
}

static int menu_queue_event(int32_t id, struct gb_bytes event_id, uint32_t timestamp,
                            bool check_rev, uint32_t expected_rev, bool close_after,
                            uint32_t action_slot, uint64_t now)
{
    uint32_t slot;
    int r = menu_alloc_rpc_slot(&slot);
    if (r)
        return r;
    uint32_t serial;
    r = gb_bus_calls_add(&client.calls, MENU_TAG | slot, tray_after(now, client.options.timeout),
                         &serial);
    if (r)
        return r;
    const struct gb_bus_message_spec spec = {.kind = 1,
                                             .flags = 2,
                                             .serial = serial,
                                             .path = menu_path_bytes(),
                                             .destination = menu_owner_bytes(),
                                             .interface =
                                                 GB_BYTES_LITERAL("com.canonical.dbusmenu"),
                                             .member = GB_BYTES_LITERAL("Event")};
    const struct gb_bus_body body = {
        .kind = GB_BUS_BODY_MENU_EVENT,
        .value.menu_event = {.id = id, .event_id = event_id, .timestamp = timestamp}};
    struct gb_bus_message msg = {};
    r = gb_bus_message_encode(&spec, &body, client.options.message_bytes, &msg);
    if (r) {
        struct gb_bus_call disc;
        (void)gb_bus_calls_remove(&client.calls, client.connection, serial, &disc);
        return r;
    }
    client.menu.rpcs[slot] = (struct tray_menu_rpc){.message = msg,
                                                    .session = client.menu.session,
                                                    .serial = serial,
                                                    .action_slot = action_slot,
                                                    .expected_revision = expected_rev,
                                                    .target_id = id,
                                                    .kind = MENU_RPC_EVENT,
                                                    .check_revision = check_rev,
                                                    .close_after = close_after};
    return 0;
}

static int menu_queue_event_group(const struct gb_bus_menu_event *events, uint32_t count,
                                  bool check_rev, uint32_t expected_rev, bool close_after,
                                  uint32_t action_slot, uint64_t now)
{
    uint32_t slot;
    int r = menu_alloc_rpc_slot(&slot);
    if (r)
        return r;
    uint32_t serial;
    r = gb_bus_calls_add(&client.calls, MENU_TAG | slot, tray_after(now, client.options.timeout),
                         &serial);
    if (r)
        return r;
    const struct gb_bus_message_spec spec = {.kind = 1,
                                             .flags = 2,
                                             .serial = serial,
                                             .path = menu_path_bytes(),
                                             .destination = menu_owner_bytes(),
                                             .interface =
                                                 GB_BYTES_LITERAL("com.canonical.dbusmenu"),
                                             .member = GB_BYTES_LITERAL("EventGroup")};
    const struct gb_bus_body body = {.kind = GB_BUS_BODY_MENU_EVENT_GROUP,
                                     .value.menu_events = {events, count}};
    struct gb_bus_message msg = {};
    r = gb_bus_message_encode(&spec, &body, client.options.message_bytes, &msg);
    if (r) {
        struct gb_bus_call disc;
        (void)gb_bus_calls_remove(&client.calls, client.connection, serial, &disc);
        return r;
    }
    client.menu.rpcs[slot] = (struct tray_menu_rpc){.message = msg,
                                                    .session = client.menu.session,
                                                    .serial = serial,
                                                    .action_slot = action_slot,
                                                    .expected_revision = expected_rev,
                                                    .kind = MENU_RPC_EVENT_GROUP,
                                                    .check_revision = check_rev,
                                                    .close_after = close_after};
    return 0;
}

static int menu_queue_ids_rpc(enum tray_menu_rpc_kind kind, const int32_t *ids, uint32_t id_count,
                              uint32_t action_slot, uint64_t now)
{
    uint32_t slot;
    int r = menu_alloc_rpc_slot(&slot);
    if (r)
        return r;
    uint32_t serial;
    r = gb_bus_calls_add(&client.calls, MENU_TAG | slot, tray_after(now, client.options.timeout),
                         &serial);
    if (r)
        return r;
    const struct gb_bus_message_spec spec = {
        .kind = 1,
        .flags = 2,
        .serial = serial,
        .path = menu_path_bytes(),
        .destination = menu_owner_bytes(),
        .interface = GB_BYTES_LITERAL("com.canonical.dbusmenu"),
        .member = kind == MENU_RPC_ABOUT_TO_SHOW_GROUP ? GB_BYTES_LITERAL("AboutToShowGroup")
                                                       : GB_BYTES_LITERAL("GetGroupProperties")};
    const struct gb_bus_body body = {.kind = kind == MENU_RPC_ABOUT_TO_SHOW_GROUP
                                                 ? GB_BUS_BODY_MENU_IDS
                                                 : GB_BUS_BODY_MENU_GET_GROUP,
                                     .value.menu_group = {.ids = ids, .id_count = id_count}};
    struct gb_bus_message msg = {};
    r = gb_bus_message_encode(&spec, &body, client.options.message_bytes, &msg);
    if (r) {
        struct gb_bus_call disc;
        (void)gb_bus_calls_remove(&client.calls, client.connection, serial, &disc);
        return r;
    }
    client.menu.rpcs[slot] = (struct tray_menu_rpc){.message = msg,
                                                    .session = client.menu.session,
                                                    .serial = serial,
                                                    .action_slot = action_slot,
                                                    .kind = kind};
    return 0;
}

static int menu_set_match_rule(struct gb_bytes owner, struct gb_bytes path)
{
    static const char pfx[] = "type='signal',sender='";
    static const char mid[] = "',interface='com.canonical.dbusmenu',path='";
    static const char sfx[] = "'";
    size_t need =
        (sizeof(pfx) - 1) + owner.length + (sizeof(mid) - 1) + path.length + (sizeof(sfx) - 1);
    if (need > UINT32_MAX - 1)
        return -GB_EOVERFLOW;
    if (need + 1 > client.menu.match_rule_cap) {
        char *buf = realloc(client.menu.match_rule, need + 1);
        if (!buf)
            return -GB_ENOMEM;
        client.menu.match_rule = buf;
        client.menu.match_rule_cap = (uint32_t)(need + 1);
    }
    size_t off = 0;
    memcpy(client.menu.match_rule + off, pfx, sizeof(pfx) - 1);
    off += sizeof(pfx) - 1;
    memcpy(client.menu.match_rule + off, owner.data, owner.length);
    off += owner.length;
    memcpy(client.menu.match_rule + off, mid, sizeof(mid) - 1);
    off += sizeof(mid) - 1;
    memcpy(client.menu.match_rule + off, path.data, path.length);
    off += path.length;
    memcpy(client.menu.match_rule + off, sfx, sizeof(sfx));
    client.menu.match_rule_len = (uint32_t)need;
    return 0;
}

static int menu_action_reject(uint64_t operation, int status)
{
    uint32_t slot;
    if (!action_reserve(&slot)) {
        client.actions.slots[slot] = (struct tray_action_slot){.operation = operation};
        action_enqueue_done(slot, GB_ACTION_NOT_SENT, status);
        return 0;
    }
    const struct gb_action_result res = {GB_ACTION_NOT_SENT, status, 0};
    return gb_module_action_result(operation, &res);
}

static bool menu_closing_in_flight(void)
{
    for (uint32_t i = 0; i < TRAY_MENU_MAX_RPCS; ++i) {
        const struct tray_menu_rpc *rpc = &client.menu.rpcs[i];
        if (rpc->kind != MENU_RPC_NONE && rpc->session == client.menu.session && rpc->close_after)
            return true;
    }
    return false;
}

static int menu_action_admit(const struct gb_action *input, uint64_t operation, uint64_t now,
                             bool *handled)
{
    enum { ACT_OPEN, ACT_CLOSE, ACT_SUBMENU, ACT_CLICK, ACT_ATS_GROUP, ACT_GROUP_PROPS } kind;

    if (equal(input->name, "menu-open"))
        kind = ACT_OPEN;
    else if (equal(input->name, "menu-close"))
        kind = ACT_CLOSE;
    else if (equal(input->name, "menu-submenu"))
        kind = ACT_SUBMENU;
    else if (equal(input->name, "menu-click"))
        kind = ACT_CLICK;
    else if (equal(input->name, "menu-about-to-show-group"))
        kind = ACT_ATS_GROUP;
    else if (equal(input->name, "menu-group-props"))
        kind = ACT_GROUP_PROPS;
    else {
        *handled = false;
        return 0;
    }
    *handled = true;

    const struct gb_config *args = &input->arguments;
    struct gb_config_value table;
    if (gb_config_get(args, 0, &table) || table.kind != GB_CONFIG_TABLE)
        return menu_action_reject(operation, -GB_EINVAL);

    uint64_t registration = 0, revision = 0, timestamp = 0;
    int32_t item_id = 0;
    int32_t open_coords[2] = {0, 0};
    struct gb_bytes open_token_bytes = {};
    bool has_reg = false, has_id = false, has_rev = false, close_after = false;
    bool has_coords_or_token = false;
    int32_t group_ids[32];
    uint32_t group_count = 0;
    bool has_ids = false;

    for (uint32_t i = 0; i < table.children.count; ++i) {
        uint32_t cid = table.children.first + i;
        struct gb_config_value v;
        if (gb_config_get(args, cid, &v))
            return menu_action_reject(operation, -GB_EPROTO);
        if (equal(v.key, "registration")) {
            if (gb_config_u64(args, cid, &registration) || !registration)
                return menu_action_reject(operation, -GB_EINVAL);
            has_reg = true;
        } else if (equal(v.key, "id")) {
            int r = action_integer(&v, &item_id);
            if (r)
                return menu_action_reject(operation, r);
            has_id = true;
        } else if (equal(v.key, "revision")) {
            if (gb_config_u64(args, cid, &revision) || revision > UINT32_MAX)
                return menu_action_reject(operation, -GB_ERANGE);
            has_rev = true;
        } else if (equal(v.key, "timestamp")) {
            if (gb_config_u64(args, cid, &timestamp) || timestamp > UINT32_MAX)
                return menu_action_reject(operation, -GB_ERANGE);
        } else if (equal(v.key, "close")) {
            if (v.kind != GB_CONFIG_BOOL || v.bits > 1)
                return menu_action_reject(operation, -GB_EINVAL);
            close_after = v.bits != 0;
        } else if (kind == ACT_OPEN && (equal(v.key, "x") || equal(v.key, "y"))) {
            unsigned axis = v.key.data[0] == 'y';
            int r = action_integer(&v, &open_coords[axis]);
            if (r)
                return menu_action_reject(operation, r);
            has_coords_or_token = true;
        } else if (kind == ACT_OPEN && equal(v.key, "token")) {
            if (v.kind != GB_CONFIG_STRING ||
                (v.text.length && memchr(v.text.data, 0, v.text.length)))
                return menu_action_reject(operation, -GB_EINVAL);
            open_token_bytes = v.text;
            has_coords_or_token = true;
        } else if ((kind == ACT_ATS_GROUP || kind == ACT_GROUP_PROPS) && equal(v.key, "ids")) {
            if (v.kind != GB_CONFIG_ARRAY || v.children.count > 32)
                return menu_action_reject(operation, -GB_EINVAL);
            for (uint32_t k = 0; k < v.children.count; ++k) {
                struct gb_config_value elem;
                if (gb_config_get(args, v.children.first + k, &elem))
                    return menu_action_reject(operation, -GB_EPROTO);
                int r = action_integer(&elem, &group_ids[group_count++]);
                if (r)
                    return menu_action_reject(operation, r);
            }
            has_ids = true;
        } else {
            return menu_action_reject(operation, -GB_EINVAL);
        }
    }
    (void)has_coords_or_token;

    if (kind == ACT_CLOSE) {
        if (has_id || has_rev || close_after)
            return menu_action_reject(operation, -GB_EINVAL);
        /* Idempotent close: if already closed, another item's menu is active, or an
         * active RPC in this session (e.g. menu-click with close=true or an earlier
         * menu-close) is already sending closed(0) and retiring the session on reply,
         * complete cleanly with GB_ACTION_SUCCEEDED without queueing a duplicate RPC. */
        if (!client.menu.open || (has_reg && client.menu.registration != registration) ||
            menu_closing_in_flight()) {
            uint32_t aslot;
            if (!action_reserve(&aslot)) {
                client.actions.slots[aslot] = (struct tray_action_slot){.operation = operation};
                action_enqueue_done(aslot, GB_ACTION_SUCCEEDED, 0);
                return 0;
            }
            const struct gb_action_result ok = {GB_ACTION_SUCCEEDED, 0, 0};
            return gb_module_action_result(operation, &ok);
        }
        uint32_t aslot;
        int r = action_reserve(&aslot);
        if (r)
            return menu_action_reject(operation, r);
        client.actions.slots[aslot] = (struct tray_action_slot){.operation = operation};
        if (client.menu.open && menu_check_authority(false, false, 0) == 0) {
            /* Best-effort Event(0, "closed") before retiring active menu session */
            r = menu_queue_event(0, GB_BYTES_LITERAL("closed"), (uint32_t)timestamp, false, 0, true,
                                 aslot, now);
            if (!r)
                return 0;
        }
        menu_close_internal(0, true, now);
        action_enqueue_done(aslot, GB_ACTION_SUCCEEDED, 0);
        return 0;
    }

    if (!has_reg)
        return menu_action_reject(operation, -GB_EINVAL);

    if (kind == ACT_OPEN) {
        if (has_id || has_rev || close_after)
            return menu_action_reject(operation, -GB_EINVAL);
        struct gb_tray_item_view item;
        int r = action_target(registration, &item);
        if (r)
            return menu_action_reject(operation, r);
        if (!item.owner.length || item.owner.length > UINT8_MAX)
            return menu_action_reject(operation, -GB_EPROTO);

        struct tray_token *tok = nullptr;
        r = action_alloc_token(open_token_bytes, &tok);
        if (r)
            return menu_action_reject(operation, r);

        uint32_t aslot;
        r = action_reserve(&aslot);
        if (r) {
            free(tok);
            return menu_action_reject(operation, r);
        }

        const struct gb_tray_item *qi = property_find(registration);
        struct gb_bytes mpath = {};
        if (!item_has_valid_menu(qi) || !menu_item_current_path(registration, &mpath)) {
            if (client.menu.open)
                menu_close_internal(0, true, now);
            else {
                client.menu.error = 0;
                if (!client.menu.ever_published)
                    client.menu.changed = true;
            }
            struct tray_action_request q = {
                .registration = registration,
                .token = tok,
                .coords = {open_coords[0], open_coords[1]},
            };
            r = action_submit_prepared_slot(aslot, operation, q, TRAY_CONTEXT, now);
            if (r) {
                free(tok);
                action_free(aslot);
                return menu_action_reject(operation, r);
            }
            return 0;
        }

        if (client.menu.open)
            menu_close_internal(-GB_ECANCELED, true, now);

        if (mpath.length + 1 > client.menu.path_cap) {
            char *nb = realloc(client.menu.path, mpath.length + 1);
            if (!nb) {
                free(tok);
                action_free(aslot);
                return menu_action_reject(operation, -GB_ENOMEM);
            }
            client.menu.path = nb;
            client.menu.path_cap = mpath.length + 1;
        }
        memcpy(client.menu.path, mpath.data, mpath.length);
        client.menu.path[mpath.length] = '\0';
        client.menu.path_len = mpath.length;
        memcpy(client.menu.owner, item.owner.data, item.owner.length);
        client.menu.owner_len = (uint8_t)item.owner.length;

        r = menu_set_match_rule(item.owner, mpath);
        if (r) {
            free(tok);
            action_free(aslot);
            return menu_action_reject(operation, r);
        }

        client.menu.session = ++client.menu.next_session;
        client.menu.registration = registration;
        client.menu.connection = client.connection;
        client.menu.watcher_authority = client.service.active ? UINT64_MAX : client.host.authority;
        client.menu.open_token = tok;
        client.menu.open_coords[0] = open_coords[0];
        client.menu.open_coords[1] = open_coords[1];
        client.menu.open_timestamp = (uint32_t)timestamp;
        client.menu.open = true;
        client.menu.loading = true;
        client.menu.has_layout = false;
        client.menu.layout_stale = false;
        client.menu.error = 0;
        client.menu.changed = true;
        client.menu.store.budget = client.options.menu_bytes;

        client.actions.slots[aslot] = (struct tray_action_slot){.operation = operation};
        (void)menu_queue_match(true, now);
        r = menu_queue_about_to_show(0, aslot, now);
        if (r) {
            menu_close_internal(r, true, now);
            action_free(aslot);
            return menu_action_reject(operation, r);
        }
        /* A fresh root is always needed on opening. Overlap its read with the
         * notification. Only an unchanged, confirmed root can use this reply. */
        (void)menu_queue_get_layout(0, UINT32_MAX, now, MENU_RPC_OPEN_LAYOUT);
        return 0;
    }

    if (!client.menu.open || client.menu.registration != registration)
        return menu_action_reject(operation, -GB_ESTALE);

    if (kind == ACT_ATS_GROUP || kind == ACT_GROUP_PROPS) {
        if (!has_ids || has_id || close_after)
            return menu_action_reject(operation, -GB_EINVAL);
        int r = menu_check_authority(true, has_rev, (uint32_t)revision);
        if (r)
            return menu_action_reject(operation, r);
        uint32_t aslot;
        r = action_reserve(&aslot);
        if (r)
            return menu_action_reject(operation, r);
        client.actions.slots[aslot] = (struct tray_action_slot){.operation = operation};
        r = menu_queue_ids_rpc(kind == ACT_ATS_GROUP ? MENU_RPC_ABOUT_TO_SHOW_GROUP
                                                     : MENU_RPC_GET_GROUP_PROPS,
                               group_ids, group_count, aslot, now);
        if (r) {
            action_free(aslot);
            return menu_action_reject(operation, r);
        }
        return 0;
    }

    if (!has_id || item_id <= 0)
        return menu_action_reject(operation, -GB_EINVAL);

    if (kind == ACT_SUBMENU) {
        int r = menu_check_authority(true, has_rev, (uint32_t)revision);
        if (r)
            return menu_action_reject(operation, r);
        struct gb_tray_menu_item_view iv;
        if (!gb_tray_menu_store_find(&client.menu.store, item_id, &iv))
            return menu_action_reject(operation, -GB_ENOENT);
        if (!iv.has_submenu || !iv.effective_enabled)
            return menu_action_reject(operation, -GB_EPERM);
        uint32_t aslot;
        r = action_reserve(&aslot);
        if (r)
            return menu_action_reject(operation, r);
        client.actions.slots[aslot] = (struct tray_action_slot){.operation = operation};
        (void)gb_tray_menu_store_set_expanded(&client.menu.store, item_id, true);
        menu_sync_icons();
        client.menu.changed = true;
        r = menu_queue_about_to_show(item_id, aslot, now);
        if (r) {
            action_free(aslot);
            return menu_action_reject(operation, r);
        }
        (void)menu_queue_event(item_id, GB_BYTES_LITERAL("opened"), (uint32_t)timestamp, false, 0,
                               false, UINT32_MAX, now);
        return 0;
    }

    /* ACT_CLICK: requires explicit revision binding to active layout */
    if (!has_rev)
        return menu_action_reject(operation, -GB_EINVAL);
    int r = menu_check_authority(true, true, (uint32_t)revision);
    if (r)
        return menu_action_reject(operation, r);
    struct gb_tray_menu_item_view iv;
    if (!gb_tray_menu_store_find(&client.menu.store, item_id, &iv))
        return menu_action_reject(operation, -GB_ENOENT);
    if (iv.is_separator || !iv.effective_enabled)
        return menu_action_reject(operation, -GB_EPERM);

    uint32_t aslot;
    r = action_reserve(&aslot);
    if (r)
        return menu_action_reject(operation, r);
    client.actions.slots[aslot] = (struct tray_action_slot){.operation = operation};

    if (iv.has_submenu) {
        bool next_exp = !iv.expanded;
        (void)gb_tray_menu_store_set_expanded(&client.menu.store, item_id, next_exp);
        if (next_exp)
            menu_sync_icons();
        client.menu.changed = true;
        if (next_exp) {
            r = menu_queue_about_to_show(item_id, aslot, now);
            if (!r)
                (void)menu_queue_event(item_id, GB_BYTES_LITERAL("opened"), (uint32_t)timestamp,
                                       false, 0, false, UINT32_MAX, now);
        } else {
            r = menu_queue_event(item_id, GB_BYTES_LITERAL("closed"), (uint32_t)timestamp, false, 0,
                                 false, aslot, now);
        }
        if (r) {
            action_free(aslot);
            return menu_action_reject(operation, r);
        }
        return 0;
    }

    if (close_after) {
        const struct gb_bus_menu_event evs[2] = {
            {.id = item_id,
             .event_id = GB_BYTES_LITERAL("clicked"),
             .timestamp = (uint32_t)timestamp},
            {.id = 0, .event_id = GB_BYTES_LITERAL("closed"), .timestamp = (uint32_t)timestamp}};
        r = menu_queue_event_group(evs, 2, true, (uint32_t)revision, true, aslot, now);
    } else {
        r = menu_queue_event(item_id, GB_BYTES_LITERAL("clicked"), (uint32_t)timestamp, true,
                             (uint32_t)revision, false, aslot, now);
    }
    if (r) {
        action_free(aslot);
        return menu_action_reject(operation, r);
    }
    return 0;
}

static int menu_offer(const struct gb_bus_call *call)
{
    uint64_t slot = call->tag & ~MENU_TAG;
    if (slot >= TRAY_MENU_MAX_RPCS)
        return -GB_EPROTO;
    struct tray_menu_rpc *rpc = &client.menu.rpcs[slot];
    if (rpc->kind == MENU_RPC_NONE || rpc->serial != call->serial)
        return -GB_EPROTO;

    if (rpc->kind != MENU_RPC_ADD_MATCH && rpc->kind != MENU_RPC_REMOVE_MATCH) {
        bool need_layout = rpc->check_revision;
        int auth =
            rpc->session != client.menu.session
                ? -GB_ESTALE
                : menu_check_authority(need_layout, rpc->check_revision, rpc->expected_revision);
        if (auth) {
            bool close_after = rpc->close_after;
            uint64_t ses = rpc->session;
            menu_release_rpc_slot((uint32_t)slot, true, GB_ACTION_NOT_SENT, auth);
            if (client.menu.open && ((close_after && client.menu.session == ses) ||
                                     menu_check_authority(false, false, 0) != 0))
                menu_close_internal(close_after ? 0 : -GB_ESTALE, true, gb_module_monotonic());
            return 1;
        }
    }

    int r = gb_bus_transport_offer(&client.bus,
                                   (struct gb_bytes){rpc->message.data, rpc->message.length}, 1);
    if (r)
        return r;
    r = gb_bus_calls_offered(&client.calls, client.connection, call->serial);
    gb_bus_message_release(&rpc->message);
    return r;
}

static int menu_timeout(const struct gb_bus_call *call, uint64_t now)
{
    uint64_t slot = call->tag & ~MENU_TAG;
    if (slot >= TRAY_MENU_MAX_RPCS)
        return -GB_EPROTO;
    struct tray_menu_rpc *rpc = &client.menu.rpcs[slot];
    enum tray_menu_rpc_kind k = rpc->kind;
    bool opening_root = k == MENU_RPC_ABOUT_TO_SHOW && !rpc->target_id && !client.menu.has_layout;
    bool reading =
        k == MENU_RPC_GET_LAYOUT || (k == MENU_RPC_OPEN_LAYOUT && rpc->action_slot != UINT32_MAX);
    bool close_after = rpc->close_after;
    uint64_t ses = rpc->session;
    menu_release_rpc_slot((uint32_t)slot, true,
                          call->offered ? GB_ACTION_UNKNOWN : GB_ACTION_NOT_SENT, -GB_ETIMEDOUT);
    if ((close_after || opening_root) && client.menu.open && client.menu.session == ses) {
        menu_close_internal(-GB_ETIMEDOUT, true, now);
    } else if (reading && client.menu.open && client.menu.session == ses) {
        client.menu.loading = false;
        client.menu.error = -GB_ETIMEDOUT;
        client.menu.changed = true;
    }
    return 0;
}

static int menu_reply(const struct gb_bus_packet *p, const struct gb_bus_header *h,
                      const struct gb_bus_call *call)
{
    uint64_t slot = call->tag & ~MENU_TAG;
    if (slot >= TRAY_MENU_MAX_RPCS)
        return -GB_EPROTO;
    if (!same(span(p, h->destination), unique()))
        return 0;
    struct tray_menu_rpc *rpc = &client.menu.rpcs[slot];
    if (rpc->kind == MENU_RPC_NONE || rpc->serial != h->reply)
        return 0;

    struct gb_bytes sender = span(p, h->sender);
    if (rpc->kind == MENU_RPC_OPEN_LAYOUT && rpc->action_slot == UINT32_MAX) {
        /* A reply preceding AboutToShow cannot publish a layout or trigger
         * the native-menu fallback. The notification will issue a fresh read. */
        if (same(sender, menu_owner_bytes()) ||
            (p->kind == 3 && equal(sender, "org.freedesktop.DBus")))
            menu_release_rpc_slot((uint32_t)slot, true, GB_ACTION_SUCCEEDED, 0);
        return 0;
    }
    if (rpc->kind == MENU_RPC_ADD_MATCH || rpc->kind == MENU_RPC_REMOVE_MATCH) {
        if (!equal(sender, "org.freedesktop.DBus"))
            return 0;
        struct gb_bus_body_view body = {};
        int r = p->kind == 3 ? 0 : gb_bus_body_read(p, h, GB_BUS_BODY_EMPTY, 0, &body);
        if (r)
            return r;
        menu_release_rpc_slot((uint32_t)slot, true, GB_ACTION_SUCCEEDED, 0);
        return 0;
    }

    if (p->kind == 3 && equal(sender, "org.freedesktop.DBus")) {
        struct gb_bytes err = span(p, h->error);
        int code = (equal(err, "org.freedesktop.DBus.Error.ServiceUnknown") ||
                    equal(err, "org.freedesktop.DBus.Error.NameHasNoOwner"))
                       ? -GB_ENOENT
                   : equal(err, "org.freedesktop.DBus.Error.AccessDenied") ? -GB_EACCES
                                                                           : -GB_EIO;
        enum gb_action_outcome out =
            (code == -GB_ENOENT || code == -GB_EACCES) ? GB_ACTION_NOT_EXECUTED : GB_ACTION_UNKNOWN;
        uint64_t ses = rpc->session;
        menu_release_rpc_slot((uint32_t)slot, true, out, code);
        if (client.menu.open && client.menu.session == ses)
            menu_close_internal(code, true, gb_module_monotonic());
        return 0;
    }

    /* A retired session can no longer publish or transfer action ownership. */
    if (!client.menu.open || rpc->session != client.menu.session) {
        menu_release_rpc_slot((uint32_t)slot, true, GB_ACTION_UNKNOWN, -GB_ESTALE);
        return 0;
    }
    if (!same(sender, menu_owner_bytes()))
        return 0;
    if (menu_check_authority(false, false, 0) != 0) {
        menu_release_rpc_slot((uint32_t)slot, true, GB_ACTION_UNKNOWN, -GB_ESTALE);
        menu_close_internal(-GB_ESTALE, true, gb_module_monotonic());
        return 0;
    }

    uint64_t now = gb_module_monotonic();
    enum tray_menu_rpc_kind kind =
        rpc->kind == MENU_RPC_OPEN_LAYOUT ? MENU_RPC_GET_LAYOUT : rpc->kind;
    int32_t target_id = rpc->target_id;
    uint32_t action_slot = rpc->action_slot;
    bool close_after = rpc->close_after;
    rpc->action_slot = UINT32_MAX;
    menu_release_rpc_slot((uint32_t)slot, true, GB_ACTION_SUCCEEDED, 0);

    if (kind == MENU_RPC_ABOUT_TO_SHOW) {
        bool need_update = false;
        if (p->kind == 2) {
            struct gb_bus_body_view body = {};
            int r = gb_bus_body_read(p, h, GB_BUS_BODY_BOOL, 0, &body);
            if (r) {
                if (action_slot != UINT32_MAX)
                    action_enqueue_done(action_slot, GB_ACTION_UNKNOWN, r);
                return r;
            }
            need_update = body.number != 0;
        }
        if (!target_id && !client.menu.has_layout) {
            uint32_t layout = menu_pending_root(MENU_RPC_OPEN_LAYOUT);
            if (layout != UINT32_MAX) {
                if (p->kind == 2 && !need_update && action_slot != UINT32_MAX) {
                    client.menu.rpcs[layout].action_slot = action_slot;
                    return 0;
                }
                menu_release_rpc_slot(layout, true, GB_ACTION_NOT_SENT, -GB_ECANCELED);
            }
        }
        if ((target_id == 0 && !client.menu.has_layout) || need_update || target_id > 0) {
            int r = menu_queue_get_layout(target_id, action_slot, now, MENU_RPC_GET_LAYOUT);
            if (r) {
                if (target_id == 0 && !client.menu.has_layout)
                    menu_close_internal(r, true, now);
                if (action_slot != UINT32_MAX)
                    action_enqueue_done(action_slot, GB_ACTION_FAILED, r);
            }
            return 0;
        }
        if (action_slot != UINT32_MAX)
            action_enqueue_done(action_slot, GB_ACTION_SUCCEEDED, 0);
        return 0;
    }

    if (kind == MENU_RPC_GET_LAYOUT) {
        if (p->kind == 3) {
            struct gb_bytes err = span(p, h->error);
            bool unsupported = equal(err, "org.freedesktop.DBus.Error.UnknownObject") ||
                               equal(err, "org.freedesktop.DBus.Error.UnknownInterface") ||
                               equal(err, "org.freedesktop.DBus.Error.UnknownMethod");
            if (target_id == 0 && !client.menu.has_layout && unsupported) {
                uint64_t reg = client.menu.registration;
                int32_t cx = client.menu.open_coords[0], cy = client.menu.open_coords[1];
                struct tray_token *tok = client.menu.open_token;
                client.menu.open_token = nullptr;
                struct gb_tray_item *qi = property_find(reg);
                if (qi) {
                    qi->menu_unsupported = true;
                    client.properties_changed = true;
                }
                menu_close_internal(0, true, now);
                if (action_slot != UINT32_MAX) {
                    struct tray_action_request q = {
                        .registration = reg, .token = tok, .coords = {cx, cy}};
                    int cr = action_submit_prepared_slot(
                        action_slot, client.actions.slots[action_slot].operation, q, TRAY_CONTEXT,
                        now);
                    if (cr) {
                        free(tok);
                        action_enqueue_done(action_slot, GB_ACTION_FAILED, cr);
                    }
                } else {
                    free(tok);
                }
                return 0;
            }
            client.menu.loading = false;
            client.menu.error = -GB_EIO;
            client.menu.changed = true;
            if (action_slot != UINT32_MAX)
                action_enqueue_done(action_slot, GB_ACTION_FAILED, -GB_EIO);
            return 0;
        }
        bool first_open = !client.menu.has_layout && target_id == 0;
        uint32_t open_ts = client.menu.open_timestamp;
        struct gb_bus_menu_view view = {};
        int r = gb_bus_menu_read(p, h, GB_BUS_MENU_LAYOUT, client.options.decode_bytes, &view);
        if (!r) {
            r = gb_tray_menu_store_apply_layout(&client.menu.store, target_id, p->bytes.data,
                                                &view);
            if (r >= 0)
                r = 0;
        }
        gb_bus_menu_release(&view);
        if (r) {
            client.menu.loading = false;
            client.menu.error = r;
            client.menu.changed = true;
            if (action_slot != UINT32_MAX)
                action_enqueue_done(action_slot, GB_ACTION_FAILED, r);
            return r == -GB_EPROTO ? r : 0;
        }
        free(client.menu.open_token);
        client.menu.open_token = nullptr;
        client.menu.loading = false;
        client.menu.has_layout = true;
        client.menu.layout_stale = false;
        client.menu.error = 0;
        menu_sync_icons();
        client.menu.changed = true;
        if (first_open)
            (void)menu_queue_event(0, GB_BYTES_LITERAL("opened"), open_ts, false, 0, false,
                                   UINT32_MAX, now);
        if (action_slot != UINT32_MAX)
            action_enqueue_done(action_slot, GB_ACTION_SUCCEEDED, 0);
        return 0;
    }

    if (kind == MENU_RPC_ABOUT_TO_SHOW_GROUP) {
        if (p->kind == 3) {
            if (action_slot != UINT32_MAX)
                action_enqueue_done(action_slot, GB_ACTION_FAILED, -GB_EIO);
            return 0;
        }
        struct gb_bus_menu_view view = {};
        int r = gb_bus_menu_read(p, h, GB_BUS_MENU_ABOUT_TO_SHOW_GROUP, client.options.decode_bytes,
                                 &view);
        if (!r && view.id_count) {
            if (view.id_count > 1)
                (void)menu_queue_get_layout(0, UINT32_MAX, now, MENU_RPC_GET_LAYOUT);
            else if (view.ids[0] >= 0)
                (void)menu_queue_get_layout(view.ids[0], UINT32_MAX, now, MENU_RPC_GET_LAYOUT);
        }
        gb_bus_menu_release(&view);
        if (action_slot != UINT32_MAX)
            action_enqueue_done(action_slot, r ? GB_ACTION_UNKNOWN : GB_ACTION_SUCCEEDED, r);
        return r == -GB_EPROTO ? r : 0;
    }

    if (kind == MENU_RPC_GET_GROUP_PROPS) {
        if (p->kind == 3) {
            if (action_slot != UINT32_MAX)
                action_enqueue_done(action_slot, GB_ACTION_FAILED, -GB_EIO);
            return 0;
        }
        struct gb_bus_menu_view view = {};
        int r = gb_bus_menu_read(p, h, GB_BUS_MENU_GROUP_PROPERTIES, client.options.decode_bytes,
                                 &view);
        bool icons_dirty = false;
        if (!r) {
            int ur = gb_tray_menu_store_update_props(&client.menu.store, p->bytes.data, &view,
                                                     &icons_dirty);
            if (ur < 0)
                r = ur;
            else if (ur > 0)
                client.menu.changed = true;
        }
        gb_bus_menu_release(&view);
        if (!r && icons_dirty)
            menu_sync_icons();
        if (action_slot != UINT32_MAX)
            action_enqueue_done(action_slot, r ? GB_ACTION_FAILED : GB_ACTION_SUCCEEDED, r);
        return r == -GB_EPROTO ? r : 0;
    }

    /* MENU_RPC_EVENT / MENU_RPC_EVENT_GROUP */
    if (p->kind == 3) {
        if (action_slot != UINT32_MAX)
            action_enqueue_done(action_slot, GB_ACTION_FAILED, -GB_EIO);
        if (close_after)
            menu_close_internal(0, true, now);
        return 0;
    }
    if (kind == MENU_RPC_EVENT_GROUP) {
        struct gb_bus_menu_view view = {};
        int r = gb_bus_menu_read(p, h, GB_BUS_MENU_ABOUT_TO_SHOW_GROUP, client.options.decode_bytes,
                                 &view);
        int status = (!r && view.id_count) ? -GB_ENOENT : r;
        gb_bus_menu_release(&view);
        if (action_slot != UINT32_MAX)
            action_enqueue_done(action_slot,
                                r             ? GB_ACTION_UNKNOWN
                                : status != 0 ? GB_ACTION_FAILED
                                              : GB_ACTION_SUCCEEDED,
                                status);
        if (close_after)
            menu_close_internal(r, true, now);
        return r == -GB_EPROTO ? r : 0;
    }
    struct gb_bus_body_view body = {};
    int r = gb_bus_body_read(p, h, GB_BUS_BODY_EMPTY, 0, &body);
    if (action_slot != UINT32_MAX)
        action_enqueue_done(action_slot, r ? GB_ACTION_UNKNOWN : GB_ACTION_SUCCEEDED, r);
    if (close_after)
        menu_close_internal(r, true, now);
    return r;
}

static int menu_signal(const struct gb_bus_packet *p, const struct gb_bus_header *h)
{
    if (!equal(span(p, h->interface), "com.canonical.dbusmenu"))
        return 0;
    if (!client.menu.open || (h->destination.length && !same(span(p, h->destination), unique())) ||
        !same(span(p, h->sender), menu_owner_bytes()) || !same(span(p, h->path), menu_path_bytes()))
        return 0;
    if (menu_check_authority(false, false, 0) != 0) {
        menu_close_internal(-GB_ESTALE, true, gb_module_monotonic());
        return 0;
    }

    struct gb_bytes member = span(p, h->member);
    bool properties = equal(member, "ItemsPropertiesUpdated"),
         layout = equal(member, "LayoutUpdated");
    if (!client.menu.has_layout && (properties || layout)) {
        uint32_t probe = menu_pending_root(MENU_RPC_OPEN_LAYOUT);
        if (probe != UINT32_MAX) {
            uint32_t opening = client.menu.rpcs[probe].action_slot;
            client.menu.rpcs[probe].action_slot = UINT32_MAX;
            menu_release_rpc_slot(probe, true, GB_ACTION_NOT_SENT, -GB_ECANCELED);
            if (opening != UINT32_MAX) {
                uint64_t now = gb_module_monotonic();
                int r = menu_queue_get_layout(0, opening, now, MENU_RPC_GET_LAYOUT);
                if (r) {
                    menu_close_internal(r, true, now);
                    action_enqueue_done(opening, GB_ACTION_FAILED, r);
                }
                return 0;
            }
        }
        if (menu_pending_root(MENU_RPC_ABOUT_TO_SHOW) != UINT32_MAX)
            return 0; /* The authoritative root read will follow this change. */
    }
    if (properties) {
        struct gb_bus_menu_view view = {};
        int r = gb_bus_menu_read(p, h, GB_BUS_MENU_PROPERTIES_UPDATED, client.options.decode_bytes,
                                 &view);
        if (r)
            return r == -GB_ENOMEM || r == -GB_ENOSPC ? 0 : r;
        bool icons_dirty = false;
        int ur =
            gb_tray_menu_store_update_props(&client.menu.store, p->bytes.data, &view, &icons_dirty);
        gb_bus_menu_release(&view);
        if (ur < 0) {
            client.menu.error = ur;
            client.menu.changed = true;
            return 0;
        }
        if (icons_dirty)
            menu_sync_icons();
        if (ur > 0)
            client.menu.changed = true;
        return 0;
    }

    if (layout) {
        struct gb_bus_menu_view view = {};
        int r = gb_bus_menu_read(p, h, GB_BUS_MENU_LAYOUT_UPDATED, 0, &view);
        if (r)
            return r;
        if (!client.menu.has_layout || view.revision != client.menu.store.revision)
            client.menu.layout_stale = true;
        int32_t target = (client.menu.has_layout && view.item_id > 0) ? view.item_id : 0;
        (void)menu_queue_get_layout(target, UINT32_MAX, gb_module_monotonic(), MENU_RPC_GET_LAYOUT);
        client.menu.changed = true;
        return 0;
    }

    if (equal(span(p, h->member), "ItemActivationRequested")) {
        struct gb_bus_menu_view view = {};
        int r = gb_bus_menu_read(p, h, GB_BUS_MENU_ACTIVATION_REQUESTED, 0, &view);
        if (r)
            return r;
        client.menu.activation_id = view.item_id;
        client.menu.activation_timestamp = view.timestamp;
        client.menu.changed = true;
        return 0;
    }

    return 0;
}

static int publish_menu_header(void)
{
    struct gb_module_mark mark = gb_module_mark();
    const struct gb_column_spec fields[] = {
        {GB_BYTES_LITERAL("registration"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("owner"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("path"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("revision"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("open"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("loading"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("item_count"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("repaired"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("activation_id"), {}, GB_VALUE_F64, false},
        {GB_BYTES_LITERAL("activation_timestamp"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("error"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("ready"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("has_icons"), {}, GB_VALUE_BOOL, false}};
    enum { COLUMNS = sizeof(fields) / sizeof(*fields) };
    struct gb_bytes own = client.menu.open ? menu_owner_bytes() : (struct gb_bytes){};
    struct gb_bytes pth = client.menu.open ? menu_path_bytes() : (struct gb_bytes){};
    bool ready = client.menu.open && client.menu.has_layout && !client.menu.loading;
    bool has_icons =
        client.menu.open && client.menu.has_layout && client.menu.store.published_has_icons;
    uint32_t text_bytes = own.length + pth.length, size = 0;
    int r = gb_model_size(fields, COLUMNS, 1, text_bytes, &size);
    if (!r)
        r = publication_space(publication_bytes(size, GB_BYTES_LITERAL("menu")));
    if (r)
        return r;
    uint8_t *bytes = nullptr;
    r = gb_module_model(GB_BYTES_LITERAL("menu"), size, &bytes);
    struct gb_model_writer writer;
    struct gb_write_column columns[COLUMNS];
    if (!r)
        r = gb_model_write_begin(&writer, bytes, size, fields, columns, COLUMNS, 1, text_bytes,
                                 gb_module_monotonic(), client.epoch);
    if (!r)
        r = gb_model_write_id(&writer, 0, 0);
    if (!r)
        r = gb_model_write_u64(&writer, 0, 0, client.menu.open ? client.menu.registration : 0);
    if (!r)
        r = gb_model_write_text(&writer, 0, 1, own);
    if (!r)
        r = gb_model_write_text(&writer, 0, 2, pth);
    if (!r)
        r = gb_model_write_u64(
            &writer, 0, 3,
            client.menu.open && client.menu.has_layout ? client.menu.store.revision : 0);
    if (!r)
        r = gb_model_write_bool(&writer, 0, 4, client.menu.open);
    if (!r)
        r = gb_model_write_bool(&writer, 0, 5, client.menu.open && client.menu.loading);
    if (!r)
        r = gb_model_write_u64(
            &writer, 0, 6,
            client.menu.open && client.menu.has_layout ? client.menu.store.published_count : 0);
    if (!r)
        r = gb_model_write_u64(&writer, 0, 7, client.menu.open ? client.menu.store.repaired : 0);
    if (!r)
        r = gb_model_write_f64(&writer, 0, 8, (double)client.menu.activation_id);
    if (!r)
        r = gb_model_write_u64(&writer, 0, 9, client.menu.activation_timestamp);
    if (!r)
        r = gb_model_write_u64(&writer, 0, 10, (uint64_t)-(int64_t)client.menu.error);
    if (!r)
        r = gb_model_write_bool(&writer, 0, 11, ready);
    if (!r)
        r = gb_model_write_bool(&writer, 0, 12, has_icons);
    if (r)
        gb_module_rollback(mark);
    return r;
}

static int publish_menu_items(void)
{
    struct gb_module_mark mark = gb_module_mark();
    const struct gb_column_spec fields[] = {
        {GB_BYTES_LITERAL("id"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("parent_id"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("depth"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("label"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("raw_label"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("mnemonic"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("shortcut"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("enabled"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("visible"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("is_separator"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("has_submenu"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("toggle_type"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("toggle_state"), {}, GB_VALUE_F64, false},
        {GB_BYTES_LITERAL("disposition"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("icon_name"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("icon"), {}, GB_VALUE_IMAGE, true},
        {GB_BYTES_LITERAL("revision"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("expanded"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("closes_menu"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("display_label"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("interactive"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("disabled_item"), {}, GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("submenu_arrow"), {}, GB_VALUE_TEXT, false}};
    enum { COLUMNS = sizeof(fields) / sizeof(*fields) };

    uint32_t rows =
        client.menu.open && client.menu.has_layout ? client.menu.store.published_count : 0;
    uint64_t text64 = rows ? client.menu.store.published_text_bytes : 0;
    if (text64 > UINT32_MAX)
        return -GB_EOVERFLOW;

    struct tray_icons *icons = &client.icons;
    const struct gb_model_image_group group = {icons->grant.capability, icons->handles,
                                               icons->count};
    uint32_t groups = icons->count != 0;
    uint32_t size = 0;
    int r = gb_model_size_images(fields, COLUMNS, rows, (uint32_t)text64, &group, groups, &size);
    if (!r)
        r = publication_space(publication_bytes(size, GB_BYTES_LITERAL("menu_items")));
    if (r)
        return r;
    uint8_t *bytes = nullptr;
    r = gb_module_model(GB_BYTES_LITERAL("menu_items"), size, &bytes);
    struct gb_model_writer writer;
    struct gb_write_column columns[COLUMNS];
    if (!r)
        r = gb_model_write_begin_images(&writer, bytes, size, fields, columns, COLUMNS, rows,
                                        (uint32_t)text64, &group, groups, gb_module_monotonic(),
                                        client.epoch);

    uint64_t rev = client.menu.store.revision;
    struct gb_tray_menu_cursor cur = {};
    gb_tray_menu_cursor_begin(&client.menu.store, &cur);
    uint8_t stack_disp[560];
    uint32_t row = 0;
    struct gb_tray_menu_item_view iv;
    while (!r && gb_tray_menu_cursor_next(&client.menu.store, &cur, &iv)) {
        if (!iv.publish_visible)
            continue;
        if (row >= rows) {
            r = -GB_EPROTO;
            break;
        }
        /* Strictly increasing stable row ID within session */
        uint64_t row_id = ((client.menu.session & UINT32_MAX) << 32) | (uint64_t)(row + 1u);
        r = gb_model_write_id(&writer, row, row_id);
        if (!r)
            r = gb_model_write_u64(&writer, row, 0, (uint64_t)(uint32_t)iv.id);
        if (!r)
            r = gb_model_write_u64(&writer, row, 1,
                                   iv.parent_id >= 0 ? (uint64_t)(uint32_t)iv.parent_id : 0);
        if (!r)
            r = gb_model_write_u64(&writer, row, 2, iv.depth);
        if (!r)
            r = gb_model_write_text(&writer, row, 3, iv.label);
        if (!r)
            r = gb_model_write_text(&writer, row, 4, iv.raw_label);
        if (!r) {
            uint8_t mch = iv.mnemonic;
            r = gb_model_write_text(&writer, row, 5,
                                    (struct gb_bytes){mch ? &mch : nullptr, mch ? 1u : 0u});
        }
        if (!r)
            r = gb_model_write_text(&writer, row, 6, iv.shortcut);
        if (!r)
            r = gb_model_write_bool(&writer, row, 7, iv.effective_enabled);
        if (!r)
            r = gb_model_write_bool(&writer, row, 8, iv.effective_visible);
        if (!r)
            r = gb_model_write_bool(&writer, row, 9, iv.is_separator);
        if (!r)
            r = gb_model_write_bool(&writer, row, 10, iv.has_submenu);
        if (!r)
            r = gb_model_write_text(&writer, row, 11, iv.toggle_type);
        if (!r)
            r = gb_model_write_f64(&writer, row, 12, (double)iv.toggle_state);
        if (!r)
            r = gb_model_write_text(&writer, row, 13, iv.disposition);
        if (!r)
            r = gb_model_write_text(&writer, row, 14, iv.icon_name);
        if (!r && iv.icon_task && iv.icon_task->catalog != UINT32_MAX)
            r = gb_model_write_image(&writer, row, 15, iv.icon_task->catalog);
        if (!r)
            r = gb_model_write_u64(&writer, row, 16, rev);
        if (!r)
            r = gb_model_write_bool(&writer, row, 17, iv.expanded);
        if (!r)
            r = gb_model_write_bool(&writer, row, 18,
                                    iv.effective_enabled && !iv.is_separator && !iv.has_submenu);
        if (!r) {
            uint32_t dlen = gb_tray_menu_format_display_label(&iv, nullptr);
            uint8_t *dbuf = stack_disp;
            if (dlen > sizeof(stack_disp)) {
                if (dlen > client.menu.label_scratch_cap) {
                    uint8_t *nb = realloc(client.menu.label_scratch, dlen);
                    if (!nb) {
                        r = -GB_ENOMEM;
                        break;
                    }
                    client.menu.label_scratch = nb;
                    client.menu.label_scratch_cap = dlen;
                }
                dbuf = client.menu.label_scratch;
            }
            (void)gb_tray_menu_format_display_label(&iv, dbuf);
            r = gb_model_write_text(&writer, row, 19, (struct gb_bytes){dbuf, dlen});
        }
        if (!r)
            r = gb_model_write_bool(&writer, row, 20, iv.effective_enabled && !iv.is_separator);
        if (!r)
            r = gb_model_write_bool(&writer, row, 21, !iv.effective_enabled && !iv.is_separator);
        if (!r)
            r = gb_model_write_text(&writer, row, 22,
                                    gb_tray_menu_submenu_arrow(iv.has_submenu, iv.expanded));
        ++row;
    }
    if (!r && row != rows)
        r = -GB_EPROTO;
    if (r)
        gb_module_rollback(mark);
    return r;
}

static int publish_menu(void)
{
    if (!client.menu.changed)
        return 0;
    struct gb_module_mark mark = gb_module_mark();
    int r = publish_menu_items();
    if (!r)
        r = publish_menu_header();
    if (!r) {
        client.menu.changed = false;
        client.menu.ever_published = true;
        return 0;
    }
    gb_module_rollback(mark);
    return r;
}

static void menu_init(void)
{
    gb_tray_menu_store_init(&client.menu.store, client.options.menu_bytes, tray_menu_retire_icon_cb,
                            nullptr);
    for (uint32_t i = 0; i < TRAY_MENU_MAX_RPCS; ++i)
        client.menu.rpcs[i].action_slot = UINT32_MAX;
}

static void menu_shutdown(void)
{
    for (uint32_t i = 0; i < TRAY_MENU_MAX_RPCS; ++i)
        gb_bus_message_release(&client.menu.rpcs[i].message);
    gb_tray_menu_store_release(&client.menu.store);
    free(client.menu.open_token);
    free(client.menu.label_scratch);
    free(client.menu.path);
    free(client.menu.match_rule);
    client.menu = (struct tray_menu_state){};
}
