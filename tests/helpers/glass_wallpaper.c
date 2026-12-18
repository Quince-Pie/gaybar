/* Compare the presenter with and without a separate capture attachment.
 * This binary uses the production pipelines with stage observation enabled. */
#include "support.h"
#include "wallpaper/transition.h"

#include <fcntl.h>
#include <math.h>
#include <sched.h>
#include <sys/mman.h>
static int synthetic_wallpaper(size_t count, unsigned seed)
{
    int fd = memfd_create("testwall", MFD_CLOEXEC);
    CHECK(fd >= 0);
    uint32_t *pixels = malloc(count * 4);
    CHECK(pixels);
    for (size_t i = 0; i < count; ++i) {
        seed = seed * 1664525u + 1013904223u;
        pixels[i] = seed | 0xff000000u;
    }
    CHECK(write(fd, pixels, count * 4) == (ssize_t)count * 4);
    free(pixels);
    return fd;
}
static void check_paths(struct gb_wall_vk_renderer *r, unsigned kind, float amount, int active,
                        unsigned motion, unsigned w, unsigned h, double scale)
{
    size_t size = (size_t)w * h * 4;
    int a = synthetic_wallpaper(w * h, 1987), b = synthetic_wallpaper(w * h, 727);
    struct gb_wall_vk_output *o = nullptr;
    CHECK(gb_wall_vk_output_create_offscreen(r, w, h, &o));
    struct gb_wall_vk_image_layer src = {.size = size, .width = (int)w, .height = (int)h, .fd = a},
                                  other = src;
    other.fd = b;
    CHECK(gb_wall_vk_output_prepare(o, &other, &src));
    struct gb_wall_transition_options options = {
        .style = kind ? WM_CLEAR : WM_REGULAR,
        .active = active,
        .motion = motion,
        .tint_amount = amount,
        .origin = {.4, .5},
        .direction = {1., 0.},
        .dark = motion,
        .tint = {.present = motion, .srgb = {83, 117, 112, 180}}};
    struct gb_wall_transition *t = nullptr;
    CHECK(gb_wall_transition_create(w, h, scale, &options, &t));
    const struct gb_wall_vk_frame *plan;
    CHECK(gb_wall_transition_build(t, .35, 1., false, &plan));
    CHECK(plan->capture && plan->pyramid);
    size_t capture_pixels = (size_t)plan->capture->texture[0] * plan->capture->texture[1];
    unsigned levels = plan->pyramid->mip_count;
    size_t pyramid_size = 0;
    for (unsigned i = 0; i < levels; i++)
        pyramid_size += (size_t)fmax(1, plan->pyramid->texture[0] >> i) *
                        (size_t)fmax(1, plan->pyramid->texture[1] >> i) * 4;
    uint8_t *output = calloc(3, size), *mips = calloc(3, pyramid_size ? pyramid_size : 1),
            *raw = calloc(8, capture_pixels), *bytes = calloc(4, capture_pixels);
    CHECK(output && mips && raw && bytes);
    // First keep the normal combined dispatch, then request RGBA16F
    // and RGBA8 readbacks separately. The scene and draw list are pinned.
    for (unsigned i = 0; i < 3; ++i) {
        struct gb_wall_vk_frame f = *plan;
        /* The bar reads a packed sub-rectangle. Compare against the complete
         * presented image, including odd pitch and an offset in both axes. */
        struct gb_wall_vk_backdrop crop = {.rect = {7, 9, w - 2, h - 1}, .slot = i, .fd = -1};
        f.backdrop = &crop;
        f.composition_readback = output + i * size;
        f.composition_readback_size = size;
        if (levels) {
            f.pyramid_readback = mips + i * pyramid_size;
            f.pyramid_readback_size = pyramid_size;
        }
        if (i == 1) {
            f.capture_readback = raw;
            f.capture_readback_size = capture_pixels * 8;
        }
        if (i == 2) {
            f.capture_readback = bytes;
            f.capture_readback_size = capture_pixels * 4;
        }
        enum gb_wall_vk_frame_status status;
        uint64_t end = test_deadline();
        do {
            CHECK(test_now() < end);
            status = gb_wall_vk_output_render(o, &f);
            if (status == GB_WALL_VK_FRAME_RETRY)
                sched_yield();
        } while (status == GB_WALL_VK_FRAME_RETRY);
        CHECK(status == GB_WALL_VK_FRAME_OK);
        CHECK(crop.fd >= 0 && !crop.dmabuf);
        size_t stride = (w - 9u) * 4u, bytes_in_crop = stride * (h - 10u);
        const uint8_t *packed = mmap(nullptr, bytes_in_crop, PROT_READ, MAP_SHARED, crop.fd, 0);
        CHECK(packed != MAP_FAILED);
        for (unsigned y = 9; y < h - 1; ++y) {
            const uint8_t *row = packed + (y - 9u) * stride;
            const uint8_t *full = f.composition_readback + ((size_t)y * w + 7u) * 4u;
            for (size_t x = 0; x < stride; x += 4)
                CHECK(row[x] == full[x + 2] && row[x + 1] == full[x + 1] && row[x + 2] == full[x] &&
                      row[x + 3] == full[x + 3]);
        }
        CHECK(!munmap((void *)packed, bytes_in_crop));
    }
    CHECK(!memcmp(output + size, output + 2 * size, size));
    CHECK(!memcmp(mips + pyramid_size, mips + 2 * pyramid_size, pyramid_size));

    for (size_t i = 0; i < capture_pixels; i++) {
        unsigned x = i % plan->capture->texture[0], yy = i / plan->capture->texture[0];
        for (unsigned ch = 0; ch < 4; ++ch) {
            _Float16 z;
            memcpy(&z, raw + (i * 4 + ch) * 2, 2);
            CHECK(isfinite((float)z) && (float)z >= 0.f && (float)z <= 1.001f);
            CHECK(bytes[i * 4 + ch] == (uint8_t)((float)z * 255.f + .5f));
            if (x >= plan->capture->extent[0] || yy >= plan->capture->extent[1])
                CHECK(z == 0.f);
        }
    }
    CHECK(!memcmp(output, output + size, size));
    CHECK(!memcmp(mips, mips + pyramid_size, pyramid_size));
    free(output);
    free(mips);
    free(raw);
    free(bytes);
    gb_wall_transition_destroy(t);
    gb_wall_vk_output_destroy(o);
    close(a);
    close(b);
}
/* Replay entire timelines with the production controller, including its
 * cache history. The reference consumes only the same source images, KDL
 * choices and timeline. Keep diagnostic pose values separate from pixels. */
static void motion_frames(struct gb_wall_vk_renderer *renderer)
{
    enum { W = 320, H = 192, BYTES = W * H * 4 };
    struct gb_wall_vk_image_layer a = {
        .width = W, .height = H, .size = BYTES, .fd = open("a.rgba", O_RDONLY)};
    struct gb_wall_vk_image_layer b = a;
    b.fd = open("b.rgba", O_RDONLY);
    uint8_t *pixels = malloc(BYTES);
    CHECK(a.fd >= 0 && b.fd >= 0 && pixels);
    unsigned steps, ms, clear, dark, tint, lens, id = 0;
    double scale, amount, x, y, direction;
    int n;
    while ((n = scanf("%u %u %u %u %u %u %lf %lf %lf %lf %lf", &steps, &ms, &clear, &dark, &tint,
                      &lens, &scale, &amount, &x, &y, &direction)) != EOF) {
        CHECK(n == 11 && steps && ms && steps < UINT32_MAX);
        struct gb_wall_transition_options opts = {
            .style = clear ? WM_CLEAR : WM_REGULAR,
            .active = true,
            .motion = lens ? GB_WALL_TRANSITION_LENS : GB_WALL_TRANSITION_SWEEP,
            .duration_ns = ms * UINT64_C(1000000),
            .tint_amount = (float)amount,
            .origin = {x, y},
            .direction = {direction, 0},
            .dark = dark,
            .tint = {.present = tint, .srgb = {83, 117, 112, 180}}};
        struct gb_wall_transition *t;
        struct gb_wall_vk_output *o;
        CHECK(gb_wall_transition_create(W, H, scale, &opts, &t));
        CHECK(gb_wall_vk_output_create_offscreen(renderer, W, H, &o));
        CHECK(gb_wall_vk_output_prepare(o, &b, &a));
        /* Hold a small lens that fits the cache and a sweep that exceeds
         * its output-sized budget, at the native 150 ms sample interval. */
        for (uint64_t sample = 0; sample <= (uint64_t)steps + 8; ++sample) {
            bool held = sample > steps;
            unsigned i = held ? steps / (lens ? 4 : 2) : (unsigned)sample;
            double p = (double)i / steps;
            double time = 1. + p * ms / 1000.;
            if (held)
                time = 1. + ms / 1000. + .15 * (sample - steps);
            struct gb_wall_transition_geometry g;
            const struct gb_wall_vk_frame *frame;
            CHECK(gb_wall_transition_geometry_at(t, p, &g));
            CHECK(gb_wall_transition_build(t, p, time, false, &frame));
            struct gb_wall_vk_frame f = *frame;
            f.composition_readback = pixels;
            f.composition_readback_size = BYTES;
            enum gb_wall_vk_frame_status status = gb_wall_vk_output_render(o, &f);
            bool replanned = status == GB_WALL_VK_FRAME_REPLAN;
            if (status == GB_WALL_VK_FRAME_REPLAN) {
                CHECK(gb_wall_transition_recover_analytic(t, &frame));
                f = *frame;
                f.composition_readback = pixels;
                f.composition_readback_size = BYTES;
                status = gb_wall_vk_output_render(o, &f);
            }
            CHECK(status == GB_WALL_VK_FRAME_OK);
            gb_wall_transition_commit(t);
            if (held && sample - steps < 8)
                continue;
            if (held && lens)
                CHECK(f.sdf_surface && f.sdf_retain && !f.sdf_redraw);
            if (held && !lens)
                CHECK(!replanned && !f.sdf_surface);
            const char *suffix = held ? "-held" : "";
            char path[64];
            snprintf(path, sizeof path, "%u-%u%s.bgra", id, i, suffix);
            FILE *out = fopen(path, "wb");
            CHECK(out && fwrite(pixels, 1, BYTES, out) == BYTES && !fclose(out));
            printf("%u-%u%s %.17g %.17g %.17g %.17g %.17g %d %d", id, i, suffix, g.center[0],
                   g.center[1], g.radius * 2., g.presence,
                   f.capture && f.capture->quad_count ? f.capture->scale : 0., !!f.sdf_surface,
                   g.unmasked_ring);
            /* Sample the actual submitted packet, including binary16 rounding. */
            for (size_t j = 0; j < f.draw_count; ++j) {
                const struct gb_wall_vk_draw *d = &f.draws[j];
                if (d->pass != GB_WALL_VK_GLASS_CLEAR && d->pass != GB_WALL_VK_GLASS_REGULAR)
                    continue;
                struct wm_optical_packet packet;
                memcpy(&packet, d->glass + 48, sizeof packet);
                printf(" %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g",
                       f.pyramid->mip_count ? f.pyramid->sample_scale : f.capture->scale,
                       f.material_opacity, packet.rows[0][0], packet.rows[0][1], packet.rows[1][1],
                       packet.rows[3][3], packet.rows[10][0], packet.rows[10][1],
                       packet.rows[10][2], packet.rows[12][0], packet.rows[11][2],
                       packet.rows[11][3], packet.rows[1][3]);
                break;
            }
            putchar('\n');
        }
        gb_wall_transition_destroy(t);
        gb_wall_vk_output_destroy(o);
        ++id;
    }
    CHECK(id && !ferror(stdin));
    free(pixels);
    close(a.fd);
    close(b.fd);
}

int main(int argc, char **argv)
{
    bool motion = argc == 3 && !strcmp(argv[2], "--motion");
    if (argc != 2 && !motion) {
        fprintf(stderr, "usage: glass-wallpaper DEVICE [--motion]\n");
        return 2;
    }
    struct gb_wall_vk_renderer *r;
    CHECK(gb_wall_vk_renderer_create_offscreen(argv[1], &r));
    if (motion) {
        motion_frames(r);
        CHECK(gb_wall_vk_renderer_validation_active(r));
        CHECK(!gb_wall_vk_renderer_destroy_checked(r));
        return 0;
    }
    for (unsigned k = 0; k < 2; k++)
        for (unsigned m = 0; m < 2; m++)
            for (unsigned i = 0; i < 5; i++) {
                float amt = (float[]){0.f, .5f, .95f, 1.f, .3f}[i];
                check_paths(r, k, amt, i != 4, m, i % 2 ? 640 : 501, i % 2 ? 360 : 251,
                            i % 2 ? 2. : 1.25);
            }
    CHECK(gb_wall_vk_renderer_validation_active(r));
    CHECK(!gb_wall_vk_renderer_destroy_checked(r));
    puts(
        "20 wallpaper comparisons passed, including capture padding, blur levels and final pixels");
}
