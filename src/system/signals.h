#ifndef GAYBAR_SYSTEM_SIGNALS_H
#define GAYBAR_SYSTEM_SIGNALS_H
#include <signal.h>
struct gb_signals {
    const void *owner;
    int fd;
    struct sigaction previous_int, previous_term, previous_hup;
    sigset_t previous_mask;
    bool saved_mask, installed_int, installed_term, installed_hup;
};
/* Zero-initialize. One process-wide capture at a time, including library threads
 * created before main. The caller duplicates fd into its reactor; retire that
 * watch before closing this capture. */
[[nodiscard]] int gb_signals_open(struct gb_signals *signals);
/* Also deliver coalesced SIGHUP requests. A pending stop has priority. */
int gb_signals_open_reload(struct gb_signals *signals);
/* 1 with first SIGINT/SIGTERM, 0 if no wakeup, or negative errno. */
[[nodiscard]] int gb_signals_read(struct gb_signals *signals, int *signal);
[[nodiscard]] int gb_signals_close(struct gb_signals *signals);
#endif
