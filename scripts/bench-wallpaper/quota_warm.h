#ifndef GAYBAR_BENCH_QUOTA_WARM_H
#define GAYBAR_BENCH_QUOTA_WARM_H
#include "cache.h"
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

/* Establish the foreground size and lifetime through real publications. */
static void warm(struct gb_wall_cache *c)
{
    char n[80];
    for (unsigned i = 0; i < 520; ++i) {
        snprintf(n, sizeof(n), "v11-warm-%u.rgba", i);
        int fd = openat(c->directory, n, O_CREAT | O_EXCL | O_RDWR, 0600);
        assert(fd >= 0 && !close(fd));
    }
    for (unsigned i = 0; i < 12; ++i) {
        bool disk;
        int fd = gb_wall_cache_allocate(c, 1, &disk);
        assert(disk && fd >= 0);
        snprintf(n, sizeof(n), "v11-stage-%u.rgba", i);
        gb_wall_cache_publish(c, fd, n, 1);
        assert(!close(fd) && !unlinkat(c->directory, n, 0));
    }
    int fd = openat(c->directory, "v11-warm-0.rgba", O_WRONLY);
    assert(fd >= 0 && !ftruncate(fd, 10) && !close(fd));
    for (unsigned i = 0; i < 520; ++i) {
        snprintf(n, sizeof(n), "v11-warm-%u.rgba", i);
        assert(!unlinkat(c->directory, n, 0));
    }
}

#endif
