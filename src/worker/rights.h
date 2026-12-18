#ifndef GAYBAR_WORKER_RIGHTS_H
#define GAYBAR_WORKER_RIGHTS_H
#include <stdint.h>
#include <sys/socket.h>
#include <sys/uio.h>

/* Worker frames carry at most one native resource. CMSG padding can admit two
 * descriptors; the collector must close both when rejecting excess rights. */
struct gb_rights_receiver {
    struct msghdr message;
    struct iovec vector;
    alignas(struct cmsghdr) uint8_t control[CMSG_SPACE(sizeof(int))];
};
/* With accept=false, Linux discards unexpected rights without installing them;
 * MSG_CTRUNC still reports the protocol violation. */
void gb_rights_prepare(struct gb_rights_receiver *receiver, void *bytes, uint32_t length,
                       bool accept);
/* Call once for every terminal receive, even after higher-level cancellation.
 * A nonnegative receive result can install FDs. The message/control storage
 * must have stayed writable and live for the entire operation. Success returns
 * an owned descriptor or -1; rejection closes every installed descriptor that
 * fits in the control buffer. The kernel closes truncated excess descriptors. */
[[nodiscard]] int gb_rights_collect(struct gb_rights_receiver *receiver, int32_t result,
                                    int *descriptor);
#endif
