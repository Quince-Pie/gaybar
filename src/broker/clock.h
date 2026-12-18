#ifndef GAYBAR_BROKER_CLOCK_H
#define GAYBAR_BROKER_CLOCK_H
#include "reactor/reactor.h"
#include "system/clock.h"
#include <freebsd/tree.h>

struct gb_clock_queue;
/* Caller-owned native storage. Zero-initialize and keep its address/fields
 * stable until cancel or next returns it. No kernel operation borrows it.
 * The tree/keys are dead on completion and can share result storage. */
struct gb_clock_wait {
    union {
        RB_ENTRY(gb_clock_wait) tree;
        struct {
            struct gb_clock_wait *previous, *next;
            uint64_t deadline;
        } immediate;
    };
    uint64_t generation, deadline;
    struct gb_clock_queue *queue;
    void *owner;
};
static_assert(sizeof(struct gb_clock_wait) == 56);
int gb_clock_queue_create(struct gb_clock_queue **out, struct gb_reactor *reactor, uint64_t epoch,
                          size_t budget);
/* Generation 0 requests an immediate observation. A retained generation waits
 * for its absolute realtime deadline or any observed clock discontinuity.
 * UINT64_MAX waits only for a discontinuity. Unknown future generations fail.
 * Owner is opaque native context returned with the same wait storage. */
int gb_clock_queue_begin(struct gb_clock_queue *queue, struct gb_clock_wait *wait, void *owner,
                         uint64_t generation, uint64_t deadline);
int gb_clock_queue_validate(struct gb_clock_queue *queue, uint64_t generation);
/* Synchronous removal: after success no queue/kernel borrow remains. */
int gb_clock_queue_cancel(struct gb_clock_queue *queue, struct gb_clock_wait *wait);
/* Fixed local work; dispatch native events through gb_event_dispatch. Call
 * progress before next/wait_deadline. One observation is shared across a ready
 * batch, including a bounded caller drain across multiple next calls. */
int gb_clock_queue_progress(struct gb_clock_queue *queue);
/* Fresh nonblocking observation for a native frame batch. An already ready
 * deadline batch keeps its observation until drained; subsequent reconciliation
 * sees any notification consumed by this sample. No wait storage is borrowed. */
int gb_clock_queue_observe(struct gb_clock_queue *queue, struct gb_clock_observation *observation);
/* 1 transfers one completed wait, 0 if none, negative API error. status belongs
 * to that request; an unsuccessful request has a zero observation. */
int gb_clock_queue_next(struct gb_clock_queue *queue, struct gb_clock_wait **wait,
                        struct gb_clock_observation *observation, int *status);
int gb_clock_queue_wait_deadline(const struct gb_clock_queue *queue, uint64_t upper,
                                 uint64_t *deadline);
/* Reject new waits and return ECANCELED for queued ones through next. */
int gb_clock_queue_stop(struct gb_clock_queue *queue);
bool gb_clock_queue_ready(const struct gb_clock_queue *queue);
bool gb_clock_queue_idle(const struct gb_clock_queue *queue);
size_t gb_clock_queue_allocation(const struct gb_clock_queue *queue);
/* Enable nonblocking ambient IANA timezone (/etc/localtime symlink / TZ) and
 * BCP-47 locale observation on this queue. Null paths select the system defaults
 * (/etc/localtime and /etc/locale.conf). Changes advance the monitor generation
 * and emit GB_CLOCK_CHANGED without process-global tzset/setlocale mutation. */
int gb_clock_queue_enable_ambient(struct gb_clock_queue *queue, const char *localtime_path,
                                  const char *locale_path);
int gb_clock_queue_ambient_metadata(const struct gb_clock_queue *queue, struct gb_bytes *timezone,
                                    struct gb_bytes *locale);
/* Requires no queued waits, watch or cancellation control. Always preserves
 * the handle on EBUSY; descriptor-close errors consume it after retirement. */
int gb_clock_queue_destroy(struct gb_clock_queue **queue);
#endif
