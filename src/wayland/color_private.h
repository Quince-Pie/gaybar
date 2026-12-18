/* Included on the Wayland display owner. Callbacks only complete immutable
 * requests. A later owner turn performs any additional protocol requests. */
static uint64_t color_bit(uint32_t n)
{
    return n < 64 ? UINT64_C(1) << n : 0;
}
#define GB_COLOR_CAP_CALLBACK(name, member)                                                        \
    static void name(void *data, struct wp_color_manager_v1 *manager, uint32_t value)              \
    {                                                                                              \
        (void)manager;                                                                             \
        ((struct color_catalog *)data)->member |= color_bit(value);                                \
    }
GB_COLOR_CAP_CALLBACK(color_intent, intents)
GB_COLOR_CAP_CALLBACK(color_feature, features)
GB_COLOR_CAP_CALLBACK(color_transfer, transfers)
GB_COLOR_CAP_CALLBACK(color_primaries, primaries)
#undef GB_COLOR_CAP_CALLBACK
static void color_done(void *data, struct wp_color_manager_v1 *manager)
{
    (void)manager;
    struct color_catalog *c = data;
    c->done = true;
    c->retry = true;
}
static const struct wp_color_manager_v1_listener color_listener = {
    color_intent, color_feature, color_transfer, color_primaries, color_done};
static void color_failed(void *data, struct wp_image_description_v1 *image, uint32_t cause,
                         const char *message)
{
    (void)image;
    (void)cause;
    (void)message;
    struct color_description *d = data;
    d->failed = true;
    d->shell->colors.retry = true;
}
static void color_ready(void *data, struct wp_image_description_v1 *image, uint32_t hi, uint32_t lo)
{
    (void)image;
    struct color_description *d = data;
    d->identity = ((uint64_t)hi << 32) | lo;
    if (!d->identity) {
        d->shell->error = -EPROTO;
        return;
    }
    if (d->encoding == GB_COLOR_SRGB)
        return;
    for (struct gb_surface *v = d->shell->surfaces; v; v = v->next) {
        uint32_t bit = gb_color_bit(d->encoding);
        if (v->color_policy == GB_COLOR_HDR_MANAGED && !v->status.closed &&
            !(v->color_encodings & bit)) {
            bool preferred = d->encoding == GB_COLOR_LINEAR203 ||
                             (d->encoding == GB_COLOR_SCRGB &&
                              !(v->color_encodings & gb_color_bit(GB_COLOR_LINEAR203)));
            v->color_encodings |= bit;
            if (preferred)
                v->status.dirty = true;
            changed(v,
                    GB_SURFACE_COLOR | GB_SURFACE_MAINTENANCE | (preferred ? GB_SURFACE_READY : 0));
        }
    }
}
static void color_ready_v1(void *data, struct wp_image_description_v1 *image, uint32_t identity)
{
    color_ready(data, image, 0, identity);
}
static const struct wp_image_description_v1_listener color_image_listener = {
    .failed = color_failed, .ready = color_ready_v1, .ready2 = color_ready};
static void color_rebind(struct color_catalog *c)
{
    c->intents = c->features = c->transfers = c->primaries = 0;
    c->done = false;
    /* Ready descriptions remain valid protocol objects after removal of
     * their manager. A new manager may accept a previously rejected recipe. */
    for (unsigned i = 0; i < GB_COLOR_ENCODINGS; ++i)
        c->descriptions[i].tried = 0;
}
enum { COLOR_PREDEFINED = 1, COLOR_PARAMETERS = 2, COLOR_ICC = 4 };
static bool color_linear(enum gb_color_encoding e)
{
    return e == GB_COLOR_SCRGB || e == GB_COLOR_LINEAR203;
}
static uint32_t color_tf_name(const struct gb_shell *s, enum gb_color_encoding e)
{
    if (e == GB_COLOR_SRGB) {
        if (s->managers[COLOR].version < 2)
            return (s->colors.transfers & color_bit(WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB))
                       ? WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB
                       : WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22;
        return (s->colors.transfers &
                color_bit(WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4))
                   ? WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4
                   : WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22;
    }
    return color_linear(e) ? WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR
                           : WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ;
}
static uint32_t color_primaries_name(enum gb_color_encoding e)
{
    return e == GB_COLOR_BT2100 ? WP_COLOR_MANAGER_V1_PRIMARIES_BT2020
                                : WP_COLOR_MANAGER_V1_PRIMARIES_SRGB;
}
static unsigned color_methods(const struct gb_shell *s, enum gb_color_encoding e)
{
    const struct color_catalog *c = &s->colors;
    uint32_t p = color_primaries_name(e);
    uint64_t tf_bits =
        e == GB_COLOR_SRGB
            ? ((s->managers[COLOR].version < 2
                    ? color_bit(WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB)
                    : color_bit(WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4)) |
               color_bit(WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22))
            : color_bit(color_tf_name(s, e));
    uint64_t needed = color_bit(WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC);
    if (color_linear(e))
        needed |= color_bit(WP_COLOR_MANAGER_V1_FEATURE_SET_LUMINANCES) |
                  color_bit(WP_COLOR_MANAGER_V1_FEATURE_SET_MASTERING_DISPLAY_PRIMARIES) |
                  color_bit(WP_COLOR_MANAGER_V1_FEATURE_EXTENDED_TARGET_VOLUME);
    unsigned result = (c->features & needed) == needed && (c->primaries & color_bit(p)) &&
                              (c->transfers & tf_bits)
                          ? COLOR_PARAMETERS
                          : 0;
    if (e == GB_COLOR_SRGB && (c->features & color_bit(WP_COLOR_MANAGER_V1_FEATURE_ICC_V2_V4)))
        result |= COLOR_ICC;
    if ((e == GB_COLOR_SCRGB &&
         (c->features & color_bit(WP_COLOR_MANAGER_V1_FEATURE_WINDOWS_SCRGB))) ||
        (e == GB_COLOR_BT2100 && s->managers[COLOR].version >= 3 &&
         (c->features & color_bit(WP_COLOR_MANAGER_V1_FEATURE_WINDOWS_BT2100))))
        result |= COLOR_PREDEFINED;
    return result;
}
static const uint8_t srgb_icc[] = {
#embed "srgb.icc"
};
static int srgb_profile_fd(void)
{
    int fd = memfd_create("gaybar-srgb", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    if (fd < 0)
        return -errno;
    size_t at = 0;
    while (at < sizeof(srgb_icc)) {
        ssize_t n = write(fd, srgb_icc + at, sizeof(srgb_icc) - at);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            int r = n < 0 ? -errno : -EIO;
            (void)close(fd);
            return r;
        }
        at += (size_t)n;
    }
    if (fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) < 0) {
        int r = -errno;
        (void)close(fd);
        return r;
    }
    return fd;
}
static int color_get(struct gb_shell *s, enum gb_color_encoding encoding, bool *issued)
{
    struct color_catalog *c = &s->colors;
    struct color_description *d = c->descriptions + encoding;
    if (d->identity)
        return 0;
    if (d->proxy && !d->failed)
        return -EINPROGRESS;
    unsigned choices = color_methods(s, encoding) & ~d->tried;
    if (!choices)
        return -ENOTSUP;
    unsigned method = choices & (0u - choices);
    bool luminance = (c->features & color_bit(WP_COLOR_MANAGER_V1_FEATURE_SET_LUMINANCES)) != 0;
    uint32_t bytes = method == COLOR_PREDEFINED ? 12u
                     : method == COLOR_ICC
                         ? 40u
                         : 48u + (encoding != GB_COLOR_SRGB && luminance ? 20u : 0u) +
                               (color_linear(encoding) ? 56u : 0u);
    int r = credit(s, bytes + (d->proxy ? 8u : 0u));
    if (r)
        return r;
    if (d->proxy) {
        wp_image_description_v1_destroy(d->proxy);
        d->proxy = nullptr;
        d->failed = false;
    }
    struct wp_color_manager_v1 *m = s->managers[COLOR].proxy;
    if (method == COLOR_PREDEFINED)
        d->proxy = encoding == GB_COLOR_SCRGB ? wp_color_manager_v1_create_windows_scrgb(m)
                                              : wp_color_manager_v1_create_windows_bt2100(m);
    else if (method == COLOR_PARAMETERS) {
        struct wp_image_description_creator_params_v1 *params =
            wp_color_manager_v1_create_parametric_creator(m);
        if (!params)
            return -ENOMEM;
        wp_image_description_creator_params_v1_set_tf_named(params, color_tf_name(s, encoding));
        wp_image_description_creator_params_v1_set_primaries_named(params,
                                                                   color_primaries_name(encoding));
        if (encoding != GB_COLOR_SRGB && luminance)
            wp_image_description_creator_params_v1_set_luminances(params, 0,
                                                                  encoding == GB_COLOR_SCRGB ? 80
                                                                  : encoding == GB_COLOR_LINEAR203
                                                                      ? 203
                                                                      : 10000,
                                                                  203);
        if (color_linear(encoding)) {
            wp_image_description_creator_params_v1_set_mastering_display_primaries(
                params, 708000, 292000, 170000, 797000, 131000, 46000, 312700, 329000);
            wp_image_description_creator_params_v1_set_mastering_luminance(params, 0, 10000);
        }
        d->proxy = wp_image_description_creator_params_v1_create(params);
    } else {
        int fd = srgb_profile_fd();
        if (fd < 0)
            return fd;
        struct wp_image_description_creator_icc_v1 *icc = wp_color_manager_v1_create_icc_creator(m);
        if (icc) {
            wp_image_description_creator_icc_v1_set_icc_file(icc, fd, 0, sizeof(srgb_icc));
            d->proxy = wp_image_description_creator_icc_v1_create(icc);
        }
        (void)close(fd);
    }
    if (!d->proxy)
        return -ENOMEM;
    d->shell = s;
    d->encoding = encoding;
    if (issued)
        *issued = true;
    d->tried |= method;
    if (wp_image_description_v1_add_listener(d->proxy, &color_image_listener, d))
        abort();
    return -EINPROGRESS;
}
static int color_prepare(struct gb_shell *s, enum gb_color_policy policy, uint32_t *mask,
                         uint32_t *intent, bool *issued, enum gb_color_policy *effective_out)
{
    if (policy == GB_COLOR_COMPOSITOR_DEFAULT) {
        *mask = gb_color_bit(GB_COLOR_SRGB);
        if (effective_out)
            *effective_out = GB_COLOR_COMPOSITOR_DEFAULT;
        return 0;
    }
    if (policy == GB_COLOR_AUTO) {
        if (!s->enumerated)
            return -EAGAIN;
        bool color_advertised = false;
        for (uint32_t i = 0; i < s->count; ++i)
            if (s->globals[i].kind == COLOR && s->globals[i].version >= interfaces[COLOR].minimum) {
                color_advertised = true;
                break;
            }
        if (!color_advertised) {
            *mask = gb_color_bit(GB_COLOR_SRGB);
            *intent = 0;
            if (effective_out)
                *effective_out = GB_COLOR_COMPOSITOR_DEFAULT;
            return 0;
        }
        int r = color_prepare(s, GB_COLOR_SDR_MANAGED, mask, intent, issued, nullptr);
        if (r == -ENOTSUP) {
            *mask = gb_color_bit(GB_COLOR_SRGB);
            *intent = 0;
            if (effective_out)
                *effective_out = GB_COLOR_COMPOSITOR_DEFAULT;
            return 0;
        }
        if (!r && effective_out)
            *effective_out = GB_COLOR_SDR_MANAGED;
        return r;
    }
    if (effective_out)
        *effective_out = policy;
    s->colors.policies |= 1u << policy;
    int r = gb_shell_require(s, GB_SHELL_COLOR);
    if (r)
        return r;
    if (!s->colors.done)
        return -EAGAIN;
    uint32_t preferred = policy == GB_COLOR_SDR_MANAGED
                             ? WP_COLOR_MANAGER_V1_RENDER_INTENT_RELATIVE
                             : WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL;
    if (!(s->colors.intents & color_bit(preferred))) {
        /* The protocol requires at least perceptual intent. */
        preferred = WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL;
        if (!(s->colors.intents & color_bit(preferred)))
            return -ENOTSUP;
    }
    *intent = preferred;
    *mask = 0;
    bool pending = false;
    static const enum gb_color_encoding order[] = {GB_COLOR_SRGB, GB_COLOR_LINEAR203,
                                                   GB_COLOR_SCRGB, GB_COLOR_BT2100};
    bool has_linear = false;
    for (unsigned i = 0; i < GB_COLOR_ENCODINGS; ++i) {
        enum gb_color_encoding e = order[i];
        if (e == GB_COLOR_SCRGB && has_linear)
            continue;
        if ((policy == GB_COLOR_SDR_MANAGED) != (e == GB_COLOR_SRGB))
            continue;
        r = color_get(s, e, issued);
        if (e == GB_COLOR_LINEAR203 && r != -ENOTSUP)
            has_linear = true;
        if (!r)
            *mask |= gb_color_bit(e);
        else if (r == -EINPROGRESS || r == -EAGAIN) {
            pending = true;
            if (r == -EAGAIN)
                s->colors.retry = true;
        } else if (r != -ENOTSUP)
            return r;
    }
    return *mask ? 0 : pending ? -EAGAIN : -ENOTSUP;
}
static int color_resume(struct gb_shell *s)
{
    s->colors.retry = false;
    bool issued = false;
    for (enum gb_color_policy p = GB_COLOR_SDR_MANAGED; p <= GB_COLOR_HDR_MANAGED; ++p) {
        if (!(s->colors.policies & (1u << p)))
            continue;
        uint32_t mask = 0, intent = 0;
        int r = color_prepare(s, p, &mask, &intent, &issued, nullptr);
        if (r && r != -EAGAIN && r != -ENOTSUP)
            return r;
    }
    return issued;
}
static int color_release(struct gb_shell *s)
{
    uint32_t count = 0;
    for (unsigned i = 0; i < GB_COLOR_ENCODINGS; ++i)
        count += s->colors.descriptions[i].proxy != nullptr;
    if (!count)
        return 0;
    int r = credit(s, 8 * count);
    if (r)
        return r;
    for (unsigned i = 0; i < GB_COLOR_ENCODINGS; ++i) {
        struct color_description *d = s->colors.descriptions + i;
        if (d->proxy)
            wp_image_description_v1_destroy(d->proxy);
        *d = (struct color_description){};
    }
    return 1;
}
uint32_t gb_surface_gpu_target(const struct gb_surface *v, uint32_t background)
{
    return v ? v->color_encodings | (v->color ? 0u : GB_COLOR_TARGET_BYTE_SDR) |
                   ((background >> 24) == 255 ? GB_COLOR_TARGET_OPAQUE : 0u)
             : 0;
}
static int color_request_bytes(const struct gb_surface *v, enum gb_color_encoding e)
{
    if (e >= GB_COLOR_ENCODINGS || !(v->color_encodings & gb_color_bit(e)))
        return -ENOTSUP;
    return v->color && v->applied_encoding != e ? 16 : 0;
}
static void color_apply(struct gb_surface *v, enum gb_color_encoding e)
{
    if (v->color && v->applied_encoding != e) {
        wp_color_management_surface_v1_set_image_description(
            v->color, v->shell->colors.descriptions[e].proxy, v->color_intent);
        v->applied_encoding = e;
    }
}
