/* Crash boundaries, a pinned warm read, and an allocation-free clean scan. */
#include "fixture.h"
#include <signal.h>

static bool forbid_locks, fail_next_lock, fail_realloc;
static bool pause_hit, before_direct, after_direct;
static int notify_fd = -1, go_fd = -1;
static void send_stop(bool await_go)
{
    uint8_t v = 7;
    assert(write(notify_fd, &v, 1) == 1);
    if (await_go)
        assert(read(go_fd, &v, 1) == 1);
    else
        assert(raise(SIGSTOP) == 0);
}
int __real_flock(int, int);
int __wrap_flock(int fd, int operation)
{
    assert(!forbid_locks);
    if (fail_next_lock && operation == LOCK_SH) {
        fail_next_lock = false;
        errno = EINTR;
        return -1;
    }
    return __real_flock(fd, operation);
}
void *__real_realloc(void *, size_t);
void *__wrap_realloc(void *p, size_t size)
{
    if (fail_realloc) {
        errno = ENOMEM;
        return nullptr;
    }
    return __real_realloc(p, size);
}
int __real_linkat(int, const char *, int, const char *, int);
int __wrap_linkat(int from, const char *old, int to, const char *name, int flags)
{
    bool final = strstr(name, ".gba") != nullptr;
    if (before_direct && final)
        send_stop(false);
    int r = __real_linkat(from, old, to, name, flags);
    if (after_direct && final && !r)
        send_stop(false);
    return r;
}
int __real_gb_artifact_verify(const void *, size_t, const struct gb_artifact_identity *,
                              struct gb_artifact_view *);
int __wrap_gb_artifact_verify(const void *bytes, size_t length,
                              const struct gb_artifact_identity *id, struct gb_artifact_view *out)
{
    int r = __real_gb_artifact_verify(bytes, length, id, out);
    if (!r && pause_hit)
        send_stop(true);
    return r;
}
int main(int argc, char **argv)
{
    assert(argc == 3);
    bool direct = !strcmp(argv[2], "direct");
    int dir = open(argv[1], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(dir >= 0);
    struct gb_artifact_identity id;
    int a = fixture_artifact(88, 4096, 11, &id), b = fixture_artifact(88, 8192, 23, &id);
    char name[69];
    gb_artifact_name(id.key, name);
    int pipes[2], go[2];
    assert(!pipe2(pipes, O_CLOEXEC) && !pipe2(go, O_CLOEXEC));
    notify_fd = pipes[1];
    go_fd = go[0];
    if (direct) {
        for (unsigned after = 0; after <= 1; after++) {
            pid_t w = fork();
            assert(w >= 0);
            if (!w) {
                before_direct = !after;
                after_direct = after;
                int r = gb_cache_publish(dir, &id, a);
                _exit(r ? 2 : 0);
            }
            uint8_t v;
            assert(read(pipes[0], &v, 1) == 1);
            int status;
            assert(waitpid(w, &status, WUNTRACED) == w && WIFSTOPPED(status));
            forbid_locks = true;
            assert(restore_marker(dir, &id) == (after ? 11 : 0));
            forbid_locks = false;
            assert(!kill(w, SIGKILL) && waitpid(w, &status, 0) == w && WIFSIGNALED(status));
            uint64_t abandoned;
            assert(!gb_cache_recover(dir, &abandoned) && abandoned == 0);
            assert(restore_marker(dir, &id) == (after ? 11 : 0));
            if (after)
                assert(!unlinkat(dir, name, 0));
        }
    }
    fail_next_lock = true;
    assert(!gb_cache_publish(dir, &id, a));
    assert(!fail_next_lock);
    forbid_locks = true;
    assert(restore_marker(dir, &id) == 11);
    forbid_locks = false;
    pid_t r = fork();
    assert(r >= 0);
    if (!r) {
        pause_hit = true;
        assert(restore_marker(dir, &id) == 11);
        _exit(0);
    }
    uint8_t v;
    assert(read(pipes[0], &v, 1) == 1);
    uint64_t n, bytes;
    fail_realloc = true;
    bool under = gb_cache_evict(dir, UINT64_MAX, nullptr, &n, &bytes) == 0;
    assert(!n && !bytes);
    assert(gb_cache_evict(dir, 0, nullptr, &n, &bytes) == -ENOMEM && n == 0 && bytes == 0);
    fail_realloc = false;
    assert(restore_marker(dir, &id) == 11);
    assert(!gb_cache_evict(dir, 0, nullptr, &n, &bytes) && n == 1);
    assert(!gb_cache_publish(dir, &id, b));
    assert(write(go[1], &v, 1) == 1);
    int status;
    assert(waitpid(r, &status, 0) == r && WIFEXITED(status) && !WEXITSTATUS(status));
    assert(restore_marker(dir, &id) == 23);
    assert(!unlinkat(dir, name, 0));
    assert(!symlinkat("unrelated", dir, name));
    assert(!gb_cache_evict(dir, 0, nullptr, &n, &bytes) && !n && !bytes);
    struct stat info;
    assert(!fstatat(dir, name, &info, AT_SYMLINK_NOFOLLOW) && S_ISLNK(info.st_mode));
    assert(!gb_cache_publish(dir, &id, b) && restore_marker(dir, &id) == 23 &&
           !unlinkat(dir, name, 0));
    assert(!close(a) && !close(b) && !close(dir));
    printf("warm restore lock-free on disk; verified old snapshot after concurrent removal and "
           "republish; interrupted lock retry; unrelated symlink; rollback/retry: success, "
           "under-cap scan allocated no table=%d, initial crash boundaries checked=%d\n",
           under, direct);
}
