#include "config/prepared.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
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
int main(int argc, char **argv)
{
    if (argc < 2)
        return 2;
    for (int arg = 1; arg < argc; ++arg) {
        FILE *f = fopen(argv[arg], "rb");
        if (!f || fseek(f, 0, SEEK_END))
            return 1;
        long len = ftell(f);
        if (len < 0 || (unsigned long)len > UINT32_MAX || fseek(f, 0, SEEK_SET))
            return 1;
        void *data = malloc((size_t)len + 1);
        if (!data || fread(data, 1, (size_t)len, f) != (size_t)len || fclose(f))
            return 1;
        uint64_t samples[200];
        for (int i = -20; i < 200; ++i) {
            uint64_t start = clock_ns();
            int fd = -1;
            struct gb_schema_error error;
            int r = gb_declarations_prepare_file(&fd, (struct gb_bytes){data, (uint32_t)len},
                                                 1 << 28, &error);
            if (r) {
                fprintf(stderr, "%s: %s (%d)\n", argv[arg], error.message, r);
                return 1;
            }
            struct gb_declarations *mapped = nullptr;
            if (gb_declarations_map_trusted(&mapped, fd, 1 << 28) || close(fd))
                return 1;
            gb_declarations_destroy(&mapped);
            if (i >= 0)
                samples[i] = clock_ns() - start;
        }
        qsort(samples, 200, sizeof(*samples), compare);
        printf("%s p50=%" PRIu64 "ns p99=%" PRIu64 "ns\n", argv[arg], samples[99], samples[197]);
        free(data);
    }
    return 0;
}
