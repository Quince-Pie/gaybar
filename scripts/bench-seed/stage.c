#include "system/publication.h"
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static uint64_t ticks(clockid_t clock)
{
    struct timespec ts;
    return clock_gettime(clock, &ts) == 0 ? (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec : 0;
}

int main(int argc, char **argv)
{
    if (argc != 3)
        return 2;
    uint64_t start = ticks(CLOCK_MONOTONIC), cpu = ticks(CLOCK_PROCESS_CPUTIME_ID);
    int source = open(argv[1], O_RDONLY | O_CLOEXEC);
    int dir = open(argv[2], O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    struct stat s, dst;
    if (source < 0 || dir < 0 || fstat(source, &s))
        return 2;
    bool from_source = false;
    struct gb_pending_file file;
    int r = gb_pending_open(&file, dir);
    if (!r)
        r = gb_pending_copy_seed(&file, source, s.st_size, &from_source);
    if (!r)
        r = gb_pending_sync(&file);
    if (!r)
        r = gb_pending_publish(&file, "prepared", false);
    if (!r)
        r = gb_directory_sync(dir);
    if (!r && fstat(file.fd, &dst))
        r = -1;
    gb_pending_discard(&file);
    close(source);
    close(dir);
    struct rusage usage;
    if (r || getrusage(RUSAGE_SELF, &usage)) {
        fprintf(stderr, "stage %d source=%d\n", r, from_source);
        return 1;
    }
    printf("%" PRIu64 " %" PRIu64 " %ld %jd\n", ticks(CLOCK_MONOTONIC) - start,
           ticks(CLOCK_PROCESS_CPUTIME_ID) - cpu, usage.ru_maxrss, (intmax_t)dst.st_blocks);
    return 0;
}
