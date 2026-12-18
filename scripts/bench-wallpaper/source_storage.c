#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "source/content.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/fsverity.h>
#include <linux/magic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>
static void need(bool ok, const char *what)
{
    if (!ok) {
        perror(what);
        exit(2);
    }
}
static void fixture(const char *dir)
{
    char path[128];
    snprintf(path, sizeof path, "%s/contract.png", dir);
    char pixels[8192], blue[8192];
    memset(pixels, 67, sizeof pixels);
    memset(blue, 99, sizeof blue);
    int base = open(dir, O_RDONLY | O_DIRECTORY), rw = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    need(base >= 0 && rw >= 0, "fd");
    need(write(rw, pixels, sizeof pixels) == sizeof pixels, "write");
    need(!fsync(rw), "fsync");
    int a = open(path, O_RDONLY);
    need(a >= 0, "open src");
    struct gb_content_id file, memory, snapshot, untouched;
    memset(&untouched, 0xa5, sizeof untouched);
    struct gb_content_id sentinel = untouched;
    gb_content_memory(pixels, sizeof pixels, &memory);
    need(!gb_content_identify(a, sizeof pixels, &file) && !memcmp(&file, &memory, sizeof file),
         "raw memory digest");
    need(gb_content_identify(a, sizeof pixels - 1, &untouched) == -EFBIG &&
             !memcmp(&untouched, &sentinel, sizeof sentinel),
         "read bound");
    need(gb_content_snapshot(a, base, sizeof pixels - 1, &untouched) == -EFBIG &&
             !memcmp(&untouched, &sentinel, sizeof sentinel),
         "copy bound");
    int snap = gb_content_snapshot(a, base, sizeof pixels, &snapshot);
    need(snap >= 0 && !memcmp(&snapshot, &memory, sizeof memory), "snap");
    struct statfs fs;
    need(!fstatfs(snap, &fs), "fstatfs");
    int seals = fcntl(snap, F_GET_SEALS);
    need(fs.f_type == BTRFS_SUPER_MAGIC || fs.f_type == EXT4_SUPER_MAGIC ||
             (seals >= 0 && (seals & (F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK)) ==
                                (F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK)),
         "private backing");
    need(pwrite(rw, blue, sizeof blue, 0) == sizeof blue && !fsync(rw), "rewrite");
    need(!close(rw), "close");
    char test[8192];
    need(read(snap, test, sizeof test) == sizeof test && !memcmp(test, pixels, sizeof test),
         "snapshot isolation");
    need(!gb_content_identify(a, sizeof pixels, &file) && memcmp(&file, &memory, sizeof file),
         "raw changed");
    close(snap);
    printf("SOURCE_SNAPSHOT %s backing=%lx seals=%x stable=1 limit=1\n", dir,
           (unsigned long)fs.f_type, seals);
    struct fsverity_enable_arg arg = {
        .version = 1, .hash_algorithm = FS_VERITY_HASH_ALG_SHA256, .block_size = 4096};
    int on = ioctl(a, FS_IOC_ENABLE_VERITY, &arg);
    if (!on) {
        struct gb_content_id vid, copyid;
        need(!gb_content_identify(a, sizeof pixels, &vid) && memcmp(&vid, &file, sizeof vid),
             "verity domain");
        need(lseek(a, 13, SEEK_SET) == 13, "seek");
        int certified = gb_content_snapshot(a, base, sizeof pixels, &copyid);
        need(certified >= 0 && !memcmp(&vid, &copyid, sizeof vid), "verity id");
        need(read(certified, test, sizeof test) == sizeof test && !memcmp(test, blue, sizeof test),
             "verity bytes");
        int failed = open(path, O_WRONLY);
        need(failed < 0, "verity read-only");
        printf("SOURCE_VERITY %s identifier=1 private_source=1 write_errno=%d\n", dir, errno);
        close(certified);
    } else
        printf("SOURCE_VERITY %s skipped=%d\n", dir, errno);
    close(a);
    close(base);
    unlink(path);
}
int main(int ac, char **av)
{
    for (int i = 1; i < ac; i++)
        fixture(av[i]);
    return 0;
}
