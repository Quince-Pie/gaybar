static int configure(void)
{
    struct tray_options *c = &client.options;
    *c = (struct tray_options){.bus_bytes = 4 << 20,
                               .calls_bytes = 1 << 20,
                               .outbox_bytes = 4 << 20,
                               .owner_bytes = 2 << 20,
                               .registry_bytes = 4 << 20,
                               .hosts_bytes = 1 << 20,
                               .pending_bytes = 2 << 20,
                               .items_bytes = 4 << 20,
                               .image_meta_bytes = 1 << 20,
                               .menu_bytes = 1 << 20,
                               .message_bytes = 1 << 20,
                               .decode_bytes = 1 << 20,
                               .outgoing_bytes = 1 << 20,
                               .auth_bytes = 4096,
                               .owner_meta_bytes = 1 << 20,
                               .owner_rpc_bytes = 1 << 20,
                               .snapshot_bytes = 1 << 20,
                               .work = 16,
                               .pending_actions = 128,
                               .byte_work = 4096,
                               .timeout = UINT64_C(2'000'000'000),
                               .retry = UINT64_C(500'000'000),
                               .retry_min = UINT64_C(50'000'000),
                               .icon_size = 24,
                               .icon_scale = 2,
                               .sort = TRAY_SORT_REGISTRATION,
                               .show_passive = true};
    const struct gb_config *config = gb_module_configuration();
    struct gb_config_value root;
    if (!config || gb_config_get(config, 0, &root) || root.kind != GB_CONFIG_TABLE)
        return -GB_EINVAL;
    for (uint32_t n = 0; n < root.children.count; ++n) {
        uint32_t id = root.children.first + n;
        struct gb_config_value v;
        if (gb_config_get(config, id, &v))
            return -GB_EPROTO;
        uint64_t *duration = equal(v.key, "timeout")     ? &c->timeout
                             : equal(v.key, "retry")     ? &c->retry
                             : equal(v.key, "retry_min") ? &c->retry_min
                                                         : nullptr;
        if (duration) {
            if (gb_config_duration_ns(config, id, duration) || !*duration ||
                *duration == UINT64_MAX)
                return -GB_ERANGE;
            continue;
        }
        if (equal(v.key, "icon_size") || equal(v.key, "icon_scale")) {
            uint64_t val;
            bool is_size = equal(v.key, "icon_size");
            if (gb_config_u64(config, id, &val) || !val || val > (is_size ? 512u : 16u))
                return -GB_ERANGE;
            if (is_size)
                c->icon_size = (uint16_t)val;
            else
                c->icon_scale = (uint16_t)val;
            continue;
        }
        if (equal(v.key, "icon_theme")) {
            if (v.kind != GB_CONFIG_STRING ||
                (v.text.length && memchr(v.text.data, 0, v.text.length)))
                return -GB_EINVAL;
            if (v.text.length >= sizeof(c->icon_theme))
                return -GB_ERANGE;
            if (v.text.length)
                memcpy(c->icon_theme, v.text.data, v.text.length);
            c->icon_theme[v.text.length] = '\0';
            c->icon_theme_len = (uint8_t)v.text.length;
            continue;
        }
        if (equal(v.key, "show_passive")) {
            if (v.kind != GB_CONFIG_BOOL || v.bits > 1)
                return -GB_EINVAL;
            c->show_passive = v.bits != 0;
            continue;
        }
        if (equal(v.key, "sort")) {
            if (v.kind != GB_CONFIG_STRING)
                return -GB_EINVAL;
            if (equal(v.text, "registration"))
                c->sort = TRAY_SORT_REGISTRATION;
            else if (equal(v.text, "status"))
                c->sort = TRAY_SORT_STATUS;
            else if (equal(v.text, "category"))
                c->sort = TRAY_SORT_CATEGORY;
            else if (equal(v.text, "id"))
                c->sort = TRAY_SORT_ID;
            else
                return -GB_EINVAL;
            continue;
        }
        if (equal(v.key, "pinned")) {
            if (v.kind != GB_CONFIG_ARRAY)
                return -GB_EINVAL;
            if (v.children.count > 16)
                return -GB_ERANGE;
            c->pinned_count = (uint8_t)v.children.count;
            for (uint32_t k = 0; k < v.children.count; ++k) {
                struct gb_config_value elem;
                if (gb_config_get(config, v.children.first + k, &elem))
                    return -GB_EPROTO;
                if (elem.kind != GB_CONFIG_STRING || !elem.text.length ||
                    memchr(elem.text.data, 0, elem.text.length))
                    return -GB_EINVAL;
                if (elem.text.length >= sizeof(c->pinned[k]))
                    return -GB_ERANGE;
                memcpy(c->pinned[k], elem.text.data, elem.text.length);
                c->pinned[k][elem.text.length] = '\0';
                c->pinned_len[k] = (uint8_t)elem.text.length;
            }
            continue;
        }
        uint32_t *work = equal(v.key, "pending_actions") ? &c->pending_actions
                         : equal(v.key, "work")          ? &c->work
                         : equal(v.key, "byte_work")     ? &c->byte_work
                                                         : nullptr;
        if (work) {
            uint64_t value;
            if (gb_config_u64(config, id, &value) || (!value && work != &c->pending_actions) ||
                value > UINT32_MAX)
                return -GB_ERANGE;
            *work = (uint32_t)value;
            continue;
        }
        size_t *wide = equal(v.key, "bus_bytes")          ? &c->bus_bytes
                       : equal(v.key, "calls_bytes")      ? &c->calls_bytes
                       : equal(v.key, "outbox_bytes")     ? &c->outbox_bytes
                       : equal(v.key, "owner_bytes")      ? &c->owner_bytes
                       : equal(v.key, "registry_bytes")   ? &c->registry_bytes
                       : equal(v.key, "hosts_bytes")      ? &c->hosts_bytes
                       : equal(v.key, "pending_bytes")    ? &c->pending_bytes
                       : equal(v.key, "items_bytes")      ? &c->items_bytes
                       : equal(v.key, "image_meta_bytes") ? &c->image_meta_bytes
                       : equal(v.key, "menu_bytes")       ? &c->menu_bytes
                       : equal(v.key, "item_bytes")       ? &c->item_bytes
                                                          : nullptr;
        uint32_t *narrow = equal(v.key, "message_bytes")          ? &c->message_bytes
                           : equal(v.key, "decode_bytes")         ? &c->decode_bytes
                           : equal(v.key, "outgoing_bytes")       ? &c->outgoing_bytes
                           : equal(v.key, "authentication_bytes") ? &c->auth_bytes
                           : equal(v.key, "owner_meta_bytes")     ? &c->owner_meta_bytes
                           : equal(v.key, "owner_rpc_bytes")      ? &c->owner_rpc_bytes
                           : equal(v.key, "snapshot_bytes")       ? &c->snapshot_bytes
                                                                  : nullptr;
        uint64_t value;
        if ((!wide && !narrow) || gb_config_size_bytes(config, id, &value) || !value)
            return -GB_EINVAL;
        if ((wide && value > SIZE_MAX) || (narrow && value > UINT32_MAX))
            return -GB_ERANGE;
        if (wide)
            *wide = (size_t)value;
        else
            *narrow = (uint32_t)value;
    }
    if (!c->item_bytes)
        c->item_bytes = c->items_bytes;
    if (c->retry_min > c->retry || c->decode_bytes < sizeof(struct gb_tray_properties) ||
        c->message_bytes > (1U << 27) || c->item_bytes < sizeof(struct gb_tray_state) ||
        c->menu_bytes < 512 || c->owner_meta_bytes < sizeof(struct owner_query) ||
        c->owner_rpc_bytes < sizeof(struct owner_rpc))
        return -GB_ERANGE;
    return 0;
}
