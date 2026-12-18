#define _GNU_SOURCE
#include <blake3.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/fs.h>
#include <linux/fsverity.h>
#include <openssl/evp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
static void die(const char *s)
{
    perror(s);
    exit(1);
}
static uint64_t ns(clockid_t id)
{
    struct timespec t;
    if (clock_gettime(id, &t))
        die("clock");
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
static void read_at(int fd, void *buf, size_t n, off_t pos)
{
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, (char *)buf + got, n - got, pos + got);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            die("pread");
        got += r;
    }
    return;
}
static void write_at(int fd, void *data, size_t n, off_t pos)
{
    size_t done = 0;
    while (done < n) {
        ssize_t w = pwrite(fd, (char *)data + done, n - done, pos + done);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            die("pwrite");
        done += w;
    }
}
static unsigned residency(int fd, size_t length)
{
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0)
        die("page size");
    size_t pages = length / (size_t)page + (length % (size_t)page != 0);
    unsigned char *res = malloc(pages);
    void *p = mmap(0, length, PROT_NONE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED || !res || mincore(p, length, res))
        die("mincore");
    unsigned found = 0;
    for (size_t i = 0; i < pages; ++i)
        found += res[i] & 1;
    munmap(p, length);
    free(res);
    return found;
}
int main(int argc, char **argv)
{
    if (argc != 7) {
        fprintf(stderr,
                "usage: %s METHOD NONEMPTY_FILE TEMP_DIRECTORY CHUNK_BYTES COLD REPETITIONS\n",
                argv[0]);
        return 2;
    }
    const char *method = argv[1], *path = argv[2], *tempdir = argv[3];
    size_t chunk = strtoull(argv[4], 0, 0);
    int cold = atoi(argv[5]), reps = atoi(argv[6]);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        die("open");
    struct stat s;
    if (fstat(fd, &s))
        die("stat");
    if (s.st_size <= 0 || !chunk || reps <= 0)
        return 2;
    size_t length = s.st_size;
    int disk = strstr(method, "disk") != 0, consume = strstr(method, "consume") != 0;
    int threaded = strstr(method, "parallel") != 0;
    int equal = !strcmp(method, "equal"), raw = !strcmp(method, "none"),
        sha = strstr(method, "sha256") != 0, blake = strstr(method, "blake3") != 0,
        snapshot = strstr(method, "snapshot") != 0, mem = strstr(method, "memfd") != 0,
        mapped = strstr(method, "mapped") != 0, clone = strstr(method, "reflink") != 0,
        dual = strstr(method, "twice") != 0;
#if !defined(BLAKE3_USE_TBB)
    if (threaded) {
        fputs("linked BLAKE3 has no TBB support\n", stderr);
        return 4;
    }
#endif
    if (!equal && !raw && !sha && !blake)
        return 3;
    unsigned char *previous = NULL, *scratch = malloc(chunk);
    if (!scratch)
        die("malloc");
    if (equal) {
        previous = malloc(length);
        if (!previous)
            die("previous");
        read_at(fd, previous, length, 0);
    }
    if (!cold)
        for (size_t at = 0; at < length; at += chunk)
            read_at(fd, scratch, length - at < chunk ? length - at : chunk, at);
    /* Record extent residency before each repetition. The equality control keeps
     * one complete source image live outside its comparison loops. */
    /* Fetch provider once, as an initialized image service does. Create a per-operation context. */
    EVP_MD *md = sha ? EVP_MD_fetch(NULL, "SHA256", NULL) : NULL;
    if (sha && !md)
        die("EVP_MD_fetch");
    unsigned char result[32] = {};
    for (int rep = 0; rep < reps; ++rep) {
        if (cold) {
            if (posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED))
                die("fadvise");
        }
        unsigned resident = residency(fd, length);
        uint64_t a = ns(CLOCK_MONOTONIC_RAW), q = ns(CLOCK_THREAD_CPUTIME_ID),
                 process_start = ns(CLOCK_PROCESS_CPUTIME_ID);
        unsigned char *data = NULL;
        int backing = -1;
        for (int pass = 0; pass <= dual; ++pass) {
            int save = (!dual || pass) && (snapshot || mem || mapped || clone || disk);
            if (save && clone) {
                backing = open(tempdir, O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
                if (backing < 0 || ioctl(backing, FICLONE, fd))
                    die("FICLONE");
            }
            if (save && disk) {
                backing = open(tempdir, O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
                if (backing < 0)
                    die("disk temp");
            }
            if (save && snapshot) {
                data =
                    mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
                if (data == MAP_FAILED)
                    die("anonymous snapshot");
            }
            if (save && (mem || mapped)) {
                backing = memfd_create("encoded-image", MFD_CLOEXEC | MFD_ALLOW_SEALING);
                if (backing < 0)
                    die("memfd");
                if (mapped) {
                    if (ftruncate(backing, length))
                        die("ftruncate");
                    data = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, backing, 0);
                    if (data == MAP_FAILED)
                        die("memfd mapping");
                }
            }
            blake3_hasher b;
            EVP_MD_CTX *ctx = sha ? EVP_MD_CTX_new() : NULL;
            if (sha && (!ctx || !EVP_DigestInit_ex(ctx, md, NULL)))
                die("SHA256 init");
            if (blake)
                blake3_hasher_init(&b);
            for (size_t at = 0; at < length; at += chunk) {
                size_t n = length - at < chunk ? length - at : chunk;
                unsigned char *dst = data ? data + at : scratch;
                read_at(save && clone ? backing : fd, dst, n, at);
                if (sha && !EVP_DigestUpdate(ctx, dst, n))
                    die("SHA256 update");
                if (blake) {
#ifdef BLAKE3_USE_TBB
                    if (threaded)
                        blake3_hasher_update_tbb(&b, dst, n);
                    else
#endif
                        blake3_hasher_update(&b, dst, n);
                }
                if (equal && memcmp(previous + at, dst, n))
                    die("comparison");
                if (save && (mem || disk))
                    write_at(backing, dst, n, at);
            }
            if (sha) {
                if (!EVP_DigestFinal_ex(ctx, result, NULL))
                    die("SHA256 final");
                EVP_MD_CTX_free(ctx);
            }
            if (blake)
                blake3_hasher_finalize(&b, result, 32);
            if (save && mapped) {
                munmap(data, length);
                data = NULL;
            }
            if (save && (mem || mapped) &&
                fcntl(backing, F_ADD_SEALS,
                      F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL))
                die("seal");
        }
        if (consume && backing >= 0) {
            for (size_t at = 0; at < length; at += chunk) {
                size_t n = length - at < chunk ? length - at : chunk;
                read_at(backing, scratch, n, at);
            }
        }
        if (data)
            munmap(data, length);
        if (backing != -1)
            close(backing);
        q = ns(CLOCK_THREAD_CPUTIME_ID) - q;
        a = ns(CLOCK_MONOTONIC_RAW) - a;
        uint64_t process_ns = ns(CLOCK_PROCESS_CPUTIME_ID) - process_start;
        char hex[65];
        for (size_t i = 0; i < 32; ++i)
            snprintf(hex + 2 * i, 3, "%02x", result[i]);
        printf("%s,%zu,%d,%zu,%u,%d,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%s\n", method, length, cold,
               chunk, resident, rep, a, q, process_ns, hex);
    }
    EVP_MD_free(md);
    free(previous);
    free(scratch);
    close(fd);
    return 0;
}
