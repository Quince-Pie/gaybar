/* Drive the real eviction scan across two atomic variable-size replacements. */
#include "fixture.h"
#include <dirent.h>

static int witness = -1, proceed = -1;
static const char *hold_name;
int __real_fstatat(int directory, const char *name, struct stat *info, int flags);
int __wrap_fstatat(int directory, const char *name, struct stat *info, int flags);
int __wrap_fstatat(int directory, const char *name, struct stat *info, int flags)
{
    int r = __real_fstatat(directory, name, info, flags);
    if (!r && hold_name && !strcmp(hold_name, name)) {
        hold_name = nullptr;
        char b = 1;
        assert(write(witness, &b, 1) == 1 && read(proceed, &b, 1) == 1);
    }
    return r;
}
static unsigned first_key(int dir, char names[2][69])
{
    int fd = openat(dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(fd >= 0);
    DIR *s = fdopendir(fd);
    assert(s);
    unsigned k = 2;
    struct dirent *e;
    while ((e = readdir(s))) {
        if (!strcmp(e->d_name, names[0])) {
            k = 0;
            break;
        }
        if (!strcmp(e->d_name, names[1])) {
            k = 1;
            break;
        }
    }
    assert(k < 2 && !closedir(s));
    return k;
}
int main(int argc, char **argv)
{
    assert(argc == 2 || argc == 3);
    bool expect_stale = argc == 3 && !strcmp(argv[2], "--expect-stale");
    int dir = open(argv[1], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(dir >= 0);
    struct gb_artifact_identity ids[2];
    int small[2], large[2];
    char names[2][69];
    for (unsigned i = 0; i < 2; i++) {
        small[i] = fixture_artifact(i, 4096, 10 + i, &ids[i]);
        large[i] = fixture_artifact(i, 16384, 50 + i, &ids[i]);
        gb_artifact_name(ids[i].key, names[i]);
        assert(!gb_cache_publish(dir, &ids[i], small[i]));
    }
    unsigned a = first_key(dir, names), b = 1 - a;
    /* Initialize the chosen inode in place before admitting any cache operation.
     * Replacing the name here rotates tmpfs directory enumeration order. */
    assert(!fchmodat(dir, names[b], 0600, 0));
    int init = openat(dir, names[b], O_WRONLY | O_TRUNC | O_CLOEXEC);
    assert(init >= 0);
    char buffer[32768];
    ssize_t read_size = pread(large[b], buffer, sizeof(buffer), 0);
    assert(read_size > 0 && read_size < (ssize_t)sizeof(buffer));
    assert(write(init, buffer, (size_t)read_size) == read_size && !fchmod(init, 0400) &&
           !close(init));
    assert(first_key(dir, names) == a);
    struct stat small_st, large_st;
    assert(!fstat(small[a], &small_st) && !fstat(large[b], &large_st));
    uint64_t limit = 2 * (uint64_t)small_st.st_size;
    assert((uint64_t)large_st.st_size > limit);
    struct timespec age[2] = {{.tv_sec = 1}, {.tv_sec = 1}};
    assert(!utimensat(dir, names[b], age, 0));
    int start[2], resume[2], out[2];
    assert(!pipe2(start, O_CLOEXEC) && !pipe2(resume, O_CLOEXEC) && !pipe2(out, O_CLOEXEC));
    pid_t ev = fork();
    assert(ev >= 0);
    if (!ev) {
        hold_name = names[a];
        witness = start[1];
        proceed = resume[0];
        uint64_t files = 0;
        assert(!gb_cache_evict(dir, limit, nullptr, &files, nullptr));
        assert(write(out[1], &files, sizeof(files)) == sizeof(files));
        _exit(0);
    }
    char signal = 0;
    assert(read(start[0], &signal, 1) == 1);
    int fresh = openat(dir, ".", O_DIRECTORY | O_CLOEXEC);
    assert(fresh >= 0);
    bool protected = flock(fresh, LOCK_EX | LOCK_NB) < 0;
    assert(protected ? errno == EWOULDBLOCK : !flock(fresh, LOCK_UN));
    assert(!close(fresh));
    pid_t publisher = fork();
    assert(publisher >= 0);
    if (!publisher) {
        assert(!gb_cache_publish(dir, &ids[a], large[a]) &&
               !gb_cache_publish(dir, &ids[b], small[b]));
        _exit(0);
    }
    int status;
    if (!protected)
        assert(waitpid(publisher, &status, 0) == publisher && WIFEXITED(status) &&
               !WEXITSTATUS(status));
    assert(write(resume[1], &signal, 1) == 1);
    uint64_t removed;
    assert(read(out[0], &removed, sizeof(removed)) == sizeof(removed));
    assert(waitpid(ev, &status, 0) == ev && WIFEXITED(status) && !WEXITSTATUS(status));
    if (protected)
        assert(waitpid(publisher, &status, 0) == publisher && WIFEXITED(status) &&
               !WEXITSTATUS(status));
    printf("simultaneous valid sizes always exceed limit; removed %llu; protected admission %d\n",
           (unsigned long long)removed, protected);
    assert(removed == (expect_stale ? 0 : 1));
    assert(restore_marker(dir, &ids[a]) == 50 + (int)a &&
           restore_marker(dir, &ids[b]) == 10 + (int)b);
    for (unsigned i = 0; i < 2; i++)
        assert(!unlinkat(dir, names[i], 0) && !close(small[i]) && !close(large[i]));
    assert(!close(dir));
}
