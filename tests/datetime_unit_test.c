#include "protocol/error.h"
#include "providers/datetime_clock.h"
#include "providers/datetime_frame.h"
#include "providers/stats.h"
#include "support.h"

#include <inttypes.h>
#include <math.h>
#include <string.h>

/* ---- unified mock SDK for datetime_clock & datetime_frame ---------------- */

static uint32_t mock_credits, mock_available;
static int mock_emission_error;
static unsigned mock_bad_clock_grants;
static bool mock_bad_frame_grant;

static struct gb_module_clock_result mock_clock_incoming;
static struct gb_module_frame_result mock_frame_incoming;
static struct gb_module_cancel_result mock_cancellation;

static struct {
    enum gb_record_kind kind;
    uint64_t capability, operation, generation, deadline;
} clock_sent[4];
static unsigned clock_sent_count;

static struct {
    enum gb_record_kind kind;
    uint64_t operation, target, generation;
    enum gb_frame_update update;
    uint32_t count;
} frame_sent;
static unsigned frame_sent_count;

uint32_t gb_module_request_credits(void)
{
    return mock_credits;
}

uint32_t gb_module_output_available(void)
{
    return mock_available;
}

int gb_module_grant(const struct gb_module_call *call, struct gb_bytes name,
                    enum gb_capability_kind kind, struct gb_module_grant *out)
{
    (void)call;
    if (kind == GB_CAP_CLOCK) {
        CHECK((name.length == 4 && !memcmp(name.data, "time", 4)) ||
              (name.length == 7 && !memcmp(name.data, "changes", 7)));
        *out = (struct gb_module_grant){
            .capability = name.length == 4 ? 10 : 20, .source = 77, .kind = GB_CAP_CLOCK};
        if (mock_bad_clock_grants == 1 && name.length == 7)
            ++out->source;
        if (mock_bad_clock_grants == 2)
            out->capability = 10;
        if (mock_bad_clock_grants == 3)
            out->source = 0;
        return 0;
    }
    CHECK(kind == GB_CAP_FRAME && name.length == 6 && !memcmp(name.data, "frames", 6));
    *out = (struct gb_module_grant){.capability = 30,
                                    .source = mock_bad_frame_grant ? 0 : 77,
                                    .limit = 4096,
                                    .kind = GB_CAP_FRAME};
    return 0;
}

int gb_module_clock(uint64_t capability, uint64_t operation, uint64_t source, uint64_t generation,
                    uint64_t deadline)
{
    CHECK(mock_credits && mock_available >= 48 && source == 77 && clock_sent_count < 4);
    if (mock_emission_error)
        return mock_emission_error;
    --mock_credits;
    mock_available -= 48;
    clock_sent[clock_sent_count++] =
        (typeof(*clock_sent)){GB_COMMAND_CLOCK, capability, operation, generation, deadline};
    return 0;
}

int gb_module_frame(uint64_t capability, uint64_t operation, uint64_t source, uint64_t generation,
                    enum gb_frame_update update, const struct gb_frame_target *targets,
                    uint32_t count)
{
    CHECK(update <= GB_FRAME_PATCH);
    CHECK(capability == 30 && source == 77 && mock_credits && count <= 2 && (!count || targets) &&
          mock_available >=
              GB_RECORD_HEADER + GB_FRAME_REQUEST_HEADER + count * GB_FRAME_TARGET_BYTES);
    if (mock_emission_error)
        return mock_emission_error;
    --mock_credits;
    ++frame_sent_count;
    frame_sent = (typeof(frame_sent)){GB_COMMAND_FRAME, operation, 0, generation, update, count};
    return 0;
}

int gb_module_cancel(uint64_t capability, uint64_t operation, uint64_t target)
{
    if (capability == 30) {
        CHECK(mock_credits && mock_available >= 40);
        if (mock_emission_error)
            return mock_emission_error;
        --mock_credits;
        ++frame_sent_count;
        frame_sent = (typeof(frame_sent)){
            .kind = GB_COMMAND_CANCEL, .operation = operation, .target = target};
        return 0;
    }
    CHECK(mock_credits && mock_available >= 40 && clock_sent_count < 4);
    if (mock_emission_error)
        return mock_emission_error;
    --mock_credits;
    mock_available -= 40;
    clock_sent[clock_sent_count++] =
        (typeof(*clock_sent)){GB_COMMAND_CANCEL, capability, operation, 0, target};
    return 0;
}

int gb_module_clock_event(const struct gb_record_view *record, struct gb_module_clock_result *out)
{
    if (record->kind != GB_EVENT_CLOCK)
        return -GB_EPROTO;
    *out = mock_clock_incoming;
    return 0;
}

int gb_module_frame_event(const struct gb_record_view *record, struct gb_module_frame_result *out)
{
    CHECK(record->kind == GB_EVENT_FRAME);
    *out = mock_frame_incoming;
    return 0;
}

int gb_module_cancel_event(const struct gb_record_view *record, struct gb_module_cancel_result *out)
{
    CHECK(record->kind == GB_EVENT_CANCEL);
    *out = mock_cancellation;
    return 0;
}

/* ---- stats (CPU, memory, PSI, cgroup-v2, history rings) ------------------ */

static struct gb_bytes stats_text(const char *s)
{
    return (struct gb_bytes){(const uint8_t *)s, (uint32_t)strlen(s)};
}

static void cpu_cases(void)
{
    struct gb_cpu_state state = {};
    uint32_t offset;
    CHECK(gb_cpu_update(&state,
                        stats_text("cpu 100 0 100 700 100 0 0 0 50 0\ncpu9 1 2 3 4 5 6 7 8 9 10\n"
                                   "cpu0 1 2 3 4 5 6 7 8 9 10\n"),
                        100, 1, &offset) == 0);
    CHECK(state.count == 3 && state.rows[0].id == 0 && state.rows[1].id == 1 &&
          state.rows[2].id == 10);
    CHECK(!state.rows[0].interval);
    CHECK(gb_cpu_update(
              &state, stats_text("cpu0 2 2 3 13 5 6 7 8 9 10\ncpu 120 0 110 760 110 0 0 0 70 0\n"),
              200, 1, &offset) == 0);
    CHECK(state.count == 2 && state.rows[0].interval && state.rows[0].elapsed == 100);
    struct gb_wide total = gb_cpu_sum(&state.rows[0], false, false);
    CHECK(!total.high && total.low == 100);
    CHECK(fabs(gb_wide_ratio(gb_cpu_sum(&state.rows[0], true, false), total) - 0.3) < 1e-15);
    CHECK(fabs(gb_wide_ratio(gb_cpu_sum(&state.rows[0], true, true), total) - 0.4) < 1e-15);
    const struct gb_cpu_row *old = state.rows;
    CHECK(gb_cpu_update(&state, stats_text("cpu 2 3\n"), 250, 1, &offset) == -GB_EPROTO);
    CHECK(state.rows == old && state.count == 2 && state.rows[0].raw[0] == 120);
    CHECK(gb_cpu_update(&state,
                        stats_text("cpu 120 0 110 760 109 0 0 0 70 0\ncpu9 10 20 30 40 50 60 70 "
                                   "80 90 100\n"),
                        300, 1, &offset) == 0);
    CHECK(!state.rows[0].interval && !state.rows[1].interval && state.rows[1].id == 10);
    CHECK(gb_cpu_update(&state, stats_text("cpu 130 0 110 850 109 0 0 0 70 0\n"), 400, 2,
                        &offset) == 0);
    CHECK(state.source == 2 && !state.rows[0].interval);
    CHECK(gb_cpu_update(&state, stats_text("cpu 130 0 110 850 109 0 0 0 70 0\n"), 500, 2,
                        &offset) == 0);
    CHECK(!state.rows[0].interval);
    const char *invalid[] = {"cpu 18446744073709551616 0 0 0 0 0 0 0 0 0\n",
                             "cpu -1 0 0 0 0 0 0 0 0 0\n",
                             "cpu 1 0 0 0 0 0 0 0 0 0",
                             "cpu 1 0 0 0 0 0 0 0 0 0\ncpu 1 0 0 0 0 0 0 0 0 0\n",
                             "cpu 1 0 0 0 0 0 0 0 0 0\ncpu-1 1 0 0 0 0 0 0 0 0 0\n",
                             "cpu0 1 0 0 0 0 0 0 0 0 0\n"};
    old = state.rows;
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        CHECK(gb_cpu_update(&state, stats_text(invalid[i]), 600, 2, &offset) < 0);
        CHECK(state.rows == old && state.source == 2 && state.rows[0].raw[0] == 130);
    }
    CHECK(gb_cpu_update(&state, stats_text("cpu 0 0 0 0 0 0 0 0 0 0\n"), 700, 3, &offset) == 0);
    char huge[512];
    int length = snprintf(huge, sizeof(huge),
                          "cpu %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64
                          " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 "\n",
                          UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX,
                          UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX);
    CHECK(length > 0 && (size_t)length < sizeof(huge));
    CHECK(gb_cpu_update(&state, stats_text(huge), 800, 3, &offset) == 0 && state.rows[0].interval);
    total = gb_cpu_sum(&state.rows[0], false, false);
    CHECK(total.high == 7 && total.low == UINT64_MAX - 7);
    CHECK(gb_wide_ratio(gb_cpu_sum(&state.rows[0], true, false), total) == 0.75);
    CHECK(gb_cpu_update(&state, stats_text("cpu 0 0 0 0 0 0 0 0 0 0\n"), 900, 4, &offset) == 0);
    CHECK(gb_cpu_update(&state, stats_text("cpu 1 0 0 18446744073709551614 0 0 0 0 0 0\n"), 1000, 4,
                        &offset) == 0);
    total = gb_cpu_sum(&state.rows[0], false, false);
    double tiny = gb_wide_ratio(gb_cpu_sum(&state.rows[0], true, false), total);
    CHECK(tiny > 0 && tiny < 1e-18);
    gb_cpu_free(&state);
}

static void large_cpu(void)
{
    size_t capacity = 1024 * 1024;
    char *input = malloc(capacity);
    CHECK(input);
    struct gb_cpu_state state = {};
    for (unsigned pass = 0; pass < 2; ++pass) {
        size_t position =
            (size_t)snprintf(input, capacity, "cpu %u 0 0 %u 0 0 0 0 0 0\n", pass, pass * 9);
        for (unsigned i = 0; i < 4096; ++i) {
            unsigned id = pass ? (4095 - i) * 17 : i * 17;
            int added = snprintf(input + position, capacity - position,
                                 "cpu%u %u 0 0 %u 0 0 0 0 0 0\n", id, pass, pass * 9);
            CHECK(added > 0 && (size_t)added < capacity - position);
            position += (size_t)added;
        }
        uint32_t offset;
        CHECK(position > 4096 &&
              gb_cpu_update(&state, (struct gb_bytes){(uint8_t *)input, (uint32_t)position},
                            100 + pass, 9, &offset) == 0);
        CHECK(state.count == 4097);
        for (unsigned i = 0; i < 4096; ++i) {
            const struct gb_cpu_row *row = &state.rows[i + 1];
            CHECK(row->id == (uint64_t)i * 17 + 1 && row->interval == (pass != 0));
            if (pass)
                CHECK(fabs(gb_wide_ratio(gb_cpu_sum(row, true, false),
                                         gb_cpu_sum(row, false, false)) -
                           0.1) < 1e-15);
        }
    }
    free(input);
    gb_cpu_free(&state);
}

static void memory_cases(void)
{
    struct gb_memory_state state = {};
    uint32_t offset;
    CHECK(gb_memory_parse(&state,
                          stats_text("Future: 42 custom\nMemAvailable: 250 kB\nHugePages_Total: "
                                     "7\nMemTotal: 1000 kB\nSwapTotal: 50 kB\nSwapFree: 10 kB\n"),
                          &offset) == 0);
    CHECK(state.count == 6 && state.used == 750 * 1024 && state.swap_present);
    CHECK(state.fields[0].name.length == 6 && !memcmp(state.fields[0].name.data, "Future", 6));
    CHECK(state.fields[0].value == 42 && state.fields[0].unit.length == 6);
    const char *invalid[] = {
        "MemTotal: 10 kB\nMemFree: 5 kB\nCached: 2 kB\n",
        "MemTotal: 10 MB\nMemAvailable: 5 kB\n",
        "MemTotal: 10 kB\nMemAvailable: 11 kB\n",
        ("MemTotal: 10 kB\nMemAvailable: 5 kB\nSwapTotal: 1 kB\nSwapFree: 2 "
         "kB\n"),
        "MemTotal: 10 kB\nMemAvailable: 5 kB\nMemTotal: 10 kB\n",
        "MemTotal: 18446744073709551615 kB\nMemAvailable: 0 kB\n",
        "MemTotal: 10 kB\nMemAvailable: 5 kB",
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        CHECK(gb_memory_parse(&state, stats_text(invalid[i]), &offset) < 0);
        CHECK(!state.count && !state.swap_present && !state.total && !state.available &&
              !state.used);
    }
    CHECK(gb_memory_parse(&state, stats_text("MemTotal: 0 kB\nMemAvailable: 0 kB\n"), &offset) ==
              0 &&
          state.count == 2 && !state.used);
    struct gb_memory_history mem_hist = {};
    CHECK(!gb_memory_history_init(&mem_hist, 3));
    for (uint32_t i = 0; i < 5; ++i) {
        char snap[128];
        int n = snprintf(snap, sizeof(snap),
                         "MemTotal: 1000 kB\nMemAvailable: %u kB\nSwapTotal: 100 kB\nSwapFree: 40 "
                         "kB\n",
                         900u - i * 100u);
        CHECK(n > 0 && gb_memory_parse(&state, stats_text(snap), &offset) == 0);
        struct gb_memory_history_sample sample;
        CHECK(gb_memory_history_sample(&mem_hist, &state, 1000 + i * 100, &sample));
        gb_memory_history_commit(&mem_hist, &sample);
    }
    CHECK(mem_hist.count == 3 && gb_memory_history_at(&mem_hist, 0)->id == 3 &&
          gb_memory_history_at(&mem_hist, 0)->used == 300 * 1024 &&
          gb_memory_history_at(&mem_hist, 2)->id == 5 &&
          gb_memory_history_at(&mem_hist, 2)->used == 500 * 1024 &&
          fabs(gb_memory_history_at(&mem_hist, 2)->used_ratio - 0.5) < 1e-12);
    gb_memory_history_free(&mem_hist);
    gb_memory_free(&state);
}

static void psi_and_cgroup_cases(void)
{
    struct gb_psi_state psi = {};
    uint32_t offset = 0;
    CHECK(gb_psi_update(&psi,
                        stats_text("some avg10=1.25 avg60=0.50 avg300=100.00 total=1000\n"
                                   "full avg10=0.25 avg60=0.10 avg300=0.05 total=200\n"),
                        1'000'000'000, 7, &offset) == 0);
    CHECK(psi.some.present && !psi.some.interval && psi.full.present && !psi.full.interval &&
          fabs(psi.some.avg10 - 1.25) < 1e-12 && psi.some.total_us == 1000);
    CHECK(gb_psi_update(&psi,
                        stats_text("some avg10=2.00 avg60=0.75 avg300=99.50 total=250000\n"
                                   "full avg10=0.50 avg60=0.20 avg300=0.10 total=50200\n"),
                        2'000'000'000, 7, &offset) == 0);
    CHECK(psi.some.interval && psi.some.delta_us == 249000 &&
          fabs(psi.some.stall_ratio - 0.249) < 1e-12 && psi.full.interval &&
          psi.full.delta_us == 50000 && fabs(psi.full.stall_ratio - 0.05) < 1e-12);
    CHECK(gb_psi_update(&psi, stats_text("some avg10=0.00 avg60=0.00 avg300=0.00 total=100\n"),
                        3'000'000'000, 7, &offset) == 0);
    CHECK(psi.some.present && !psi.some.interval && !psi.full.present);
    const char *bad_psi[] = {"", "full avg10=0.00 avg60=0.00 avg300=0.00 total=0\n",
                             "some avg10=100.01 avg60=0.00 avg300=0.00 total=0\n",
                             "some avg10=0.00 avg60=0.00 avg300=0.00 total=0",
                             ("some avg10=0.00 avg60=0.00 avg300=0.00 total=0\n"
                              "some avg10=0.00 avg60=0.00 avg300=0.00 total=0\n")};
    for (unsigned i = 0; i < sizeof(bad_psi) / sizeof(bad_psi[0]); ++i)
        CHECK(gb_psi_update(&psi, stats_text(bad_psi[i]), 4'000'000'000, 7, &offset) < 0);

    uint64_t val = 0;
    bool unlimited = false;
    CHECK(!gb_cgroup_value_parse(stats_text("max\n"), true, &val, &unlimited, &offset) &&
          unlimited && !val);
    CHECK(gb_cgroup_value_parse(stats_text("max\n"), false, &val, &unlimited, &offset) ==
          -GB_EPROTO);
    CHECK(!gb_cgroup_value_parse(stats_text("1048576\n"), false, &val, &unlimited, &offset) &&
          !unlimited && val == 1048576);
    CHECK(gb_cgroup_value_parse(stats_text("1048576"), true, &val, &unlimited, &offset) ==
          -GB_EPROTO);

    struct gb_cgroup_stat_state cg = {};
    CHECK(!gb_cgroup_stat_parse(&cg,
                                stats_text("slab 4096\nanon 65536\nfile 32768\nkernel 8192\n"
                                           "pgfault 19\npgmajfault 2\n"),
                                &offset));
    CHECK(cg.count == 6 && cg.anon == 65536 && cg.file == 32768 && cg.kernel == 8192 &&
          cg.slab == 4096 && cg.pgfault == 19 && cg.pgmajfault == 2 &&
          !memcmp(cg.fields[0].name.data, "anon", 4));
    CHECK(gb_cgroup_stat_parse(&cg, stats_text("anon 1\nanon 2\n"), &offset) == -GB_EPROTO);
    gb_cgroup_stat_free(&cg);

    struct gb_cpu_state cpu = {};
    struct gb_cpu_history cpu_hist = {};
    CHECK(!gb_cpu_history_init(&cpu_hist, 2) &&
          !gb_cpu_update(&cpu, stats_text("cpu 100 0 50 850 0 0 0 0 0 0\n"), 10, 1, &offset) &&
          !gb_cpu_update(&cpu, stats_text("cpu 140 0 70 890 0 0 0 0 0 0\n"), 20, 1, &offset));
    struct gb_cpu_history_sample sample;
    if (gb_cpu_history_sample(&cpu_hist, &cpu.rows[0], &sample))
        gb_cpu_history_commit(&cpu_hist, &sample);
    CHECK(!gb_cpu_update(&cpu, stats_text("cpu 200 0 90 910 10 0 0 0 0 0\n"), 30, 1, &offset));
    if (gb_cpu_history_sample(&cpu_hist, &cpu.rows[0], &sample))
        gb_cpu_history_commit(&cpu_hist, &sample);
    CHECK(!gb_cpu_update(&cpu, stats_text("cpu 250 0 110 940 10 0 0 0 0 0\n"), 40, 1, &offset));
    if (gb_cpu_history_sample(&cpu_hist, &cpu.rows[0], &sample))
        gb_cpu_history_commit(&cpu_hist, &sample);
    CHECK(cpu_hist.count == 2 && gb_cpu_history_at(&cpu_hist, 0)->id == 2 &&
          gb_cpu_history_at(&cpu_hist, 1)->id == 3 &&
          fabs(gb_cpu_history_at(&cpu_hist, 1)->user_share - 0.5) < 1e-12 &&
          fabs(gb_cpu_history_at(&cpu_hist, 1)->system_share - 0.2) < 1e-12);
    CHECK(gb_cpu_history_sample(&cpu_hist, &cpu.rows[0], &sample) && sample.id == 4 &&
          cpu_hist.count == 2 && gb_cpu_history_at(&cpu_hist, 0)->id == 2 &&
          gb_cpu_history_at(&cpu_hist, 1)->id == 3);
    gb_cpu_history_free(&cpu_hist);
    gb_cpu_free(&cpu);
}

/* ---- datetime_clock ------------------------------------------------------ */

static void clock_turn(uint32_t count)
{
    mock_credits = count;
    mock_available = 4096;
    clock_sent_count = 0;
    mock_emission_error = 0;
}

static int clock_event_deliver(struct gb_datetime_clock *c, unsigned channel, uint64_t operation,
                               int status, uint64_t generation, uint64_t monotonic,
                               uint64_t realtime)
{
    mock_clock_incoming =
        (struct gb_module_clock_result){.capability = channel ? 20 : 10,
                                        .operation = operation,
                                        .source = 77,
                                        .status = status,
                                        .observation = {.generation = generation,
                                                        .monotonic_before = monotonic,
                                                        .monotonic_after = monotonic,
                                                        .realtime = realtime}};
    const struct gb_record_view record = {.kind = GB_EVENT_CLOCK};
    return gb_datetime_clock_event(c, &record);
}

static int clock_ack(struct gb_datetime_clock *c, uint64_t operation, uint64_t target, int status)
{
    mock_cancellation = (struct gb_module_cancel_result){10, operation, target, status};
    const struct gb_record_view record = {.kind = GB_EVENT_CANCEL};
    return gb_datetime_clock_event(c, &record);
}

static struct gb_datetime_clock clock_running(void)
{
    struct gb_datetime_clock c;
    const struct gb_module_call call = {};
    CHECK(!gb_datetime_clock_init(&c, &call));
    clock_turn(0);
    CHECK(gb_datetime_clock_drive(&c) == 1 && !c.issued[0] && !c.pending[0]);
    clock_turn(1);
    mock_emission_error = -GB_ENOMEM;
    CHECK(gb_datetime_clock_drive(&c) == -GB_ENOMEM && !c.issued[0] && !c.pending[0]);
    mock_emission_error = 0;
    CHECK(!gb_datetime_clock_drive(&c) && clock_sent_count == 1 && clock_sent[0].operation == 1 &&
          clock_sent[0].generation == 0 && clock_sent[0].deadline == UINT64_MAX);
    CHECK(clock_event_deliver(&c, 0, 1, 0, 1, 10, 10) == 1);
    CHECK(!gb_datetime_clock_deadline(&c, 200));
    clock_turn(1);
    CHECK(gb_datetime_clock_drive(&c) == 1 && clock_sent_count == 1 &&
          clock_sent[0].capability == 20 && clock_sent[0].generation == 1 &&
          clock_sent[0].deadline == UINT64_MAX && c.wanted);
    clock_turn(1);
    CHECK(!gb_datetime_clock_drive(&c) && clock_sent_count == 1 && clock_sent[0].capability == 10 &&
          clock_sent[0].operation == 2 && clock_sent[0].deadline == 200);
    return c;
}

static void datetime_clock_cases(void)
{
    const int statuses[] = {0, -GB_ENOENT, -GB_ESTALE};
    for (unsigned order = 0; order < 2; ++order) {
        for (unsigned status = 0; status < 3; ++status) {
            struct gb_datetime_clock c = clock_running();
            CHECK(!gb_datetime_clock_deadline(&c, 100));
            clock_turn(1);
            CHECK(!gb_datetime_clock_drive(&c) && clock_sent_count == 1 &&
                  clock_sent[0].kind == GB_COMMAND_CANCEL && clock_sent[0].operation == 3 &&
                  clock_sent[0].deadline == 2 && c.pending[1] == 1 && c.pending[0] == 2);
            uint8_t before[sizeof(c)];
            memcpy(before, &c, sizeof(c));
            CHECK(clock_ack(&c, 3, 1, 0) == -GB_EPROTO && !memcmp(before, &c, sizeof(c)));
            int target_status = status ? 0 : -GB_ECANCELED;
            if (order)
                CHECK(clock_event_deliver(&c, 0, 2, target_status, 1, 20, 200) == (status ? 1 : 0));
            else
                CHECK(!clock_ack(&c, 3, 2, statuses[status]));
            clock_turn(2);
            CHECK(!gb_datetime_clock_drive(&c) && !clock_sent_count);
            if (!status)
                CHECK(!gb_datetime_clock_deadline(&c, 50));
            if (order)
                CHECK(!clock_ack(&c, 3, 2, statuses[status]));
            else
                CHECK(clock_event_deliver(&c, 0, 2, target_status, 1, 20, 200) == (status ? 1 : 0));
            if (status)
                CHECK(!gb_datetime_clock_deadline(&c, 400));
            clock_turn(1);
            CHECK(!gb_datetime_clock_drive(&c) && clock_sent_count == 1 &&
                  clock_sent[0].kind == GB_COMMAND_CLOCK && clock_sent[0].operation == 4 &&
                  clock_sent[0].deadline == (status ? 400u : 50u) && c.pending[1] == 1 &&
                  !c.cancel_target);
            memcpy(before, &c, sizeof(c));
            CHECK(clock_ack(&c, 3, 2, 0) == -GB_EPROTO && !memcmp(before, &c, sizeof(c)));
        }
    }
    struct gb_datetime_clock c = clock_running();
    uint8_t before[sizeof(c)];
    memcpy(before, &c, sizeof(c));
    const struct gb_module_call call = {};
    for (mock_bad_clock_grants = 1; mock_bad_clock_grants <= 3; ++mock_bad_clock_grants)
        CHECK(gb_datetime_clock_init(&c, &call) == -GB_EINVAL && !memcmp(before, &c, sizeof(c)));
    mock_bad_clock_grants = 0;
    CHECK(clock_event_deliver(&c, 0, 999, 0, 2, 11, 20) == -GB_EPROTO &&
          !memcmp(before, &c, sizeof(c)));
    mock_clock_incoming.operation = 2;
    mock_clock_incoming.source = 78;
    const struct gb_record_view record = {.kind = GB_EVENT_CLOCK};
    CHECK(gb_datetime_clock_event(&c, &record) == -GB_EPROTO && !memcmp(before, &c, sizeof(c)));
    mock_clock_incoming.source = 77;
    mock_clock_incoming.capability = 30;
    CHECK(gb_datetime_clock_event(&c, &record) == -GB_EPROTO && !memcmp(before, &c, sizeof(c)));
    CHECK(clock_event_deliver(&c, 1, 1, 0, 2, 20, 20) == 1 && !c.wanted);
    CHECK(!gb_datetime_clock_deadline(&c, 500));
    clock_turn(2);
    CHECK(!gb_datetime_clock_drive(&c) && clock_sent_count == 1 && clock_sent[0].capability == 20 &&
          clock_sent[0].generation == 2 && !c.cancel_target && c.wanted);
    CHECK(clock_event_deliver(&c, 0, 2, 0, 1, 30, 500) == 0 && c.observation.generation == 2 &&
          c.wanted);
    clock_turn(1);
    CHECK(!gb_datetime_clock_drive(&c) && clock_sent_count == 1 && clock_sent[0].operation == 3 &&
          clock_sent[0].generation == 2 && clock_sent[0].deadline == 500);
    CHECK(clock_event_deliver(&c, 1, 2, 0, 2, 19, 19) == 0 && c.observation.monotonic_after == 20);
    c.issued[1] = UINT64_MAX;
    clock_turn(1);
    CHECK(gb_datetime_clock_drive(&c) == -GB_EOVERFLOW && !clock_sent_count);
    c = clock_running();
    CHECK(clock_event_deliver(&c, 0, 2, -GB_EIO, 0, 0, 0) == -GB_EIO && !c.pending[0] &&
          c.pending[1] == 1 && c.observation.generation == 1);
}

/* ---- datetime_frame ------------------------------------------------------ */

static void frame_turn(uint32_t count)
{
    mock_credits = count;
    mock_available = 4096;
    mock_emission_error = 0;
    frame_sent_count = 0;
}

static int frame_deliver(struct gb_datetime_frame *f, uint64_t operation, int status)
{
    mock_frame_incoming = (struct gb_module_frame_result){
        .capability = 30, .source = 77, .operation = operation, .status = status};
    struct gb_module_frame_result out = {.source = 999};
    const struct gb_record_view record = {.kind = GB_EVENT_FRAME};
    int r = gb_datetime_frame_event(f, &record, &out);
    CHECK(r == 1 ? out.source == 77 && out.operation == operation : out.source == 999);
    return r;
}

static int frame_canceled(struct gb_datetime_frame *f, int status)
{
    mock_cancellation =
        (struct gb_module_cancel_result){30, f->cancel_operation, f->cancel_target, status};
    struct gb_module_frame_result out = {.source = 999};
    const struct gb_record_view record = {.kind = GB_EVENT_CANCEL};
    int r = gb_datetime_frame_event(f, &record, &out);
    CHECK(out.source == 999);
    return r;
}

static void datetime_frame_cases(void)
{
    const struct gb_module_call call = {};
    const struct gb_frame_target targets[2] = {{0, 0, 11, 25}, {1, 1, 12, 100}};
    for (unsigned order = 0; order < 2; ++order) {
        struct gb_datetime_frame f;
        CHECK(!gb_datetime_frame_init(&f, &call));
        frame_turn(1);
        CHECK(!gb_datetime_frame_drive(&f, 1, targets, 2, true) && !frame_sent_count);
        CHECK(!gb_datetime_frame_drive(&f, 1, targets, 2, false) && frame_sent_count == 1 &&
              f.pending == 1 && frame_sent.kind == GB_COMMAND_FRAME &&
              frame_sent.update == GB_FRAME_REPLACE);
        f.dirty = true;
        frame_turn(0);
        CHECK(gb_datetime_frame_drive(&f, 2, targets, 2, false) == 1 && !frame_sent_count);
        frame_turn(1);
        CHECK(!gb_datetime_frame_drive(&f, 2, targets, 2, false) && frame_sent_count == 1 &&
              frame_sent.kind == GB_COMMAND_CANCEL && frame_sent.operation == 2 &&
              frame_sent.target == 1);
        frame_turn(1);
        if (!order) {
            CHECK(!frame_canceled(&f, 0));
            CHECK(!gb_datetime_frame_drive(&f, 2, targets, 2, false) && !frame_sent_count);
            CHECK(!frame_deliver(&f, 1, -GB_ECANCELED));
        } else {
            CHECK(frame_deliver(&f, 1, 0) == 1);
            CHECK(!gb_datetime_frame_drive(&f, 2, targets, 2, false) && !frame_sent_count);
            CHECK(!frame_canceled(&f, -GB_ENOENT));
        }
        CHECK(!gb_datetime_frame_drive(&f, 2, targets, 2, true) && !frame_sent_count);
        CHECK(!gb_datetime_frame_drive(&f, 2, targets, 2, false) && frame_sent_count == 1 &&
              frame_sent.kind == GB_COMMAND_FRAME && frame_sent.operation == 3 &&
              frame_sent.generation == 2 && frame_sent.update == GB_FRAME_PATCH);
        struct gb_datetime_frame before = f;
        CHECK(frame_deliver(&f, 1, 0) == -GB_EPROTO && !memcmp(&f, &before, sizeof(f)));
        mock_frame_incoming =
            (struct gb_module_frame_result){.capability = 30, .operation = 3, .source = 78};
        const struct gb_record_view record = {.kind = GB_EVENT_FRAME};
        struct gb_module_frame_result out;
        CHECK(gb_datetime_frame_event(&f, &record, &out) == -GB_EPROTO &&
              !memcmp(&f, &before, sizeof(f)));
        CHECK(frame_deliver(&f, 3, -GB_EIO) == -GB_EIO && !f.pending);
        frame_turn(1);
        mock_emission_error = -GB_ENOMEM;
        before = f;
        CHECK(gb_datetime_frame_drive(&f, 2, targets, 2, false) == -GB_ENOMEM &&
              !memcmp(&f, &before, sizeof(f)));
        frame_turn(1);
        f.issued = UINT64_MAX;
        CHECK(gb_datetime_frame_drive(&f, 2, targets, 2, false) == -GB_EOVERFLOW &&
              !frame_sent_count);
    }
    struct gb_datetime_frame f = {};
    mock_bad_frame_grant = true;
    CHECK(gb_datetime_frame_init(&f, &call) == -GB_EINVAL && !f.grant.capability);
    mock_bad_frame_grant = false;
    CHECK(!gb_datetime_frame_init(&f, &call));
    frame_turn(1);
    CHECK(!gb_datetime_frame_drive(&f, 1, nullptr, 0, false) && !frame_sent_count);
    CHECK(gb_datetime_frame_drive(&f, 1, targets, UINT32_MAX, false) == -GB_EOVERFLOW &&
          !frame_sent_count);
    CHECK(!gb_datetime_frame_drive(&f, 1, targets, 2, false) &&
          frame_sent.update == GB_FRAME_REPLACE);
    CHECK(frame_deliver(&f, 1, 0) == 1);
    frame_turn(1);
    CHECK(!gb_datetime_frame_drive(&f, 1, nullptr, 0, false) && frame_sent.count == 0 &&
          frame_sent.update == GB_FRAME_PATCH && f.pending == 2);
    f.dirty = f.replace = true;
    frame_turn(1);
    CHECK(!gb_datetime_frame_drive(&f, 2, nullptr, 0, false) &&
          frame_sent.kind == GB_COMMAND_CANCEL && frame_sent.target == 2);
    CHECK(frame_deliver(&f, 2, -GB_ECANCELED) == 0 && !frame_canceled(&f, 0));
    frame_turn(1);
    CHECK(!gb_datetime_frame_drive(&f, 2, nullptr, 0, false) &&
          frame_sent.kind == GB_COMMAND_FRAME && frame_sent.update == GB_FRAME_REPLACE &&
          frame_sent.count == 0);
}

int main(void)
{
    cpu_cases();
    large_cpu();
    memory_cases();
    psi_and_cgroup_cases();
    datetime_clock_cases();
    datetime_frame_cases();
    puts("datetime & sampled stats units: CPU/memory/PSI/cgroup-v2, clock authority/cancellation "
         "and frame pacing passed");
    return 0;
}
