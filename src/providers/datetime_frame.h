#ifndef GAYBAR_PROVIDERS_DATETIME_FRAME_H
#define GAYBAR_PROVIDERS_DATETIME_FRAME_H
#include "module/sdk.h"

struct gb_datetime_frame {
    struct gb_module_grant grant;
    uint64_t issued, pending, generation, cancel_operation, cancel_target;
    bool dirty, replace, started;
};
int gb_datetime_frame_init(struct gb_datetime_frame *frame, const struct gb_module_call *call);
/* 1 returns a successful frame batch; 0 retires cancellation control/target.
 * The caller applies generation and per-target cookie authority before using
 * entries. Output is borrowed from this invocation only. */
int gb_datetime_frame_event(struct gb_datetime_frame *frame, const struct gb_record_view *record,
                            struct gb_module_frame_result *result);
/* Dirty plans cancel the exact old operation and retain both completion loans
 * until target and control have arrived, in either order. busy prevents a new
 * sample while current-value work is still publishing. Targets are coalesced
 * SET/DROP changes; replace requests explicit resynchronization. A started
 * controller may issue an empty patch to receive retained plans. 1 needs request
 * credit or a fresh reply buffer; 0 is waiting or is already armed. */
int gb_datetime_frame_drive(struct gb_datetime_frame *frame, uint64_t generation,
                            const struct gb_frame_target *targets, uint32_t count, bool busy);
#endif
