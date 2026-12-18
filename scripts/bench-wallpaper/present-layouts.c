#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* Presentation buffer layouts. Like transition-benchmark.c it includes the renderer of
 * whichever checkout is first on the include path.
 *
 *   present-layouts order DEVICE RENDER_NODE WxH...
 *     Offers every modifier the driver exports for the presentation format in one sampling
 *     tranche, as a compositor's default feedback does, and prints for each extent the
 *     layouts the presenter would try, in order, with the size of each exported buffer.
 *   present-layouts time DEVICE W H A.rgba B.rgba REPEATS MODIFIER_HEX...
 *     Renders complete clear sweeps into an exportable present image of each modifier,
 *     alternating the modifier order between repeats, and prints the median GPU time of the
 *     scene, capture and material stages summed over each transition. The capture stage
 *     samples the whole presentation buffer, as a compositor does. */
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>

#include "renderer.c"
#include "transition.h"

static struct gb_gpu_offer *full_offer(struct gb_wall_vk_renderer *r, const char *node)
{
    struct stat st;
    if (stat(node, &st) || !S_ISCHR(st.st_mode))
        return nullptr;
    dev_t dev = st.st_rdev;
    VkDrmFormatModifierPropertiesList2EXT list = {
        .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT};
    VkFormatProperties2 props = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &list};
    vkGetPhysicalDeviceFormatProperties2(r->physical_device, GB_WALL_VK_PRESENT_FORMAT, &props);
    uint32_t count = list.drmFormatModifierCount;
    if (!count || count > 1024)
        return nullptr;
    VkDrmFormatModifierProperties2EXT *mods = calloc(count, sizeof *mods);
    list.pDrmFormatModifierProperties = mods;
    vkGetPhysicalDeviceFormatProperties2(r->physical_device, GB_WALL_VK_PRESENT_FORMAT, &props);
    /* Rows of the format table: u32 format, u32 padding, u64 modifier. */
    int fd = memfd_create("layout-offer", MFD_CLOEXEC);
    uint16_t *indices = calloc(2u * count, sizeof *indices);
    bool ok = mods && indices && fd >= 0 && !ftruncate(fd, (off_t)count * 32);
    for (uint32_t i = 0; ok && i < 2 * count; ++i) {
        uint32_t row[4] = {i < count ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_XRGB8888, 0};
        uint64_t modifier = mods[i % count].drmFormatModifier;
        memcpy(row + 2, &modifier, sizeof modifier);
        ok = pwrite(fd, row, sizeof row, (off_t)i * 16) == sizeof row;
        indices[i] = (uint16_t)i;
    }
    struct gb_gpu_feedback *b = nullptr;
    ok = ok && !gb_gpu_feedback_create(&b, 1u << 20) && !gb_gpu_feedback_table(b, fd, count * 32) &&
         !gb_gpu_feedback_device(b, &dev, sizeof dev) &&
         !gb_gpu_feedback_indices(b, indices, 2u * count * sizeof *indices) &&
         !gb_gpu_feedback_flags(b, GB_GPU_SAMPLING) && !gb_gpu_feedback_tranche(b) &&
         !gb_gpu_feedback_done(b, nullptr);
    struct gb_gpu_offer *offer = ok ? gb_gpu_feedback_capture(b) : nullptr;
    gb_gpu_feedback_destroy(&b);
    if (fd >= 0)
        close(fd);
    free(indices);
    free(mods);
    return offer;
}

static int order_mode(int argc, char **argv)
{
    struct gb_wall_vk_renderer *r = nullptr;
    if (argc < 5 || !gb_wall_vk_renderer_create_dmabuf(argv[2], &r) ||
        !gb_wall_vk_renderer_prepare_device(r))
        return 2;
    struct gb_gpu_offer *offer = full_offer(r, argv[3]);
    if (!offer)
        return 1;
    bool ok = true;
    for (int a = 4; ok && a < argc; ++a) {
        uint32_t w = 0, h = 0;
        struct gb_wall_vk_output *o = nullptr;
        if (sscanf(argv[a], "%ux%u", &w, &h) != 2 ||
            !gb_wall_vk_output_create_dmabuf(r, offer, w, h, false, false, &o))
            return 1;
        /* The first format's layouts in the order tried; refusals then repeat them with the
         * other format and usage. */
        printf("%ux%u:", w, h);
        struct gb_gpu_image_info info;
        int fd = -1;
        uint32_t first_format = 0, shown = 0;
        uint64_t seen[64];
        for (bool more = gb_wall_vk_output_allocate_slot(o, 0, &info, &fd); more && shown < 64;
             more = gb_wall_vk_output_reject_slot(o, 0, &info, &fd)) {
            off_t bytes = lseek(fd, 0, SEEK_END);
            close(fd);
            fd = -1;
            if (!shown)
                first_format = info.format;
            if (shown && seen[shown - 1] == info.modifier && info.format == first_format)
                continue; /* the same layout again with another usage */
            bool repeat = info.format != first_format;
            for (uint32_t i = 0; i < shown && !repeat; ++i)
                repeat = seen[i] == info.modifier;
            if (repeat)
                break;
            printf(" %s0x%016llx %.3f MiB", shown ? "-> " : "", (unsigned long long)info.modifier,
                   (double)bytes / 1048576.0);
            seen[shown++] = info.modifier;
        }
        if (fd >= 0)
            close(fd);
        printf("\n");
        ok = shown != 0;
        gb_wall_vk_output_destroy(o);
    }
    gb_gpu_offer_release(offer);
    return ok && !gb_wall_vk_renderer_destroy_checked(r) ? 0 : 1;
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

struct stage_sum {
    double scene, capture, draw, total;
};

static bool run_transition(struct gb_wall_vk_output *o, struct gb_wall_transition *t,
                           const struct gb_wall_transition_options *options, uint32_t w, uint32_t h,
                           struct stage_sum *out)
{
    *out = (struct stage_sum){};
    if (!gb_wall_transition_update(t, w, h, 1, options))
        return false;
    for (unsigned f = 1; f < 144; ++f) {
        double progress = (double)f / 144;
        const struct gb_wall_vk_frame *frame = nullptr;
        if (!gb_wall_transition_build(t, progress, 100 + progress * 2.4, false, &frame))
            return false;
        enum gb_wall_vk_frame_status status;
        while ((status = gb_wall_vk_output_render(o, frame)) == GB_WALL_VK_FRAME_REPLAN ||
               status == GB_WALL_VK_FRAME_RETRY) {
            if (status == GB_WALL_VK_FRAME_REPLAN &&
                !gb_wall_transition_recover_analytic(t, &frame))
                return false;
            if (status == GB_WALL_VK_FRAME_RETRY)
                nanosleep(&(struct timespec){.tv_nsec = 100000}, nullptr);
        }
        if (status != GB_WALL_VK_FRAME_OK)
            return false;
        gb_wall_transition_commit(t);
        struct gb_wall_vk_diagnostics d;
        if (!gb_wall_vk_output_diagnostics(o, true, &d) || !d.timing_available)
            return false;
        out->scene += d.gpu_scene_ns / 1e6;
        out->capture += d.gpu_capture_ns / 1e6;
        out->draw += d.gpu_draw_ns / 1e6;
        out->total += d.gpu_total_ns / 1e6;
    }
    return true;
}

static int time_mode(int argc, char **argv)
{
    enum { MAX_MODS = 16, MAX_REPEATS = 64 };
    if (argc < 9)
        return 2;
    uint32_t w = (uint32_t)strtoul(argv[3], nullptr, 10),
             h = (uint32_t)strtoul(argv[4], nullptr, 10);
    int a_fd = open(argv[5], O_RDONLY | O_CLOEXEC), b_fd = open(argv[6], O_RDONLY | O_CLOEXEC);
    unsigned repeats = (unsigned)strtoul(argv[7], nullptr, 10), count = 0;
    uint64_t modifiers[MAX_MODS];
    for (int i = 8; i < argc && count < MAX_MODS; ++i)
        modifiers[count++] = strtoull(argv[i], nullptr, 16);
    struct gb_wall_vk_renderer *r = nullptr;
    struct gb_wall_vk_output *o = nullptr;
    if (a_fd < 0 || b_fd < 0 || !repeats || repeats > MAX_REPEATS ||
        !create_renderer_internal(true, argv[2], &r) || !gb_wall_vk_renderer_prepare_device(r))
        return 2;
    /* The device keeps its DMA-BUF extensions; frames run on the offscreen path. */
    r->dmabuf_mode = false;
    if (!create_output_internal(r, nullptr, false, w, h, false, false, &o))
        return 1;
    struct gb_wall_transition_options options = {.style = WM_CLEAR,
                                                 .motion = GB_WALL_TRANSITION_SWEEP,
                                                 .active = true,
                                                 .origin = {.5, .5},
                                                 .direction = {1, 0}};
    struct gb_wall_transition *t = nullptr;
    if (!gb_wall_transition_create(w, h, 1, &options, &t))
        return 1;
    gb_wall_vk_output_expect_material(o, gb_wall_transition_material_groups(t));
    if (gb_wall_vk_renderer_compile_material(r, gb_wall_vk_output_material_group(o), 1) != 0 ||
        !gb_wall_vk_output_enable_timing(o, true))
        return 1;
    struct gb_wall_vk_image_layer current = {
        .size = (size_t)w * h * 4, .width = (int32_t)w, .height = (int32_t)h, .fd = a_fd};
    struct gb_wall_vk_image_layer incoming = current;
    incoming.fd = b_fd;
    static double totals[MAX_MODS][MAX_REPEATS], scenes[MAX_MODS][MAX_REPEATS],
        captures[MAX_MODS][MAX_REPEATS], draws[MAX_MODS][MAX_REPEATS], sizes[MAX_MODS];
    VkImageUsageFlags usage = o->present_usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    for (unsigned rep = 0; rep < repeats; ++rep)
        for (unsigned k = 0; k < count; ++k) {
            unsigned m = (rep & 1u) ? count - 1 - k : k;
            if (!wait_all_slots(o))
                return 1;
            destroy_present_image(r->device, &o->present_images[0]);
            struct present_candidate candidate = {
                .modifier = modifiers[m], .planes = 1, .format = DRM_FORMAT_XRGB8888};
            struct stage_sum s;
            if (!create_present_image(o, &candidate, usage, &o->present_images[0])) {
                fprintf(stderr, "0x%016llx: not creatable\n", (unsigned long long)modifiers[m]);
                return 1;
            }
            o->damage_valid = false;
            o->previous_effects = (VkRect2D){};
            sizes[m] = (double)o->present_images[0].image.memory.size / 1048576.0;
            if (!gb_wall_vk_output_prepare(o, &incoming, &current) ||
                !run_transition(o, t, &options, w, h, &s))
                return 1;
            gb_wall_vk_output_promote(o);
            totals[m][rep] = s.total, scenes[m][rep] = s.scene;
            captures[m][rep] = s.capture, draws[m][rep] = s.draw;
        }
    printf("%ux%u clear sweep, 143 frames, %u repeats; median GPU ms per transition\n", w, h,
           repeats);
    for (unsigned m = 0; m < count; ++m) {
        double *columns[] = {totals[m], scenes[m], captures[m], draws[m]};
        for (unsigned c = 0; c < 4; ++c)
            qsort(columns[c], repeats, sizeof(double), cmp_double);
        printf("0x%016llx %8.3f MiB  total %8.2f [%8.2f..%8.2f]  scene %7.2f  capture %6.2f  "
               "draw %7.2f\n",
               (unsigned long long)modifiers[m], sizes[m], totals[m][repeats / 2], totals[m][0],
               totals[m][repeats - 1], scenes[m][repeats / 2], captures[m][repeats / 2],
               draws[m][repeats / 2]);
    }
    gb_wall_transition_destroy(t);
    gb_wall_vk_output_destroy(o);
    return gb_wall_vk_renderer_destroy_checked(r) ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "order"))
        return order_mode(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "time"))
        return time_mode(argc, argv);
    fprintf(stderr,
            "usage: present-layouts order DEVICE RENDER_NODE WxH...\n"
            "       present-layouts time DEVICE W H A.rgba B.rgba REPEATS MODIFIER_HEX...\n");
    return 2;
}
