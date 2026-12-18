/* Pixel publication for the tray module. Only the current command borrows
 * property storage. Jobs and published catalog members keep stable identities
 * independently of the indexed item array's address. */
#include "image/protocol.h"

#ifndef GB_TRAY_MENU_ICON_SUPPORT
static inline uint16_t tray_icon_target_size(void)
{
    return 24;
}
static inline uint16_t tray_icon_target_scale(void)
{
    return 2;
}
static inline struct gb_bytes tray_icon_target_theme(void)
{
    return (struct gb_bytes){};
}
static inline bool tray_menu_icon_borrow(uint32_t item_id, struct gb_bytes *name,
                                         struct gb_bytes *theme_path, struct gb_bytes *png_data)
{
    (void)item_id;
    (void)name;
    (void)theme_path;
    (void)png_data;
    return false;
}
static inline void tray_menu_icon_published(struct tray_icon_task *t)
{
    (void)t;
}
static inline void tray_menu_icon_failed(struct tray_icon_task *t, int error)
{
    (void)t;
    (void)error;
}
#endif

static bool icon_query_allowed(struct gb_bytes name, struct gb_bytes extra_dir)
{
    uint32_t max_name = (name.length && name.data[0] == '/') ? 1023u : 255u;
    return name.length > 0 && name.length <= max_name && extra_dir.length <= 480u;
}

static uint32_t icon_format_query(uint8_t out[1664], struct gb_bytes theme, struct gb_bytes name,
                                  struct gb_bytes extra_dir, uint16_t size, uint16_t scale)
{
    if (!icon_query_allowed(name, extra_dir) || theme.length > 127)
        return 0;
    uint32_t total = GB_ICON_QUERY_HEADER + theme.length + name.length + extra_dir.length;
    if (total > 1664)
        return 0;
    uint32_t magic = GB_ICON_QUERY_MAGIC;
    out[0] = (uint8_t)magic;
    out[1] = (uint8_t)(magic >> 8);
    out[2] = (uint8_t)(magic >> 16);
    out[3] = (uint8_t)(magic >> 24);
    out[4] = (uint8_t)size;
    out[5] = (uint8_t)(size >> 8);
    out[6] = (uint8_t)scale;
    out[7] = (uint8_t)(scale >> 8);
    out[8] = 0;
    out[9] = (uint8_t)theme.length;
    out[10] = (uint8_t)name.length;
    out[11] = (uint8_t)(name.length >> 8);
    out[12] = (uint8_t)extra_dir.length;
    out[13] = (uint8_t)(extra_dir.length >> 8);
    out[14] = 0;
    out[15] = 0;
    uint32_t off = GB_ICON_QUERY_HEADER;
    if (theme.length) {
        memcpy(out + off, theme.data, theme.length);
        off += theme.length;
    }
    memcpy(out + off, name.data, name.length);
    off += name.length;
    if (extra_dir.length)
        memcpy(out + off, extra_dir.data, extra_dir.length);
    return total;
}

static void icon_queue(struct tray_icon_task *t)
{
    struct tray_icons *s = &client.icons;
    t->previous = s->last;
    if (s->last)
        s->last->next = t;
    else
        s->first = t;
    s->last = t;
}
static void icon_unqueue(struct tray_icon_task *t)
{
    struct tray_icons *s = &client.icons;
    if (t->previous)
        t->previous->next = t->next;
    else
        s->first = t->next;
    if (t->next)
        t->next->previous = t->previous;
    else
        s->last = t->previous;
    t->next = t->previous = nullptr;
}
static void icon_free(struct tray_icon_task *t)
{
    free(t);
    client.icons.allocation -= sizeof(*t);
}
static void icon_retire_task(struct tray_icon_task *t, bool item_changed)
{
    struct tray_icons *s = &client.icons;
    if (!t)
        return;
    t->retired = true;
    if (s->current == t)
        return;
    if (t->catalog == UINT32_MAX) {
        icon_unqueue(t);
        icon_free(t);
        return;
    }
    uint32_t at = t->catalog, last = --s->count;
    if (at != last) {
        s->handles[at] = s->handles[last];
        s->members[at] = s->members[last];
        s->members[at]->catalog = at;
    }
    t->catalog = UINT32_MAX;
    icon_queue(t);
    if (item_changed)
        client.properties_changed = true;
}
static void icon_detach(struct gb_tray_item *q, unsigned k)
{
    struct tray_icon_task *t = q->icons[k];
    q->icons[k] = nullptr;
    icon_retire_task(t, true);
}
static bool icon_error_transient(int error)
{
    return error == -GB_ENOMEM || error == -GB_ENOSPC || error == -GB_EMFILE || error == -GB_EAGAIN;
}
static void icon_retry(struct gb_tray_item *q, unsigned k, int error, uint64_t now)
{
    q->image_error = error;
    q->image_retry |= (uint8_t)(1u << k);
    uint64_t next = tray_after(now, client.options.retry);
    if (next < client.icons.retry_at)
        client.icons.retry_at = next;
    client.properties_changed = true;
}
static void icon_want(struct gb_tray_item *q, uint32_t slot, unsigned k)
{
    struct tray_icons *s = &client.icons;
    struct gb_tray_icon_spec spec = gb_tray_icon_spec_get(&q->state, k);
    enum tray_icon_source src;
    uint32_t count;
    if (!(q->query_missed & (1u << k)) && icon_query_allowed(spec.name, spec.theme_path)) {
        src = TRAY_ICON_SRC_QUERY;
        count = 1;
    } else if (spec.valid_frames) {
        src = TRAY_ICON_SRC_PIXMAP;
        count = spec.valid_frames;
    } else {
        return;
    }
    struct tray_icon_task *t = nullptr;
    int error = -GB_ENOSPC;
    if (sizeof(*t) <= s->limit - s->allocation) {
        t = malloc(sizeof(*t));
        error = -GB_ENOMEM;
    }
    if (!t) {
        icon_retry(q, k, error, gb_module_monotonic());
        return;
    }
    s->allocation += sizeof(*t);
    *t = (struct tray_icon_task){.slot = slot,
                                 .role = (enum gb_tray_icon_family)k,
                                 .source = src,
                                 .catalog = UINT32_MAX,
                                 .count = count};
    q->icons[k] = t;
    icon_queue(t);
}
[[maybe_unused]] static struct tray_icon_task *icon_want_menu(uint32_t menu_item_id,
                                                              enum tray_icon_source src)
{
    struct tray_icons *s = &client.icons;
    if (sizeof(struct tray_icon_task) > s->limit - s->allocation)
        return nullptr;
    struct tray_icon_task *t = malloc(sizeof(*t));
    if (!t)
        return nullptr;
    s->allocation += sizeof(*t);
    *t = (struct tray_icon_task){
        .slot = menu_item_id, .source = src, .is_menu = true, .catalog = UINT32_MAX, .count = 1};
    icon_queue(t);
    return t;
}
static void icon_changes(void *context, uint32_t slot, uint8_t touched, uint8_t changed,
                         bool removing)
{
    (void)context;
    struct gb_tray_item *q = gb_tray_items_at(&client.items, slot);
    for (unsigned k = 0; k < GB_TRAY_ICON_FAMILIES; ++k) {
        if (!(touched & (1u << k)))
            continue;
        if (q->icons[k] == client.icons.current)
            client.icons.located = false;
        if (!(changed & (1u << k)))
            continue;
        icon_detach(q, k);
        q->image_retry &= (uint8_t)~(1u << k);
        if (!removing)
            icon_want(q, slot, k);
    }
    if (!q->image_retry)
        q->image_error = 0;
}
static bool icon_retries(uint64_t now)
{
    struct tray_icons *s = &client.icons;
    if (!s->retrying && now >= s->retry_at && s->retry_at != UINT64_MAX) {
        s->retry_slot = 0;
        s->retrying = true;
        s->retry_at = UINT64_MAX;
    }
    for (uint32_t n = 0; s->retrying && n < client.options.work; ++n) {
        if (s->retry_slot >= client.items.capacity) {
            s->retrying = false;
            break;
        }
        uint32_t slot = s->retry_slot++;
        struct gb_tray_item *q = gb_tray_items_at(&client.items, slot);
        if (q && q->image_retry) {
            uint8_t roles = q->image_retry;
            q->image_retry = 0;
            for (unsigned k = 0; k < GB_TRAY_ICON_FAMILIES; ++k)
                if (roles & (1u << k))
                    icon_want(q, slot, k);
        }
    }
    return s->retrying;
}
static int icon_catalog_room(struct tray_icons *s)
{
    if (s->count < s->capacity)
        return 0;
    size_t stride = sizeof(*s->handles) + sizeof(*s->members);
    size_t max = (s->limit - s->allocation) / stride;
    if (max > UINT32_MAX)
        max = UINT32_MAX;
    if (s->count >= max)
        return -GB_ENOSPC;
    uint32_t capacity = s->count ? (s->count > max / 2 ? (uint32_t)max : s->count * 2) : 1;
    size_t bytes = (size_t)capacity * stride;
    uint64_t *handles = malloc(bytes);
    if (!handles)
        return -GB_ENOMEM;
    struct tray_icon_task **members = (void *)(handles + capacity);
    if (s->count) {
        memcpy(handles, s->handles, (size_t)s->count * sizeof(*handles));
        memcpy(members, s->members, (size_t)s->count * sizeof(*members));
    }
    free(s->handles);
    s->allocation += bytes - (size_t)s->capacity * stride;
    s->capacity = capacity;
    s->handles = handles;
    s->members = members;
    return 0;
}
static int icon_at(const void *owner, uint32_t index, struct gb_pixel_representation *out)
{
    struct tray_icons *s = &client.icons;
    if (owner != s || !s->current || index >= s->current->count)
        return -GB_EINVAL;
    if (!s->located || index < s->logical) {
        s->located = false;
        s->logical = s->raw = 0;
    }
    while (!s->located || index > s->logical) {
        uint32_t at = s->located ? s->raw + 1 : 0;
        if (!gb_tray_picture_next(s->picture, &at))
            return -GB_EPROTO;
        s->raw = at - 1;
        s->logical += s->located;
        s->located = true;
    }
    const struct gb_tray_pixmap *v = s->picture.entries + s->raw;
    *out = (struct gb_pixel_representation){s->picture.storage + v->pixels.offset, v->pixels.length,
                                            (uint32_t)v->width, (uint32_t)v->height, v->ordinal};
    return 0;
}
static void icon_end(struct tray_icons *s)
{
    icon_free(s->current);
    s->current = nullptr;
    s->encoder = (struct gb_pixel_encoder){};
    s->encoded_sent = s->encoded_total = 0;
    s->located = false;
}
static void icon_failed(struct tray_icons *s, int error, uint64_t now)
{
    struct tray_icon_task *t = s->current;
    if (!t->retired) {
        if (t->is_menu) {
            tray_menu_icon_failed(t, error);
        } else {
            uint32_t slot = t->slot;
            unsigned role = t->role;
            enum tray_icon_source src = t->source;
            struct gb_tray_item *q = gb_tray_items_at(&client.items, slot);
            if (!q || q->icons[role] != t)
                abort();
            icon_detach(q, role);
            if (src == TRAY_ICON_SRC_PIXMAP || icon_error_transient(error)) {
                icon_retry(q, role, error, now);
            } else {
                q->query_missed |= (uint8_t)(1u << role);
                if (gb_tray_icon_spec_get(&q->state, role).valid_frames) {
                    icon_want(q, slot, role);
                } else {
                    q->image_error = error;
                    client.properties_changed = true;
                }
            }
        }
    }
    if (!t->handle)
        icon_end(s);
}
static int icon_result(const struct gb_record_view *record, uint64_t now)
{
    struct tray_icons *s = &client.icons;
    struct tray_icon_task *t = s->current;
    struct gb_module_image_result result;
    int r = gb_module_image_event(record, &result);
    if (r || !t || !s->pending || result.operation != s->pending ||
        result.capability != s->grant.capability ||
        (result.source && result.source != s->grant.source) ||
        (result.image.command && result.image.command != s->command) ||
        (result.image.resource && t->handle && result.image.resource != t->handle))
        return r ? r : -GB_EPROTO;
    s->pending = 0;
    if (s->command == GB_IMAGE_DROP) {
        /* A structured reply follows local retirement. An immediate stale
         * handle is also gone. Other immediate failures leave its name owned. */
        if (result.status && !result.image.command && result.status != -GB_ESTALE &&
            result.status != -GB_ENOENT) {
            s->drop_retry = tray_after(now, client.options.retry);
            return 0;
        }
        s->drop_retry = 0;
        icon_end(s);
        return 0;
    }
    if (result.status) {
        icon_failed(s, result.status, now);
        return 0;
    }
    if (result.source != s->grant.source || result.image.command != s->command)
        return -GB_EPROTO;
    if (s->command == GB_IMAGE_BEGIN || s->command == GB_IMAGE_BEGIN_ENCODED)
        t->handle = result.image.resource;
    else if (s->command == GB_IMAGE_FINISH && !t->retired) {
        if (s->count >= s->capacity)
            return -GB_EPROTO;
        if (t->is_menu) {
            t->catalog = s->count;
            s->handles[s->count] = t->handle;
            s->members[s->count++] = t;
            s->current = nullptr;
            s->encoded_sent = s->encoded_total = 0;
            tray_menu_icon_published(t);
        } else {
            struct gb_tray_item *q = gb_tray_items_at(&client.items, t->slot);
            if (!q || q->icons[t->role] != t)
                return -GB_EPROTO;
            t->catalog = s->count;
            s->handles[s->count] = t->handle;
            s->members[s->count++] = t;
            s->current = nullptr;
            s->encoded_sent = s->encoded_total = 0;
            q->image_retry &= (uint8_t)~(1u << t->role);
            if (!q->image_retry)
                q->image_error = 0;
            client.properties_changed = true;
        }
    }
    return 0;
}
/* 0 awaits a completion/deadline or is idle, 1 needs fresh output/local work,
 * 2 needs a request credit. One request at most per call on the image grant. */
static int icon_drive(uint64_t now, bool allow_drop)
{
    struct tray_icons *s = &client.icons;
    if (s->pending || now < s->drop_retry)
        return 0;
    if (!s->current) {
        if (!s->first)
            return 0;
        s->current = s->first;
        icon_unqueue(s->current);
        s->encoder = (struct gb_pixel_encoder){};
        s->encoded_sent = s->encoded_total = 0;
        s->located = false;
    }
    struct tray_icon_task *t = s->current;
    if (t->retired && !t->handle) {
        icon_end(s);
        return s->first != nullptr;
    }
    if (t->retired && !allow_drop)
        return 1;
    if (!gb_module_request_credits())
        return 2;
    uint32_t space = gb_module_output_available();
    const uint32_t overhead = GB_RECORD_HEADER + GB_IMAGE_REQUEST_HEADER + 20;
    if (space <= overhead)
        return 1;
    if (client.bus.operation == UINT64_MAX)
        return -GB_EOVERFLOW;
    struct gb_image_request request = {
        .source = s->grant.source, .capability = s->grant.capability, .resource = t->handle};
    int r = 0;
    uint32_t encoded_step = 0;
    if (t->retired)
        request.command = GB_IMAGE_DROP;
    else if (t->source == TRAY_ICON_SRC_PIXMAP) {
        struct gb_tray_item *q = gb_tray_items_at(&client.items, t->slot);
        if (!q || q->icons[t->role] != t)
            return -GB_EPROTO;
        s->picture = gb_tray_picture_get(&q->state, t->role);
        if (!t->handle) {
            r = icon_catalog_room(s);
            struct gb_pixel_source source = {s, t->count, GB_PIXELS_ARGB8, icon_at};
            if (!r)
                r = gb_pixels_encode_begin(&s->encoder, &source);
            request.command = GB_IMAGE_BEGIN;
            request.argument = s->encoder.length;
        } else {
            uint32_t n = space - overhead;
            if (n > s->grant.limit)
                n = (uint32_t)s->grant.limit;
            if (n > client.options.byte_work)
                n = client.options.byte_work;
            r = gb_pixels_encode_next(&s->encoder, n, &request.bytes);
            request.command = r ? GB_IMAGE_APPEND : GB_IMAGE_FINISH;
        }
    } else {
        struct gb_bytes name = {}, theme_path = {}, png_data = {};
        if (t->is_menu) {
            if (!tray_menu_icon_borrow(t->slot, &name, &theme_path, &png_data))
                return -GB_EPROTO;
        } else {
            struct gb_tray_item *q = gb_tray_items_at(&client.items, t->slot);
            if (!q || q->icons[t->role] != t)
                return -GB_EPROTO;
            struct gb_tray_icon_spec spec = gb_tray_icon_spec_get(&q->state, t->role);
            name = spec.name;
            theme_path = spec.theme_path;
        }
        const uint8_t *payload = nullptr;
        uint32_t payload_len = 0;
        if (t->source == TRAY_ICON_SRC_QUERY) {
            payload_len =
                icon_format_query(s->query_buf, tray_icon_target_theme(), name, theme_path,
                                  tray_icon_target_size(), tray_icon_target_scale());
            payload = s->query_buf;
            if (!payload_len)
                r = -GB_EINVAL;
        } else {
            payload = png_data.data;
            payload_len = png_data.length;
            if (!payload || !payload_len)
                r = -GB_EINVAL;
        }
        if (!r) {
            if (!t->handle) {
                r = icon_catalog_room(s);
                s->encoded_total = payload_len;
                s->encoded_sent = 0;
                request.command = GB_IMAGE_BEGIN_ENCODED;
                request.argument = payload_len;
            } else if (payload_len != s->encoded_total) {
                r = -GB_ESTALE;
            } else if (s->encoded_sent < s->encoded_total) {
                uint32_t n = space - overhead;
                if (n > s->grant.limit)
                    n = (uint32_t)s->grant.limit;
                if (n > client.options.byte_work)
                    n = client.options.byte_work;
                uint32_t rem = s->encoded_total - s->encoded_sent;
                if (n > rem)
                    n = rem;
                request.command = GB_IMAGE_APPEND;
                request.bytes = (struct gb_bytes){payload + s->encoded_sent, n};
                encoded_step = n;
            } else {
                request.command = GB_IMAGE_FINISH;
            }
        }
    }
    if (r >= 0)
        r = gb_module_image(client.bus.operation + 1, &request);
    if (!r && request.command == GB_IMAGE_APPEND) {
        if (t->source == TRAY_ICON_SRC_PIXMAP) {
            r = gb_pixels_encode_consume(&s->encoder, request.bytes.length);
            if (!r)
                r = gb_pixels_encode_detach(&s->encoder);
            if (r)
                abort();
        } else {
            s->encoded_sent += encoded_step;
        }
    }
    s->picture = (struct gb_tray_picture){};
    if (r) {
        s->encoder = (struct gb_pixel_encoder){};
        s->encoded_sent = s->encoded_total = 0;
        if (t->retired)
            return r;
        icon_failed(s, r, now);
        return 1;
    }
    s->pending = ++client.bus.operation;
    s->command = request.command;
    return 0;
}
static void icon_shutdown(void)
{
    struct tray_icons *s = &client.icons;
    /* The native grant owner retires every remote upload/asset at shutdown. */
    if (s->current)
        icon_end(s);
    while (s->first) {
        struct tray_icon_task *t = s->first;
        icon_unqueue(t);
        icon_free(t);
    }
    free(s->handles);
    *s = (struct tray_icons){};
}
