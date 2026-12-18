#include "civil/calendar.h"
#include "civil/client.h"
#include "civil/domain.h"
#include "civil/format.h"
#include "civil/pattern.h"
#include "civil/schedule.h"
#include "civil/zone_data.h"
#include "civil/zone_names.h"
#include "protocol/civil.h"
#include "support.h"
#include "system/address_space.h"
#include "worker/wire.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdckdint.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unicode/ucal.h>
#include <unicode/uclean.h>
#include <unicode/udat.h>
#include <unicode/uenum.h>
#include <unicode/uloc.h>
#include <unicode/unumsys.h>
#include <unicode/ures.h>
#include <unicode/ustring.h>
#include <unistd.h>

static constexpr uint64_t CV_SECOND = 1'000'000'000;
static constexpr uint64_t CV_DAY = 86'400 * CV_SECOND;
static constexpr uint64_t CV_DOMAIN_END = (uint64_t)INT64_MAX + 1;

static struct gb_bytes cv_bytes(const char *s)
{
    return (struct gb_bytes){(const uint8_t *)s, (uint32_t)strlen(s)};
}

static uint64_t cv_utc_ns(int year, int month, int day, int hour, int minute, int second)
{
    struct tm t = {.tm_year = year - 1900,
                   .tm_mon = month - 1,
                   .tm_mday = day,
                   .tm_hour = hour,
                   .tm_min = minute,
                   .tm_sec = second};
    time_t result = timegm(&t);
    CHECK(result >= 0);
    return (uint64_t)result * CV_SECOND;
}

/* ========================================================================== *
 * 1. Fresh-process domain & client verification (MUST run before parent ICU) *
 * ========================================================================== */

static void *domain_foreign_stats_thread(void *unused)
{
    (void)unused;
    struct gb_civil_domain_stats stats;
    CHECK(gb_civil_domain_stats(&stats) == -EXDEV);
    return nullptr;
}

static void verify_domain_in_forked_child(void)
{
    int pipefd[2];
    CHECK(!pipe2(pipefd, O_CLOEXEC));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        (void)close(pipefd[0]);
        struct gb_civil_domain_stats stats;
        CHECK(gb_civil_domain_stats(&stats) == -EINVAL);
        /* Without finite RLIMIT_AS, gb_civil_domain_start refuses installation. */
        struct rlimit cur;
        CHECK(!getrlimit(RLIMIT_AS, &cur));
        if (cur.rlim_cur == RLIM_INFINITY)
            CHECK(gb_civil_domain_start(16 << 20) == -EPERM);

        uint64_t before;
        CHECK(!gb_address_space_current(&before));
        uint64_t requested;
        CHECK(!ckd_add(&requested, before, UINT64_C(512) << 20));
        struct gb_address_space_limit applied;
        CHECK(!gb_address_space_apply(requested, &applied));
        CHECK(applied.initial_bytes >= before && applied.limit_bytes <= requested &&
              applied.initial_bytes <= applied.limit_bytes);
        struct rlimit limit;
        CHECK(!getrlimit(RLIMIT_AS, &limit) && limit.rlim_cur == applied.limit_bytes &&
              limit.rlim_max == applied.limit_bytes);

        CHECK(gb_civil_domain_start(1) == -EINVAL);
        CHECK(!gb_civil_domain_start(16 << 20));
        CHECK(gb_civil_domain_start(16 << 20) == -EALREADY);

        pthread_t th;
        CHECK(!pthread_create(&th, nullptr, domain_foreign_stats_thread, nullptr) &&
              !pthread_join(th, nullptr));

        const struct gb_civil_schedule_options options = {
            {GB_BYTES_INITIALIZER("yyyy MMMM EEEE HH:mm:ss.SSSSSSSSS zzzz vvvv"),
             GB_BYTES_INITIALIZER("zh-Hans-CN-u-ca-chinese"),
             GB_BYTES_INITIALIZER("America/Denver"), 4 << 20, 4096},
            1 << 20};
        struct gb_civil_schedule *schedule = nullptr;
        CHECK(!gb_civil_schedule_create(&schedule, &options, nullptr));
        struct gb_civil_result current;
        CHECK(!gb_civil_schedule_begin(schedule, 1710053999'123'456'789, INT64_MAX, &current,
                                       nullptr));
        struct gb_civil_deadline deadline;
        int r;
        do {
            r = gb_civil_schedule_advance(schedule, 16, &deadline, nullptr);
            CHECK(r >= 0);
        } while (!r);
        CHECK(deadline.change && deadline.at == 1710053999'123'456'790);
        CHECK(!gb_civil_domain_stats(&stats) && stats.live_bytes &&
              stats.peak_bytes <= stats.limit && stats.allocations > 0);
        gb_civil_schedule_destroy(&schedule);
        u_cleanup();
        CHECK(!gb_civil_domain_stats(&stats) && !stats.live_bytes && !stats.live_blocks);
        CHECK(write(pipefd[1], "COMMIT\n", 7) == 7);
        (void)close(pipefd[1]);
        _Exit(0);
    }
    CHECK(!close(pipefd[1]));
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    char marker[8] = {};
    CHECK(read(pipefd[0], marker, sizeof(marker)) == 7 && !memcmp(marker, "COMMIT\n", 7) &&
          !close(pipefd[0]));
}

static void client_header(uint8_t *out, uint32_t length, enum gb_civil_operation op, uint64_t epoch,
                          uint64_t context)
{
    memset(out, 0, GB_CIVIL_REQUEST_BYTES);
    gb_put_u32(out, GB_CIVIL_REQUEST_MAGIC);
    gb_put_u32(out + 4, length);
    gb_put_u32(out + 8, op);
    gb_put_u64(out + 16, epoch);
    gb_put_u64(out + 24, context);
}

static struct gb_civil_reply client_call(struct gb_civil_client *client, uint8_t *buffer,
                                         uint32_t length)
{
    int64_t size = gb_civil_client_call(client, (struct gb_bytes){buffer, length}, buffer, 8192);
    CHECK(size >= GB_CIVIL_REPLY_BYTES && size <= 8192);
    struct gb_civil_reply reply;
    CHECK(!gb_civil_reply_read((struct gb_bytes){buffer, (uint32_t)size}, &reply));
    return reply;
}

static uint32_t client_create_req(uint8_t *buffer, uint64_t epoch, const char *picture)
{
    uint32_t n = (uint32_t)strlen(picture);
    client_header(buffer, 64 + n + 5 + 3, GB_CIVIL_CREATE, epoch, 0);
    gb_put_u64(buffer + 32, 1 << 20);
    gb_put_u64(buffer + 40, 1 << 20);
    gb_put_u32(buffer + 48, 4096);
    gb_put_u32(buffer + 52, n);
    gb_put_u32(buffer + 56, 5);
    gb_put_u32(buffer + 60, 3);
    memcpy(buffer + 64, picture, n);
    memcpy(buffer + 64 + n, "en-USUTC", 8);
    return 64 + n + 8;
}

static uint64_t client_create(struct gb_civil_client *client, uint8_t *buffer, uint64_t epoch,
                              const char *picture)
{
    uint32_t length = client_create_req(buffer, epoch, picture);
    struct gb_civil_reply reply = client_call(client, buffer, length);
    CHECK(!reply.status && reply.domain == epoch && reply.context);
    return reply.context;
}

static struct gb_civil_reply client_begin(struct gb_civil_client *client, uint8_t *buffer,
                                          uint64_t epoch, uint64_t context, uint64_t at)
{
    client_header(buffer, 48, GB_CIVIL_BEGIN, epoch, context);
    gb_put_u64(buffer + 32, at);
    gb_put_u64(buffer + 40, INT64_MAX);
    return client_call(client, buffer, 48);
}

static void verify_client_in_forked_child(void)
{
    uint8_t req_buf[128] = {};
    struct gb_civil_request request = {.domain = 99};
    client_header(req_buf, 32, GB_CIVIL_INFO, 0, 0);
    CHECK(!gb_civil_request_read((struct gb_bytes){req_buf, 32}, &request));
    for (uint32_t n = 0; n < 32; ++n) {
        request.domain = 99;
        CHECK(gb_civil_request_read((struct gb_bytes){req_buf, n}, &request) < 0 &&
              request.domain == 99);
    }
    gb_put_u32(req_buf + 12, 1);
    CHECK(gb_civil_request_read((struct gb_bytes){req_buf, 32}, &request) == -EPROTO);
    client_header(req_buf, 64, GB_CIVIL_CREATE, 101, 0);
    memset(req_buf + 32, 0, 32);
    gb_put_u32(req_buf + 52, UINT32_MAX);
    gb_put_u32(req_buf + 56, UINT32_MAX);
    gb_put_u32(req_buf + 60, 2);
    CHECK(gb_civil_request_read((struct gb_bytes){req_buf, 64}, &request) == -EPROTO);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        uint64_t mapped;
        struct gb_address_space_limit limit;
        CHECK(!gb_address_space_current(&mapped) &&
              !gb_address_space_apply(mapped + (UINT64_C(512) << 20), &limit) &&
              !gb_civil_domain_start(16 << 20));
        struct gb_civil_client_limits limits = {101, limit.limit_bytes, 16 << 20, 8192, 8192, 8};
        struct gb_civil_client *client = nullptr, *other = nullptr;
        CHECK(!gb_civil_client_create(&client, &limits));
        limits.epoch = 102;
        CHECK(!gb_civil_client_create(&other, &limits));

        uint8_t buffer[8192];
        client_header(buffer, 32, GB_CIVIL_INFO, 0, 0);
        struct gb_civil_reply reply = client_call(client, buffer, 32);
        CHECK(!reply.status && reply.domain == 101 && reply.payload.length == GB_CIVIL_INFO_BYTES &&
              gb_get_u32(reply.payload.data) == 8192 && gb_get_u32(reply.payload.data + 8) == 8);
        uint64_t context = client_create(client, buffer, 101, "HH:mm:ss");
        memset(buffer, 0xa5, sizeof(buffer));
        reply = client_begin(client, buffer, 101, context, 123'456'789);
        CHECK(!reply.status && reply.revision == 1 && reply.payload.length == 8 &&
              !memcmp(reply.payload.data, "00:00:00", 8));
        uint64_t revision = reply.revision;
        unsigned turns = 0;
        do {
            client_header(buffer, 48, GB_CIVIL_ADVANCE, 101, context);
            gb_put_u64(buffer + 32, revision);
            gb_put_u32(buffer + 40, 1);
            gb_put_u32(buffer + 44, 0);
            reply = client_call(client, buffer, 48);
            CHECK(!reply.status && reply.revision == revision && ++turns < 100);
        } while (!(reply.flags & GB_CIVIL_READY));
        CHECK((reply.flags & GB_CIVIL_CHANGE) && reply.at == 1'000'000'000);

        client_header(buffer, 48, GB_CIVIL_BEGIN, 101, context);
        gb_put_u64(buffer + 32, 2'000'000'000);
        gb_put_u64(buffer + 40, INT64_MAX);
        uint8_t saved[48];
        memcpy(saved, buffer, 48);
        CHECK(gb_civil_client_call(client, (struct gb_bytes){buffer, 48}, buffer, 80) ==
                  -EMSGSIZE &&
              !memcmp(saved, buffer, 48));
        client_header(buffer, 48, GB_CIVIL_ADVANCE, 101, context);
        gb_put_u64(buffer + 32, revision);
        gb_put_u32(buffer + 40, 0);
        gb_put_u32(buffer + 44, 0);
        reply = client_call(client, buffer, 48);
        CHECK(!reply.status && reply.revision == revision && reply.at == 1'000'000'000);
        reply = client_begin(client, buffer, 101, context, 2'000'000'000);
        CHECK(!reply.status && reply.revision == revision + 1);
        client_header(buffer, 48, GB_CIVIL_ADVANCE, 101, context);
        gb_put_u64(buffer + 32, revision);
        gb_put_u32(buffer + 40, 1);
        gb_put_u32(buffer + 44, 0);
        CHECK(client_call(client, buffer, 48).status == -ESTALE);
        reply = client_begin(other, buffer, 101, context, 0);
        CHECK(reply.status == -ESTALE && reply.domain == 102);
        client_header(buffer, 32, GB_CIVIL_DROP, 101, context);
        CHECK(!client_call(client, buffer, 32).status);
        CHECK(client_begin(client, buffer, 101, context, 0).status == -ESTALE);
        uint64_t replacement = client_create(client, buffer, 101, "HH:mm");
        CHECK(replacement != context && (uint32_t)replacement == (uint32_t)context);
        CHECK(client_begin(client, buffer, 101, context, 0).status == -ESTALE);
        uint64_t second = client_create(other, buffer, 102, "yyyy");
        CHECK(client_begin(client, buffer, 102, second, 0).status == -ESTALE);
        uint64_t contexts[64];
        for (unsigned i = 0; i < 64; ++i)
            contexts[i] = client_create(client, buffer, 101, "HH:mm");
        for (unsigned i = 0; i < 64; ++i) {
            CHECK(!client_begin(client, buffer, 101, contexts[i], i).status);
            client_header(buffer, 32, GB_CIVIL_DROP, 101, contexts[i]);
            CHECK(!client_call(client, buffer, 32).status);
        }
        gb_civil_client_destroy(&client);
        gb_civil_client_destroy(&other);
        u_cleanup();
        struct gb_civil_domain_stats stats;
        CHECK(!gb_civil_domain_stats(&stats) && !stats.live_bytes && !stats.live_blocks);
        _Exit(0);
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* ========================================================================== *
 * 2. Wire codec (civil_wire_test)                                            *
 * ========================================================================== */

static void wire_rejected(const uint8_t *bytes, uint32_t length)
{
    struct gb_civil_reply value;
    memset(&value, 0x5a, sizeof(value));
    struct gb_civil_reply previous = value;
    CHECK(gb_civil_reply_read((struct gb_bytes){bytes, length}, &value) < 0 &&
          !memcmp(&value, &previous, sizeof(value)));
}

static void run_civil_wire(void)
{
    uint8_t bytes[116] = {}, info[32] = {};
    gb_put_u32(info, 64);
    gb_put_u32(info + 4, 112);
    gb_put_u32(info + 8, 1);
    gb_put_u64(info + 16, 1 << 20);
    gb_put_u64(info + 24, 1 << 28);
    struct gb_civil_reply value = {.operation = GB_CIVIL_INFO,
                                   .domain = 9,
                                   .metadata_origin = UINT32_MAX,
                                   .payload = {info, sizeof(info)}};
    gb_civil_reply_write(bytes, &value);
    struct gb_civil_reply decoded;
    CHECK(!gb_civil_reply_read((struct gb_bytes){bytes, 112}, &decoded) && decoded.domain == 9);
    for (uint32_t size = 0; size < 112; ++size)
        wire_rejected(bytes, size);
    const unsigned corrupt[] = {0, 4, 8, 12, 24, 32, 40, 48, 52, 56, 60, 64, 68, 72, 76, 92};
    for (unsigned i = 0; i < sizeof(corrupt) / sizeof(*corrupt); ++i) {
        bytes[corrupt[i]] ^= 0x80;
        wire_rejected(bytes, 112);
        bytes[corrupt[i]] ^= 0x80;
    }
    gb_put_u32(bytes + 80, 63);
    wire_rejected(bytes, 112);
    gb_put_u32(bytes + 80, 64);
    gb_put_u32(bytes + 84, 111);
    wire_rejected(bytes, 112);
    gb_put_u32(bytes + 84, 112);
    gb_put_u32(bytes + 88, 0);
    wire_rejected(bytes, 112);
    gb_put_u32(bytes + 88, 1);
    gb_put_u64(bytes + 96, 0);
    wire_rejected(bytes, 112);
    gb_put_u64(bytes + 96, UINT64_MAX);
    wire_rejected(bytes, 112);
    for (enum gb_civil_operation op = GB_CIVIL_CREATE; op <= GB_CIVIL_DROP; ++op) {
        value = (struct gb_civil_reply){
            .operation = op, .domain = 9, .context = 1, .metadata_origin = UINT32_MAX};
        if (op == GB_CIVIL_BEGIN || op == GB_CIVIL_ADVANCE)
            value.revision = 1;
        gb_civil_reply_write(bytes, &value);
        CHECK(!gb_civil_reply_read((struct gb_bytes){bytes, 80}, &decoded));
        gb_put_u64(bytes + 32, value.revision ? 0 : 1);
        wire_rejected(bytes, 80);
        gb_civil_reply_write(bytes, &value);
        gb_put_u64(bytes + 40, UINT64_MAX);
        wire_rejected(bytes, 80);
        value.status = -ERANGE;
        value.at = UINT64_MAX;
        value.stage = 1;
        value.start = 2;
        value.end = 7;
        value.library_error = 3;
        gb_civil_reply_write(bytes, &value);
        CHECK(!gb_civil_reply_read((struct gb_bytes){bytes, 80}, &decoded) &&
              decoded.status == -ERANGE && decoded.at == UINT64_MAX && decoded.end == 7);
    }
    value = (struct gb_civil_reply){.operation = GB_CIVIL_ADVANCE,
                                    .domain = 9,
                                    .context = 1,
                                    .revision = 2,
                                    .at = 999,
                                    .metadata_origin = UINT32_MAX,
                                    .flags = GB_CIVIL_READY | GB_CIVIL_CHANGE};
    gb_civil_reply_write(bytes, &value);
    CHECK(!gb_civil_reply_read((struct gb_bytes){bytes, 80}, &decoded) && decoded.at == 999);
    gb_put_u32(bytes + 60, GB_CIVIL_CHANGE);
    wire_rejected(bytes, 80);
    gb_put_u32(bytes + 60, 0);
    wire_rejected(bytes, 80);
    struct gb_worker_header frame = {.type = GB_WORKER_INIT, .epoch = 1};
    uint8_t encoded[GB_WORKER_HEADER_BYTES];
    gb_worker_encode(encoded, &frame);
    CHECK(!gb_worker_decode(encoded, &frame) && gb_get_u32(encoded) == 0x34574247 &&
          encoded[4] == 4);
    gb_put_u32(encoded, 0x33574247);
    encoded[4] = 3;
    CHECK(gb_worker_decode(encoded, &frame) == -EPROTO);
}

/* ========================================================================== *
 * 3. Pattern compiler (civil_pattern_test)                                   *
 * ========================================================================== */

static struct gb_civil_pattern *pat_compile(const char *text)
{
    uint32_t slen = (uint32_t)strlen(text);
    struct gb_civil_pattern *p = nullptr;
    struct gb_civil_pattern_error error;
    CHECK(!gb_civil_pattern_compile(&p, (struct gb_bytes){(const uint8_t *)text, slen}, 1 << 20,
                                    &error));
    CHECK(gb_civil_pattern_allocation(p) > 0);
    struct gb_civil_pattern_cursor cursor = {};
    struct gb_civil_pattern_item item;
    uint32_t count = 0, end = 0, frac = 0, max_s = 0;
    int r;
    while ((r = gb_civil_pattern_next(p, &cursor, &item)) == 1) {
        CHECK(item.start >= end && item.end > item.start && item.end <= slen);
        end = item.end;
        if (item.symbol) {
            CHECK(gb_civil_pattern_has(p, item.symbol));
            if (item.symbol == 'S') {
                struct gb_civil_pattern_item fitem;
                CHECK(!gb_civil_pattern_fraction(p, frac++, &fitem) && fitem.symbol == 'S' &&
                      fitem.width == item.width && fitem.start == item.start &&
                      fitem.end == item.end);
                if (item.width > max_s)
                    max_s = item.width;
            }
        }
        ++count;
    }
    CHECK(!r && count == gb_civil_pattern_count(p) && frac == gb_civil_pattern_fractions(p) &&
          max_s == gb_civil_pattern_fraction_width(p));
    return p;
}

static void run_civil_pattern(void)
{
    char *source = strdup("HH:mm:ss.SSSSSSSSS 'UTC' '' 'é🙂 ''x' SS");
    CHECK(source);
    struct gb_civil_pattern *p = pat_compile(source);
    free(source);
    struct {
        uint8_t symbol;
        uint32_t width;
        const char *literal;
    } expected[] = {{'H', 2, nullptr}, {0, 0, ":"}, {'m', 2, nullptr}, {0, 0, ":"},
                    {'s', 2, nullptr}, {0, 0, "."}, {'S', 9, nullptr}, {0, 0, " UTC ' é🙂 'x "},
                    {'S', 2, nullptr}};
    CHECK(gb_civil_pattern_count(p) == sizeof(expected) / sizeof(*expected) &&
          gb_civil_pattern_has(p, 'H') && !gb_civil_pattern_has(p, 'y') &&
          !gb_civil_pattern_has(p, 'U') && gb_civil_pattern_fraction_width(p) == 9 &&
          gb_civil_pattern_fractions(p) == 2);
    struct gb_civil_pattern_cursor cursor = {};
    struct gb_civil_pattern_item item;
    gb_civil_pattern_acquire(p);
    gb_civil_pattern_release(p);
    for (unsigned i = 0; i < sizeof(expected) / sizeof(*expected); ++i) {
        CHECK(gb_civil_pattern_next(p, &cursor, &item) == 1 && item.symbol == expected[i].symbol);
        if (item.symbol)
            CHECK(item.width == expected[i].width);
        else
            CHECK(item.text.length == strlen(expected[i].literal) &&
                  !memcmp(item.text.data, expected[i].literal, item.text.length));
    }
    CHECK(!gb_civil_pattern_next(p, &cursor, &item));
    struct gb_civil_pattern *held = p;
    CHECK(gb_civil_pattern_compile(&held, GB_BYTES_LITERAL("yyyy"), 1 << 20, nullptr) == -EINVAL &&
          held == p);
    cursor.literal = 0;
    CHECK(gb_civil_pattern_next(p, &cursor, &item) == -EINVAL);
    gb_civil_pattern_release(p);

    p = pat_compile("");
    CHECK(!gb_civil_pattern_count(p));
    gb_civil_pattern_release(p);

    p = pat_compile("'All literal: yyyy '' SSS'");
    CHECK(gb_civil_pattern_count(p) == 1 && !gb_civil_pattern_fractions(p) &&
          !gb_civil_pattern_has(p, 'y'));
    gb_civil_pattern_release(p);

    const char all[] =
        "G y Y u U r Q q M L w W d ddd D F g E e c cc a b B h H K k m s S A z Z O v V X x";
    p = pat_compile(all);
    CHECK(gb_civil_pattern_fractions(p) == 1);
    gb_civil_pattern_release(p);

    const uint8_t nul[] = {'x', 0, 'S'};
    struct gb_civil_pattern_error error;
    p = nullptr;
    CHECK(!gb_civil_pattern_compile(&p, (struct gb_bytes){nul + 1, 1}, 1024, &error));
    cursor = (struct gb_civil_pattern_cursor){};
    CHECK(gb_civil_pattern_next(p, &cursor, &item) == 1 && !item.symbol && item.text.length == 1 &&
          !item.text.data[0]);
    gb_civil_pattern_release(p);

    const struct {
        const char *source;
        enum gb_civil_pattern_error_kind kind;
        uint32_t start, end;
    } bad_cases[] = {{"'abc", GB_CIVIL_PATTERN_QUOTE, 0, 4},
                     {"HH 'x", GB_CIVIL_PATTERN_QUOTE, 3, 5},
                     {"p", GB_CIVIL_PATTERN_FIELD, 0, 1},
                     {"yyyy😀p", GB_CIVIL_PATTERN_FIELD, 8, 9},
                     {"ccccccc", GB_CIVIL_PATTERN_WIDTH, 0, 7},
                     {"zzzzz", GB_CIVIL_PATTERN_WIDTH, 0, 5},
                     {"dddd", GB_CIVIL_PATTERN_WIDTH, 0, 4},
                     {"OOOOO", GB_CIVIL_PATTERN_WIDTH, 0, 5},
                     {"DDDD", GB_CIVIL_PATTERN_WIDTH, 0, 4},
                     {"HHH", GB_CIVIL_PATTERN_WIDTH, 0, 3},
                     {"EEEEE EEEEEEE", GB_CIVIL_PATTERN_WIDTH, 6, 13}};
    for (unsigned i = 0; i < sizeof(bad_cases) / sizeof(*bad_cases); ++i) {
        p = nullptr;
        struct gb_civil_pattern_error e;
        CHECK(gb_civil_pattern_compile(&p, cv_bytes(bad_cases[i].source), 1 << 20, &e) == -EINVAL &&
              !p && e.kind == bad_cases[i].kind && e.start == bad_cases[i].start &&
              e.end == bad_cases[i].end);
    }
    const uint8_t bad_utf8[] = {0xc3, 0x28};
    p = nullptr;
    CHECK(gb_civil_pattern_compile(&p, (struct gb_bytes){bad_utf8, sizeof(bad_utf8)}, 1024,
                                   &error) == -EILSEQ &&
          !p && error.kind == GB_CIVIL_PATTERN_UTF8 && error.start == 0);

    const struct {
        const char *picture;
        uint64_t cycle;
        bool offset;
    } cycle_cases[] = {{"'literal' V VV VVV", 0, false},
                       {"VVVV", UINT64_MAX, true},
                       {"'VVVV'", 0, false},
                       {"HH:mm", UINT64_C(86400) * 1'000'000'000, false},
                       {"h K", UINT64_C(43200) * 1'000'000'000, false},
                       {"m s", UINT64_C(3600) * 1'000'000'000, false},
                       {"s SSS", UINT64_C(60) * 1'000'000'000, false},
                       {"SSSSSSSSS", UINT64_C(1'000'000'000), false},
                       {"EEE B", UINT64_C(604800) * 1'000'000'000, false},
                       {"y", UINT64_MAX, false},
                       {"HH XXX", UINT64_MAX, true},
                       {"vvvv", UINT64_MAX, false}};
    for (size_t i = 0; i < sizeof(cycle_cases) / sizeof(*cycle_cases); ++i) {
        p = pat_compile(cycle_cases[i].picture);
        CHECK(gb_civil_pattern_cycle_ns(p) == cycle_cases[i].cycle &&
              gb_civil_pattern_offset_fields(p) == cycle_cases[i].offset);
        gb_civil_pattern_release(p);
    }
}

/* ========================================================================== *
 * 4. Formatter & Month Grid (civil_format_test)                              *
 * ========================================================================== */

static struct gb_civil_formatter *fmt_create(const char *pattern, const char *locale,
                                             const char *zone, uint32_t output_limit)
{
    struct gb_civil_options options = {cv_bytes(pattern), cv_bytes(locale), cv_bytes(zone), 1 << 22,
                                       output_limit};
    struct gb_civil_formatter *f = nullptr;
    struct gb_civil_error error;
    CHECK(!gb_civil_formatter_create(&f, &options, &error) && f);
    return f;
}

static struct gb_civil_result fmt_render(struct gb_civil_formatter *f, int64_t second, uint32_t ns)
{
    struct gb_civil_result result;
    struct gb_civil_error error;
    CHECK(!gb_civil_formatter_render(f, (struct gb_civil_instant){second, ns}, &result, &error) &&
          result.instant.seconds == second && result.instant.nanoseconds == ns && result.revision);
    return result;
}

static void fmt_equal(struct gb_civil_result result, const char *expected)
{
    CHECK(result.text.length == strlen(expected) &&
          (!result.text.length || !memcmp(result.text.data, expected, result.text.length)));
}

static int32_t fmt_to_units(UChar *out, int32_t capacity, const char *input)
{
    UErrorCode status = U_ZERO_ERROR;
    int32_t length;
    u_strFromUTF8(out, capacity, &length, input, -1, &status);
    CHECK(U_SUCCESS(status));
    return length;
}

static void *fmt_foreign(void *owner)
{
    struct gb_civil_result result;
    CHECK(gb_civil_formatter_render(owner, (struct gb_civil_instant){}, &result, nullptr) ==
          -EXDEV);
    bool equal = true;
    CHECK(gb_civil_formatter_compare(owner, (struct gb_civil_instant){}, &equal, nullptr) ==
              -EXDEV &&
          equal);
    struct gb_civil_calendar *calendar = nullptr;
    CHECK(gb_civil_formatter_calendar(owner, &calendar, nullptr) == -EXDEV && !calendar);
    struct gb_civil_zone_names *names = nullptr;
    CHECK(gb_civil_formatter_zone_names(owner, &names, 1 << 20, nullptr) == -EXDEV && !names);
    return nullptr;
}

static void run_civil_format(void)
{
    struct gb_civil_formatter *f =
        fmt_create("yyyy-MM-dd HH:mm:ss.SSSSSSSSS XXX", "en-US", "Etc/UTC", 4096);
    fmt_equal(fmt_render(f, 1710053999, 123456789), "2024-03-10 06:59:59.123456789 Z");
    fmt_equal(fmt_render(f, -1, 999999999), "1969-12-31 23:59:59.999999999 Z");
    fmt_equal(fmt_render(f, 0, 1), "1970-01-01 00:00:00.000000001 Z");
    gb_civil_formatter_destroy(&f);

    f = fmt_create("ss.SSSSSSSSS 'x' SSS S", "ar-EG", "Etc/UTC", 4096);
    fmt_equal(fmt_render(f, 1710053999, 123456789), "٥٩.١٢٣٤٥٦٧٨٩ x ١٢٣ ١");
    gb_civil_formatter_destroy(&f);

    f = fmt_create("SSSSSSSSS", "en-u-nu-mathbold", "Etc/UTC", 4096);
    fmt_equal(fmt_render(f, 1710053999, 123456789), "𝟏𝟐𝟑𝟒𝟓𝟔𝟕𝟖𝟗");
    gb_civil_formatter_destroy(&f);

    f = fmt_create("yyyy-MM-dd HH:mm:ss z", "en-US", "America/New_York", 4096);
    fmt_equal(fmt_render(f, 1710053999, 0), "2024-03-10 01:59:59 EST");
    fmt_equal(fmt_render(f, 1710054000, 0), "2024-03-10 03:00:00 EDT");
    fmt_equal(fmt_render(f, 1730613599, 0), "2024-11-03 01:59:59 EDT");
    fmt_equal(fmt_render(f, 1730613600, 0), "2024-11-03 01:00:00 EST");
    gb_civil_formatter_destroy(&f);

    f = fmt_create("'O''Brien' '' yyyy", "en-US", "UTC", 4096);
    fmt_equal(fmt_render(f, 1710053999, 0), "O'Brien ' 2024");
    gb_civil_formatter_destroy(&f);

    f = fmt_create("''''", "und", "UTC", 4096);
    fmt_equal(fmt_render(f, 0, 0), "''");
    gb_civil_formatter_destroy(&f);

    f = fmt_create("", "und", "UTC", 0);
    fmt_equal(fmt_render(f, 0, 0), "");
    gb_civil_formatter_destroy(&f);

    f = fmt_create("VV", "en-US", "US/Central", 4096);
    fmt_equal(fmt_render(f, 0, 0), "US/Central");
    CHECK(gb_civil_formatter_zone(f).length == strlen("America/Chicago") &&
          !memcmp(gb_civil_formatter_zone(f).data, "America/Chicago", strlen("America/Chicago")));
    gb_civil_formatter_destroy(&f);

    f = fmt_create("ddd MMM", "en-US", "UTC", 4096);
    fmt_equal(fmt_render(f, 0, 0), "1st Jan");
    gb_civil_formatter_destroy(&f);

    /* Oracle */
    {
        const struct {
            const char *tag, *id;
        } locales[] = {{"en-US", "en_US"},
                       {"fr-FR", "fr_FR"},
                       {"ar-EG", "ar_EG"},
                       {"th-TH-u-ca-buddhist", "th_TH@calendar=buddhist"},
                       {"he-IL-u-ca-hebrew", "he_IL@calendar=hebrew"},
                       {"ja-JP-u-ca-japanese", "ja_JP@calendar=japanese"},
                       {"zh-CN-u-ca-chinese", "zh_CN@calendar=chinese"},
                       {"en-u-nu-roman", "en@numbers=roman"}};
        const char *patterns[] = {"EEEE, d MMMM y G",
                                  "yyyy-MM-dd HH:mm:ss.SSS XXX",
                                  "B ss.SSS",
                                  "QQQQ Y-ww W F D g A",
                                  "r u U '年' y",
                                  "LLLL EEE EEEE",
                                  "zzzz vvvv VVVV OOOO",
                                  "ddd MMM cc"};
        const char *zones[] = {"Etc/UTC", "America/New_York", "Pacific/Apia"};
        for (unsigned l = 0; l < sizeof(locales) / sizeof(*locales); ++l) {
            for (unsigned p = 0; p < sizeof(patterns) / sizeof(*patterns); ++p) {
                for (unsigned z = 0; z < sizeof(zones) / sizeof(*zones); ++z) {
                    f = fmt_create(patterns[p], locales[l].tag, zones[z], 4096);
                    UChar zone[128], pattern[128], value[1024];
                    int32_t zn = fmt_to_units(zone, 128, zones[z]),
                            pn = fmt_to_units(pattern, 128, patterns[p]);
                    UErrorCode status = U_ZERO_ERROR;
                    UDateFormat *reference = udat_open(UDAT_PATTERN, UDAT_PATTERN, locales[l].id,
                                                       zone, zn, pattern, pn, &status);
                    CHECK(U_SUCCESS(status) && reference);
                    for (unsigned t = 0; t < 3; ++t) {
                        const int64_t seconds[] = {0, 1710053999, 1730613600};
                        uint32_t nanos = 123456789;
                        status = U_ZERO_ERROR;
                        int32_t n = udat_formatForFields(
                            reference, (UDate)(seconds[t] * 1000 + nanos / 1'000'000), value, 1024,
                            nullptr, &status);
                        CHECK(U_SUCCESS(status));
                        char expected[4096];
                        u_strToUTF8(expected, sizeof(expected), &n, value, n, &status);
                        CHECK(U_SUCCESS(status));
                        fmt_equal(fmt_render(f, seconds[t], nanos), expected);
                    }
                    udat_close(reference);
                    gb_civil_formatter_destroy(&f);
                }
            }
        }
    }

    /* Limits & foreign thread */
    {
        f = fmt_create("MMMM", "en-US", "UTC", 5);
        struct gb_civil_result first = fmt_render(f, 1714521600, 0);
        fmt_equal(first, "May");
        size_t allocated = gb_civil_formatter_allocation(f);
        struct gb_civil_result same = fmt_render(f, 1714608000, 0);
        CHECK(same.text.data == first.text.data && gb_civil_formatter_allocation(f) == allocated);
        struct gb_civil_result unchanged = {.revision = 999};
        struct gb_civil_error error;
        CHECK(gb_civil_formatter_render(f, (struct gb_civil_instant){1725148800, 0}, &unchanged,
                                        &error) == -EMSGSIZE &&
              unchanged.revision == 999);
        fmt_equal(same, "May");
        fmt_equal(fmt_render(f, 1717200000, 0), "June");
        CHECK(gb_civil_formatter_render(f, (struct gb_civil_instant){INT64_MAX, 0}, &unchanged,
                                        &error) == -ERANGE);
        CHECK(gb_civil_formatter_render(f, (struct gb_civil_instant){0, 1'000'000'000}, &unchanged,
                                        &error) == -ERANGE);
        pthread_t thread;
        CHECK(!pthread_create(&thread, nullptr, fmt_foreign, f) && !pthread_join(thread, nullptr));
        gb_civil_formatter_destroy(&f);

        const struct {
            const char *pattern, *locale, *zone;
            enum gb_civil_error_domain domain;
        } invalid[] = {{"yyyy p", "en-US", "UTC", GB_CIVIL_PATTERN},
                       {"yyyy 'x", "en-US", "UTC", GB_CIVIL_PATTERN},
                       {"yyyy", "en_US", "UTC", GB_CIVIL_LOCALE},
                       {"yyyy", "zz-ZZ", "UTC", GB_CIVIL_LOCALE},
                       {"yyyy", "en-US-u-ca-foobar", "UTC", GB_CIVIL_LOCALE},
                       {"yyyy", "en-US-u-nu-foobar", "UTC", GB_CIVIL_LOCALE},
                       {"yyyy", "en-US", "Unknown/Zone", GB_CIVIL_ZONE},
                       {"yyyy", "en-US", "Etc/Unknown", GB_CIVIL_ZONE}};
        for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
            struct gb_civil_options options = {cv_bytes(invalid[i].pattern),
                                               cv_bytes(invalid[i].locale),
                                               cv_bytes(invalid[i].zone), 1 << 20, 4096};
            CHECK(gb_civil_formatter_create(&f, &options, &error) == -EINVAL && !f &&
                  error.domain == invalid[i].domain);
        }
    }

    /* Large padding & negative extended year */
    {
        char pattern[2048] = "'";
        for (unsigned i = 0; i < 300; ++i)
            strcat(pattern, "🙂");
        strcat(pattern, "' SSSSSSSSS");
        f = fmt_create(pattern, "en-US", "UTC", 4096);
        struct gb_civil_result value = fmt_render(f, 0, 123456789);
        CHECK(value.text.length == 1210 && !memcmp(value.text.data, pattern + 1, 1200) &&
              !memcmp(value.text.data + 1200, " 123456789", 10));
        gb_civil_formatter_destroy(&f);

        memset(pattern, 'S', 1024);
        pattern[1024] = 0;
        f = fmt_create(pattern, "en-US", "UTC", 2048);
        value = fmt_render(f, 0, 123456789);
        CHECK(value.text.length == 1024 && !memcmp(value.text.data, "123456789", 9));
        for (uint32_t i = 9; i < value.text.length; ++i)
            CHECK(value.text.data[i] == '0');
        gb_civil_formatter_destroy(&f);

        memset(pattern, 'y', 1024);
        f = fmt_create(pattern, "en-US", "UTC", 2048);
        value = fmt_render(f, 0, 0);
        CHECK(value.text.length == 1024 && !memcmp(value.text.data + 1020, "1970", 4));
        for (uint32_t i = 0; i < 1020; ++i)
            CHECK(value.text.data[i] == '0');
        gb_civil_formatter_destroy(&f);

        memset(pattern, 'u', 1024);
        f = fmt_create(pattern, "en-US", "UTC", 4096);
        UChar utc_zone[] = {'U', 'T', 'C'};
        UErrorCode status = U_ZERO_ERROR;
        UCalendar *calendar = ucal_open(utc_zone, 3, "en_US", UCAL_GREGORIAN, &status);
        CHECK(U_SUCCESS(status) && calendar);
        ucal_clear(calendar);
        ucal_set(calendar, UCAL_EXTENDED_YEAR, -123);
        ucal_set(calendar, UCAL_MONTH, 6);
        ucal_set(calendar, UCAL_DATE, 15);
        UDate millis = ucal_getMillis(calendar, &status);
        CHECK(U_SUCCESS(status));
        value = fmt_render(f, (int64_t)(millis / 1000), 0);
        CHECK(value.text.length == 1025 && value.text.data[0] == '-' &&
              !memcmp(value.text.data + 1022, "123", 3));
        for (uint32_t i = 1; i < 1022; ++i)
            CHECK(value.text.data[i] == '0');
        ucal_close(calendar);
        gb_civil_formatter_destroy(&f);
    }

    /* Catalogues */
    {
        int32_t locales = udat_countAvailable();
        for (int32_t i = 0; i < locales; ++i) {
            const char *id = udat_getAvailable(i);
            UErrorCode status = U_ZERO_ERROR;
            int32_t needed = uloc_toLanguageTag(id, nullptr, 0, true, &status);
            CHECK(needed >= 0 && (U_SUCCESS(status) || status == U_BUFFER_OVERFLOW_ERROR));
            char *tag = malloc((size_t)needed + 1);
            CHECK(tag);
            status = U_ZERO_ERROR;
            uloc_toLanguageTag(id, tag, needed + 1, true, &status);
            CHECK(U_SUCCESS(status));
            f = fmt_create("y-MM-dd HH:mm:ss", tag, "UTC", 4096);
            (void)fmt_render(f, 1710053999, 123456789);
            gb_civil_formatter_destroy(&f);
            free(tag);
        }
        UErrorCode status = U_ZERO_ERROR;
        UEnumeration *names = unumsys_openAvailableNames(&status);
        CHECK(U_SUCCESS(status) && names);
        const char *name;
        int32_t length;
        while ((name = uenum_next(names, &length, &status))) {
            char *locale;
            CHECK(asprintf(&locale, "en-u-nu-%.*s", length, name) > 0);
            f = fmt_create("S SSSSSSSSS", locale, "UTC", 4096);
            (void)fmt_render(f, 0, 0);
            (void)fmt_render(f, 0, 123456789);
            for (uint32_t ms = 0; ms < 1000; ++ms)
                (void)fmt_render(f, 0, ms * 1'000'000 + 987654);
            gb_civil_formatter_destroy(&f);
            free(locale);
        }
        CHECK(U_SUCCESS(status));
        uenum_close(names);
    }

    /* Calendar & zone-name context extraction, comparisons, and month grids */
    {
        f = fmt_create("y", "ja-JP-u-ca-japanese", "Asia/Tokyo", 4096);
        struct gb_civil_calendar *calendar = nullptr;
        CHECK(!gb_civil_formatter_calendar(f, &calendar, nullptr) && calendar);
        struct gb_civil_calendar *held = calendar;
        CHECK(gb_civil_formatter_calendar(f, &held, nullptr) == -EINVAL && held == calendar);
        fmt_equal(fmt_render(f, 1556636399, 999999999), "31");
        fmt_equal(fmt_render(f, 1556636400, 0), "1");
        gb_civil_formatter_destroy(&f);
        CHECK(!gb_civil_calendar_begin(calendar, 1554073200'000'000'000, INT64_MAX, nullptr));
        struct gb_civil_calendar_span cspan;
        CHECK(gb_civil_calendar_advance(calendar, UINT32_MAX, &cspan, nullptr) == 1 &&
              cspan.boundary && cspan.end == 1556636400'000'000'000);
        gb_civil_calendar_destroy(&calendar);

        f = fmt_create("vvvv", "en-CA", "America/Denver", 4096);
        const struct gb_civil_pattern *pat = gb_civil_formatter_pattern(f);
        CHECK(pat && gb_civil_pattern_has(pat, 'v') && !gb_civil_pattern_has(pat, 'z'));
        struct gb_civil_zone_names *names = nullptr;
        CHECK(!gb_civil_formatter_zone_names(f, &names, 1 << 20, nullptr) && names);
        gb_civil_formatter_destroy(&f);
        struct tm start = {.tm_year = 74, .tm_mon = 1, .tm_mday = 1},
                  expected = {.tm_year = 74, .tm_mon = 3, .tm_mday = 28, .tm_hour = 8};
        CHECK(!gb_civil_zone_names_begin(names, (uint64_t)timegm(&start) * 1'000'000'000, INT64_MAX,
                                         nullptr));
        struct gb_civil_zone_span zspan;
        CHECK(gb_civil_zone_names_advance(names, UINT32_MAX, &zspan, nullptr) == 1 &&
              zspan.boundary && zspan.end == (uint64_t)timegm(&expected) * 1'000'000'000);
        gb_civil_zone_names_destroy(&names);

        f = fmt_create("MMMM", "en-US", "UTC", 5);
        bool matches = true;
        CHECK(gb_civil_formatter_compare(f, (struct gb_civil_instant){}, &matches, nullptr) ==
                  -ENODATA &&
              matches);
        struct gb_civil_result baseline = fmt_render(f, 1714521600, 0);
        CHECK(!gb_civil_formatter_compare(f, (struct gb_civil_instant){1714608000, 1}, &matches,
                                          nullptr) &&
              matches);
        CHECK(!gb_civil_formatter_compare(f, (struct gb_civil_instant){1717200000, 0}, &matches,
                                          nullptr) &&
              !matches);
        fmt_equal(baseline, "May");
        matches = true;
        CHECK(gb_civil_formatter_compare(f, (struct gb_civil_instant){1725148800, 0}, &matches,
                                         nullptr) == -EMSGSIZE &&
              matches);
        fmt_equal(baseline, "May");
        CHECK(gb_civil_formatter_compare(f, (struct gb_civil_instant){INT64_MAX, 0}, &matches,
                                         nullptr) == -ERANGE &&
              matches);
        struct gb_civil_result next = fmt_render(f, 1714521600, 0);
        CHECK(next.revision == baseline.revision + 1 && next.text.data == baseline.text.data);
        gb_civil_formatter_destroy(&f);

        char sp[1025];
        memset(sp, 'S', 1024);
        sp[1024] = 0;
        f = fmt_create(sp, "ar-EG", "UTC", 4096);
        baseline = fmt_render(f, 0, 123456789);
        uint8_t saved[4096];
        CHECK(baseline.text.length <= sizeof(saved));
        memcpy(saved, baseline.text.data, baseline.text.length);
        size_t allocation = gb_civil_formatter_allocation(f);
        CHECK(!gb_civil_formatter_compare(f, (struct gb_civil_instant){0, 123456789}, &matches,
                                          nullptr) &&
              matches);
        CHECK(!gb_civil_formatter_compare(f, (struct gb_civil_instant){0, 123456788}, &matches,
                                          nullptr) &&
              !matches);
        CHECK(gb_civil_formatter_allocation(f) == allocation &&
              !memcmp(saved, baseline.text.data, baseline.text.length));
        gb_civil_formatter_destroy(&f);

        f = fmt_create("", "und", "UTC", 0);
        (void)fmt_render(f, 0, 0);
        CHECK(
            !gb_civil_formatter_compare(f, (struct gb_civil_instant){123, 1}, &matches, nullptr) &&
            matches);
        gb_civil_formatter_destroy(&f);

        uint64_t nov21 = 1795284000ULL * 1'000'000'000ULL;
        const struct gb_civil_month_grid_options us_opts = {.locale = GB_BYTES_LITERAL("en-US"),
                                                            .timezone =
                                                                GB_BYTES_LITERAL("America/Chicago"),
                                                            .allocation_bytes = 1 << 20,
                                                            .output_bytes = 4096,
                                                            .first_day_icu = 0};
        struct gb_civil_month_grid *g = nullptr;
        struct gb_civil_error err = {};
        struct gb_civil_result res = {};
        CHECK(!gb_civil_month_grid_create(&g, &us_opts, &err) && g);
        CHECK(!gb_civil_month_grid_begin(g, nov21, 0, &res, &err) &&
              res.text.length >= GB_CIVIL_GRID_MIN_BYTES &&
              gb_get_u32(res.text.data) == GB_CIVIL_GRID_MAGIC);
        CHECK((int32_t)gb_get_u32(res.text.data + 4) == 2026 &&
              gb_get_u32(res.text.data + 8) == 11 && res.text.data[16] == 7);
        const uint8_t *cell0 = res.text.data + GB_CIVIL_GRID_HEADER_BYTES;
        const uint8_t *cell20 = cell0 + 20 * GB_CIVIL_GRID_CELL_BYTES;
        CHECK((cell0[4] | (cell0[5] << 8)) == 11 && (cell0[6] | (cell0[7] << 8)) == 1 &&
              (cell0[9] & GB_CIVIL_CELL_IN_MONTH) && !(cell0[9] & GB_CIVIL_CELL_IS_TODAY));
        CHECK((cell20[4] | (cell20[5] << 8)) == 11 && (cell20[6] | (cell20[7] << 8)) == 21 &&
              (cell20[9] & (GB_CIVIL_CELL_IN_MONTH | GB_CIVIL_CELL_IS_TODAY)) ==
                  (GB_CIVIL_CELL_IN_MONTH | GB_CIVIL_CELL_IS_TODAY));
        uint64_t next_at = 0;
        bool change = false;
        int step;
        do {
            step = gb_civil_month_grid_advance(g, 8, &next_at, &change, &err);
            CHECK(step >= 0);
        } while (!step);
        CHECK(change && next_at == 1795327200ULL * 1'000'000'000ULL);
        CHECK(!gb_civil_month_grid_begin(g, nov21, 3, &res, &err) &&
              (int32_t)gb_get_u32(res.text.data + 4) == 2027 && gb_get_u32(res.text.data + 8) == 2);
        gb_civil_month_grid_destroy(&g);

        const struct gb_civil_month_grid_options iso_opts = {.locale = GB_BYTES_LITERAL("de-DE"),
                                                             .timezone =
                                                                 GB_BYTES_LITERAL("Europe/Berlin"),
                                                             .allocation_bytes = 1 << 20,
                                                             .output_bytes = 4096,
                                                             .first_day_icu = 2};
        CHECK(!gb_civil_month_grid_create(&g, &iso_opts, &err) &&
              !gb_civil_month_grid_begin(g, nov21, 0, &res, &err));
        CHECK(res.text.data[16] == 1);
        cell0 = res.text.data + GB_CIVIL_GRID_HEADER_BYTES;
        CHECK((cell0[4] | (cell0[5] << 8)) == 10 && (cell0[6] | (cell0[7] << 8)) == 26 &&
              !(cell0[9] & GB_CIVIL_CELL_IN_MONTH));
        gb_civil_month_grid_destroy(&g);
    }
}

/* ========================================================================== *
 * 5. Calendar boundaries (civil_calendar_test)                               *
 * ========================================================================== */

static UDateFormat *cal_native(const char *pattern, const char *locale, const char *zone)
{
    UChar picture[256], zone_text[128];
    int32_t pn, zn;
    UErrorCode status = U_ZERO_ERROR;
    u_strFromUTF8(picture, 256, &pn, pattern, -1, &status);
    u_strFromUTF8(zone_text, 128, &zn, zone, -1, &status);
    UDateFormat *f =
        udat_open(UDAT_PATTERN, UDAT_PATTERN, locale, zone_text, zn, picture, pn, &status);
    CHECK(U_SUCCESS(status) && f);
    return f;
}

static struct gb_civil_calendar *cal_from_native(const char *pattern, UDateFormat *source)
{
    struct gb_civil_pattern *p = nullptr;
    CHECK(!gb_civil_pattern_compile(&p, cv_bytes(pattern), 65536, nullptr));
    struct gb_civil_calendar *calendar = nullptr;
    UErrorCode error;
    CHECK(!gb_civil_calendar_create(&calendar, p, udat_getCalendar(source), &error) && calendar &&
          U_SUCCESS(error));
    gb_civil_pattern_release(p);
    return calendar;
}

static struct gb_civil_calendar *cal_create(const char *pattern, const char *locale,
                                            const char *zone)
{
    UDateFormat *source = cal_native(pattern, locale, zone);
    struct gb_civil_calendar *c = cal_from_native(pattern, source);
    udat_close(source);
    return c;
}

static struct gb_civil_calendar_span cal_finish(struct gb_civil_calendar *c, uint32_t budget)
{
    struct gb_civil_calendar_span out = {.end = UINT64_MAX, .boundary = true};
    UErrorCode status;
    unsigned turns = 0;
    int r;
    do {
        r = gb_civil_calendar_advance(c, budget, &out, &status);
        CHECK(r >= 0 && U_SUCCESS(status));
        if (!r)
            CHECK(out.end == UINT64_MAX && out.boundary);
        CHECK(++turns <= 110000);
    } while (!r);
    return out;
}

static void cal_expect(const char *pattern, const char *locale, const char *zone, uint64_t after,
                       uint64_t next)
{
    struct gb_civil_calendar *c = cal_create(pattern, locale, zone);
    CHECK(!gb_civil_calendar_begin(c, after, INT64_MAX, nullptr));
    struct gb_civil_calendar_span out = cal_finish(c, 1);
    CHECK(out.boundary && out.end == next);
    gb_civil_calendar_destroy(&c);
}

static int32_t cal_render_ref(UDateFormat *f, uint64_t at, UChar out[static 512])
{
    UErrorCode status = U_ZERO_ERROR;
    UCalendar *cal = ucal_clone(udat_getCalendar(f), &status);
    ucal_setMillis(cal, (UDate)(at / 1'000'000), &status);
    int32_t count = udat_formatCalendarForFields(f, cal, out, 512, nullptr, &status);
    CHECK(U_SUCCESS(status) && count >= 0 && count <= 512);
    ucal_close(cal);
    return count;
}

static void cal_same(UDateFormat *f, uint64_t at, const UChar *original, int32_t length)
{
    UChar value[512];
    int32_t count = cal_render_ref(f, at, value);
    CHECK(count == length && !memcmp(value, original, (size_t)length * sizeof(*value)));
}

static void cal_verify_span(struct gb_civil_calendar *c, UDateFormat *reference, uint64_t start,
                            uint64_t limit)
{
    CHECK(!gb_civil_calendar_begin(c, start, limit, nullptr));
    struct gb_civil_calendar_span span = cal_finish(c, 1);
    CHECK(span.end > start && span.end <= limit && (span.boundary || span.end == limit));
    UChar original[512];
    int32_t length = cal_render_ref(reference, start, original);
    UErrorCode status = U_ZERO_ERROR;
    UCalendar *actual = ucal_clone(udat_getCalendar(reference), &status);
    ucal_setMillis(actual, (UDate)(start / 1'000'000), &status);
    int32_t within = ucal_get(actual, UCAL_MILLISECONDS_IN_DAY, &status);
    CHECK(U_SUCCESS(status) && within >= 0 && within < 86'400'000);
    ucal_close(actual);
    uint64_t first = start - start % 1'000'000 + CV_DAY - (uint64_t)within * 1'000'000;
    for (uint64_t at = first; at < span.end; at += CV_DAY) {
        cal_same(reference, at, original, length);
        if (span.end - at > CV_DAY / 2)
            cal_same(reference, at + CV_DAY / 2, original, length);
    }
    cal_same(reference, span.end - 1, original, length);
    if (!span.boundary)
        cal_same(reference, span.end, original, length);
}

static void *cal_foreign(void *argument)
{
    struct gb_civil_calendar *c = argument;
    struct gb_civil_calendar_span out = {.end = 42};
    CHECK(gb_civil_calendar_begin(c, 0, INT64_MAX, nullptr) == -EXDEV);
    CHECK(gb_civil_calendar_advance(c, 1, &out, nullptr) == -EXDEV && out.end == 42);
    return nullptr;
}

static void run_civil_calendar(void)
{
    cal_expect("SSSSSSSSS", "en", "UTC", 0, 1);
    cal_expect("SSSSSSSSSSSSSS", "en", "UTC", 1, 2);
    cal_expect("SS", "en", "UTC", 5, 10'000'000);
    cal_expect("S A", "en", "UTC", 0, 1'000'000);
    cal_expect("s", "en", "UTC", CV_SECOND - 1, CV_SECOND);
    cal_expect("y", "en", "GMT-01", 0, 3600 * CV_SECOND);
    cal_expect("m", "en", "Africa/Monrovia", cv_utc_ns(1971, 1, 1, 0, 0, 0),
               cv_utc_ns(1971, 1, 1, 0, 0, 30));
    cal_expect("H", "en", "Africa/Monrovia", cv_utc_ns(1971, 1, 1, 0, 0, 0),
               cv_utc_ns(1971, 1, 1, 0, 44, 30));
    cal_expect("H", "en", "Asia/Kathmandu", cv_utc_ns(1985, 12, 31, 18, 0, 0),
               cv_utc_ns(1985, 12, 31, 18, 30, 0));
    cal_expect("d", "en", "America/New_York", cv_utc_ns(2024, 3, 10, 5, 0, 0),
               cv_utc_ns(2024, 3, 10, 7, 0, 0));
    cal_expect("d", "en", "America/New_York", cv_utc_ns(2024, 3, 10, 7, 0, 0),
               cv_utc_ns(2024, 3, 11, 4, 0, 0));
    cal_expect("d", "en", "America/New_York", cv_utc_ns(2024, 11, 3, 4, 0, 0),
               cv_utc_ns(2024, 11, 3, 6, 0, 0));
    cal_expect("d", "en", "America/New_York", cv_utc_ns(2024, 11, 3, 6, 0, 0),
               cv_utc_ns(2024, 11, 4, 5, 0, 0));
    cal_expect("d", "en", "Pacific/Apia", cv_utc_ns(2011, 12, 30, 9, 59, 59),
               cv_utc_ns(2011, 12, 30, 10, 0, 0));
    cal_expect("G", "en@calendar=japanese", "UTC", cv_utc_ns(1989, 1, 1, 0, 0, 0),
               cv_utc_ns(1989, 1, 8, 0, 0, 0));
    cal_expect("y", "en@calendar=japanese", "UTC", cv_utc_ns(2019, 4, 1, 0, 0, 0),
               cv_utc_ns(2019, 5, 1, 0, 0, 0));
    cal_expect("Y", "en_GB", "UTC", cv_utc_ns(2016, 1, 1, 0, 0, 0), cv_utc_ns(2016, 1, 4, 0, 0, 0));
    cal_expect("F", "en", "UTC", cv_utc_ns(2024, 1, 25, 0, 0, 0), cv_utc_ns(2024, 1, 29, 0, 0, 0));
    cal_expect("F", "en", "UTC", cv_utc_ns(2024, 1, 29, 0, 0, 0), cv_utc_ns(2024, 2, 1, 0, 0, 0));
    cal_expect("MMMM", "en@calendar=chinese", "UTC", cv_utc_ns(2023, 3, 1, 0, 0, 0),
               cv_utc_ns(2023, 3, 22, 0, 0, 0));

    {
        const char *patterns[] = {"G", "y",    "u", "r", "U", "M", "MMMM",          "LLLLL",
                                  "Q", "qqqq", "Y", "w", "W", "F", "GyYuUrMLQqwWF", "dDEecg"};
        uint64_t starts[] = {cv_utc_ns(1970, 1, 1, 0, 0, 0), cv_utc_ns(2019, 1, 1, 0, 0, 0),
                             cv_utc_ns(2023, 1, 1, 0, 0, 0)};
        UErrorCode status = U_ZERO_ERROR;
        UEnumeration *names = ucal_getKeywordValuesForLocale("calendar", "en", false, &status);
        CHECK(U_SUCCESS(status) && names);
        const char *name;
        while ((name = uenum_next(names, nullptr, &status))) {
            char locale[128];
            CHECK(snprintf(locale, sizeof(locale), "en_GB@calendar=%s", name) <
                  (int)sizeof(locale));
            for (size_t p = 0; p < sizeof(patterns) / sizeof(*patterns); ++p) {
                UDateFormat *reference = cal_native(patterns[p], locale, "UTC");
                struct gb_civil_calendar *c = cal_from_native(patterns[p], reference);
                for (size_t n = 0; n < sizeof(starts) / sizeof(*starts); ++n)
                    cal_verify_span(c, reference, starts[n] + 123'456'789,
                                    starts[n] + 400 * CV_DAY);
                gb_civil_calendar_destroy(&c);
                udat_close(reference);
            }
        }
        CHECK(U_SUCCESS(status));
        uenum_close(names);
    }

    {
        const char *patterns[] = {"y G", "MMMM", "Y", "F W"};
        const char *zone_names[] = {"America/New_York", "Pacific/Apia", "Africa/Monrovia",
                                    "Asia/Kathmandu", "GMT-23:59"};
        uint64_t starts[] = {cv_utc_ns(2011, 12, 1, 1, 2, 3), cv_utc_ns(2024, 3, 1, 2, 3, 4)};
        UErrorCode status = U_ZERO_ERROR;
        UEnumeration *names = ucal_getKeywordValuesForLocale("calendar", "en", false, &status);
        CHECK(U_SUCCESS(status) && names);
        const char *name;
        while ((name = uenum_next(names, nullptr, &status))) {
            char locale[128];
            CHECK(snprintf(locale, sizeof(locale), "en@calendar=%s", name) < (int)sizeof(locale));
            for (size_t p = 0; p < sizeof(patterns) / sizeof(*patterns); ++p) {
                for (size_t z = 0; z < sizeof(zone_names) / sizeof(*zone_names); ++z) {
                    UDateFormat *reference = cal_native(patterns[p], locale, zone_names[z]);
                    struct gb_civil_calendar *c = cal_from_native(patterns[p], reference);
                    for (size_t n = 0; n < sizeof(starts) / sizeof(*starts); ++n)
                        cal_verify_span(c, reference, starts[n], starts[n] + 400 * CV_DAY);
                    gb_civil_calendar_destroy(&c);
                    udat_close(reference);
                }
            }
        }
        CHECK(U_SUCCESS(status));
        uenum_close(names);
    }

    {
        const char *patterns[] = {"Y", "w", "W", "F Y w W"};
        uint64_t start = cv_utc_ns(2023, 12, 29, 0, 0, 0);
        for (int32_t first = 1; first <= 7; ++first) {
            for (int32_t minimum = 1; minimum <= 7; ++minimum) {
                for (size_t p = 0; p < sizeof(patterns) / sizeof(*patterns); ++p) {
                    UDateFormat *reference = cal_native(patterns[p], "en", "UTC");
                    UErrorCode status = U_ZERO_ERROR;
                    UCalendar *source = ucal_clone(udat_getCalendar(reference), &status);
                    CHECK(U_SUCCESS(status));
                    ucal_setAttribute(source, UCAL_FIRST_DAY_OF_WEEK, first);
                    ucal_setAttribute(source, UCAL_MINIMAL_DAYS_IN_FIRST_WEEK, minimum);
                    udat_setCalendar(reference, source);
                    ucal_close(source);
                    struct gb_civil_calendar *c = cal_from_native(patterns[p], reference);
                    cal_verify_span(c, reference, start, start + 400 * CV_DAY);
                    gb_civil_calendar_destroy(&c);
                    udat_close(reference);
                }
            }
        }
    }

    {
        struct gb_civil_calendar *c = cal_create("G", "en", "UTC");
        struct gb_civil_calendar_span out = {.end = 99, .boundary = true};
        CHECK(gb_civil_calendar_advance(c, 1, &out, nullptr) == -EINVAL && out.end == 99);
        CHECK(!gb_civil_calendar_begin(c, 0, INT64_MAX, nullptr));
        CHECK(!gb_civil_calendar_advance(c, 0, &out, nullptr) && out.end == 99 && out.boundary);
        CHECK(!gb_civil_calendar_advance(c, 1, &out, nullptr) && out.end == 99);
        CHECK(gb_civil_calendar_begin(c, 2, 1, nullptr) == -EINVAL);
        CHECK(gb_civil_calendar_begin(c, 0, UINT64_MAX, nullptr) == -EINVAL);
        pthread_t thread;
        CHECK(!pthread_create(&thread, nullptr, cal_foreign, c) && !pthread_join(thread, nullptr));
        out = cal_finish(c, 1);
        CHECK(!out.boundary && out.end == INT64_MAX);
        CHECK(gb_civil_calendar_advance(c, 0, &out, nullptr) == 1 && out.end == INT64_MAX);
        CHECK(!gb_civil_calendar_begin(c, INT64_MAX, INT64_MAX, nullptr));
        out = cal_finish(c, 1);
        CHECK(!out.boundary && out.end == INT64_MAX);
        gb_civil_calendar_destroy(&c);

        c = cal_create("SSSSSSSSS", "en", "UTC");
        CHECK(!gb_civil_calendar_begin(c, INT64_MAX - 1, INT64_MAX, nullptr));
        out = cal_finish(c, 1);
        CHECK(out.boundary && out.end == INT64_MAX);
        CHECK(!gb_civil_calendar_begin(c, INT64_MAX, INT64_MAX, nullptr));
        out = cal_finish(c, 1);
        CHECK(!out.boundary && out.end == INT64_MAX);
        gb_civil_calendar_destroy(&c);

        c = cal_create("'unchanged'", "en", "America/New_York");
        CHECK(!gb_civil_calendar_begin(c, 0, INT64_MAX, nullptr));
        CHECK(gb_civil_calendar_advance(c, 0, &out, nullptr) == 1 && !out.boundary &&
              out.end == INT64_MAX);
        gb_civil_calendar_destroy(&c);

        c = cal_create("z v", "en", "America/New_York");
        CHECK(gb_civil_calendar_zone_dependencies(c) ==
              (GB_CIVIL_ZONE_SPECIFIC | GB_CIVIL_ZONE_GENERIC));
        gb_civil_calendar_destroy(&c);

        c = cal_create("'z v' XXX", "en", "America/New_York");
        CHECK(!gb_civil_calendar_zone_dependencies(c));
        gb_civil_calendar_destroy(&c);
    }
}

/* ========================================================================== *
 * 6. Zone data & Zone names (civil_zone_data_test + civil_zone_names_test)   *
 * ========================================================================== */

static struct gb_civil_zone_data *zd_create(const char *zone, const char *locale, bool generic)
{
    struct gb_civil_zone_data *d = nullptr;
    struct gb_civil_zone_data_error error;
    CHECK(!gb_civil_zone_data_create(&d, cv_bytes(zone), locale, generic, 1 << 20, &error) && d);
    return d;
}

static struct gb_civil_zone_slice zd_at(const struct gb_civil_zone_data *d, uint64_t instant)
{
    struct gb_civil_zone_slice out;
    CHECK(!gb_civil_zone_data_lookup(d, instant, &out));
    return out;
}

static void zd_id(const struct gb_civil_zone_data *d, uint32_t ref, const char *expected)
{
    struct gb_civil_zone_reference value;
    CHECK(!gb_civil_zone_data_reference(d, ref, &value));
    UErrorCode status = U_ZERO_ERROR;
    char text[256];
    int32_t length;
    u_strToUTF8(text, sizeof(text), &length, value.id, (int32_t)value.length, &status);
    CHECK(U_SUCCESS(status) && (size_t)length == strlen(expected) && !strcmp(text, expected));
}

static int64_t zd_parse(const UChar *s, int32_t length)
{
    char text[32];
    CHECK(length == 10 || length == 16);
    for (int32_t i = 0; i < length; ++i) {
        CHECK(s[i] < 128);
        text[i] = (char)s[i];
    }
    text[length] = 0;
    struct tm tm = {};
    char *end = strptime(text, length == 10 ? "%Y-%m-%d" : "%Y-%m-%d %H:%M", &tm);
    CHECK(end && !*end);
    return (int64_t)timegm(&tm) * 1000;
}

static uint64_t zd_clip(int64_t milliseconds)
{
    if (milliseconds <= 0)
        return 0;
    return (uint64_t)milliseconds > INT64_MAX / 1'000'000 ? CV_DOMAIN_END
                                                          : (uint64_t)milliseconds * 1'000'000;
}

static void run_civil_zone_data(void)
{
    struct gb_civil_zone_data *d = zd_create("America/Cancun", "en_US", true);
    CHECK(!strcmp(gb_civil_zone_data_region(d), "US") && gb_civil_zone_data_references(d) == 3 &&
          gb_civil_zone_data_slices(d) == 6);
    zd_id(d, 0, "America/Cancun");
    uint64_t ends[] = {378201600'000'000'000, 410504400'000'000'000,  877849200'000'000'000,
                       902037600'000'000'000, 1422777600'000'000'000, CV_DOMAIN_END};
    uint64_t start = 0;
    for (uint32_t i = 0; i < 6; ++i) {
        struct gb_civil_zone_slice s = zd_at(d, start), last = zd_at(d, ends[i] - 1);
        CHECK(s.metazone && s.origin == i && s.end == ends[i] && s.reference == last.reference &&
              s.origin == last.origin && s.end == last.end);
        zd_id(d, s.reference, i % 2 ? "America/New_York" : "America/Chicago");
        start = s.end;
    }
    struct gb_civil_zone_slice held = {.end = 42};
    CHECK(gb_civil_zone_data_lookup(d, CV_DOMAIN_END, &held) == -EINVAL && held.end == 42);
    struct gb_civil_zone_data *same = d;
    CHECK(gb_civil_zone_data_create(&same, cv_bytes("UTC"), "en", true, 1 << 20, nullptr) ==
              -EINVAL &&
          same == d);
    gb_civil_zone_data_destroy(&d);

    d = zd_create("US/Eastern", "en_US@rg=gbzzzz", true);
    zd_id(d, 0, "America/New_York");
    CHECK(!strcmp(gb_civil_zone_data_region(d), "US"));
    gb_civil_zone_data_destroy(&d);

    d = zd_create("America/New_York", "en_CA", true);
    zd_id(d, zd_at(d, 0).reference, "America/Toronto");
    gb_civil_zone_data_destroy(&d);

    d = zd_create("America/New_York", "en", true);
    CHECK(!strcmp(gb_civil_zone_data_region(d), "US"));
    gb_civil_zone_data_destroy(&d);

    d = zd_create("GMT+03:45", "", true);
    struct gb_civil_zone_slice gap = zd_at(d, 0);
    CHECK(!gap.metazone && !gap.reference && gap.origin == UINT32_MAX && gap.end == CV_DOMAIN_END &&
          !gb_civil_zone_data_slices(d));
    struct gb_civil_zone_reference own;
    CHECK(!gb_civil_zone_data_reference(d, 0, &own) && own.final_millis == INT64_MAX);
    gb_civil_zone_data_destroy(&d);

    d = zd_create("America/Cancun", "en_US", false);
    CHECK(gb_civil_zone_data_references(d) == 1 && gb_civil_zone_data_slices(d) == 6 &&
          !*gb_civil_zone_data_region(d));
    gb_civil_zone_data_destroy(&d);

    UErrorCode status = U_ZERO_ERROR;
    UResourceBundle *root = ures_openDirect(nullptr, "metaZones", &status);
    UResourceBundle *info = ures_getByKey(root, "metazoneInfo", nullptr, &status);
    CHECK(U_SUCCESS(status));
    for (int32_t i = 0; i < ures_getSize(info); ++i) {
        UResourceBundle *zone = ures_getByIndex(info, i, nullptr, &status);
        CHECK(U_SUCCESS(status));
        char *name = strdup(ures_getKey(zone));
        CHECK(name);
        for (char *p = name; *p; ++p)
            if (*p == ':')
                *p = '/';
        d = zd_create(name, "en_US", true);
        uint64_t covered = 0;
        for (int32_t j = 0; j < ures_getSize(zone); ++j) {
            UResourceBundle *entry = ures_getByIndex(zone, j, nullptr, &status);
            CHECK(U_SUCCESS(status));
            int32_t size = ures_getSize(entry), n;
            int64_t from = 0, to = INT64_C(253402300740000);
            if (size == 3) {
                const UChar *value = ures_getStringByIndex(entry, 1, &n, &status);
                CHECK(U_SUCCESS(status));
                from = zd_parse(value, n);
                value = ures_getStringByIndex(entry, 2, &n, &status);
                CHECK(U_SUCCESS(status));
                to = zd_parse(value, n);
            }
            uint64_t s_ns = zd_clip(from), e_ns = zd_clip(to);
            if (s_ns > covered) {
                struct gb_civil_zone_slice empty = zd_at(d, covered);
                CHECK(!empty.metazone && empty.origin == UINT32_MAX && empty.end == s_ns);
            }
            if (s_ns < e_ns) {
                struct gb_civil_zone_slice first = zd_at(d, s_ns), last = zd_at(d, e_ns - 1);
                CHECK(first.metazone && first.origin == (uint32_t)j && first.end == e_ns &&
                      first.reference == last.reference && last.origin == first.origin &&
                      last.end == e_ns && first.reference < gb_civil_zone_data_references(d));
                covered = e_ns;
            }
            ures_close(entry);
        }
        if (covered < CV_DOMAIN_END) {
            struct gb_civil_zone_slice tail = zd_at(d, covered);
            CHECK(!tail.metazone && tail.end == CV_DOMAIN_END && tail.origin == UINT32_MAX);
        }
        for (uint32_t ref = 0; ref < gb_civil_zone_data_references(d); ++ref) {
            struct gb_civil_zone_reference value;
            CHECK(!gb_civil_zone_data_reference(d, ref, &value) && value.id && value.length);
            if (value.final_millis != INT64_MAX)
                CHECK(value.final_millis % 86'400'000 == 0);
        }
        free(name);
        gb_civil_zone_data_destroy(&d);
        ures_close(zone);
    }
    ures_close(info);
    ures_close(root);

    const char *invalid[] = {"Etc/Unknown", "no/such/zone", "", "GMT+90:00", "\xff"};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        d = nullptr;
        CHECK(gb_civil_zone_data_create(&d, cv_bytes(invalid[i]), "en", true, 1 << 20, nullptr) <
                  0 &&
              !d);
    }
    d = nullptr;
    CHECK(gb_civil_zone_data_create(&d, cv_bytes("UTC"), "en", true, 1, nullptr) == -ENOSPC && !d);

    UEnumeration *zones =
        ucal_openTimeZoneIDEnumeration(UCAL_ZONE_TYPE_CANONICAL, nullptr, nullptr, &status);
    CHECK(zones && U_SUCCESS(status));
    const char *zname;
    while ((zname = uenum_next(zones, nullptr, &status))) {
        d = zd_create(zname, "en_US", false);
        struct gb_civil_zone_reference ref;
        CHECK(!gb_civil_zone_data_reference(d, 0, &ref));
        if (ref.final_millis != INT64_MAX) {
            UCalendar *c = ucal_open(ref.id, (int32_t)ref.length, "", UCAL_GREGORIAN, &status);
            CHECK(c && U_SUCCESS(status));
            int32_t raw[2], dst[2];
            for (unsigned side = 0; side < 2; ++side) {
                ucal_setMillis(c, (UDate)(ref.final_millis - 1 + side), &status);
                raw[side] = ucal_get(c, UCAL_ZONE_OFFSET, &status);
                dst[side] = ucal_get(c, UCAL_DST_OFFSET, &status);
                CHECK(U_SUCCESS(status));
            }
            if (raw[0] != raw[1] || dst[0] != dst[1]) {
                ucal_setMillis(c, (UDate)(ref.final_millis - 1), &status);
                UDate next;
                CHECK(ucal_getTimeZoneTransitionDate(c, UCAL_TZ_TRANSITION_NEXT, &next, &status) &&
                      U_SUCCESS(status) && next == (UDate)ref.final_millis);
            }
            ucal_close(c);
        }
        gb_civil_zone_data_destroy(&d);
    }
    CHECK(U_SUCCESS(status));
    uenum_close(zones);
}

static struct gb_civil_zone_names *zn_create(const char *zone, const char *locale, bool generic)
{
    struct gb_civil_zone_names *n = nullptr;
    struct gb_civil_zone_data_error error;
    CHECK(!gb_civil_zone_names_create(&n, cv_bytes(zone), locale, generic, 1 << 20, &error) && n);
    return n;
}

static struct gb_civil_zone_span zn_finish(struct gb_civil_zone_names *n)
{
    struct gb_civil_zone_span result = {.end = UINT64_MAX, .boundary = true};
    unsigned steps = 0;
    for (;;) {
        int r = gb_civil_zone_names_advance(n, 1, &result, nullptr);
        CHECK(r >= 0 && ++steps < 10000);
        if (r)
            return result;
        CHECK(result.end == UINT64_MAX && result.boundary);
    }
}

static UCalendar *zn_calendar(const char *zone)
{
    UChar id[256];
    int32_t length;
    UErrorCode status = U_ZERO_ERROR;
    u_strFromUTF8(id, 256, &length, zone, -1, &status);
    UCalendar *out = ucal_open(id, length, "", UCAL_GREGORIAN, &status);
    CHECK(U_SUCCESS(status) && out);
    return out;
}

static int64_t zn_transition(UCalendar *c, uint64_t at, UTimeZoneTransitionType direction)
{
    UErrorCode status = U_ZERO_ERROR;
    ucal_setMillis(c, (UDate)(at / 1'000'000), &status);
    UDate next;
    CHECK(ucal_getTimeZoneTransitionDate(c, direction, &next, &status) && U_SUCCESS(status) &&
          next == (UDate)(int64_t)next);
    return (int64_t)next;
}

static UDateFormat *zn_format(UCalendar *c, const char *locale, bool generic)
{
    static const UChar all[] = u"z zzzz v vvvv", specific[] = u"z zzzz";
    UErrorCode status = U_ZERO_ERROR;
    UDateFormat *out = udat_open(UDAT_PATTERN, UDAT_PATTERN, locale, nullptr, 0,
                                 generic ? all : specific, generic ? 13 : 6, &status);
    CHECK(U_SUCCESS(status) && out);
    udat_setCalendar(out, c);
    return out;
}

static int32_t zn_render(UDateFormat *f, UCalendar *c, uint64_t at, UChar out[static 1024])
{
    UErrorCode status = U_ZERO_ERROR;
    ucal_setMillis(c, (UDate)(at / 1'000'000), &status);
    int32_t count = udat_formatCalendarForFields(f, c, out, 1024, nullptr, &status);
    CHECK(U_SUCCESS(status) && count >= 0 && count < 1024);
    return count;
}

static bool zn_same(UDateFormat *f, UCalendar *c, uint64_t at, const UChar *base, int32_t length)
{
    UChar current[1024];
    int32_t count = zn_render(f, c, at, current);
    return count == length && !memcmp(current, base, (size_t)length * sizeof(*current));
}

static void *zn_foreign(void *opaque)
{
    struct gb_civil_zone_names *n = opaque;
    struct gb_civil_zone_span out = {.end = 42};
    CHECK(gb_civil_zone_names_begin(n, 0, INT64_MAX, nullptr) == -EXDEV);
    CHECK(gb_civil_zone_names_advance(n, 1, &out, nullptr) == -EXDEV && out.end == 42);
    return nullptr;
}

static void run_civil_zone_names(void)
{
    const struct {
        const char *zone;
        uint64_t start;
        UTimeZoneTransitionType direction;
    } dst_cases[] = {
        {"Asia/Tehran", cv_utc_ns(2022, 10, 1, 0, 0, 0), UCAL_TZ_TRANSITION_PREVIOUS_INCLUSIVE},
        {"Africa/Cairo", cv_utc_ns(2022, 10, 1, 0, 0, 0), UCAL_TZ_TRANSITION_NEXT}};
    for (unsigned i = 0; i < 2; ++i) {
        UCalendar *c = zn_calendar(dst_cases[i].zone);
        UDateFormat *f = zn_format(c, "en_US", true);
        int64_t event = zn_transition(c, dst_cases[i].start, dst_cases[i].direction);
        int64_t boundary_ms =
            i ? event - INT64_C(184) * 86'400'000 + 1 : event + INT64_C(184) * 86'400'000;
        CHECK(boundary_ms > 0);
        uint64_t boundary = (uint64_t)boundary_ms * 1'000'000;
        struct gb_civil_zone_names *n = zn_create(dst_cases[i].zone, "en_US", true);
        CHECK(!gb_civil_zone_names_begin(n, boundary - 1, boundary, nullptr));
        struct gb_civil_zone_span result = zn_finish(n);
        CHECK(result.boundary && result.end == boundary);
        UChar original[1024];
        int32_t length = zn_render(f, c, boundary - 1, original);
        CHECK(!zn_same(f, c, boundary, original, length));
        gb_civil_zone_names_destroy(&n);
        udat_close(f);
        ucal_close(c);
    }

    {
        const char *zone = "America/Denver";
        UCalendar *own = zn_calendar(zone), *golden = zn_calendar("America/Edmonton");
        uint64_t start = cv_utc_ns(1974, 2, 1, 0, 0, 0);
        int64_t event = zn_transition(golden, start, UCAL_TZ_TRANSITION_NEXT);
        UErrorCode status = U_ZERO_ERROR;
        ucal_setMillis(own, (UDate)(start / 1'000'000), &status);
        int64_t own_offset = (int64_t)ucal_get(own, UCAL_ZONE_OFFSET, &status) +
                             ucal_get(own, UCAL_DST_OFFSET, &status);
        ucal_setMillis(golden, (UDate)(event - 1), &status);
        int64_t before = (int64_t)ucal_get(golden, UCAL_ZONE_OFFSET, &status) +
                         ucal_get(golden, UCAL_DST_OFFSET, &status);
        ucal_setMillis(golden, (UDate)event, &status);
        int64_t after = (int64_t)ucal_get(golden, UCAL_ZONE_OFFSET, &status) +
                        ucal_get(golden, UCAL_DST_OFFSET, &status);
        CHECK(U_SUCCESS(status) && before != after);
        uint64_t first = (uint64_t)(event + before - own_offset) * 1'000'000,
                 second = (uint64_t)(event + after - own_offset) * 1'000'000;
        if (first > second) {
            uint64_t tmp = first;
            first = second;
            second = tmp;
        }
        struct gb_civil_zone_names *n = zn_create(zone, "en_CA", true);
        CHECK(!gb_civil_zone_names_begin(n, first - 1, second, nullptr));
        struct gb_civil_zone_span span = zn_finish(n);
        CHECK(span.boundary && span.end == first);
        CHECK(!gb_civil_zone_names_begin(n, first, second, nullptr));
        span = zn_finish(n);
        CHECK(span.boundary && span.end == second);
        UDateFormat *f = zn_format(own, "en_CA", true);
        UChar text[1024];
        int32_t length = zn_render(f, own, first - 1, text);
        CHECK(!zn_same(f, own, second, text, length));
        gb_civil_zone_names_destroy(&n);
        udat_close(f);
        ucal_close(own);
        ucal_close(golden);
    }

    {
        const char *zones[] = {"America/Denver", "America/Indiana/Knox", "Europe/Simferopol",
                               "Africa/Cairo",   "Pacific/Apia",         "Asia/Tehran"};
        const char *locales[] = {"en_US", "en_CA", "fr_FR"};
        const uint64_t starts[] = {cv_utc_ns(1974, 1, 1, 0, 0, 0), cv_utc_ns(2022, 10, 1, 0, 0, 0)};
        for (unsigned z = 0; z < sizeof(zones) / sizeof(*zones); ++z) {
            for (unsigned l = 0; l < sizeof(locales) / sizeof(*locales); ++l) {
                for (unsigned t = 0; t < sizeof(starts) / sizeof(*starts); ++t) {
                    struct gb_civil_zone_names *n = zn_create(zones[z], locales[l], true);
                    UCalendar *c = zn_calendar(zones[z]);
                    UDateFormat *f = zn_format(c, locales[l], true);
                    uint64_t now = starts[t], limit = now + 400 * CV_DAY;
                    while (now < limit) {
                        CHECK(!gb_civil_zone_names_begin(n, now, limit, nullptr));
                        struct gb_civil_zone_span span = zn_finish(n);
                        CHECK(span.end > now && span.end <= limit &&
                              (span.boundary || span.end == limit));
                        UChar text[1024];
                        int32_t length = zn_render(f, c, now, text);
                        for (uint64_t at = now + 3600 * CV_SECOND; at < span.end;
                             at += 3600 * CV_SECOND)
                            CHECK(zn_same(f, c, at, text, length));
                        CHECK(zn_same(f, c, span.end - 1, text, length));
                        if (!span.boundary)
                            CHECK(zn_same(f, c, span.end, text, length));
                        now = span.end;
                    }
                    gb_civil_zone_names_destroy(&n);
                    udat_close(f);
                    ucal_close(c);
                }
            }
        }
    }

    {
        UErrorCode status = U_ZERO_ERROR;
        UResourceBundle *root = ures_openDirect(nullptr, "metaZones", &status);
        UResourceBundle *info = ures_getByKey(root, "metazoneInfo", nullptr, &status);
        CHECK(U_SUCCESS(status));
        for (int32_t i = 0; i < ures_getSize(info); ++i) {
            UResourceBundle *zone = ures_getByIndex(info, i, nullptr, &status);
            CHECK(U_SUCCESS(status));
            char *name = strdup(ures_getKey(zone));
            CHECK(name);
            for (char *p = name; *p; ++p)
                if (*p == ':')
                    *p = '/';
            struct gb_civil_zone_data *data = zd_create(name, "en_US", true);
            struct gb_civil_zone_names *n = zn_create(name, "en_US", true);
            uint64_t at = 0;
            for (;;) {
                struct gb_civil_zone_slice slice;
                CHECK(!gb_civil_zone_data_lookup(data, at, &slice));
                if (slice.end > INT64_MAX)
                    break;
                CHECK(!gb_civil_zone_names_begin(n, slice.end - 1, slice.end, nullptr));
                struct gb_civil_zone_span span = zn_finish(n);
                CHECK(span.boundary && span.end == slice.end);
                at = slice.end;
            }
            gb_civil_zone_names_destroy(&n);
            gb_civil_zone_data_destroy(&data);
            free(name);
            ures_close(zone);
        }
        ures_close(info);
        ures_close(root);
    }

    {
        struct gb_civil_zone_names *n = zn_create("America/Denver", "en_CA", true);
        struct gb_civil_zone_span out = {.end = 42};
        CHECK(gb_civil_zone_names_advance(n, 1, &out, nullptr) == -EINVAL && out.end == 42);
        CHECK(!gb_civil_zone_names_begin(n, cv_utc_ns(1974, 2, 1, 0, 0, 0), INT64_MAX, nullptr));
        CHECK(!gb_civil_zone_names_advance(n, 0, &out, nullptr) && out.end == 42);
        CHECK(gb_civil_zone_names_begin(n, 2, 1, nullptr) == -EINVAL);
        pthread_t thread;
        CHECK(!pthread_create(&thread, nullptr, zn_foreign, n) && !pthread_join(thread, nullptr));
        out = zn_finish(n);
        CHECK(out.boundary);
        CHECK(gb_civil_zone_names_advance(n, 0, &out, nullptr) == 1);
        CHECK(!gb_civil_zone_names_begin(n, INT64_MAX, INT64_MAX, nullptr));
        out = zn_finish(n);
        CHECK(!out.boundary && out.end == INT64_MAX);
        gb_civil_zone_names_destroy(&n);

        n = zn_create("GMT+03:45", "en", true);
        CHECK(!gb_civil_zone_names_begin(n, 0, INT64_MAX, nullptr));
        out = zn_finish(n);
        CHECK(!out.boundary && out.end == INT64_MAX);
        gb_civil_zone_names_destroy(&n);
    }
}

/* ========================================================================== *
 * 7. Schedule composition (civil_schedule_test)                              *
 * ========================================================================== */

static struct gb_civil_schedule *sch_create(const char *pattern, const char *locale,
                                            const char *zone, uint32_t output_limit)
{
    struct gb_civil_schedule_options options = {
        {cv_bytes(pattern), cv_bytes(locale), cv_bytes(zone), 1 << 22, output_limit}, 1 << 20};
    struct gb_civil_schedule *s = nullptr;
    struct gb_civil_schedule_error error;
    CHECK(!gb_civil_schedule_create(&s, &options, &error) && s);
    return s;
}

static struct gb_civil_result sch_begin(struct gb_civil_schedule *s, uint64_t instant,
                                        uint64_t limit)
{
    struct gb_civil_result out;
    struct gb_civil_schedule_error error;
    CHECK(!gb_civil_schedule_begin(s, instant, limit, &out, &error) && out.revision &&
          out.instant.seconds == (int64_t)(instant / CV_SECOND) &&
          out.instant.nanoseconds == instant % CV_SECOND);
    return out;
}

static struct gb_civil_deadline sch_finish(struct gb_civil_schedule *s,
                                           struct gb_civil_result baseline, uint32_t budget)
{
    uint8_t saved[8192];
    CHECK(baseline.text.length <= sizeof(saved));
    if (baseline.text.length)
        memcpy(saved, baseline.text.data, baseline.text.length);
    struct gb_civil_deadline out = {.at = 42, .revision = 99, .change = true};
    unsigned turns = 0;
    for (;;) {
        struct gb_civil_schedule_error error;
        int r = gb_civil_schedule_advance(s, budget, &out, &error);
        CHECK(r >= 0 && ++turns < 150000 &&
              (!baseline.text.length || !memcmp(saved, baseline.text.data, baseline.text.length)));
        if (r) {
            CHECK(out.revision == baseline.revision);
            return out;
        }
        CHECK(out.at == 42 && out.revision == 99 && out.change);
    }
}

static void sch_expect(const char *pattern, const char *locale, const char *zone, uint64_t start,
                       uint64_t expected, const char *text)
{
    struct gb_civil_schedule *s = sch_create(pattern, locale, zone, 8192);
    struct gb_civil_result current = sch_begin(s, start, INT64_MAX);
    fmt_equal(current, text);
    struct gb_civil_deadline next = sch_finish(s, current, 1);
    CHECK(next.change && next.at == expected);
    gb_civil_schedule_destroy(&s);
}

static void *sch_foreign(void *opaque)
{
    struct gb_civil_schedule *s = opaque;
    struct gb_civil_result result;
    struct gb_civil_deadline next = {.at = 42};
    CHECK(gb_civil_schedule_begin(s, 0, INT64_MAX, &result, nullptr) == -EXDEV);
    CHECK(gb_civil_schedule_advance(s, 1, &next, nullptr) == -EXDEV && next.at == 42);
    return nullptr;
}

static void run_civil_schedule(void)
{
    sch_expect("HH:mm:ss", "en-US", "America/New_York", 1710053999'999'999'999,
               1710054000'000'000'000, "01:59:59");
    sch_expect("HH", "en-US", "America/New_York", cv_utc_ns(2024, 11, 3, 5, 15, 0),
               cv_utc_ns(2024, 11, 3, 7, 0, 0), "01");
    sch_expect("EEEEE", "en-US", "UTC", cv_utc_ns(2024, 5, 4, 12, 0, 0),
               cv_utc_ns(2024, 5, 6, 0, 0, 0), "S");
    sch_expect("MMMMM", "en-US", "UTC", cv_utc_ns(2024, 6, 1, 0, 0, 0),
               cv_utc_ns(2024, 8, 1, 0, 0, 0), "J");
    sch_expect("a", "en-US", "UTC", cv_utc_ns(2024, 6, 1, 13, 0, 0), cv_utc_ns(2024, 6, 2, 0, 0, 0),
               "PM");
    sch_expect("B", "en-US", "UTC", cv_utc_ns(2024, 6, 1, 13, 30, 0),
               cv_utc_ns(2024, 6, 1, 18, 0, 0), "in the afternoon");
    sch_expect("S", "en-US", "UTC", 123'456'789, 200'000'000, "1");
    sch_expect("SSSSSSSSS", "ar-EG", "UTC", 123'456'789, 123'456'790, "١٢٣٤٥٦٧٨٩");
    sch_expect("SSSSSSSSS", "en-US", "UTC", INT64_MAX - 1, INT64_MAX, "854775806");

    const char *pictures[] = {"'constant'", "", "V VV VVV", "G", "vvvv", "VVVV"};
    const char *zones[] = {"America/New_York", "UTC",      "America/New_York", "America/New_York",
                           "America/Phoenix",  "GMT+03:45"};
    for (unsigned i = 0; i < sizeof(pictures) / sizeof(*pictures); ++i) {
        struct gb_civil_schedule *s = sch_create(pictures[i], "en-US", zones[i], 8192);
        struct gb_civil_result value = sch_begin(s, cv_utc_ns(2024, 1, 1, 0, 0, 0), INT64_MAX);
        struct gb_civil_deadline next = sch_finish(s, value, 7);
        CHECK(!next.change && next.at == INT64_MAX);
        struct gb_civil_result later = sch_begin(s, INT64_MAX, INT64_MAX);
        next = sch_finish(s, later, 1);
        CHECK(!next.change && next.at == INT64_MAX && later.revision == value.revision + 1);
        gb_civil_schedule_destroy(&s);
    }

    {
        struct gb_civil_schedule *s = sch_create("vvvv", "en-CA", "America/Denver", 8192);
        struct gb_civil_result baseline = sch_begin(s, cv_utc_ns(1974, 5, 1, 0, 0, 0), INT64_MAX);
        (void)sch_finish(s, baseline, 1);
        baseline = sch_begin(s, cv_utc_ns(1974, 2, 1, 0, 0, 0), INT64_MAX);
        struct gb_civil_deadline next = sch_finish(s, baseline, 1);
        CHECK(next.change && next.at == cv_utc_ns(1974, 4, 28, 9, 0, 0));
        gb_civil_schedule_destroy(&s);

        s = sch_create("HH:mm vvvv", "en-CA", "America/Denver", 8192);
        uint64_t start = cv_utc_ns(1974, 2, 1, 0, 0, 0);
        for (unsigned i = 0; i < 120; ++i) {
            baseline = sch_begin(s, start + i * 60 * CV_SECOND, INT64_MAX);
            next = sch_finish(s, baseline, 1);
            CHECK(next.change && next.at == start + (i + 1) * 60 * CV_SECOND);
        }
        gb_civil_schedule_destroy(&s);
    }

    {
        struct gb_civil_schedule *s = sch_create("HH:mm", "en-US", "UTC", 8192);
        uint64_t start = cv_utc_ns(2024, 1, 1, 0, 0, 1), minute = cv_utc_ns(2024, 1, 1, 0, 1, 0);
        struct gb_civil_result current = sch_begin(s, start, minute - 1);
        struct gb_civil_deadline next = sch_finish(s, current, 1);
        CHECK(!next.change && next.at == minute - 1);
        current = sch_begin(s, start, minute);
        next = sch_finish(s, current, 1);
        CHECK(next.change && next.at == minute);
        current = sch_begin(s, start, start);
        next = sch_finish(s, current, 0);
        CHECK(!next.change && next.at == start);
        gb_civil_schedule_destroy(&s);
    }

    {
        struct gb_civil_schedule *s = sch_create("MMMM", "en-US", "UTC", 5);
        struct gb_civil_result current = sch_begin(s, cv_utc_ns(2024, 7, 1, 0, 0, 0), INT64_MAX);
        fmt_equal(current, "July");
        struct gb_civil_deadline out = {.at = 42};
        struct gb_civil_schedule_error error;
        int r;
        do {
            r = gb_civil_schedule_advance(s, 1, &out, &error);
        } while (!r);
        CHECK(r == -EMSGSIZE && error.at == cv_utc_ns(2024, 8, 1, 0, 0, 0) &&
              error.stage == GB_CIVIL_SCHEDULE_FORMAT && out.at == 42 &&
              !memcmp(current.text.data, "July", 4));
        struct gb_civil_result rejected = {.revision = 99};
        CHECK(gb_civil_schedule_begin(s, error.at, INT64_MAX, &rejected, &error) == -EMSGSIZE &&
              rejected.revision == 99 && !memcmp(current.text.data, "July", 4));
        CHECK(gb_civil_schedule_advance(s, 1, &out, &error) == -EMSGSIZE && out.at == 42);
        gb_civil_schedule_destroy(&s);
    }

    {
        struct gb_civil_schedule *s = sch_create("HH:mm", "en-US", "UTC", 8192);
        struct gb_civil_deadline next = {.at = 42};
        CHECK(gb_civil_schedule_advance(s, 1, &next, nullptr) == -EINVAL && next.at == 42);
        struct gb_civil_result current = sch_begin(s, 0, INT64_MAX);
        pthread_t thread;
        CHECK(!pthread_create(&thread, nullptr, sch_foreign, s) && !pthread_join(thread, nullptr));
        CHECK(gb_civil_schedule_begin(s, 2, 1, &current, nullptr) == -EINVAL);
        next = sch_finish(s, current, 1);
        CHECK(next.change && next.at == 60 * CV_SECOND);
        CHECK(gb_civil_schedule_advance(s, 0, &next, nullptr) == 1);
        gb_civil_schedule_destroy(&s);
    }
}

int main(void)
{
    struct rlimit before, after;
    CHECK(!getrlimit(RLIMIT_AS, &before));
    /* Forked fresh-process domain & client verification before touching ICU in parent */
    verify_domain_in_forked_child();
    verify_client_in_forked_child();
    CHECK(!getrlimit(RLIMIT_AS, &after) && before.rlim_cur == after.rlim_cur &&
          before.rlim_max == after.rlim_max);

    run_civil_wire();
    run_civil_pattern();
    run_civil_format();
    run_civil_calendar();
    run_civil_zone_data();
    run_civil_zone_names();
    run_civil_schedule();

    puts("civil suite: domain RLIMIT_AS/ICU cleanup, client registry/revisions, wire protocol, "
         "pattern grammar, ICU format/calendar/zone-data/zone-names oracles, month grids and "
         "schedule boundaries passed");
    return 0;
}
