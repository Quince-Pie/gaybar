#include "stats.h"
#include "protocol/error.h"

#include <limits.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

static int grow(void **array, uint32_t *capacity, uint32_t count, size_t stride)
{
    if (count <= *capacity)
        return 0;
    uint32_t next = *capacity ? *capacity : 32;
    while (next < count) {
        if (next > UINT32_MAX / 2) {
            next = UINT32_MAX;
            break;
        }
        next *= 2;
    }
    size_t bytes;
    if (ckd_mul(&bytes, next, stride))
        return -GB_EOVERFLOW;
    void *grown = realloc(*array, bytes);
    if (!grown && next != count) {
        if (ckd_mul(&bytes, count, stride))
            return -GB_EOVERFLOW;
        grown = realloc(*array, bytes);
        next = count;
    }
    if (!grown)
        return -GB_ENOMEM;
    *array = grown;
    *capacity = next;
    return 0;
}

static bool space(uint8_t c)
{
    return c == ' ' || c == '\t';
}
static int number(const uint8_t **position, const uint8_t *end, uint64_t *value)
{
    const uint8_t *p = *position;
    if (p == end || *p < '0' || *p > '9')
        return -GB_EPROTO;
    uint64_t result = 0;
    do {
        if (ckd_mul(&result, result, 10) || ckd_add(&result, result, *p - '0'))
            return -GB_EOVERFLOW;
        ++p;
    } while (p != end && *p >= '0' && *p <= '9');
    *position = p;
    *value = result;
    return 0;
}
static int raw_compare(const void *a, const void *b)
{
    uint64_t x = ((const struct gb_cpu_row *)a)->id, y = ((const struct gb_cpu_row *)b)->id;
    return (x > y) - (x < y);
}
static int name_compare(const void *a, const void *b)
{
    struct gb_bytes x = ((const struct gb_memory_field *)a)->name,
                    y = ((const struct gb_memory_field *)b)->name;
    uint32_t n = x.length < y.length ? x.length : y.length;
    int order = memcmp(x.data, y.data, n);
    return order ? order : (x.length > y.length) - (x.length < y.length);
}

struct gb_wide gb_cpu_sum(const struct gb_cpu_row *row, bool busy, bool include_iowait)
{
    struct gb_wide result = {};
    for (unsigned i = 0; i < 8; ++i) {
        if (busy && (i == 3 || (i == 4 && !include_iowait)))
            continue;
        if (ckd_add(&result.low, result.low, row->delta[i]))
            ++result.high;
    }
    return result;
}
double gb_wide_ratio(struct gb_wide numerator, struct gb_wide denominator)
{
    constexpr double two64 = 18446744073709551616.0;
    double n = (double)numerator.high * two64 + (double)numerator.low;
    double d = (double)denominator.high * two64 + (double)denominator.low;
    return n / d;
}

static void interval(struct gb_cpu_row *row, const struct gb_cpu_row *previous)
{
    row->interval = row->last_seen > previous->last_seen;
    for (unsigned i = 0; i < GB_CPU_COUNTERS; ++i) {
        if (row->raw[i] < previous->raw[i])
            row->interval = false;
        else
            row->delta[i] = row->raw[i] - previous->raw[i];
    }
    struct gb_wide total = gb_cpu_sum(row, false, false);
    if (!total.high && !total.low)
        row->interval = false;
    if (row->interval)
        row->elapsed = row->last_seen - previous->last_seen;
    else
        memset(row->delta, 0, sizeof(row->delta));
}

int gb_cpu_update(struct gb_cpu_state *state, struct gb_bytes bytes, uint64_t observed,
                  uint64_t source, uint32_t *error_offset)
{
    if (!state || !error_offset || !source || (bytes.length && !bytes.data))
        return -GB_EINVAL;
    *error_offset = 0;
    uint32_t parsed_count = 0, position = 0, previous = 0;
    uint32_t old_count = state->source == source ? state->count : 0;
    bool ordered = true;
    while (position < bytes.length) {
        *error_offset = position;
        const uint8_t *start = bytes.data + position;
        const uint8_t *end = memchr(start, '\n', bytes.length - position);
        if (!end)
            return -GB_EPROTO;
        position = (uint32_t)(end - bytes.data) + 1;
        if (end - start < 3 || memcmp(start, "cpu", 3))
            continue;
        const uint8_t *p = start + 3;
        uint64_t id = 0;
        if (p != end && *p >= '0' && *p <= '9') {
            const uint8_t *label = p;
            int result = number(&p, end, &id);
            if (result < 0)
                return result;
            if (id > INT_MAX || (p - label > 1 && *label == '0'))
                return -GB_EPROTO;
            ++id; /* Aggregate=0, kernel cpuN=N+1. Kernel IDs are nonnegative ints. */
        } else {
            if (p == end || *p == '-' || *p == '+')
                return -GB_EPROTO;
            if (!space(*p))
                continue; /* Unrelated future key with cpu prefix. */
        }
        if (p == end || !space(*p))
            return -GB_EPROTO;
        struct gb_cpu_row row = {.id = id, .last_seen = observed};
        for (unsigned i = 0; i < GB_CPU_COUNTERS; ++i) {
            while (p != end && space(*p))
                ++p;
            int result = number(&p, end, &row.raw[i]);
            if (result < 0) {
                *error_offset = (uint32_t)(p - bytes.data);
                return result;
            }
            if (p != end && !space(*p))
                return -GB_EPROTO;
        }
        while (p != end && space(*p))
            ++p;
        if (p != end)
            return -GB_EPROTO; /* Current Linux counter schema has ten fields. */
        if (parsed_count == UINT32_MAX)
            return -GB_EOVERFLOW;
        void *scratch = state->scratch;
        int result =
            grow(&scratch, &state->scratch_capacity, parsed_count + 1, sizeof(*state->scratch));
        if (result < 0)
            return result;
        state->scratch = scratch;
        if (parsed_count && state->scratch[parsed_count - 1].id >= id)
            ordered = false;
        if (ordered) {
            while (previous < old_count && state->rows[previous].id < id)
                ++previous;
            if (previous < old_count && state->rows[previous].id == id)
                interval(&row, &state->rows[previous]);
        } else {
            uint32_t low = 0, high = old_count;
            while (low < high) {
                uint32_t middle = low + (high - low) / 2;
                if (state->rows[middle].id < id)
                    low = middle + 1;
                else
                    high = middle;
            }
            if (low < old_count && state->rows[low].id == id)
                interval(&row, &state->rows[low]);
        }
        state->scratch[parsed_count++] = row;
    }
    if (!parsed_count)
        return -GB_EPROTO;
    if (!ordered)
        qsort(state->scratch, parsed_count, sizeof(*state->scratch), raw_compare);
    if (state->scratch[0].id != 0)
        return -GB_EPROTO;
    for (uint32_t i = 1; i < parsed_count; ++i)
        if (state->scratch[i - 1].id == state->scratch[i].id)
            return -GB_EPROTO;
    struct gb_cpu_row *old_rows = state->rows;
    uint32_t old_capacity = state->capacity;
    state->rows = state->scratch;
    state->capacity = state->scratch_capacity;
    state->scratch = old_rows;
    state->scratch_capacity = old_capacity;
    state->count = parsed_count;
    state->source = source;
    *error_offset = 0;
    return 0;
}
void gb_cpu_free(struct gb_cpu_state *state)
{
    if (state) {
        free(state->rows);
        free(state->scratch);
        *state = (struct gb_cpu_state){};
    }
}

static bool key(struct gb_bytes bytes, const char *name, size_t length)
{
    return bytes.length == length && !memcmp(bytes.data, name, length);
}
int gb_memory_parse(struct gb_memory_state *state, struct gb_bytes bytes, uint32_t *error_offset)
{
    if (!state || !error_offset || (bytes.length && !bytes.data))
        return -GB_EINVAL;
    state->count = 0;
    state->swap_present = false;
    state->total = state->available = state->used = state->swap_total = state->swap_free = 0;
    *error_offset = 0;
    uint32_t position = 0, count = 0;
    uint64_t total_value = 0, available_value = 0, swap_total_value = 0, swap_free_value = 0;
    bool total = false, available = false, swap_total = false, swap_free = false;
    while (position < bytes.length) {
        *error_offset = position;
        const uint8_t *p = bytes.data + position;
        const uint8_t *end = memchr(p, '\n', bytes.length - position);
        if (!end)
            return -GB_EPROTO;
        position = (uint32_t)(end - bytes.data) + 1;
        const uint8_t *colon = memchr(p, ':', (size_t)(end - p));
        if (!colon || colon == p)
            return -GB_EPROTO;
        for (const uint8_t *c = p; c < colon; ++c)
            if (*c <= 0x20 || *c >= 0x7f)
                return -GB_EPROTO;
        struct gb_bytes name = {p, (uint32_t)(colon - p)};
        p = colon + 1;
        while (p != end && space(*p))
            ++p;
        uint64_t value;
        int result = number(&p, end, &value);
        if (result < 0)
            return result;
        if (p != end && !space(*p))
            return -GB_EPROTO;
        while (p != end && space(*p))
            ++p;
        const uint8_t *unit_end = end;
        while (unit_end != p && space(unit_end[-1]))
            --unit_end;
        struct gb_bytes unit = {p, (uint32_t)(unit_end - p)};
        for (const uint8_t *c = p; c < unit_end; ++c)
            if (*c <= 0x20 || *c >= 0x7f)
                return -GB_EPROTO;
        bool kib = key(unit, "kB", 2);
        if (kib) {
            if (ckd_mul(&value, value, 1024))
                return -GB_EOVERFLOW;
            unit = GB_BYTES_LITERAL("bytes");
        } else if (!unit.length)
            unit = GB_BYTES_LITERAL("count");
        if (key(name, "MemTotal", 8)) {
            if (!kib)
                return -GB_EPROTO;
            total_value = value;
            total = true;
        }
        if (key(name, "MemAvailable", 12)) {
            if (!kib)
                return -GB_EPROTO;
            available_value = value;
            available = true;
        }
        if (key(name, "SwapTotal", 9)) {
            if (!kib)
                return -GB_EPROTO;
            swap_total_value = value;
            swap_total = true;
        }
        if (key(name, "SwapFree", 8)) {
            if (!kib)
                return -GB_EPROTO;
            swap_free_value = value;
            swap_free = true;
        }
        if (count == UINT32_MAX)
            return -GB_EOVERFLOW;
        void *fields = state->fields;
        result = grow(&fields, &state->capacity, count + 1, sizeof(*state->fields));
        if (result < 0)
            return result;
        state->fields = fields;
        state->fields[count++] = (struct gb_memory_field){name, unit, value};
    }
    if (!total || !available || available_value > total_value)
        return -GB_EPROTO;
    if (swap_total && swap_free && swap_free_value > swap_total_value)
        return -GB_EPROTO;
    qsort(state->fields, count, sizeof(*state->fields), name_compare);
    for (uint32_t i = 1; i < count; ++i)
        if (!name_compare(&state->fields[i - 1], &state->fields[i]))
            return -GB_EPROTO;
    state->total = total_value;
    state->available = available_value;
    state->used = total_value - available_value;
    state->swap_total = swap_total_value;
    state->swap_free = swap_free_value;
    state->swap_present = swap_total && swap_free;
    state->count = count;
    *error_offset = 0;
    return 0;
}
void gb_memory_free(struct gb_memory_state *state)
{
    if (state) {
        free(state->fields);
        *state = (struct gb_memory_state){};
    }
}

struct gb_wide gb_cpu_counter_wide(uint64_t ticks)
{
    return (struct gb_wide){ticks, 0};
}

static int psi_metric(const uint8_t **cursor, const uint8_t *end, const char *prefix,
                      size_t prefix_len, double *out)
{
    const uint8_t *p = *cursor;
    if ((size_t)(end - p) <= prefix_len || memcmp(p, prefix, prefix_len))
        return -GB_EPROTO;
    p += prefix_len;
    uint64_t whole = 0;
    const uint8_t *digits = p;
    while (p != end && *p >= '0' && *p <= '9') {
        if (ckd_mul(&whole, whole, 10) || ckd_add(&whole, whole, (uint64_t)(*p - '0')))
            return -GB_EOVERFLOW;
        ++p;
    }
    if (p == digits || p == end || *p != '.' || whole > 100)
        return -GB_EPROTO;
    ++p;
    const uint8_t *frac_start = p;
    uint64_t frac = 0, scale = 1;
    while (p != end && *p >= '0' && *p <= '9') {
        if ((size_t)(p - frac_start) >= 6)
            return -GB_EPROTO;
        frac = frac * 10 + (uint64_t)(*p - '0');
        scale *= 10;
        ++p;
    }
    if (p == frac_start || (whole == 100 && frac != 0))
        return -GB_EPROTO;
    *out = (double)whole + (double)frac / (double)scale;
    *cursor = p;
    return 0;
}

static int psi_line_parse(const uint8_t *p, const uint8_t *end, struct gb_psi_line *out)
{
    double avg10, avg60, avg300;
    int r = psi_metric(&p, end, "avg10=", 6, &avg10);
    if (r < 0)
        return r;
    if (p == end || *p != ' ')
        return -GB_EPROTO;
    ++p;
    r = psi_metric(&p, end, "avg60=", 6, &avg60);
    if (r < 0)
        return r;
    if (p == end || *p != ' ')
        return -GB_EPROTO;
    ++p;
    r = psi_metric(&p, end, "avg300=", 7, &avg300);
    if (r < 0)
        return r;
    if ((size_t)(end - p) <= 7 || memcmp(p, " total=", 7))
        return -GB_EPROTO;
    p += 7;
    uint64_t total;
    r = number(&p, end, &total);
    if (r < 0)
        return r;
    if (p != end)
        return -GB_EPROTO;
    *out = (struct gb_psi_line){
        .avg10 = avg10, .avg60 = avg60, .avg300 = avg300, .total_us = total, .present = true};
    return 0;
}

static void psi_interval(struct gb_psi_line *next, const struct gb_psi_line *prev, bool same_source,
                         uint64_t observed, uint64_t last_seen)
{
    if (!next->present || !prev->present || !same_source || observed <= last_seen ||
        next->total_us < prev->total_us)
        return;
    next->delta_us = next->total_us - prev->total_us;
    next->elapsed_ns = observed - last_seen;
    double ratio = ((double)next->delta_us * 1000.0) / (double)next->elapsed_ns;
    if (ratio < 0.0)
        ratio = 0.0;
    else if (ratio > 1.0)
        ratio = 1.0;
    next->stall_ratio = ratio;
    next->interval = true;
}

int gb_psi_update(struct gb_psi_state *state, struct gb_bytes bytes, uint64_t observed,
                  uint64_t source, uint32_t *error_offset)
{
    if (!state || !error_offset || !source || (bytes.length && !bytes.data))
        return -GB_EINVAL;
    *error_offset = 0;
    if (!bytes.length)
        return -GB_EPROTO;
    struct gb_psi_line some = {}, full = {};
    uint32_t position = 0;
    while (position < bytes.length) {
        *error_offset = position;
        const uint8_t *p = bytes.data + position;
        const uint8_t *end = memchr(p, '\n', bytes.length - position);
        if (!end)
            return -GB_EPROTO;
        position = (uint32_t)(end - bytes.data) + 1;
        if ((size_t)(end - p) > 5 && !memcmp(p, "some ", 5)) {
            if (some.present)
                return -GB_EPROTO;
            int r = psi_line_parse(p + 5, end, &some);
            if (r < 0)
                return r;
        } else if ((size_t)(end - p) > 5 && !memcmp(p, "full ", 5)) {
            if (!some.present || full.present)
                return -GB_EPROTO;
            int r = psi_line_parse(p + 5, end, &full);
            if (r < 0)
                return r;
        } else
            return -GB_EPROTO;
    }
    if (!some.present)
        return -GB_EPROTO;
    bool same_source = state->source == source;
    psi_interval(&some, &state->some, same_source, observed, state->last_seen);
    psi_interval(&full, &state->full, same_source, observed, state->last_seen);
    state->some = some;
    state->full = full;
    state->last_seen = observed;
    state->source = source;
    *error_offset = 0;
    return 0;
}

int gb_cgroup_value_parse(struct gb_bytes bytes, bool allow_max, uint64_t *value, bool *unlimited,
                          uint32_t *error_offset)
{
    if (!value || !unlimited || !error_offset || (bytes.length && !bytes.data))
        return -GB_EINVAL;
    *error_offset = 0;
    if (!bytes.length || bytes.data[bytes.length - 1] != '\n')
        return -GB_EPROTO;
    const uint8_t *p = bytes.data, *end = bytes.data + bytes.length - 1;
    if (allow_max && end - p == 3 && !memcmp(p, "max", 3)) {
        *value = 0;
        *unlimited = true;
        return 0;
    }
    uint64_t parsed = 0;
    int r = number(&p, end, &parsed);
    if (r < 0)
        return r;
    if (p != end)
        return -GB_EPROTO;
    *value = parsed;
    *unlimited = false;
    return 0;
}

int gb_cgroup_stat_parse(struct gb_cgroup_stat_state *state, struct gb_bytes bytes,
                         uint32_t *error_offset)
{
    if (!state || !error_offset || (bytes.length && !bytes.data))
        return -GB_EINVAL;
    state->count = 0;
    state->anon = state->file = state->kernel = state->slab = 0;
    state->sock = state->shmem = state->pgfault = state->pgmajfault = 0;
    state->known_mask = 0;
    *error_offset = 0;
    if (!bytes.length)
        return -GB_EPROTO;
    uint32_t position = 0, count = 0;
    while (position < bytes.length) {
        *error_offset = position;
        const uint8_t *p = bytes.data + position;
        const uint8_t *end = memchr(p, '\n', bytes.length - position);
        if (!end)
            return -GB_EPROTO;
        position = (uint32_t)(end - bytes.data) + 1;
        const uint8_t *sep = memchr(p, ' ', (size_t)(end - p));
        if (!sep || sep == p)
            return -GB_EPROTO;
        for (const uint8_t *c = p; c < sep; ++c)
            if (*c <= 0x20 || *c >= 0x7f)
                return -GB_EPROTO;
        struct gb_bytes name = {p, (uint32_t)(sep - p)};
        p = sep + 1;
        uint64_t val = 0;
        int r = number(&p, end, &val);
        if (r < 0)
            return r;
        if (p != end)
            return -GB_EPROTO;
        bool count_metric = key(name, "pgfault", 7) || key(name, "pgmajfault", 10) ||
                            (name.length >= 3 && !memcmp(name.data, "pg", 2));
        struct gb_bytes unit = count_metric ? GB_BYTES_LITERAL("count") : GB_BYTES_LITERAL("bytes");
        if (key(name, "anon", 4)) {
            state->anon = val;
            state->known_mask |= GB_CGROUP_ANON;
        } else if (key(name, "file", 4)) {
            state->file = val;
            state->known_mask |= GB_CGROUP_FILE;
        } else if (key(name, "kernel", 6)) {
            state->kernel = val;
            state->known_mask |= GB_CGROUP_KERNEL;
        } else if (key(name, "slab", 4)) {
            state->slab = val;
            state->known_mask |= GB_CGROUP_SLAB;
        } else if (key(name, "sock", 4)) {
            state->sock = val;
            state->known_mask |= GB_CGROUP_SOCK;
        } else if (key(name, "shmem", 5)) {
            state->shmem = val;
            state->known_mask |= GB_CGROUP_SHMEM;
        } else if (key(name, "pgfault", 7)) {
            state->pgfault = val;
            state->known_mask |= GB_CGROUP_PGFAULT;
        } else if (key(name, "pgmajfault", 10)) {
            state->pgmajfault = val;
            state->known_mask |= GB_CGROUP_PGMAJFAULT;
        }
        if (count == UINT32_MAX)
            return -GB_EOVERFLOW;
        void *fields = state->fields;
        r = grow(&fields, &state->capacity, count + 1, sizeof(*state->fields));
        if (r < 0)
            return r;
        state->fields = fields;
        state->fields[count++] = (struct gb_memory_field){name, unit, val};
    }
    if (!count)
        return -GB_EPROTO;
    qsort(state->fields, count, sizeof(*state->fields), name_compare);
    for (uint32_t i = 1; i < count; ++i)
        if (!name_compare(&state->fields[i - 1], &state->fields[i]))
            return -GB_EPROTO;
    state->count = count;
    *error_offset = 0;
    return 0;
}

void gb_cgroup_stat_free(struct gb_cgroup_stat_state *state)
{
    if (state) {
        free(state->fields);
        *state = (struct gb_cgroup_stat_state){};
    }
}

int gb_cpu_history_init(struct gb_cpu_history *history, uint32_t capacity)
{
    if (!history)
        return -GB_EINVAL;
    *history = (struct gb_cpu_history){.next_id = 1};
    if (!capacity)
        return 0;
    history->entries = calloc(capacity, sizeof(*history->entries));
    if (!history->entries)
        return -GB_ENOMEM;
    history->capacity = capacity;
    return 0;
}

void gb_cpu_history_free(struct gb_cpu_history *history)
{
    if (history) {
        free(history->entries);
        *history = (struct gb_cpu_history){};
    }
}

bool gb_cpu_history_sample(const struct gb_cpu_history *history, const struct gb_cpu_row *aggregate,
                           struct gb_cpu_history_sample *sample)
{
    if (!history || !history->capacity || !aggregate || !aggregate->interval ||
        history->next_id == UINT64_MAX)
        return false;
    struct gb_wide total = gb_cpu_sum(aggregate, false, false);
    struct gb_wide busy = gb_cpu_sum(aggregate, true, false);
    struct gb_wide with_wait = gb_cpu_sum(aggregate, true, true);
    struct gb_wide sys = {0, 0};
    if (ckd_add(&sys.low, aggregate->delta[2], aggregate->delta[5]))
        sys.high = 1;
    uint64_t next_low;
    if (ckd_add(&next_low, sys.low, aggregate->delta[6]))
        ++sys.high;
    sys.low = next_low;
    *sample = (struct gb_cpu_history_sample){
        .id = history->next_id,
        .sample_ns = aggregate->last_seen,
        .elapsed_ns = aggregate->elapsed,
        .busy = gb_wide_ratio(busy, total),
        .busy_with_iowait = gb_wide_ratio(with_wait, total),
        .user_share = gb_wide_ratio(gb_cpu_counter_wide(aggregate->delta[0]), total),
        .system_share = gb_wide_ratio(sys, total),
        .iowait_share = gb_wide_ratio(gb_cpu_counter_wide(aggregate->delta[4]), total),
        .steal_share = gb_wide_ratio(gb_cpu_counter_wide(aggregate->delta[7]), total)};
    return true;
}

void gb_cpu_history_commit(struct gb_cpu_history *history,
                           const struct gb_cpu_history_sample *sample)
{
    uint32_t slot = history->head;
    if (history->count < history->capacity) {
        slot = (uint32_t)(((uint64_t)slot + history->count) % history->capacity);
        ++history->count;
    } else {
        history->head = (slot + 1) % history->capacity;
    }
    history->entries[slot] = *sample;
    ++history->next_id;
}

const struct gb_cpu_history_sample *gb_cpu_history_at(const struct gb_cpu_history *history,
                                                      uint32_t index)
{
    if (!history || index >= history->count)
        return nullptr;
    return &history->entries[((uint64_t)history->head + index) % history->capacity];
}

int gb_memory_history_init(struct gb_memory_history *history, uint32_t capacity)
{
    if (!history)
        return -GB_EINVAL;
    *history = (struct gb_memory_history){.next_id = 1};
    if (!capacity)
        return 0;
    history->entries = calloc(capacity, sizeof(*history->entries));
    if (!history->entries)
        return -GB_ENOMEM;
    history->capacity = capacity;
    return 0;
}

void gb_memory_history_free(struct gb_memory_history *history)
{
    if (history) {
        free(history->entries);
        *history = (struct gb_memory_history){};
    }
}

bool gb_memory_history_sample(const struct gb_memory_history *history,
                              const struct gb_memory_state *state, uint64_t observed,
                              struct gb_memory_history_sample *sample)
{
    if (!history || !history->capacity || !state || history->next_id == UINT64_MAX)
        return false;
    *sample = (struct gb_memory_history_sample){
        .id = history->next_id,
        .sample_ns = observed,
        .total = state->total,
        .used = state->used,
        .available = state->available,
        .swap_total = state->swap_total,
        .swap_used = state->swap_present ? state->swap_total - state->swap_free : 0,
        .used_ratio = state->total ? (double)state->used / (double)state->total : 0.0,
        .swap_present = state->swap_present};
    return true;
}

void gb_memory_history_commit(struct gb_memory_history *history,
                              const struct gb_memory_history_sample *sample)
{
    uint32_t slot = history->head;
    if (history->count < history->capacity) {
        slot = (uint32_t)(((uint64_t)slot + history->count) % history->capacity);
        ++history->count;
    } else {
        history->head = (slot + 1) % history->capacity;
    }
    history->entries[slot] = *sample;
    ++history->next_id;
}

const struct gb_memory_history_sample *gb_memory_history_at(const struct gb_memory_history *history,
                                                            uint32_t index)
{
    if (!history || index >= history->count)
        return nullptr;
    return &history->entries[((uint64_t)history->head + index) % history->capacity];
}
