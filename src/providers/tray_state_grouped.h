/* Compact property groups. Only properties whose complete owned record fits
 * GROUP_BYTES share an allocation; every larger property is independent.
 * This bounds data pinned by a small unrelated survivor to 16 * GROUP_BYTES,
 * without limiting any accepted input or forcing image buffers to move. */
static constexpr uint32_t GB_TRAY_STATE_GROUP_BYTES = 128;
struct property_group {
    uint64_t generation;
    uint32_t serial, bytes, references, reserved;
};
struct gb_tray_property_block {
    uint32_t group_offset, source, bytes, images, diagnostics;
    int32_t number;
};
static_assert(sizeof(struct property_group) == 24);
static_assert(sizeof(struct gb_tray_property_block) == 24);
static struct property_group *group(struct gb_tray_property_block *b)
{
    return (void *)((uint8_t *)b - b->group_offset);
}
static struct gb_bus_span *texts(struct gb_tray_property_block *b)
{
    return (void *)(b + 1);
}
static struct gb_tray_pixmap *images(struct gb_tray_property_block *b, unsigned f)
{
    return (void *)(texts(b) + text_count[f]);
}
static struct gb_tray_item_diagnostic *diagnostics(struct gb_tray_property_block *b, unsigned f)
{
    return (void *)(images(b, f) + b->images);
}
static void discard(struct gb_tray_state *s, struct gb_tray_property_block *b)
{
    if (!b)
        return;
    struct property_group *g = group(b);
    if (!--g->references) {
        s->allocation -= g->bytes;
        free(g);
    }
}
static int measure(const struct gb_tray_properties *v, unsigned f, uint32_t nd, uint32_t *out)
{
    int role = family(f);
    uint32_t first = role < 0 ? 0 : v->first[role], count = role < 0 ? 0 : v->count[role];
    size_t bytes =
               sizeof(struct gb_tray_property_block) + text_count[f] * sizeof(struct gb_bus_span),
           amount;
    if (ckd_mul(&amount, count, sizeof(struct gb_tray_pixmap)) || ckd_add(&bytes, bytes, amount) ||
        ckd_mul(&amount, nd, sizeof(struct gb_tray_item_diagnostic)) ||
        ckd_add(&bytes, bytes, amount))
        return -GB_EOVERFLOW;
    for (unsigned i = 0; i < text_count[f]; ++i)
        if (ckd_add(&bytes, bytes, v->text[text_first[f] + i].length))
            return -GB_EOVERFLOW;
    for (uint32_t i = 0; i < count; ++i)
        if (ckd_add(&bytes, bytes, v->images[first + i].pixels.length))
            return -GB_EOVERFLOW;
    if (bytes > UINT32_MAX - 3)
        return -GB_EOVERFLOW;
    *out = ((uint32_t)bytes + 3) & ~UINT32_C(3);
    return 0;
}
static void fill(struct gb_tray_property_block *b, const struct gb_bus_packet *p,
                 const struct gb_tray_properties *v, unsigned f, uint32_t nd)
{
    int role = family(f);
    uint32_t first = role < 0 ? 0 : v->first[role];
    b->source = v->source[f];
    b->images = role < 0 ? 0 : v->count[role];
    b->diagnostics = nd;
    b->number = 0;
    if (f == GB_TRAY_WINDOW_ID)
        b->number = v->window_id;
    else if (f == GB_TRAY_CATEGORY)
        b->number = v->category;
    else if (f == GB_TRAY_STATUS)
        b->number = v->status;
    else if (f == GB_TRAY_ITEM_IS_MENU)
        b->number = v->item_is_menu;
    uint8_t *storage = (void *)b;
    uint32_t at = (uint32_t)((uint8_t *)(diagnostics(b, f) + nd) - storage);
    for (unsigned i = 0; i < text_count[f]; ++i) {
        struct gb_bus_span span = v->text[text_first[f] + i];
        texts(b)[i] = (struct gb_bus_span){at, span.length};
        if (span.length)
            memcpy(storage + at, p->bytes.data + span.offset, span.length);
        at += span.length;
    }
    for (uint32_t i = 0; i < b->images; ++i) {
        struct gb_tray_pixmap image = v->images[first + i];
        struct gb_bus_span span = image.pixels;
        image.pixels.offset = at;
        images(b, f)[i] = image;
        if (span.length)
            memcpy(storage + at, p->bytes.data + span.offset, span.length);
        at += span.length;
    }
    /* Do not export allocator contents through final alignment padding. */
    memset(storage + at, 0, b->bytes - at);
}
static int allocate_group(struct gb_tray_state *s, const struct gb_bus_packet *p, uint32_t payload,
                          struct property_group **out)
{
    uint32_t bytes;
    if (ckd_add(&bytes, payload, sizeof(struct property_group)))
        return -GB_EOVERFLOW;
    if (bytes > s->budget - s->allocation)
        return -GB_ENOSPC;
    struct property_group *g = malloc(bytes);
    if (!g)
        return -GB_ENOMEM;
    *g = (struct property_group){p->generation, p->serial, bytes, 0, 0};
    s->allocation += bytes;
    if (s->allocation > s->peak)
        s->peak = s->allocation;
    *out = g;
    return 0;
}
static int apply_values(struct gb_tray_state *s, const struct gb_bus_packet *p,
                        const struct gb_tray_properties *v, uint16_t replace)
{
    struct gb_tray_property_block *next[16] = {};
    uint32_t nd[16] = {}, sizes[16] = {}, small_bytes = 0;
    uint16_t fields = replace & (v->present | v->invalidated);
    for (uint32_t i = 0; i < v->diagnostic_count; ++i)
        ++nd[v->diagnostics[i].property];
    uint16_t small_fields = 0;
    for (uint16_t remaining = fields; remaining;) {
        unsigned f = take_field(&remaining);
        int r = measure(v, f, nd[f], &sizes[f]);
        if (r)
            return r;
        if (sizes[f] <= GB_TRAY_STATE_GROUP_BYTES) {
            small_bytes += sizes[f];
            small_fields |= (uint16_t)(1U << f);
        }
    }
    struct property_group *small = nullptr;
    int r = small_bytes ? allocate_group(s, p, small_bytes, &small) : 0;
    if (r)
        return r;
    uint32_t at = sizeof(struct property_group);
    /* Link every small record before a later allocation can fail, so rollback
     * has one counted owner for every published private pointer. */
    for (uint16_t remaining = small_fields; remaining;) {
        unsigned f = take_field(&remaining);
        next[f] = (void *)((uint8_t *)small + at);
        next[f]->group_offset = at;
        next[f]->bytes = sizes[f];
        ++small->references;
        at += sizes[f];
    }
    for (uint16_t remaining = fields & (uint16_t)~small_fields; !r && remaining;) {
        unsigned f = take_field(&remaining);
        struct property_group *g;
        r = allocate_group(s, p, sizes[f], &g);
        if (!r) {
            g->references = 1;
            next[f] = (void *)(g + 1);
            next[f]->group_offset = sizeof(*g);
            next[f]->bytes = sizes[f];
        }
    }
    if (r) {
        for (uint16_t remaining = fields; remaining;)
            discard(s, next[take_field(&remaining)]);
        return r;
    }
    for (uint16_t remaining = fields; remaining;) {
        unsigned f = take_field(&remaining);
        fill(next[f], p, v, f, nd[f]);
    }
    memset(nd, 0, sizeof(nd));
    for (uint32_t i = 0; i < v->diagnostic_count; ++i) {
        unsigned f = v->diagnostics[i].property;
        if (next[f])
            diagnostics(next[f], f)[nd[f]++] = v->diagnostics[i];
    }
    for (uint16_t remaining = replace; remaining;) {
        unsigned f = take_field(&remaining);
        discard(s, s->values[f]);
        s->values[f] = next[f];
    }
    return 0;
}
int gb_tray_state_get(const struct gb_tray_state *s, enum gb_tray_property f,
                      struct gb_tray_saved_property *out)
{
    if (!s || !out || f >= GB_TRAY_PROPERTY_COUNT)
        return -GB_EINVAL;
    struct gb_tray_property_block *b = s->values[f];
    if (!b)
        return 0;
    struct property_group *g = group(b);
    *out = (struct gb_tray_saved_property){.storage = {(uint8_t *)b, b->bytes},
                                           .images = images(b, f),
                                           .diagnostics = diagnostics(b, f),
                                           .generation = g->generation,
                                           .serial = g->serial,
                                           .source = b->source,
                                           .image_count = b->images,
                                           .diagnostic_count = b->diagnostics,
                                           .number = b->number};
    for (unsigned i = 0; i < text_count[f]; ++i) {
        struct gb_bus_span span = texts(b)[i];
        out->text[i] = (struct gb_bytes){(uint8_t *)b + span.offset, span.length};
    }
    return 1;
}
