#include "policy.h"
#include <errno.h>

int gb_wasm_check_limits(const struct gb_wasm_requirements *requirements,
                         const struct gb_wasm_limits *limits)
{
    if (!requirements || !limits || !limits->stack_bytes || !limits->max_memory_pages ||
        limits->max_memory_pages > GB_WASM_MAX_PAGES || !limits->max_input_bytes ||
        limits->max_output_bytes < 4 || (limits->capabilities & ~GB_WASM_CAP_ALL))
        return -EINVAL;
    if (limits->address_bytes == UINT64_MAX)
        return -EINVAL;
    bool calendar = limits->capabilities & GB_WASM_CAP_CALENDAR;
    if (calendar && (!limits->address_bytes || !limits->icu_bytes ||
                     limits->icu_bytes > limits->address_bytes || !limits->calendar_work ||
                     limits->max_input_bytes < 64 || limits->max_output_bytes < 112))
        return -EINVAL;
    if (!calendar && (limits->calendar_epoch || limits->icu_bytes || limits->calendar_work))
        return -EINVAL;
    if (requirements->initial_pages > limits->max_memory_pages)
        return -EFBIG;
    if (requirements->capabilities & ~limits->capabilities)
        return -EPERM;
    return 0;
}
