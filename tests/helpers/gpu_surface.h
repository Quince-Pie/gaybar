/* Controlled compositor and timeline eventfds. Vulkan/DRM interoperability
 * is exercised separately by the two physical-device qualification suites. */
#include "linux-dmabuf-v1-server.h"
#include "linux-drm-syncobj-v1-server.h"
#include "presentation-time-server.h"
#include "wayland/dmabuf.h"
#include <sys/eventfd.h>
struct gpu_fixture_slot {
    struct wl_resource *receipt, *buffer, *acquire, *release;
    uint64_t acquire_point, release_point;
};
static struct gpu_fixture_slot gpu_slots[4];
static bool testing_reuse;
static unsigned loss_release_case;
static unsigned gpu_commits, gpu_refusals = 1;
static struct wl_resource *gpu_feedback_proxy;
static void gpu_configure(struct wl_resource *feedback)
{
    dev_t d = 42;
    uint16_t key = 0;
    struct wl_array device = {sizeof(d), sizeof(d), &d}, indices = {2, 2, &key};
    zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(feedback, &device);
    zwp_linux_dmabuf_feedback_v1_send_tranche_flags(feedback, 2);
    zwp_linux_dmabuf_feedback_v1_send_tranche_formats(feedback, &indices);
    zwp_linux_dmabuf_feedback_v1_send_tranche_done(feedback);
    zwp_linux_dmabuf_feedback_v1_send_done(feedback);
}
static struct wl_resource *gpu_resource(struct wl_client *client,
                                        const struct wl_interface *interface, int version,
                                        uint32_t id, const void *impl)
{
    struct wl_resource *r = wl_resource_create(client, interface, version, id);
    CHECK(r);
    wl_resource_set_implementation(r, impl, nullptr, nullptr);
    return r;
}
static void gpu_feedback_request(struct wl_client *client, struct wl_resource *manager, uint32_t id,
                                 struct wl_resource *surface)
{
    (void)manager;
    CHECK(surface == views[0].resource);
    static const struct zwp_linux_dmabuf_feedback_v1_interface impl = {.destroy = destroy_resource};
    gpu_feedback_proxy =
        gpu_resource(client, &zwp_linux_dmabuf_feedback_v1_interface, 6, id, &impl);
    int fd = memfd_create("controlled GPU format table", MFD_CLOEXEC);
    uint32_t data[] = {0x34325241, 0, 0, 0};
    CHECK(fd >= 0 && write(fd, data, 16) == 16);
    zwp_linux_dmabuf_feedback_v1_send_format_table(gpu_feedback_proxy, fd, 16);
    CHECK(!close(fd));
    gpu_configure(gpu_feedback_proxy);
}
static void gpu_plane(struct wl_client *c, struct wl_resource *params, int fd, uint32_t plane,
                      uint32_t offset, uint32_t stride, uint32_t hi, uint32_t lo)
{
    (void)c;
    (void)params;
    CHECK(fd >= 0 && !plane && !offset && stride == 3208 && !hi && !lo && !close(fd));
}
static void gpu_sample(struct wl_client *c, struct wl_resource *params, struct wl_array *a)
{
    (void)c;
    (void)params;
    dev_t d;
    CHECK(a->size == sizeof(d));
    memcpy(&d, a->data, sizeof(d));
    CHECK(d == 42);
}
static void gpu_buffer_request(struct wl_client *c, struct wl_resource *params, int32_t w,
                               int32_t h, uint32_t format, uint32_t flags)
{
    CHECK(w == 802 && h == 39 && format == 0x34325241 && !flags);
    if (gpu_refusals) {
        --gpu_refusals;
        zwp_linux_buffer_params_v1_send_failed(params);
        return;
    }
    static const struct wl_buffer_interface impl = {.destroy = destroy_resource};
    struct wl_resource *buffer = gpu_resource(c, &wl_buffer_interface, 1, 0, &impl);
    zwp_linux_buffer_params_v1_send_created(params, buffer);
}
static void gpu_params_request(struct wl_client *c, struct wl_resource *manager, uint32_t id)
{
    (void)manager;
    static const struct zwp_linux_buffer_params_v1_interface impl = {.destroy = destroy_resource,
                                                                     .add = gpu_plane,
                                                                     .create = gpu_buffer_request,
                                                                     .set_sampling_device =
                                                                         gpu_sample};
    gpu_resource(c, &zwp_linux_buffer_params_v1_interface, 6, id, &impl);
}
static void gpu_acquire_request(struct wl_client *c, struct wl_resource *s, struct wl_resource *t,
                                uint32_t hi, uint32_t lo)
{
    (void)c;
    (void)s;
    CHECK(gpu_commits < 4);
    gpu_slots[gpu_commits].acquire = t;
    gpu_slots[gpu_commits].acquire_point = ((uint64_t)hi << 32) | lo;
}
static void gpu_release_request(struct wl_client *c, struct wl_resource *s, struct wl_resource *t,
                                uint32_t hi, uint32_t lo)
{
    (void)c;
    (void)s;
    CHECK(gpu_commits < 4);
    gpu_slots[gpu_commits].release = t;
    gpu_slots[gpu_commits].release_point = ((uint64_t)hi << 32) | lo;
}
static void gpu_surface_request(struct wl_client *c, struct wl_resource *s, uint32_t id,
                                struct wl_resource *surface)
{
    (void)s;
    CHECK(surface == views[0].resource);
    static const struct wp_linux_drm_syncobj_surface_v1_interface impl = {
        .destroy = destroy_resource,
        .set_acquire_point = gpu_acquire_request,
        .set_release_point = gpu_release_request};
    gpu_resource(c, &wp_linux_drm_syncobj_surface_v1_interface, 1, id, &impl);
}
static void gpu_timeline_request(struct wl_client *c, struct wl_resource *s, uint32_t id, int fd)
{
    (void)s;
    CHECK(fd >= 0 && !close(fd));
    static const struct wp_linux_drm_syncobj_timeline_v1_interface impl = {.destroy =
                                                                               destroy_resource};
    gpu_resource(c, &wp_linux_drm_syncobj_timeline_v1_interface, 1, id, &impl);
}
static void gpu_receipt_request(struct wl_client *c, struct wl_resource *s,
                                struct wl_resource *surface, uint32_t id)
{
    (void)s;
    CHECK(surface == views[0].resource && gpu_commits < 4);
    gpu_slots[gpu_commits].receipt =
        gpu_resource(c, &wp_presentation_feedback_interface, 2, id, nullptr);
}
static void gpu_bind(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
    const struct wl_interface *iface = data;
    static const struct zwp_linux_dmabuf_v1_interface dmabuf = {.destroy = destroy_resource,
                                                                .create_params = gpu_params_request,
                                                                .get_surface_feedback =
                                                                    gpu_feedback_request};
    static const struct wp_linux_drm_syncobj_manager_v1_interface sync = {
        .destroy = destroy_resource,
        .get_surface = gpu_surface_request,
        .import_timeline = gpu_timeline_request};
    static const struct wp_presentation_interface display = {.destroy = destroy_resource,
                                                             .feedback = gpu_receipt_request};
    if (iface == &zwp_linux_dmabuf_v1_interface)
        gpu_resource(c, iface, (int)version, id, &dmabuf);
    else if (iface == &wp_linux_drm_syncobj_manager_v1_interface)
        gpu_resource(c, iface, (int)version, id, &sync);
    else
        wp_presentation_send_clock_id(gpu_resource(c, iface, (int)version, id, &display),
                                      CLOCK_MONOTONIC);
}
static const struct gb_damage gpu_sparse_damage = {.count = 2,
                                                   .rects = {{1, 3, 9, 12}, {220, 1, 241, 8}}};
static void gpu_attached(struct server_surface *surface)
{
    CHECK(gpu_commits < 4);
    struct gpu_fixture_slot *s = gpu_slots + gpu_commits++;
    CHECK(s->acquire && s->release && s->acquire != s->release && (s->receipt || testing_reuse));
    if (testing_reuse) {
        CHECK(s->acquire_point == 100 + gpu_commits && s->release_point == s->acquire_point);
        const struct gb_damage *d = &surface->committed_damage;
        if (gpu_commits == 1)
            CHECK(d->count == 1 && !d->rects[0].l && !d->rects[0].t && d->rects[0].r > 241);
        else if (gpu_commits == 2)
            CHECK(d->count == 2 &&
                  !memcmp(d->rects, gpu_sparse_damage.rects, 2 * sizeof(*d->rects)));
        else
            CHECK(!d->count);
    } else
        CHECK(s->acquire_point == UINT64_C(0x100000005) &&
              s->release_point == UINT64_C(0x200000007));
    s->buffer = surface->buffer;
}
static int finish_reused(struct gb_dmabuf_import *s, const struct gb_frame *f, uint64_t point,
                         int outcome)
{
    const struct gb_damage empty = {};
    return gb_dmabuf_frame_finish(s, f, 2, point, outcome, (struct gb_text_target){},
                                  (struct gb_cursor_rect){}, (struct gb_bytes){},
                                  point == 102 ? &gpu_sparse_damage : &empty);
}
static void reuse_checks(struct gb_surface *surface, struct gb_dmabuf_view *view,
                         struct gb_dmabuf_import **slots, int *event)
{
    struct gb_frame frame;
    for (unsigned i = 0; i < 2; ++i)
        CHECK(!gb_dmabuf_import_completion(slots[i], reactor, 4, event[i], nullptr, nullptr));
    CHECK(gb_dmabuf_frame_begin(slots[0], 1, &frame) == -ESTALE &&
          !gb_dmabuf_frame_begin(slots[0], 2, &frame));
    CHECK(!gb_surface_set_raster_scale(surface, 180) &&
          finish_reused(slots[0], &frame, 0, -ESTALE) == -ESTALE);
    CHECK(!gb_surface_set_raster_scale(surface, 0) && gb_dmabuf_import_writable(slots[0]));
    CHECK(!gb_dmabuf_frame_begin(slots[0], 2, &frame) &&
          finish_reused(slots[0], &frame, 0, -ECANCELED) == -ECANCELED);
    uint64_t end = test_deadline(), one = 1, two = 2;
    for (unsigned i = 0; i < 3; ++i) {
        unsigned slot = i ? 1 : 0;
        CHECK(!gb_surface_invalidate(surface, 2 + i) &&
              !gb_dmabuf_frame_begin(slots[slot], 2, &frame));
        struct gb_frame wrong = frame;
        ++wrong.ticket;
        CHECK(finish_reused(slots[slot], &wrong, 101 + i, 0) == -ESTALE &&
              !gb_dmabuf_import_writable(slots[slot]));
        if (i == 1) {
            CHECK(write(event[slot], &one, 8) == 8);
            barrier();
            CHECK(!gb_dmabuf_import_writable(slots[slot]));
        }
        CHECK(!finish_reused(slots[slot], &frame, 101 + i, 0));
        barrier();
        CHECK(gpu_commits == i + 1);
        release_frame(&views[0]);
        wl_buffer_send_release(gpu_slots[i].buffer);
        barrier();
        CHECK(!gb_dmabuf_import_writable(slots[slot]));
        if (!i) {
            CHECK(write(event[0], &one, 8) == 8);
            barrier();
            CHECK(!gb_dmabuf_import_writable(slots[0]));
        } else {
            CHECK(write(event[1], i == 1 ? &one : &two, 8) == 8);
            while (!gb_dmabuf_import_writable(slots[1])) {
                CHECK(test_now() < end);
                turn();
            }
        }
    }
    CHECK(gpu_slots[1].buffer == gpu_slots[2].buffer && gpu_slots[1].receipt &&
          !gpu_slots[2].receipt);
    wp_presentation_feedback_send_presented(gpu_slots[1].receipt, 0, 3, 2, 4, 0, 2, 1);
    wl_resource_destroy(gpu_slots[1].receipt);
    barrier();
    struct gb_gpu_presentation latest;
    CHECK(!gb_dmabuf_import_receipt(slots[1], &latest) && latest.released &&
          latest.status == -ENOMSG);
    struct gb_gpu_display_stats stats = gb_dmabuf_view_stats(view);
    CHECK(stats.presented == 1 && stats.unsampled == 1);
    CHECK(!gb_surface_invalidate(surface, 99) && !gb_dmabuf_frame_begin(slots[1], 2, &frame));
    CHECK(write(event[1], &one, 8) == 8);
    barrier();
    CHECK(!gb_surface_set_raster_scale(surface, 180) &&
          finish_reused(slots[1], &frame, 104, 0) == -ESTALE);
    CHECK(!gb_dmabuf_import_writable(slots[1]));
    int dropped;
    while ((dropped = gb_dmabuf_import_destroy(slots + 1)) == -EBUSY) {
        CHECK(test_now() < end);
        turn();
    }
    CHECK(!dropped && !gb_surface_close(surface));
    barrier();
    CHECK(gb_dmabuf_import_destroy(slots) == -EBUSY);
    if (loss_release_case) {
        int release = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        int other = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        CHECK(release >= 0 && other >= 0 && gb_dmabuf_import_needs_loss_release(slots[0]) &&
              gb_dmabuf_import_loss_release(slots[0], 102, release) == -ESTALE &&
              !gb_dmabuf_import_loss_release(slots[0], 101, release) &&
              !gb_dmabuf_import_loss_release(slots[0], 101, other) &&
              !gb_dmabuf_import_needs_loss_release(slots[0]) && write(other, &one, 8) == 8);
        barrier();
        CHECK(status(surface).attached_buffers == 1 && status(surface).releases == 2 &&
              !gb_dmabuf_import_writable(slots[0]) && gb_dmabuf_import_destroy(slots) == -EBUSY);
        if (loss_release_case == 2) {
            CHECK(write(event[0], &one, 8) == 8);
            while (status(surface).attached_buffers) {
                CHECK(test_now() < end);
                turn();
            }
            CHECK(status(surface).releases == 3 && gb_dmabuf_import_destroy(slots) == -EBUSY);
        } else if (loss_release_case == 3) {
            CHECK(write(release, &two, 8) == 8);
            while (!gb_dmabuf_import_needs_loss_release(slots[0])) {
                CHECK(test_now() < end);
                turn();
            }
            CHECK(status(surface).attached_buffers == 1 &&
                  !gb_dmabuf_import_loss_release(slots[0], 101, release));
        }
        CHECK(write(release, &one, 8) == 8);
        while (status(surface).attached_buffers) {
            CHECK(test_now() < end);
            turn();
        }
        if (loss_release_case != 2)
            CHECK(write(event[0], &one, 8) == 8);
        barrier();
        CHECK(!gb_dmabuf_import_writable(slots[0]) && status(surface).releases == 3 &&
              !close(release) && !close(other));
    } else {
        CHECK(write(event[0], &one, 8) == 8);
        while (!gb_dmabuf_import_writable(slots[0])) {
            CHECK(test_now() < end);
            turn();
        }
    }
    while ((dropped = gb_dmabuf_import_destroy(slots)) == -EBUSY) {
        CHECK(test_now() < end);
        turn();
    }
    CHECK(!dropped && status(surface).releases == 3);
    if (loss_release_case)
        printf("lost GPU release case %u: wrong point and unrelated event rejected, exact "
               "compositor release accounted once\n",
               loss_release_case);
    puts("GPU reuse: split and coalesced ring reads, stale and canceled frame tickets, reversed "
         "slot ages, late presentation and closure passed.");
}
static void gpu_checks(uint64_t output)
{
    uint64_t end = test_deadline();
    CHECK(gb_shell_require(shell, GB_SHELL_DMABUF) == -ENOTSUP);
    const struct wl_interface *interfaces[] = {&zwp_linux_dmabuf_v1_interface,
                                               &wp_linux_drm_syncobj_manager_v1_interface,
                                               &wp_presentation_interface};
    for (unsigned k = 0; k < 3; ++k)
        CHECK(wl_global_create(server, interfaces[k], interfaces[k]->version, (void *)interfaces[k],
                               gpu_bind));
    gb_shell_request_gpu(shell, true);
    barrier();
    while (gb_shell_require(shell, GB_SHELL_DMABUF | GB_SHELL_SYNCOBJ | GB_SHELL_PRESENTATION)) {
        CHECK(test_now() < end);
        turn();
    }
    struct gb_surface_config cfg = {.color_policy = GB_COLOR_COMPOSITOR_DEFAULT,
                                    .height = 31,
                                    .preferred_width = 641,
                                    .preferred_height = 31,
                                    .anchors = 13,
                                    .layer = 2,
                                    .exclusive_zone = 31,
                                    .namespace = "gaybar-test"};
    struct gb_surface *surface = nullptr;
    CHECK(!gb_surface_create(&surface, shell, output, &cfg));
    struct gb_gpu_capture_pool *budget;
    struct gb_dmabuf_view *view = nullptr;
    CHECK(!gb_gpu_capture_pool_create(&budget, 262144) &&
          !gb_dmabuf_view_create(&view, surface, budget, 65536));
    await_configure(surface);
    barrier();
    const struct gb_gpu_capture *capture = gb_dmabuf_view_feedback(view);
    CHECK(gb_gpu_capture_generation(capture) == 1);
    struct gb_frame frame = status(surface).geometry;
    CHECK(frame.pixel_width == 802 && frame.pixel_height == 39);
    struct gb_gpu_image_info info = {.sampler = 42,
                                     .width = 802,
                                     .height = 39,
                                     .format = 0x34325241,
                                     .plane_count = 1,
                                     .planes = {{0, 3208}},
                                     .allocation_bytes = 3208 * 39};
    struct gb_dmabuf_import *slots[2] = {}, *refused = nullptr;
    int seed = memfd_create("controlled GPU buffer", MFD_CLOEXEC);
    CHECK(seed >= 0);
    CHECK(!gb_dmabuf_import_create(&refused, view, &info, seed) &&
          gb_dmabuf_import_destroy(&refused) == -EBUSY);
    barrier();
    CHECK(gb_dmabuf_import_status(refused) == -EXDEV && !gb_dmabuf_import_destroy(&refused));
    int event[2];
    inspect_native_buffer = gpu_attached;
    for (unsigned k = 0; k < 2; ++k) {
        event[k] = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        CHECK(event[k] >= 0);
        CHECK(!gb_dmabuf_import_create(slots + k, view, &info, seed));
        barrier();
        CHECK(!gb_dmabuf_import_status(slots[k]) &&
              !gb_dmabuf_import_timeline(slots[k], true, seed) &&
              !gb_dmabuf_import_timeline(slots[k], false, seed));
    }
    CHECK(!close(seed) && gb_dmabuf_view_destroy(&view) == -EBUSY);
    gpu_configure(gpu_feedback_proxy);
    barrier();
    if (testing_reuse) {
        reuse_checks(surface, view, slots, event);
        CHECK(!gb_dmabuf_view_destroy(&view) && !gb_surface_destroy(&surface));
        CHECK(!close(event[0]) && !close(event[1]));
        gb_gpu_capture_pool_release(budget);
        return;
    }
    CHECK(gb_dmabuf_import_present(slots[0], &frame, 1, 1, 1, reactor, 4, event[0]) == -ESTALE);
    for (unsigned k = 0; k < 2; ++k) {
        CHECK(!gb_dmabuf_import_present(slots[k], &frame, 2, UINT64_C(0x100000005),
                                        UINT64_C(0x200000007), reactor, 4, event[k]));
        barrier();
        CHECK(gpu_commits == k + 1);
        CHECK(gb_dmabuf_import_present(slots[k], &frame, 2, 1, 1, reactor, 4, event[k]) ==
              -EALREADY);
        /* The undefined implicit release and the frame callback are neither
         * positive completion of the release point nor a presentation result. */
        wl_buffer_send_release(gpu_slots[k].buffer);
        release_frame(&views[0]);
        barrier();
        struct gb_gpu_presentation got;
        CHECK(!gb_dmabuf_import_receipt(slots[k], &got) && !got.released &&
              got.status == -EINPROGRESS && gb_dmabuf_import_destroy(slots + k) == -EBUSY);
    }
    CHECK(status(surface).attached_buffers == 2);
    uint64_t one = 1;
    CHECK(write(event[1], &one, 8) == 8);
    barrier();
    struct gb_gpu_presentation got;
    while (!gb_dmabuf_import_receipt(slots[1], &got) && !got.released) {
        CHECK(test_now() < end);
        turn();
    }
    CHECK(got.status == -EINPROGRESS && !gb_dmabuf_import_receipt(slots[0], &got) && !got.released);
    wp_presentation_feedback_send_sync_output(gpu_slots[1].receipt, views[0].output->resource);
    wp_presentation_feedback_send_presented(gpu_slots[1].receipt, 1, 2, 3, 4, 5, 6, 7);
    wl_resource_destroy(gpu_slots[1].receipt);
    wp_presentation_feedback_send_discarded(gpu_slots[0].receipt);
    wl_resource_destroy(gpu_slots[0].receipt);
    barrier();
    CHECK(!gb_dmabuf_import_receipt(slots[1], &got) && !got.status && got.released &&
          got.output_reported && got.requested_output && got.seconds == UINT64_C(0x100000002) &&
          got.nanoseconds == 3 && got.refresh_ns == 4 && got.sequence == UINT64_C(0x500000006) &&
          got.flags == 7 && got.clock_id == CLOCK_MONOTONIC);
    CHECK(!gb_dmabuf_import_destroy(slots + 1) && !gb_surface_close(surface));
    barrier();
    CHECK(!gb_dmabuf_import_receipt(slots[0], &got) && got.status == -ENODATA && !got.released &&
          gb_dmabuf_import_destroy(slots) == -EBUSY && gb_surface_destroy(&surface) == -EBUSY);
    CHECK(write(event[0], &one, 8) == 8);
    while (status(surface).attached_buffers) {
        CHECK(test_now() < end);
        turn();
    }
    CHECK(status(surface).releases == 2 && !gb_dmabuf_import_destroy(slots) &&
          !gb_dmabuf_view_destroy(&view) && !gb_surface_destroy(&surface));
    CHECK(!close(event[0]) && !close(event[1]));
    gb_gpu_capture_pool_release(budget);
    puts("GPU surfaces: refused import, stale feedback, independent presentation, reversed release "
         "and closure passed.");
}
