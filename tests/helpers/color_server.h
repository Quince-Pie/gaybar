#ifndef GAYBAR_TEST_COLOR_SERVER_H
#define GAYBAR_TEST_COLOR_SERVER_H
#include "color-management-v1-server.h"
/* Private compositor. These are the wire values independently checked at
 * the surface commit. One producer of a shared description may serve many
 * layer surfaces. */
enum { TEST_SRGB = 1, TEST_SCRGB, TEST_PQ, TEST_ICC };
static struct {
    bool icc_only, reject_parametric, hold;
    unsigned created, failed, applied, live_surfaces, live_images;
    struct wl_resource *waiting;
} color_test;
struct test_color_creator {
    uint32_t primaries, transfer, minimum, maximum, white;
    bool icc;
};
struct test_color_image {
    unsigned kind;
    bool ready;
};
static void test_color_image_free(struct wl_resource *r)
{
    if (color_test.waiting == r)
        color_test.waiting = nullptr;
    free(wl_resource_get_user_data(r));
    --color_test.live_images;
}
static const struct wp_image_description_v1_interface test_color_image_impl = {
    .destroy = destroy_resource};
static void test_color_ready(struct wl_resource *r)
{
    CHECK(r);
    struct test_color_image *im = wl_resource_get_user_data(r);
    im->ready = true;
    wp_image_description_v1_send_ready2(r, 3, im->kind);
    if (color_test.waiting == r)
        color_test.waiting = nullptr;
}
static void test_color_image_new(struct wl_client *client, uint32_t id, unsigned kind,
                                 bool rejected)
{
    struct wl_resource *r = wl_resource_create(client, &wp_image_description_v1_interface, 3, id);
    struct test_color_image *im = calloc(1, sizeof(*im));
    CHECK(r && im);
    im->kind = kind;
    wl_resource_set_implementation(r, &test_color_image_impl, im, test_color_image_free);
    ++color_test.created;
    ++color_test.live_images;
    if (rejected) {
        ++color_test.failed;
        wp_image_description_v1_send_failed(r, WP_IMAGE_DESCRIPTION_V1_CAUSE_UNSUPPORTED,
                                            "fixture");
    } else if (color_test.hold && !color_test.waiting)
        color_test.waiting = r;
    else
        test_color_ready(r);
}
static void test_color_creator_free(struct wl_resource *r)
{
    free(wl_resource_get_user_data(r));
}
static void test_color_create(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    struct test_color_creator *p = wl_resource_get_user_data(r);
    unsigned kind = p->icc ? TEST_ICC
                    : p->transfer == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4
                        ? TEST_SRGB
                    : p->transfer == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR ? TEST_SCRGB
                                                                                      : TEST_PQ;
    CHECK(p->icc || (p->primaries == (kind == TEST_PQ ? WP_COLOR_MANAGER_V1_PRIMARIES_BT2020
                                                      : WP_COLOR_MANAGER_V1_PRIMARIES_SRGB)));
    test_color_image_new(c, id, kind, !p->icc && color_test.reject_parametric);
    wl_resource_destroy(r);
}
static void test_color_tf(struct wl_client *c, struct wl_resource *r, uint32_t tf)
{
    (void)c;
    ((struct test_color_creator *)wl_resource_get_user_data(r))->transfer = tf;
}
static void test_color_prim(struct wl_client *c, struct wl_resource *r, uint32_t prim)
{
    (void)c;
    ((struct test_color_creator *)wl_resource_get_user_data(r))->primaries = prim;
}
static void test_color_lum(struct wl_client *c, struct wl_resource *r, uint32_t min, uint32_t max,
                           uint32_t white)
{
    (void)c;
    struct test_color_creator *p = wl_resource_get_user_data(r);
    p->minimum = min;
    p->maximum = max;
    p->white = white;
    CHECK(!min && (max == 80 || max == 10000) && white == 203);
}
static void test_color_icc(struct wl_client *c, struct wl_resource *r, int32_t fd, uint32_t off,
                           uint32_t len)
{
    (void)c;
    uint8_t header[128];
    CHECK(!off && len == 588 && pread(fd, header, sizeof(header), off) == sizeof(header) &&
          !memcmp(header + 36, "acsp", 4) && (fcntl(fd, F_GET_SEALS) & F_SEAL_WRITE) && !close(fd));
    ((struct test_color_creator *)wl_resource_get_user_data(r))->icc = true;
}
static const struct wp_image_description_creator_params_v1_interface test_color_params_impl = {
    .create = test_color_create,
    .set_tf_named = test_color_tf,
    .set_primaries_named = test_color_prim,
    .set_luminances = test_color_lum};
static const struct wp_image_description_creator_icc_v1_interface test_color_icc_impl = {
    .create = test_color_create, .set_icc_file = test_color_icc};
static void test_color_creator(struct wl_client *c, uint32_t id, const struct wl_interface *iface,
                               const void *impl)
{
    struct wl_resource *r = wl_resource_create(c, iface, 3, id);
    struct test_color_creator *p = calloc(1, sizeof(*p));
    CHECK(r && p);
    wl_resource_set_implementation(r, impl, p, test_color_creator_free);
}
static void test_color_params(struct wl_client *c, struct wl_resource *m, uint32_t id)
{
    (void)m;
    CHECK(!color_test.icc_only);
    test_color_creator(c, id, &wp_image_description_creator_params_v1_interface,
                       &test_color_params_impl);
}
static void test_color_profile(struct wl_client *c, struct wl_resource *m, uint32_t id)
{
    (void)m;
    test_color_creator(c, id, &wp_image_description_creator_icc_v1_interface, &test_color_icc_impl);
}
static void test_scrgb(struct wl_client *c, struct wl_resource *m, uint32_t id)
{
    (void)m;
    test_color_image_new(c, id, TEST_SCRGB, false);
}
static void test_pq(struct wl_client *c, struct wl_resource *m, uint32_t id)
{
    (void)m;
    test_color_image_new(c, id, TEST_PQ, false);
}
static void test_color_surface_free(struct wl_resource *r)
{
    struct server_surface *v = wl_resource_get_user_data(r);
    v->color = nullptr;
    v->color_pending = 0;
    --color_test.live_surfaces;
}
static void test_color_set(struct wl_client *c, struct wl_resource *r, struct wl_resource *image,
                           uint32_t intent)
{
    (void)c;
    struct server_surface *v = wl_resource_get_user_data(r);
    struct test_color_image *im = wl_resource_get_user_data(image);
    CHECK(im->ready && intent == (im->kind == TEST_PQ || im->kind == TEST_SCRGB
                                      ? WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL
                                      : WP_COLOR_MANAGER_V1_RENDER_INTENT_RELATIVE));
    v->color_pending = im->kind;
    ++color_test.applied;
}
static const struct wp_color_management_surface_v1_interface test_color_surface_impl = {
    .destroy = destroy_resource, .set_image_description = test_color_set};
static void test_color_surface(struct wl_client *c, struct wl_resource *m, uint32_t id,
                               struct wl_resource *surface)
{
    (void)m;
    struct server_surface *v = wl_resource_get_user_data(surface);
    CHECK(!v->color);
    v->color = wl_resource_create(c, &wp_color_management_surface_v1_interface, 3, id);
    CHECK(v->color);
    ++color_test.live_surfaces;
    wl_resource_set_implementation(v->color, &test_color_surface_impl, v, test_color_surface_free);
}
static const struct wp_color_manager_v1_interface test_color_manager_impl = {
    .destroy = destroy_resource,
    .get_surface = test_color_surface,
    .create_parametric_creator = test_color_params,
    .create_icc_creator = test_color_profile,
    .create_windows_scrgb = test_scrgb,
    .create_windows_bt2100 = test_pq};
static void bind_color(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *r = wl_resource_create(c, &wp_color_manager_v1_interface, (int)version, id);
    CHECK(r && version == 3);
    wl_resource_set_implementation(r, &test_color_manager_impl, nullptr, nullptr);
    wp_color_manager_v1_send_supported_intent(r, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
    wp_color_manager_v1_send_supported_intent(r, WP_COLOR_MANAGER_V1_RENDER_INTENT_RELATIVE);
    wp_color_manager_v1_send_supported_feature(r, WP_COLOR_MANAGER_V1_FEATURE_ICC_V2_V4);
    if (!color_test.icc_only) {
        wp_color_manager_v1_send_supported_feature(r, WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC);
        wp_color_manager_v1_send_supported_feature(r, WP_COLOR_MANAGER_V1_FEATURE_WINDOWS_SCRGB);
        wp_color_manager_v1_send_supported_feature(r, WP_COLOR_MANAGER_V1_FEATURE_WINDOWS_BT2100);
        wp_color_manager_v1_send_supported_tf_named(
            r, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4);
        wp_color_manager_v1_send_supported_primaries_named(r, WP_COLOR_MANAGER_V1_PRIMARIES_SRGB);
    }
    wp_color_manager_v1_send_done(r);
}
static struct wl_global *test_color_global(void)
{
    return wl_global_create(server, &wp_color_manager_v1_interface, 3, nullptr, bind_color);
}
#endif
