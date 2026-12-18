#ifndef GAYBAR_WORKER_CHILD_H
#define GAYBAR_WORKER_CHILD_H
#include <sys/types.h>

/* Dedicated post-exec worker: control stream on FD 3, read-only Wasm on FD 4.
 * The parent's pidfd watchdog covers this entire function, including startup. */
int gb_worker_child(pid_t parent);

#endif
