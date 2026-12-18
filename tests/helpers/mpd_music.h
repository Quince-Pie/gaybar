#ifndef GAYBAR_TEST_MPD_MUSIC_H
#define GAYBAR_TEST_MPD_MUSIC_H
#include "../support.h"
#include "worker/wire.h"
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void mpd_music(int root, const uint8_t *cover, size_t length)
{
    CHECK(!mkdirat(root, "music", 0700));
    int fd = openat(root, "music/fixture.wav", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    enum { DATA = 8000 * 40 * 2 };
    uint8_t header[44] = {};
    memcpy(header, "RIFF", 4);
    gb_put_u32(header + 4, DATA + 36);
    memcpy(header + 8, "WAVEfmt ", 8);
    gb_put_u32(header + 16, 16);
    header[20] = header[22] = 1;
    gb_put_u32(header + 24, 8000);
    gb_put_u32(header + 28, 16000);
    header[32] = 2;
    header[34] = 16;
    memcpy(header + 36, "data", 4);
    gb_put_u32(header + 40, DATA);
    CHECK(write(fd, header, sizeof(header)) == sizeof(header) &&
          !ftruncate(fd, (off_t)sizeof(header) + DATA) && !close(fd));
    fd = openat(root, "music/cover.png", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    CHECK(fd >= 0 && write(fd, cover, length) == (ssize_t)length && !close(fd));
}
#endif
