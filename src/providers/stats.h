#ifndef GAYBAR_PROVIDERS_STATS_H
#define GAYBAR_PROVIDERS_STATS_H

#include "protocol/value.h"

enum { GB_CPU_COUNTERS = 10 };
struct gb_wide {
    uint64_t low, high;
};
struct gb_cpu_row {
    uint64_t id, raw[GB_CPU_COUNTERS], delta[GB_CPU_COUNTERS], last_seen, elapsed;
    bool interval;
};
struct gb_cpu_state {
    struct gb_cpu_row *rows, *scratch;
    uint32_t count, capacity, scratch_capacity;
    uint64_t source;
};
struct gb_memory_field {
    struct gb_bytes name, unit;
    uint64_t value;
};
struct gb_memory_state {
    struct gb_memory_field *fields;
    uint32_t count, capacity;
    uint64_t total, available, used, swap_total, swap_free;
    bool swap_present;
};
struct gb_psi_line {
    double avg10, avg60, avg300, stall_ratio;
    uint64_t total_us, delta_us, elapsed_ns;
    bool present, interval;
};
struct gb_psi_state {
    struct gb_psi_line some, full;
    uint64_t last_seen, source;
};
struct gb_cgroup_stat_state {
    struct gb_memory_field *fields;
    uint32_t count, capacity;
    uint64_t anon, file, kernel, slab, sock, shmem, pgfault, pgmajfault;
    uint32_t known_mask;
};
enum : uint32_t {
    GB_CGROUP_ANON = 1u << 0,
    GB_CGROUP_FILE = 1u << 1,
    GB_CGROUP_KERNEL = 1u << 2,
    GB_CGROUP_SLAB = 1u << 3,
    GB_CGROUP_SOCK = 1u << 4,
    GB_CGROUP_SHMEM = 1u << 5,
    GB_CGROUP_PGFAULT = 1u << 6,
    GB_CGROUP_PGMAJFAULT = 1u << 7
};
struct gb_cpu_history_sample {
    uint64_t id, sample_ns, elapsed_ns;
    double busy, busy_with_iowait, user_share, system_share, iowait_share, steal_share;
};
struct gb_cpu_history {
    struct gb_cpu_history_sample *entries;
    uint32_t capacity, count, head;
    uint64_t next_id;
};
struct gb_memory_history_sample {
    uint64_t id, sample_ns, total, used, available, swap_total, swap_used;
    double used_ratio;
    bool swap_present;
};
struct gb_memory_history {
    struct gb_memory_history_sample *entries;
    uint32_t capacity, count, head;
    uint64_t next_id;
};

[[nodiscard]] int gb_cpu_update(struct gb_cpu_state *state, struct gb_bytes bytes,
                                uint64_t observed, uint64_t source, uint32_t *error_offset);
void gb_cpu_free(struct gb_cpu_state *state);
struct gb_wide gb_cpu_sum(const struct gb_cpu_row *row, bool busy, bool include_iowait);
struct gb_wide gb_cpu_counter_wide(uint64_t ticks);
double gb_wide_ratio(struct gb_wide numerator, struct gb_wide denominator);
/* Memory fields borrow the supplied snapshot until the next parse/free. A
 * failure exports no fields; native publication retains the preceding model. */
[[nodiscard]] int gb_memory_parse(struct gb_memory_state *state, struct gb_bytes bytes,
                                  uint32_t *error_offset);
void gb_memory_free(struct gb_memory_state *state);
[[nodiscard]] int gb_psi_update(struct gb_psi_state *state, struct gb_bytes bytes,
                                uint64_t observed, uint64_t source, uint32_t *error_offset);
[[nodiscard]] int gb_cgroup_value_parse(struct gb_bytes bytes, bool allow_max, uint64_t *value,
                                        bool *unlimited, uint32_t *error_offset);
[[nodiscard]] int gb_cgroup_stat_parse(struct gb_cgroup_stat_state *state, struct gb_bytes bytes,
                                       uint32_t *error_offset);
void gb_cgroup_stat_free(struct gb_cgroup_stat_state *state);
[[nodiscard]] int gb_cpu_history_init(struct gb_cpu_history *history, uint32_t capacity);
void gb_cpu_history_free(struct gb_cpu_history *history);
bool gb_cpu_history_sample(const struct gb_cpu_history *history, const struct gb_cpu_row *aggregate,
                           struct gb_cpu_history_sample *sample);
void gb_cpu_history_commit(struct gb_cpu_history *history,
                           const struct gb_cpu_history_sample *sample);
const struct gb_cpu_history_sample *gb_cpu_history_at(const struct gb_cpu_history *history,
                                                      uint32_t index);
[[nodiscard]] int gb_memory_history_init(struct gb_memory_history *history, uint32_t capacity);
void gb_memory_history_free(struct gb_memory_history *history);
bool gb_memory_history_sample(const struct gb_memory_history *history,
                              const struct gb_memory_state *state, uint64_t observed,
                              struct gb_memory_history_sample *sample);
void gb_memory_history_commit(struct gb_memory_history *history,
                              const struct gb_memory_history_sample *sample);
const struct gb_memory_history_sample *gb_memory_history_at(const struct gb_memory_history *history,
                                                            uint32_t index);

#endif
