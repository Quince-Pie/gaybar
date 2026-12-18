#ifndef GAYBAR_REACTOR_DISPATCH_H
#define GAYBAR_REACTOR_DISPATCH_H
#include "reactor.h"
#include <errno.h>

/* First member of native event recipients. No guest supplies this pointer. */
struct gb_event_sink {
    int (*accept)(void *context, const struct gb_io_event *event);
};
static inline int gb_event_dispatch(const struct gb_io_event *event)
{
    if (!event || !event->context)
        return -EINVAL;
    const struct gb_event_sink *sink = event->context;
    return sink->accept ? sink->accept(event->context, event) : -EINVAL;
}
#endif
