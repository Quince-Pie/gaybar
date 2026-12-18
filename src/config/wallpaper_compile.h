/* Store the normalized configuration once. The same bytes select reload
 * equality, stage the worker and diagnose invalid options before publication. */
static int wallpaper_append(struct gb_declarations *d, const void *p, uint32_t n)
{
    uint32_t end;
    if (ckd_add(&end, d->configuration_length, n))
        return -EOVERFLOW;
    int r = grow(d, (void **)&d->configurations, &d->configuration_capacity, end, 1);
    if (!r) {
        memcpy(d->configurations + d->configuration_length, p, n);
        d->configuration_length = end;
    }
    return r;
}
static int wallpaper_text(struct gb_declarations *d, struct gb_bytes text)
{
    if (!text.length || memchr(text.data, 0, text.length))
        return -EINVAL;
    int r = wallpaper_append(d, text.data, text.length);
    return r ? r : wallpaper_append(d, "", 1);
}
static int wallpaper_enum(struct gb_declarations *d, uint32_t o, const char *key,
                          const char *const names[], size_t n, uint8_t *out)
{
    uint32_t id = member(d, o, key);
    return id == GB_SCHEMA_NONE ? 0 : choice(d, id, names, n, out);
}
static int wallpaper_flag(struct gb_declarations *d, uint32_t o, const char *key, uint8_t flag,
                          uint8_t *flags)
{
    uint32_t id = member(d, o, key);
    if (id == GB_SCHEMA_NONE)
        return 0;
    bool yes;
    int r = boolean(d, id, &yes);
    if (!r)
        *flags = yes ? *flags | flag : *flags & (uint8_t)~flag;
    return r;
}
static int wallpaper_duration(struct gb_declarations *d, uint32_t o, const char *key,
                              bool allow_zero, uint64_t *out)
{
    uint32_t id = member(d, o, key);
    if (id == GB_SCHEMA_NONE)
        return 0;
    if (gb_config_duration_ns(&d->input, id, out) || (!allow_zero && !*out))
        return problem(d, id, -ERANGE, "invalid wallpaper duration");
    return 0;
}
static int wallpaper_transition(struct gb_declarations *d, uint32_t id, struct gb_wall_output *out)
{
    if (id == GB_SCHEMA_NONE)
        return 0;
    static const char *const keys[] = {"enabled", "duration", "style",      "appearance",
                                       "motion",  "tint",     "tint_amount"};
    static const char *const styles[] = {"clear", "regular"},
                             *const appearances[] = {"auto", "light", "dark"},
                             *const motions[] = {"sweep", "lens"};
    int r;
    if ((r = fields(d, id, keys, sizeof(keys) / sizeof(*keys))) ||
        (r = wallpaper_flag(d, id, "enabled", GB_WALL_TRANSITION, &out->flags)) ||
        (r = wallpaper_duration(d, id, "duration", false, &out->duration_ns)) ||
        (r = wallpaper_enum(d, id, "style", styles, 2, &out->style)) ||
        (r = wallpaper_enum(d, id, "appearance", appearances, 3, &out->appearance)) ||
        (r = wallpaper_enum(d, id, "motion", motions, 2, &out->motion)))
        return r;
    uint32_t amount = member(d, id, "tint_amount");
    if (amount != GB_SCHEMA_NONE && (r = glass_tint_amount(d, amount, &out->tint_amount)))
        return r;
    uint32_t tint = member(d, id, "tint");
    if (tint == GB_SCHEMA_NONE)
        return 0;
    struct gb_bytes color;
    if ((r = string(d, tint, false, &color)))
        return r;
    if (equal(color, "none"))
        return 0;
    if ((color.length != 7 && color.length != 9) || color.data[0] != '#')
        return problem(d, tint, -EINVAL, "wallpaper tint requires #RRGGBB or #RRGGBBAA");
    out->flags |= GB_WALL_TINT;
    out->tint[3] = 255;
    for (uint32_t i = 1; i < color.length; ++i) {
        uint8_t c = color.data[i], lo = c | 32u;
        if (!(c >= '0' && c <= '9') && !(lo >= 'a' && lo <= 'f'))
            return problem(d, tint, -EINVAL, "invalid wallpaper tint digit");
        uint8_t hex = c <= '9' ? c - '0' : lo - 'a' + 10;
        uint32_t at = (i - 1) / 2;
        out->tint[at] = i % 2 ? (uint8_t)(hex << 4) : out->tint[at] | hex;
    }
    return 0;
}
static int wallpaper_output(struct gb_declarations *d, uint32_t id)
{
    static const char *const keys[] = {"interval", "shuffle", "gamemode", "images", "transition"};
    static const char *const image_keys[] = {"path", "fit", "crop"};
    static const char *const fits[] = {"fill", "fit", "stretch"};
    static const char *const crops[] = {"center", "attention", "entropy", "low", "high"};
    struct gb_config_value rule = value(d, id);
    if (!rule.key.length || memchr(rule.key.data, 0, rule.key.length))
        return problem(d, id, -EINVAL, "wallpaper output needs a nonempty output name or *");
    struct gb_wall_output policy = {.interval_ns = 60'000'000'000,
                                    .duration_ns = 2'400'000'000,
                                    .flags = GB_WALL_GAME | GB_WALL_TRANSITION,
                                    .tint_amount = 0.5f,
                                    .name_bytes = rule.key.length + 1};
    int r;
    if ((r = fields(d, id, keys, 5)) ||
        (r = wallpaper_flag(d, id, "shuffle", GB_WALL_SHUFFLE, &policy.flags)) ||
        (r = wallpaper_flag(d, id, "gamemode", GB_WALL_GAME, &policy.flags)) ||
        (r = wallpaper_duration(d, id, "interval", true, &policy.interval_ns)) ||
        (r = wallpaper_transition(d, member(d, id, "transition"), &policy)))
        return r;
    uint32_t images = member(d, id, "images");
    if (images == GB_SCHEMA_NONE || value(d, images).kind != GB_CONFIG_ARRAY ||
        !value(d, images).children.count)
        return problem(d, id, -EINVAL, "wallpaper output requires one or more image sources");
    struct gb_config_value list = value(d, images);
    policy.images = list.children.count;
    if ((r = wallpaper_append(d, &policy, sizeof(policy))) || (r = wallpaper_text(d, rule.key)))
        return r;
    for (uint32_t i = 0; i < policy.images; ++i) {
        uint32_t row = list.children.first + i;
        struct gb_wall_image item = {};
        struct gb_bytes path;
        if ((r = fields(d, row, image_keys, 3)) ||
            (r = string(d, member(d, row, "path"), false, &path)) ||
            (r = wallpaper_enum(d, row, "fit", fits, 3, &item.fit)) ||
            (r = wallpaper_enum(d, row, "crop", crops, 5, &item.crop)))
            return r;
        if (item.crop && item.fit)
            return problem(d, row, -EINVAL, "wallpaper crop applies to fill sizing");
        item.path_bytes = path.length + 1;
        if ((r = wallpaper_append(d, &item, sizeof(item))) || (r = wallpaper_text(d, path)))
            return r;
    }
    return 0;
}
static int wallpaper(struct gb_declarations *d)
{
    uint32_t id = member(d, 0, "wallpaper");
    if (id == GB_SCHEMA_NONE)
        return 0;
    static const char *const keys[] = {"device", "outputs"};
    int r = fields(d, id, keys, 2);
    if (r)
        return r;
    uint32_t dev = member(d, id, "device"), outputs = member(d, id, "outputs");
    struct gb_bytes device = GB_BYTES_LITERAL("auto");
    if (dev != GB_SCHEMA_NONE && (r = string(d, dev, false, &device)))
        return r;
    if (outputs == GB_SCHEMA_NONE || value(d, outputs).kind != GB_CONFIG_TABLE ||
        !value(d, outputs).children.count)
        return problem(d, id, -EINVAL, "wallpaper needs at least one output");
    struct gb_config_value list = value(d, outputs);
    uint32_t start = d->configuration_length;
    struct gb_wall_header head = {GB_WALLPAPER_MAGIC, 0, list.children.count, device.length + 1};
    if ((r = wallpaper_append(d, &head, sizeof(head))) || (r = wallpaper_text(d, device)))
        return r;
    for (uint32_t i = 0; i < head.outputs; ++i)
        if ((r = wallpaper_output(d, list.children.first + i)))
            return r;
    head.bytes = d->configuration_length - start;
    memcpy(d->configurations + start, &head, sizeof(head));
    d->runtime.wallpaper = start + 1;
    return 0;
}
