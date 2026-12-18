#include "config/schema.h"
#include "render/scene.h"
#include "render/text.h"
#include "worker/wire.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static uint64_t clock_ns(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &t))
        abort();
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}
static int compare(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static void benchmark_validation(const char *name, bool overlap, bool unused_invalid)
{
    uint32_t count = overlap ? 1024 : 4096, used = overlap ? 65536 : count;
    uint32_t text_size = used + (unsigned)unused_invalid;
    uint32_t size = GB_PROVIDER_SUBTREE_HEADER + sizeof(struct gb_provider_node) +
                    count * (uint32_t)sizeof(struct gb_provider_cmd) + text_size;
    uint8_t *blob = calloc(1, size);
    if (!blob)
        abort();
    gb_put_u32(blob, GB_PROVIDER_SUBTREE_MAGIC);
    gb_put_u32(blob + 40, 1);
    gb_put_u32(blob + 44, count);
    gb_put_u32(blob + 48, text_size);
    gb_put_u32(blob + GB_PROVIDER_SUBTREE_HEADER, UINT32_MAX);
    uint8_t *commands = blob + GB_PROVIDER_SUBTREE_HEADER + sizeof(struct gb_provider_node);
    uint8_t *text = commands + count * sizeof(struct gb_provider_cmd);
    for (uint32_t i = 0; i < used; ++i)
        text[i] = overlap ? (uint8_t)(i % 2 ? 0xa9 : 0xc3) : (uint8_t)'X';
    if (unused_invalid)
        text[used] = 0xff;
    for (uint32_t i = 0; i < count; ++i) {
        struct gb_provider_cmd c = {.kind = GB_PROV_CMD_TEXT,
                                    .text_offset = overlap ? (i % 2) * 2 : i,
                                    .text_len = overlap ? used - 4 : 1};
        memcpy(commands + i * sizeof(c), &c, sizeof(c));
    }
    uint64_t samples[64];
    for (unsigned i = 0; i < 68; ++i) {
        uint64_t start = clock_ns();
        if (gb_provider_subtree_validate((struct gb_bytes){blob, size}))
            abort();
        if (i >= 4)
            samples[i - 4] = clock_ns() - start;
    }
    qsort(samples, 64, sizeof(*samples), compare);
    printf("%s p50=%" PRIu64 "ns p95=%" PRIu64 "ns p99=%" PRIu64 "ns\n", name, samples[31],
           samples[60], samples[63]);
    free(blob);
}
struct widget {
    struct gb_bytes bytes;
    struct gb_box_style style;
    unsigned refs;
};
static void retain_widget(void *owner)
{
    ++((struct widget *)owner)->refs;
}
static void release_widget(void *owner)
{
    --((struct widget *)owner)->refs;
}
static const struct gb_box_style *widget_style(const void *owner, uint64_t index)
{
    (void)index;
    return &((const struct widget *)owner)->style;
}
static int widget_item(const void *owner, uint64_t node, uint64_t source, struct gb_paint_item *out)
{
    (void)node;
    (void)source;
    *out = (struct gb_paint_item){.provider_subtree = ((const struct widget *)owner)->bytes};
    return 0;
}
/* Construct background-first GWP1 using the same cell order as the terminal model.
 * Sparse rows, repeating short glyphs and changing four-byte runs exercise different reuse. */
static struct gb_bytes widget_bytes(unsigned cols, unsigned rows, unsigned run, bool distinct)
{
    unsigned count = cols / run * rows;
    uint32_t len = GB_PROVIDER_SUBTREE_HEADER + sizeof(struct gb_provider_node) +
                   2 * count * (uint32_t)sizeof(struct gb_provider_cmd) + count * run;
    uint8_t *buf = calloc(1, len);
    if (!buf)
        abort();
    gb_put_u32(buf, GB_PROVIDER_SUBTREE_MAGIC);
    gb_put_u32(buf + 40, 1);
    gb_put_u32(buf + 44, 2 * count);
    gb_put_u32(buf + 48, count * run);
    struct gb_provider_node node = {
        .parent = UINT32_MAX, .width = (float)cols * 8, .height = (float)rows * 16, .clip = 1};
    memcpy(buf + GB_PROVIDER_SUBTREE_HEADER, &node, sizeof(node));
    uint8_t *draws = buf + GB_PROVIDER_SUBTREE_HEADER + sizeof(node);
    uint8_t *text = draws + 2 * count * sizeof(struct gb_provider_cmd);
    for (unsigned i = 0; i < count; ++i) {
        struct gb_provider_cmd cmd = {.kind = GB_PROV_CMD_RECT | GB_PROV_STYLE_PIXEL_SNAP,
                                      .x = (float)((i * run) % cols) * 8,
                                      .y = (float)((i * run) / cols) * 16,
                                      .w = (float)run * 8,
                                      .h = 16,
                                      .color = {0.02f, 0.04f, (i & 1) ? 0.1f : 0.15f, 1}};
        memcpy(draws + i * sizeof(cmd), &cmd, sizeof(cmd));
        cmd.kind = GB_PROV_CMD_TEXT | GB_PROV_STYLE_MONO | GB_PROV_STYLE_PIXEL_SNAP;
        cmd.color = (struct gb_linear_color){1, (float)(i % 19) / 18, 0.3f, 1};
        cmd.radius = 13;
        cmd.text_offset = i * run;
        cmd.text_len = run;
        for (unsigned j = 0; j < run; ++j)
            text[cmd.text_offset + j] =
                distinct ? (uint8_t)('A' + ((i >> (j * 5)) & 31)) : (uint8_t)('A' + (i + j) % 3);
        memcpy(draws + (i + count) * sizeof(cmd), &cmd, sizeof(cmd));
    }
    return (struct gb_bytes){buf, len};
}
static void benchmark_widget(struct gb_renderer *renderer, unsigned cols, unsigned rows,
                             unsigned run, bool distinct)
{
    struct widget w = {.bytes = widget_bytes(cols, rows, run, distinct),
                       .style = gb_box_style_default()};
    uint32_t zero = 0, one = 1, width = cols * 8, height = rows * 16;
    uint8_t kind = GB_VIEW_PROVIDER;
    struct gb_layout_input input = {.count = 1,
                                    .sources = &zero,
                                    .parents = &zero,
                                    .offsets = &zero,
                                    .children = &one,
                                    .profiles = &zero,
                                    .kinds = &kind,
                                    .owner = &w,
                                    .style = widget_style,
                                    .acquire = retain_widget,
                                    .release = release_widget,
                                    .implicit = true};
    struct gb_geometry_state *geometry = nullptr;
    if (gb_geometry_state_create(&geometry, &input, 1 << 20) ||
        gb_geometry_begin(geometry, nullptr, width, height, GB_LAYOUT_SCALE_1X))
        abort();
    for (;;) {
        struct gb_geometry_query q;
        int r = gb_geometry_progress(geometry, 16, &q);
        if (r < 0)
            abort();
        if (r == 2)
            break;
        if (r == 1) {
            struct gb_geometry_measurement measurement = {
                .content = {{0, width, width}, {0, height, height}}};
            if (gb_geometry_answer(geometry, &q, &measurement))
                abort();
        }
    }
    struct gb_geometry_frame *g = gb_geometry_snapshot(geometry);
    gb_geometry_state_destroy(&geometry);
    struct gb_paint_source source = {&w, retain_widget, release_widget, widget_item, false};
    struct gb_paint_frame *frame = nullptr;
    if (gb_paint_prepare(g, &source, 17, 1, 16 << 20, &frame, nullptr))
        abort();
    gb_geometry_frame_release(g);
    struct gb_text_geometry target = {.identity = 17,
                                      .width = width,
                                      .height = height,
                                      .pixel_width = width,
                                      .pixel_height = height,
                                      .stride = width * 4,
                                      .scale = 120,
                                      .background = 0xff000000};
    int fd = memfd_create("widget-raster", MFD_CLOEXEC);
    size_t size = GB_RENDER_CONTROL + (size_t)target.stride * height;
    if (fd < 0 || ftruncate(fd, (off_t)size))
        abort();
    uint64_t samples[64];
    for (unsigned i = 0; i < 68; ++i) {
        uint32_t missing;
        uint64_t start = clock_ns();
        if (gb_renderer_paint(renderer, fd, size, &target, frame, i + 1, &missing) || missing)
            abort();
        if (i >= 4)
            samples[i - 4] = clock_ns() - start;
    }
    const uint8_t *pixels = mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED)
        abort();
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = GB_RENDER_CONTROL; i < size; ++i)
        hash = (hash ^ pixels[i]) * UINT64_C(1099511628211);
    qsort(samples, 64, sizeof(*samples), compare);
    printf("%ux%u run=%u distinct=%u p50=%" PRIu64 "ns p95=%" PRIu64 "ns p99=%" PRIu64
           "ns hash=%016" PRIx64 "\n",
           cols, rows, run, (unsigned)distinct, samples[31], samples[60], samples[63], hash);
    munmap((void *)pixels, size);
    close(fd);
    gb_paint_frame_release(frame);
    if (w.refs)
        abort();
    free((void *)w.bytes.data);
}
int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--widget-validation")) {
        benchmark_validation("ordered-ascii", false, false);
        benchmark_validation("overlapping-utf8", true, false);
        benchmark_validation("overlap-unused-invalid", true, true);
        return 0;
    }
    const char *strings[] = {"11:42:37 UTC", "Media player  ·  Jean Sibelius  —  Symphony No. 5"};
    uint8_t family[13];
    gb_put_u32(family, 9);
    memcpy(family + 4, "Noto Sans", 9);
    struct gb_renderer *renderer = nullptr;
    if (gb_renderer_create(&renderer, 16 << 20))
        return 1;
    if (argc == 2 && !strcmp(argv[1], "--widgets")) {
        benchmark_widget(renderer, 80, 24, 80, false);
        benchmark_widget(renderer, 160, 36, 1, false);
        benchmark_widget(renderer, 240, 52, 1, false);
        benchmark_widget(renderer, 160, 36, 4, true);
        gb_renderer_destroy(renderer);
        return 0;
    }
    if (argc != 1)
        return 1;
    uint64_t sequence = 0;
    for (unsigned k = 0; k < 2; ++k)
        for (unsigned lcd = 0; lcd < 2; ++lcd) {
            uint32_t w = k ? 480 : 128, h = 32;
            int fd = memfd_create("text-bench", MFD_CLOEXEC);
            size_t capacity = GB_RENDER_CONTROL + w * h * 4;
            if (fd < 0 || ftruncate(fd, (off_t)capacity))
                return 1;
            struct gb_text_style st = gb_text_style_default();
            st.families = (struct gb_bytes){family, sizeof(family)};
            st.size = 18;
            st.foreground = 0xff172032;
            st.edging = lcd ? GB_TEXT_EDGING_SUBPIXEL : GB_TEXT_EDGING_GRAYSCALE;
            struct gb_text_geometry g = {.identity = 1,
                                         .width = w,
                                         .height = h,
                                         .pixel_width = w,
                                         .pixel_height = h,
                                         .stride = w * 4,
                                         .scale = 120,
                                         .background = 0xffe0dacc};
            uint32_t prefix = 0, n = (uint32_t)strlen(strings[k]);
            if (gb_text_prefix_size(&st, &prefix))
                return 1;
            uint8_t *job = malloc(prefix + n);
            if (!job)
                return 1;
            if (gb_text_prefix_write(&st, n, job, prefix, &prefix) || gb_text_place(job, &g) ||
                gb_text_place_subpixel(job, GB_SUBPIXEL_HORIZONTAL_RGB))
                return 1;
            memcpy(job + prefix, strings[k], n);
            uint64_t samples[1000];
            for (int i = -40; i < 1000; ++i) {
                uint32_t unresolved = 0;
                uint64_t start = clock_ns();
                if (gb_renderer_execute(renderer, fd, capacity, job, prefix + n, ++sequence,
                                        &unresolved) ||
                    unresolved)
                    return 1;
                if (i >= 0)
                    samples[i] = clock_ns() - start;
            }
            qsort(samples, 1000, sizeof(*samples), compare);
            printf("%s %s p50=%" PRIu64 "ns p99=%" PRIu64 "ns\n", k ? "title" : "clock",
                   lcd ? "LCD" : "gray", samples[499], samples[989]);
            free(job);
            close(fd);
        }
    gb_renderer_destroy(renderer);
    return 0;
}
