/* Public-CLI tests can suspend a header alias, encoded capture, or decoder
 * without adding a test mode to the production worker. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static void pause_at(const char *phase, const char *path)
{
    const char *selected = getenv("GB_SOURCE_TEST_PHASE");
    if (!selected || strcmp(selected, phase))
        return;
    if (path) {
        const char *target = getenv("GB_SOURCE_TEST_PATH");
        if (!target || strcmp(target, path))
            return;
    } else {
        char name[16];
        if (pthread_getname_np(pthread_self(), name, sizeof(name)) || strncmp(name, "wrk-", 4))
            return;
    }
    const char *ready = getenv("GB_SOURCE_TEST_READY");
    const char *release = getenv("GB_SOURCE_TEST_RELEASE");
    int marker =
        syscall(SYS_openat, AT_FDCWD, ready, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (marker < 0)
        return;
    close(marker);
    int gate = syscall(SYS_openat, AT_FDCWD, release, O_RDONLY | O_CLOEXEC);
    if (gate >= 0) {
        char token;
        if (read(gate, &token, 1) != 1)
            _exit(125);
        close(gate);
    }
}

static bool needs_mode(int flags)
{
    return (flags & O_CREAT) || ((flags & O_TMPFILE) == O_TMPFILE);
}

int open(const char *path, int flags, ...)
{
    int mode = 0;
    if (needs_mode(flags)) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, int);
        va_end(args);
    }
    pause_at("alias", path);
    int (*next)(const char *, int, ...) = dlsym(RTLD_NEXT, "open");
    return next(path, flags, mode);
}

int openat(int directory, const char *path, int flags, ...)
{
    int mode = 0;
    if (needs_mode(flags)) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, int);
        va_end(args);
    }
    if ((flags & O_TMPFILE) == O_TMPFILE)
        pause_at("capture", NULL);
    int (*next)(int, const char *, int, ...) = dlsym(RTLD_NEXT, "openat");
    return next(directory, path, flags, mode);
}

int memfd_create(const char *name, unsigned flags)
{
    if (name && !strcmp(name, "gaybar-source"))
        pause_at("capture", NULL);
    int (*next)(const char *, unsigned) = dlsym(RTLD_NEXT, "memfd_create");
    return next(name, flags);
}

void *vips_source_new_from_descriptor(int fd)
{
    pause_at("decode", NULL);
    void *(*next)(int) = dlsym(RTLD_NEXT, "vips_source_new_from_descriptor");
    return next(fd);
}
