#ifndef GAYBAR_PROVIDERS_DATETIME_CONFIG_H
#define GAYBAR_PROVIDERS_DATETIME_CONFIG_H
static int picture_options(const struct gb_config *config, uint32_t id, struct picture *p)
{
    struct gb_config_value table;
    int r = gb_config_get(config, id, &table);
    if (r || table.kind != GB_CONFIG_TABLE || !table.key.length ||
        memchr(table.key.data, 0, table.key.length))
        return -GB_EINVAL;
    p->name = table.key;
    p->format_bytes = 1 << 20;
    p->zone_bytes = 1 << 20;
    p->output_bytes = 4096;
    bool pattern = false, has_locale = false, has_zone = false;
    for (uint32_t i = 0; i < table.children.count; ++i) {
        uint32_t child = table.children.first + i;
        struct gb_config_value v;
        if (gb_config_get(config, child, &v))
            return -GB_EPROTO;
        struct gb_bytes *text = equal(v.key, "pattern")  ? &p->spec_pattern
                                : equal(v.key, "locale") ? &p->static_locale
                                : equal(v.key, "zone")   ? &p->static_zone
                                                         : nullptr;
        if (text) {
            if (v.kind != GB_CONFIG_STRING || (text != &p->spec_pattern && !v.text.length))
                return -GB_EINVAL;
            *text = v.text;
            pattern |= text == &p->spec_pattern;
            has_locale |= text == &p->static_locale;
            has_zone |= text == &p->static_zone;
        } else {
            uint64_t n;
            if (gb_config_size_bytes(config, child, &n))
                return -GB_EINVAL;
            if (equal(v.key, "format_bytes"))
                p->format_bytes = n;
            else if (equal(v.key, "zone_bytes"))
                p->zone_bytes = n;
            else if (equal(v.key, "text_bytes") && n <= UINT32_MAX)
                p->output_bytes = (uint32_t)n;
            else
                return -GB_EINVAL;
        }
    }
    if (!pattern || !p->format_bytes)
        return -GB_EINVAL;
    p->ambient_locale = !has_locale;
    p->ambient_zone = !has_zone;
    p->current.limit = p->candidate.limit = p->output_bytes;
    return 0;
}
static int calendar_grid_options(const struct gb_config *config, uint32_t id,
                                 const struct picture *first_fmt, struct picture *p)
{
    struct gb_config_value v;
    if (gb_config_get(config, id, &v))
        return -GB_EPROTO;
    struct gb_bytes locale = first_fmt ? first_fmt->static_locale : (struct gb_bytes){};
    struct gb_bytes zone = first_fmt ? first_fmt->static_zone : (struct gb_bytes){};
    bool ambient_locale = first_fmt ? first_fmt->ambient_locale : true;
    bool ambient_zone = first_fmt ? first_fmt->ambient_zone : true;
    struct gb_bytes table_name = GB_BYTES_LITERAL("calendar");
    struct gb_bytes header_table = GB_BYTES_LITERAL("calendar_header");
    struct gb_bytes header_pat = GB_BYTES_LITERAL("LLLL yyyy");
    struct gb_bytes date_pat = GB_BYTES_LITERAL("yyyy-MM-dd");
    uint64_t format_bytes = 1 << 20, zone_bytes = 1 << 20;
    uint32_t output_bytes = 4096;
    uint8_t first_icu = 0;
    bool grid_enabled = true;
    if (v.kind == GB_CONFIG_BOOL) {
        if (!v.bits)
            return 1;
    } else if (v.kind == GB_CONFIG_TABLE) {
        for (uint32_t i = 0; i < v.children.count; ++i) {
            uint32_t child = v.children.first + i;
            struct gb_config_value cv;
            if (gb_config_get(config, child, &cv))
                return -GB_EPROTO;
            if (equal(cv.key, "grid")) {
                if (cv.kind != GB_CONFIG_BOOL || cv.bits > 1)
                    return -GB_EINVAL;
                grid_enabled = cv.bits != 0;
            } else if (equal(cv.key, "locale")) {
                if (cv.kind != GB_CONFIG_STRING || !cv.text.length)
                    return -GB_EINVAL;
                locale = cv.text;
                ambient_locale = false;
            } else if (equal(cv.key, "zone")) {
                if (cv.kind != GB_CONFIG_STRING || !cv.text.length)
                    return -GB_EINVAL;
                zone = cv.text;
                ambient_zone = false;
            } else if (equal(cv.key, "table")) {
                if (cv.kind != GB_CONFIG_STRING || !cv.text.length ||
                    memchr(cv.text.data, 0, cv.text.length))
                    return -GB_EINVAL;
                table_name = cv.text;
            } else if (equal(cv.key, "header_table")) {
                if (cv.kind != GB_CONFIG_STRING || !cv.text.length ||
                    memchr(cv.text.data, 0, cv.text.length))
                    return -GB_EINVAL;
                header_table = cv.text;
            } else if (equal(cv.key, "header_pattern")) {
                if (cv.kind != GB_CONFIG_STRING || !cv.text.length || cv.text.length > 120)
                    return -GB_EINVAL;
                header_pat = cv.text;
            } else if (equal(cv.key, "date_pattern")) {
                if (cv.kind != GB_CONFIG_STRING || !cv.text.length || cv.text.length > 120)
                    return -GB_EINVAL;
                date_pat = cv.text;
            } else if (equal(cv.key, "first_day")) {
                if (cv.kind == GB_CONFIG_STRING) {
                    if (equal(cv.text, "locale"))
                        first_icu = 0;
                    else if (equal(cv.text, "iso") || equal(cv.text, "monday"))
                        first_icu = 2;
                    else if (equal(cv.text, "sunday"))
                        first_icu = 1;
                    else if (equal(cv.text, "saturday"))
                        first_icu = 7;
                    else
                        return -GB_EINVAL;
                } else {
                    uint64_t d = 0;
                    if (gb_config_u64(config, child, &d) || d < 1 || d > 7)
                        return -GB_EINVAL;
                    first_icu = d == 7 ? 1 : (uint8_t)(d + 1); /* ISO 1..7 -> ICU 2..7,1 */
                }
            } else if (equal(cv.key, "format_bytes")) {
                if (gb_config_size_bytes(config, child, &format_bytes) || !format_bytes)
                    return -GB_EINVAL;
            } else if (equal(cv.key, "zone_bytes")) {
                if (gb_config_size_bytes(config, child, &zone_bytes))
                    return -GB_EINVAL;
            } else if (equal(cv.key, "output_bytes")) {
                uint64_t n = 0;
                if (gb_config_size_bytes(config, child, &n) || n < GRID_MIN_BYTES || n > UINT32_MAX)
                    return -GB_EINVAL;
                output_bytes = (uint32_t)n;
            } else
                return -GB_EINVAL;
        }
        if (!grid_enabled)
            return 1;
    } else
        return -GB_EINVAL;
    if ((!ambient_locale && !locale.length) || (!ambient_zone && !zone.length) ||
        (table_name.length == header_table.length &&
         !memcmp(table_name.data, header_table.data, table_name.length)))
        return -GB_EINVAL;
    uint32_t pat_len = 11 + header_pat.length + date_pat.length;
    if (pat_len > sizeof(client.grid_pattern_buf))
        return -GB_EMSGSIZE;
    uint8_t *b = client.grid_pattern_buf;
    memcpy(b, "\x01GCL1:", 6);
    b[6] = first_icu;
    b[7] = (uint8_t)header_pat.length;
    b[8] = (uint8_t)(header_pat.length >> 8);
    b[9] = (uint8_t)date_pat.length;
    b[10] = (uint8_t)(date_pat.length >> 8);
    if (header_pat.length)
        memcpy(b + 11, header_pat.data, header_pat.length);
    if (date_pat.length)
        memcpy(b + 11 + header_pat.length, date_pat.data, date_pat.length);
    p->name = table_name;
    p->secondary_name = header_table;
    p->is_grid = true;
    p->spec_pattern = (struct gb_bytes){b, pat_len};
    p->static_locale = locale;
    p->static_zone = zone;
    p->ambient_locale = ambient_locale;
    p->ambient_zone = ambient_zone;
    p->format_bytes = format_bytes;
    p->zone_bytes = zone_bytes;
    p->output_bytes = output_bytes;
    p->current.limit = p->candidate.limit = output_bytes;
    return 0;
}
static int configure(void)
{
    const struct gb_config *config = gb_module_configuration();
    struct gb_config_value root;
    if (!config || gb_config_get(config, 0, &root) || root.kind != GB_CONFIG_TABLE)
        return -GB_EINVAL;
    client.work = 8;
    client.retry = 1'000'000'000;
    client.grid_index = UINT32_MAX;
    uint32_t formats = UINT32_MAX, calendar_node = UINT32_MAX;
    bool sampling = false;
    for (uint32_t i = 0; i < root.children.count; ++i) {
        uint32_t id = root.children.first + i;
        struct gb_config_value v;
        if (gb_config_get(config, id, &v))
            return -GB_EPROTO;
        if (equal(v.key, "formats"))
            formats = id;
        else if (equal(v.key, "calendar"))
            calendar_node = id;
        else if (equal(v.key, "sampling")) {
            if (v.kind != GB_CONFIG_STRING ||
                (!equal(v.text, "frame") && !equal(v.text, "interval")))
                return -GB_EINVAL;
            client.frame_mode = equal(v.text, "frame");
            sampling = true;
        } else if (equal(v.key, "work")) {
            uint64_t n;
            if (gb_config_u64(config, id, &n) || !n || n > UINT32_MAX)
                return -GB_ERANGE;
            client.work = (uint32_t)n;
        } else {
            uint64_t *period = equal(v.key, "minimum_interval") ? &client.minimum
                               : equal(v.key, "retry_interval") ? &client.retry
                                                                : nullptr;
            if (!period || gb_config_duration_ns(config, id, period) || !*period)
                return -GB_EINVAL;
        }
    }
    struct gb_config_value table;
    if (formats == UINT32_MAX || gb_config_get(config, formats, &table) ||
        table.kind != GB_CONFIG_TABLE)
        return -GB_EINVAL;
    uint32_t fmt_count = table.children.count;
    bool want_grid = false;
    if (calendar_node != UINT32_MAX) {
        struct gb_config_value cv;
        if (gb_config_get(config, calendar_node, &cv))
            return -GB_EPROTO;
        want_grid = cv.kind != GB_CONFIG_BOOL || cv.bits != 0;
    }
    uint32_t count = fmt_count + (want_grid ? 1u : 0u);
    uint32_t table_slots = count + (want_grid ? 1u : 0u);
    if (count && (!sampling || (client.frame_mode ? client.minimum != 0 : !client.minimum)))
        return -GB_EINVAL;
    size_t allocation = 0, pic_bytes = 0, slot_bytes = 0;
    size_t per_pic = sizeof(struct picture) + 2 * sizeof(uint32_t) +
                     (client.frame_mode ? sizeof(uint64_t) : sizeof(uint64_t) + sizeof(uint32_t));
    size_t per_slot = client.frame_mode ? sizeof(struct gb_frame_target) + sizeof(uint32_t) : 0;
    if (ckd_mul(&pic_bytes, (size_t)count, per_pic) ||
        ckd_mul(&slot_bytes, (size_t)table_slots, per_slot) ||
        ckd_add(&allocation, pic_bytes, slot_bytes))
        return -GB_EOVERFLOW;
    if (allocation) {
        client.pictures = calloc(1, allocation);
        if (!client.pictures)
            return -GB_ENOMEM;
        if (client.frame_mode) {
            client.cookies = (uint64_t *)(client.pictures + count);
            client.changes = (struct gb_frame_target *)(client.cookies + count);
            client.positions = (uint32_t *)(client.changes + table_slots);
            client.search = client.positions + table_slots;
        } else {
            client.deadlines = (uint64_t *)(client.pictures + count);
            client.heap = (uint32_t *)(client.deadlines + count);
            client.search = client.heap + count;
        }
        client.render = client.search + count;
    }
    client.count = count;
    client.table_slots = table_slots;
    uint64_t bytes = count ? CONTROL_BYTES : 0;
    for (uint32_t i = 0; i < fmt_count; ++i) {
        struct picture *p = &client.pictures[i];
        int r = picture_options(config, table.children.first + i, p);
        if (r)
            return r;
        uint32_t text, model;
        if (ckd_add(&text, p->output_bytes, 11))
            return -GB_EOVERFLOW;
        r = picture_model_size(text, &model);
        if (r)
            return r;
        bytes += (uint64_t)model + GB_RECORD_HEADER + 4 + p->name.length;
        if (bytes > gb_module_output_available())
            return -GB_EMSGSIZE;
    }
    if (want_grid) {
        struct picture *gp = &client.pictures[fmt_count];
        const struct picture *first_fmt = fmt_count ? &client.pictures[0] : nullptr;
        int r = calendar_grid_options(config, calendar_node, first_fmt, gp);
        if (r < 0)
            return r;
        for (uint32_t i = 0; i < fmt_count; ++i) {
            if ((client.pictures[i].name.length == gp->name.length &&
                 !memcmp(client.pictures[i].name.data, gp->name.data, gp->name.length)) ||
                (client.pictures[i].name.length == gp->secondary_name.length &&
                 !memcmp(client.pictures[i].name.data, gp->secondary_name.data,
                         gp->secondary_name.length)))
                return -GB_EINVAL;
        }
        client.has_grid = true;
        client.grid_index = fmt_count;
        uint32_t grid_model = 0, hdr_model = 0;
        r = grid_models_max_size(gp->output_bytes, &grid_model, &hdr_model);
        if (r)
            return r;
        bytes += (uint64_t)grid_model + GB_RECORD_HEADER + 4 + gp->name.length +
                 (uint64_t)hdr_model + GB_RECORD_HEADER + 4 + gp->secondary_name.length;
        if (bytes > gb_module_output_available())
            return -GB_EMSGSIZE;
    }
    uint64_t frame_bytes = client.frame_mode && table_slots
                               ? CONTROL_BYTES + GB_RECORD_HEADER + GB_FRAME_REQUEST_HEADER +
                                     (uint64_t)table_slots * GB_FRAME_TARGET_BYTES
                               : 0;
    return bytes <= gb_module_output_available() && frame_bytes <= gb_module_output_available()
               ? 0
               : -GB_EMSGSIZE;
}
#endif
