#include "broker/module.h"
#include "broker/pacing.h"
#include "broker/provider_internal.h"
#include "config/export.h"
#include "config/image.h"
#include "config/kdl.h"
#include "config/prepared.h"
#include "model/image.h"
#include "module/model_writer.h"
#include "protocol/configuration.h"
#include "protocol/error.h"
#include "protocol/provider.h"
#include "reactor/dispatch.h"
#include "scene/view.h"
#include "support.h"
#include "worker/supervisor.h"
#include "worker/wire.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

extern void *__real_malloc(size_t bytes);
extern void *__real_calloc(size_t count, size_t size);

static thread_local bool pb_tx_malloc_fault;
static thread_local unsigned pb_alloc_count, pb_fail_alloc;
static thread_local bool pb_deny_calloc;

void *__wrap_malloc(size_t bytes);
void *__wrap_malloc(size_t bytes)
{
    if (pb_tx_malloc_fault && ++pb_alloc_count == pb_fail_alloc)
        return nullptr;
    return __real_malloc(bytes);
}

void *__wrap_calloc(size_t count, size_t size);
void *__wrap_calloc(size_t count, size_t size)
{
    if (pb_deny_calloc)
        return nullptr;
    return __real_calloc(count, size);
}

static unsigned pb_descriptors(void)
{
    DIR *d = opendir("/proc/self/fd");
    CHECK(d);
    unsigned count = 0;
    while (readdir(d))
        ++count;
    CHECK(closedir(d) == 0);
    return count;
}

/* ==========================================================================
 * 1. provider_order_test
 * ========================================================================== */

static struct gb_bytes *pord_oracle_names;

static int pord_oracle_order(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    struct gb_bytes left = pord_oracle_names[x], right = pord_oracle_names[y];
    uint32_t n = left.length < right.length ? left.length : right.length;
    int order = n ? memcmp(left.data, right.data, n) : 0;
    if (!order)
        order = (left.length > right.length) - (left.length < right.length);
    return order ? order : (x > y) - (x < y);
}

static uint32_t pord_oracle_lcp(struct gb_bytes a, struct gb_bytes b)
{
    uint32_t n = 0;
    while (n < a.length && n < b.length && a.data[n] == b.data[n])
        ++n;
    return n;
}

static uint32_t pord_random_word(uint32_t *state)
{
    *state ^= *state << 13;
    *state ^= *state >> 17;
    *state ^= *state << 5;
    return *state;
}

static void pord_scenario(uint32_t count, uint32_t prefix, uint32_t credit, uint32_t seed)
{
    struct gb_provider p = {};
    struct transaction *t = &p.transaction;
    t->models = count;
    t->width = 1;
    t->phase = count > 1 ? TX_SORT : TX_MATCH;
    p.record_capacity = p.update_capacity = p.sort_capacity = count;
    p.records = calloc(count ? count : 1, sizeof(*p.records));
    p.sort = calloc(count ? count : 1, 3 * sizeof(*p.sort));
    p.updates = calloc(count ? count : 1, sizeof(*p.updates));
    pord_oracle_names = calloc(count ? count : 1, sizeof(*pord_oracle_names));
    uint32_t *expected = calloc(count ? count : 1, sizeof(*expected));
    size_t capacity = GB_PROVIDER_HEADER + (size_t)count * (GB_RECORD_HEADER + 4 + prefix + 40);
    uint8_t *source = calloc(1, capacity);
    CHECK(p.records && p.sort && p.updates && pord_oracle_names && expected && source);
    t->bytes = source;
    uint32_t position = GB_PROVIDER_HEADER;
    uint64_t name_bytes = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t suffix = pord_random_word(&seed) % 17, length = prefix + suffix;
        p.updates[i].record_offset = position;
        p.records[i] = expected[i] = i;
        uint8_t *body =
            gb_provider__record_write(source + position, GB_COMMAND_MODEL, 0, 4 + length);
        gb_put_u32(body, length);
        memset(body + 4, 'p', prefix);
        for (uint32_t j = 0; j < suffix; ++j)
            body[4 + prefix + j] = (uint8_t)pord_random_word(&seed);
        if (i % 5 == 4) {
            struct gb_bytes previous = pord_oracle_names[i - 1];
            length = previous.length;
            gb_put_u32(body, length);
            gb_put_u32(source + position, GB_RECORD_HEADER + 4 + length);
            memcpy(body + 4, previous.data, length);
        }
        pord_oracle_names[i] = (struct gb_bytes){body + 4, length};
        name_bytes += length;
        position += GB_RECORD_HEADER + 4 + length;
    }
    t->length = position;
    qsort(expected, count, sizeof(*expected), pord_oracle_order);
    uint64_t compared = 0, turns = 0;
    if (count > 1)
        gb_provider__merge_begin(t);
    while (t->phase == TX_SORT) {
        uint32_t available = credit;
        (void)gb_provider__merge_step(&p, &available);
        CHECK(available <= credit);
        compared += credit - available;
        CHECK(++turns < 50'000'000);
    }
    CHECK(t->phase == TX_MATCH);
    uint32_t *actual = gb_provider__ordered_updates(&p), *lcps = gb_provider__ordered_lcps(&p);
    bool duplicate = false;
    for (uint32_t i = 0; i < count; ++i) {
        CHECK(actual[i] == expected[i]);
        if (count > 1) {
            uint32_t lcp = i ? pord_oracle_lcp(pord_oracle_names[expected[i - 1]],
                                               pord_oracle_names[expected[i]])
                             : 0;
            CHECK(lcps[i] == lcp);
            if (i && lcp == pord_oracle_names[expected[i - 1]].length &&
                lcp == pord_oracle_names[expected[i]].length)
                duplicate = true;
        }
    }
    CHECK(t->duplicate == duplicate);
    if (prefix >= 8192)
        CHECK(compared < 3 * name_bytes + (uint64_t)count * 2048);

    p.tables = calloc(count ? count : 1, sizeof(*p.tables));
    CHECK(p.tables);
    for (uint32_t i = 0; i < count; ++i) {
        struct gb_bytes name = pord_oracle_names[expected[i]];
        bool same = i && name.length == pord_oracle_names[expected[i - 1]].length &&
                    pord_oracle_lcp(name, pord_oracle_names[expected[i - 1]]) == name.length;
        if (!same && i % 3 == 1) {
            p.tables[p.table_count] =
                (struct table){(uint8_t *)name.data, name.length, p.table_count, nullptr};
            ++p.table_count;
        }
    }
    t->new_count = p.table_count;
    uint32_t new_names = 0;
    turns = 0;
    while (t->cursor < count) {
        uint32_t before = t->cursor, available = credit;
        CHECK(gb_provider__match_step(&p, &available) == 0 && available <= credit);
        if (t->cursor != before) {
            CHECK(t->cursor == before + 1);
            uint32_t index = expected[before], insertion = 0;
            struct gb_bytes name = pord_oracle_names[index];
            bool found = false;
            for (; insertion < p.table_count; ++insertion) {
                struct gb_bytes old = {p.tables[insertion].name, p.tables[insertion].name_length};
                uint32_t common = pord_oracle_lcp(old, name);
                int cmp = common == old.length || common == name.length
                              ? (old.length > name.length) - (old.length < name.length)
                              : (old.data[common] > name.data[common]) -
                                    (old.data[common] < name.data[common]);
                if (cmp >= 0) {
                    found = !cmp;
                    break;
                }
            }
            CHECK(p.updates[index].old_index == (found ? insertion : GB_PROVIDER_NONE));
            CHECK(p.updates[index].new_index == insertion + new_names);
            CHECK(p.updates[index].identity ==
                  (found ? p.tables[insertion].identity : p.table_count + new_names));
            if (!found)
                ++new_names;
        }
        CHECK(++turns < 50'000'000);
    }
    CHECK(t->new_count == p.table_count + new_names);
    free(p.tables);
    free(source);
    free(expected);
    free(pord_oracle_names);
    free(p.records);
    free(p.sort);
    free(p.updates);
}

static void run_provider_order(void)
{
    const uint32_t counts[] = {0, 1, 2, 3, 17, 63, 256, 1025};
    const uint32_t credits[] = {2, 3, 7, 127, 65536};
    for (unsigned i = 0; i < sizeof(counts) / sizeof(counts[0]); ++i)
        for (unsigned j = 0; j < sizeof(credits) / sizeof(credits[0]); ++j)
            pord_scenario(counts[i], 31, credits[j], 29 + i * 11 + j);
    for (uint32_t seed = 1; seed <= 512; ++seed)
        pord_scenario(1 + seed % 128, seed % 129, credits[seed % 5], seed);
    pord_scenario(97, 8193, 7, 177);
    pord_scenario(97, 131071, 65536, 271);
}

/* ==========================================================================
 * 2. preparer_test
 * ========================================================================== */

static struct gb_worker_notice prep_await(struct gb_reactor *r, struct gb_worker *w,
                                          enum gb_worker_notice_kind kind)
{
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(test_now() < end && gb_worker_progress(w) == 0);
        struct gb_worker_notice notice;
        int n = gb_worker_next(w, &notice);
        CHECK(n >= 0);
        if (n) {
            CHECK(notice.kind == kind && !notice.status);
            return notice;
        }
        struct gb_io_event events[32];
        size_t count;
        CHECK(gb_reactor_poll(r, events, 32, end, &count) == 0);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
}

static void run_preparer(const char *preparer_bin)
{
    unsigned before = pb_descriptors();
    struct gb_reactor *r;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&r, &config, &diagnostic) == 0);
    struct gb_preparer_limits limits = {1024 * 1024, 1024 * 1024, 12};
    struct gb_worker *worker;
    CHECK(gb_worker_start_preparer(&worker, r, 1, preparer_bin, &limits, test_deadline()) == 0);
    CHECK(!prep_await(r, worker, GB_WORKER_NOTICE_READY).has_resource);
    const struct gb_column_spec spec[] = {
        {GB_BYTES_LITERAL("value"), GB_BYTES_LITERAL("count"), GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("text"), {}, GB_VALUE_TEXT, false}};
    uint32_t length;
    CHECK(gb_model_size(spec, 2, 1, 3, &length) == 0);
    uint8_t *bytes = malloc(length);
    CHECK(bytes);
    struct gb_model *first = nullptr, *last = nullptr;
    for (unsigned test = 0; test < 5; ++test) {
        struct gb_write_column fields[2];
        struct gb_model_writer writer;
        CHECK(gb_model_write_begin(&writer, bytes, length, spec, fields, 2, 1, 3, 17, 31) == 0 &&
              gb_model_write_id(&writer, 0, 77) == 0 &&
              gb_model_write_u64(&writer, 0, 0, 100 + test) == 0 &&
              gb_model_write_text(&writer, 0, 1, GB_BYTES_LITERAL("\xe2\x82\xac")) == 0);
        int expected = 0;
        uint64_t budget = limits.artifact_bytes;
        if (test == 1) {
            writer.text[0] = 0xff;
            expected = -EILSEQ;
        } else if (test == 2) {
            budget = 1;
            expected = -EMSGSIZE;
        } else if (test == 3) {
            ++budget;
            expected = -EPERM;
        }
        uint8_t prefix[12];
        gb_put_u64(prefix, budget);
        gb_put_u32(prefix + 8, 0);
        uint64_t sequence;
        CHECK(gb_worker_invoke_borrowed(worker, prefix, sizeof(prefix), bytes, length,
                                        test_deadline(), &sequence) == 0);
        struct gb_worker_notice notice = prep_await(r, worker, GB_WORKER_NOTICE_RESULT);
        CHECK(notice.sequence == sequence && notice.length == 12 && notice.records == 1 &&
              gb_get_u32(notice.bytes) == 8 && (int32_t)gb_get_u32(notice.bytes + 4) == expected &&
              notice.has_resource == !expected);
        if (expected) {
            if (test == 1)
                CHECK(gb_get_u32(notice.bytes + 8) ==
                      4 + (uint32_t)(writer.values + fields[1].offset - bytes));
            int fd;
            CHECK(gb_worker_take_resource(worker, sequence, &fd) == -ESTALE && fd == -1);
            continue;
        }
        int fd;
        CHECK(gb_worker_take_resource(worker, sequence, &fd) == 0 && fd >= 0);
        struct gb_model_error error;
        struct gb_model *model;
        CHECK(gb_model_map_trusted(&model, fd, (size_t)budget, &error) == 0 && close(fd) == 0);
        if (!test)
            first = model;
        else
            last = model;
    }
    memset(bytes, 0xa5, length);
    free(bytes);
    CHECK(first && last && gb_model_same_schema(first, last));
    CHECK(gb_worker_shutdown(worker, test_deadline()) == 0);
    (void)prep_await(r, worker, GB_WORKER_NOTICE_CLOSED);
    CHECK(gb_worker_destroy(&worker) == 0 && gb_reactor_destroy(&r) == 0);
    struct gb_model_value value;
    CHECK(gb_model_get(first, 0, 1, &value) == 0 && value.integer == 100);
    CHECK(gb_model_get(last, 0, 1, &value) == 0 && value.integer == 104);
    CHECK(gb_model_get(first, 0, 0, &value) == 0 && value.text.length == 3 &&
          !memcmp(value.text.data, "\xe2\x82\xac", 3));
    gb_model_release(first);
    gb_model_release(last);
    CHECK(pb_descriptors() == before);
}

/* ==========================================================================
 * 3. provider_transaction_test
 * ========================================================================== */

static struct gb_reactor *ptx_reactor;
static struct gb_model_service *ptx_preparer;
static uint64_t ptx_epoch = 80;
static uint8_t ptx_reply[1 << 20];
static uint32_t ptx_reply_length, ptx_reply_count;

static void ptx_poll(uint64_t end)
{
    struct gb_io_event events[32];
    size_t count;
    CHECK(gb_reactor_poll(ptx_reactor, events, 32, end, &count) == 0);
    for (size_t i = 0; i < count; ++i)
        CHECK(gb_event_dispatch(&events[i]) == 0);
}

static void ptx_start(const char *executable)
{
    struct gb_preparer_limits limits = {1 << 20, 1 << 20, 12};
    CHECK(gb_model_service_start(&ptx_preparer, ptx_reactor, ++ptx_epoch, executable, &limits,
                                 test_deadline()) == 0);
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_model_service_status status;
        CHECK(test_now() < end && gb_model_service_progress(ptx_preparer) == 0 &&
              gb_model_service_status(ptx_preparer, &status) == 0 && !status.closed);
        if (status.ready)
            return;
        ptx_poll(end);
    }
}

static void ptx_stop(void)
{
    CHECK(gb_model_service_stop(ptx_preparer, test_deadline()) == 0);
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_model_service_status status;
        CHECK(test_now() < end && gb_model_service_progress(ptx_preparer) == 0 &&
              gb_model_service_status(ptx_preparer, &status) == 0 && !status.result_pending);
        if (status.closed)
            break;
        ptx_poll(end);
    }
    CHECK(gb_model_service_destroy(&ptx_preparer) == 0);
}

static void ptx_begin(void)
{
    ptx_reply_length = 4 + GB_PROVIDER_HEADER;
    ptx_reply_count = 0;
}

static uint8_t *ptx_append(enum gb_record_kind kind, uint64_t operation, uint32_t length)
{
    CHECK(length <= sizeof(ptx_reply) - ptx_reply_length - GB_RECORD_HEADER);
    uint8_t *p = gb_provider__record_write(ptx_reply + ptx_reply_length, kind, operation, length);
    ptx_reply_length += GB_RECORD_HEADER + length;
    ++ptx_reply_count;
    return p;
}

static uint8_t *ptx_model_record(const char *name, uint64_t value)
{
    struct gb_column_spec schema = {GB_BYTES_LITERAL("value"), GB_BYTES_LITERAL(""), GB_VALUE_U64,
                                    false};
    uint32_t size, name_length = (uint32_t)strlen(name);
    CHECK(gb_model_size(&schema, 1, 1, 0, &size) == 0);
    uint8_t *p = ptx_append(GB_COMMAND_MODEL, 0, 4 + name_length + size);
    gb_put_u32(p, name_length);
    memcpy(p + 4, name, name_length);
    uint8_t *image = p + 4 + name_length;
    struct gb_model_writer writer;
    struct gb_write_column field;
    CHECK(gb_model_write_begin(&writer, image, size, &schema, &field, 1, 1, 0, 25, 41) == 0);
    CHECK(gb_model_write_u64(&writer, 0, 0, value) == 0);
    return image;
}

static void ptx_request(gb_capability cap, uint64_t operation)
{
    uint8_t *p = ptx_append(GB_COMMAND_TIMER, operation, 16);
    gb_put_u64(p, cap);
    gb_put_u64(p + 8, test_now() + 1'000'000'000);
}

static int ptx_supply(struct gb_provider *p)
{
    p->deadline = test_deadline();
    p->reserved = p->call == GB_PROVIDER_SAVE || p->call == GB_PROVIDER_SHUTDOWN
                      ? 0
                      : p->limits.pending_events - p->queued;
    gb_put_u32(ptx_reply, ptx_reply_length - 4);
    struct gb_provider_header header = {(enum gb_provider_call)(p->call | GB_PROVIDER_REPLY),
                                        ptx_reply_length - 4, ptx_reply_count, p->epoch,
                                        p->sequence};
    gb_provider_header_write(ptx_reply + 4, &header);
    struct gb_worker_notice notice = {.kind = GB_WORKER_NOTICE_RESULT,
                                      .sequence = p->sequence,
                                      .bytes = ptx_reply,
                                      .length = ptx_reply_length,
                                      .records = 1};
    bool fault = pb_fail_alloc != 0;
    pb_tx_malloc_fault = fault;
    int r = gb_provider__process_reply(p, &notice);
    pb_tx_malloc_fault = false;
    if (r < 0)
        p->reserved = 0;
    return r;
}

static int ptx_transaction_turn(struct gb_provider *p, uint64_t end)
{
    CHECK(test_now() < end && gb_model_service_progress(ptx_preparer) == 0);
    bool fault = pb_fail_alloc != 0;
    pb_tx_malloc_fault = fault;
    int result = gb_provider__transaction_progress(p);
    pb_tx_malloc_fault = false;
    if (!result) {
        bool waiting = p->transaction.phase == TX_WAIT ||
                       (p->transaction.phase == TX_CLEANUP && p->transaction.preparation_sequence);
        ptx_poll(waiting ? end : test_now());
    }
    return result;
}

static int ptx_finish(struct gb_provider *p)
{
    uint64_t end = test_deadline();
    for (;;) {
        int result = ptx_transaction_turn(p, end);
        if (result)
            return result < 0 ? result : 0;
    }
}

static int ptx_deliver(struct gb_provider *p)
{
    int result = ptx_supply(p);
    if (result < 0) {
        if (p->transaction.phase == TX_NONE)
            return result;
        gb_provider__transaction_cancel(p, result);
    }
    return ptx_finish(p);
}

static struct gb_provider *ptx_controller_for(struct gb_services *services, gb_capability timer,
                                              uint64_t epoch)
{
    struct gb_provider *p = calloc(1, sizeof(*p) + sizeof(struct grant));
    CHECK(p);
    *p = (struct gb_provider){.owner = gb_provider__owner_cookie(),
                              .services = services,
                              .preparer = ptx_preparer,
                              .epoch = epoch,
                              .sequence = 1,
                              .call = GB_PROVIDER_EVENTS,
                              .busy = true,
                              .head = GB_PROVIDER_NONE,
                              .tail = GB_PROVIDER_NONE,
                              .event_free = GB_PROVIDER_NONE,
                              .limits = {.model_bytes = 1 << 20, .pending_events = 2}};
    p->grants = (void *)(p + 1);
    p->grant_count = 1;
    CHECK(gb_services_describe(services, epoch, timer, &p->grants[0].service) == 0);
    p->events = calloc(p->limits.pending_events, sizeof(*p->events));
    CHECK(p->events);
    return p;
}

static struct gb_provider *ptx_controller(struct gb_services *services, gb_capability timer)
{
    return ptx_controller_for(services, timer, 71);
}

static void ptx_dispose(struct gb_provider **p)
{
    while ((*p)->queued)
        CHECK(gb_provider__event_release(*p) == 0);
    (*p)->closed = true;
    CHECK(gb_provider_destroy(p) == 0);
}

static uint64_t ptx_published(struct gb_provider *p)
{
    struct gb_model *m;
    struct gb_model_value value;
    CHECK(gb_provider_model(p, GB_BYTES_LITERAL("stable"), &m) == 0);
    CHECK(gb_model_get(m, 0, 0, &value) == 0);
    gb_model_release(m);
    return value.integer;
}

static void ptx_unchanged(struct gb_provider *p)
{
    struct gb_service_stats stats;
    CHECK(ptx_published(p) == 7 && p->revision == 1 && p->table_count == 1 && !p->queued);
    CHECK(gb_services_stats(p->services, &stats) == 0 && !stats.operations && !stats.ready);
}

static void ptx_interruption_cases(struct gb_services *services, gb_capability timer,
                                   gb_capability foreign, const char *executable)
{
    char *a = malloc(65539), *b = malloc(65539);
    CHECK(a && b);
    memset(a, 'q', 65537);
    memset(b, 'q', 65537);
    a[65537] = 'a';
    b[65537] = 'b';
    a[65538] = b[65538] = 0;
    const enum transaction_phase phases[] = {
        TX_SCAN, TX_ALLOCATE,  TX_INIT,  TX_AUTHORITY, TX_SORT,   TX_MATCH,    TX_PREPARE,
        TX_WAIT, TX_COPY_NAME, TX_BUILD, TX_COMMIT,    TX_RETIRE, TX_REQUESTS, TX_CLEANUP};
    for (unsigned test = 0; test < sizeof(phases) / sizeof(phases[0]); ++test) {
        struct gb_provider *p = ptx_controller(services, timer);
        ptx_begin();
        (void)ptx_model_record("stable", 7);
        CHECK(ptx_deliver(p) == 0);
        struct gb_model *old;
        CHECK(gb_provider_model(p, GB_BYTES_LITERAL("stable"), &old) == 0);
        size_t previous_bytes = p->model_bytes;
        ptx_begin();
        (void)ptx_model_record(b, 2);
        ptx_request(foreign, 88);
        (void)ptx_model_record("stable", 9);
        (void)ptx_model_record(a, 1);
        ptx_request(foreign, 3);
        CHECK(ptx_supply(p) == 0);
        uint64_t end = test_deadline();
        while (p->transaction.phase != phases[test]) {
            CHECK(ptx_transaction_turn(p, end) == 0);
            bool committed = p->transaction.committed;
            CHECK(ptx_published(p) == (committed ? 9u : 7u) &&
                  p->revision == (committed ? 2u : 1u));
            CHECK(p->table_count == (committed ? 3u : 1u));
        }
        bool committed = p->transaction.committed;
        if (phases[test] == TX_MATCH) {
            struct gb_service_result event = {
                .owner = 71, .capability = timer, .operation = 99, .kind = GB_CAP_TIMER};
            CHECK(p->reserved == 2 && !p->queued && gb_provider_deliver(p, &event) == -EAGAIN);
        }
        if (phases[test] == TX_REQUESTS) {
            CHECK(ptx_transaction_turn(p, end) == 0 && p->queued == 1 && p->reserved == 1);
            CHECK(gb_get_u64(p->events[p->head].encoded + 8) == 88);
            struct gb_service_result event = {
                .owner = 71, .capability = timer, .operation = 99, .kind = GB_CAP_TIMER};
            CHECK(gb_provider_deliver(p, &event) == -EAGAIN);
        }
        if (phases[test] == TX_CLEANUP) {
            CHECK(p->queued == 2 && !p->reserved &&
                  gb_get_u64(p->events[p->head].encoded + 8) == 88 &&
                  gb_get_u64(p->events[p->tail].encoded + 8) == 3);
        }
        bool borrowed = p->transaction.preparation_sequence != 0;
        gb_provider__transaction_cancel(p, -ECANCELED);
        if (borrowed)
            CHECK(gb_model_service_abort(ptx_preparer, -ECANCELED) == 0);
        CHECK(ptx_finish(p) == (phases[test] == TX_CLEANUP ? 0 : -ECANCELED));
        CHECK(p->transaction.phase == TX_NONE && !p->reserved);
        CHECK(ptx_published(p) == (committed ? 9u : 7u) && p->table_count == (committed ? 3u : 1u));
        if (!committed)
            CHECK(p->model_bytes == previous_bytes);
        else {
            struct gb_model *first, *second;
            struct gb_model_value value;
            CHECK(gb_provider_model(p, (struct gb_bytes){(uint8_t *)a, 65538}, &first) == 0 &&
                  gb_provider_model(p, (struct gb_bytes){(uint8_t *)b, 65538}, &second) == 0);
            CHECK(gb_model_get(first, 0, 0, &value) == 0 && value.integer == 1);
            CHECK(gb_model_get(second, 0, 0, &value) == 0 && value.integer == 2);
            gb_model_release(first);
            gb_model_release(second);
        }
        memset(ptx_reply, 0xa5, ptx_reply_length);
        ptx_dispose(&p);
        struct gb_model_value value;
        CHECK(gb_model_get(old, 0, 0, &value) == 0 && value.integer == 7);
        gb_model_release(old);
        if (borrowed) {
            ptx_stop();
            ptx_start(executable);
        }
    }
    free(a);
    free(b);
}

struct ptx_publication_fixture {
    struct gb_provider *provider;
    struct gb_pacing pacing;
    struct gb_pacing_source sources[2];
    struct gb_pacing_publication publication;
    struct gb_pacing_change changes[2];
    struct gb_bytes names[2];
    struct gb_model *before[2], *after[2];
    unsigned mode, begun, staged, retired, finished, commits;
    bool committed;
};

static void ptx_participant_guard(struct ptx_publication_fixture *f)
{
    struct gb_provider_status status = {.revision = 999};
    CHECK(gb_provider_status(f->provider, &status) == -EDEADLK && status.revision == 999 &&
          gb_provider_stop(f->provider) == -EDEADLK);
}

static int ptx_publication_begin(void *owner, uint64_t epoch, uint64_t sequence, uint32_t models,
                                 void **out)
{
    struct ptx_publication_fixture *f = owner;
    ptx_participant_guard(f);
    CHECK(epoch == f->provider->epoch && sequence == f->provider->sequence && models <= 2 && !*out);
    ++f->begun;
    if (f->mode == 1)
        return -ENOMEM;
    if (f->mode == 10)
        return 1;
    if (f->mode == 13)
        return 0;
    CHECK(!gb_pacing_publication_init(&f->publication, &f->pacing));
    *out = f;
    return 0;
}

static int ptx_publication_stage(void *transaction, uint32_t index, uint32_t identity,
                                 struct gb_bytes name, struct gb_model *previous,
                                 struct gb_model *candidate)
{
    struct ptx_publication_fixture *f = transaction;
    ptx_participant_guard(f);
    CHECK(index == f->staged && index < 2 && candidate);
    if (f->mode == 2 && index == 1)
        return -ENOMEM;
    if (f->mode == 11 && index == 1)
        return 1;
    if (f->mode == 14 && !index)
        return -ENOSPC;
    unsigned source = name.length == 6 && !memcmp(name.data, "stable", 6) ? 0 : 1;
    if (source)
        CHECK(name.length == 5 && !memcmp(name.data, "fresh", 5));
    CHECK(identity == source);
    if (f->mode == 9 && index == 1)
        f->pacing.order = UINT64_MAX;
    int r = gb_pacing_stage(&f->sources[source], &f->publication, &f->changes[index]);
    if (r)
        return r;
    f->names[index] = name;
    f->before[index] = previous;
    f->after[index] = candidate;
    ++f->staged;
    return 0;
}

static int ptx_publication_commit(void *transaction)
{
    struct ptx_publication_fixture *f = transaction;
    ptx_participant_guard(f);
    ++f->commits;
    if (f->mode == 3)
        return -EIO;
    if (f->mode == 12)
        return 1;
    int r = gb_pacing_publication_commit(&f->publication);
    if (!r)
        f->committed = true;
    return r;
}

static void ptx_publication_retire(void *transaction, uint32_t index, bool committed)
{
    struct ptx_publication_fixture *f = transaction;
    ptx_participant_guard(f);
    CHECK(index == f->retired && index < f->staged && committed == f->committed);
    struct gb_model_value value;
    CHECK(!gb_model_get(f->after[index], 0, 0, &value));
    if (f->before[index])
        CHECK(!gb_model_get(f->before[index], 0, 0, &value));
    CHECK(f->names[index].length && f->names[index].data[0]);
    if (!committed)
        CHECK(!gb_pacing_publication_abort(&f->publication));
    CHECK(!gb_pacing_change_finish(&f->changes[index]));
    ++f->retired;
}

static void ptx_publication_finish(void *transaction, bool committed)
{
    struct ptx_publication_fixture *f = transaction;
    ptx_participant_guard(f);
    CHECK(f->retired == f->staged && committed == f->committed);
    if (!committed)
        CHECK(!gb_pacing_publication_abort(&f->publication));
    CHECK(!gb_pacing_publication_finish(&f->publication));
    ++f->finished;
}

static const struct gb_provider_publication_ops ptx_publication_ops = {
    ptx_publication_begin, ptx_publication_stage, ptx_publication_commit, ptx_publication_retire,
    ptx_publication_finish};

static void ptx_publication_cases(struct gb_services *services, gb_capability timer)
{
    static_assert(sizeof(struct table) == 24 && sizeof(struct update) == 32);
    for (unsigned mode = 0; mode < 15; ++mode) {
        struct gb_provider *p = ptx_controller(services, timer);
        struct ptx_publication_fixture f = {.provider = p};
        CHECK(!gb_pacing_init(&f.pacing, 1000 + mode));
        for (unsigned i = 0; i < 2; ++i)
            CHECK(!gb_pacing_source_init(&f.sources[i], &f.pacing));
        p->sequence = 0;
        p->busy = false;
        CHECK(!gb_provider_publications(p, &ptx_publication_ops, &f));
        CHECK(gb_provider_publications(p, &ptx_publication_ops, &f) == -EBUSY);
        p->sequence = 1;
        p->busy = true;
        ptx_begin();
        (void)ptx_model_record("stable", 7);
        CHECK(!ptx_deliver(p) && f.finished == 1 && f.retired == 1);
        struct gb_pacing_output output = {};
        struct gb_pacing_binding binding = {};
        struct gb_pacing_request wait = {};
        struct gb_pacing_capture old;
        CHECK(!gb_pacing_output_init(&output, &f.pacing) &&
              !gb_pacing_bind(&binding, &f.sources[0], &output) &&
              !gb_pacing_capture(&binding, &old) && !gb_pacing_acknowledge(&binding, old) &&
              !gb_pacing_output_update(&output, 1, true) && !gb_pacing_begin(&f.sources[0], &wait));
        while (gb_pacing_progress(&f.pacing, 1)) {
        }
        f.mode = mode;
        f.begun = f.staged = f.retired = f.finished = f.commits = 0;
        f.committed = false;
        p->sequence = 2;
        ptx_begin();
        uint32_t first_offset = ptx_reply_length - 4;
        (void)ptx_model_record("stable", 9);
        uint32_t second_offset = ptx_reply_length - 4;
        (void)ptx_model_record("fresh", 3);
        CHECK(!ptx_supply(p));
        uint64_t end = test_deadline();
        bool interrupted = false, checked_commit = false;
        int result;
        for (;;) {
            if (!interrupted && ((mode == 4 && p->transaction.publication_staged == 1) ||
                                 ((mode == 5 || mode == 8) && p->transaction.phase == TX_COMMIT) ||
                                 (mode == 6 && p->transaction.phase == TX_RETIRE) ||
                                 (mode == 7 && f.retired == 1))) {
                if (mode == 8)
                    CHECK(!gb_pacing_source_close(&f.sources[1]));
                else
                    gb_provider__transaction_cancel(p, -ECANCELED);
                interrupted = true;
            }
            result = ptx_transaction_turn(p, end);
            struct gb_pacing_capture current;
            CHECK(!gb_pacing_capture(&binding, &current));
            CHECK(ptx_published(p) == (f.committed ? 9u : 7u));
            CHECK(f.committed ? p->tables[0].identity == 1 && p->tables[1].identity == 0
                              : p->tables[0].identity == 0);
            CHECK(f.committed ? current.model.version != old.model.version
                              : current.model.version == old.model.version);
            if (f.committed && !checked_commit) {
                CHECK(gb_pacing_acknowledge(&binding, old) == -ESTALE);
                struct gb_pacing_request *received = nullptr;
                struct gb_pacing_grant grant;
                CHECK(!gb_pacing_next(&f.pacing, 10, &received, &grant));
                CHECK(!gb_pacing_acknowledge(&binding, current));
                CHECK(gb_pacing_next(&f.pacing, 10, &received, &grant) == 1 && received == &wait &&
                      grant.model.version == current.model.version);
                checked_commit = true;
            }
            if (result)
                break;
        }
        int expected = !mode                    ? 1
                       : mode == 1 || mode == 2 ? -ENOMEM
                       : mode == 3              ? -EIO
                       : mode == 9              ? -EOVERFLOW
                       : mode == 14             ? -ENOSPC
                       : mode >= 10             ? -EPROTO
                                                : -ECANCELED;
        CHECK(result == expected && f.begun == 1 && f.retired == f.staged &&
              f.finished == (mode != 1 && mode != 10 && mode != 13));
        if (mode == 14)
            CHECK(p->fatal_offset == first_offset);
        else if (mode == 2 || mode == 11)
            CHECK(p->fatal_offset == second_offset);
        else if (mode == 1 || mode == 3 || mode == 8 || mode == 9 || mode == 10 || mode == 12 ||
                 mode == 13)
            CHECK(!p->fatal_offset);
        CHECK(!gb_pacing_cancel(&wait) && !gb_pacing_unbind(&binding) &&
              !gb_pacing_output_close(&output) && !gb_pacing_output_finish(&output));
        ptx_dispose(&p);
        for (unsigned i = 0; i < 2; ++i)
            CHECK(!gb_pacing_source_close(&f.sources[i]) &&
                  !gb_pacing_source_finish(&f.sources[i]));
        CHECK(!gb_pacing_finish(&f.pacing));
    }
}

static void ptx_compute_record(uint32_t used, uint32_t ceiling, uint64_t wake)
{
    uint8_t *bytes = ptx_append(GB_COMMAND_COMPUTE, 0, 16);
    gb_put_u32(bytes, used);
    gb_put_u32(bytes + 4, ceiling);
    gb_put_u64(bytes + 8, wake);
}

static void ptx_compute_contract_cases(struct gb_services *services, gb_capability timer)
{
    struct gb_provider *p = ptx_controller(services, timer);
    ptx_begin();
    ptx_compute_record(0, 1, 0);
    CHECK(ptx_deliver(p) == -EPERM);
    struct gb_compute compute = {
        .share = 1, .estimate = 9, .offered = 9, .target_ns = 1000, .charged = 1000};
    p->compute = &compute;
    p->call = GB_PROVIDER_STEP;
    ptx_begin();
    ptx_request(timer, 900);
    CHECK(ptx_deliver(p) == -EPROTO && !compute.ceiling);
    ptx_begin();
    ptx_compute_record(10, 1, 0);
    CHECK(ptx_deliver(p) == -EPROTO && !compute.ceiling);
    ptx_begin();
    ptx_compute_record(9, 1, 100);
    ptx_compute_record(0, 0, 0);
    CHECK(ptx_deliver(p) == -EPROTO && !compute.attempts);
    ptx_begin();
    ptx_compute_record(9, 0, 100);
    CHECK(ptx_deliver(p) == -EPROTO);
    ptx_begin();
    ptx_compute_record(9, 37, 100);
    CHECK(!ptx_deliver(p) && compute.ceiling == 37 && compute.wake == 100 && compute.attempts == 9);
    p->call = GB_PROVIDER_EVENTS;
    compute.offered = 0;
    ptx_begin();
    ptx_compute_record(1, 0, 0);
    CHECK(ptx_deliver(p) == -EPROTO && compute.ceiling == 37);
    ptx_begin();
    gb_put_u32(ptx_append(GB_COMMAND_QUIESCED, 0, 4), 0);
    CHECK(ptx_deliver(p) == -EPROTO && !p->quiesced);
    p->quiesce_sent = true;
    ptx_begin();
    ptx_request(timer, 901);
    gb_put_u32(ptx_append(GB_COMMAND_QUIESCED, 0, 4), 0);
    CHECK(ptx_deliver(p) == -EPROTO && !p->quiesced);
    ptx_begin();
    ptx_compute_record(0, 0, 0);
    gb_put_u32(ptx_append(GB_COMMAND_QUIESCED, 0, 4), 0);
    CHECK(!ptx_deliver(p) && p->quiesced && !p->quiesce_error && !compute.ceiling);
    struct gb_service_stats stats;
    CHECK(!gb_services_stats(services, &stats) && !stats.operations);
    p->compute = nullptr;
    ptx_dispose(&p);
}

static void ptx_parked_ingress_case(struct gb_services *s)
{
    const uint64_t owner = 991;
    gb_capability timer;
    CHECK(!gb_services_grant_timer(s, owner, 0, &timer));
    struct gb_provider *p = ptx_controller_for(s, timer, owner);
    struct gb_service_owner_lease lease = {};
    CHECK(!gb_services_owner_hold(s, owner, &lease));
    struct gb_compute compute = {.share = 1, .estimate = 100};
    p->group = &lease;
    p->compute = &compute;
    p->initialized = true;
    p->limits.pending_events = 1;
    p->limits.wasm.max_input_bytes = 4096;
    p->limits.wasm.max_output_bytes = 4096;
    struct gb_config_value root = {.kind = GB_CONFIG_TABLE, .children = {1, 0}};
    uint8_t image[256];
    gb_put_u32(image, 1);
    image[4] = 'k';
    uint32_t length;
    struct gb_action a;
    CHECK(!gb_config_encode(image + 5, sizeof(image) - 5, &root, 1, 0, &length, nullptr) &&
          !gb_action_open(&a, (struct gb_bytes){image, 5 + length}));
    for (uint64_t op = 1; op <= 2; ++op) {
        p->busy = true;
        p->reserved = 1;
        p->action_turn = op == 2;
        struct gb_action_handle h = {};
        CHECK(!gb_provider_action_queue_borrowed(p, owner, &a, &h) && p->action_wait_tail &&
              !p->queued);
        p->resuming = true;
        CHECK(!gb_provider__resume_inbox(p) && !p->resuming && p->action_wait_tail && !p->queued);
        CHECK(!gb_services_timer(s, owner, timer, op, test_now()));
        struct gb_service_result v;
        int got;
        uint64_t end = test_deadline();
        while (!(got = gb_services_next(s, &v))) {
            CHECK(test_now() < end);
            ptx_poll(end);
        }
        CHECK(got == 1 && v.capability == timer && gb_provider_deliver(p, &v) == -EAGAIN &&
              !gb_services_defer(s, owner, timer, op));
        p->busy = false;
        p->reserved = 0;
        CHECK(!gb_provider__resume_inbox(p) && p->queued == 1 &&
              p->events[p->head].action == (op == 2));
        CHECK(!gb_provider__event_release(p) && !gb_provider__resume_inbox(p) && p->queued == 1 &&
              p->events[p->head].service == (op == 2) && !gb_provider__event_release(p));
        struct gb_action_result result;
        CHECK(!gb_provider_action_status(p, h, &result) && result.outcome == GB_ACTION_NOT_SENT &&
              !gb_provider_action_release(p, h));
        CHECK(!gb_services_parked_head(&lease, &v));
    }
    p->reserved = 1;
    struct gb_action_handle unoffered;
    CHECK(!gb_provider_action_queue_borrowed(p, owner, &a, &unoffered));
    p->reserved = 0;
    p->stopping = true;
    CHECK(!gb_services_owner_revoke(&lease));
    gb_provider__actions_stop(p);
    struct gb_action_result result;
    CHECK(!gb_provider_action_status(p, unoffered, &result) &&
          result.outcome == GB_ACTION_NOT_SENT && !gb_provider_action_release(p, unoffered));
    p->compute = nullptr;
    p->group = nullptr;
    ptx_dispose(&p);
    bool active, drained;
    do {
        CHECK(!gb_services_progress(s) && !gb_services_owner_state(&lease, &active, &drained) &&
              !active);
    } while (!drained);
    CHECK(!gb_services_owner_release(&lease));
}

static void run_provider_transaction(const char *preparer_bin)
{
    gb_provider_set_turn_budget_for_test(1, 31);
    ptx_epoch = 80;
    struct gb_reactor *reactor;
    struct gb_services *services;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&reactor, &config, &diagnostic) == 0);
    ptx_reactor = reactor;
    ptx_start(preparer_bin);
    CHECK(gb_services_create(&services, reactor) == 0);
    gb_capability timer, foreign;
    CHECK(gb_services_grant_timer(services, 71, 0, &timer) == 0);
    CHECK(gb_services_grant_timer(services, 72, 0, &foreign) == 0);
    ptx_compute_contract_cases(services, timer);
    ptx_parked_ingress_case(services);
    struct gb_provider *p = ptx_controller(services, timer);
    ptx_begin();
    (void)ptx_model_record("stable", 7);
    CHECK(ptx_deliver(p) == 0);
    ptx_begin();
    (void)ptx_model_record("stable", 9);
    ptx_request(timer, 1);
    uint8_t *bad = ptx_model_record("broken", 2);
    bad[0] = 0;
    CHECK(ptx_deliver(p) == -EPROTO);
    ptx_unchanged(p);
    ptx_begin();
    (void)ptx_model_record("stable", 9);
    ptx_request(timer, 1);
    (void)ptx_model_record("stable", 10);
    CHECK(ptx_deliver(p) == -EPROTO);
    ptx_unchanged(p);
    ptx_begin();
    ptx_request(timer, 1);
    ptx_request(timer, 2);
    ptx_request(timer, 3);
    (void)ptx_model_record("stable", 9);
    CHECK(ptx_deliver(p) == -ENOSPC);
    ptx_unchanged(p);
    p->limits.model_bytes = p->model_bytes;
    ptx_begin();
    ptx_request(timer, 1);
    (void)ptx_model_record("stable", 9);
    CHECK(ptx_deliver(p) == -EMSGSIZE);
    ptx_unchanged(p);
    p->limits.model_bytes = 1 << 20;
    ptx_begin();
    ptx_request(foreign, 1);
    (void)ptx_model_record("stable", 9);
    CHECK(ptx_deliver(p) == 0 && ptx_published(p) == 9 && p->queued == 1);
    CHECK(!p->events[p->head].service &&
          (int32_t)gb_get_u32(p->events[p->head].encoded + 32) == -EPERM);
    struct gb_service_stats stats;
    CHECK(gb_services_stats(services, &stats) == 0 && !stats.operations && !stats.ready);
    CHECK(gb_provider__event_release(p) == 0);
    p->call = GB_PROVIDER_SAVE;
    p->sequence = p->control_sequence = 2;
    p->control_status = -EINPROGRESS;
    p->checkpoint_limit = 1024;
    ptx_begin();
    memcpy(ptx_append(GB_COMMAND_STATE, 0, 4), "good", 4);
    CHECK(ptx_deliver(p) == 0 && gb_provider_control_status(p, 2) == 0);
    struct gb_bytes saved;
    CHECK(gb_provider_checkpoint(p, 2, &saved) == 0 && saved.length == 4 &&
          !memcmp(saved.data, "good", 4));
    p->sequence = p->control_sequence = 3;
    p->control_status = -EINPROGRESS;
    p->checkpoint_limit = 3;
    ptx_begin();
    memcpy(ptx_append(GB_COMMAND_STATE, 0, 4), "next", 4);
    CHECK(ptx_deliver(p) == 0 && gb_provider_control_status(p, 3) == -EMSGSIZE);
    CHECK(gb_provider_checkpoint(p, 2, &saved) == 0 && !memcmp(saved.data, "good", 4));
    ptx_begin();
    uint8_t *error = ptx_append(GB_COMMAND_ERROR, 0, 8);
    gb_put_u32(error, (uint32_t)-ENOMEM);
    gb_put_u32(error + 4, 0);
    CHECK(ptx_deliver(p) == 0 && gb_provider_control_status(p, 3) == -ENOMEM);
    ptx_begin();
    error = ptx_append(GB_COMMAND_ERROR, 0, 8);
    gb_put_u32(error, (uint32_t)-EINPROGRESS);
    gb_put_u32(error + 4, 0);
    CHECK(ptx_deliver(p) == 0 && gb_provider_control_status(p, 3) == -EPROTO);
    CHECK(gb_provider_checkpoint(p, 2, &saved) == 0 && !memcmp(saved.data, "good", 4));
    p->checkpoint_limit = 1024;
    p->sequence = p->control_sequence = 4;
    p->control_status = -EINPROGRESS;
    ptx_begin();
    memset(ptx_append(GB_COMMAND_STATE, 0, 512), 0x5a, 512);
    CHECK(ptx_supply(p) == 0 && p->transaction.phase == TX_SAVE);
    CHECK(ptx_transaction_turn(p, test_deadline()) == 0 && p->transaction.copied == 31);
    CHECK(gb_provider_checkpoint(p, 2, &saved) == 0 && !memcmp(saved.data, "good", 4));
    gb_provider__transaction_cancel(p, -ECANCELED);
    CHECK(ptx_finish(p) == -ECANCELED && gb_provider_checkpoint(p, 2, &saved) == 0 &&
          !memcmp(saved.data, "good", 4));
    ptx_dispose(&p);

    for (unsigned shape = 0; shape < 4; ++shape) {
        p = ptx_controller(services, timer);
        p->call = GB_PROVIDER_RESTORE;
        p->control_sequence = p->sequence;
        p->control_status = -EINPROGRESS;
        ptx_begin();
        if (shape == 2)
            (void)ptx_append(GB_COMMAND_MORE, 0, 0);
        error = ptx_append(GB_COMMAND_ERROR, shape == 1 ? 47 : 0, 8);
        gb_put_u32(error, (uint32_t)(shape == 3 ? -EINPROGRESS : -ENOTSUP));
        gb_put_u32(error + 4, 0);
        bool malformed = shape == 1 || shape == 2;
        CHECK(ptx_deliver(p) == (malformed ? -EPROTO : 0) && !p->more);
        if (!malformed)
            CHECK(gb_provider_control_status(p, p->sequence) == (shape == 3 ? -EPROTO : -ENOTSUP));
        else
            CHECK(!p->reported);
        ptx_dispose(&p);
    }

    ptx_interruption_cases(services, timer, foreign, preparer_bin);
    ptx_publication_cases(services, timer);

    unsigned failures = 0;
    for (unsigned failure = 1; failure < 32; ++failure) {
        p = ptx_controller(services, timer);
        ptx_begin();
        (void)ptx_model_record("stable", 7);
        CHECK(ptx_deliver(p) == 0);
        ptx_begin();
        (void)ptx_model_record("fresh", 3);
        ptx_request(timer, 1);
        (void)ptx_model_record("stable", 9);
        pb_alloc_count = 0;
        pb_fail_alloc = failure;
        int result = ptx_deliver(p);
        pb_fail_alloc = 0;
        if (!result) {
            ptx_dispose(&p);
            break;
        }
        CHECK(result == -ENOMEM);
        ++failures;
        ptx_unchanged(p);
        ptx_dispose(&p);
    }
    CHECK(failures >= 4);
    CHECK(gb_services_revoke_owner(services, 71) == 0 &&
          gb_services_revoke_owner(services, 72) == 0);
    uint64_t end = test_deadline();
    do {
        CHECK(gb_services_progress(services) == 0);
        struct gb_service_result result;
        int next;
        while ((next = gb_services_next(services, &result)) > 0)
            CHECK(gb_services_ack(services, result.owner, result.capability, result.operation) ==
                  0);
        CHECK(next == 0 && gb_services_stats(services, &stats) == 0);
        if (!stats.capabilities)
            break;
        struct gb_io_event events[16];
        size_t count;
        CHECK(test_now() < end && gb_reactor_poll(reactor, events, 16, end, &count) == 0 && count);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    } while (true);
    CHECK(gb_services_destroy(&services) == 0);
    ptx_stop();
    CHECK(gb_reactor_destroy(&reactor) == 0);
    gb_provider_set_turn_budget_for_test(0, 0);
}

/* ==========================================================================
 * 4. provider_action_test
 * ========================================================================== */

static struct gb_reactor *pact_reactor;
static struct gb_services *pact_services;
static const struct gb_provider_limits pact_base_limits = {.wasm = {.stack_bytes = 65536,
                                                                    .max_memory_pages = 256,
                                                                    .max_input_bytes = 1 << 20,
                                                                    .max_output_bytes = 65536},
                                                           .call_timeout_ns = 5'000'000'000,
                                                           .model_bytes = 1 << 20,
                                                           .pending_events = 4};

static void pact_await_compiler(struct gb_worker *worker, enum gb_worker_notice_kind kind)
{
    uint64_t end = test_now() + 15'000'000'000;
    for (;;) {
        CHECK(test_now() < end && gb_worker_progress(worker) == 0);
        struct gb_worker_notice notice;
        int r = gb_worker_next(worker, &notice);
        CHECK(r >= 0);
        if (r) {
            CHECK(notice.kind == kind && !notice.status);
            return;
        }
        struct gb_io_event events[16];
        size_t count;
        CHECK(gb_reactor_poll(pact_reactor, events, 16, end, &count) == 0);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
}

static void pact_advance(struct gb_provider *p, uint64_t end)
{
    CHECK(test_now() < end && gb_provider_progress(p) == 0 &&
          gb_services_progress(pact_services) == 0);
    struct gb_service_result event;
    CHECK(gb_services_next(pact_services, &event) == 0);
    struct gb_provider_status status;
    CHECK(gb_provider_status(p, &status) == 0);
    if (status.initialized && !status.busy && !p->queued && !p->stopping)
        return;
    struct gb_io_event events[16];
    size_t count;
    CHECK(gb_reactor_poll(pact_reactor, events, 16, status.runnable || status.closed ? 0 : end,
                          &count) == 0);
    for (size_t i = 0; i < count; ++i)
        CHECK(gb_event_dispatch(&events[i]) == 0);
}

static uint8_t *pact_make_action(const char *name, uint32_t text_bytes, struct gb_action *action,
                                 uint64_t *checksum)
{
    uint8_t *text = malloc(text_bytes ? text_bytes : 1);
    CHECK(text);
    for (uint32_t i = 0; i < text_bytes; ++i)
        text[i] = (uint8_t)('a' + i % 26);
    uint32_t name_bytes = (uint32_t)strlen(name);
    uint32_t size = 4 + name_bytes + GB_CONFIG_HEADER + 2 * GB_CONFIG_NODE + 4 + text_bytes;
    uint8_t *image = malloc(size);
    CHECK(image);
    gb_put_u32(image, name_bytes);
    memcpy(image + 4, name, name_bytes);
    const struct gb_config_value nodes[] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 1}},
        {.key = GB_BYTES_LITERAL("text"), .kind = GB_CONFIG_STRING, .text = {text, text_bytes}}};
    uint32_t length;
    CHECK(gb_config_encode(image + 4 + name_bytes, size - 4 - name_bytes, nodes, 2, 0, &length,
                           nullptr) == 0 &&
          length + 4 + name_bytes == size);
    CHECK(gb_action_open(action, (struct gb_bytes){image, size}) == 0);
    *checksum = 0;
    for (uint32_t i = 0; i < length; ++i)
        *checksum = *checksum * 131 + action->arguments.image.data[i];
    free(text);
    return image;
}

static struct gb_action_result pact_wait_result(struct gb_provider *p,
                                                struct gb_action_handle handle, uint64_t end)
{
    struct gb_action_result result;
    int r;
    while ((r = gb_provider_action_status(p, handle, &result)) == -EINPROGRESS)
        pact_advance(p, end);
    CHECK(r == 0);
    return result;
}

static void pact_run_mode(const char *worker_bin, const char *probe_wasm, const char *preparer_bin,
                          unsigned mode, bool aot, int artifact)
{
    const uint64_t epoch = 100 + mode + (aot ? 32u : 0u);
    struct gb_provider_limits limits = pact_base_limits;
    if (mode == 12 || mode == 13)
        limits.wasm.max_output_bytes = mode == 12 ? 88 : 60;
    if (mode == 5)
        limits.wasm.max_output_bytes = 88;
    if (mode == 14)
        limits.pending_events = 1;
    bool normal = mode == 0 || mode == 12;
    int wasm = open(probe_wasm, O_RDONLY | O_CLOEXEC);
    struct gb_worker *worker;
    CHECK(wasm >= 0 &&
          (aot ? gb_worker_start_aot(&worker, pact_reactor, epoch, worker_bin, artifact,
                                     &limits.wasm, test_deadline())
               : gb_worker_start(&worker, pact_reactor, epoch, worker_bin, wasm, &limits.wasm,
                                 test_deadline())) == 0 &&
          close(wasm) == 0);
    struct gb_preparer_limits preparation = {limits.model_bytes, limits.wasm.max_output_bytes, 12};
    struct gb_model_service *preparer;
    CHECK(gb_model_service_start(&preparer, pact_reactor, epoch + 1000, preparer_bin, &preparation,
                                 test_deadline()) == 0);
    uint8_t config[GB_CONFIG_HEADER + GB_CONFIG_NODE];
    const struct gb_config_value empty = {.kind = GB_CONFIG_TABLE, .children = {1, 0}};
    uint32_t length;
    CHECK(gb_config_encode(config, sizeof(config), &empty, 1, 0, &length, nullptr) == 0);
    struct gb_provider *p;
    CHECK(gb_provider_attach(&p, pact_services, worker, preparer, epoch, &limits, nullptr, 0,
                             (struct gb_bytes){config, length}) == 0);
    uint64_t end = test_now() + 15'000'000'000;
    while (!p->initialized || p->busy)
        pact_advance(p, end);
    CHECK(!p->fatal && !p->actions);
    const char *name = mode == 15 || mode == 18 || mode == 19 ? "credit"
                       : mode == 16                           ? "bad_continue"
                       : mode == 17                           ? "double_continue"
                       : mode == 6                            ? "duplicate"
                       : mode == 7                            ? "bad_tail"
                       : mode == 8                            ? "bad_model"
                       : mode == 9                            ? "hold"
                                                              : "echo";
    struct gb_action action;
    uint64_t checksum;
    uint8_t *image = pact_make_action(name, mode == 5 ? 128 * 1024 : 160, &action, &checksum);
    struct gb_action_handle handle = {3, 7}, original = handle;
    struct gb_action_handle unoffered[3];
    uint8_t prefix[24];
    memcpy(prefix, image, sizeof(prefix));
    CHECK(gb_provider_action_submit_borrowed(p, epoch, &action,
                                             (struct gb_action_handle *)(image + 8)) == -EINVAL &&
          !p->actions && !p->queued && !memcmp(prefix, image, sizeof(prefix)));
    if (mode == 13) {
        CHECK(gb_provider_action_submit_borrowed(p, epoch, &action, &handle) == -EMSGSIZE &&
              !p->actions && handle.operation == original.operation);
        free(image);
        CHECK(gb_provider_stop(p) == 0);
        while (!p->closed)
            pact_advance(p, end);
        CHECK(gb_provider_destroy(&p) == 0 && gb_worker_destroy(&worker) == 0 &&
              gb_model_service_destroy(&preparer) == 0);
        return;
    }
    CHECK(gb_provider_action_submit_borrowed(p, epoch + 1, &action, &handle) == -ESTALE &&
          handle.epoch == original.epoch && handle.operation == original.operation);
    pb_deny_calloc = true;
    CHECK(gb_provider_action_submit_borrowed(p, epoch, &action, &handle) == -ENOMEM && !p->queued &&
          !p->action_retained && handle.operation == original.operation);
    pb_deny_calloc = false;
    CHECK(gb_provider_action_submit_borrowed(p, epoch, &action, &handle) == 0);
    struct gb_provider_status queued_status;
    CHECK(gb_provider_status(p, &queued_status) == 0 && queued_status.runnable &&
          queued_status.queued_events == 1);
    CHECK(gb_provider_action_release(p, handle) == -EBUSY);
    struct gb_action_result result = {GB_ACTION_FAILED, -123, 456};
    CHECK(gb_provider_action_status(p, handle, &result) == -EINPROGRESS && result.status == -123 &&
          result.detail == 456);
    struct gb_action_handle wrong = handle;
    ++wrong.epoch;
    CHECK(gb_provider_action_status(p, wrong, &result) == -ESTALE);
    wrong = handle;
    wrong.operation += UINT64_C(1) << 32;
    CHECK(gb_provider_action_status(p, wrong, &result) == -ESTALE);

    if (mode == 14) {
        p->actions[0].generation = UINT32_MAX;
        handle.operation = gb_provider__action_operation(p, 0);
        result = pact_wait_result(p, handle, end);
        CHECK(result.outcome == GB_ACTION_SUCCEEDED && result.detail == checksum);
        CHECK(gb_provider_action_release(p, handle) == 0);
        while (p->busy)
            pact_advance(p, end);
        CHECK(gb_provider_action_submit_borrowed(p, epoch, &action, &handle) == -EOVERFLOW);
        free(image);
        CHECK(gb_provider_stop(p) == 0);
        while (!p->closed)
            pact_advance(p, end);
        CHECK(gb_provider_destroy(&p) == 0 && gb_worker_destroy(&worker) == 0 &&
              gb_model_service_destroy(&preparer) == 0);
        return;
    }
    if (mode == 15 || mode == 18 || mode == 19) {
        result = pact_wait_result(p, handle, end);
        CHECK(result.outcome == GB_ACTION_SUCCEEDED && gb_provider_action_release(p, handle) == 0);
        struct gb_action_handle arrivals[4];
        unsigned count = mode == 18 ? 4u : 3u;
        if (mode == 18)
            for (unsigned i = 0; i < count; ++i)
                CHECK(gb_provider_action_submit_borrowed(p, epoch, &action, &arrivals[i]) == 0);
        while (p->sequence < 3 || p->outbound.run.phase != OUT_SELECT)
            pact_advance(p, end);
        CHECK(p->outbound.run.remaining == (mode == 18 ? 1u : 0u) && p->reserved == 1);
        if (mode != 18)
            for (unsigned i = 0; i < count; ++i)
                CHECK(gb_provider_action_submit_borrowed(p, epoch, &action, &arrivals[i]) == 0);
        CHECK(p->queued == count &&
              gb_provider_action_submit_borrowed(p, epoch, &action, &wrong) == -EAGAIN);
        if (mode != 18) {
            CHECK(!gb_provider_action_queue_borrowed(p, epoch, &action, &arrivals[count]) &&
                  p->action_wait_tail && p->queued == count && p->reserved == 1);
            ++count;
        }
        CHECK(gb_provider_action_queue_borrowed(p, epoch, &action, &wrong) == -EAGAIN);
        if (mode == 19)
            CHECK(!gb_provider_stop(p));
        for (unsigned i = 0; i < count; ++i) {
            result = pact_wait_result(p, arrivals[i], end);
            CHECK((mode == 19
                       ? result.outcome == GB_ACTION_NOT_SENT && result.status == -ECANCELED
                       : result.outcome == GB_ACTION_SUCCEEDED && result.detail == checksum) &&
                  gb_provider_action_release(p, arrivals[i]) == 0);
        }
        free(image);
        CHECK(gb_provider_stop(p) == 0);
        while (!p->closed)
            pact_advance(p, end);
        CHECK(gb_provider_destroy(&p) == 0 && gb_worker_destroy(&worker) == 0 &&
              gb_model_service_destroy(&preparer) == 0);
        return;
    }
    if (normal) {
        struct gb_action_handle retained[4] = {handle};
        for (unsigned i = 1; i < 4; ++i)
            CHECK(gb_provider_action_submit_borrowed(p, epoch, &action, &retained[i]) == 0);
        CHECK(gb_provider_action_submit_borrowed(p, epoch, &action, &wrong) == -EAGAIN);
        for (unsigned i = 0; i < 4; ++i) {
            result = pact_wait_result(p, retained[i], end);
            CHECK(result.outcome == GB_ACTION_SUCCEEDED && result.detail == checksum);
        }
        while (p->busy)
            pact_advance(p, end);
        CHECK(gb_provider_action_submit_borrowed(p, epoch, &action, &wrong) == -EAGAIN);
        CHECK(gb_provider_action_release(p, handle) == 0 &&
              gb_provider_action_status(p, handle, &result) == -ESTALE);
        CHECK(gb_provider_action_next(p, &wrong, &result) == 1 &&
              wrong.operation == retained[1].operation);
        p->actions[(uint32_t)handle.operation - 1].generation = UINT32_MAX;
        CHECK(gb_provider_action_submit_borrowed(p, epoch, &action, &handle) == 0 &&
              (handle.operation >> 32) == UINT32_MAX);
        result = pact_wait_result(p, handle, end);
        CHECK(result.outcome == GB_ACTION_SUCCEEDED && result.detail == checksum);
        CHECK(gb_provider_action_release(p, handle) == 0);
        while (p->busy)
            pact_advance(p, end);
        CHECK(gb_provider_action_submit_borrowed(p, epoch, &action, &wrong) == -EAGAIN);
        CHECK(gb_provider_action_release(p, retained[2]) == 0 &&
              gb_provider_action_next(p, &wrong, &result) == 1 &&
              wrong.operation == retained[1].operation);
        CHECK(gb_provider_action_release(p, retained[1]) == 0 &&
              gb_provider_action_next(p, &wrong, &result) == 1 &&
              wrong.operation == retained[3].operation);
        CHECK(gb_provider_action_release(p, retained[3]) == 0 &&
              gb_provider_action_next(p, &wrong, &result) == 0);
        free(image);
        uint32_t maximum_text = limits.wasm.max_input_bytes - GB_PROVIDER_HEADER -
                                GB_PROVIDER_LIMITS_RECORD - GB_RECORD_HEADER - 4 - 6 -
                                GB_CONFIG_HEADER - 2 * GB_CONFIG_NODE - 4;
        image = pact_make_action("reject", maximum_text + 1, &action, &checksum);
        CHECK(gb_provider_action_submit_borrowed(p, epoch, &action, &handle) == -EMSGSIZE);
        free(image);
        image = pact_make_action("reject", maximum_text, &action, &checksum);
        CHECK(gb_provider_action_submit_borrowed(p, epoch, &action, &handle) == 0 &&
              handle.operation != retained[3].operation);
        result = pact_wait_result(p, handle, end);
        CHECK(result.outcome == GB_ACTION_FAILED && result.status == -EINVAL &&
              result.detail == 50);
    } else if (mode <= 5) {
        if (mode == 5)
            for (unsigned i = 0; i < 3; ++i)
                CHECK(gb_provider_action_submit_borrowed(p, epoch, &action, &unoffered[i]) == 0);
        enum outbound_phase target = mode == 1   ? OUT_SELECT
                                     : mode == 2 ? OUT_ENCODE
                                     : mode == 3 ? OUT_COPY
                                     : mode == 4 ? OUT_SUBMIT
                                                 : OUT_DETACH;
        while (p->outbound.run.phase != target)
            pact_advance(p, end);
        CHECK(gb_provider_stop(p) == 0);
        if (mode == 5 && gb_provider__outbound_holds_input(p))
            CHECK(gb_provider_action_status(p, handle, &result) == -EINPROGRESS);
    } else if (mode == 8) {
        result = pact_wait_result(p, handle, end);
        CHECK(result.outcome == GB_ACTION_SUCCEEDED);
        free(image);
        image = nullptr;
    } else if (mode == 9) {
        while (p->queued || p->busy)
            pact_advance(p, end);
        CHECK(gb_worker_abort(worker, -ECANCELED) == 0);
    } else if (mode == 10 || mode == 11) {
        while (!(mode == 10 ? p->transaction.phase == TX_SCAN && p->transaction.scanned == 1
                            : p->transaction.phase == TX_ALLOCATE))
            pact_advance(p, end);
        if (mode == 11) {
            CHECK(gb_provider_action_status(p, handle, &result) == 0 &&
                  result.outcome == GB_ACTION_SUCCEEDED);
            free(image);
            image = nullptr;
        }
        CHECK(gb_provider_stop(p) == 0);
    }
    if (normal)
        CHECK(gb_provider_stop(p) == 0);
    while (!p->closed)
        pact_advance(p, end);
    if (mode == 5)
        for (unsigned i = 0; i < 3; ++i) {
            CHECK(gb_provider_action_status(p, unoffered[i], &result) == 0 &&
                  result.outcome == GB_ACTION_NOT_SENT);
            CHECK(gb_provider_action_release(p, unoffered[i]) == 0);
        }
    CHECK(gb_provider_action_status(p, handle, &result) == 0);
    enum gb_action_outcome expected = normal                    ? GB_ACTION_FAILED
                                      : mode <= 4               ? GB_ACTION_NOT_SENT
                                      : mode == 8 || mode == 11 ? GB_ACTION_SUCCEEDED
                                                                : GB_ACTION_UNKNOWN;
    CHECK(result.outcome == expected);
    if (expected == GB_ACTION_SUCCEEDED)
        CHECK(result.detail == checksum);
    free(image);
    CHECK(gb_provider_destroy(&p) == -EBUSY && p);
    CHECK(gb_provider_action_release(p, handle) == 0 &&
          gb_provider_action_release(p, handle) == -ESTALE);
    CHECK(gb_provider_destroy(&p) == 0 && gb_worker_destroy(&worker) == 0 &&
          gb_model_service_destroy(&preparer) == 0);
}

static void run_provider_action(const char *worker_bin, const char *probe_wasm,
                                const char *preparer_bin, const char *compiler_bin)
{
    gb_provider_set_turn_budget_for_test(1, 31);
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&pact_reactor, &config, &diagnostic) == 0 &&
          gb_services_create(&pact_services, pact_reactor) == 0);
    char path[] = "/tmp/gaybar-action-compile-XXXXXX";
    CHECK(mkdtemp(path) != nullptr);
    int cache = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(cache >= 0);
    gb_test_seed_cache(cache);
    int wasm = open(probe_wasm, O_RDONLY | O_CLOEXEC);
    int artifact = memfd_create("action-probe", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(wasm >= 0 && artifact >= 0);
    struct gb_worker *compiler;
    CHECK(gb_worker_start_compiler(&compiler, pact_reactor, 1, compiler_bin, wasm, artifact, cache,
                                   &pact_base_limits.wasm, test_now() + 15'000'000'000,
                                   false) == 0);
    pact_await_compiler(compiler, GB_WORKER_NOTICE_READY);
    CHECK(gb_worker_shutdown(compiler, test_deadline()) == 0);
    pact_await_compiler(compiler, GB_WORKER_NOTICE_CLOSED);
    CHECK(gb_worker_destroy(&compiler) == 0 && close(wasm) == 0);
    for (unsigned aot = 0; aot < 2; ++aot)
        for (unsigned mode = 0; mode < 20; ++mode)
            pact_run_mode(worker_bin, probe_wasm, preparer_bin, mode, aot != 0, artifact);
    CHECK(close(artifact) == 0);
    gb_test_wipe_dir(cache);
    CHECK(close(cache) == 0 && rmdir(path) == 0);
    CHECK(gb_services_destroy(&pact_services) == 0 && gb_reactor_destroy(&pact_reactor) == 0);
    gb_provider_set_turn_budget_for_test(0, 0);
}

/* ==========================================================================
 * 5. provider_outbound_test
 * ========================================================================== */

static struct gb_reactor *pout_reactor;
static struct gb_services *pout_services;
static constexpr uint32_t pout_maximum = 600000;
static const struct gb_provider_limits pout_limits = {
    .wasm = {.stack_bytes = 65536,
             .max_memory_pages = 256,
             .max_input_bytes = pout_maximum,
             .max_output_bytes = pout_maximum + 4},
    .call_timeout_ns = 5'000'000'000,
    .model_bytes = 16 * 1024 * 1024,
    .pending_events = 128};

static void pout_poll_events(uint64_t end)
{
    CHECK(gb_services_progress(pout_services) == 0 &&
          gb_services_wait_deadline(pout_services, end, &end) == 0);
    struct gb_io_event events[64];
    size_t count;
    CHECK(gb_reactor_poll(pout_reactor, events, 64, end, &count) == 0);
    for (size_t i = 0; i < count; ++i)
        CHECK(gb_event_dispatch(&events[i]) == 0);
}

static void pout_start(struct gb_worker **worker, struct gb_model_service **preparer,
                       uint64_t epoch, const char *program, const char *module,
                       const char *preparation)
{
    int fd = open(module, O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0 &&
          gb_worker_start(worker, pout_reactor, epoch, program, fd, &pout_limits.wasm,
                          test_deadline()) == 0 &&
          close(fd) == 0);
    struct gb_preparer_limits grant = {pout_limits.model_bytes, pout_limits.wasm.max_output_bytes,
                                       12};
    CHECK(gb_model_service_start(preparer, pout_reactor, epoch + 100, preparation, &grant,
                                 test_deadline()) == 0);
}

static void pout_await_ready(struct gb_worker *worker, struct gb_model_service *preparer)
{
    bool ready = false;
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(test_now() < end && gb_worker_progress(worker) == 0 &&
              gb_model_service_progress(preparer) == 0);
        struct gb_worker_notice notice;
        int next = gb_worker_next(worker, &notice);
        CHECK(next >= 0);
        if (next) {
            CHECK(notice.kind == GB_WORKER_NOTICE_READY && !notice.status);
            ready = true;
        }
        struct gb_model_service_status status;
        CHECK(gb_model_service_status(preparer, &status) == 0 && !status.closed);
        if (ready && status.ready)
            return;
        pout_poll_events(end);
    }
}

static uint8_t *pout_record(uint8_t *p, uint16_t kind, uint64_t operation, uint32_t bytes)
{
    gb_put_u32(p, 16 + bytes);
    p[4] = (uint8_t)kind;
    p[5] = (uint8_t)(kind >> 8);
    p[6] = p[7] = 0;
    gb_put_u64(p + 8, operation);
    return p + 16;
}

static void pout_frame(uint8_t *p, uint16_t call, uint32_t length, uint32_t records, uint64_t epoch,
                       uint64_t sequence)
{
    gb_put_u32(p, 0x31504247);
    p[4] = (uint8_t)call;
    p[5] = (uint8_t)(call >> 8);
    p[6] = p[7] = 0;
    gb_put_u32(p + 8, length);
    gb_put_u32(p + 12, records);
    gb_put_u64(p + 16, epoch);
    gb_put_u64(p + 24, sequence);
}

static uint32_t pout_event_oracle(uint8_t *p, const struct gb_service_result *event)
{
    uint32_t length = event->kind == GB_CAP_SNAPSHOT ? 48 + event->bytes.length : 36;
    uint8_t *body =
        pout_record(p, event->kind == GB_CAP_SNAPSHOT ? GB_EVENT_SNAPSHOT : GB_EVENT_TIMER,
                    event->operation, length - 16);
    gb_put_u64(body, event->capability);
    if (event->kind == GB_CAP_SNAPSHOT) {
        gb_put_u64(body + 8, event->source_id);
        gb_put_u64(body + 16, event->observed_ns);
        gb_put_u32(body + 24, (uint32_t)event->status);
        gb_put_u32(body + 28, event->bytes.length);
        memcpy(body + 32, event->bytes.data, event->bytes.length);
    } else {
        gb_put_u64(body + 8, event->observed_ns);
        gb_put_u32(body + 16, (uint32_t)event->status);
    }
    return length;
}

static void pout_echo(struct gb_provider *p, const uint8_t *expected, uint32_t length)
{
    bool received = false;
    uint64_t end = test_deadline();
    while (!received || p->outbound.run.phase != OUT_NONE) {
        CHECK(test_now() < end && gb_worker_progress(p->worker) == 0);
        struct gb_worker_notice notice;
        int next = gb_worker_next(p->worker, &notice);
        CHECK(next >= 0);
        if (next) {
            CHECK(!received && notice.kind == GB_WORKER_NOTICE_RESULT && !notice.status &&
                  notice.sequence == p->sequence && notice.records == 1 &&
                  notice.length == length + 4 && !memcmp(notice.bytes + 4, expected, length));
            received = true;
            CHECK(!gb_worker_input_pending(p->outbound.input));
            gb_provider__outbound_source_done(p);
        }
        if (p->outbound.run.phase != OUT_DETACH || received)
            CHECK(gb_provider__outbound_progress(p) >= 0);
        if (p->outbound.run.phase == OUT_NONE)
            break;
        bool local =
            p->outbound.run.phase != OUT_WAIT && (p->outbound.run.phase != OUT_DETACH || received);
        pout_poll_events(local ? test_now() : end);
    }
    CHECK(received && !p->busy && !gb_provider__outbound_holds_input(p));
    p->reserved = 0;
}

static void pout_encoded_batches(const char *program, const char *module, const char *preparation)
{
    enum { COUNT = 32 };
    struct gb_provider_grant grants[COUNT];
    char names[COUNT][4112];
    gb_capability capabilities[COUNT];
    for (unsigned i = 0; i < COUNT; ++i) {
        memset(names[i], 'n', 4097);
        int n = snprintf(names[i] + 4097, sizeof(names[i]) - 4097, "-%02u", i);
        CHECK(n == 3);
        if (i % 2) {
            CHECK(gb_services_grant_timer(pout_services, 401, 0, &capabilities[i]) == 0);
        } else {
            int fd = memfd_create("provider-input-source",
                                  MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
            uint32_t length = i == 0    ? 524287
                              : i == 2  ? 70001
                              : i == 4  ? 1
                              : i == 6  ? 127
                              : i == 8  ? 512
                              : i == 10 ? 513
                                        : i * 513 + 1;
            uint8_t *bytes = malloc(length);
            CHECK(fd >= 0 && bytes);
            for (uint32_t j = 0; j < length; ++j)
                bytes[j] = (uint8_t)(i + j * 17u);
            CHECK(write(fd, bytes, length) == length);
            free(bytes);
            char path[64];
            CHECK(snprintf(path, sizeof(path), "/proc/self/fd/%d", fd) < (int)sizeof(path));
            int input = open(path, O_RDONLY | O_CLOEXEC);
            CHECK(input >= 0 && close(fd) == 0 &&
                  gb_services_grant_snapshot(pout_services, 401, input, 550000, 1000 + i,
                                             &capabilities[i]) == 0);
        }
        grants[COUNT - 1 - i] =
            (struct gb_provider_grant){{(const uint8_t *)names[i], 4100}, capabilities[i]};
    }
    struct gb_worker *worker;
    struct gb_model_service *preparer;
    pout_start(&worker, &preparer, 401, program, module, preparation);
    pout_await_ready(worker, preparer);
    uint8_t *expected = malloc(pout_maximum), *config = malloc(65537);
    CHECK(expected && config);
    for (uint32_t i = 0; i < 65537; ++i)
        config[i] = (uint8_t)(i * 31u);
    struct gb_provider *p;
    CHECK(gb_provider_attach(&p, pout_services, worker, preparer, 401, &pout_limits, grants, COUNT,
                             (struct gb_bytes){config, 65537}) == 0);
    CHECK(gb_provider__invoke(p, GB_PROVIDER_INIT, (struct gb_bytes){}) == 0);
    uint32_t position = 32;
    uint8_t *body = pout_record(expected + position, GB_EVENT_LIMITS, 0, 12);
    gb_put_u32(body, pout_maximum);
    gb_put_u32(body + 4, pout_maximum + 4);
    gb_put_u32(body + 8, pout_limits.pending_events);
    position += 28;
    for (unsigned i = 0; i < COUNT; ++i) {
        body = pout_record(expected + position, GB_EVENT_GRANT, 0, 32 + 4100);
        gb_put_u64(body, capabilities[i]);
        gb_put_u64(body + 8, i % 2 ? 0 : 1000 + i);
        gb_put_u32(body + 16, i % 2 ? GB_CAP_TIMER : GB_CAP_SNAPSHOT);
        gb_put_u32(body + 20, 4100);
        gb_put_u64(body + 24, i % 2 ? 0 : 550000);
        memcpy(body + 32, names[i], 4100);
        position += 48 + 4100;
    }
    memcpy(pout_record(expected + position, GB_EVENT_CONFIG, 0, 65537), config, 65537);
    position += 16 + 65537;
    pout_frame(expected, GB_PROVIDER_INIT, position, COUNT + 2, 401, p->sequence);
    pout_echo(p, expected, position);
    free(config);
    CHECK(!gb_services_timer(pout_services, 401, capabilities[1], 1, test_now()));
    struct gb_service_result late;
    for (;;) {
        CHECK(!gb_services_progress(pout_services));
        int got = gb_services_next(pout_services, &late);
        CHECK(got >= 0);
        if (got)
            break;
        pout_poll_events(test_deadline());
    }
    CHECK(late.capability == capabilities[1] && !late.status && !p->queued);
    CHECK(!gb_provider__invoke(p, GB_PROVIDER_EVENTS, (struct gb_bytes){}));
    CHECK(!gb_provider_deliver(p, &late));
    body = pout_record(expected + 32, GB_EVENT_LIMITS, 0, 12);
    gb_put_u32(body, pout_maximum);
    gb_put_u32(body + 4, pout_maximum + 4);
    gb_put_u32(body + 8, pout_limits.pending_events - 1);
    pout_frame(expected, GB_PROVIDER_EVENTS, 60, 1, 401, p->sequence);
    pout_echo(p, expected, 60);
    CHECK(p->queued == 1);
    CHECK(!gb_provider__invoke(p, GB_PROVIDER_EVENTS, (struct gb_bytes){}));
    gb_put_u32(body + 8, pout_limits.pending_events);
    position = 60 + pout_event_oracle(expected + 60, &late);
    pout_frame(expected, GB_PROVIDER_EVENTS, position, 2, 401, p->sequence);
    pout_echo(p, expected, position);
    CHECK(!p->queued);
    for (unsigned i = 0; i < COUNT; ++i)
        CHECK((i % 2 ? gb_services_timer(pout_services, 401, capabilities[i], i == 1 ? 2 : 1,
                                         test_now() + 1'000'000)
                     : gb_services_snapshot(pout_services, 401, capabilities[i], 1)) == 0);
    struct gb_service_result events[COUNT], deferred = {};
    unsigned seen = 0;
    uint64_t end = test_deadline();
    while (seen < COUNT - 1 || !deferred.capability) {
        struct gb_service_result event;
        int next = gb_services_next(pout_services, &event);
        CHECK(next >= 0 && test_now() < end);
        if (!next) {
            CHECK(gb_services_progress(pout_services) == 0);
            pout_poll_events(end);
            continue;
        }
        CHECK(!event.status);
        if (!deferred.capability && event.kind == GB_CAP_TIMER)
            deferred = event;
        else {
            events[seen++] = event;
            CHECK(gb_provider_deliver(p, &event) == 0);
        }
    }
    unsigned consumed = 0;
    bool first = true;
    while (consumed < COUNT) {
        unsigned available = first ? COUNT - 1 : COUNT;
        unsigned records = 0;
        position = 32;
        body = pout_record(expected + position, GB_EVENT_LIMITS, 0, 12);
        gb_put_u32(body, pout_maximum);
        gb_put_u32(body + 4, pout_maximum + 4);
        position += 28;
        while (consumed + records < available) {
            const struct gb_service_result *event = &events[consumed + records];
            uint32_t n = event->kind == GB_CAP_SNAPSHOT ? 48 + event->bytes.length : 36;
            if (n > pout_maximum - position)
                break;
            position += pout_event_oracle(expected + position, event);
            ++records;
        }
        CHECK(records && gb_provider__invoke(p, GB_PROVIDER_EVENTS, (struct gb_bytes){}) == 0);
        if (first) {
            events[COUNT - 1] = deferred;
            CHECK(gb_provider_deliver(p, &deferred) == 0);
            first = false;
        }
        gb_put_u32(body + 8, pout_limits.pending_events - (COUNT - consumed) + records);
        pout_frame(expected, GB_PROVIDER_EVENTS, position, records + 1, 401, p->sequence);
        pout_echo(p, expected, position);
        consumed += records;
        CHECK(p->queued == COUNT - consumed);
    }
    CHECK(!p->queued && gb_services_revoke_owner(pout_services, 401) == 0 &&
          gb_worker_shutdown(worker, test_deadline()) == 0 &&
          gb_model_service_stop(preparer, test_deadline()) == 0);
    bool closed = false;
    end = test_deadline();
    for (;;) {
        CHECK(test_now() < end && gb_worker_progress(worker) == 0 &&
              gb_model_service_progress(preparer) == 0);
        struct gb_worker_notice notice;
        int next = gb_worker_next(worker, &notice);
        CHECK(next >= 0);
        if (next) {
            CHECK(notice.kind == GB_WORKER_NOTICE_CLOSED && !notice.status);
            closed = true;
        }
        struct gb_model_service_status status;
        CHECK(gb_model_service_status(preparer, &status) == 0);
        struct gb_service_stats pending;
        CHECK(gb_services_stats(pout_services, &pending) == 0);
        if (closed && status.closed && !pending.capabilities)
            break;
        pout_poll_events(end);
    }
    p->closed = true;
    CHECK(gb_provider_destroy(&p) == 0 && gb_worker_destroy(&worker) == 0 &&
          gb_model_service_destroy(&preparer) == 0);
    free(expected);
}

static void pout_restore_failure(const char *program, const char *module, const char *preparation)
{
    struct gb_worker *worker;
    struct gb_model_service *preparer;
    pout_start(&worker, &preparer, 402, program, module, preparation);
    struct gb_provider *p;
    CHECK(gb_provider_attach(&p, pout_services, worker, preparer, 402, &pout_limits, nullptr, 0,
                             (struct gb_bytes){}) == 0 &&
          gb_provider_pause(p, true) == 0);
    uint64_t end = test_deadline();
    while (!p->initialized || p->busy) {
        CHECK(test_now() < end && gb_provider_progress(p) == 0 && !p->fatal);
        struct gb_provider_status status;
        CHECK(gb_provider_status(p, &status) == 0);
        if (p->initialized && !p->busy)
            break;
        pout_poll_events(status.runnable ? test_now() : end);
    }
    uint8_t *state = malloc(550000);
    CHECK(state);
    memset(state, 0x5a, 550000);
    uint64_t sequence;
    CHECK(gb_provider_restore_borrowed(p, (struct gb_bytes){state, 550000}, &sequence) == 0);
    while (p->outbound.run.phase != OUT_WAIT)
        CHECK(gb_provider__outbound_progress(p) == 0);
    CHECK(gb_worker_input_pending(p->outbound.input) == 1 &&
          gb_worker_abort(worker, -ECANCELED) == 0);
    CHECK(gb_provider_progress(p) == 0 && p->fatal == -ECANCELED &&
          gb_provider_control_status(p, sequence) == -EINPROGRESS);
    for (;;) {
        CHECK(test_now() < end && gb_provider_progress(p) == 0);
        int status = gb_provider_control_status(p, sequence);
        if (state && status != -EINPROGRESS) {
            CHECK(status == -ECANCELED && !gb_worker_input_pending(p->outbound.input));
            memset(state, 0xa5, 550000);
            free(state);
            state = nullptr;
        }
        if (p->closed)
            break;
        struct gb_provider_status current;
        CHECK(gb_provider_status(p, &current) == 0);
        pout_poll_events(current.runnable ? test_now() : end);
    }
    CHECK(!state && gb_provider_destroy(&p) == 0 && gb_worker_destroy(&worker) == 0 &&
          gb_model_service_destroy(&preparer) == 0);
}

static void run_provider_outbound(const char *worker_bin, const char *echo_wasm,
                                  const char *empty_wasm, const char *preparer_bin)
{
    gb_provider_set_turn_budget_for_test(1, 31);
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&pout_reactor, &config, &diagnostic) == 0 &&
          gb_services_create(&pout_services, pout_reactor) == 0);
    pout_encoded_batches(worker_bin, echo_wasm, preparer_bin);
    pout_restore_failure(worker_bin, empty_wasm, preparer_bin);
    CHECK(gb_services_destroy(&pout_services) == 0 && gb_reactor_destroy(&pout_reactor) == 0);
    gb_provider_set_turn_budget_for_test(0, 0);
}

/* ==========================================================================
 * 6. provider_lifetime_test
 * ========================================================================== */

static struct gb_reactor *plife_reactor;
static struct gb_services *plife_services;

static void plife_advance(struct gb_provider *p, uint64_t end, bool poll)
{
    CHECK(test_now() < end && gb_provider_progress(p) == 0 &&
          gb_services_progress(plife_services) == 0);
    struct gb_service_result event;
    int next;
    while ((next = gb_services_next(plife_services, &event)) > 0) {
        int result = gb_provider_deliver(p, &event);
        if (result == -EAGAIN) {
            CHECK(gb_services_defer(plife_services, event.owner, event.capability,
                                    event.operation) == 0);
            break;
        }
        CHECK(result == 0);
    }
    CHECK(next >= 0);
    if (!poll)
        return;
    struct gb_provider_status status;
    CHECK(gb_provider_status(p, &status) == 0);
    struct gb_service_stats stats;
    CHECK(gb_services_stats(plife_services, &stats) == 0);
    if (status.closed && !stats.capabilities)
        return;
    struct gb_io_event events[64];
    size_t count;
    uint64_t wake;
    CHECK(gb_services_wait_deadline(plife_services, status.runnable ? 0 : end, &wake) == 0 &&
          gb_reactor_poll(plife_reactor, events, 64, wake, &count) == 0);
    for (size_t i = 0; i < count; ++i)
        CHECK(gb_event_dispatch(&events[i]) == 0);
}

static void run_provider_lifetime(const char *worker_bin, const char *cpu_wasm,
                                  const char *preparer_bin)
{
    gb_provider_set_turn_budget_for_test(1, 127);
    char path[] = "/tmp/gaybar-provider-lifetime-XXXXXX";
    int file = mkstemp(path);
    CHECK(file >= 0);
    FILE *stream = fdopen(file, "w");
    CHECK(stream);
    fputs("cpu 20000 0 20000 160000 0 0 0 0 0 0\n", stream);
    for (unsigned i = 0; i < 20000; ++i)
        fprintf(stream, "cpu%u 1 0 1 8 0 0 0 0 0 0\n", i);
    CHECK(fclose(stream) == 0);
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&plife_reactor, &config, &diagnostic) == 0 &&
          gb_services_create(&plife_services, plife_reactor) == 0);
    struct gb_provider_limits limits = {
        .wasm = {.stack_bytes = 65536,
                 .max_memory_pages = 2048,
                 .max_input_bytes = 2 * 1024 * 1024 + GB_PROVIDER_HEADER +
                                    GB_PROVIDER_LIMITS_RECORD + GB_RECORD_HEADER + 32,
                 .max_output_bytes = 8 * 1024 * 1024,
                 .capabilities = GB_WASM_CAP_MONOTONIC},
        .call_timeout_ns = 10'000'000'000,
        .model_bytes = 64 * 1024 * 1024,
        .pending_events = 16};
    for (unsigned mode = 0; mode < 4; ++mode) {
        uint64_t epoch = 101 + mode;
        int source = open(path, O_RDONLY | O_CLOEXEC), wasm = open(cpu_wasm, O_RDONLY | O_CLOEXEC);
        CHECK(source >= 0 && wasm >= 0);
        gb_capability snapshot, timer;
        CHECK(gb_services_grant_snapshot(plife_services, epoch, source, 2 * 1024 * 1024, 901 + mode,
                                         &snapshot) == 0 &&
              gb_services_grant_timer(plife_services, epoch, 0, &timer) == 0);
        struct gb_worker *worker;
        CHECK(gb_worker_start(&worker, plife_reactor, epoch, worker_bin, wasm, &limits.wasm,
                              test_deadline()) == 0 &&
              close(wasm) == 0);
        struct gb_preparer_limits preparation_limits = {limits.model_bytes,
                                                        limits.wasm.max_output_bytes, 12};
        struct gb_model_service *preparer;
        CHECK(gb_model_service_start(&preparer, plife_reactor, 201 + mode, preparer_bin,
                                     &preparation_limits, test_deadline()) == 0);
        struct gb_provider_grant grants[] = {{GB_BYTES_LITERAL("stats"), snapshot},
                                             {GB_BYTES_LITERAL("schedule"), timer}};
        uint8_t cadence[GB_CONFIG_HEADER + 2 * GB_CONFIG_NODE + sizeof("interval") - 1];
        uint32_t config_length;
        CHECK(gb_config_encode_u64(cadence, sizeof(cadence), GB_BYTES_LITERAL("interval"),
                                   1'000'000, &config_length) == 0);
        struct gb_provider *p;
        CHECK(gb_provider_attach(&p, plife_services, worker, preparer, epoch, &limits, grants, 2,
                                 (struct gb_bytes){cadence, config_length}) == 0);
        uint64_t end = test_now() + 20'000'000'000;
        struct gb_model *held = nullptr;
        for (;;) {
            plife_advance(p, end, false);
            CHECK(!p->fatal);
            if (mode && p->revision && !held) {
                CHECK(gb_provider_model(p, GB_BYTES_LITERAL("cpu"), &held) == 0 &&
                      gb_model_rows(held) == 20001);
            }
            bool target = mode == 3 ? p->revision == 2 && p->transaction.phase == TX_RETIRE
                                    : p->transaction.phase == TX_WAIT && (!mode || held);
            if (target)
                break;
            plife_advance(p, end, true);
        }
        uint64_t previous = p->revision;
        CHECK(previous == (mode == 0 ? 0u : mode == 3 ? 2u : 1u));
        struct gb_provider *same = p;
        CHECK(gb_provider_destroy(&p) == -EBUSY && p == same);
        if (mode == 0)
            CHECK(gb_provider_stop(p) == 0);
        else if (mode == 2)
            CHECK(gb_model_service_abort(preparer, -ECANCELED) == 0);
        else
            CHECK(gb_worker_abort(worker, -ECANCELED) == 0);
        do {
            plife_advance(p, end, false);
            CHECK(p->revision == previous);
            struct gb_service_stats pending;
            CHECK(gb_services_stats(plife_services, &pending) == 0);
            if (p->closed && !pending.capabilities)
                break;
            if (!p->closed)
                CHECK(gb_provider_destroy(&p) == -EBUSY && p == same);
            plife_advance(p, end, true);
        } while (true);
        struct gb_model_service_status status;
        CHECK(gb_model_service_status(preparer, &status) == 0 && status.closed && !status.busy &&
              !status.result_pending && p->transaction.phase == TX_NONE);
        if (mode)
            CHECK(p->fatal == -ECANCELED);
        CHECK(gb_provider_destroy(&p) == 0 && gb_worker_destroy(&worker) == 0 &&
              gb_model_service_destroy(&preparer) == 0);
        if (held) {
            CHECK(gb_model_rows(held) == 20001 && gb_model_source(held) == 901 + mode &&
                  gb_model_row_id(held, 20000) == 20000);
            gb_model_release(held);
        }
        struct gb_service_stats stats;
        CHECK(gb_services_stats(plife_services, &stats) == 0 && !stats.capabilities &&
              !stats.operations && !stats.ready);
    }
    CHECK(gb_services_destroy(&plife_services) == 0 && gb_reactor_destroy(&plife_reactor) == 0 &&
          unlink(path) == 0);
    gb_provider_set_turn_budget_for_test(0, 0);
}

/* ==========================================================================
 * 7. provider_stream_test
 * ========================================================================== */

static struct gb_reactor *pstr_reactor;
static struct gb_services *pstr_services;

static struct gb_worker_notice pstr_await(struct gb_worker *worker, enum gb_worker_notice_kind kind)
{
    uint64_t end = test_now() + 15'000'000'000;
    for (;;) {
        CHECK(gb_worker_progress(worker) == 0 && test_now() < end);
        struct gb_worker_notice n;
        int got = gb_worker_next(worker, &n);
        CHECK(got >= 0);
        if (got) {
            CHECK(n.kind == kind && !n.status);
            return n;
        }
        struct gb_io_event events[32];
        size_t count;
        CHECK(gb_reactor_poll(pstr_reactor, events, 32, end, &count) == 0);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
}

static uint64_t pstr_column(struct gb_model *m, const char *name)
{
    uint32_t col;
    struct gb_model_value value;
    CHECK(gb_model_find_column(m, (struct gb_bytes){(const uint8_t *)name, (uint32_t)strlen(name)},
                               &col) == 0 &&
          gb_model_get(m, 0, col, &value) == 0 && value.present);
    return value.integer;
}

static void pstr_run(const char *worker_path, const char *preparer_path, int module, int artifact,
                     bool aot, bool interrupt, uint32_t credits)
{
    const uint64_t owner = 10;
    struct gb_provider_limits limits = {.wasm = {.stack_bytes = 65536,
                                                 .max_memory_pages = 1024,
                                                 .max_input_bytes = 65536,
                                                 .max_output_bytes = 1 << 20,
                                                 .capabilities = GB_WASM_CAP_MONOTONIC},
                                        .call_timeout_ns = 15'000'000'000,
                                        .model_bytes = 1 << 24,
                                        .pending_events = credits};
    int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    CHECK(listener >= 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    CHECK(snprintf(address.sun_path + 1, sizeof(address.sun_path) - 1,
                   "gb-provider-stream-%ld-%d-%d-%u", (long)getpid(), aot, interrupt,
                   credits) > 0 &&
          bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0 &&
          listen(listener, 8) == 0);
    struct gb_endpoint_options endpoint_options = {.connect_timeout_ns = 5'000'000'000,
                                                   .allocation_bytes = 1 << 20,
                                                   .connections = 2,
                                                   .receive_bytes = 7,
                                                   .send_bytes = 1 << 19,
                                                   .socket_send_bytes = 4096};
    gb_capability endpoint;
    CHECK(gb_services_grant_endpoint(pstr_services, owner, (struct sockaddr *)&address,
                                     sizeof(address), 99, &endpoint_options, &endpoint) == 0);
    struct gb_service_owner_lease lease = {0};
    CHECK(gb_services_owner_hold(pstr_services, owner, &lease) == 0);
    struct gb_worker *worker;
    CHECK((aot ? gb_worker_start_aot(&worker, pstr_reactor, owner, worker_path, artifact,
                                     &limits.wasm, test_deadline())
               : gb_worker_start(&worker, pstr_reactor, owner, worker_path, module, &limits.wasm,
                                 test_deadline())) == 0);
    struct gb_model_service *preparer;
    struct gb_preparer_limits preparation = {limits.model_bytes, limits.wasm.max_output_bytes, 12};
    CHECK(gb_model_service_start(&preparer, pstr_reactor, 20, preparer_path, &preparation,
                                 test_deadline()) == 0);
    uint8_t configuration[GB_CONFIG_HEADER + GB_CONFIG_NODE];
    uint32_t config_bytes;
    const struct gb_config_value empty = {.kind = GB_CONFIG_TABLE, .children = {1, 0}};
    CHECK(gb_config_encode(configuration, sizeof(configuration), &empty, 1, 0, &config_bytes,
                           nullptr) == 0);
    struct gb_provider_grant grant = {GB_BYTES_LITERAL("network"), endpoint};
    struct gb_provider *provider;
    CHECK((aot ? gb_provider_attach(&provider, pstr_services, worker, preparer, owner, &limits,
                                    &grant, 1, (struct gb_bytes){configuration, config_bytes})
               : gb_provider_attach_group(
                     &provider, pstr_services, worker, preparer, owner, &limits, &grant, 1,
                     (struct gb_bytes){configuration, config_bytes}, &lease)) == 0);
    int peer = -1;
    uint32_t received = 0, replied = 0, copies = 0;
    bool stopping = false, saw_zero_cancel = false;
    uint64_t end = test_now() + 30'000'000'000;
    for (;;) {
        CHECK(test_now() < end && gb_provider_progress(provider) == 0 &&
              gb_services_progress(pstr_services) == 0);
        struct gb_service_result event;
        int got;
        while ((got = gb_services_next(pstr_services, &event)) > 0) {
            if (interrupt && event.kind == GB_CAP_STREAM_WRITE && event.status == -ECANCELED) {
                CHECK(event.bytes.length == 8 && !gb_get_u64(event.bytes.data));
                saw_zero_cancel = true;
            }
            int r = gb_provider_deliver(provider, &event);
            CHECK(!r || r == -EAGAIN);
            if (r)
                CHECK(gb_services_defer(pstr_services, event.owner, event.capability,
                                        event.operation) == 0);
            if (r)
                break;
        }
        CHECK(got >= 0);
        if (peer < 0) {
            peer = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
            CHECK(peer >= 0 || errno == EAGAIN);
        }
        if (peer >= 0) {
            uint8_t bytes[16384];
            ssize_t n = recv(peer, bytes, sizeof(bytes), 0);
            CHECK(n >= 0 || errno == EAGAIN);
            if (provider->transaction.phase == TX_WRITE) {
                CHECK(n < 0 && errno == EAGAIN && !received);
                ++copies;
                if (interrupt && !stopping && provider->transaction.copied) {
                    CHECK(gb_provider_stop(provider) == 0);
                    stopping = true;
                }
            }
            if (n > 0) {
                CHECK(!interrupt);
                for (ssize_t i = 0; i < n; ++i)
                    CHECK(bytes[i] == 'q');
                received += (uint32_t)n;
            }
            if (!interrupt && received == 200000 && replied < 3) {
                CHECK(send(peer, &"OK\n"[replied], 1, MSG_NOSIGNAL) == 1);
                ++replied;
            }
        }
        struct gb_provider_status status;
        CHECK(gb_provider_status(provider, &status) == 0);
        if (status.fatal_error) {
            struct gb_wasm_error error;
            int r = gb_provider_diagnostic(provider, &error);
            fprintf(stderr, "stream provider fatal %d detail=%s guest=%d\n", status.fatal_error,
                    r ? "unavailable" : error.detail, r ? 0 : error.guest_status);
        }
        CHECK(!status.fatal_error);
        if (!interrupt && !stopping) {
            struct gb_model *model;
            int r = gb_provider_model(provider, GB_BYTES_LITERAL("state"), &model);
            CHECK(!r || r == -ENOENT);
            if (!r) {
                bool done = pstr_column(model, "closed") != 0;
                if (done)
                    CHECK(pstr_column(model, "cancel_seen") &&
                          pstr_column(model, "read_canceled") &&
                          pstr_column(model, "received") == 3 && pstr_column(model, "written") &&
                          (credits != 1 || pstr_column(model, "wake_turns")));
                gb_model_release(model);
                if (done) {
                    CHECK(gb_provider_stop(provider) == 0);
                    stopping = true;
                }
            }
        }
        if (status.closed)
            break;
        uint64_t wake;
        CHECK(gb_services_wait_deadline(pstr_services, status.runnable ? 0 : test_now() + 1'000'000,
                                        &wake) == 0);
        struct gb_io_event events[32];
        size_t count;
        CHECK(gb_reactor_poll(pstr_reactor, events, 32, wake, &count) == 0);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
    CHECK(copies >= (interrupt ? 1u : 2u) && stopping &&
          (interrupt ? saw_zero_cancel && !received : received == 200000));
    struct gb_model *model;
    CHECK(gb_provider_model(provider, GB_BYTES_LITERAL("bulk"), &model) == 0);
    uint32_t text;
    struct gb_model_value value;
    CHECK(gb_model_find_column(model, GB_BYTES_LITERAL("text"), &text) == 0 &&
          gb_model_get(model, 0, text, &value) == 0 && value.present &&
          value.text.length == 200000);
    for (uint32_t i = 0; i < value.text.length; ++i)
        CHECK(value.text.data[i] == 'q');
    gb_model_release(model);
    CHECK(gb_provider_destroy(&provider) == 0 && gb_worker_destroy(&worker) == 0 &&
          gb_model_service_destroy(&preparer) == 0);
    bool active, drained;
    CHECK(gb_services_owner_state(&lease, &active, &drained) == 0 && !active && drained &&
          gb_services_owner_release(&lease) == 0);
    CHECK(peer >= 0 && close(peer) == 0 && close(listener) == 0 &&
          gb_services_progress(pstr_services) == 0);
}

static void run_provider_stream(const char *worker_bin, const char *compiler_bin,
                                const char *preparer_bin, const char *stream_wasm)
{
    gb_provider_set_turn_budget_for_test(0, 4096);
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&pstr_reactor, &config, &diagnostic) == 0 &&
          gb_services_create(&pstr_services, pstr_reactor) == 0);
    int module = open(stream_wasm, O_RDONLY | O_CLOEXEC);
    char path[] = "/tmp/gb-stream-provider-cache-XXXXXX";
    CHECK(mkdtemp(path) != nullptr);
    int cache = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(cache >= 0);
    gb_test_seed_cache(cache);
    int artifact =
        memfd_create("stream-provider", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(module >= 0 && artifact >= 0);
    struct gb_wasm_limits limits = {.stack_bytes = 65536,
                                    .max_memory_pages = 1024,
                                    .max_input_bytes = 65536,
                                    .max_output_bytes = 1 << 20,
                                    .capabilities = GB_WASM_CAP_MONOTONIC};
    struct gb_worker *compiler;
    CHECK(gb_worker_start_compiler(&compiler, pstr_reactor, 1, compiler_bin, module, artifact,
                                   cache, &limits, test_now() + 15'000'000'000, false) == 0);
    (void)pstr_await(compiler, GB_WORKER_NOTICE_READY);
    CHECK(gb_worker_shutdown(compiler, test_deadline()) == 0);
    (void)pstr_await(compiler, GB_WORKER_NOTICE_CLOSED);
    CHECK(gb_worker_destroy(&compiler) == 0);
    for (unsigned mode = 0; mode < 2; ++mode)
        for (unsigned credits = 1; credits <= 16; credits *= 16) {
            pstr_run(worker_bin, preparer_bin, module, artifact, mode != 0, false, credits);
            pstr_run(worker_bin, preparer_bin, module, artifact, mode != 0, true, credits);
        }
    CHECK(close(module) == 0 && close(artifact) == 0 && gb_services_destroy(&pstr_services) == 0 &&
          gb_reactor_destroy(&pstr_reactor) == 0);
    gb_test_wipe_dir(cache);
    CHECK(close(cache) == 0 && rmdir(path) == 0);
    gb_provider_set_turn_budget_for_test(0, 0);
}

/* ==========================================================================
 * 8. configuration_worker_test
 * ========================================================================== */

static const struct gb_wasm_limits cfgw_limits = {.stack_bytes = 65536,
                                                  .max_memory_pages = 2048,
                                                  .max_input_bytes = 8 << 20,
                                                  .max_output_bytes = 4 << 20,
                                                  .capabilities = GB_WASM_CAP_MONOTONIC};
static struct gb_reactor *cfgw_reactor;

static struct gb_worker_notice cfgw_await(struct gb_worker *worker, enum gb_worker_notice_kind kind)
{
    uint64_t end = test_now() + 15'000'000'000;
    for (;;) {
        CHECK(test_now() < end && gb_worker_progress(worker) == 0);
        struct gb_worker_notice notice;
        int r = gb_worker_next(worker, &notice);
        CHECK(r >= 0);
        if (r) {
            if (notice.kind == GB_WORKER_NOTICE_FAILED && kind == GB_WORKER_NOTICE_CLOSED)
                continue;
            CHECK(notice.kind == kind);
            return notice;
        }
        struct gb_io_event events[32];
        size_t count;
        CHECK(gb_reactor_poll(cfgw_reactor, events, 32, end, &count) == 0);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
}

static uint8_t *cfgw_record(uint8_t *p, enum gb_record_kind kind, uint32_t bytes)
{
    gb_put_u32(p, GB_RECORD_HEADER + bytes);
    p[4] = (uint8_t)kind;
    p[5] = (uint8_t)(kind >> 8);
    p[6] = p[7] = 0;
    gb_put_u64(p + 8, 0);
    return p + GB_RECORD_HEADER;
}

static struct gb_worker_notice cfgw_invoke(struct gb_worker *worker, uint64_t epoch,
                                           uint64_t sequence, enum gb_provider_call call,
                                           struct gb_bytes payload, bool configuration)
{
    uint32_t count = 1 + (payload.length ? 1u : 0u);
    uint32_t event_prefix = call == GB_PROVIDER_EVENTS ? 32 : 0;
    uint32_t size = GB_PROVIDER_HEADER + count * GB_RECORD_HEADER + payload.length + event_prefix +
                    GB_PROVIDER_LIMITS_BYTES;
    uint8_t *input = calloc(1, size);
    CHECK(input);
    struct gb_provider_header header = {call, size, count, epoch, sequence};
    gb_provider_header_write(input, &header);
    uint8_t *at = input + GB_PROVIDER_HEADER;
    uint8_t *metadata = cfgw_record(at, GB_EVENT_LIMITS, GB_PROVIDER_LIMITS_BYTES);
    gb_put_u32(metadata, cfgw_limits.max_input_bytes);
    gb_put_u32(metadata + 4, cfgw_limits.max_output_bytes);
    gb_put_u32(metadata + 8, call == GB_PROVIDER_SAVE || call == GB_PROVIDER_SHUTDOWN ? 0 : 64);
    at = metadata + GB_PROVIDER_LIMITS_BYTES;
    if (count > 1) {
        enum gb_record_kind kind = configuration  ? GB_EVENT_CONFIG
                                   : event_prefix ? GB_EVENT_SNAPSHOT
                                                  : GB_COMMAND_STATE;
        uint8_t *p = cfgw_record(at, kind, payload.length + event_prefix);
        if (event_prefix) {
            gb_put_u64(p, 1);
            gb_put_u64(p + 8, 1);
            gb_put_u64(p + 16, test_now());
            gb_put_u32(p + 24, 0);
            gb_put_u32(p + 28, payload.length);
            p += event_prefix;
        }
        if (payload.length)
            memcpy(p, payload.data, payload.length);
    }
    uint64_t actual;
    CHECK(gb_worker_invoke(worker, input, size, test_now() + 15'000'000'000, &actual) == 0 &&
          actual == sequence);
    memset(input, 0xa5, size);
    free(input);
    return cfgw_await(worker, GB_WORKER_NOTICE_RESULT);
}

static void cfgw_reply(struct gb_worker_notice notice, enum gb_provider_call call,
                       struct gb_bytes saved)
{
    if (notice.status)
        fprintf(stderr, "configuration worker: %d guest=%d %s\n", notice.status,
                notice.diagnostic.guest_status, notice.diagnostic.detail);
    CHECK(!notice.status && notice.records == 1 && notice.length >= GB_PROVIDER_HEADER + 4);
    CHECK(gb_get_u32(notice.bytes) == notice.length - 4);
    struct gb_provider_header header;
    struct gb_record_view records[1];
    CHECK(gb_provider_records_read(notice.bytes + 4, notice.length - 4, records, 1, &header) == 0);
    CHECK(header.call == (call | GB_PROVIDER_REPLY));
    if (call == GB_PROVIDER_SAVE)
        CHECK(header.records == 1 && records[0].kind == GB_COMMAND_STATE &&
              records[0].payload.length == saved.length &&
              !memcmp(records[0].payload.data, saved.data, saved.length));
    else
        CHECK(!header.records);
}

static void run_configuration_worker(const char *worker_bin, const char *compiler_bin,
                                     const char *probe_wasm)
{
    char *source = nullptr;
    size_t length;
    FILE *f = open_memstream(&source, &length);
    CHECK(f);
    fputs("blob \"", f);
    for (unsigned i = 0; i < 131072; ++i)
        fputc('a' + (int)(i % 26), f);
    fputs("\"\ndurations \"0.0000000000025h\" \"18446744073.709551615s\" "
          "\"0.0000000000003125d\"\nnested {",
          f);
    for (unsigned i = 0; i < 5000; ++i)
        fputs("-{", f);
    fputs("- value=(date-time)\"1979-05-27T07:32Z\" label=\"a\\u{0}é\" real=#nan negative=-2 "
          "yes=#true",
          f);
    for (unsigned i = 0; i < 5000; ++i)
        fputc('}', f);
    fputc('}', f);
    CHECK(fclose(f) == 0 && length <= UINT32_MAX);
    struct gb_schema_error error;
    struct gb_config_image image = {};
    CHECK(!gb_kdl_config((struct gb_bytes){(const uint8_t *)source, (uint32_t)length}, 1 << 27,
                         &image, &error));
    free(source);
    struct gb_bytes config = {image.data, image.length};
    struct gb_ring_config ring = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&cfgw_reactor, &ring, &diagnostic) == 0);
    int module = open(probe_wasm, O_RDONLY | O_CLOEXEC);
    char cache_path[] = "/tmp/gaybar-config-worker-XXXXXX";
    CHECK(mkdtemp(cache_path) != nullptr);
    int cache = open(cache_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(cache >= 0);
    gb_test_seed_cache(cache);
    int artifact =
        memfd_create("configuration-probe", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(module >= 0 && artifact >= 0);
    struct gb_worker *compiler;
    CHECK(gb_worker_start_compiler(&compiler, cfgw_reactor, 1, compiler_bin, module, artifact,
                                   cache, &cfgw_limits, test_now() + 15'000'000'000, false) == 0);
    CHECK(!cfgw_await(compiler, GB_WORKER_NOTICE_READY).status);
    CHECK(gb_worker_shutdown(compiler, test_deadline()) == 0);
    (void)cfgw_await(compiler, GB_WORKER_NOTICE_CLOSED);
    CHECK(gb_worker_destroy(&compiler) == 0);
    uint8_t *large = malloc(4 << 20);
    CHECK(large);
    memset(large, 0xc7, 4 << 20);
    for (unsigned mode = 0; mode < 2; ++mode) {
        struct gb_worker *worker;
        uint64_t epoch = 10 + mode;
        CHECK((mode ? gb_worker_start_aot(&worker, cfgw_reactor, epoch, worker_bin, artifact,
                                          &cfgw_limits, test_deadline())
                    : gb_worker_start(&worker, cfgw_reactor, epoch, worker_bin, module,
                                      &cfgw_limits, test_deadline())) == 0);
        CHECK(!cfgw_await(worker, GB_WORKER_NOTICE_READY).status);
        cfgw_reply(cfgw_invoke(worker, epoch, 1, GB_PROVIDER_INIT, config, true), GB_PROVIDER_INIT,
                   config);
        cfgw_reply(cfgw_invoke(worker, epoch, 2, GB_PROVIDER_SAVE, (struct gb_bytes){}, false),
                   GB_PROVIDER_SAVE, config);
        cfgw_reply(cfgw_invoke(worker, epoch, 3, GB_PROVIDER_RESTORE,
                               (struct gb_bytes){large, 3 << 20}, false),
                   GB_PROVIDER_RESTORE, config);
        cfgw_reply(cfgw_invoke(worker, epoch, 4, GB_PROVIDER_EVENTS,
                               (struct gb_bytes){large, 4 << 20}, false),
                   GB_PROVIDER_EVENTS, config);
        cfgw_reply(cfgw_invoke(worker, epoch, 5, GB_PROVIDER_SAVE, (struct gb_bytes){}, false),
                   GB_PROVIDER_SAVE, config);
        cfgw_reply(cfgw_invoke(worker, epoch, 6, GB_PROVIDER_SHUTDOWN, (struct gb_bytes){}, false),
                   GB_PROVIDER_SHUTDOWN, config);
        CHECK(gb_worker_shutdown(worker, test_deadline()) == 0);
        (void)cfgw_await(worker, GB_WORKER_NOTICE_CLOSED);
        CHECK(gb_worker_destroy(&worker) == 0);
    }
    for (unsigned bad = 0; bad < 3; ++bad) {
        struct gb_worker *worker;
        uint64_t epoch = 20 + bad;
        struct gb_wasm_limits constrained = cfgw_limits;
        if (bad == 2)
            constrained.max_memory_pages = 8;
        CHECK(gb_worker_start_aot(&worker, cfgw_reactor, epoch, worker_bin, artifact, &constrained,
                                  test_deadline()) == 0);
        CHECK(!cfgw_await(worker, GB_WORKER_NOTICE_READY).status);
        uint8_t legacy[8] = {};
        struct gb_bytes wrong = bad ? config : (struct gb_bytes){legacy, sizeof(legacy)};
        uint32_t original = gb_get_u32(image.data + 4);
        if (bad == 1)
            gb_put_u32(image.data + 4, 0);
        struct gb_worker_notice notice =
            cfgw_invoke(worker, epoch, 1, GB_PROVIDER_INIT, wrong, true);
        CHECK(notice.status < 0 && notice.diagnostic.stage == GB_WASM_INVOKE &&
              notice.diagnostic.guest_status == (bad == 2 ? -GB_ENOMEM : -GB_EPROTO) &&
              !notice.records);
        gb_put_u32(image.data + 4, original);
        CHECK(gb_worker_abort(worker, -ECANCELED) == 0);
        (void)cfgw_await(worker, GB_WORKER_NOTICE_CLOSED);
        CHECK(gb_worker_destroy(&worker) == 0);
    }
    free(large);
    gb_config_image_free(&image);
    CHECK(close(module) == 0 && close(artifact) == 0 && gb_reactor_destroy(&cfgw_reactor) == 0);
    gb_test_wipe_dir(cache);
    CHECK(close(cache) == 0 && rmdir(cache_path) == 0);
}

/* ==========================================================================
 * 9. module_test
 * ========================================================================== */

static void mod_run(const char *compiler_bin, const char *worker_bin, const char *preparer_bin,
                    unsigned scenario, int cache, int source, int empty)
{
    struct gb_reactor *reactor;
    struct gb_services *services;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&reactor, &config, &diagnostic) == 0);
    CHECK(gb_services_create(&services, reactor) == 0);
    char path[] = "/tmp/gaybar-launch-source-XXXXXX";
    int writable = mkstemp(path);
    CHECK(writable >= 0);
    const char sample[] = "MemTotal: 8192 kB\nMemAvailable: 4096 kB\n";
    CHECK(write(writable, sample, sizeof(sample) - 1) == sizeof(sample) - 1);
    int snapshot = open(path, O_RDONLY | O_CLOEXEC);
    CHECK(snapshot >= 0 && unlink(path) == 0 && close(writable) == 0);
    struct gb_provider_grant grants[2] = {{.name = GB_BYTES_LITERAL("stats")},
                                          {.name = GB_BYTES_LITERAL("schedule")}};
    CHECK(gb_services_grant_snapshot(services, 1, snapshot, 4096, 1, &grants[0].capability) == 0);
    CHECK(gb_services_grant_timer(services, 1, 0, &grants[1].capability) == 0);
    uint8_t interval[GB_CONFIG_HEADER + 3 * GB_CONFIG_NODE + sizeof("interval") - 1 +
                     sizeof("unknown") - 1];
    uint32_t config_length;
    CHECK(gb_config_encode_u64(interval, sizeof(interval), GB_BYTES_LITERAL("interval"), 20'000'000,
                               &config_length) == 0);
    if (scenario == 8) {
        const struct gb_config_value values[] = {
            {.kind = GB_CONFIG_TABLE, .children = {1, 2}},
            {.key = GB_BYTES_LITERAL("interval"), .kind = GB_CONFIG_U64, .bits = 20'000'000},
            {.key = GB_BYTES_LITERAL("unknown"), .kind = GB_CONFIG_BOOL, .bits = 1}};
        CHECK(gb_config_encode(interval, sizeof(interval), values, 3, 0, &config_length, nullptr) ==
              0);
    }
    struct gb_module_spec spec = {.compiler = compiler_bin,
                                  .worker = scenario == 4 ? "/missing/gaybar-worker" : worker_bin,
                                  .preparer =
                                      scenario == 5 ? "/missing/gaybar-prepare" : preparer_bin,
                                  .provider_epoch = 1,
                                  .startup_deadline_ns = test_deadline(),
                                  .compiler_epoch = 2,
                                  .preparer_epoch = 3,
                                  .limits = {.wasm = {.stack_bytes = 65536,
                                                      .max_memory_pages = 4096,
                                                      .max_input_bytes = 8192,
                                                      .max_output_bytes = 1 << 20,
                                                      .capabilities = GB_WASM_CAP_MONOTONIC},
                                             .call_timeout_ns = 5'000'000'000,
                                             .model_bytes = 1 << 23,
                                             .pending_events = scenario == 6 ? 0 : 64},
                                  .grants = grants,
                                  .grant_count = 2,
                                  .config = {interval, config_length}};
    struct gb_module *module;
    int r = gb_module_start(&module, reactor, services, &spec,
                            scenario == 3   ? empty
                            : scenario == 7 ? -1
                                            : source,
                            cache);
    CHECK(module && (scenario == 7 ? r < 0 : !r));
    bool stopped = false, published = false;
    struct gb_model *retained = nullptr;
    if (!scenario) {
        CHECK(gb_module_stop(module) == 0);
        stopped = true;
    }
    uint64_t end = test_now() + 15'000'000'000;
    for (;;) {
        CHECK(test_now() < end);
        CHECK(gb_module_progress(module) == 0);
        struct gb_module_status status;
        CHECK(gb_module_status(module, &status) == 0);
        if ((scenario == 1 && status.attached) || (scenario == 2 && status.provider.revision)) {
            if (scenario == 2 && !published) {
                CHECK(gb_module_get_model(module, GB_BYTES_LITERAL("summary"), &retained) == 0);
                published = true;
            }
            if (!stopped) {
                CHECK(gb_module_stop(module) == 0);
                stopped = true;
            }
        }
        CHECK(gb_services_progress(services) == 0);
        struct gb_service_stats stats;
        CHECK(gb_services_stats(services, &stats) == 0);
        bool runnable = status.provider.runnable;
        for (uint64_t i = 0; i < stats.ready; ++i) {
            struct gb_service_result event;
            CHECK(gb_services_next(services, &event) == 1);
            r = gb_module_deliver(module, &event);
            if (r == -EAGAIN)
                CHECK(gb_services_defer(services, event.owner, event.capability, event.operation) ==
                      0);
            else {
                CHECK(!r);
                runnable = true;
            }
        }
        CHECK(gb_services_stats(services, &stats) == 0);
        if (status.closed && !stats.capabilities && !stats.operations && !stats.pending_owners) {
            CHECK(scenario < 3 ? !status.error : status.error < 0);
            break;
        }
        uint64_t wake;
        CHECK(gb_services_wait_deadline(services, runnable ? 0 : end, &wake) == 0);
        struct gb_io_event events[64];
        size_t count;
        CHECK(gb_reactor_poll(reactor, events, 64, wake, &count) == 0);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
    CHECK(gb_module_destroy(&module) == 0 && !module);
    if (retained) {
        uint32_t column;
        struct gb_model_value value;
        CHECK(gb_model_find_column(retained, GB_BYTES_LITERAL("used"), &column) == 0);
        CHECK(gb_model_get(retained, 0, column, &value) == 0 && value.present &&
              value.integer == 4194304);
        gb_model_release(retained);
    }
    CHECK((scenario != 2 || published) && gb_services_destroy(&services) == 0);
    CHECK(gb_reactor_destroy(&reactor) == 0);
}

static void run_module(const char *compiler_bin, const char *worker_bin, const char *preparer_bin,
                       const char *mem_wasm)
{
    char path[] = "/tmp/gaybar-launch-cache-XXXXXX";
    CHECK(mkdtemp(path) != nullptr);
    int cache = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(cache >= 0);
    gb_test_seed_cache(cache);
    int source = open(mem_wasm, O_RDONLY | O_CLOEXEC);
    char empty_path[] = "/tmp/gaybar-launch-empty-XXXXXX";
    int created = mkstemp(empty_path);
    CHECK(created >= 0 && close(created) == 0);
    int empty = open(empty_path, O_RDONLY | O_CLOEXEC);
    CHECK(source >= 0 && empty >= 0 && unlink(empty_path) == 0);
    for (unsigned scenario = 0; scenario < 9; ++scenario)
        mod_run(compiler_bin, worker_bin, preparer_bin, scenario, cache, source, empty);
    CHECK(close(source) == 0 && close(empty) == 0);
    gb_test_wipe_dir(cache);
    CHECK(close(cache) == 0 && rmdir(path) == 0);
}

/* ==========================================================================
 * 10. provider_test (interpreter + AOT)
 * ========================================================================== */

enum { PT_INSTANCES = 6 };
static struct gb_reactor *pt_reactor;
static struct gb_services *pt_services;
static struct gb_provider *pt_providers[PT_INSTANCES];
static struct gb_worker *pt_workers[PT_INSTANCES];
static struct gb_model_service *pt_preparers[PT_INSTANCES];
static const char *pt_compiler, *pt_preparer;
static int pt_compiler_cache = -1;
static struct gb_declarations *pt_binding_declarations;
static struct gb_binding *pt_compiled_binding;
static struct gb_view_program *pt_view_program;
static struct gb_view_state *pt_view_state;
static struct gb_epoch_allocator pt_view_epochs;
static struct {
    const char *table, *field;
    uint64_t counter;
    struct gb_model *model;
} pt_expected_samples[PT_INSTANCES];

static void pt_capture(unsigned index);

static void pt_check_compiled_view(struct gb_model *cpu, struct gb_model *memory, bool stale,
                                   const char *expected)
{
    if (!pt_compiled_binding) {
        const struct gb_bytes source = GB_BYTES_LITERAL(
            "schema 1\n"
            "provider cpu module=cpu.wasm\n"
            "provider memory module=memory.wasm\n"
            "view headline type=text {\n"
            "    source provider=cpu table=cpu\n"
            "    parts {\n"
            "        - text=\"CPU \"\n"
            "        - column=busy format=percent\n"
            "        - text=\"; memory \"\n"
            "        - column=used format=iec { source provider=memory table=summary }\n"
            "        - stale=\" (stale)\" { source provider=memory table=summary }\n"
            "    }\n"
            "}\n"
            "view main layout=row {\n"
            "    use headline\n"
            "    repeat {\n"
            "        source provider=cpu table=cpu\n"
            "        text format=\"{busy:.1%}\" { source provider=cpu table=cpu row=current }\n"
            "    }\n"
            "}\n"
            "output view=main\n");
        struct gb_schema_error error;
        int fd;
        CHECK(gb_declarations_prepare_file(&fd, source, 1 << 20, &error) == 0 &&
              gb_declarations_map_trusted(&pt_binding_declarations, fd, 1 << 20) == 0 &&
              close(fd) == 0);
        struct gb_decl_content_program program;
        CHECK(
            gb_declarations_content_program(pt_binding_declarations,
                                            gb_declarations_view(pt_binding_declarations, 0)->root,
                                            &program) == 0 &&
            program.program.source_count == 2 && program.sources[0].provider == 0 &&
            program.sources[1].provider == 1 &&
            gb_binding_from_prepared(&pt_compiled_binding, &program.program, false, 0, 1024) == 0);
        CHECK(gb_view_program_create(&pt_view_program, pt_binding_declarations, 1 << 20, nullptr) ==
                  0 &&
              gb_view_program_sources(pt_view_program) == 2 &&
              gb_declarations_view_count(pt_binding_declarations) == 2);
        gb_epoch_init(&pt_view_epochs, 1);
        CHECK(gb_view_state_create(&pt_view_state, pt_view_program, 1, &pt_view_epochs, 1 << 20) ==
              0);
    }
    struct gb_view_input sources[] = {{.model = cpu, .owner = 1},
                                      {.model = memory, .owner = 2, .stale = stale}};
    struct gb_view_snapshot *before = gb_view_state_snapshot(pt_view_state);
    CHECK(gb_view_state_begin(pt_view_state, sources, 2) == 0);
    int prepared;
    do {
        prepared = gb_view_state_progress(pt_view_state, 1);
    } while (!prepared);
    CHECK(prepared == 1);
    struct gb_view_snapshot *view = gb_view_state_snapshot(pt_view_state);
    const struct gb_view_topology *topology = gb_view_snapshot_topology(view);
    const struct gb_view_node *nodes = gb_view_topology_nodes(topology);
    CHECK(gb_view_topology_count(topology) == 4 + (uint64_t)gb_model_rows(cpu));
    if (before) {
        const struct gb_view_node *old = gb_view_topology_nodes(gb_view_snapshot_topology(before));
        CHECK(nodes[0].identity == old[0].identity && nodes[2].identity == old[2].identity &&
              nodes[4].identity == old[4].identity);
    }
    const uint64_t *users;
    uint64_t text_count;
    const uint64_t *text_nodes = gb_view_topology_contents(topology, &text_count);
    uint64_t user_count;
    CHECK(gb_view_topology_consumers(topology, 0, &users, &user_count) == 0 &&
          user_count == 1 + (uint64_t)gb_model_rows(cpu) && users[0] < text_count &&
          text_nodes[users[0]] == 2);
    CHECK(gb_view_topology_consumers(topology, 1, &users, &user_count) == 0 && user_count == 1 &&
          users[0] < text_count && text_nodes[users[0]] == 2);
    for (uint32_t i = 0; i < gb_model_rows(cpu); ++i) {
        struct gb_decl_content_program row_program;
        const uint32_t *slots;
        uint64_t row;
        CHECK(gb_view_snapshot_binding(view, 4 + (uint64_t)i, &row_program, &slots, &row) == 0 &&
              row_program.program.requires_row && row == gb_model_row_id(cpu, i) && slots[0] == 0);
    }
    CHECK(gb_binding_begin(pt_compiled_binding, gb_view_snapshot_sources(view), 2) == 0);
    int r;
    unsigned turns = 0;
    do {
        r = gb_binding_progress(pt_compiled_binding);
        CHECK(++turns < 1000);
    } while (!r);
    CHECK(r == 2);
    struct gb_text_snapshot *snapshot = gb_binding_snapshot(pt_compiled_binding);
    struct gb_bytes text = gb_text_snapshot_bytes(snapshot);
    CHECK(text.length == strlen(expected) && !memcmp(text.data, expected, text.length));
    gb_text_snapshot_release(snapshot);
    gb_view_snapshot_release(before);
    gb_view_snapshot_release(view);
}

static struct gb_worker_notice pt_compiler_notice(struct gb_worker *worker,
                                                  enum gb_worker_notice_kind kind)
{
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_worker_notice notice;
        int result = gb_worker_next(worker, &notice);
        CHECK(result >= 0);
        if (result) {
            CHECK(notice.kind == kind && !notice.status);
            return notice;
        }
        struct gb_io_event events[32];
        size_t count;
        CHECK(gb_reactor_poll(pt_reactor, events, 32, end, &count) == 0 && count);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
}

static const struct gb_provider_limits pt_limits = {.wasm = {.stack_bytes = 65536,
                                                             .max_memory_pages = 1024,
                                                             .max_input_bytes = 131072,
                                                             .max_output_bytes = 1048576,
                                                             .capabilities = GB_WASM_CAP_MONOTONIC},
                                                    .call_timeout_ns = 2'000'000'000,
                                                    .model_bytes = 8 * 1024 * 1024,
                                                    .pending_events = 64};

static void pt_write_fixture(int fd, const char *bytes)
{
    size_t length = strlen(bytes);
    CHECK(ftruncate(fd, 0) == 0 && pwrite(fd, bytes, length, 0) == (ssize_t)length);
}

static void pt_progress_provider(unsigned index)
{
    struct gb_provider_status before, after;
    CHECK(!gb_provider_status(pt_providers[index], &before));
    CHECK(!gb_provider_progress(pt_providers[index]));
    CHECK(!gb_provider_status(pt_providers[index], &after));
    if (after.reported_error)
        CHECK(after.revision == before.revision);
    pt_capture(index);
}

static void pt_progress(void)
{
    for (unsigned i = 0; i < PT_INSTANCES; ++i)
        if (pt_providers[i])
            pt_progress_provider(i);
    struct gb_service_stats stats;
    CHECK(gb_services_stats(pt_services, &stats) == 0);
    uint64_t count = stats.ready;
    while (count--) {
        struct gb_service_result result;
        CHECK(gb_services_next(pt_services, &result) == 1 && result.owner >= 1 &&
              result.owner <= PT_INSTANCES);
        int delivered = gb_provider_deliver(pt_providers[result.owner - 1], &result);
        if (delivered == -EAGAIN)
            CHECK(gb_services_defer(pt_services, result.owner, result.capability,
                                    result.operation) == 0);
        else
            CHECK(delivered == 0);
    }
    for (unsigned i = 0; i < PT_INSTANCES; ++i)
        if (pt_providers[i])
            pt_progress_provider(i);
    CHECK(gb_services_progress(pt_services) == 0);
}

static void pt_turn(void)
{
    pt_progress();
    struct gb_io_event events[64];
    size_t count;
    bool runnable = false;
    for (unsigned i = 0; i < PT_INSTANCES; ++i)
        if (pt_providers[i]) {
            struct gb_provider_status status;
            CHECK(gb_provider_status(pt_providers[i], &status) == 0);
            runnable |= status.runnable;
        }
    uint64_t wake;
    CHECK(gb_services_wait_deadline(pt_services, runnable ? 0 : test_deadline(), &wake) == 0 &&
          gb_reactor_poll(pt_reactor, events, 64, wake, &count) == 0);
    for (size_t i = 0; i < count; ++i)
        CHECK(gb_event_dispatch(&events[i]) == 0);
    pt_progress();
}

static void pt_await_revision(unsigned index, uint64_t revision)
{
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_provider_status status;
        CHECK(gb_provider_status(pt_providers[index], &status) == 0);
        CHECK(!status.fatal_error && !status.closed);
        if (status.revision >= revision)
            return;
        CHECK(test_now() < end);
        pt_turn();
    }
}

static struct gb_model *pt_model(unsigned provider, const char *table)
{
    struct gb_model *result;
    CHECK(gb_provider_model(pt_providers[provider],
                            (struct gb_bytes){(const uint8_t *)table, (uint32_t)strlen(table)},
                            &result) == 0);
    return result;
}

static struct gb_model_value pt_value(struct gb_model *model, uint64_t id, const char *field)
{
    uint32_t row, column;
    struct gb_model_value result;
    CHECK(gb_model_find_row(model, id, &row) == 0);
    CHECK(gb_model_find_column(model,
                               (struct gb_bytes){(const uint8_t *)field, (uint32_t)strlen(field)},
                               &column) == 0);
    CHECK(gb_model_get(model, row, column, &result) == 0);
    return result;
}

static void pt_expect_counter(unsigned index, const char *table, const char *field,
                              uint64_t counter)
{
    CHECK(!pt_expected_samples[index].table && !pt_expected_samples[index].model);
    pt_expected_samples[index].table = table;
    pt_expected_samples[index].field = field;
    pt_expected_samples[index].counter = counter;
}

static void pt_capture(unsigned index)
{
    if (!pt_expected_samples[index].table || pt_expected_samples[index].model)
        return;
    struct gb_model *current;
    int r = gb_provider_model(pt_providers[index],
                              (struct gb_bytes){(const uint8_t *)pt_expected_samples[index].table,
                                                (uint32_t)strlen(pt_expected_samples[index].table)},
                              &current);
    CHECK(!r || r == -ENOENT);
    if (r)
        return;
    struct gb_model_value counter = pt_value(current, 0, pt_expected_samples[index].field);
    CHECK(counter.present && counter.kind == GB_VALUE_U64);
    if (counter.integer == pt_expected_samples[index].counter)
        pt_expected_samples[index].model = current;
    else
        gb_model_release(current);
}

static struct gb_model *pt_await_counter(unsigned index)
{
    uint64_t end = test_deadline();
    CHECK(pt_expected_samples[index].table);
    while (!pt_expected_samples[index].model) {
        struct gb_provider_status status;
        CHECK(!gb_provider_status(pt_providers[index], &status) && !status.fatal_error &&
              !status.closed && test_now() < end);
        pt_turn();
    }
    struct gb_model *result = pt_expected_samples[index].model;
    pt_expected_samples[index] = (typeof(*pt_expected_samples)){};
    return result;
}

static void pt_await_idle(unsigned index)
{
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_provider_status status;
        CHECK(gb_provider_status(pt_providers[index], &status) == 0 && !status.fatal_error &&
              !status.closed);
        if (status.initialized && !status.busy)
            return;
        CHECK(test_now() < end);
        pt_turn();
    }
}

static int pt_await_control(unsigned index, uint64_t sequence)
{
    uint64_t end = test_deadline();
    for (;;) {
        int result = gb_provider_control_status(pt_providers[index], sequence);
        if (result != -EINPROGRESS)
            return result;
        CHECK(test_now() < end);
        pt_turn();
    }
}

static void pt_history_restore(unsigned index, bool memory)
{
    uint8_t payload[44 + 2 * 72] = {};
    uint32_t header = memory ? 40 : 44, stride = memory ? 65 : 72;
    uint8_t *row = payload + header, *ratio = row + stride + (memory ? 56 : 24);
    struct gb_bytes bytes = {payload, header + 2 * stride};
    memcpy(payload, memory ? "MPS2" : "CPS2", 4);
    gb_put_u64(payload + 4, memory ? 102 : 101);
    gb_put_u32(payload + header - 12, 2);
    gb_put_u64(row, 1);
    for (unsigned i = 0; i < 4; ++i) {
        gb_put_u64(row + stride, i == 0 ? 1 : 2);
        gb_put_u64(payload + header - 8, i == 1 ? 2 : 3);
        gb_put_u64(ratio, i == 2 ? UINT64_C(0x7ff8000000000000) : 0);
        uint64_t seq;
        CHECK(!gb_provider_restore_borrowed(pt_providers[index], bytes, &seq));
        CHECK(pt_await_control(index, seq) == (i == 3 ? 0 : -EPROTO));
    }
}
static void pt_start(unsigned index, const char *worker, const char *module, const char *source,
                     uint64_t lineage, bool paused)
{
    uint64_t owner = index + 1;
    int wasm = open(module, O_RDONLY | O_CLOEXEC), fd = open(source, O_RDONLY | O_CLOEXEC);
    CHECK(wasm >= 0 && fd >= 0);
    gb_capability file, timer;
    CHECK(gb_services_grant_snapshot(pt_services, owner, fd, 65536, lineage, &file) == 0);
    CHECK(gb_services_grant_timer(pt_services, owner, 0, &timer) == 0);
    if (pt_compiler) {
        int artifact =
            memfd_create("provider-test", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
        CHECK(artifact >= 0);
        struct gb_worker *preparation;
        CHECK(gb_worker_start_compiler(&preparation, pt_reactor, 1000 + owner, pt_compiler, wasm,
                                       artifact, pt_compiler_cache, &pt_limits.wasm,
                                       test_deadline(), false) == 0);
        (void)pt_compiler_notice(preparation, GB_WORKER_NOTICE_READY);
        CHECK(gb_worker_shutdown(preparation, test_deadline()) == 0);
        (void)pt_compiler_notice(preparation, GB_WORKER_NOTICE_CLOSED);
        CHECK(gb_worker_destroy(&preparation) == 0);
        CHECK(gb_worker_start_aot(&pt_workers[index], pt_reactor, owner, worker, artifact,
                                  &pt_limits.wasm, test_deadline()) == 0);
        CHECK(close(artifact) == 0);
    } else
        CHECK(gb_worker_start(&pt_workers[index], pt_reactor, owner, worker, wasm, &pt_limits.wasm,
                              test_deadline()) == 0);
    CHECK(close(wasm) == 0);
    struct gb_provider_grant grants[] = {{GB_BYTES_LITERAL("stats"), file},
                                         {GB_BYTES_LITERAL("schedule"), timer}};
    uint8_t config[GB_CONFIG_HEADER + 2 * GB_CONFIG_NODE + sizeof("interval") - 1 + 4];
    uint32_t config_length;
    if (index & 1) {
        const struct gb_config_value values[] = {{.kind = GB_CONFIG_TABLE, .children = {1, 1}},
                                                 {.key = GB_BYTES_LITERAL("interval"),
                                                  .kind = GB_CONFIG_STRING,
                                                  .text = GB_BYTES_LITERAL("0.1s")}};
        CHECK(gb_config_encode(config, sizeof(config), values, 2, 0, &config_length, nullptr) == 0);
    } else
        CHECK(gb_config_encode_u64(config, sizeof(config), GB_BYTES_LITERAL("interval"),
                                   100'000'000, &config_length) == 0);
    struct gb_preparer_limits preparation_limits = {pt_limits.model_bytes,
                                                    pt_limits.wasm.max_output_bytes, 12};
    CHECK(gb_model_service_start(&pt_preparers[index], pt_reactor, 2000 + owner, pt_preparer,
                                 &preparation_limits, test_deadline()) == 0);
    CHECK(gb_provider_attach(&pt_providers[index], pt_services, pt_workers[index],
                             pt_preparers[index], owner, &pt_limits, grants, 2,
                             (struct gb_bytes){config, config_length}) == 0);
    CHECK(gb_provider_pause(pt_providers[index], paused) == 0);
}

static void run_provider_mode(const char *worker_bin, const char *cpu_wasm, const char *mem_wasm,
                              const char *preparer_bin, const char *compiler_bin)
{
    memset(pt_providers, 0, sizeof(pt_providers));
    memset(pt_workers, 0, sizeof(pt_workers));
    memset(pt_preparers, 0, sizeof(pt_preparers));
    memset(pt_expected_samples, 0, sizeof(pt_expected_samples));
    pt_compiled_binding = nullptr;
    pt_view_program = nullptr;
    pt_view_state = nullptr;
    pt_binding_declarations = nullptr;
    pt_preparer = preparer_bin;
    pt_compiler = compiler_bin;
    pt_compiler_cache = -1;

    char cache_path[] = "/tmp/gaybar-provider-cache-XXXXXX";
    if (compiler_bin) {
        CHECK(mkdtemp(cache_path) != nullptr);
        pt_compiler_cache = open(cache_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        CHECK(pt_compiler_cache >= 0);
        gb_test_seed_cache(pt_compiler_cache);
    }

    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&pt_reactor, &config, &diagnostic) == 0);
    CHECK(gb_services_create(&pt_services, pt_reactor) == 0);
    char cpu_path[] = "/tmp/gaybar-cpu-XXXXXX", mem_path[] = "/tmp/gaybar-mem-XXXXXX";
    int cpu = mkstemp(cpu_path), memory = mkstemp(mem_path);
    CHECK(cpu >= 0 && memory >= 0);
    pt_write_fixture(cpu, "cpu 100 0 100 800 0 0 0 0 10 0\ncpu0 50 0 50 400 0 0 0 0 5 0\ncpu4 50 0 "
                          "50 400 0 0 0 0 5 0\nintr 100 0 4\n");
    pt_write_fixture(memory, "MemTotal: 1000 kB\nMemAvailable: 250 kB\nSwapTotal: 400 kB\n"
                             "SwapFree: 300 kB\nHugePages_Total: 7\nFutureMetric: 9 widgets\n");
    pt_start(0, worker_bin, cpu_wasm, cpu_path, 101, false);
    pt_start(1, worker_bin, mem_wasm, mem_path, 102, false);
    pt_await_revision(0, 1);
    pt_await_revision(1, 1);
    struct gb_model *first = pt_model(0, "cpu"), *mem = pt_model(1, "summary");
    CHECK(gb_model_rows(first) == 3 && !pt_value(first, 0, "busy").present);
    CHECK(pt_value(mem, 0, "used").integer == 750 * 1024 &&
          pt_value(mem, 0, "swap_used").integer == 100 * 1024);
    pt_check_compiled_view(first, mem, false, "CPU —; memory 750.0 KiB");
    gb_model_release(mem);
    mem = pt_model(1, "memory");
    CHECK(pt_value(mem, 0, "HugePages_Total").integer == 7 &&
          pt_value(mem, 0, "FutureMetric").integer == 9);
    gb_model_release(mem);

    pt_await_revision(0, 3);
    pt_await_revision(1, 3);
    pt_expect_counter(0, "cpu", "user", 120);
    pt_write_fixture(cpu, "cpu 120 0 110 870 0 0 0 0 20 0\ncpu0 60 0 55 435 0 0 0 0 10 0\ncpu4 50 "
                          "0 50 400 0 0 0 0 5 0\n");
    pt_write_fixture(memory, "MemTotal: 1000 kB\nMemAvailable: broken\n");
    struct gb_model *second = pt_await_counter(0);
    CHECK(pt_value(second, 0, "busy").present &&
          fabs(pt_value(second, 0, "busy").real - 0.3) < 1e-12);
    CHECK(!pt_value(second, 5, "busy").present);
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_provider_status status;
        CHECK(gb_provider_status(pt_providers[1], &status) == 0 && !status.fatal_error);
        if (status.reported_error) {
            CHECK(status.revision >= 3 && status.reported_error == -EPROTO);
            break;
        }
        CHECK(test_now() < end);
        pt_turn();
    }
    mem = pt_model(1, "summary");
    CHECK(pt_value(mem, 0, "used").integer == 750 * 1024);
    pt_check_compiled_view(second, mem, true, "CPU 30.0%; memory 750.0 KiB (stale)");
    gb_model_release(mem);
    pt_expect_counter(0, "cpu", "user", 150);
    pt_expect_counter(1, "summary", "used", 500 * 1024);
    pt_write_fixture(cpu, "cpu 150 0 130 920 0 0 0 0 25 0\ncpu4 70 0 60 470 0 0 0 0 10 0\n");
    pt_write_fixture(memory, "MemAvailable: 500 kB\nMemTotal: 1000 kB\n");
    struct gb_model *third = pt_await_counter(0);
    mem = pt_await_counter(1);
    CHECK(gb_model_rows(third) == 2 && pt_value(third, 0, "busy").present &&
          fabs(pt_value(third, 0, "busy").real - 0.5) < 1e-12);
    struct gb_model_row_changes changes;
    struct gb_model_row_change change;
    gb_model_changes_begin(&changes, second, third);
    CHECK(gb_model_changes_next(&changes, &change) && !change.added && change.id == 1 &&
          change.source == 101);
    CHECK(!gb_model_changes_next(&changes, &change));
    gb_model_changes_end(&changes);
    CHECK(!pt_value(first, 0, "busy").present);
    pt_check_compiled_view(third, mem, false, "CPU 50.0%; memory 500.0 KiB");
    gb_model_release(mem);
    gb_binding_destroy(&pt_compiled_binding);
    gb_view_state_destroy(&pt_view_state);
    gb_view_program_release(pt_view_program);
    gb_declarations_destroy(&pt_binding_declarations);
    gb_model_release(first);
    gb_model_release(second);
    gb_model_release(third);
    mem = pt_model(1, "summary");
    CHECK(pt_value(mem, 0, "used").integer == 500 * 1024 && !pt_value(mem, 0, "swap_used").present);
    gb_model_release(mem);

    CHECK(gb_provider_pause(pt_providers[0], true) == 0 &&
          gb_provider_pause(pt_providers[1], true) == 0);
    pt_await_idle(0);
    pt_await_idle(1);
    uint64_t saved_sequence, restored_sequence;
    struct gb_bytes checkpoint;
    CHECK(gb_provider_checkpoint(pt_providers[0], 0, &checkpoint) == -ESTALE);
    CHECK(gb_provider_save(pt_providers[0], &saved_sequence) == 0);
    CHECK(pt_await_control(0, saved_sequence) == 0);
    CHECK(gb_provider_checkpoint(pt_providers[0], saved_sequence, &checkpoint) == 0 &&
          checkpoint.length == 32 + 2 * 96);
    CHECK(gb_provider_restore_borrowed(pt_providers[0], checkpoint, &restored_sequence) == -EPERM);
    pt_write_fixture(cpu, "cpu 170 0 140 990 0 0 0 0 30 0\ncpu4 80 0 65 505 0 0 0 0 15 0\n");
    pt_start(2, worker_bin, cpu_wasm, cpu_path, 101, true);
    pt_await_idle(2);
    CHECK(gb_provider_restore_borrowed(pt_providers[2], checkpoint, &restored_sequence) == 0);
    CHECK(pt_await_control(2, restored_sequence) == 0);
    pt_expect_counter(2, "cpu", "user", 170);
    CHECK(gb_provider_pause(pt_providers[2], false) == 0);
    struct gb_model *restored = pt_await_counter(2);
    CHECK(pt_value(restored, 0, "busy").present &&
          fabs(pt_value(restored, 0, "busy").real - 0.3) < 1e-12);
    gb_model_release(restored);
    pt_start(3, worker_bin, cpu_wasm, cpu_path, 401, true);
    pt_await_idle(3);
    CHECK(gb_provider_restore_borrowed(pt_providers[3], checkpoint, &restored_sequence) == 0);
    CHECK(pt_await_control(3, restored_sequence) == 0);
    pt_expect_counter(3, "cpu", "user", 170);
    CHECK(gb_provider_pause(pt_providers[3], false) == 0);
    restored = pt_await_counter(3);
    CHECK(!pt_value(restored, 0, "busy").present && gb_model_source(restored) == 401);
    gb_model_release(restored);
    pt_start(4, worker_bin, cpu_wasm, cpu_path, 101, true);
    pt_await_idle(4);
    CHECK(gb_provider_restore_borrowed(pt_providers[4], GB_BYTES_LITERAL("broken"),
                                       &restored_sequence) == 0);
    CHECK(pt_await_control(4, restored_sequence) == -ENOTSUP);
    CHECK(gb_provider_restore_borrowed(pt_providers[4], GB_BYTES_LITERAL("CPS1"),
                                       &restored_sequence) == 0);
    CHECK(pt_await_control(4, restored_sequence) == -EPROTO);
    pt_history_restore(4, false);
    CHECK(gb_provider_model(pt_providers[4], GB_BYTES_LITERAL("cpu"), &restored) == -ENOENT);
    CHECK(gb_provider_save(pt_providers[1], &saved_sequence) == 0);
    CHECK(pt_await_control(1, saved_sequence) == 0);
    CHECK(gb_provider_checkpoint(pt_providers[1], saved_sequence, &checkpoint) == 0 &&
          checkpoint.length == 28);
    pt_start(5, worker_bin, mem_wasm, mem_path, 102, true);
    pt_await_idle(5);
    pt_history_restore(5, true);
    CHECK(gb_provider_restore_borrowed(pt_providers[5], checkpoint, &restored_sequence) == 0);
    CHECK(pt_await_control(5, restored_sequence) == 0);
    pt_expect_counter(5, "summary", "used", 500 * 1024);
    CHECK(gb_provider_pause(pt_providers[5], false) == 0);
    restored = pt_await_counter(5);
    CHECK(pt_value(restored, 0, "used").integer == 500 * 1024);
    gb_model_release(restored);

    for (unsigned i = 0; i < PT_INSTANCES; ++i)
        CHECK(gb_provider_stop(pt_providers[i]) == 0);
    end = test_deadline();
    for (;;) {
        pt_progress();
        bool closed = true;
        for (unsigned i = 0; i < PT_INSTANCES; ++i) {
            struct gb_provider_status status;
            CHECK(gb_provider_status(pt_providers[i], &status) == 0);
            if (!status.closed)
                closed = false;
        }
        struct gb_service_stats stats;
        CHECK(gb_services_stats(pt_services, &stats) == 0);
        if (closed && !stats.capabilities)
            break;
        CHECK(test_now() < end);
        pt_turn();
    }
    for (unsigned i = 0; i < PT_INSTANCES; ++i) {
        CHECK(gb_provider_destroy(&pt_providers[i]) == 0 &&
              gb_worker_destroy(&pt_workers[i]) == 0 &&
              gb_model_service_destroy(&pt_preparers[i]) == 0);
    }
    CHECK(gb_services_destroy(&pt_services) == 0 && gb_reactor_destroy(&pt_reactor) == 0);
    CHECK(close(cpu) == 0 && close(memory) == 0 && unlink(cpu_path) == 0 && unlink(mem_path) == 0);
    if (pt_compiler_cache >= 0) {
        gb_test_wipe_dir(pt_compiler_cache);
        CHECK(close(pt_compiler_cache) == 0 && rmdir(cache_path) == 0);
    }
}

int main(void)
{
    char worker_bin[4096], compiler_bin[4096], preparer_bin[4096];
    char cpu_wasm[4096], mem_wasm[4096], action_wasm[4096], echo_wasm[4096], empty_wasm[4096],
        stream_wasm[4096], cfg_wasm[4096];

    gb_test_build_path(worker_bin, sizeof(worker_bin), "gaybar-worker");
    gb_test_build_path(compiler_bin, sizeof(compiler_bin), "libexec/gaybar-compiler");
    gb_test_build_path(preparer_bin, sizeof(preparer_bin), "libexec/gaybar-prepare");
    gb_test_build_path(cpu_wasm, sizeof(cpu_wasm), "libexec/modules/cpu.wasm");
    gb_test_build_path(mem_wasm, sizeof(mem_wasm), "libexec/modules/memory.wasm");
    gb_test_build_path(action_wasm, sizeof(action_wasm), "tests/wasm/action_probe.wasm");
    gb_test_build_path(echo_wasm, sizeof(echo_wasm), "tests/wasm/input_echo.wasm");
    gb_test_build_path(empty_wasm, sizeof(empty_wasm), "tests/wasm/empty_provider.wasm");
    gb_test_build_path(stream_wasm, sizeof(stream_wasm), "tests/wasm/stream_probe.wasm");
    gb_test_build_path(cfg_wasm, sizeof(cfg_wasm), "tests/wasm/configuration_probe.wasm");

    run_provider_order();
    run_preparer(preparer_bin);
    run_provider_transaction(preparer_bin);
    run_provider_action(worker_bin, action_wasm, preparer_bin, compiler_bin);
    run_provider_outbound(worker_bin, echo_wasm, empty_wasm, preparer_bin);
    run_provider_lifetime(worker_bin, cpu_wasm, preparer_bin);
    run_provider_stream(worker_bin, compiler_bin, preparer_bin, stream_wasm);
    run_configuration_worker(worker_bin, compiler_bin, cfg_wasm);
    run_module(compiler_bin, worker_bin, preparer_bin, mem_wasm);
    run_provider_mode(worker_bin, cpu_wasm, mem_wasm, preparer_bin, nullptr);
    run_provider_mode(worker_bin, cpu_wasm, mem_wasm, preparer_bin, compiler_bin);

    puts("provider broker suite: ordering, preparer, transactions, actions, outbound, lifetime, "
         "streams, configuration SDK, module launch and interpreter/AOT providers passed");
    return 0;
}
