#include "fixture.h"

static int notified = -1, resume_on = -1;
static enum { QUIET, AFTER_VERIFY, BEFORE_UNLINK } phase;
static void signal_byte(int fd)
{
    assert(write(fd, "x", 1) == 1);
}
static void wait_byte(int fd)
{
    uint8_t b;
    assert(read(fd, &b, 1) == 1 && b == 'x');
}
static void at_phase(void)
{
    phase = QUIET;
    signal_byte(notified);
    wait_byte(resume_on);
}
int __real_gb_artifact_verify(const void *, size_t, const struct gb_artifact_identity *,
                              struct gb_artifact_view *);
int __wrap_gb_artifact_verify(const void *p, size_t n, const struct gb_artifact_identity *id,
                              struct gb_artifact_view *out)
{
    int result = __real_gb_artifact_verify(p, n, id, out);
    if (result == -ENOEXEC && phase == AFTER_VERIFY)
        at_phase();
    return result;
}
int __real_unlinkat(int, const char *, int);
int __wrap_unlinkat(int directory, const char *path, int flags)
{
    if (phase == BEFORE_UNLINK && strstr(path, ".gba"))
        at_phase();
    return __real_unlinkat(directory, path, flags);
}
static void wait_child(pid_t pid)
{
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
static void damage(int dir, const char *name)
{
    assert(fchmodat(dir, name, 0600, 0) == 0);
    int fd = openat(dir, name, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
    assert(fd >= 0 && pwrite(fd, "x", 1, 0) == 1 && fchmod(fd, 0400) == 0 && close(fd) == 0);
}
static bool exclusive_held(int fd)
{
    if (flock(fd, LOCK_SH | LOCK_NB) < 0) {
        assert(errno == EWOULDBLOCK);
        return true;
    }
    assert(flock(fd, LOCK_UN) == 0);
    return false;
}
int main(int argc, char **argv)
{
    assert(argc == 2 || argc == 3);
    bool baseline = argc == 3 && !strcmp(argv[2], "--expect-unsafe");
    char name[69];
    int dir = open(argv[1], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(dir >= 0);
    struct gb_artifact_identity id, other;
    int old = fixture_artifact(10, 4096, 42, &id), new = fixture_artifact(10, 8192, 91, &id),
        peer = fixture_artifact(11, 4096, 74, &other);
    gb_artifact_name(id.key, name);
    assert(gb_cache_publish(dir, &id, old) == 0);
    damage(dir, name);
    assert(restore_marker(dir, &id) == -ENOEXEC);
    assert(restore_marker(dir, &id) == 0);
    assert(gb_cache_publish(dir, &id, old) == 0);
    damage(dir, name);
    int ready[2], advance[2];
    assert(!pipe2(ready, O_CLOEXEC) && !pipe2(advance, O_CLOEXEC));
    pid_t reader = fork();
    assert(reader >= 0);
    if (!reader) {
        phase = AFTER_VERIFY;
        notified = ready[1];
        resume_on = advance[0];
        int dst = snapshot_fd();
        struct stat st;
        assert(gb_cache_restore(dir, &id, dst) == -ENOEXEC && !fstat(dst, &st) && st.st_size == 0);
        _exit(0);
    }
    wait_byte(ready[0]);
    assert(gb_cache_publish(dir, &id, new) == 0);
    signal_byte(advance[1]);
    wait_child(reader);
    int after = restore_marker(dir, &id);
    printf("corrupt reader kept concurrent publication: %d\n", after == 91);
    assert(after == (baseline ? 0 : 91));
    assert(gb_cache_publish(dir, &id, old) == 0 && gb_cache_publish(dir, &other, peer) == 0);
    struct timespec ages[2] = {{.tv_sec = 1}, {.tv_sec = 1}};
    assert(utimensat(dir, name, ages, 0) == 0);
    struct stat st;
    assert(!fstat(old, &st));
    uint64_t bytes = st.st_size;
    pid_t evictor = fork();
    assert(evictor >= 0);
    if (!evictor) {
        phase = BEFORE_UNLINK;
        notified = ready[1];
        resume_on = advance[0];
        uint64_t n = 0, dropped = 0;
        assert(gb_cache_evict(dir, bytes, &other, &n, &dropped) == 0 && n == 1 && dropped == bytes);
        _exit(0);
    }
    wait_byte(ready[0]);
    /* The supervisor and both compiler children inherited the same original OFD.
     * A distinct operation must not accidentally downgrade its sibling's lock. */
    int independent = openat(dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(independent >= 0);
    bool shielded = exclusive_held(independent), inherited = exclusive_held(dir);
    assert(!close(independent));
    printf("exclusive namespace while evicting: %d; protected from inherited directory capability: "
           "%d\n",
           shielded, inherited);
    pid_t writer = fork();
    assert(writer >= 0);
    if (!writer) {
        assert(gb_cache_publish(dir, &id, new) == 0);
        _exit(0);
    }
    if (!shielded || !inherited)
        wait_child(writer);
    signal_byte(advance[1]);
    wait_child(evictor);
    if (shielded && inherited)
        wait_child(writer);
    after = restore_marker(dir, &id);
    assert(restore_marker(dir, &other) == 74);
    printf("evictor kept concurrent new value: %d\n", after == 91);
    assert(after == (baseline ? 0 : 91));
    if (!baseline)
        assert(shielded && inherited);
    uint64_t files;
    assert(gb_cache_evict(dir, 0, nullptr, &files, nullptr) == 0 && files == (baseline ? 1 : 2));
    assert(close(old) == 0 && close(new) == 0 && close(peer) == 0 && close(dir) == 0);
}
