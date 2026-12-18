#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#include <vips/vips.h>

struct job {
    const char *input, *destination;
    unsigned width, height;
    int streaming, crop;
    double construction_ms, evaluation_ms;
};

static uint64_t nanoseconds(void)
{
    struct timespec value;
    assert(clock_gettime(CLOCK_MONOTONIC_RAW, &value) == 0);
    return (uint64_t)value.tv_sec * UINT64_C(1000000000) + (uint64_t)value.tv_nsec;
}

static double cpu_ms(const struct rusage *usage)
{
    return (usage->ru_utime.tv_sec + usage->ru_stime.tv_sec) * 1000.0 +
           (usage->ru_utime.tv_usec + usage->ru_stime.tv_usec) / 1000.0;
}

struct crop_sink {
    VipsRect roi;
    unsigned char *dest;
    size_t stride;
    int source_bands, dest_bands;
};

static void pack_disjoint(unsigned char *restrict dest, const unsigned char *restrict src,
                          size_t count)
{
    for (size_t i = 0; i < count; i++) {
        dest[i * 4] = src[i * 3];
        dest[i * 4 + 1] = src[i * 3 + 1];
        dest[i * 4 + 2] = src[i * 3 + 2];
        dest[i * 4 + 3] = 255;
    }
}

static void expand_tail(unsigned char *dest, size_t count)
{
    const unsigned char *src = dest + count;
    while (count >= 4) {
        size_t step = count / 4;
        pack_disjoint(dest, src, step);
        dest += step * 4;
        src += step * 3;
        count -= step;
    }
    while (count) {
        unsigned char rgba[4];
        memcpy(rgba, src, 3);
        rgba[3] = 255;
        memcpy(dest, rgba, 4);
        dest += 4;
        src += 3;
        --count;
    }
}
static int write_intersection(VipsRegion *region, VipsRect *area, void *data)
{
    struct crop_sink *sink = data;
    VipsRect part;
    vips_rect_intersectrect(&sink->roi, area, &part);
    if (vips_rect_isempty(&part))
        return 0;
    int nx = part.left - sink->roi.left;
    size_t offset = (size_t)nx * sink->dest_bands;
    for (int row = part.top; row < part.top + part.height; row++) {
        unsigned char *dst = sink->dest + (size_t)(row - sink->roi.top) * sink->stride + offset;
        const unsigned char *src = VIPS_REGION_ADDR(region, part.left, row);
        if (sink->source_bands == sink->dest_bands)
            memcpy(dst, src, (size_t)part.width * sink->dest_bands);
        else {
            for (int x = 0; x < part.width; ++x) {
                dst[4 * x + 0] = src[3 * x + 0];
                dst[4 * x + 1] = src[3 * x + 1];
                dst[4 * x + 2] = src[3 * x + 2];
                dst[4 * x + 3] = 255;
            }
        }
    }
    return 0;
}

static int write_tile(VipsRegion *region, void *sequence, void *a, void *b, gboolean *stop)
{
    (void)sequence;
    (void)b;
    (void)stop;
    return write_intersection(region, &region->valid, a);
}

static int fixed_region(VipsImage *raw, struct job *j, VipsImage **frame, VipsRect *crop)
{
    int swap = vips_image_get_orientation_swap(raw);
    int page_height = vips_image_get_page_height(raw);
    uint64_t iw = swap ? page_height : raw->Xsize, ih = swap ? raw->Xsize : page_height;
    uint64_t cw = j->width, ch = j->height;
    if (cw * ih > ch * iw)
        ch = (cw * ih + iw - 1) / iw;
    else
        cw = (ch * iw + ih - 1) / ih;
    if (cw > (uint64_t)VIPS_MAX_COORD || ch > (uint64_t)VIPS_MAX_COORD)
        return -1;
    if (vips_thumbnail_image(raw, frame, (int)cw, "height", (int)ch, "size", VIPS_SIZE_BOTH,
                             "linear", TRUE, "output_profile", "srgb", NULL))
        return -1;
    *crop = (VipsRect){.width = (int)j->width, .height = (int)j->height};
    int dx = (*frame)->Xsize - crop->width, dy = (*frame)->Ysize - crop->height;
    if (dx < 0 || dy < 0)
        return -1;
    if (j->crop == VIPS_INTERESTING_HIGH) {
        crop->left = dx;
        crop->top = dy;
    } else if (j->crop == VIPS_INTERESTING_CENTRE) {
        crop->left = dx / 2;
        crop->top = dy / 2;
    }
    return 0;
}

static void *prepare(void *data)
{
    struct job *job = data;
    int source_fd = open(job->input, O_RDONLY | O_CLOEXEC);
    int dest_fd = open(job->destination, O_RDWR | O_CLOEXEC | O_CREAT | O_EXCL, 0600);
    size_t bytes = (size_t)job->width * job->height * 4;
    assert(source_fd >= 0 && dest_fd >= 0 && posix_fallocate(dest_fd, 0, (off_t)bytes) == 0);
    void *pixels = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, dest_fd, 0);
    assert(pixels != MAP_FAILED);
    madvise(pixels, bytes, MADV_SEQUENTIAL);
    uint64_t start = nanoseconds();
    VipsSource *source = vips_source_new_from_descriptor(source_fd);
    VipsImage *thumb, *rgb, *rgba;
    struct crop_sink sink = {
        .dest = pixels, .stride = (size_t)job->width * 4, .source_bands = 4, .dest_bands = 4};
    {
        VipsImage *raw = vips_image_new_from_source(source, "fail_on=truncated", "access",
                                                    VIPS_ACCESS_SEQUENTIAL, NULL);
        if (!raw)
            vips_error_exit("load input");
        const char *loader = NULL;
        if (vips_image_get_typeof(raw, "vips-loader"))
            assert(!vips_image_get_string(raw, "vips-loader", &loader));
        if (loader &&
            (g_str_has_prefix(loader, "svgload") || g_str_has_prefix(loader, "pdfload"))) {
            double scale = fmax((double)job->width / raw->Xsize, (double)job->height / raw->Ysize);
            scale = fmax(scale, 1.0 / MIN(raw->Xsize, raw->Ysize));
            if (scale != 1.0) {
                g_clear_object(&raw);
                raw = vips_image_new_from_source(source, "fail_on=truncated", "access",
                                                 VIPS_ACCESS_SEQUENTIAL, "scale", scale, NULL);
                if (!raw)
                    vips_error_exit("vector rerasterization");
            }
        }
        VipsImage *effective = raw, *profile = NULL, *linear = NULL, *matte = NULL;
        bool alpha = vips_image_hasalpha(raw);
        if (alpha || raw->Bands == 1) {
            if (vips_image_get_typeof(raw, VIPS_META_ICC_NAME) && raw->Coding == VIPS_CODING_NONE &&
                (raw->BandFmt == VIPS_FORMAT_UCHAR || raw->BandFmt == VIPS_FORMAT_USHORT)) {
                if (vips_icc_import(raw, &profile, "embedded", TRUE, "pcs", VIPS_PCS_XYZ, NULL))
                    vips_error_exit("ICC");
                effective = profile;
            }
            if (vips_colourspace(effective, &linear, VIPS_INTERPRETATION_scRGB, NULL))
                vips_error_exit("linear");
            effective = linear;
            if (alpha) {
                if (vips_flatten(linear, &matte, NULL))
                    vips_error_exit("matte");
                effective = matte;
            }
            vips_image_remove(effective, VIPS_META_ICC_NAME);
        }
        int status =
            job->streaming
                ? fixed_region(effective, job, &thumb, &sink.roi)
                : vips_thumbnail_image(effective, &thumb, (int)job->width, "height",
                                       (int)job->height, "crop", job->crop, "size", VIPS_SIZE_BOTH,
                                       "linear", TRUE, "output_profile", "srgb", NULL);
        if (status)
            vips_error_exit("thumbnail");
        g_clear_object(&matte);
        g_clear_object(&linear);
        g_clear_object(&profile);
        g_clear_object(&raw);
    }
    if (vips_colourspace(thumb, &rgb, VIPS_INTERPRETATION_sRGB, NULL))
        vips_error_exit("colourspace");
    g_object_unref(thumb);
    assert(rgb->Bands == 3 && rgb->BandFmt == VIPS_FORMAT_UCHAR);
    int method = job->streaming;
    if ((method == 4 || method == 5) && rgb->Xsize == (int)job->width &&
        rgb->Ysize == (int)job->height)
        method = 0;
    uint64_t constructed = nanoseconds();
    int error;
    if (method == 4 || method == 5 || method == 6) {
        sink.source_bands = 3;
        unsigned char *compact = NULL;
        if (method == 5 || method == 6) {
            if (method == 5)
                compact = g_malloc_n((size_t)job->width * job->height, 3);
            sink.dest =
                method == 5 ? compact : (unsigned char *)pixels + (size_t)job->width * job->height;
            sink.dest_bands = 3;
            sink.stride = (size_t)job->width * 3;
        }
        error = vips_sink(rgb, NULL, write_tile, NULL, &sink, NULL);
        g_object_unref(rgb);
        if (method == 5 && !error) {
            VipsImage *foreign = vips_image_new_from_memory(pixels, bytes, (int)job->width,
                                                            (int)job->height, 4, VIPS_FORMAT_UCHAR);
            VipsImage *small =
                vips_image_new_from_memory(compact, (size_t)job->width * job->height * 3,
                                           (int)job->width, (int)job->height, 3, VIPS_FORMAT_UCHAR);
            assert(foreign && small && !vips_addalpha(small, &rgba, NULL));
            error = vips_image_write(rgba, foreign);
            g_object_unref(rgba);
            g_object_unref(small);
            g_object_unref(foreign);
        }
        if (method == 6 && !error)
            expand_tail(pixels, (size_t)job->width * job->height);
        g_free(compact);
    } else {
        if (vips_addalpha(rgb, &rgba, NULL))
            vips_error_exit("alpha");
        g_object_unref(rgb);
        if (method == 1)
            error = vips_sink(rgba, NULL, write_tile, NULL, &sink, NULL);
        else if (method == 2)
            error = vips_sink_disc(rgba, write_intersection, &sink);
        else {
            if (method == 3) {
                VipsImage *box;
                if (vips_extract_area(rgba, &box, sink.roi.left, sink.roi.top, sink.roi.width,
                                      sink.roi.height, NULL))
                    vips_error_exit("lazy crop");
                g_object_unref(rgba);
                rgba = box;
            }
            VipsImage *foreign = vips_image_new_from_memory(pixels, bytes, (int)job->width,
                                                            (int)job->height, 4, VIPS_FORMAT_UCHAR);
            assert(foreign);
            error = vips_image_write(rgba, foreign);
            g_object_unref(foreign);
        }
        g_object_unref(rgba);
    }
    if (error)
        vips_error_exit("pixel sink");
    uint64_t done = nanoseconds();
    job->construction_ms = (constructed - start) / 1e6;
    job->evaluation_ms = (done - constructed) / 1e6;
    g_object_unref(source);
    munmap(pixels, bytes);
    close(source_fd);
    close(dest_fd);
    vips_thread_shutdown();
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "--stack")) {
        assert(!VIPS_INIT(argv[0]));
        VipsImage *first = vips_image_new_from_file(argv[2], NULL), *second, *both;
        assert(first && !vips_invert(first, &second, NULL) &&
               !vips_join(first, second, &both, VIPS_DIRECTION_VERTICAL, NULL));
        vips_image_set_int(both, VIPS_META_PAGE_HEIGHT, first->Ysize);
        vips_image_set_int(both, VIPS_META_N_PAGES, 2);
        assert(!vips_image_write_to_file(both, argv[3], NULL));
        g_object_unref(first);
        g_object_unref(second);
        g_object_unref(both);
        vips_shutdown();
        return 0;
    }

    if (argc != 7 && argc != 11) {
        fprintf(stderr,
                "usage: %s THREADS full|stream|disc|lazy|rgb|compact|inplace INPUT "
                "W H OUTPUT [INPUT W H "
                "OUTPUT]\n",
                argv[0]);
        return 2;
    }
    int threads = atoi(argv[1]);
    assert(threads > 0 &&
           (!strcmp(argv[2], "full") || !strcmp(argv[2], "stream") || !strcmp(argv[2], "disc") ||
            !strcmp(argv[2], "lazy") || !strcmp(argv[2], "rgb") || !strcmp(argv[2], "compact") ||
            !strcmp(argv[2], "inplace")));
    assert(!VIPS_INIT(argv[0]));
    vips_cache_set_max(0);
    vips_cache_set_max_mem(0);
    vips_cache_set_max_files(0);
    vips_concurrency_set(threads);
    struct job jobs[2] = {0};
    pthread_t workers[2];
    int count = (argc - 3) / 4;
    struct rusage before, after;
    assert(!getrusage(RUSAGE_SELF, &before));
    uint64_t start = nanoseconds();
    for (int i = 0; i < count; ++i) {
        char **a = argv + 3 + 4 * i;
        jobs[i] =
            (struct job){.input = a[0],
                         .destination = a[3],
                         .width = (unsigned)atoi(a[1]),
                         .height = (unsigned)atoi(a[2]),
                         .streaming = !strcmp(argv[2], "inplace")   ? 6
                                      : !strcmp(argv[2], "rgb")     ? 4
                                      : !strcmp(argv[2], "compact") ? 5
                                      : !strcmp(argv[2], "stream")  ? 1
                                      : !strcmp(argv[2], "disc")    ? 2
                                      : !strcmp(argv[2], "lazy")    ? 3
                                                                    : 0,
                         .crop = getenv("FIXED_CROP") && !strcmp(getenv("FIXED_CROP"), "low")
                                     ? VIPS_INTERESTING_LOW
                                 : getenv("FIXED_CROP") && !strcmp(getenv("FIXED_CROP"), "high")
                                     ? VIPS_INTERESTING_HIGH
                                     : VIPS_INTERESTING_CENTRE};
        assert(jobs[i].width && jobs[i].height &&
               !pthread_create(&workers[i], NULL, prepare, &jobs[i]));
    }
    for (int i = 0; i < count; ++i)
        assert(!pthread_join(workers[i], NULL));
    uint64_t end = nanoseconds();
    assert(!getrusage(RUSAGE_SELF, &after));
    printf("{\"wall_ms\":%.6f,\"cpu_ms\":%.6f,\"rss_kib\":%ld,\"jobs\":[", (end - start) / 1e6,
           cpu_ms(&after) - cpu_ms(&before), after.ru_maxrss);
    for (int i = 0; i < count; ++i)
        printf("%s{\"construct_ms\":%.6f,\"evaluate_ms\":%.6f}", i ? "," : "",
               jobs[i].construction_ms, jobs[i].evaluation_ms);
    puts("]}");
    vips_shutdown();
    return 0;
}
