#ifndef GAYBAR_TEST_SCALE_RUN_H
#define GAYBAR_TEST_SCALE_RUN_H
/* Included by the private two-output compositor fixture. */
static bool scale_mode, scale_pressure;
static FILE *scale_log;
static struct {
    uint32_t width, height;
} scale_observed[8];
static uint32_t scale_initial_a, scale_large_b, scale_before_ack;
static void scale_configuration(FILE *f)
{
    CHECK(fputs("view main layout=row {\n"
                "    style gap=48 align=center { padding 0 8 }\n"
                "    text \"\" { style width=24 height=14 background=\"#ff0000\" }\n"
                "    text Density\n"
                "}\n",
                f) >= 0);
    if (scale_pressure) {
        CHECK(fputs("output view=main height=31 scale=0.5\n"
                    "output scale=1.25 { match name=B description=large }\n",
                    f) >= 0);
        return;
    }
    CHECK(fputs("output view=main height=31 scale=compositor\n"
                "output scale=1.234567 { match name=A }\n"
                "output scale=compositor { match name=A description=restore }\n"
                "output scale=1.0011 { match name=B description=small }\n"
                "output scale=1.5 { match name=B description=large }\n"
                "output scale=12.625 { match name=B description=oversized }\n"
                "output scale=1e+300 { match name=B description=unrepresentable }\n"
                "output scale=1 { match name=B description=integer }\n",
                f) >= 0);
}
static bool scale_log_contains(const char *needle)
{
    char log[4096];
    ssize_t n = pread(fileno(scale_log), log, sizeof(log) - 1, 0);
    CHECK(n >= 0);
    log[n] = 0;
    return strstr(log, needle) != nullptr;
}
static void scale_pixels(struct server_surface *view, struct wl_shm_buffer *buffer)
{
    unsigned index = (unsigned)(view - views);
    uint32_t w = (uint32_t)wl_shm_buffer_get_width(buffer),
             h = (uint32_t)wl_shm_buffer_get_height(buffer);
    scale_observed[index].width = w;
    scale_observed[index].height = h;
    CHECK(view->viewport_width == 641 && view->viewport_height == 31);
    double sx = view->source_width ? (double)view->source_width / 256 : w;
    double sy = view->source_height ? (double)view->source_height / 256 : h;
    size_t stride = (size_t)wl_shm_buffer_get_stride(buffer);
    const uint8_t *row =
        (const uint8_t *)wl_shm_buffer_get_data(buffer) + (size_t)(15 * sy / 31) * stride;
    uint32_t red, gap;
    memcpy(&red, row + 4 * (size_t)(16 * sx / 641), 4);
    memcpy(&gap, row + 4 * (size_t)(45 * sx / 641), 4);
    CHECK(red == 0xffff0000 && gap == expected_background);
}
static bool at_density(const struct server_surface *v, double scale)
{
    unsigned index = (unsigned)(v - views);
    uint32_t w = (uint32_t)ceil(641 * scale), h = (uint32_t)ceil(31 * scale);
    if (scale_observed[index].width != w || scale_observed[index].height != h)
        return false;
    int32_t sw = (int32_t)lround(641 * scale * 256), sh = (int32_t)lround(31 * scale * 256);
    if (sw == (int32_t)(w * 256) && sh == (int32_t)(h * 256))
        sw = sh = 0;
    CHECK(v->source_width == sw && v->source_height == sh);
    return true;
}
static void scale_description(struct output_fixture *o, const char *description)
{
    wl_output_send_description(o->resource, description);
    wl_output_send_done(o->resource);
}
static bool pressure_step(struct output_fixture *a, struct output_fixture *b, unsigned *stage)
{
    if (view_count < 6)
        return false;
    CHECK(view_count == 6);
    struct server_surface *av = nullptr, *bv = nullptr;
    for (unsigned i = 0; i < 6; ++i) {
        if (!views[i].output || (!*stage && !at_density(&views[i], .5)))
            return false;
        if (views[i].output == a)
            av = &views[i];
        if (views[i].output == b)
            bv = &views[i];
    }
    CHECK(av && bv && av->frame);
    if (!*stage) {
        CHECK(buffers_created == 6);
        scale_description(b, "large");
    } else if (*stage == 1) {
        if (!scale_log_contains("waiting for released raster storage at 802x39"))
            return false;
        /* The other four writable buffers cannot meet this request while A
         * holds its lease. No partial candidate may be discarded. */
        CHECK(buffers_destroyed <= 1 && !wl_list_empty(&av->held));
        release_oldest(av);
    } else {
        if (!at_density(bv, 1.25))
            return false;
        CHECK(*stage == 2 && buffers_created == 7 && buffers_destroyed == 6);
        ++*stage;
        return true;
    }
    ++*stage;
    return false;
}
static bool scale_step(struct output_fixture *a, struct output_fixture *b, unsigned *stage)
{
    if (scale_pressure)
        return pressure_step(a, b, stage);
    if (view_count < 2)
        return false;
    CHECK(view_count == 2);
    struct server_surface *av = views[0].output == a ? &views[0] : &views[1];
    struct server_surface *bv = av == &views[0] ? &views[1] : &views[0];
    if (!av->output || !bv->output)
        return false;
    CHECK(av->output == a && bv->output == b);
    switch (*stage) {
    case 0:
        if (!at_density(av, 1.234567) || !at_density(bv, 1.25))
            return false;
        CHECK(av->frame && !wl_list_empty(&av->held));
        scale_initial_a = av->commits;
        for (uint32_t n = 112; n <= 175; ++n)
            wp_fractional_scale_v1_send_preferred_scale(av->fractional, n);
        scale_description(b, "small");
        break;
    case 1:
        if (!at_density(bv, 1.0011))
            return false;
        CHECK(av->commits == scale_initial_a && bv->destination_requests == 1);
        scale_description(b, "large");
        break;
    case 2:
        if (!scale_log_contains("waiting for released raster storage at 962x47"))
            return false;
        CHECK(at_density(bv, 1.0011) && av->frame && !wl_list_empty(&av->held));
        release_oldest(av);
        break;
    case 3:
        if (!at_density(bv, 1.5))
            return false;
        CHECK(av->frame && av->commits == scale_initial_a && av->destination_requests == 1);
        scale_large_b = bv->commits;
        scale_description(b, "oversized");
        break;
    case 4:
        if (!scale_log_contains("at scale 12.625"))
            return false;
        CHECK(bv->commits == scale_large_b && av->frame);
        hold_output = nullptr;
        wl_callback_send_done(av->frame, 8);
        wl_resource_destroy(av->frame);
        av->frame = nullptr;
        scale_description(a, "restore");
        break;
    case 5:
        if (!at_density(av, 175. / 120))
            return false;
        CHECK(bv->commits == scale_large_b && av->destination_requests == 1);
        wp_fractional_scale_v1_send_preferred_scale(bv->fractional, 127);
        scale_description(b, "unrepresentable");
        break;
    case 6:
        if (!scale_log_contains("e+300"))
            return false;
        CHECK(bv->commits == scale_large_b);
        scale_description(b, "auto");
        break;
    case 7:
        if (!at_density(bv, 127. / 120))
            return false;
        scale_description(b, "integer");
        break;
    case 8:
        if (!at_density(bv, 1.))
            return false;
        scale_before_ack = bv->commits;
        wp_fractional_scale_v1_send_preferred_scale(bv->fractional, 201);
        zwlr_layer_surface_v1_send_configure(bv->layer, ++bv->serial, 641, 31);
        break;
    case 9:
        if (bv->ack != bv->serial)
            return false;
        CHECK(bv->commits == scale_before_ack && bv->destination_requests == 1 &&
              !bv->source_width);
        ++*stage;
        return true;
    default:
        CHECK(false);
    }
    ++*stage;
    return false;
}
#endif
