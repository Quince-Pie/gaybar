#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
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
    bool direct, full_raster;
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

static int serial_rows(VipsImage *input, unsigned char *destination)
{
    const size_t stride = VIPS_IMAGE_SIZEOF_LINE(input);
    VipsRegion *region = vips_region_new(input);
    if (!region)
        return -1;
    int status = 0;
    for (int y = 0; y < input->Ysize; y += 128) {
        int height = MIN(128, input->Ysize - y);
        VipsRect area = {.top = y, .width = input->Xsize, .height = height};
        if (vips_region_prepare(region, &area)) {
            status = -1;
            break;
        }
        for (int row = y; row < y + height; ++row)
            memcpy(destination + (size_t)row * stride, VIPS_REGION_ADDR(region, 0, row), stride);
    }
    g_object_unref(region);
    return status;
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
    if (job->full_raster) {
        VipsImage *raw = vips_image_new_from_source(source, "fail_on=truncated", "access",
                                                    VIPS_ACCESS_SEQUENTIAL, NULL);
        if (!raw || vips_image_hasalpha(raw) || raw->Bands < 3 ||
            vips_thumbnail_image(raw, &thumb, (int)job->width, "height", (int)job->height, "crop",
                                 VIPS_INTERESTING_CENTRE, "size", VIPS_SIZE_BOTH, "linear", TRUE,
                                 "output_profile", "srgb", NULL))
            vips_error_exit("full raster thumbnail (requires opaque colour raster)");
        g_object_unref(raw);
    } else if (vips_thumbnail_source(source, &thumb, (int)job->width, "height", (int)job->height,
                                     "crop", VIPS_INTERESTING_CENTRE, "linear", TRUE,
                                     "output_profile", "srgb", "option_string", "fail_on=truncated",
                                     NULL)) {
        vips_error_exit("source thumbnail");
    }
    if (vips_colourspace(thumb, &rgb, VIPS_INTERPRETATION_sRGB, NULL))
        vips_error_exit("colourspace");
    g_object_unref(thumb);
    assert(!vips_image_hasalpha(rgb)); /* These diagnostic sources must be opaque. */
    if (vips_addalpha(rgb, &rgba, NULL))
        vips_error_exit("alpha");
    g_object_unref(rgb);
    assert(vips_image_get_width(rgba) == (int)job->width &&
           vips_image_get_height(rgba) == (int)job->height);
    assert(vips_image_get_format(rgba) == VIPS_FORMAT_UCHAR && vips_image_get_bands(rgba) == 4);
    uint64_t constructed = nanoseconds();
    int error;
    if (job->direct) {
        VipsImage *foreign = vips_image_new_from_memory(pixels, bytes, (int)job->width,
                                                        (int)job->height, 4, VIPS_FORMAT_UCHAR);
        assert(foreign);
        error = vips_image_write(rgba, foreign);
        g_object_unref(foreign);
    } else {
        error = serial_rows(rgba, pixels);
    }
    if (error)
        vips_error_exit("pixel sink");
    uint64_t done = nanoseconds();
    job->construction_ms = (constructed - start) / 1e6;
    job->evaluation_ms = (done - constructed) / 1e6;
    g_object_unref(rgba);
    g_object_unref(source);
    munmap(pixels, bytes);
    close(source_fd);
    close(dest_fd);
    vips_thread_shutdown();
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc != 7 && argc != 11) {
        fprintf(stderr,
                "usage: %s THREADS serial|direct|full INPUT W H OUTPUT [INPUT W H "
                "OUTPUT]\n",
                argv[0]);
        return 2;
    }
    int threads = atoi(argv[1]);
    assert(threads > 0 &&
           (!strcmp(argv[2], "serial") || !strcmp(argv[2], "direct") || !strcmp(argv[2], "full")));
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
        jobs[i] = (struct job){.input = a[0],
                               .destination = a[3],
                               .width = (unsigned)atoi(a[1]),
                               .height = (unsigned)atoi(a[2]),
                               .direct = strcmp(argv[2], "serial") != 0,
                               .full_raster = !strcmp(argv[2], "full")};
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
