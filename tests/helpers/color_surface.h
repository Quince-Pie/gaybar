#ifndef GAYBAR_TEST_COLOR_SURFACE_H
#define GAYBAR_TEST_COLOR_SURFACE_H
static void color_frame(struct gb_surface *s, struct server_surface *v, struct gb_surface_buffer *b,
                        unsigned expected)
{
    unsigned commits = v->commits + 1;
    if (commits > 1)
        CHECK(!gb_surface_invalidate(s, commits));
    struct gb_frame frame;
    CHECK(!gb_surface_begin_frame(s, b, &frame) && !gb_surface_finish_frame(s, &frame, b, 0));
    await_commit(v, commits);
    CHECK(v->color_committed == expected);
    release_buffer(v);
    release_frame(v);
    uint64_t limit = test_deadline();
    while (status(s).frame_pending || !gb_surface_buffer_writable(b)) {
        CHECK(test_now() < limit);
        turn();
    }
}
static void color_checks(const uint64_t ids[2], struct wl_global *manager)
{
    struct gb_surface_config cfg = {.height = 31,
                                    .preferred_width = 641,
                                    .preferred_height = 31,
                                    .anchors = 13,
                                    .layer = 2,
                                    .exclusive_zone = 31,
                                    .namespace = "gaybar-test",
                                    .color_policy = GB_COLOR_SDR_MANAGED};
    struct gb_surface *core = nullptr, *managed = nullptr, *other = nullptr;
    uint64_t limit = test_deadline();
    while (!color_test.waiting) {
        CHECK(test_now() < limit && gb_surface_create(&managed, shell, ids[0], &cfg) == -EAGAIN &&
              !managed);
        turn();
    }
    CHECK(color_test.failed == 1 && color_test.created == 2 && !color_test.applied);
    CHECK(gb_surface_create(&managed, shell, ids[0], &cfg) == -EAGAIN && !managed);
    cfg.color_policy = GB_COLOR_COMPOSITOR_DEFAULT;
    CHECK(!gb_surface_create(&core, shell, ids[1], &cfg));
    await_configure(core);
    pixel_fd = memfd_create("color-test", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(pixel_fd >= 0 && !ftruncate(pixel_fd, 1 << 20) &&
          !fcntl(pixel_fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK) &&
          !gb_shm_pool_create(&pool, shell, pixel_fd));
    struct gb_surface_buffer *a = buffer(core);
    color_frame(core, &views[0], a, 0);
    CHECK(!color_test.applied && !color_test.live_surfaces);
    color_test.hold = false;
    test_color_ready(color_test.waiting);
    barrier();
    cfg.color_policy = GB_COLOR_SDR_MANAGED;
    CHECK(!gb_surface_create(&managed, shell, ids[0], &cfg));
    await_configure(managed);
    struct gb_surface_buffer *b = buffer(managed);
    color_frame(managed, &views[1], b, TEST_ICC);
    CHECK(color_test.applied == 1 && color_test.live_images == 1);
    wl_global_destroy(manager);
    barrier();
    CHECK(gb_surface_create(&other, shell, ids[0], &cfg) == -ENOPROTOOPT && !other);
    color_frame(managed, &views[1], b, TEST_ICC);
    CHECK(color_test.applied == 1);
    color_test.icc_only = true;
    struct wl_global *icc_manager = test_color_global();
    CHECK(icc_manager);
    barrier();
    int r;
    while ((r = gb_surface_create(&other, shell, ids[1], &cfg)) == -EAGAIN) {
        CHECK(test_now() < limit);
        turn();
    }
    CHECK(!r);
    await_configure(other);
    struct gb_surface_buffer *c = buffer(other);
    color_frame(other, &views[2], c, TEST_ICC);
    CHECK(color_test.applied == 2 && color_test.created == 2);
    struct gb_surface *unavailable = nullptr;
    cfg.color_policy = GB_COLOR_HDR_MANAGED;
    CHECK(gb_surface_create(&unavailable, shell, ids[1], &cfg) == -ENOPROTOOPT && !unavailable);
    color_frame(core, &views[0], a, 0);
    wl_global_destroy(icc_manager);
    barrier();
    color_test.hold = true;
    color_test.icc_only = false;
    CHECK(test_color_global());
    barrier();
    struct gb_surface *hdr = nullptr;
    while ((r = gb_surface_create(&hdr, shell, ids[1], &cfg)) == -EAGAIN) {
        CHECK(test_now() < limit);
        turn();
    }
    CHECK(!r && color_test.waiting &&
          gb_surface_gpu_target(hdr, 0) == gb_color_bit(GB_COLOR_BT2100));
    await_configure(hdr);
    test_color_ready(color_test.waiting);
    barrier();
    CHECK(gb_surface_gpu_target(hdr, 0) ==
          (gb_color_bit(GB_COLOR_BT2100) | gb_color_bit(GB_COLOR_SCRGB)));
    CHECK(!gb_surface_buffer_destroy(&a) && !gb_surface_buffer_destroy(&b) &&
          !gb_surface_buffer_destroy(&c) && !gb_shm_pool_destroy(&pool) && !close(pixel_fd));
    struct gb_surface *all[] = {core, managed, other, hdr};
    for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); ++i) {
        CHECK(!gb_surface_close(all[i]));
        while ((r = gb_surface_destroy(&all[i])) == -EBUSY) {
            CHECK(test_now() < limit);
            turn();
        }
        CHECK(!r);
    }
    barrier();
    CHECK(!color_test.live_surfaces);
    puts("managed color: delayed readiness, independent output progress, rejected parametric "
         "creation, sealed ICC, shared descriptions, capability replacement and commit lifetime "
         "passed");
}
#endif
