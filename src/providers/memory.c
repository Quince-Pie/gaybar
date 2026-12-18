#include "module/model_writer.h"
#include "sampled.h"
#include "stats.h"

#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

enum {
    EXTRA_MEM_PSI,
    EXTRA_IO_PSI,
    EXTRA_CG_CURRENT,
    EXTRA_CG_MAX,
    EXTRA_CG_STAT,
    EXTRA_CG_PSI,
    MEMORY_EXTRAS
};

static struct gb_sampler sampler;
static struct gb_memory_state state;
static struct gb_memory_history history;
static struct gb_psi_state mem_psi, io_psi, cgroup_psi;
static struct cgroup_sample {
    struct gb_cgroup_stat_state stat;
    uint64_t current, max, observed, source;
    bool has_current, has_max, unlimited;
} cgroup;
static struct gb_column_spec *schema, *cg_schema;
static struct gb_write_column *fields, *cg_fields;
static uint32_t capacity, cg_capacity;

static int publish_psi(struct gb_bytes model_name, const struct gb_psi_state *psi,
                       uint64_t observed, uint64_t source)
{
    static const struct gb_column_spec spec[] = {
        {GB_BYTES_LITERAL("kind"), GB_BYTES_LITERAL("text"), GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("avg10"), GB_BYTES_LITERAL("percent"), GB_VALUE_F64, false},
        {GB_BYTES_LITERAL("avg60"), GB_BYTES_LITERAL("percent"), GB_VALUE_F64, false},
        {GB_BYTES_LITERAL("avg300"), GB_BYTES_LITERAL("percent"), GB_VALUE_F64, false},
        {GB_BYTES_LITERAL("total_us"), GB_BYTES_LITERAL("us"), GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("delta_us"), GB_BYTES_LITERAL("us"), GB_VALUE_U64, true},
        {GB_BYTES_LITERAL("elapsed_ns"), GB_BYTES_LITERAL("ns"), GB_VALUE_U64, true},
        {GB_BYTES_LITERAL("stall_ratio"), GB_BYTES_LITERAL("ratio"), GB_VALUE_F64, true}};
    struct gb_write_column cols[8];
    uint32_t rows = 1u + (psi->full.present ? 1u : 0u);
    uint32_t text_bytes = 4u + (psi->full.present ? 4u : 0u), length;
    int r = gb_model_size(spec, 8, rows, text_bytes, &length);
    if (r < 0)
        return r;
    uint8_t *model;
    r = gb_module_model(model_name, length, &model);
    if (r < 0)
        return r;
    struct gb_model_writer w;
    r = gb_model_write_begin(&w, model, length, spec, cols, 8, rows, text_bytes, observed, source);
    if (r < 0)
        return r;
    const struct gb_psi_line *lines[2] = {&psi->some, &psi->full};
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
    return 0;
}

static int publish_history(const struct gb_memory_state *value, uint64_t observed, uint64_t source)
{
    if (!history.capacity)
        return 0;
    static const struct gb_column_spec spec[] = {
        {GB_BYTES_LITERAL("sample_ns"), GB_BYTES_LITERAL("ns"), GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("total"), GB_BYTES_LITERAL("bytes"), GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("used"), GB_BYTES_LITERAL("bytes"), GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("available"), GB_BYTES_LITERAL("bytes"), GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("used_ratio"), GB_BYTES_LITERAL("ratio"), GB_VALUE_F64, false},
        {GB_BYTES_LITERAL("swap_total"), GB_BYTES_LITERAL("bytes"), GB_VALUE_U64, true},
        {GB_BYTES_LITERAL("swap_used"), GB_BYTES_LITERAL("bytes"), GB_VALUE_U64, true}};
    struct gb_write_column cols[7];
    struct gb_memory_history_sample pending;
    bool append = gb_memory_history_sample(&history, value, observed, &pending);
    uint32_t skip = append && history.count == history.capacity;
    uint32_t retained = history.count - skip;
    uint32_t rows = retained + (uint32_t)append;
    uint32_t length;
    int r = gb_model_size(spec, 7, rows, 0, &length);
    if (r < 0)
        return r;
    uint8_t *model;
    r = gb_module_model(GB_BYTES_LITERAL("memory_history"), length, &model);
    if (r < 0)
        return r;
    struct gb_model_writer w;
    r = gb_model_write_begin(&w, model, length, spec, cols, 7, rows, 0, observed, source);
    if (r < 0)
        return r;
    for (uint32_t i = 0; i < rows; ++i) {
        const struct gb_memory_history_sample *s =
            i == retained ? &pending : gb_memory_history_at(&history, i + skip);
        r = gb_model_write_id(&w, i, s->id);
        if (!r)
            r = gb_model_write_u64(&w, i, 0, s->sample_ns);
        if (!r)
            r = gb_model_write_u64(&w, i, 1, s->total);
        if (!r)
            r = gb_model_write_u64(&w, i, 2, s->used);
        if (!r)
            r = gb_model_write_u64(&w, i, 3, s->available);
        if (!r)
            r = gb_model_write_f64(&w, i, 4, s->used_ratio);
        if (!r && s->swap_present) {
            r = gb_model_write_u64(&w, i, 5, s->swap_total);
            if (!r)
                r = gb_model_write_u64(&w, i, 6, s->swap_used);
        }
        if (r < 0)
            return r;
    }
    if (append)
        gb_memory_history_commit(&history, &pending);
    return 0;
}

static int publish_cgroup_summary(const struct cgroup_sample *sample)
{
    if (!sample->has_current && !sample->has_max && !sample->stat.count)
        return 0;
    static const struct gb_column_spec spec[] = {
        {GB_BYTES_LITERAL("current"), GB_BYTES_LITERAL("bytes"), GB_VALUE_U64, true},
        {GB_BYTES_LITERAL("max"), GB_BYTES_LITERAL("bytes"), GB_VALUE_U64, true},
        {GB_BYTES_LITERAL("unlimited"), GB_BYTES_LITERAL("bool"), GB_VALUE_BOOL, true},
        {GB_BYTES_LITERAL("available"), GB_BYTES_LITERAL("bytes"), GB_VALUE_U64, true},
        {GB_BYTES_LITERAL("usage_ratio"), GB_BYTES_LITERAL("ratio"), GB_VALUE_F64, true},
        {GB_BYTES_LITERAL("anon"), GB_BYTES_LITERAL("bytes"), GB_VALUE_U64, true},
        {GB_BYTES_LITERAL("file"), GB_BYTES_LITERAL("bytes"), GB_VALUE_U64, true},
        {GB_BYTES_LITERAL("kernel"), GB_BYTES_LITERAL("bytes"), GB_VALUE_U64, true},
        {GB_BYTES_LITERAL("slab"), GB_BYTES_LITERAL("bytes"), GB_VALUE_U64, true}};
    struct gb_write_column cols[9];
    uint32_t length;
    int r = gb_model_size(spec, 9, 1, 0, &length);
    if (r < 0)
        return r;
    uint8_t *model;
    r = gb_module_model(GB_BYTES_LITERAL("cgroup_summary"), length, &model);
    if (r < 0)
        return r;
    struct gb_model_writer w;
    r = gb_model_write_begin(&w, model, length, spec, cols, 9, 1, 0, sample->observed,
                             sample->source);
    if (r < 0)
        return r;
    if (sample->has_current)
        r = gb_model_write_u64(&w, 0, 0, sample->current);
    if (!r && sample->has_max) {
        r = gb_model_write_bool(&w, 0, 2, sample->unlimited);
        if (!r && !sample->unlimited) {
            r = gb_model_write_u64(&w, 0, 1, sample->max);
            if (!r && sample->has_current) {
                uint64_t avail = sample->max > sample->current ? sample->max - sample->current : 0;
                r = gb_model_write_u64(&w, 0, 3, avail);
                if (!r && sample->max) {
                    double ratio = (double)sample->current / (double)sample->max;
                    r = gb_model_write_f64(&w, 0, 4, ratio > 1.0 ? 1.0 : ratio);
                }
            }
        }
    }
    if (!r && (sample->stat.known_mask & GB_CGROUP_ANON))
        r = gb_model_write_u64(&w, 0, 5, sample->stat.anon);
    if (!r && (sample->stat.known_mask & GB_CGROUP_FILE))
        r = gb_model_write_u64(&w, 0, 6, sample->stat.file);
    if (!r && (sample->stat.known_mask & GB_CGROUP_KERNEL))
        r = gb_model_write_u64(&w, 0, 7, sample->stat.kernel);
    if (!r && (sample->stat.known_mask & GB_CGROUP_SLAB))
        r = gb_model_write_u64(&w, 0, 8, sample->stat.slab);
    return r;
}

static int consume_extra(uint32_t index, struct gb_bytes bytes, uint64_t observed, uint64_t source,
                         uint32_t *offset)
{
    if (index == EXTRA_MEM_PSI || index == EXTRA_IO_PSI || index == EXTRA_CG_PSI) {
        struct gb_psi_state *current = index == EXTRA_MEM_PSI  ? &mem_psi
                                       : index == EXTRA_IO_PSI ? &io_psi
                                                               : &cgroup_psi;
        struct gb_bytes name = index == EXTRA_MEM_PSI  ? GB_BYTES_LITERAL("memory_pressure")
                               : index == EXTRA_IO_PSI ? GB_BYTES_LITERAL("io_pressure")
                                                       : GB_BYTES_LITERAL("cgroup_pressure");
        struct gb_psi_state sample = *current;
        int r = gb_psi_update(&sample, bytes, observed, source, offset);
        if (!r)
            r = publish_psi(name, &sample, observed, source);
        if (!r)
            *current = sample;
        return r;
    }
    struct cgroup_sample sample = cgroup;
    int r;
    if (index == EXTRA_CG_CURRENT || index == EXTRA_CG_MAX) {
        bool unlimited;
        uint64_t val;
        r = gb_cgroup_value_parse(bytes, index == EXTRA_CG_MAX, &val, &unlimited, offset);
        if (r)
            return r;
        if (index == EXTRA_CG_MAX) {
            sample.max = val;
            sample.unlimited = unlimited;
            sample.has_max = true;
        } else {
            sample.current = val;
            sample.has_current = true;
        }
    } else if (index == EXTRA_CG_STAT) {
        r = gb_cgroup_stat_parse(&sample.stat, bytes, offset);
        /* Field names borrow the current event. Only summary scalars are retained. */
        cgroup.stat.fields = sample.stat.fields;
        cgroup.stat.capacity = sample.stat.capacity;
        if (r)
            return r;
        if (sample.stat.count > cg_capacity) {
            size_t sb, fb;
            if (ckd_mul(&sb, sample.stat.count, sizeof(*cg_schema)) ||
                ckd_mul(&fb, sample.stat.count, sizeof(*cg_fields)))
                return -GB_EOVERFLOW;
            void *grown = realloc(cg_schema, sb);
            if (!grown)
                return -GB_ENOMEM;
            cg_schema = grown;
            grown = realloc(cg_fields, fb);
            if (!grown)
                return -GB_ENOMEM;
            cg_fields = grown;
            cg_capacity = sample.stat.count;
        }
        for (uint32_t i = 0; i < sample.stat.count; ++i)
            cg_schema[i] = (struct gb_column_spec){sample.stat.fields[i].name,
                                                   sample.stat.fields[i].unit, GB_VALUE_U64, false};
        uint32_t length;
        r = gb_model_size(cg_schema, sample.stat.count, 1, 0, &length);
        if (r < 0)
            return r;
        uint8_t *model;
        r = gb_module_model(GB_BYTES_LITERAL("cgroup_stat"), length, &model);
        if (r < 0)
            return r;
        struct gb_model_writer w;
        r = gb_model_write_begin(&w, model, length, cg_schema, cg_fields, sample.stat.count, 1, 0,
                                 observed, source);
        for (uint32_t i = 0; !r && i < sample.stat.count; ++i)
            r = gb_model_write_u64(&w, 0, i, sample.stat.fields[i].value);
        if (r < 0)
            return r;
    } else
        return -GB_EPROTO;
    sample.observed = observed;
    sample.source = source;
    r = publish_cgroup_summary(&sample);
    if (!r)
        cgroup = sample;
    return r;
}

static int publish_summary(const struct gb_memory_state *sample, uint64_t observed, uint64_t source)
{
    static const struct gb_column_spec summary[] = {
        {GB_BYTES_LITERAL("available"), GB_BYTES_LITERAL("bytes"), GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("swap_free"), GB_BYTES_LITERAL("bytes"), GB_VALUE_U64, true},
        {GB_BYTES_LITERAL("swap_total"), GB_BYTES_LITERAL("bytes"), GB_VALUE_U64, true},
        {GB_BYTES_LITERAL("swap_used"), GB_BYTES_LITERAL("bytes"), GB_VALUE_U64, true},
        {GB_BYTES_LITERAL("total"), GB_BYTES_LITERAL("bytes"), GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("used"), GB_BYTES_LITERAL("bytes"), GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("stale"), GB_BYTES_LITERAL("bool"), GB_VALUE_BOOL, false},
        {GB_BYTES_LITERAL("last_success_ns"), GB_BYTES_LITERAL("ns"), GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("error"), GB_BYTES_LITERAL("errno"), GB_VALUE_U64, false}};
    struct gb_write_column summary_fields[9];
    uint32_t length;
    uint8_t *model;
    struct gb_model_writer writer;
    int result = gb_model_size(summary, 9, 1, 0, &length);
    if (!result)
        result = gb_module_model(GB_BYTES_LITERAL("summary"), length, &model);
    if (!result)
        result = gb_model_write_begin(&writer, model, length, summary, summary_fields, 9, 1, 0,
                                      observed, source);
    if (!result)
        result = gb_model_write_u64(&writer, 0, 0, sample->available);
    if (!result)
        result = gb_model_write_u64(&writer, 0, 4, sample->total);
    if (!result)
        result = gb_model_write_u64(&writer, 0, 5, sample->used);
    if (!result && sample->swap_present) {
        result = gb_model_write_u64(&writer, 0, 1, sample->swap_free);
        if (!result)
            result = gb_model_write_u64(&writer, 0, 2, sample->swap_total);
        if (!result)
            result = gb_model_write_u64(&writer, 0, 3, sample->swap_total - sample->swap_free);
    }
    if (!result)
        result = gb_model_write_bool(&writer, 0, 6, sampler.stale);
    if (!result)
        result = gb_model_write_u64(&writer, 0, 7,
                                    sampler.last_success_ns ? sampler.last_success_ns : observed);
    if (!result)
        result = gb_model_write_u64(
            &writer, 0, 8, sampler.last_error < 0 ? (uint64_t)-(int64_t)sampler.last_error : 0);
    return result;
}
static int publish_stale_memory(uint64_t observed)
{
    return state.count ? publish_summary(&state, observed, sampler.file.source) : 0;
}
static int consume(struct gb_bytes bytes, uint64_t observed, uint64_t source, uint32_t *offset)
{
    struct gb_memory_state sample = {.fields = state.fields, .capacity = state.capacity};
    int result = gb_memory_parse(&sample, bytes, offset);
    /* Field names borrow this event. Only scalar totals and count represent the
     * last publication; the field allocation can be reused even after a rejection. */
    state.fields = sample.fields;
    state.capacity = sample.capacity;
    if (result < 0)
        return result;
    if (sample.count > capacity) {
        size_t schema_bytes, field_bytes;
        if (ckd_mul(&schema_bytes, sample.count, sizeof(*schema)) ||
            ckd_mul(&field_bytes, sample.count, sizeof(*fields)))
            return -GB_EOVERFLOW;
        void *grown = realloc(schema, schema_bytes);
        if (!grown)
            return -GB_ENOMEM;
        schema = grown;
        grown = realloc(fields, field_bytes);
        if (!grown)
            return -GB_ENOMEM;
        fields = grown;
        capacity = sample.count;
    }
    for (uint32_t i = 0; i < sample.count; ++i)
        schema[i] = (struct gb_column_spec){sample.fields[i].name, sample.fields[i].unit,
                                            GB_VALUE_U64, false};
    uint32_t length;
    result = gb_model_size(schema, sample.count, 1, 0, &length);
    if (result < 0)
        return result;
    uint8_t *model;
    result = gb_module_model(GB_BYTES_LITERAL("memory"), length, &model);
    if (result < 0)
        return result;
    struct gb_model_writer writer;
    result = gb_model_write_begin(&writer, model, length, schema, fields, sample.count, 1, 0,
                                  observed, source);
    for (uint32_t i = 0; !result && i < sample.count; ++i)
        result = gb_model_write_u64(&writer, 0, i, sample.fields[i].value);
    if (result < 0)
        return result;
    result = publish_summary(&sample, observed, source);
    if (result < 0)
        return result;
    result = publish_history(&sample, observed, source);
    if (!result)
        state = sample;
    return result;
}
static int init(const struct gb_module_call *call)
{
    static const struct gb_bytes extra_names[MEMORY_EXTRAS] = {GB_BYTES_LITERAL("psi"),
                                                               GB_BYTES_LITERAL("io_psi"),
                                                               GB_BYTES_LITERAL("cgroup_current"),
                                                               GB_BYTES_LITERAL("cgroup_max"),
                                                               GB_BYTES_LITERAL("cgroup_stat"),
                                                               GB_BYTES_LITERAL("cgroup_pressure")};
    int r = gb_sampler_init_with_extras(&sampler, call, extra_names, MEMORY_EXTRAS);
    sampler.on_stale = publish_stale_memory;
    if (!r)
        r = gb_memory_history_init(&history, sampler.history_samples);
    return r;
}
static int events(const struct gb_module_call *call)
{
    return gb_sampler_events_with_extras(&sampler, call, consume, consume_extra);
}
static int save(const struct gb_module_call *call)
{
    (void)call;
    bool v2 = history.count != 0;
    uint32_t size = 28, hist_bytes = 0;
    if (v2 && (ckd_mul(&hist_bytes, history.count, 65) || ckd_add(&size, 40, hist_bytes)))
        return -GB_EOVERFLOW;
    uint8_t *p;
    int result = gb_module_record(GB_COMMAND_STATE, 0, size, &p);
    if (!result) {
        gb_put_u32(p, v2 ? 0x3253504d : 0x3153504d);
        gb_put_u64(p + 4, sampler.file.source);
        gb_put_u64(p + 12, sampler.interval);
        gb_put_u64(p + 20, sampler.due);
        if (v2) {
            gb_put_u32(p + 28, history.count);
            gb_put_u64(p + 32, history.next_id);
            uint8_t *hp = p + 40;
            for (uint32_t i = 0; i < history.count; ++i) {
                const struct gb_memory_history_sample *s = gb_memory_history_at(&history, i);
                uint64_t ratio_bits = 0;
                memcpy(&ratio_bits, &s->used_ratio, 8);
                gb_put_u64(hp, s->id);
                gb_put_u64(hp + 8, s->sample_ns);
                gb_put_u64(hp + 16, s->total);
                gb_put_u64(hp + 24, s->used);
                gb_put_u64(hp + 32, s->available);
                gb_put_u64(hp + 40, s->swap_total);
                gb_put_u64(hp + 48, s->swap_used);
                gb_put_u64(hp + 56, ratio_bits);
                hp[64] = s->swap_present ? 1 : 0;
                hp += 65;
            }
        }
    }
    return result;
}
static int restore(const struct gb_module_call *call)
{
    struct gb_bytes saved;
    int result = gb_sampler_state_record(call, &saved);
    if (result < 0 || saved.length < 4)
        return -GB_EPROTO;
    uint32_t magic = gb_get_u32(saved.data);
    uint32_t hist_count = 0;
    if (magic == 0x3153504d) {
        if (saved.length != 28)
            return -GB_EPROTO;
    } else if (magic == 0x3253504d) {
        uint32_t hist_bytes, expected;
        if (saved.length < 40)
            return -GB_EPROTO;
        hist_count = gb_get_u32(saved.data + 28);
        if (hist_count > GB_SAMPLER_MAX_HISTORY || ckd_mul(&hist_bytes, hist_count, 65) ||
            ckd_add(&expected, 40, hist_bytes) || expected != saved.length)
            return -GB_EPROTO;
        uint64_t previous = 0, next_id = gb_get_u64(saved.data + 32);
        if (!next_id)
            return -GB_EPROTO;
        const uint8_t *sample = saved.data + 40;
        for (uint32_t i = 0; i < hist_count; ++i, sample += 65) {
            uint64_t id = gb_get_u64(sample);
            if (id <= previous || id >= next_id || sample[64] > 1 ||
                !gb_sampler_finite_sample(sample + 56))
                return -GB_EPROTO;
            previous = id;
        }
    } else
        return -GB_ENOTSUP;
    if (gb_get_u64(saved.data + 4) == sampler.file.source) {
        if (gb_get_u64(saved.data + 12) == sampler.interval)
            sampler.due = gb_get_u64(saved.data + 20);
        if (magic == 0x3253504d && history.capacity && hist_count) {
            uint64_t next_id = gb_get_u64(saved.data + 32);
            const uint8_t *hp = saved.data + 40;
            uint32_t skip = hist_count > history.capacity ? hist_count - history.capacity : 0;
            hp += (size_t)skip * 65;
            uint32_t keep = hist_count - skip;
            history.head = 0;
            history.count = keep;
            history.next_id = next_id;
            for (uint32_t i = 0; i < keep; ++i) {
                uint64_t ratio_bits = gb_get_u64(hp + 56);
                struct gb_memory_history_sample s = {.id = gb_get_u64(hp),
                                                     .sample_ns = gb_get_u64(hp + 8),
                                                     .total = gb_get_u64(hp + 16),
                                                     .used = gb_get_u64(hp + 24),
                                                     .available = gb_get_u64(hp + 32),
                                                     .swap_total = gb_get_u64(hp + 40),
                                                     .swap_used = gb_get_u64(hp + 48),
                                                     .swap_present = hp[64] != 0};
                memcpy(&s.used_ratio, &ratio_bits, 8);
                history.entries[i] = s;
                hp += 65;
            }
        }
    }
    return 0;
}
static int shutdown(const struct gb_module_call *call)
{
    (void)call;
    gb_memory_free(&state);
    gb_memory_history_free(&history);
    gb_cgroup_stat_free(&cgroup.stat);
    free(schema);
    free(fields);
    free(cg_schema);
    free(cg_fields);
    schema = cg_schema = nullptr;
    fields = cg_fields = nullptr;
    capacity = cg_capacity = 0;
    mem_psi = io_psi = cgroup_psi = (struct gb_psi_state){};
    cgroup = (struct cgroup_sample){};
    return gb_sampler_shutdown(&sampler);
}
const struct gb_module_hooks gb_module_hooks = {
    .init = init, .events = events, .save = save, .restore = restore, .shutdown = shutdown};
