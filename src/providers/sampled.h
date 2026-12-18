#ifndef GAYBAR_PROVIDERS_SAMPLED_H
#define GAYBAR_PROVIDERS_SAMPLED_H
#include "module/sdk.h"

enum { GB_SAMPLER_MAX_EXTRAS = 6, GB_SAMPLER_MAX_HISTORY = 4096 };
struct gb_sampler_extra {
    struct gb_module_grant grant;
    uint64_t read_id;
    bool present, needed, pending;
};
typedef int (*gb_sample_consumer)(struct gb_bytes bytes, uint64_t observed, uint64_t source,
                                  uint32_t *error_offset);
typedef int (*gb_extra_consumer)(uint32_t index, struct gb_bytes bytes, uint64_t observed,
                                 uint64_t source, uint32_t *error_offset);
typedef int (*gb_stale_consumer)(uint64_t observed);

struct gb_sampler {
    struct gb_module_grant file, timer;
    uint64_t interval, due, read_id, timer_id, last_fire, last_success_ns;
    uint32_t history_samples, extra_count;
    int32_t last_error;
    gb_stale_consumer on_stale;
    struct gb_sampler_extra extras[GB_SAMPLER_MAX_EXTRAS];
    bool read_needed, read_pending, timer_pending, stale, publish_stale;
};

[[nodiscard]] int gb_sampler_init(struct gb_sampler *sampler, const struct gb_module_call *call);
[[nodiscard]] int gb_sampler_init_with_extras(struct gb_sampler *sampler,
                                              const struct gb_module_call *call,
                                              const struct gb_bytes *extra_names,
                                              uint32_t extra_count);
[[nodiscard]] int gb_sampler_events(struct gb_sampler *sampler, const struct gb_module_call *call,
                                    gb_sample_consumer consume);
[[nodiscard]] int gb_sampler_events_with_extras(struct gb_sampler *sampler,
                                                const struct gb_module_call *call,
                                                gb_sample_consumer consume,
                                                gb_extra_consumer consume_extra);
[[nodiscard]] int gb_sampler_state_record(const struct gb_module_call *call,
                                          struct gb_bytes *state);
static inline bool gb_sampler_finite_sample(const uint8_t *p)
{
    const uint64_t exponent = UINT64_C(0x7ff0000000000000);
    return (gb_get_u64(p) & exponent) != exponent;
}
[[nodiscard]] int gb_sampler_shutdown(struct gb_sampler *sampler);

#endif
