#include "signals.h"
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sys/eventfd.h>
#include <unistd.h>
static thread_local unsigned char owner_cookie;
static atomic_flag capture = ATOMIC_FLAG_INIT;
static_assert(ATOMIC_INT_LOCK_FREE == 2);
static _Atomic int destination = -1, first, reload;
static _Atomic unsigned handlers;
static void caught(int signal)
{
    int saved = errno;
    atomic_fetch_add(&handlers, 1);
    int fd = atomic_load(&destination);
    if (fd >= 0) {
        if (signal == SIGHUP)
            atomic_store(&reload, 1);
        else {
            int expected = 0;
            (void)atomic_compare_exchange_strong(&first, &expected, signal);
        }
        uint64_t one = 1;
        ssize_t written;
        do {
            written = write(fd, &one, sizeof(one));
        } while (written < 0 && errno == EINTR);
    }
    atomic_fetch_sub(&handlers, 1);
    errno = saved;
}
static int open_capture(struct gb_signals *s, bool with_reload)
{
    if (!s)
        return -EINVAL;
    if (s->owner || atomic_flag_test_and_set(&capture))
        return -EBUSY;
    *s = (struct gb_signals){.owner = &owner_cookie, .fd = -1};
    atomic_store(&first, 0);
    atomic_store(&reload, 0);
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    if (with_reload)
        sigaddset(&mask, SIGHUP);
    int error = pthread_sigmask(SIG_BLOCK, &mask, &s->previous_mask);
    if (error)
        goto failed;
    s->saved_mask = true;
    s->fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (s->fd < 0) {
        error = errno;
        goto failed;
    }
    atomic_store(&destination, s->fd);
    struct sigaction action = {.sa_handler = caught, .sa_mask = mask};
    if (sigaction(SIGINT, &action, &s->previous_int) < 0) {
        error = errno;
        goto failed;
    }
    s->installed_int = true;
    if (sigaction(SIGTERM, &action, &s->previous_term) < 0) {
        error = errno;
        goto failed;
    }
    s->installed_term = true;
    if (with_reload) {
        if (sigaction(SIGHUP, &action, &s->previous_hup) < 0) {
            error = errno;
            goto failed;
        }
        s->installed_hup = true;
    }
    error = pthread_sigmask(SIG_UNBLOCK, &mask, nullptr);
    if (!error)
        return 0;
failed:;
    int closed = gb_signals_close(s);
    return error ? -error : closed;
}
int gb_signals_open(struct gb_signals *s)
{
    return open_capture(s, false);
}
int gb_signals_open_reload(struct gb_signals *s)
{
    return open_capture(s, true);
}
int gb_signals_read(struct gb_signals *s, int *signal)
{
    if (!s || !signal)
        return -EINVAL;
    if (s->owner != &owner_cookie)
        return s->owner ? -EXDEV : -ESHUTDOWN;
    uint64_t count;
    ssize_t bytes = read(s->fd, &count, sizeof(count));
    if (bytes < 0)
        return errno == EAGAIN || errno == EINTR ? 0 : -errno;
    if (bytes != sizeof(count))
        return -EPROTO;
    int change = atomic_exchange(&reload, 0);
    *signal = atomic_load(&first);
    if (!*signal && change)
        *signal = SIGHUP;
    return !!*signal;
}
int gb_signals_close(struct gb_signals *s)
{
    if (!s)
        return -EINVAL;
    if (!s->owner)
        return 0;
    if (s->owner != &owner_cookie)
        return -EXDEV;
    /* In the SC order, a handler that saw the old FD incremented before
     * withdrawal. It must finish its write before this wait can see zero.
     * Later handlers see -1, so a closed descriptor cannot be reused beneath
     * a still-running handler. The capture lock covers setup and retirement. */
    atomic_store(&destination, -1);
    int result = 0;
    if (s->installed_hup && sigaction(SIGHUP, &s->previous_hup, nullptr) < 0)
        result = -errno;
    if (s->installed_int && sigaction(SIGINT, &s->previous_int, nullptr) < 0)
        result = -errno;
    if (s->installed_term && sigaction(SIGTERM, &s->previous_term, nullptr) < 0 && !result)
        result = -errno;
    while (atomic_load(&handlers))
        (void)sched_yield();
    if (s->fd >= 0 && close(s->fd) < 0 && !result)
        result = -errno;
    if (s->saved_mask) {
        int error = pthread_sigmask(SIG_SETMASK, &s->previous_mask, nullptr);
        if (!result)
            result = -error;
    }
    *s = (struct gb_signals){.fd = -1};
    atomic_flag_clear(&capture);
    return result;
}
