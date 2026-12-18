#include "module/model_writer.h"
#include "sampled.h"
#include "stats.h"

#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

static struct gb_sampler sampler;
static struct gb_cpu_state state;
static struct gb_psi_state psi;
static struct gb_cpu_history history;
static const char *const counter_names[GB_CPU_COUNTERS] = {
    "user", "nice", "system", "idle", "iowait", "irq", "softirq", "steal", "guest", "guest_nice"};
enum { FIXED_COLUMNS = 11, COLUMNS = FIXED_COLUMNS + GB_CPU_COUNTERS * 2 };
static struct gb_column_spec schema[COLUMNS];
static struct gb_write_column fields[COLUMNS];
static uint8_t names[GB_CPU_COUNTERS][32];

static void schema_init(void)
{
    schema[0] = (struct gb_column_spec){GB_BYTES_LITERAL("busy"), GB_BYTES_LITERAL("ratio"),
                                        GB_VALUE_F64, true};
    schema[1] = (struct gb_column_spec){GB_BYTES_LITERAL("busy_with_iowait"),
                                        GB_BYTES_LITERAL("ratio"), GB_VALUE_F64, true};
    schema[2] = (struct gb_column_spec){GB_BYTES_LITERAL("elapsed_ns"), GB_BYTES_LITERAL("ns"),
                                        GB_VALUE_U64, true};
    schema[3] = (struct gb_column_spec){GB_BYTES_LITERAL("last_seen_ns"), GB_BYTES_LITERAL("ns"),
                                        GB_VALUE_U64, false};
    schema[4] = (struct gb_column_spec){GB_BYTES_LITERAL("delta_total_low"),
                                        GB_BYTES_LITERAL("ticks"), GB_VALUE_U64, true};
    schema[5] = (struct gb_column_spec){GB_BYTES_LITERAL("delta_total_high"),
                                        GB_BYTES_LITERAL("ticks-high64"), GB_VALUE_U64, true};
    schema[6] = (struct gb_column_spec){GB_BYTES_LITERAL("delta_busy_low"),
                                        GB_BYTES_LITERAL("ticks"), GB_VALUE_U64, true};
    schema[7] = (struct gb_column_spec){GB_BYTES_LITERAL("delta_busy_high"),
                                        GB_BYTES_LITERAL("ticks-high64"), GB_VALUE_U64, true};
    schema[8] = (struct gb_column_spec){GB_BYTES_LITERAL("stale"), GB_BYTES_LITERAL("bool"),
                                        GB_VALUE_BOOL, false};
    schema[9] = (struct gb_column_spec){GB_BYTES_LITERAL("last_success_ns"), GB_BYTES_LITERAL("ns"),
                                        GB_VALUE_U64, false};
    schema[10] = (struct gb_column_spec){GB_BYTES_LITERAL("error"), GB_BYTES_LITERAL("errno"),
                                         GB_VALUE_U64, false};
    for (unsigned i = 0; i < GB_CPU_COUNTERS; ++i) {
        uint32_t length = (uint32_t)strlen(counter_names[i]);
        schema[FIXED_COLUMNS + i] =
            (struct gb_column_spec){{(const uint8_t *)counter_names[i], length},
                                    GB_BYTES_LITERAL("ticks"),
                                    GB_VALUE_U64,
                                    false};
        memcpy(names[i], "delta_", 6);
        memcpy(names[i] + 6, counter_names[i], length);
        schema[FIXED_COLUMNS + GB_CPU_COUNTERS + i] = (struct gb_column_spec){
            {names[i], length + 6}, GB_BYTES_LITERAL("ticks"), GB_VALUE_U64, true};
    }
}

static int publish(uint64_t observed)
{
    uint32_t length;
    int result = gb_model_size(schema, COLUMNS, state.count, 0, &length);
    if (result < 0)
        return result;
    uint8_t *bytes;
    result = gb_module_model(GB_BYTES_LITERAL("cpu"), length, &bytes);
    if (result < 0)
        return result;
    struct gb_model_writer writer;
    result = gb_model_write_begin(&writer, bytes, length, schema, fields, COLUMNS, state.count, 0,
                                  observed, state.source);
    if (result < 0)
        return result;
    for (uint32_t i = 0; i < state.count; ++i) {
        const struct gb_cpu_row *row = &state.rows[i];
        result = gb_model_write_id(&writer, i, row->id);
        if (!result)
            result = gb_model_write_u64(&writer, i, 3, row->last_seen);
        if (!result)
            result = gb_model_write_bool(&writer, i, 8, sampler.stale);
        if (!result)
            result = gb_model_write_u64(
                &writer, i, 9, sampler.last_success_ns ? sampler.last_success_ns : row->last_seen);
        if (!result)
            result = gb_model_write_u64(
                &writer, i, 10,
                sampler.last_error < 0 ? (uint64_t)-(int64_t)sampler.last_error : 0);
        for (unsigned counter = 0; !result && counter < GB_CPU_COUNTERS; ++counter)
            result = gb_model_write_u64(&writer, i, FIXED_COLUMNS + counter, row->raw[counter]);
        if (result < 0)
            return result;
        if (!row->interval)
            continue;
        struct gb_wide total = gb_cpu_sum(row, false, false), busy = gb_cpu_sum(row, true, false);
        struct gb_wide with_wait = gb_cpu_sum(row, true, true);
        result = gb_model_write_f64(&writer, i, 0, gb_wide_ratio(busy, total));
        if (!result)
            result = gb_model_write_f64(&writer, i, 1, gb_wide_ratio(with_wait, total));
        if (!result)
            result = gb_model_write_u64(&writer, i, 2, row->elapsed);
        if (!result)
            result = gb_model_write_u64(&writer, i, 4, total.low);
        if (!result)
            result = gb_model_write_u64(&writer, i, 5, total.high);
        if (!result)
            result = gb_model_write_u64(&writer, i, 6, busy.low);
        if (!result)
            result = gb_model_write_u64(&writer, i, 7, busy.high);
        for (unsigned counter = 0; !result && counter < GB_CPU_COUNTERS; ++counter)
            result = gb_model_write_u64(&writer, i, FIXED_COLUMNS + GB_CPU_COUNTERS + counter,
                                        row->delta[counter]);
        if (result < 0)
            return result;
    }
    return 0;
}
static int publish_history(uint64_t observed)
{
    if (!history.capacity)
        return 0;
    static const struct gb_column_spec hist_spec[] = {
        {GB_BYTES_LITERAL("sample_ns"), GB_BYTES_LITERAL("ns"), GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("elapsed_ns"), GB_BYTES_LITERAL("ns"), GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("busy"), GB_BYTES_LITERAL("ratio"), GB_VALUE_F64, false},
        {GB_BYTES_LITERAL("busy_with_iowait"), GB_BYTES_LITERAL("ratio"), GB_VALUE_F64, false},
        {GB_BYTES_LITERAL("user_share"), GB_BYTES_LITERAL("ratio"), GB_VALUE_F64, false},
        {GB_BYTES_LITERAL("system_share"), GB_BYTES_LITERAL("ratio"), GB_VALUE_F64, false},
        {GB_BYTES_LITERAL("iowait_share"), GB_BYTES_LITERAL("ratio"), GB_VALUE_F64, false},
        {GB_BYTES_LITERAL("steal_share"), GB_BYTES_LITERAL("ratio"), GB_VALUE_F64, false}};
    struct gb_write_column cols[8];
    struct gb_cpu_history_sample pending;
    bool append = gb_cpu_history_sample(&history, &state.rows[0], &pending);
    uint32_t skip = append && history.count == history.capacity;
    uint32_t retained = history.count - skip;
    uint32_t rows = retained + (uint32_t)append;
    uint32_t length;
    int r = gb_model_size(hist_spec, 8, rows, 0, &length);
    if (r < 0)
        return r;
    uint8_t *bytes;
    r = gb_module_model(GB_BYTES_LITERAL("cpu_history"), length, &bytes);
    if (r < 0)
        return r;
    struct gb_model_writer w;
    r = gb_model_write_begin(&w, bytes, length, hist_spec, cols, 8, rows, 0, observed,
                             state.source);
    if (r < 0)
        return r;
    for (uint32_t i = 0; i < rows; ++i) {
        const struct gb_cpu_history_sample *s =
            i == retained ? &pending : gb_cpu_history_at(&history, i + skip);
        r = gb_model_write_id(&w, i, s->id);
        if (!r)
            r = gb_model_write_u64(&w, i, 0, s->sample_ns);
        if (!r)
            r = gb_model_write_u64(&w, i, 1, s->elapsed_ns);
        if (!r)
            r = gb_model_write_f64(&w, i, 2, s->busy);
        if (!r)
            r = gb_model_write_f64(&w, i, 3, s->busy_with_iowait);
        if (!r)
            r = gb_model_write_f64(&w, i, 4, s->user_share);
        if (!r)
            r = gb_model_write_f64(&w, i, 5, s->system_share);
        if (!r)
            r = gb_model_write_f64(&w, i, 6, s->iowait_share);
        if (!r)
            r = gb_model_write_f64(&w, i, 7, s->steal_share);
        if (r < 0)
            return r;
    }
    if (append)
        gb_cpu_history_commit(&history, &pending);
    return 0;
}

static int consume_extra(uint32_t index, struct gb_bytes bytes, uint64_t observed, uint64_t source,
                         uint32_t *offset)
{
    if (index != 0)
        return -GB_EPROTO;
    struct gb_psi_state sample = psi;
    int r = gb_psi_update(&sample, bytes, observed, source, offset);
    if (r < 0)
        return r;
    static const struct gb_column_spec psi_spec[] = {
        {GB_BYTES_LITERAL("kind"), GB_BYTES_LITERAL("text"), GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("avg10"), GB_BYTES_LITERAL("percent"), GB_VALUE_F64, false},
        {GB_BYTES_LITERAL("avg60"), GB_BYTES_LITERAL("percent"), GB_VALUE_F64, false},
        {GB_BYTES_LITERAL("avg300"), GB_BYTES_LITERAL("percent"), GB_VALUE_F64, false},
        {GB_BYTES_LITERAL("total_us"), GB_BYTES_LITERAL("us"), GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("delta_us"), GB_BYTES_LITERAL("us"), GB_VALUE_U64, true},
        {GB_BYTES_LITERAL("elapsed_ns"), GB_BYTES_LITERAL("ns"), GB_VALUE_U64, true},
        {GB_BYTES_LITERAL("stall_ratio"), GB_BYTES_LITERAL("ratio"), GB_VALUE_F64, true}};
    struct gb_write_column cols[8];
    uint32_t rows = 1u + (sample.full.present ? 1u : 0u);
    uint32_t text_bytes = 4u + (sample.full.present ? 4u : 0u), length;
    r = gb_model_size(psi_spec, 8, rows, text_bytes, &length);
    if (r < 0)
        return r;
    uint8_t *model;
    r = gb_module_model(GB_BYTES_LITERAL("cpu_pressure"), length, &model);
    if (r < 0)
        return r;
    struct gb_model_writer w;
    r = gb_model_write_begin(&w, model, length, psi_spec, cols, 8, rows, text_bytes, observed,
                             source);
    if (r < 0)
        return r;
    const struct gb_psi_line *lines[2] = {&sample.some, &sample.full};
    for (uint32_t i = 0; i < rows; ++i) {
        const struct gb_psi_line *line = lines[i];
        r = gb_model_write_id(&w, i, i + 1);
        if (!r)
            r = gb_model_write_text(&w, i, 0,
                                    i ? GB_BYTES_LITERAL("full") : GB_BYTES_LITERAL("some"));
        if (!r)
            r = gb_model_write_f64(&w, i, 1, line->avg10);
        if (!r)
            r = gb_model_write_f64(&w, i, 2, line->avg60);
        if (!r)
            r = gb_model_write_f64(&w, i, 3, line->avg300);
        if (!r)
            r = gb_model_write_u64(&w, i, 4, line->total_us);
        if (!r && line->interval) {
            r = gb_model_write_u64(&w, i, 5, line->delta_us);
            if (!r)
                r = gb_model_write_u64(&w, i, 6, line->elapsed_ns);
            if (!r)
                r = gb_model_write_f64(&w, i, 7, line->stall_ratio);
        }
        if (r < 0)
            return r;
    }
    psi = sample;
    return 0;
}
static int consume(struct gb_bytes bytes, uint64_t observed, uint64_t source, uint32_t *offset)
{
    uint32_t previous_count = state.count;
    uint64_t previous_source = state.source;
    int result = gb_cpu_update(&state, bytes, observed, source, offset);
    if (result < 0)
        return result;
    result = publish(observed);
    if (!result && history.capacity)
        result = publish_history(observed);
    if (result < 0) {
        struct gb_cpu_row *candidate = state.rows;
        uint32_t candidate_capacity = state.capacity;
        state.rows = state.scratch;
        state.capacity = state.scratch_capacity;
        state.scratch = candidate;
        state.scratch_capacity = candidate_capacity;
        state.count = previous_count;
        state.source = previous_source;
    }
    return result;
}
static int publish_stale_cpu(uint64_t observed)
{
    return state.count ? publish(observed) : 0;
}
static int init(const struct gb_module_call *call)
{
    schema_init();
    static const struct gb_bytes extra_names[1] = {GB_BYTES_LITERAL("psi")};
    int r = gb_sampler_init_with_extras(&sampler, call, extra_names, 1);
    sampler.on_stale = publish_stale_cpu;
    if (!r)
        r = gb_cpu_history_init(&history, sampler.history_samples);
    return r;
}
static int events(const struct gb_module_call *call)
{
    return gb_sampler_events_with_extras(&sampler, call, consume, consume_extra);
}
static int save(const struct gb_module_call *call)
{
    (void)call;
    uint32_t size, hist_bytes = 0;
    if (ckd_mul(&size, state.count, 96) || ckd_add(&size, size, 32))
        return -GB_EOVERFLOW;
    bool v2 = history.count != 0;
    if (v2 && (ckd_mul(&hist_bytes, history.count, 72) || ckd_add(&size, size, 12) ||
               ckd_add(&size, size, hist_bytes)))
        return -GB_EOVERFLOW;
    uint8_t *p;
    int result = gb_module_record(GB_COMMAND_STATE, 0, size, &p);
    if (result < 0)
        return result;
    gb_put_u32(p, v2 ? 0x32535043 : 0x31535043);
    gb_put_u64(p + 4, sampler.file.source);
    gb_put_u64(p + 12, sampler.interval);
    gb_put_u64(p + 20, sampler.due);
    gb_put_u32(p + 28, state.count);
    for (uint32_t i = 0; i < state.count; ++i) {
        uint8_t *row = p + 32 + (size_t)i * 96;
        gb_put_u64(row, state.rows[i].id);
        gb_put_u64(row + 8, state.rows[i].last_seen);
        for (unsigned j = 0; j < GB_CPU_COUNTERS; ++j)
            gb_put_u64(row + 16 + j * 8, state.rows[i].raw[j]);
    }
    if (v2) {
        uint8_t *hp = p + 32 + (size_t)state.count * 96;
        gb_put_u32(hp, history.count);
        gb_put_u64(hp + 4, history.next_id);
        hp += 12;
        for (uint32_t i = 0; i < history.count; ++i) {
            const struct gb_cpu_history_sample *s = gb_cpu_history_at(&history, i);
            uint64_t bits[6];
            memcpy(&bits[0], &s->busy, 8);
            memcpy(&bits[1], &s->busy_with_iowait, 8);
            memcpy(&bits[2], &s->user_share, 8);
            memcpy(&bits[3], &s->system_share, 8);
            memcpy(&bits[4], &s->iowait_share, 8);
            memcpy(&bits[5], &s->steal_share, 8);
            gb_put_u64(hp, s->id);
            gb_put_u64(hp + 8, s->sample_ns);
            gb_put_u64(hp + 16, s->elapsed_ns);
            for (unsigned k = 0; k < 6; ++k)
                gb_put_u64(hp + 24 + k * 8, bits[k]);
            hp += 72;
        }
    }
    return 0;
}
static int restore(const struct gb_module_call *call)
{
    struct gb_bytes saved;
    int result = gb_sampler_state_record(call, &saved);
    if (result < 0 || saved.length < 4)
        return -GB_EPROTO;
    uint32_t magic = gb_get_u32(saved.data);
    if (magic != 0x31535043 && magic != 0x32535043)
        return -GB_ENOTSUP;
    if (saved.length < 32)
        return -GB_EPROTO;
    uint32_t count = gb_get_u32(saved.data + 28), base_size;
    if (ckd_mul(&base_size, count, 96) || ckd_add(&base_size, base_size, 32))
        return -GB_EPROTO;
    uint32_t hist_count = 0;
    if (magic == 0x31535043) {
        if (base_size != saved.length)
            return -GB_EPROTO;
    } else {
        uint32_t hist_bytes, expected;
        if (saved.length < base_size + 12)
            return -GB_EPROTO;
        hist_count = gb_get_u32(saved.data + base_size);
        if (hist_count > GB_SAMPLER_MAX_HISTORY || ckd_mul(&hist_bytes, hist_count, 72) ||
            ckd_add(&expected, base_size + 12, hist_bytes) || expected != saved.length)
            return -GB_EPROTO;
        uint64_t previous = 0, next_id = gb_get_u64(saved.data + base_size + 4);
        if (!next_id)
            return -GB_EPROTO;
        const uint8_t *sample = saved.data + base_size + 12;
        for (uint32_t i = 0; i < hist_count; ++i, sample += 72) {
            uint64_t id = gb_get_u64(sample);
            if (id <= previous || id >= next_id)
                return -GB_EPROTO;
            for (unsigned k = 0; k < 6; ++k)
                if (!gb_sampler_finite_sample(sample + 24 + 8 * k))
                    return -GB_EPROTO;
            previous = id;
        }
    }
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t id = gb_get_u64(saved.data + 32 + (size_t)i * 96);
        if ((!i && id) || id > (uint64_t)INT32_MAX + 1 ||
            (i && id <= gb_get_u64(saved.data + 32 + (size_t)(i - 1) * 96)))
            return -GB_EPROTO;
    }
    if (gb_get_u64(saved.data + 4) != sampler.file.source) {
        gb_cpu_free(&state);
        return 0;
    }
    size_t bytes;
    if (ckd_mul(&bytes, count, sizeof(*state.rows)))
        return -GB_EOVERFLOW;
    struct gb_cpu_row *rows = count ? calloc(1, bytes) : nullptr;
    if (count && !rows)
        return -GB_ENOMEM;
    gb_cpu_free(&state);
    state.rows = rows;
    state.count = state.capacity = count;
    state.source = sampler.file.source;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *row = saved.data + 32 + (size_t)i * 96;
        state.rows[i].id = gb_get_u64(row);
        state.rows[i].last_seen = gb_get_u64(row + 8);
        for (unsigned j = 0; j < GB_CPU_COUNTERS; ++j)
            state.rows[i].raw[j] = gb_get_u64(row + 16 + j * 8);
    }
    if (magic == 0x32535043 && history.capacity && hist_count) {
        const uint8_t *hp = saved.data + base_size;
        uint64_t next_id = gb_get_u64(hp + 4);
        hp += 12;
        uint32_t skip = hist_count > history.capacity ? hist_count - history.capacity : 0;
        hp += (size_t)skip * 72;
        uint32_t keep = hist_count - skip;
        history.head = 0;
        history.count = keep;
        history.next_id = next_id;
        for (uint32_t i = 0; i < keep; ++i) {
            uint64_t bits[6];
            for (unsigned k = 0; k < 6; ++k)
                bits[k] = gb_get_u64(hp + 24 + k * 8);
            struct gb_cpu_history_sample s = {.id = gb_get_u64(hp),
                                              .sample_ns = gb_get_u64(hp + 8),
                                              .elapsed_ns = gb_get_u64(hp + 16)};
            memcpy(&s.busy, &bits[0], 8);
            memcpy(&s.busy_with_iowait, &bits[1], 8);
            memcpy(&s.user_share, &bits[2], 8);
            memcpy(&s.system_share, &bits[3], 8);
            memcpy(&s.iowait_share, &bits[4], 8);
            memcpy(&s.steal_share, &bits[5], 8);
            history.entries[i] = s;
            hp += 72;
        }
    }
    if (gb_get_u64(saved.data + 12) == sampler.interval)
        sampler.due = gb_get_u64(saved.data + 20);
    return 0;
}
static int shutdown(const struct gb_module_call *call)
{
    (void)call;
    gb_cpu_free(&state);
    gb_cpu_history_free(&history);
    psi = (struct gb_psi_state){};
    return gb_sampler_shutdown(&sampler);
}
const struct gb_module_hooks gb_module_hooks = {
    .init = init, .events = events, .save = save, .restore = restore, .shutdown = shutdown};
