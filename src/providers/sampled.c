#include "sampled.h"
#include <stdckdint.h>
#include <string.h>

static bool equal_key(struct gb_bytes a, const char *b)
{
    size_t n = strlen(b);
    return a.length == n && !memcmp(a.data, b, n);
}
static bool any_pending_or_needed(const struct gb_sampler *sampler)
{
    if (sampler->read_needed || sampler->read_pending)
        return true;
    for (uint32_t i = 0; i < sampler->extra_count; ++i)
        if (sampler->extras[i].needed || sampler->extras[i].pending)
            return true;
    return false;
}
static int drive_reads(struct gb_sampler *sampler)
{
    if (!sampler->extra_count) {
        if (!sampler->read_needed)
            return 0;
        if (sampler->read_pending || sampler->read_id == UINT64_MAX)
            return -GB_EBUSY;
        int result = gb_module_snapshot(sampler->file.capability, ++sampler->read_id);
        if (!result) {
            sampler->read_needed = false;
            sampler->read_pending = true;
        }
        return result;
    }
    if (sampler->read_needed && !sampler->read_pending && gb_module_request_credits()) {
        if (sampler->read_id == UINT64_MAX)
            return -GB_EBUSY;
        int result = gb_module_snapshot(sampler->file.capability, ++sampler->read_id);
        if (result < 0)
            return result;
        sampler->read_needed = false;
        sampler->read_pending = true;
    }
    for (uint32_t i = 0; i < sampler->extra_count; ++i) {
        struct gb_sampler_extra *extra = &sampler->extras[i];
        if (!extra->needed || extra->pending || !gb_module_request_credits())
            continue;
        if (extra->read_id == UINT64_MAX)
            return -GB_EBUSY;
        int result = gb_module_snapshot(extra->grant.capability, ++extra->read_id);
        if (result < 0)
            return result;
        extra->needed = false;
        extra->pending = true;
    }
    bool unissued = sampler->read_needed, inflight = sampler->read_pending;
    for (uint32_t i = 0; i < sampler->extra_count; ++i) {
        unissued |= sampler->extras[i].needed;
        inflight |= sampler->extras[i].pending;
    }
    if (unissued && !inflight)
        return gb_module_continue(true);
    return 0;
}
static int start_tick(struct gb_sampler *sampler)
{
    if (any_pending_or_needed(sampler))
        return -GB_EBUSY;
    sampler->read_needed = true;
    for (uint32_t i = 0; i < sampler->extra_count; ++i)
        if (sampler->extras[i].present)
            sampler->extras[i].needed = true;
    return drive_reads(sampler);
}
static int schedule(struct gb_sampler *sampler)
{
    if (sampler->timer_pending || sampler->timer_id == UINT64_MAX)
        return -GB_EBUSY;
    uint64_t now = gb_module_monotonic(), threshold = now;
    if (sampler->last_fire && sampler->timer.limit) {
        uint64_t earliest;
        if (ckd_add(&earliest, sampler->last_fire, sampler->timer.limit))
            return -GB_EOVERFLOW;
        if (earliest && earliest - 1 > threshold)
            threshold = earliest - 1;
    }
    uint64_t next = sampler->due;
    if (next <= threshold) {
        uint64_t remainder = (threshold - next) % sampler->interval;
        if (ckd_add(&next, threshold, sampler->interval - remainder))
            return -GB_EOVERFLOW;
    }
    int result = gb_module_timer(sampler->timer.capability, ++sampler->timer_id, next);
    if (!result) {
        sampler->timer_pending = true;
        sampler->due = next;
    }
    return result;
}
int gb_sampler_init_with_extras(struct gb_sampler *sampler, const struct gb_module_call *call,
                                const struct gb_bytes *extra_names, uint32_t extra_count)
{
    if (!sampler || extra_count > GB_SAMPLER_MAX_EXTRAS || (extra_count && !extra_names))
        return -GB_EINVAL;
    *sampler = (struct gb_sampler){.extra_count = extra_count};
    int result = gb_module_grant(call, GB_BYTES_LITERAL("stats"), GB_CAP_SNAPSHOT, &sampler->file);
    if (!result)
        result = gb_module_grant(call, GB_BYTES_LITERAL("schedule"), GB_CAP_TIMER, &sampler->timer);
    if (result < 0)
        return result;
    for (uint32_t i = 0; i < extra_count; ++i) {
        struct gb_sampler_extra *extra = &sampler->extras[i];
        int r = gb_module_grant(call, extra_names[i], GB_CAP_SNAPSHOT, &extra->grant);
        if (r == -GB_EPERM || r == -GB_ENOENT)
            continue;
        if (r < 0)
            return r;
        if (!extra->grant.source || !extra->grant.limit || extra->grant.limit > UINT32_MAX ||
            extra->grant.capability == sampler->file.capability)
            return -GB_EPROTO;
        for (uint32_t j = 0; j < i; ++j)
            if (sampler->extras[j].present &&
                sampler->extras[j].grant.capability == extra->grant.capability)
                return -GB_EINVAL;
        extra->present = true;
    }
    const struct gb_config *config = gb_module_configuration();
    if (!config || !sampler->file.source || !sampler->file.limit ||
        sampler->file.limit > UINT32_MAX)
        return -GB_EPROTO;
    struct gb_config_value root;
    result = gb_config_get(config, 0, &root);
    if (result < 0 || root.kind != GB_CONFIG_TABLE || !root.children.count)
        return -GB_EINVAL;
    bool seen_interval = false, seen_history = false, seen_stale = false;
    for (uint32_t i = 0; i < root.children.count; ++i) {
        uint32_t child = root.children.first + i;
        struct gb_config_value v;
        if (gb_config_get(config, child, &v))
            return -GB_EPROTO;
        if (equal_key(v.key, "interval")) {
            if (seen_interval)
                return -GB_EINVAL;
            result = gb_config_duration_ns(config, child, &sampler->interval);
            if (result < 0)
                return result;
            seen_interval = true;
        } else if (equal_key(v.key, "history_samples")) {
            uint64_t n = 0;
            if (seen_history || gb_config_u64(config, child, &n) < 0)
                return -GB_EINVAL;
            if (n > GB_SAMPLER_MAX_HISTORY)
                return -GB_ERANGE;
            sampler->history_samples = (uint32_t)n;
            seen_history = true;
        } else if (equal_key(v.key, "publish_stale")) {
            if (seen_stale || v.kind != GB_CONFIG_BOOL || v.bits > 1)
                return -GB_EINVAL;
            sampler->publish_stale = v.bits != 0;
            seen_stale = true;
        } else
            return -GB_EINVAL;
    }
    if (!seen_interval || !sampler->interval || sampler->interval < sampler->timer.limit)
        return -GB_EINVAL;
    sampler->due = gb_module_monotonic();
    return start_tick(sampler);
}
int gb_sampler_init(struct gb_sampler *sampler, const struct gb_module_call *call)
{
    return gb_sampler_init_with_extras(sampler, call, nullptr, 0);
}
int gb_sampler_events_with_extras(struct gb_sampler *sampler, const struct gb_module_call *call,
                                  gb_sample_consumer consume, gb_extra_consumer consume_extra)
{
    for (uint32_t i = 1; i < call->header.records; ++i) {
        const struct gb_record_view *record = &call->records[i];
        const uint8_t *p = record->payload.data;
        if (record->kind == GB_EVENT_SNAPSHOT) {
            if (record->payload.length < 32 || gb_get_u32(p + 28) != record->payload.length - 32)
                return -GB_EPROTO;
            int32_t status = (int32_t)gb_get_u32(p + 24);
            if (status > 0 || (status && gb_get_u32(p + 28)))
                return -GB_EPROTO;
            uint64_t capability = gb_get_u64(p);
            if (capability == sampler->file.capability) {
                if (!sampler->read_pending || record->operation != sampler->read_id ||
                    (!status && gb_get_u64(p + 8) != sampler->file.source))
                    return -GB_EPROTO;
                sampler->read_pending = false;
                uint64_t obs = gb_get_u64(p + 16);
                uint64_t prev_success = sampler->last_success_ns;
                int32_t prev_error = sampler->last_error;
                bool prev_stale = sampler->stale;
                if (!status) {
                    sampler->last_success_ns = obs;
                    sampler->last_error = 0;
                    sampler->stale = false;
                }
                uint32_t offset = 0;
                struct gb_module_mark mark = gb_module_mark();
                int result = status ? status
                                    : consume((struct gb_bytes){p + 32, gb_get_u32(p + 28)}, obs,
                                              gb_get_u64(p + 8), &offset);
                if (result < 0) {
                    gb_module_rollback(mark);
                    sampler->last_success_ns = prev_success;
                    sampler->last_error = result;
                    sampler->stale = prev_success != 0 || prev_stale;
                    if (sampler->publish_stale && sampler->last_success_ns && sampler->on_stale &&
                        (!prev_stale || prev_error != result)) {
                        struct gb_module_mark smark = gb_module_mark();
                        if (sampler->on_stale(obs ? obs : gb_module_monotonic()) < 0)
                            gb_module_rollback(smark);
                    }
                    result = gb_module_error(record->operation, result, offset);
                    if (result < 0)
                        return result;
                }
            } else {
                uint32_t found = UINT32_MAX;
                for (uint32_t k = 0; k < sampler->extra_count; ++k)
                    if (sampler->extras[k].present &&
                        sampler->extras[k].grant.capability == capability) {
                        found = k;
                        break;
                    }
                if (found == UINT32_MAX || !consume_extra)
                    return -GB_EPROTO;
                struct gb_sampler_extra *extra = &sampler->extras[found];
                if (!extra->pending || record->operation != extra->read_id ||
                    (!status && gb_get_u64(p + 8) != extra->grant.source))
                    return -GB_EPROTO;
                extra->pending = false;
                uint32_t offset = 0;
                struct gb_module_mark mark = gb_module_mark();
                int result =
                    status ? status
                           : consume_extra(found, (struct gb_bytes){p + 32, gb_get_u32(p + 28)},
                                           gb_get_u64(p + 16), gb_get_u64(p + 8), &offset);
                if (result < 0) {
                    gb_module_rollback(mark);
                    result = gb_module_error(record->operation, result, offset);
                    if (result < 0)
                        return result;
                }
            }
            int result = drive_reads(sampler);
            if (result < 0)
                return result;
            if (!any_pending_or_needed(sampler)) {
                result = schedule(sampler);
                if (result < 0)
                    return result;
            }
        } else if (record->kind == GB_EVENT_TIMER) {
            if (record->payload.length != 20 || gb_get_u64(p) != sampler->timer.capability ||
                !sampler->timer_pending || record->operation != sampler->timer_id)
                return -GB_EPROTO;
            int32_t status = (int32_t)gb_get_u32(p + 16);
            if (status > 0)
                return -GB_EPROTO;
            sampler->timer_pending = false;
            if (status) {
                int result = gb_module_error(record->operation, status, 0);
                if (result < 0)
                    return result;
            } else {
                sampler->last_fire = gb_get_u64(p + 8);
                int result = start_tick(sampler);
                if (result < 0)
                    return result;
            }
        } else
            return -GB_EPROTO;
    }
    return drive_reads(sampler);
}
int gb_sampler_events(struct gb_sampler *sampler, const struct gb_module_call *call,
                      gb_sample_consumer consume)
{
    return gb_sampler_events_with_extras(sampler, call, consume, nullptr);
}
int gb_sampler_state_record(const struct gb_module_call *call, struct gb_bytes *state)
{
    if (call->header.records != 2 || call->records[1].kind != GB_COMMAND_STATE)
        return -GB_EPROTO;
    *state = call->records[1].payload;
    return 0;
}
int gb_sampler_shutdown(struct gb_sampler *sampler)
{
    /* Native revocation owns cancellation/drain. No stale guest timer can
     * schedule work after this provider's lifecycle has ended. */
    *sampler = (struct gb_sampler){};
    return 0;
}
