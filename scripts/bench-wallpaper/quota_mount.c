#include "cache.h"
#include "quota_warm.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>
static void file(const char *p, int n)
{
    int f = open(p, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(f >= 0 && !ftruncate(f, n) && !close(f));
}
static int send_image(struct gb_wall_cache *c, char letter, bool expected)
{
    char n[] = "v11-X.rgba";
    n[4] = letter;
    bool disk;
    int f = gb_wall_cache_allocate(c, 4096, &disk);
    assert(disk && f >= 0);
    assert(pwrite(f, &letter, 1, 0) == 1);
    gb_wall_cache_publish(c, f, n, 4096);
    char v;
    assert(pread(f, &v, 1, 0) == 1 && v == letter);
    int h = gb_wall_cache_read(c, n, 4096);
    if (expected) {
        assert(h >= 0 && read(h, &v, 1) == 1 && v == letter);
        close(h);
    } else
        assert(h < 0);
    return f;
}
static int visible(struct gb_wall_cache *c, char letter)
{
    char n[] = "v11-X.rgba";
    n[4] = letter;
    struct stat st;
    return fstatat(c->directory, n, &st, 0) == 0 ? (int)st.st_size : -1;
}
int main(int argc, char **argv)
{
    assert((argc == 3 || argc == 4) && !chdir(argv[1]));
    char *mode = argv[2];
    bool shared = !strcmp(mode, "shared"), move = !strcmp(mode, "move"), fit = !strcmp(mode, "fit"),
         read_case = !strcmp(mode, "read");
    assert(!mkdir("tree", 0700) && !mkdir("peer", 0700) && !mkdir("unrelated", 0700));
    if (shared) {
        assert(!mount("tree", "tree", NULL, MS_BIND, NULL));
        assert(!mount(NULL, "tree", NULL, MS_SHARED, NULL));
        assert(!mount("tree", "peer", NULL, MS_BIND, NULL));
    }
    assert(!mkdir("tree/cache", 0700));
    file("external", fit ? 12288 : read_case ? 4096 : 16384);
    file("unrelated/v11-A.rgba", 0);
    if (move)
        assert(!mount("external", "unrelated/v11-A.rgba", NULL, MS_BIND, NULL));
    struct gb_wall_cache c = {.directory = open("tree/cache", O_DIRECTORY),
                              .low = 8192,
                              .high = 16384,
                              .publish = PTHREAD_MUTEX_INITIALIZER};
    warm(&c);
    close(send_image(&c, 'A', true));
    close(send_image(&c, 'B', true));
    if (move && argc == 3 && !c.watch) {
        fprintf(stderr, "unrelated file mount disabled cache watch\n");
        return 12;
    }
    const char *dst = shared ? "peer/cache/v11-A.rgba" : "tree/cache/v11-A.rgba";
    assert(!mount(move ? "unrelated/v11-A.rgba" : "external", dst, NULL, move ? MS_MOVE : MS_BIND,
                  NULL));
    assert(visible(&c, 'A') == (fit ? 12288 : read_case ? 4096 : 16384));
    if (read_case) {
        assert(gb_wall_cache_read(&c, "v11-A.rgba", 4096) < 0);
    } else {
        close(send_image(&c, 'C', fit));
        if (fit)
            assert(visible(&c, 'B') < 0 && visible(&c, 'C') == 4096);
        else
            assert(visible(&c, 'B') == 4096 && visible(&c, 'C') < 0);
    }
    assert(!umount(dst));
    assert(visible(&c, 'A') == 4096);
    close(send_image(&c, 'D', true));
    gb_wall_cache_finish(&c);
    close(c.directory);
    if (shared) {
        assert(!umount("peer") && !umount("tree"));
    }
    printf("PASS %s: visible namespace capacity, independent foreign inode, retained decoded FD, "
           "unmount retry\n",
           mode);
}
