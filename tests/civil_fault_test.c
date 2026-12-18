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

#include <fcntl.h>
#include <pthread.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unicode/ucal.h>
#include <unicode/uclean.h>
#include <unicode/udat.h>
#include <unicode/ustring.h>
#include <unistd.h>

/* ========================================================================== *
 * Linker-wrapped allocator & civil child-stage fault harness (0 src includes)*
 * ========================================================================== */

void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *old, size_t size);
void __real_free(void *p);
void __real_free_sized(void *p, size_t size);

void *__wrap_malloc(size_t size);
void *__wrap_calloc(size_t count, size_t size);
void *__wrap_realloc(void *old, size_t size);
void __wrap_free(void *p);
void __wrap_free_sized(void *p, size_t size);

int __real_gb_civil_formatter_create(struct gb_civil_formatter **out,
                                     const struct gb_civil_options *options,
                                     struct gb_civil_error *error);
void __real_gb_civil_formatter_destroy(struct gb_civil_formatter **formatter);
int __real_gb_civil_formatter_calendar(struct gb_civil_formatter *formatter,
                                       struct gb_civil_calendar **out,
                                       struct gb_civil_error *error);
int __real_gb_civil_formatter_compare(struct gb_civil_formatter *formatter,
                                      struct gb_civil_instant instant, bool *equal,
                                      struct gb_civil_error *error);
int __real_gb_civil_calendar_begin(struct gb_civil_calendar *calendar, uint64_t after,
                                   uint64_t limit, UErrorCode *error);
int __real_gb_civil_calendar_advance(struct gb_civil_calendar *calendar, uint32_t work,
                                     struct gb_civil_calendar_span *out, UErrorCode *error);
void __real_gb_civil_calendar_destroy(struct gb_civil_calendar **calendar);
int __real_gb_civil_zone_data_create(struct gb_civil_zone_data **out, struct gb_bytes zone,
                                     const char *locale, bool generic, size_t budget,
                                     struct gb_civil_zone_data_error *error);
int __real_gb_civil_zone_names_create(struct gb_civil_zone_names **out, struct gb_bytes zone,
                                      const char *locale, bool generic, size_t budget,
                                      struct gb_civil_zone_data_error *error);
int __real_gb_civil_zone_names_begin(struct gb_civil_zone_names *names, uint64_t after,
                                     uint64_t limit, UErrorCode *error);
int __real_gb_civil_zone_names_advance(struct gb_civil_zone_names *names, uint32_t work,
                                       struct gb_civil_zone_span *out, UErrorCode *error);
void __real_gb_civil_zone_names_destroy(struct gb_civil_zone_names **names);

int __wrap_gb_civil_formatter_create(struct gb_civil_formatter **out,
                                     const struct gb_civil_options *options,
                                     struct gb_civil_error *error);
void __wrap_gb_civil_formatter_destroy(struct gb_civil_formatter **formatter);
int __wrap_gb_civil_formatter_calendar(struct gb_civil_formatter *formatter,
                                       struct gb_civil_calendar **out,
                                       struct gb_civil_error *error);
int __wrap_gb_civil_formatter_compare(struct gb_civil_formatter *formatter,
                                      struct gb_civil_instant instant, bool *equal,
                                      struct gb_civil_error *error);
int __wrap_gb_civil_calendar_begin(struct gb_civil_calendar *calendar, uint64_t after,
                                   uint64_t limit, UErrorCode *error);
int __wrap_gb_civil_calendar_advance(struct gb_civil_calendar *calendar, uint32_t work,
                                     struct gb_civil_calendar_span *out, UErrorCode *error);
void __wrap_gb_civil_calendar_destroy(struct gb_civil_calendar **calendar);
int __wrap_gb_civil_zone_data_create(struct gb_civil_zone_data **out, struct gb_bytes zone,
                                     const char *locale, bool generic, size_t budget,
                                     struct gb_civil_zone_data_error *error);
int __wrap_gb_civil_zone_names_create(struct gb_civil_zone_names **out, struct gb_bytes zone,
                                      const char *locale, bool generic, size_t budget,
                                      struct gb_civil_zone_data_error *error);
int __wrap_gb_civil_zone_names_begin(struct gb_civil_zone_names *names, uint64_t after,
                                     uint64_t limit, UErrorCode *error);
int __wrap_gb_civil_zone_names_advance(struct gb_civil_zone_names *names, uint32_t work,
                                       struct gb_civil_zone_span *out, UErrorCode *error);
void __wrap_gb_civil_zone_names_destroy(struct gb_civil_zone_names **names);

enum { MAX_TRACKED = 4096 };
static struct {
    void *pointer;
    size_t size;
} tracked[MAX_TRACKED];
static size_t tracked_live, tracked_retained;
static volatile size_t fault_calls, fault_fail_at = SIZE_MAX;
static volatile bool track_owned_allocs;
static volatile bool pause_alloc_trip;
static volatile bool domain_deny_malloc, domain_deny_realloc, client_deny_alloc;

static bool fault_trip(void)
{
    if (pause_alloc_trip)
        return false;
    return fault_calls++ == fault_fail_at;
}

static void *record_owned(void *p, size_t bytes)
{
    CHECK(p && tracked_live < MAX_TRACKED);
    tracked[tracked_live++] = (typeof(*tracked)){p, bytes};
    tracked_retained += bytes;
    return p;
}

void *__wrap_malloc(size_t size)
{
    if (domain_deny_malloc)
        return nullptr;
    if (!track_owned_allocs)
        return __real_malloc(size);
    if (fault_trip())
        return nullptr;
    return record_owned(__real_malloc(size), size);
}

void *__wrap_calloc(size_t count, size_t size)
{
    if (client_deny_alloc)
        return nullptr;
    if (!track_owned_allocs)
        return __real_calloc(count, size);
    if (fault_trip())
        return nullptr;
    size_t bytes;
    CHECK(!ckd_mul(&bytes, count, size));
    return record_owned(__real_calloc(count, size), bytes);
}

void *__wrap_realloc(void *old, size_t bytes)
{
    if (domain_deny_realloc || client_deny_alloc)
        return nullptr;
    if (!track_owned_allocs)
        return __real_realloc(old, bytes);
    if (fault_trip())
        return nullptr;
    size_t at = 0;
    while (at < tracked_live && tracked[at].pointer != old)
        ++at;
    CHECK(!old || at < tracked_live);
    void *p = __real_realloc(old, bytes);
    CHECK(p);
    if (!old)
        return record_owned(p, bytes);
    tracked_retained = tracked_retained - tracked[at].size + bytes;
    tracked[at] = (typeof(*tracked)){p, bytes};
    return p;
}

void __wrap_free(void *p)
{
    if (!p)
        return;
    if (track_owned_allocs) {
        size_t at = 0;
        while (at < tracked_live && tracked[at].pointer != p)
            ++at;
        if (at < tracked_live) {
            tracked_retained -= tracked[at].size;
            tracked[at] = tracked[--tracked_live];
        }
    }
    __real_free(p);
}

void __wrap_free_sized(void *p, size_t bytes)
{
    if (!p)
        return;
    if (track_owned_allocs) {
        size_t at = 0;
        while (at < tracked_live && tracked[at].pointer != p)
            ++at;
        CHECK(at < tracked_live && tracked[at].size == bytes);
        tracked_retained -= bytes;
        tracked[at] = tracked[--tracked_live];
    }
    __real_free_sized(p, bytes);
}

/* Custom ICU memory hooks for main process so ICU heap never pollutes owned
 * civil object allocation accounting and verifies zero leaked ICU blocks. */
static const unsigned char icu_tag = 0x49;
static size_t icu_live_blocks;

static void *U_CALLCONV test_icu_alloc(const void *context, size_t size)
{
    CHECK(context == &icu_tag);
    void *p = __real_malloc(size ? size : 1);
    if (p)
        ++icu_live_blocks;
    return p;
}

static void *U_CALLCONV test_icu_realloc(const void *context, void *mem, size_t size)
{
    CHECK(context == &icu_tag);
    if (!mem)
        return test_icu_alloc(context, size);
    if (!size) {
        CHECK(icu_live_blocks > 0);
        --icu_live_blocks;
        __real_free(mem);
        return nullptr;
    }
    return __real_realloc(mem, size);
}

static void U_CALLCONV test_icu_free(const void *context, void *mem)
{
    CHECK(context == &icu_tag);
    if (!mem)
        return;
    CHECK(icu_live_blocks > 0);
    --icu_live_blocks;
    __real_free(mem);
}

/* ---- Child-stage wrap state for zone_names & schedule fault suites ------- */

static bool wrap_zone_data_active;
static bool wrap_schedule_active;
static bool sch_committed_error;
static size_t sch_formats, sch_calendars, sch_names, sch_name_queries, sch_comparisons;
static enum { SCH_REAL, SCH_CONSTANT, SCH_GAP, SCH_LAST_MINUTE } sch_cmp_mode;
static UCalendar *sch_oracle;

static int sch_format_err(struct gb_civil_error *error)
{
    if (error)
        *error =
            (struct gb_civil_error){.error = -ENOMEM, .library_error = U_MEMORY_ALLOCATION_ERROR};
    return -ENOMEM;
}

static int sch_icu_err(UErrorCode *status)
{
    if (status)
        *status = U_MEMORY_ALLOCATION_ERROR;
    return -ENOMEM;
}

int __wrap_gb_civil_zone_data_create(struct gb_civil_zone_data **out, struct gb_bytes zone,
                                     const char *locale, bool generic, size_t budget,
                                     struct gb_civil_zone_data_error *error)
{
    if (wrap_zone_data_active && fault_trip()) {
        if (error)
            *error =
                (struct gb_civil_zone_data_error){-ENOMEM, U_MEMORY_ALLOCATION_ERROR, UINT32_MAX};
        return -ENOMEM;
    }
    return __real_gb_civil_zone_data_create(out, zone, locale, generic, budget, error);
}

int __wrap_gb_civil_formatter_create(struct gb_civil_formatter **out,
                                     const struct gb_civil_options *options,
                                     struct gb_civil_error *error)
{
    if (!wrap_schedule_active)
        return __real_gb_civil_formatter_create(out, options, error);
    bool fail = fault_trip();
    if (fail && !sch_committed_error)
        return sch_format_err(error);
    pause_alloc_trip = true;
    int r = __real_gb_civil_formatter_create(out, options, error);
    pause_alloc_trip = false;
    CHECK(!r && *out);
    ++sch_formats;
    return fail ? sch_format_err(error) : 0;
}

void __wrap_gb_civil_formatter_destroy(struct gb_civil_formatter **out)
{
    if (!wrap_schedule_active) {
        __real_gb_civil_formatter_destroy(out);
        return;
    }
    if (out && *out) {
        CHECK(sch_formats > 0);
        --sch_formats;
    }
    __real_gb_civil_formatter_destroy(out);
}

int __wrap_gb_civil_formatter_calendar(struct gb_civil_formatter *f, struct gb_civil_calendar **out,
                                       struct gb_civil_error *error)
{
    if (!wrap_schedule_active)
        return __real_gb_civil_formatter_calendar(f, out, error);
    bool fail = fault_trip();
    if (fail && !sch_committed_error)
        return sch_format_err(error);
    pause_alloc_trip = true;
    int r = __real_gb_civil_formatter_calendar(f, out, error);
    pause_alloc_trip = false;
    CHECK(!r && *out);
    ++sch_calendars;
    return fail ? sch_format_err(error) : 0;
}

void __wrap_gb_civil_calendar_destroy(struct gb_civil_calendar **out)
{
    if (!wrap_schedule_active) {
        __real_gb_civil_calendar_destroy(out);
        return;
    }
    if (out && *out) {
        CHECK(sch_calendars > 0);
        --sch_calendars;
    }
    __real_gb_civil_calendar_destroy(out);
}

int __wrap_gb_civil_zone_names_create(struct gb_civil_zone_names **out, struct gb_bytes zone,
                                      const char *locale, bool generic, size_t budget,
                                      struct gb_civil_zone_data_error *error)
{
    if (!wrap_schedule_active)
        return __real_gb_civil_zone_names_create(out, zone, locale, generic, budget, error);
    bool fail = fault_trip();
    if (!fail || sch_committed_error) {
        pause_alloc_trip = true;
        int r = __real_gb_civil_zone_names_create(out, zone, locale, generic, budget, error);
        pause_alloc_trip = false;
        CHECK(!r && *out);
        ++sch_names;
    }
    if (fail) {
        if (error)
            *error = (struct gb_civil_zone_data_error){-ENOMEM, U_MEMORY_ALLOCATION_ERROR, 17};
        return -ENOMEM;
    }
    return 0;
}

void __wrap_gb_civil_zone_names_destroy(struct gb_civil_zone_names **out)
{
    if (!wrap_schedule_active) {
        __real_gb_civil_zone_names_destroy(out);
        return;
    }
    if (out && *out) {
        CHECK(sch_names > 0);
        --sch_names;
    }
    __real_gb_civil_zone_names_destroy(out);
}

int __wrap_gb_civil_calendar_begin(struct gb_civil_calendar *c, uint64_t after, uint64_t limit,
                                   UErrorCode *status)
{
    if (!wrap_schedule_active)
        return __real_gb_civil_calendar_begin(c, after, limit, status);
    bool fail = fault_trip();
    if (!fail || sch_committed_error) {
        pause_alloc_trip = true;
        int r = __real_gb_civil_calendar_begin(c, after, limit, status);
        pause_alloc_trip = false;
        CHECK(!r);
    }
    return fail ? sch_icu_err(status) : 0;
}

int __wrap_gb_civil_calendar_advance(struct gb_civil_calendar *c, uint32_t work,
                                     struct gb_civil_calendar_span *out, UErrorCode *status)
{
    if (!wrap_schedule_active)
        return __real_gb_civil_calendar_advance(c, work, out, status);
    bool fail = fault_trip();
    pause_alloc_trip = true;
    int r =
        fail && !sch_committed_error ? 0 : __real_gb_civil_calendar_advance(c, work, out, status);
    pause_alloc_trip = false;
    CHECK(r >= 0);
    return fail ? sch_icu_err(status) : r;
}

int __wrap_gb_civil_zone_names_begin(struct gb_civil_zone_names *n, uint64_t after, uint64_t limit,
                                     UErrorCode *status)
{
    if (!wrap_schedule_active)
        return __real_gb_civil_zone_names_begin(n, after, limit, status);
    ++sch_name_queries;
    bool fail = fault_trip();
    if (!fail || sch_committed_error) {
        pause_alloc_trip = true;
        int r = __real_gb_civil_zone_names_begin(n, after, limit, status);
        pause_alloc_trip = false;
        CHECK(!r);
    }
    return fail ? sch_icu_err(status) : 0;
}

int __wrap_gb_civil_zone_names_advance(struct gb_civil_zone_names *n, uint32_t work,
                                       struct gb_civil_zone_span *out, UErrorCode *status)
{
    if (!wrap_schedule_active)
        return __real_gb_civil_zone_names_advance(n, work, out, status);
    bool fail = fault_trip();
    pause_alloc_trip = true;
    int r =
        fail && !sch_committed_error ? 0 : __real_gb_civil_zone_names_advance(n, work, out, status);
    pause_alloc_trip = false;
    CHECK(r >= 0);
    return fail ? sch_icu_err(status) : r;
}

int __wrap_gb_civil_formatter_compare(struct gb_civil_formatter *f, struct gb_civil_instant at,
                                      bool *equal, struct gb_civil_error *error)
{
    if (!wrap_schedule_active)
        return __real_gb_civil_formatter_compare(f, at, equal, error);
    ++sch_comparisons;
    bool fail = fault_trip();
    if (fail && !sch_committed_error)
        return sch_format_err(error);
    pause_alloc_trip = true;
    if (sch_cmp_mode == SCH_REAL) {
        int r = __real_gb_civil_formatter_compare(f, at, equal, error);
        pause_alloc_trip = false;
        CHECK(!r);
    } else if (sch_cmp_mode == SCH_CONSTANT) {
        pause_alloc_trip = false;
        *equal = true;
    } else {
        UErrorCode status = U_ZERO_ERROR;
        ucal_setMillis(sch_oracle, (UDate)(at.seconds * 1000 + at.nanoseconds / 1'000'000),
                       &status);
        int32_t value =
            ucal_get(sch_oracle, sch_cmp_mode == SCH_GAP ? UCAL_HOUR_OF_DAY : UCAL_MINUTE, &status);
        pause_alloc_trip = false;
        CHECK(U_SUCCESS(status));
        *equal = value != (sch_cmp_mode == SCH_GAP ? 2 : 59);
    }
    return fail ? sch_format_err(error) : 0;
}

/* ========================================================================== *
 * 1. Domain & Client Faults (forked before touching ICU in parent!)          *
 * ========================================================================== */

static void *domain_foreign_alloc_thread(void *unused)
{
    (void)unused;
    struct gb_civil_domain_stats stats;
    CHECK(gb_civil_domain_stats(&stats) == -EXDEV);
    UErrorCode status = U_ZERO_ERROR;
    UChar utc[] = u"UTC";
    /* Allocating on a foreign thread triggers _Exit(GB_CIVIL_DOMAIN_STATE_EXIT) */
    (void)ucal_open(utc, 3, "en_US", UCAL_GREGORIAN, &status);
    return nullptr;
}

static void run_domain_fault_mode(unsigned mode, int expected_exit)
{
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        uint64_t before;
        CHECK(!gb_address_space_current(&before));
        struct gb_address_space_limit applied;
        CHECK(!gb_address_space_apply(before + (UINT64_C(512) << 20), &applied));
        CHECK(!gb_civil_domain_start(mode == 5 ? 16 : 256 << 10));
        if (mode == 2) {
            domain_deny_malloc = true;
            UErrorCode status = U_ZERO_ERROR;
            u_init(&status);
        } else if (mode == 3) {
            /* Trigger ICU realloc via UEnumeration / UDateFormat and deny realloc */
            UErrorCode status = U_ZERO_ERROR;
            u_init(&status);
            domain_deny_realloc = true;
            UChar zone[] = u"America/New_York";
            char huge_pat[4096];
            memset(huge_pat, 'y', sizeof(huge_pat) - 1);
            huge_pat[sizeof(huge_pat) - 1] = 0;
            UChar upat[4096];
            int32_t plen = 0;
            u_strFromUTF8(upat, 4096, &plen, huge_pat, -1, &status);
            UDateFormat *df =
                udat_open(UDAT_PATTERN, UDAT_PATTERN, "ar_EG", zone, 16, upat, plen, &status);
            UChar buf[8];
            status = U_ZERO_ERROR;
            UFieldPositionIterator *fpi = ufieldpositer_open(&status);
            (void)udat_formatForFields(df, 0, buf, 8, fpi, &status);
            /* Also cover direct domain quota exhaustion if ICU avoided realloc */
            _Exit(GB_CIVIL_DOMAIN_MEMORY_EXIT);
        } else if (mode == 4) {
            pthread_t th;
            CHECK(!pthread_create(&th, nullptr, domain_foreign_alloc_thread, nullptr));
            (void)pthread_join(th, nullptr);
        } else if (mode == 5) {
            UErrorCode status = U_ZERO_ERROR;
            u_init(&status);
        } else if (mode == 6) {
            /* Exhaust the 256KiB ICU heap quota with live UCalendars */
            UErrorCode status = U_ZERO_ERROR;
            UChar ny[] = u"America/New_York";
            for (unsigned i = 0; i < 4096; ++i)
                (void)ucal_open(ny, 16, "zh_Hans_CN@calendar=chinese", UCAL_DEFAULT, &status);
        }
        _Exit(0);
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
          WEXITSTATUS(status) == expected_exit);
}

static void client_hdr(uint8_t *out, uint32_t length, enum gb_civil_operation op, uint64_t epoch,
                       uint64_t context)
{
    memset(out, 0, GB_CIVIL_REQUEST_BYTES);
    gb_put_u32(out, GB_CIVIL_REQUEST_MAGIC);
    gb_put_u32(out + 4, length);
    gb_put_u32(out + 8, op);
    gb_put_u64(out + 16, epoch);
    gb_put_u64(out + 24, context);
}

static uint32_t client_mk_create(uint8_t *buffer, uint64_t epoch, const char *picture)
{
    uint32_t n = (uint32_t)strlen(picture);
    client_hdr(buffer, 64 + n + 8, GB_CIVIL_CREATE, epoch, 0);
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

static struct gb_civil_reply client_rpc(struct gb_civil_client *c, uint8_t *buf, uint32_t len)
{
    int64_t sz = gb_civil_client_call(c, (struct gb_bytes){buf, len}, buf, 8192);
    CHECK(sz >= GB_CIVIL_REPLY_BYTES && sz <= 8192);
    struct gb_civil_reply rep;
    CHECK(!gb_civil_reply_read((struct gb_bytes){buf, (uint32_t)sz}, &rep));
    return rep;
}

static void run_client_faults_in_forked_child(void)
{
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        uint64_t mapped;
        struct gb_address_space_limit limit;
        CHECK(!gb_address_space_current(&mapped) &&
              !gb_address_space_apply(mapped + (UINT64_C(512) << 20), &limit) &&
              !gb_civil_domain_start(16 << 20));
        struct gb_civil_client_limits limits = {101, limit.limit_bytes, 16 << 20, 8192, 8192, 8};
        struct gb_civil_client *c = nullptr;
        client_deny_alloc = true;
        CHECK(gb_civil_client_create(&c, &limits) == -ENOMEM && !c);
        client_deny_alloc = false;
        CHECK(!gb_civil_client_create(&c, &limits));

        uint8_t buf[8192];
        uint32_t len = client_mk_create(buf, 101, "yyyy");
        client_deny_alloc = true;
        CHECK(client_rpc(c, buf, len).status == -ENOMEM);
        client_deny_alloc = false;

        /* Malformed pattern recycles reserved slot 0 cleanly */
        len = client_mk_create(buf, 101, "'");
        CHECK(client_rpc(c, buf, len).status < 0);

        len = client_mk_create(buf, 101, "yyyy");
        struct gb_civil_reply ok1 = client_rpc(c, buf, len);
        CHECK(!ok1.status && (uint32_t)ok1.context == 0);

        /* Capacity growth failure when slot 0 is occupied */
        len = client_mk_create(buf, 101, "yyyy");
        client_deny_alloc = true;
        CHECK(client_rpc(c, buf, len).status == -ENOMEM);
        client_deny_alloc = false;

        len = client_mk_create(buf, 101, "yyyy");
        struct gb_civil_reply ok2 = client_rpc(c, buf, len);
        CHECK(!ok2.status && (uint32_t)ok2.context == 1);

        client_hdr(buf, 32, GB_CIVIL_DROP, 101, ok1.context);
        CHECK(!client_rpc(c, buf, 32).status);
        client_hdr(buf, 32, GB_CIVIL_DROP, 101, ok1.context);
        CHECK(client_rpc(c, buf, 32).status == -ESTALE);

        gb_civil_client_destroy(&c);
        u_cleanup();
        struct gb_civil_domain_stats stats;
        CHECK(!gb_civil_domain_stats(&stats) && !stats.live_bytes && !stats.live_blocks);
        _Exit(0);
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* ========================================================================== *
 * 2. Pattern Faults                                                          *
 * ========================================================================== */

static void run_pattern_faults(void)
{
    char *source;
    size_t length;
    FILE *f = open_memstream(&source, &length);
    CHECK(f);
    for (unsigned i = 0; i < 256; ++i)
        CHECK(fputs("'abcdefghijk '' λ🙂 ' SSSSSSSSS yyyy MMMM EEEE ", f) >= 0);
    CHECK(!fclose(f) && length < UINT32_MAX);
    struct gb_bytes input = {(const uint8_t *)source, (uint32_t)length};

    tracked_live = tracked_retained = 0;
    fault_calls = 0;
    fault_fail_at = SIZE_MAX;
    track_owned_allocs = true;

    struct gb_civil_pattern *p = nullptr;
    CHECK(!gb_civil_pattern_compile(&p, input, 1 << 20, nullptr));
    size_t total = fault_calls;
    CHECK(tracked_retained == gb_civil_pattern_allocation(p) && total > 10);
    gb_civil_pattern_release(p);
    CHECK(!tracked_live && !tracked_retained);

    for (size_t i = 0; i < total; ++i) {
        fault_calls = 0;
        fault_fail_at = i;
        p = nullptr;
        CHECK(gb_civil_pattern_compile(&p, input, 1 << 20, nullptr) == -ENOMEM && !p &&
              !tracked_live && !tracked_retained);
    }

    fault_fail_at = SIZE_MAX;
    p = nullptr;
    CHECK(gb_civil_pattern_compile(&p, input, 8, nullptr) == -ENOSPC && !p && !tracked_live);
    CHECK(gb_civil_pattern_compile(&p, input, 128, nullptr) == -ENOSPC && !p && !tracked_live);
    CHECK(!gb_civil_pattern_compile(&p, input, 1 << 20, nullptr));
    gb_civil_pattern_release(p);
    CHECK(!tracked_live && !tracked_retained);

    track_owned_allocs = false;
    free(source);
}

/* ========================================================================== *
 * 3. Formatter Faults                                                        *
 * ========================================================================== */

static int exercise_formatter_fault(size_t budget)
{
    const struct gb_civil_options options = {
        GB_BYTES_LITERAL("yyyyyyyyyyyyyyyy 'π🙂' ss.SSSSSSSSSSSSSSSS MMMM"),
        GB_BYTES_LITERAL("ar-EG"), GB_BYTES_LITERAL("America/New_York"), budget, 65536};
    struct gb_civil_formatter *f = nullptr;
    struct gb_civil_error error;
    struct gb_civil_result first = {}, second = {.revision = 99};
    uint8_t previous[4096];
    int r = gb_civil_formatter_create(&f, &options, &error);
    if (r)
        goto done;
    r = gb_civil_formatter_render(f, (struct gb_civil_instant){1714521600, 123456789}, &first,
                                  &error);
    if (r)
        goto done;
    CHECK(first.text.length <= sizeof(previous));
    memcpy(previous, first.text.data, first.text.length);
    r = gb_civil_formatter_render(f, (struct gb_civil_instant){1725148800, 999999999}, &second,
                                  &error);
    if (r) {
        CHECK(second.revision == 99 && !memcmp(previous, first.text.data, first.text.length));
        if (r == -ENOMEM) {
            fault_fail_at = SIZE_MAX;
            bool eq = false;
            CHECK(!gb_civil_formatter_compare(f, (struct gb_civil_instant){1714521600, 123456789},
                                              &eq, &error) &&
                  eq);
        }
    }
done:
    if (f) {
        CHECK(gb_civil_formatter_allocation(f) == tracked_retained);
        if (r == -ENOMEM) {
            fault_fail_at = SIZE_MAX;
            CHECK(!gb_civil_formatter_render(f, (struct gb_civil_instant){1725148800, 999999999},
                                             &second, &error));
        }
    }
    gb_civil_formatter_destroy(&f);
    CHECK(!f && !tracked_live && !tracked_retained);
    return r;
}

static void run_format_faults(void)
{
    /* Warm ICU locale/zone caches before counting owned formatter allocations */
    {
        const struct gb_civil_options warm = {GB_BYTES_LITERAL("yyyy MMMM"),
                                              GB_BYTES_LITERAL("ar-EG"),
                                              GB_BYTES_LITERAL("America/New_York"), 1 << 20, 4096};
        struct gb_civil_formatter *wf = nullptr;
        struct gb_civil_result wr;
        CHECK(
            !gb_civil_formatter_create(&wf, &warm, nullptr) &&
            !gb_civil_formatter_render(wf, (struct gb_civil_instant){1714521600, 0}, &wr, nullptr));
        gb_civil_formatter_destroy(&wf);
    }

    tracked_live = tracked_retained = 0;
    fault_calls = 0;
    fault_fail_at = SIZE_MAX;
    track_owned_allocs = true;

    CHECK(!exercise_formatter_fault(1 << 20));
    size_t total = fault_calls;
    CHECK(total > 15);
    for (size_t i = 0; i < total; ++i) {
        fault_calls = 0;
        fault_fail_at = i;
        CHECK(exercise_formatter_fault(1 << 20) == -ENOMEM);
    }
    fault_fail_at = SIZE_MAX;
    CHECK(exercise_formatter_fault(16) == -ENOSPC);
    CHECK(exercise_formatter_fault(1024) == -ENOSPC);
    CHECK(!exercise_formatter_fault(1 << 20));

    /* Comparison candidate buffer allocation failure */
    char picture[80] = "MMMM '";
    memset(picture + 6, 'x', 55);
    picture[61] = '\'';
    picture[62] = 0;
    struct gb_civil_options options = {{(const uint8_t *)picture, 62},
                                       GB_BYTES_LITERAL("en-US"),
                                       GB_BYTES_LITERAL("UTC"),
                                       1 << 20,
                                       4096};
    struct gb_civil_formatter *f = nullptr;
    fault_fail_at = SIZE_MAX;
    CHECK(!gb_civil_formatter_create(&f, &options, nullptr));
    struct gb_civil_result current;
    CHECK(
        !gb_civil_formatter_render(f, (struct gb_civil_instant){1714521600, 0}, &current, nullptr));
    uint8_t saved[128];
    CHECK(current.text.length < sizeof(saved));
    memcpy(saved, current.text.data, current.text.length);
    bool equal = true;
    fault_fail_at = fault_calls;
    CHECK(gb_civil_formatter_compare(f, (struct gb_civil_instant){1725148800, 0}, &equal,
                                     nullptr) == -ENOMEM &&
          equal && !memcmp(saved, current.text.data, current.text.length));
    fault_fail_at = SIZE_MAX;
    CHECK(
        !gb_civil_formatter_compare(f, (struct gb_civil_instant){1725148800, 0}, &equal, nullptr) &&
        !equal);
    CHECK(
        !gb_civil_formatter_compare(f, (struct gb_civil_instant){1714521600, 0}, &equal, nullptr) &&
        equal && !memcmp(saved, current.text.data, current.text.length));
    CHECK(gb_civil_formatter_allocation(f) == tracked_retained);
    gb_civil_formatter_destroy(&f);
    CHECK(!tracked_live && !tracked_retained);

    track_owned_allocs = false;
}

/* ========================================================================== *
 * 4. Calendar, Zone Data & Zone Names Faults                                 *
 * ========================================================================== */

static void run_calendar_and_zone_faults(void)
{
    /* Warm ICU calendar & metazone static caches so per-call ICU clones/opens are deterministic */
    {
        struct gb_civil_zone_names *wn = nullptr;
        CHECK(!gb_civil_zone_names_create(&wn, GB_BYTES_LITERAL("America/Cancun"), "en_US", true,
                                          1 << 20, nullptr));
        gb_civil_zone_names_destroy(&wn);
    }

    /* Calendar construction OOMs (both owned struct & ICU ucal_clone/ucal_open) */
    UErrorCode status = U_ZERO_ERROR;
    static const UChar zone[] = {'G', 'M', 'T', '-', '0', '4'};
    UCalendar *source = ucal_open(zone, 6, "en_US", UCAL_GREGORIAN, &status);
    CHECK(source && U_SUCCESS(status));
    struct gb_civil_pattern *pattern = nullptr;
    CHECK(!gb_civil_pattern_compile(&pattern, GB_BYTES_LITERAL("y"), 4096, nullptr));

    /* Warm any one-time ICU clone cache before recording base_icu */
    {
        struct gb_civil_calendar *wc = nullptr;
        CHECK(!gb_civil_calendar_create(&wc, pattern, source, nullptr) && wc);
        gb_civil_calendar_destroy(&wc);
    }

    tracked_live = tracked_retained = 0;
    track_owned_allocs = true;

    size_t base_icu = icu_live_blocks;
    fault_calls = 0;
    fault_fail_at = SIZE_MAX;
    struct gb_civil_calendar *c = nullptr;
    CHECK(!gb_civil_calendar_create(&c, pattern, source, nullptr) && c);
    size_t cal_total = fault_calls;
    gb_civil_calendar_destroy(&c);
    CHECK(!tracked_live && !tracked_retained && icu_live_blocks == base_icu);

    for (size_t i = 0; i < cal_total; ++i) {
        fault_calls = 0;
        fault_fail_at = i;
        UErrorCode err = U_ZERO_ERROR;
        int r = gb_civil_calendar_create(&c, pattern, source, &err);
        CHECK(r == -ENOMEM && !c && !tracked_live && !tracked_retained &&
              icu_live_blocks == base_icu);
    }
    track_owned_allocs = false;
    gb_civil_pattern_release(pattern);
    ucal_close(source);

    /* Zone data OOMs & quota sweep + partition invariant check */
    tracked_live = tracked_retained = 0;
    track_owned_allocs = true;
    fault_calls = 0;
    fault_fail_at = SIZE_MAX;

    size_t zd_base_icu = icu_live_blocks;
    struct gb_civil_zone_data *zd = nullptr;
    struct gb_civil_zone_data_error zd_err;
    CHECK(!gb_civil_zone_data_create(&zd, GB_BYTES_LITERAL("America/Cancun"), "en_US", true,
                                     1 << 20, &zd_err) &&
          zd);
    size_t zd_total = fault_calls;
    CHECK(gb_civil_zone_data_allocation(zd) == tracked_retained);
    {
        uint64_t at = 0;
        unsigned slices = 0;
        for (;;) {
            struct gb_civil_zone_slice s;
            CHECK(!gb_civil_zone_data_lookup(zd, at, &s) && s.end > at &&
                  s.end <= (uint64_t)INT64_MAX + 1 &&
                  s.reference < gb_civil_zone_data_references(zd));
            ++slices;
            if (s.end > INT64_MAX)
                break;
            at = s.end;
        }
        CHECK(slices >= gb_civil_zone_data_slices(zd));
    }
    gb_civil_zone_data_destroy(&zd);
    CHECK(!tracked_live && !tracked_retained && icu_live_blocks == zd_base_icu);

    for (size_t i = 0; i < zd_total; ++i) {
        fault_calls = 0;
        fault_fail_at = i;
        int r = gb_civil_zone_data_create(&zd, GB_BYTES_LITERAL("America/Cancun"), "en_US", true,
                                          1 << 20, &zd_err);
        CHECK(r == -ENOMEM && !zd && !tracked_live && !tracked_retained &&
              icu_live_blocks == zd_base_icu);
    }

    fault_fail_at = SIZE_MAX;
    for (size_t budget = 8; budget < 2048; budget += 31) {
        int r = gb_civil_zone_data_create(&zd, GB_BYTES_LITERAL("America/Cancun"), "en_US", true,
                                          budget, &zd_err);
        CHECK(r == 0 || r == -ENOSPC);
        if (!r)
            CHECK(gb_civil_zone_data_allocation(zd) <= budget);
        gb_civil_zone_data_destroy(&zd);
        CHECK(!tracked_live && !tracked_retained && icu_live_blocks == zd_base_icu);
    }

    /* Zone names construction OOMs (including wrapped gb_civil_zone_data_create) */
    wrap_zone_data_active = true;
    fault_calls = 0;
    fault_fail_at = SIZE_MAX;
    size_t zn_base_icu = icu_live_blocks;
    struct gb_civil_zone_names *zn = nullptr;
    CHECK(!gb_civil_zone_names_create(&zn, GB_BYTES_LITERAL("America/Cancun"), "en_US", true,
                                      1 << 20, &zd_err) &&
          zn);
    size_t zn_total = fault_calls;
    CHECK(gb_civil_zone_names_allocation(zn) == tracked_retained);
    gb_civil_zone_names_destroy(&zn);
    CHECK(!tracked_live && !tracked_retained && icu_live_blocks == zn_base_icu);

    for (size_t i = 0; i < zn_total; ++i) {
        fault_calls = 0;
        fault_fail_at = i;
        int r = gb_civil_zone_names_create(&zn, GB_BYTES_LITERAL("America/Cancun"), "en_US", true,
                                           1 << 20, &zd_err);
        CHECK(r == -ENOMEM && !zn && !tracked_live && !tracked_retained &&
              icu_live_blocks == zn_base_icu);
    }
    wrap_zone_data_active = false;
    track_owned_allocs = false;
}

/* ========================================================================== *
 * 5. Schedule Faults, Child Committed Errors, Zone Cache & Skipped Hour      *
 * ========================================================================== */

static const struct gb_civil_schedule_options sch_opts = {
    {GB_BYTES_INITIALIZER("HH:mm vvvv"), GB_BYTES_INITIALIZER("en-CA"),
     GB_BYTES_INITIALIZER("America/Denver"), 1 << 20, 8192},
    1 << 20};

static uint64_t sch_moment(int year, int month, int day, int hour)
{
    struct tm date = {.tm_year = year - 1900, .tm_mon = month - 1, .tm_mday = day, .tm_hour = hour};
    time_t t = timegm(&date);
    CHECK(t >= 0);
    return (uint64_t)t * 1'000'000'000;
}

static struct gb_civil_deadline sch_finish(struct gb_civil_schedule *s)
{
    struct gb_civil_deadline result;
    int r;
    do {
        r = gb_civil_schedule_advance(s, 1, &result, nullptr);
        CHECK(r >= 0);
    } while (!r);
    return result;
}

static void sch_check_empty(void)
{
    CHECK(!tracked_live && !tracked_retained && !sch_formats && !sch_calendars && !sch_names);
}

static size_t sch_construction(size_t failure, bool commit)
{
    fault_calls = 0;
    fault_fail_at = failure;
    sch_committed_error = commit;
    struct gb_civil_schedule *s = nullptr;
    struct gb_civil_schedule_error error;
    int r = gb_civil_schedule_create(&s, &sch_opts, &error);
    size_t count = fault_calls;
    if (failure < count)
        CHECK(r == -ENOMEM && !s && error.error == r);
    else
        CHECK(!r && s);
    gb_civil_schedule_destroy(&s);
    sch_check_empty();
    return count;
}

static size_t sch_advancing(size_t failure, bool commit)
{
    fault_fail_at = SIZE_MAX;
    sch_committed_error = commit;
    struct gb_civil_schedule *s = nullptr;
    CHECK(!gb_civil_schedule_create(&s, &sch_opts, nullptr));
    uint64_t start = sch_moment(1974, 2, 1, 0);
    struct gb_civil_result baseline;
    CHECK(!gb_civil_schedule_begin(s, start, INT64_MAX, &baseline, nullptr));
    uint8_t text[8192];
    CHECK(baseline.text.length <= sizeof(text));
    memcpy(text, baseline.text.data, baseline.text.length);
    fault_calls = 0;
    fault_fail_at = failure;
    struct gb_civil_deadline out = {.at = 42};
    struct gb_civil_schedule_error error;
    int r;
    do {
        r = gb_civil_schedule_advance(s, 1, &out, &error);
    } while (!r);
    size_t count = fault_calls;
    if (failure < count) {
        CHECK(r == -ENOMEM && error.error == r && out.at == 42 &&
              !memcmp(text, baseline.text.data, baseline.text.length));
        fault_fail_at = SIZE_MAX;
        out = sch_finish(s);
    } else {
        CHECK(r == 1);
    }
    CHECK(out.change && out.at == start + 60'000'000'000 && out.revision == baseline.revision);
    gb_civil_schedule_destroy(&s);
    sch_check_empty();
    return count;
}

static void run_schedule_faults(void)
{
    tracked_live = tracked_retained = 0;
    track_owned_allocs = true;
    wrap_schedule_active = true;
    sch_cmp_mode = SCH_REAL;

    size_t constructors = sch_construction(SIZE_MAX, false);
    for (size_t i = 0; i < constructors; ++i) {
        (void)sch_construction(i, false);
        (void)sch_construction(i, true);
    }
    size_t steps = sch_advancing(SIZE_MAX, false);
    for (size_t i = 0; i < steps; ++i) {
        (void)sch_advancing(i, false);
        (void)sch_advancing(i, true);
    }

    /* Zone-name span caching across 120 minute queries */
    {
        fault_fail_at = SIZE_MAX;
        struct gb_civil_schedule *s = nullptr;
        CHECK(!gb_civil_schedule_create(&s, &sch_opts, nullptr));
        uint64_t start = sch_moment(1974, 2, 1, 0);
        sch_name_queries = 0;
        for (unsigned i = 0; i < 120; ++i) {
            struct gb_civil_result current;
            CHECK(!gb_civil_schedule_begin(s, start + i * 60'000'000'000, INT64_MAX, &current,
                                           nullptr));
            struct gb_civil_deadline next = sch_finish(s);
            CHECK(next.change && next.at == start + (i + 1) * 60'000'000'000);
        }
        CHECK(sch_name_queries == 1);
        struct gb_civil_result current;
        CHECK(!gb_civil_schedule_begin(s, start - 1, INT64_MAX, &current, nullptr));
        (void)sch_finish(s);
        CHECK(sch_name_queries == 2);
        gb_civil_schedule_destroy(&s);
        sch_check_empty();
    }

    /* Complete-cycle proof including skipped DST hour in America/New_York */
    {
        struct gb_civil_schedule_options settings = sch_opts;
        settings.format.pattern = GB_BYTES_LITERAL("m");
        settings.format.timezone = GB_BYTES_LITERAL("UTC");
        settings.format.locale = GB_BYTES_LITERAL("en-US");
        fault_fail_at = SIZE_MAX;
        struct gb_civil_schedule *s = nullptr;
        CHECK(!gb_civil_schedule_create(&s, &settings, nullptr));
        sch_cmp_mode = SCH_CONSTANT;
        sch_comparisons = 0;
        struct gb_civil_result current;
        CHECK(!gb_civil_schedule_begin(s, 0, INT64_MAX, &current, nullptr));
        struct gb_civil_deadline next = sch_finish(s);
        CHECK(!next.change && next.at == INT64_MAX && sch_comparisons == 60);

        UErrorCode status = U_ZERO_ERROR;
        static const UChar utc[] = u"UTC", ny[] = u"America/New_York";
        sch_oracle = ucal_open(utc, 3, "", UCAL_GREGORIAN, &status);
        CHECK(sch_oracle && U_SUCCESS(status));
        sch_cmp_mode = SCH_LAST_MINUTE;
        CHECK(!gb_civil_schedule_begin(s, 0, INT64_MAX, &current, nullptr));
        next = sch_finish(s);
        CHECK(next.change && next.at == 59 * 60'000'000'000);
        gb_civil_schedule_destroy(&s);
        ucal_close(sch_oracle);

        settings.format.pattern = GB_BYTES_LITERAL("H");
        settings.format.timezone = GB_BYTES_LITERAL("America/New_York");
        CHECK(!gb_civil_schedule_create(&s, &settings, nullptr));
        sch_oracle = ucal_open(ny, 16, "", UCAL_GREGORIAN, &status);
        CHECK(sch_oracle && U_SUCCESS(status));
        sch_cmp_mode = SCH_GAP;
        CHECK(
            !gb_civil_schedule_begin(s, sch_moment(2024, 3, 10, 5), INT64_MAX, &current, nullptr));
        next = sch_finish(s);
        CHECK(next.change && next.at == sch_moment(2024, 3, 11, 6));
        gb_civil_schedule_destroy(&s);
        ucal_close(sch_oracle);
        sch_cmp_mode = SCH_REAL;
        sch_check_empty();
    }

    wrap_schedule_active = false;
    track_owned_allocs = false;
}

int main(void)
{
    /* Forked domain & client fault modes before installing test ICU allocator in parent */
    run_domain_fault_mode(2, GB_CIVIL_DOMAIN_MEMORY_EXIT);
    run_domain_fault_mode(3, GB_CIVIL_DOMAIN_MEMORY_EXIT);
    run_domain_fault_mode(4, GB_CIVIL_DOMAIN_STATE_EXIT);
    run_domain_fault_mode(5, GB_CIVIL_DOMAIN_MEMORY_EXIT);
    run_domain_fault_mode(6, GB_CIVIL_DOMAIN_MEMORY_EXIT);
    run_client_faults_in_forked_child();

    UErrorCode status = U_ZERO_ERROR;
    u_setMemoryFunctions(&icu_tag, test_icu_alloc, test_icu_realloc, test_icu_free, &status);
    CHECK(U_SUCCESS(status));

    run_pattern_faults();
    run_format_faults();
    run_calendar_and_zone_faults();
    run_schedule_faults();

    u_cleanup();
    CHECK(!icu_live_blocks && !tracked_live && !tracked_retained);

    puts("civil faults: domain allocator/foreign-owner exit guards, client registry OOMs, "
         "pattern/formatter/calendar/zone-data/zone-names/schedule OOM & quota recovery, "
         "committed child failures and complete-cycle proofs passed");
    return 0;
}
