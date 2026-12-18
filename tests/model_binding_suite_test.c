#include "config/prepared.h"
#include "image/pixels.h"
#include "model/action_binding.h"
#include "model/binding.h"
#include "model/binding_program.h"
#include "model/image.h"
#include "model/model.h"
#include "model/service.h"
#include "module/buffer.h"
#include "module/model_writer.h"
#include "protocol/provider.h"
#include "reactor/dispatch.h"
#include "source/seed.h"
#include "support.h"
#include "worker/wire.h"

#include <dirent.h>
#include <fcntl.h>
#include <float.h>
#include <locale.h>
#include <math.h>
#include <stdckdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <uchar.h>
#include <unistd.h>

/* ---- Linker --wrap hooks for fault & row-lookup tests -------------------- */

void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t width);
void *__real_realloc(void *old, size_t size);
void __real_free(void *p);
void __real_free_sized(void *p, size_t size);
locale_t __real_newlocale(int mask, const char *name, locale_t base);
int __real_gb_model_find_row(const struct gb_model *m, uint64_t id, uint32_t *row);
int __real_gb_worker_start_preparer(struct gb_worker **worker, struct gb_reactor *reactor,
                                    uint64_t epoch, const char *path,
                                    const struct gb_preparer_limits *limits, uint64_t deadline);
int __real_gb_worker_invoke_borrowed(struct gb_worker *worker, const void *prefix,
                                     uint32_t prefix_length, const void *body, uint32_t body_length,
                                     uint64_t deadline, uint64_t *sequence);
int __real_gb_worker_progress(struct gb_worker *worker);
int __real_gb_worker_next(struct gb_worker *worker, struct gb_worker_notice *notice);
int __real_gb_worker_abort(struct gb_worker *worker, int reason);
int __real_gb_worker_take_resource(struct gb_worker *worker, uint64_t sequence, int *fd);
int __real_gb_model_map_trusted(struct gb_model **out, int fd, size_t budget,
                                struct gb_model_error *error);
int __real_gb_worker_destroy(struct gb_worker **worker);

static thread_local bool mb_alloc_active;
static thread_local bool mb_track_allocs;
static thread_local bool mb_locale_fail;
static thread_local size_t mb_calls, mb_fail_at = SIZE_MAX, mb_live, mb_retained;
static thread_local struct {
    void *pointer;
    size_t size;
} mb_allocs[64];

void *__wrap_malloc(size_t size);
void *__wrap_malloc(size_t size)
{
    if (!mb_alloc_active)
        return __real_malloc(size);
    if (mb_calls++ == mb_fail_at)
        return nullptr;
    void *p = __real_malloc(size);
    if (mb_track_allocs) {
        CHECK(p && mb_live < sizeof(mb_allocs) / sizeof(*mb_allocs));
        mb_allocs[mb_live++] = (typeof(*mb_allocs)){p, size};
        mb_retained += size;
    }
    return p;
}

void *__wrap_calloc(size_t count, size_t width);
void *__wrap_calloc(size_t count, size_t width)
{
    if (!mb_alloc_active)
        return __real_calloc(count, width);
    if (!mb_track_allocs)
        return mb_calls++ == mb_fail_at ? nullptr : __real_calloc(count, width);
    size_t size;
    CHECK(!ckd_mul(&size, count, width));
    if (mb_calls++ == mb_fail_at)
        return nullptr;
    void *p = __real_calloc(count, width);
    CHECK(p && mb_live < sizeof(mb_allocs) / sizeof(*mb_allocs));
    mb_allocs[mb_live++] = (typeof(*mb_allocs)){p, size};
    mb_retained += size;
    return p;
}

void *__wrap_realloc(void *old, size_t size);
void *__wrap_realloc(void *old, size_t size)
{
    if (!mb_alloc_active)
        return __real_realloc(old, size);
    if (!mb_track_allocs)
        return mb_calls++ == mb_fail_at ? nullptr : __real_realloc(old, size);
    if (!old)
        return __wrap_malloc(size);
    size_t i = 0;
    while (i < mb_live && mb_allocs[i].pointer != old)
        ++i;
    CHECK(i < mb_live);
    if (mb_calls++ == mb_fail_at)
        return nullptr;
    void *p = __real_realloc(old, size);
    CHECK(p);
    mb_retained = mb_retained - mb_allocs[i].size + size;
    mb_allocs[i] = (typeof(*mb_allocs)){p, size};
    return p;
}

void __wrap_free(void *p);
void __wrap_free(void *p)
{
    if (!p)
        return;
    if (mb_alloc_active && mb_track_allocs) {
        size_t i = 0;
        while (i < mb_live && mb_allocs[i].pointer != p)
            ++i;
        CHECK(i < mb_live);
        mb_retained -= mb_allocs[i].size;
        mb_allocs[i] = mb_allocs[--mb_live];
    }
    __real_free(p);
}

locale_t __wrap_newlocale(int mask, const char *name, locale_t base);
locale_t __wrap_newlocale(int mask, const char *name, locale_t base)
{
    if (mb_alloc_active && mb_locale_fail)
        return (locale_t)0;
    return __real_newlocale(mask, name, base);
}

static thread_local bool mb_count_lookups;
static thread_local unsigned mb_lookups;

int __wrap_gb_model_find_row(const struct gb_model *m, uint64_t id, uint32_t *row);
int __wrap_gb_model_find_row(const struct gb_model *m, uint64_t id, uint32_t *row)
{
    if (mb_count_lookups)
        ++mb_lookups;
    return __real_gb_model_find_row(m, id, row);
}

static thread_local bool ms_fault_active;
static struct gb_worker_notice ms_notices[8];
static unsigned ms_head, ms_count, ms_aborts, ms_takes;
static int ms_resource = -1, ms_adoption_error, ms_start_error;
static bool ms_partial_start;

int __wrap_gb_worker_start_preparer(struct gb_worker **worker, struct gb_reactor *reactor,
                                    uint64_t epoch, const char *path,
                                    const struct gb_preparer_limits *limits, uint64_t deadline);
int __wrap_gb_worker_start_preparer(struct gb_worker **worker, struct gb_reactor *reactor,
                                    uint64_t epoch, const char *path,
                                    const struct gb_preparer_limits *limits, uint64_t deadline)
{
    if (!ms_fault_active)
        return __real_gb_worker_start_preparer(worker, reactor, epoch, path, limits, deadline);
    CHECK(reactor && epoch && path && limits && deadline);
    *worker = !ms_start_error || ms_partial_start ? (void *)ms_notices : nullptr;
    return ms_start_error;
}

int __wrap_gb_worker_invoke_borrowed(struct gb_worker *worker, const void *prefix,
                                     uint32_t prefix_length, const void *body, uint32_t body_length,
                                     uint64_t deadline, uint64_t *sequence);
int __wrap_gb_worker_invoke_borrowed(struct gb_worker *worker, const void *prefix,
                                     uint32_t prefix_length, const void *body, uint32_t body_length,
                                     uint64_t deadline, uint64_t *sequence)
{
    if (!ms_fault_active)
        return __real_gb_worker_invoke_borrowed(worker, prefix, prefix_length, body, body_length,
                                                deadline, sequence);
    CHECK(worker && prefix && prefix_length && deadline && sequence);
    (void)body;
    (void)body_length;
    *sequence = 9;
    return 0;
}

int __wrap_gb_worker_progress(struct gb_worker *worker);
int __wrap_gb_worker_progress(struct gb_worker *worker)
{
    if (!ms_fault_active)
        return __real_gb_worker_progress(worker);
    CHECK(worker);
    return 0;
}

int __wrap_gb_worker_next(struct gb_worker *worker, struct gb_worker_notice *notice);
int __wrap_gb_worker_next(struct gb_worker *worker, struct gb_worker_notice *notice)
{
    if (!ms_fault_active)
        return __real_gb_worker_next(worker, notice);
    CHECK(worker);
    if (ms_head == ms_count)
        return 0;
    *notice = ms_notices[ms_head++];
    return 1;
}

int __wrap_gb_worker_abort(struct gb_worker *worker, int reason);
int __wrap_gb_worker_abort(struct gb_worker *worker, int reason)
{
    if (!ms_fault_active)
        return __real_gb_worker_abort(worker, reason);
    CHECK(worker && reason < 0);
    ++ms_aborts;
    return 0;
}

int __wrap_gb_worker_take_resource(struct gb_worker *worker, uint64_t sequence, int *fd);
int __wrap_gb_worker_take_resource(struct gb_worker *worker, uint64_t sequence, int *fd)
{
    if (!ms_fault_active)
        return __real_gb_worker_take_resource(worker, sequence, fd);
    CHECK(worker && sequence == 9 && ms_resource >= 0);
    ++ms_takes;
    *fd = ms_resource;
    ms_resource = -1;
    return 0;
}

int __wrap_gb_model_map_trusted(struct gb_model **out, int fd, size_t budget,
                                struct gb_model_error *error);
int __wrap_gb_model_map_trusted(struct gb_model **out, int fd, size_t budget,
                                struct gb_model_error *error)
{
    if (ms_fault_active && ms_adoption_error) {
        *out = nullptr;
        return ms_adoption_error;
    }
    return __real_gb_model_map_trusted(out, fd, budget, error);
}

int __wrap_gb_worker_destroy(struct gb_worker **worker);
int __wrap_gb_worker_destroy(struct gb_worker **worker)
{
    if (!ms_fault_active)
        return __real_gb_worker_destroy(worker);
    CHECK(*worker);
    *worker = nullptr;
    return 0;
}

static unsigned open_descriptor_count(void)
{
    DIR *d = opendir("/proc/self/fd");
    CHECK(d);
    unsigned count = 0;
    while (readdir(d))
        ++count;
    CHECK(closedir(d) == 0);
    return count;
}

/* ---- 1. Typed model schema, values, ownership & buffer overlap ----------- */

static void model_handmade(void)
{
    uint8_t bytes[76] = {};
    gb_put_u32(bytes, GB_MODEL_MAGIC);
    gb_put_u32(bytes + 4, 1);
    gb_put_u32(bytes + 8, 1);
    gb_put_u64(bytes + 12, 102);
    gb_put_u64(bytes + 20, 55);
    gb_put_u32(bytes + 40, 5);
    gb_put_u32(bytes + 44, 5);
    bytes[48] = GB_VALUE_U64;
    memcpy(bytes + 50, "valuebytes", 10);
    gb_put_u64(bytes + 60, 9);
    gb_put_u64(bytes + 68, UINT64_MAX);
    struct gb_model *model;
    struct gb_model_error error;
    CHECK(gb_model_prepare(&model, bytes, sizeof(bytes), &error) == 0);
    uint32_t row, column;
    CHECK(gb_model_find_row(model, 9, &row) == 0 && row == 0);
    CHECK(gb_model_find_column(model, GB_BYTES_LITERAL("value"), &column) == 0 && column == 0);
    struct gb_model_value value;
    CHECK(gb_model_get(model, row, column, &value) == 0 && value.present &&
          value.integer == UINT64_MAX);
    CHECK(gb_model_observed(model) == 102 && gb_model_source(model) == 55);
    gb_model_release(model);
}

static void model_reordered_schema(void)
{
    enum { COLUMNS = 96, ROWS = 3 };
    char names[COLUMNS][16];
    struct gb_model *models[2];
    for (unsigned permutation = 0; permutation < 2; ++permutation) {
        struct gb_column_spec schema[COLUMNS];
        for (unsigned j = 0; j < COLUMNS; ++j) {
            unsigned key = permutation ? COLUMNS - j - 1 : j;
            int n = snprintf(names[j], sizeof(names[j]), "field-%03u", key);
            CHECK(n > 0 && n < (int)sizeof(names[j]));
            schema[j] = (struct gb_column_spec){.name = {(const uint8_t *)names[j], (uint32_t)n},
                                                .unit = GB_BYTES_LITERAL("unit"),
                                                .kind = (enum gb_value_kind)(key % 4 + 1),
                                                .nullable = key % 5 != 0};
        }
        uint32_t length;
        CHECK(gb_model_size(schema, COLUMNS, ROWS, 5 * ROWS * COLUMNS / 4, &length) == 0);
        uint8_t *bytes = malloc(length);
        CHECK(bytes);
        struct gb_write_column fields[COLUMNS];
        struct gb_model_writer writer;
        CHECK(gb_model_write_begin(&writer, bytes, length, schema, fields, COLUMNS, ROWS,
                                   5 * ROWS * COLUMNS / 4, 99, 55) == 0);
        for (uint32_t row = 0; row < ROWS; ++row) {
            CHECK(gb_model_write_id(&writer, row, 100 + row) == 0);
            for (uint32_t j = 0; j < COLUMNS; ++j) {
                uint32_t key = permutation ? COLUMNS - j - 1 : j;
                if (schema[j].nullable && row == 1 && key % 3 == 1)
                    continue;
                switch (schema[j].kind) {
                case GB_VALUE_U64:
                    CHECK(gb_model_write_u64(&writer, row, j, UINT64_MAX - key - row) == 0);
                    break;
                case GB_VALUE_F64:
                    CHECK(gb_model_write_f64(&writer, row, j, (double)key + (double)row / 4) == 0);
                    break;
                case GB_VALUE_BOOL:
                    CHECK(gb_model_write_bool(&writer, row, j, (key + row) % 2 != 0) == 0);
                    break;
                case GB_VALUE_TEXT:
                    CHECK(gb_model_write_text(&writer, row, j, GB_BYTES_LITERAL("hello")) == 0);
                    break;
                case GB_VALUE_IMAGE:
                    CHECK(false);
                    break;
                }
            }
        }
        struct gb_model_error error;
        CHECK(gb_model_prepare(&models[permutation], bytes, length, &error) == 0);
        memset(bytes, 0xa5, length);
        free(bytes);
    }
    CHECK(gb_model_same_schema(models[0], models[1]));
    for (unsigned which = 0; which < 2; ++which)
        for (uint32_t row = 0; row < ROWS; ++row)
            for (uint32_t key = 0; key < COLUMNS; ++key) {
                struct gb_column_spec spec;
                struct gb_model_value value;
                CHECK(gb_model_column(models[which], key, &spec) == 0 &&
                      gb_model_get(models[which], row, key, &value) == 0);
                char expected_name[16];
                int name_size = snprintf(expected_name, sizeof(expected_name), "field-%03u", key);
                CHECK(name_size > 0 && spec.name.length == (uint32_t)name_size &&
                      !memcmp(spec.name.data, expected_name, spec.name.length));
                CHECK(spec.kind == key % 4 + 1 && spec.nullable == (key % 5 != 0) &&
                      spec.unit.length == 4 && !memcmp(spec.unit.data, "unit", 4));
                bool present = !(spec.nullable && row == 1 && key % 3 == 1);
                CHECK(value.kind == spec.kind && value.present == present);
                if (!present)
                    continue;
                switch (value.kind) {
                case GB_VALUE_U64:
                    CHECK(value.integer == UINT64_MAX - key - row);
                    break;
                case GB_VALUE_F64:
                    CHECK(value.real == (double)key + (double)row / 4);
                    break;
                case GB_VALUE_BOOL:
                    CHECK(value.boolean == ((key + row) % 2 != 0));
                    break;
                case GB_VALUE_TEXT:
                    CHECK(value.text.length == 5 && !memcmp(value.text.data, "hello", 5));
                    break;
                case GB_VALUE_IMAGE:
                    CHECK(false);
                    break;
                }
            }
    gb_model_release(models[0]);
    gb_model_release(models[1]);
}

static void test_model_core(void)
{
    model_handmade();
    model_reordered_schema();
    struct gb_column_spec schema[] = {
        {GB_BYTES_LITERAL("value"), GB_BYTES_LITERAL("ratio"), GB_VALUE_F64, true},
        {GB_BYTES_LITERAL("label"), GB_BYTES_LITERAL(""), GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("active"), GB_BYTES_LITERAL(""), GB_VALUE_BOOL, false}};
    uint32_t length;
    CHECK(gb_model_size(schema, 3, 2, 4, &length) == 0);
    uint8_t *bytes = malloc(length + 1);
    CHECK(bytes);
    struct gb_write_column columns[3];
    struct gb_model_writer writer;
    CHECK(gb_model_write_begin(&writer, bytes, length, schema, columns, 3, 2, 4, 123, 7) == 0);
    CHECK(gb_model_write_id(&writer, 0, 0) == 0 && gb_model_write_id(&writer, 1, 77) == 0);
    CHECK(gb_model_write_f64(&writer, 1, 0, 0.625) == 0);
    CHECK(gb_model_write_text(&writer, 0, 1, GB_BYTES_LITERAL("a")) == 0);
    CHECK(gb_model_write_text(&writer, 1, 1, GB_BYTES_LITERAL("\xe2\x82\xac")) == 0);
    CHECK(gb_model_write_bool(&writer, 0, 2, true) == 0);
    struct gb_model *model;
    struct gb_model_error error;
    CHECK(gb_model_prepare(&model, bytes, length, &error) == 0);
    CHECK(gb_model_rows(model) == 2 && gb_model_columns(model) == 3);
    uint32_t field;
    CHECK(gb_model_find_column(model, GB_BYTES_LITERAL("value"), &field) == 0 && field == 2);
    struct gb_model_value value;
    CHECK(gb_model_get(model, 0, field, &value) == 0 && !value.present);
    CHECK(gb_model_get(model, 1, field, &value) == 0 && value.present && value.real == 0.625);
    CHECK(gb_model_find_column(model, GB_BYTES_LITERAL("label"), &field) == 0 && field == 1);
    CHECK(gb_model_get(model, 1, field, &value) == 0 && value.text.length == 3 &&
          !memcmp(value.text.data, "\xe2\x82\xac", 3));
    for (uint32_t n = 0; n < length; ++n) {
        struct gb_model *bad = nullptr;
        CHECK(gb_model_prepare(&bad, bytes, n, &error) < 0 && !bad);
    }
    struct gb_model *bad = nullptr;
    CHECK(gb_model_prepare(&bad, bytes, length + 1, &error) < 0 && !bad);
    CHECK(gb_model_write_id(&writer, 1, 0) == 0);
    CHECK(gb_model_prepare(&bad, bytes, length, &error) == -EPROTO && !bad);
    CHECK(gb_model_write_id(&writer, 1, 77) == 0);
    CHECK(gb_model_write_f64(&writer, 1, 0, (double)NAN) == 0);
    CHECK(gb_model_prepare(&bad, bytes, length, &error) == -EPROTO && !bad);
    CHECK(gb_model_write_f64(&writer, 1, 0, 0.625) == 0);
    writer.text[1] = 0xc0;
    CHECK(gb_model_prepare(&bad, bytes, length, &error) == -EILSEQ && !bad);
    writer.text[1] = 0xe2;
    gb_put_u32(writer.values + columns[1].offset, UINT32_MAX);
    CHECK(gb_model_prepare(&bad, bytes, length, &error) == -EPROTO && !bad);
    gb_put_u32(writer.values + columns[1].offset, 0);
    gb_model_acquire(model);
    gb_model_release(model);
    memset(bytes, 0, length);
    CHECK(gb_model_get(model, 1, field, &value) == 0 && value.text.length == 3 &&
          value.text.data[0] == 0xe2);
    gb_model_release(model);
    free(bytes);

    struct gb_buffer buffer = {.limit = 4096};
    uint8_t source[240];
    for (unsigned i = 0; i < sizeof(source); ++i)
        source[i] = (uint8_t)i;
    CHECK(gb_buffer_append(&buffer, source, sizeof(source)) == 0);
    CHECK(gb_buffer_append(&buffer, buffer.data + 10, 200) == 0);
    CHECK(buffer.length == 440 && !memcmp(buffer.data + 240, source + 10, 200));
    gb_buffer_free(&buffer);
}

/* ---- 2. Model UTF-8 interval validation & error ordering ----------------- */

static bool utf8_reference(const uint8_t *bytes, uint32_t length)
{
    mbstate_t state = {};
    while (length) {
        char32_t cp;
        size_t n = mbrtoc32(&cp, (const char *)bytes, length, &state);
        if (n == (size_t)-1 || n == (size_t)-2 || n == (size_t)-3 || cp > 0x10ffff ||
            (cp >= 0xd800 && cp <= 0xdfff))
            return false;
        if (!n)
            n = 1;
        CHECK(n <= length);
        bytes += n;
        length -= (uint32_t)n;
    }
    return true;
}

static uint64_t text_rng_state = 0x74833bea5df01;
static uint32_t text_rng_next(void)
{
    text_rng_state ^= text_rng_state << 13;
    text_rng_state ^= text_rng_state >> 7;
    text_rng_state ^= text_rng_state << 17;
    return (uint32_t)text_rng_state;
}

static void text_scalar_slices(void)
{
    const struct gb_column_spec spec = {GB_BYTES_LITERAL("t"), {}, GB_VALUE_TEXT, false};
    uint8_t raw[64];
    for (unsigned trial = 0; trial < 10000; ++trial) {
        uint32_t n = text_rng_next() % 65;
        for (uint32_t i = 0; i < n; ++i)
            raw[i] = (uint8_t)text_rng_next();
        uint32_t length;
        CHECK(gb_model_size(&spec, 1, 3, 64 + n, &length) == 0);
        uint8_t *bytes = malloc(length);
        CHECK(bytes);
        struct gb_model_writer writer;
        struct gb_write_column column;
        CHECK(gb_model_write_begin(&writer, bytes, length, &spec, &column, 1, 3, 64 + n, 1, 1) ==
              0);
        memset(writer.text, 'P', 64);
        memcpy(writer.text + 64, raw, n);
        for (uint32_t i = 0; i < 3; ++i) {
            CHECK(gb_model_write_id(&writer, i, i) == 0);
            gb_put_u32(writer.values + i * 8, 0);
            gb_put_u32(writer.values + i * 8 + 4, 64);
        }
        for (uint32_t sample = 0; sample < 16; ++sample) {
            uint32_t start = text_rng_next() % (n + 1), size = text_rng_next() % (n - start + 1);
            gb_put_u32(writer.values + 16, 64 + start);
            gb_put_u32(writer.values + 20, size);
            struct gb_model *model;
            struct gb_model_error error;
            int result = gb_model_prepare(&model, bytes, length, &error);
            bool valid = utf8_reference(raw + start, size);
            CHECK(valid ? result == 0 : result == -EILSEQ && !model);
            if (!valid) {
                CHECK(error.offset == (uint32_t)(writer.values + 16 - bytes));
                continue;
            }
            struct gb_model_value value;
            CHECK(gb_model_get(model, 2, 0, &value) == 0 && value.present &&
                  value.text.length == size && !memcmp(value.text.data, raw + start, size));
            size_t allocation = gb_model_allocation(model);
            gb_model_release(model);
            if (!sample) {
                CHECK(gb_model_prepare_bounded(&model, bytes, length, allocation, &error) == 0);
                gb_model_release(model);
                CHECK(gb_model_prepare_bounded(&model, bytes, length, allocation - 1, &error) ==
                          -EMSGSIZE &&
                      !model);
            }
        }
        free(bytes);
    }
}

static void text_intervals(void)
{
    enum { ROWS = 512, TEXT = 4097 };
    const struct gb_column_spec spec = {GB_BYTES_LITERAL("t"), {}, GB_VALUE_TEXT, false};
    uint32_t length;
    CHECK(gb_model_size(&spec, 1, ROWS, TEXT, &length) == 0);
    uint8_t *bytes = malloc(length);
    CHECK(bytes);
    struct gb_model_writer writer;
    struct gb_write_column column;
    CHECK(gb_model_write_begin(&writer, bytes, length, &spec, &column, 1, ROWS, TEXT, 1, 1) == 0);
    for (unsigned i = 0; i < TEXT - 1; i += 4)
        memcpy(writer.text + i, "\xf0\x9f\x8c\x8d", 4);
    writer.text[TEXT - 1] = 0xff;
    for (uint32_t i = 0; i < ROWS; ++i) {
        CHECK(gb_model_write_id(&writer, i, i) == 0);
        uint32_t start = (text_rng_next() % 1024) * 4;
        uint32_t size = (text_rng_next() % ((4096 - start) / 4 + 1)) * 4;
        gb_put_u32(writer.values + i * 8, start);
        gb_put_u32(writer.values + i * 8 + 4, size);
    }
    struct gb_model *model;
    struct gb_model_error error;
    CHECK(gb_model_prepare(&model, bytes, length, &error) == 0);
    for (uint32_t i = 0; i < ROWS; ++i) {
        struct gb_model_value value;
        CHECK(gb_model_get(model, i, 0, &value) == 0 && value.present);
        uint32_t start = gb_get_u32(writer.values + i * 8),
                 size = gb_get_u32(writer.values + i * 8 + 4);
        CHECK(value.text.length == size && !memcmp(value.text.data, writer.text + start, size));
    }
    memset(bytes, 0xa5, length);
    struct gb_model_value value;
    CHECK(gb_model_get(model, 0, 0, &value) == 0 &&
          utf8_reference(value.text.data, value.text.length));
    gb_model_release(model);
    free(bytes);
}

static void text_boundaries(void)
{
    const uint8_t data[] = {0x41, 0xc2, 0x80, 0xe0, 0xa0, 0x80, 0xed, 0x9f, 0xbf, 0xee, 0x80,
                            0x80, 0xf0, 0x90, 0x80, 0x80, 0xf4, 0x8f, 0xbf, 0xbf, 0};
    const struct gb_column_spec spec = {GB_BYTES_LITERAL("t"), {}, GB_VALUE_TEXT, false};
    for (uint32_t start = 0; start <= sizeof(data); ++start)
        for (uint32_t end = start; end <= sizeof(data); ++end) {
            uint32_t length;
            CHECK(gb_model_size(&spec, 1, 3, sizeof(data), &length) == 0);
            uint8_t *bytes = malloc(length);
            CHECK(bytes);
            struct gb_model_writer writer;
            struct gb_write_column column;
            CHECK(gb_model_write_begin(&writer, bytes, length, &spec, &column, 1, 3, sizeof(data),
                                       1, 1) == 0);
            memcpy(writer.text, data, sizeof(data));
            for (uint32_t i = 0; i < 3; ++i) {
                CHECK(gb_model_write_id(&writer, i, i) == 0);
                gb_put_u32(writer.values + i * 8, i == 2 ? start : 0);
                gb_put_u32(writer.values + i * 8 + 4, i == 2 ? end - start : sizeof(data));
            }
            struct gb_model *model;
            struct gb_model_error error;
            int result = gb_model_prepare(&model, bytes, length, &error);
            CHECK(utf8_reference(data + start, end - start) ? !result : result == -EILSEQ);
            gb_model_release(model);
            free(bytes);
        }
}

static void text_mixed_intervals(void)
{
    enum { ROWS = 128, TEXT = 512 };
    const struct gb_column_spec spec = {GB_BYTES_LITERAL("t"), {}, GB_VALUE_TEXT, false};
    uint32_t length;
    CHECK(gb_model_size(&spec, 1, ROWS, TEXT, &length) == 0);
    uint8_t *bytes = malloc(length);
    CHECK(bytes);
    struct gb_model_writer writer;
    struct gb_write_column column;
    for (unsigned trial = 0; trial < 4096; ++trial) {
        CHECK(gb_model_write_begin(&writer, bytes, length, &spec, &column, 1, ROWS, TEXT, 1, 1) ==
              0);
        for (unsigned i = 0; i < TEXT; i += 4)
            memcpy(writer.text + i, "\xf0\x9f\x8c\x8d", 4);
        writer.text[text_rng_next() % TEXT] = (uint8_t)text_rng_next();
        uint32_t first_bad = UINT32_MAX;
        for (uint32_t i = 0; i < ROWS; ++i) {
            CHECK(gb_model_write_id(&writer, i, i) == 0);
            uint32_t start = text_rng_next() % TEXT, size = text_rng_next() % (TEXT - start + 1);
            if (i % 8) {
                start = start / 4 * 4;
                size = size / 4 * 4;
            }
            gb_put_u32(writer.values + i * 8, start);
            gb_put_u32(writer.values + i * 8 + 4, size);
            if (!utf8_reference(writer.text + start, size) && first_bad == UINT32_MAX)
                first_bad = (uint32_t)(writer.values - bytes) + i * 8;
        }
        struct gb_model *model;
        struct gb_model_error error;
        int result = gb_model_prepare(&model, bytes, length, &error);
        CHECK(first_bad == UINT32_MAX ? !result : result == -EILSEQ && error.offset == first_bad);
        gb_model_release(model);
    }
    free(bytes);
}

static void text_error_order(void)
{
    const struct gb_column_spec schema[] = {{GB_BYTES_LITERAL("text"), {}, GB_VALUE_TEXT, false},
                                            {GB_BYTES_LITERAL("number"), {}, GB_VALUE_U64, true},
                                            {GB_BYTES_LITERAL("flag"), {}, GB_VALUE_BOOL, false}};
    uint32_t length;
    CHECK(gb_model_size(schema, 3, 2, 2, &length) == 0);
    uint8_t *bytes = malloc(length);
    CHECK(bytes);
    for (unsigned scenario = 0; scenario < 4; ++scenario) {
        struct gb_write_column fields[3];
        struct gb_model_writer writer;
        CHECK(gb_model_write_begin(&writer, bytes, length, schema, fields, 3, 2, 2, 1, 1) == 0);
        CHECK(gb_model_write_id(&writer, 1, 1) == 0);
        writer.text[0] = 'A';
        writer.text[1] = 0xff;
        for (unsigned row = 0; row < 2; ++row) {
            gb_put_u32(writer.values + row * writer.stride + fields[0].offset,
                       scenario == 0 || scenario == 2 ? 1 : row);
            gb_put_u32(writer.values + row * writer.stride + fields[0].offset + 4, 1);
        }
        uint32_t expected;
        int code;
        if (scenario < 2) {
            writer.values[fields[1].offset] = 1;
            code = scenario ? -EPROTO : -EILSEQ;
            expected = (uint32_t)(writer.values - bytes) + fields[scenario ? 1 : 0].offset;
        } else {
            CHECK(gb_model_write_id(&writer, 1, 0) == 0);
            code = scenario == 2 ? -EILSEQ : -EPROTO;
            expected = scenario == 2 ? (uint32_t)(writer.values - bytes) + fields[0].offset
                                     : (uint32_t)(writer.ids + 8 - bytes);
        }
        struct gb_model *model;
        struct gb_model_error error;
        CHECK(gb_model_prepare(&model, bytes, length, &error) == code && !model &&
              error.offset == expected);
    }
    free(bytes);
}

static void text_transitioned_errors(void)
{
    const struct gb_column_spec schema[] = {{GB_BYTES_LITERAL("t"), {}, GB_VALUE_TEXT, false},
                                            {GB_BYTES_LITERAL("b"), {}, GB_VALUE_BOOL, false}};
    for (uint32_t rows = 20; rows <= 512; rows += 492) {
        uint32_t length;
        CHECK(gb_model_size(schema, 2, rows, 256, &length) == 0);
        uint8_t *bytes = malloc(length);
        CHECK(bytes);
        for (unsigned scenario = 0; scenario < 4; ++scenario) {
            struct gb_write_column fields[2];
            struct gb_model_writer writer;
            CHECK(gb_model_write_begin(&writer, bytes, length, schema, fields, 2, rows, 256, 1,
                                       1) == 0);
            memset(writer.text, 0xff, 256);
            memset(writer.text, 'A', 32);
            memset(writer.text + 160, 'B', 32);
            for (uint32_t row = 0; row < rows; ++row) {
                CHECK(gb_model_write_id(&writer, row, row) == 0);
                gb_put_u32(writer.values + (size_t)row * writer.stride, row % 2 ? 160 : 0);
                gb_put_u32(writer.values + (size_t)row * writer.stride + 4, 32);
            }
            int expected = 0;
            uint32_t position = 0;
            if (scenario == 1 || scenario == 3) {
                uint32_t row = scenario == 1 ? 12 : 10;
                uint8_t *bad = writer.values + (size_t)row * writer.stride;
                gb_put_u32(bad, 32);
                gb_put_u32(bad + 4, 1);
                expected = -EILSEQ;
                position = (uint32_t)(bad - bytes);
            }
            if (scenario == 1 || scenario == 2) {
                uint32_t row = scenario == 1 ? 13 : 11;
                uint8_t *bad = writer.values + (size_t)row * writer.stride + fields[1].offset;
                *bad = 2;
                if (scenario == 2) {
                    expected = -EPROTO;
                    position = (uint32_t)(bad - bytes);
                    gb_put_u32(writer.values + 12 * writer.stride, 32);
                    gb_put_u32(writer.values + 12 * writer.stride + 4, 1);
                }
            }
            if (scenario == 3)
                CHECK(gb_model_write_id(&writer, 12, 11) == 0);
            struct gb_model *model;
            struct gb_model_error error;
            CHECK(gb_model_prepare(&model, bytes, length, &error) == expected);
            if (expected)
                CHECK(!model && error.offset == position);
            else
                for (uint32_t row = 0; row < rows; ++row) {
                    struct gb_model_value value;
                    CHECK(gb_model_get(model, row, 1, &value) == 0 && value.text.length == 32 &&
                          value.text.data[0] == (row % 2 ? 'B' : 'A'));
                }
            gb_model_release(model);
        }
        free(bytes);
    }
}

static void test_model_text(void)
{
    CHECK(setlocale(LC_CTYPE, "C.UTF-8"));
    text_boundaries();
    text_scalar_slices();
    text_intervals();
    text_mixed_intervals();
    text_error_order();
    text_transitioned_errors();
}

/* ---- 3. Model image catalogs, memfd mapping & bounded pixel bindings ----- */

static unsigned mr_released;
static void mr_release_image(struct gb_pixel_asset *asset)
{
    ++mr_released;
    gb_pixel_asset_release(asset);
}
static void mr_other_release(struct gb_pixel_asset *asset)
{
    mr_release_image(asset);
}
static struct gb_pixel_asset *mr_pixel(struct gb_pixel_pool *pool, uint8_t red)
{
    uint8_t bytes[48] = {};
    gb_put_u32(bytes, GB_PIXELS_MAGIC);
    gb_put_u32(bytes + 4, GB_PIXELS_RGBA8);
    gb_put_u64(bytes + 8, sizeof(bytes));
    gb_put_u32(bytes + 16, 1);
    gb_put_u32(bytes + 24, 1);
    gb_put_u32(bytes + 28, 1);
    gb_put_u64(bytes + 32, 44);
    bytes[44] = red;
    bytes[47] = 255;
    struct gb_pixel_asset *upload, *asset;
    CHECK(!gb_pixel_upload_begin(pool, sizeof(bytes), &upload) &&
          !gb_pixel_upload_append(upload, (struct gb_bytes){bytes, sizeof(bytes)}) &&
          !gb_pixel_upload_finish(&upload, &asset, nullptr));
    return asset;
}

static uint64_t mr_handles0[] = {7, 3, 5}, mr_handles1[] = {9}, mr_handles2[] = {8, 4, 6, 2};
static const struct gb_model_image_group mr_groups[] = {
    {50, mr_handles0, 3}, {20, mr_handles1, 1}, {70, mr_handles2, 4}};

static uint8_t *mr_make(uint32_t *length, struct gb_model_writer *writer,
                        struct gb_write_column fields[3])
{
    const struct gb_column_spec spec[] = {{GB_BYTES_LITERAL("z"), {}, GB_VALUE_IMAGE, true},
                                          {GB_BYTES_LITERAL("a"), {}, GB_VALUE_IMAGE, false},
                                          {GB_BYTES_LITERAL("title"), {}, GB_VALUE_TEXT, false}};
    CHECK(!gb_model_size_images(spec, 3, 3, 9, mr_groups, 3, length));
    uint8_t *bytes = malloc(*length);
    CHECK(bytes && !gb_model_write_begin_images(writer, bytes, *length, spec, fields, 3, 3, 9,
                                                mr_groups, 3, 5, 6));
    for (uint32_t row = 0; row < 3; ++row) {
        CHECK(!gb_model_write_id(writer, row, row + 1) &&
              !gb_model_write_image(writer, row, 1, row * 2) &&
              !gb_model_write_text(writer, row, 2, GB_BYTES_LITERAL("row")));
        if (row)
            CHECK(!gb_model_write_image(writer, row, 0, row * 2 + 1));
    }
    return bytes;
}

static void mr_verify(struct gb_model *model)
{
    CHECK(gb_model_image_count(model) == 8 && gb_model_image_groups(model) == 3);
    const uint64_t keys[] = {7, 3, 5, 9, 8, 4, 6, 2};
    for (uint32_t i = 0; i < 8; ++i) {
        uint64_t cap = 0, resource = 0;
        uint32_t origin;
        CHECK(!gb_model_image_key(model, i, &cap, &resource) && resource == keys[i] &&
              cap == (i < 3    ? 50
                      : i == 3 ? 20
                               : 70) &&
              !gb_model_image_origin(model, i, &origin));
        CHECK(!gb_model_image_resource(model, i, &resource) && resource == keys[i]);
    }
    for (uint32_t i = 0; i < 3; ++i) {
        struct gb_model_image_scope scope;
        CHECK(!gb_model_image_group_at(model, i, &scope) &&
              scope.capability == mr_groups[i].capability && scope.count == mr_groups[i].count &&
              scope.first == (i == 0   ? 0
                              : i == 1 ? 3
                                       : 4));
    }
    for (uint32_t row = 0; row < 3; ++row) {
        struct gb_model_value value;
        CHECK(!gb_model_get(model, row, 0, &value) && value.kind == GB_VALUE_IMAGE &&
              value.present && value.image == row * 2);
        CHECK(!gb_model_get(model, row, 2, &value) && value.kind == GB_VALUE_IMAGE &&
              value.present == (row != 0));
        if (row)
            CHECK(value.image == row * 2 + 1);
    }
}

static void mr_reject(uint8_t *bytes, uint32_t length, uint32_t offset)
{
    struct gb_model *model = nullptr;
    struct gb_model_error error;
    CHECK(gb_model_prepare(&model, bytes, length, &error) == -EPROTO && !model &&
          error.offset == offset);
}

static void mr_catalog_shapes(void)
{
    const struct gb_column_spec spec = {GB_BYTES_LITERAL("p"), {}, GB_VALUE_IMAGE, false};
    for (uint32_t ng = 1; ng <= 33; ++ng) {
        for (uint32_t extra = 0; extra <= ng + 1; ++extra) {
            uint32_t n = ng + extra, length;
            struct gb_model_image_group *catalog = malloc((size_t)ng * sizeof(*catalog));
            uint64_t *ids = malloc((size_t)n * sizeof(*ids));
            CHECK(catalog && ids);
            uint32_t at = 0;
            for (uint32_t g = 0; g < ng; ++g) {
                uint32_t count = g ? 1 : extra + 1;
                catalog[g] = (struct gb_model_image_group){1000 + ng - g, ids + at, count};
                for (uint32_t j = 0; j < count; ++j)
                    ids[at++] = ((uint64_t)g << 32) + count - j;
            }
            CHECK(!gb_model_size_images(&spec, 1, n, 0, catalog, ng, &length));
            uint64_t expected_catalog = (uint64_t)ng * 16 + (uint64_t)n * 8;
            if ((uint64_t)n * 16 < expected_catalog)
                expected_catalog = (uint64_t)n * 16;
            CHECK(length == 51 + expected_catalog + (uint64_t)n * 12);
            uint8_t *bytes = malloc(length);
            struct gb_model_writer w;
            struct gb_write_column field;
            CHECK(bytes && !gb_model_write_begin_images(&w, bytes, length, &spec, &field, 1, n, 0,
                                                        catalog, ng, 1, 1));
            for (uint32_t i = 0; i < n; ++i)
                CHECK(!gb_model_write_id(&w, i, i + 1) && !gb_model_write_image(&w, i, 0, i));
            struct gb_model *direct, *mapped;
            struct gb_model_error error;
            int fd;
            CHECK(!gb_model_prepare(&direct, bytes, length, &error) &&
                  !gb_model_prepare_file(&fd, bytes, length, 1 << 20, &error) &&
                  !gb_model_map_trusted(&mapped, fd, 1 << 20, &error));
            uint8_t header[32];
            struct stat info;
            CHECK(!fstat(fd, &info) && pread(fd, header, sizeof(header), 0) == sizeof(header) &&
                  !close(fd));
            size_t metadata =
                GB_MODEL_IMAGE_HEADER + GB_MODEL_FIELD_BYTES + (ng == n ? 0 : (size_t)(ng - 1) * 4);
            metadata = (metadata + 7) & ~(size_t)7;
            CHECK((uint64_t)info.st_size == metadata + length &&
                  gb_get_u32(header + 28) == (ng | (ng == n ? UINT32_C(1) << 31 : 0)));
            at = 0;
            for (uint32_t g = 0; g < ng; ++g) {
                struct gb_model_image_scope a, b;
                CHECK(!gb_model_image_group_at(direct, g, &a) &&
                      !gb_model_image_group_at(mapped, g, &b) && a.first == at &&
                      a.count == catalog[g].count && a.capability == catalog[g].capability &&
                      a.first == b.first && a.count == b.count && a.capability == b.capability &&
                      a.origin == b.origin);
                for (uint32_t j = 0; j < a.count; ++j, ++at) {
                    uint64_t cap, resource;
                    uint32_t origin;
                    struct gb_model_value value;
                    CHECK(!gb_model_image_key(direct, at, &cap, &resource) && cap == a.capability &&
                          resource == ids[at] && !gb_model_image_key(mapped, at, &cap, &resource) &&
                          cap == a.capability && resource == ids[at] &&
                          !gb_model_image_origin(mapped, at, &origin) &&
                          gb_get_u64(bytes + origin) == ids[at] &&
                          !gb_model_get(mapped, at, 0, &value) && value.kind == GB_VALUE_IMAGE &&
                          value.image == at);
                }
            }
            if (ng == 3 && n == 4) {
                gb_put_u64(bytes + 51 + 3 * 16, catalog[0].capability);
                mr_reject(bytes, length, 51 + 3 * 16);
                gb_put_u64(bytes + 51 + 3 * 16, catalog[2].capability);
                gb_put_u64(bytes + 51 + 2 * 16, catalog[0].capability);
                mr_reject(bytes, length, 32);
            }
            gb_model_release(direct);
            gb_model_release(mapped);
            free(bytes);
            free(ids);
            free(catalog);
        }
    }
}

static void test_model_resources(void)
{
    mr_released = 0;
    mr_catalog_shapes();
    uint32_t length;
    struct gb_model_writer writer;
    struct gb_write_column fields[3];
    uint8_t *bytes = mr_make(&length, &writer, fields), *saved = malloc(length);
    CHECK(saved);
    memcpy(saved, bytes, length);
    CHECK(gb_get_u32(bytes) == 0x324d4247 && gb_get_u32(bytes + 32) == 3 &&
          gb_get_u32(bytes + 36) == 8);
    uint32_t keys = (uint32_t)(writer.ids - bytes) - 8 * 8, directory = keys - 3 * 16;
    CHECK(gb_get_u32(bytes + directory + 12) == 0 &&
          gb_get_u32(bytes + directory + 28) == GB_MODEL_IMAGE_SORTED);
    struct gb_model *model;
    struct gb_model_error error;
    CHECK(!gb_model_prepare(&model, bytes, length, &error));
    mr_verify(model);
    struct gb_pixel_asset *unchanged = (void *)(uintptr_t)1;
    CHECK(gb_model_image(model, 0, &unchanged) == -EAGAIN && unchanged == (void *)(uintptr_t)1);
    size_t exact = gb_model_allocation(model);
    struct gb_model *other;
    CHECK(gb_model_prepare_bounded(&other, bytes, length, exact - 1, &error) == -EMSGSIZE &&
          !other);
    CHECK(!gb_model_prepare_bounded(&other, bytes, length, exact, &error));
    gb_model_release(other);
    struct gb_pixel_pool *pool;
    CHECK(!gb_pixel_pool_create(&pool, 1 << 20, 4));
    struct gb_pixel_asset *assets[] = {mr_pixel(pool, 20), mr_pixel(pool, 40), mr_pixel(pool, 60)};
    CHECK(gb_model_bind_image(model, 1, assets[0], mr_release_image) == -ESTALE);
    gb_model_acquire(model);
    CHECK(gb_model_bind_image(model, 0, assets[0], mr_release_image) == -EBUSY);
    gb_model_release(model);
    for (uint32_t i = 0; i < 4; ++i) {
        gb_pixel_asset_acquire(assets[i % 3]);
        CHECK(!gb_model_bind_image(model, i, assets[i % 3], mr_release_image));
    }
    CHECK(gb_model_bind_image(model, 4, assets[1], mr_other_release) == -EXDEV &&
          gb_model_image(model, 0, &unchanged) == -EAGAIN);
    gb_model_release(model);
    CHECK(mr_released == 4 && gb_pixel_pool_usage(pool).files == 3);
    int fd;
    CHECK(!gb_model_prepare_file(&fd, bytes, length, exact, &error));
    struct stat info;
    CHECK(!fstat(fd, &info));
    uint8_t *wire = malloc(length);
    CHECK(wire && pread(fd, wire, length, info.st_size - length) == length &&
          !memcmp(wire, bytes, length));
    free(wire);
    CHECK(!gb_model_map_trusted(&model, fd, exact, &error) && !close(fd));
    mr_verify(model);
    for (uint32_t i = 0; i < 8; ++i) {
        gb_pixel_asset_acquire(assets[i % 3]);
        CHECK(!gb_model_bind_image(model, i, assets[i % 3], mr_release_image));
    }
    for (unsigned i = 0; i < 3; ++i)
        gb_pixel_asset_release(assets[i]);
    gb_pixel_pool_release(pool);
    for (uint32_t i = 0; i < 8; ++i) {
        struct gb_pixel_asset *asset;
        struct gb_pixel_representation p;
        CHECK(!gb_model_image(model, i, &asset) &&
              !gb_pixels_at(gb_pixel_asset_family(asset), 0, &p) &&
              p.pixels[0] == 20 + (i % 3) * 20);
    }
    gb_model_acquire(model);
    gb_model_release(model);
    mr_verify(model);
    gb_model_release(model);
    CHECK(mr_released == 12);
    gb_put_u64(bytes + directory + 32, 50);
    mr_reject(bytes, length, directory + 32);
    memcpy(bytes, saved, length);
    gb_put_u64(bytes + keys + 16, 7);
    mr_reject(bytes, length, keys + 16);
    memcpy(bytes, saved, length);
    gb_put_u32(bytes + directory + 12, GB_MODEL_IMAGE_SORTED);
    mr_reject(bytes, length, keys + 8);
    memcpy(bytes, saved, length);
    gb_put_u64(bytes + keys + 56, 0);
    mr_reject(bytes, length, keys + 56);
    memcpy(bytes, saved, length);
    gb_put_u32(bytes + directory + 24, 0);
    mr_reject(bytes, length, directory + 24);
    memcpy(bytes, saved, length);
    gb_put_u32(bytes + directory + 44, 2);
    mr_reject(bytes, length, directory + 44);
    memcpy(bytes, saved, length);
    gb_put_u32(bytes + directory + 40, 3);
    mr_reject(bytes, length, 36);
    memcpy(bytes, saved, length);
    gb_put_u32(writer.values + fields[1].offset, 8);
    mr_reject(bytes, length, (uint32_t)(writer.values - bytes) + fields[1].offset);
    memcpy(bytes, saved, length);
    gb_put_u32(writer.values + fields[0].offset, 1);
    mr_reject(bytes, length, (uint32_t)(writer.values - bytes) + fields[0].offset);
    memcpy(bytes, saved, length);
    gb_put_u32(bytes, 0x314d4247);
    mr_reject(bytes, length, 0);
    memcpy(bytes, saved, length);
    for (uint32_t n = 0; n < length; ++n)
        CHECK(gb_model_prepare(&other, bytes, n, &error) < 0 && !other);
    free(saved);
    free(bytes);
    const struct gb_column_spec empty = {GB_BYTES_LITERAL("image"), {}, GB_VALUE_IMAGE, true};
    CHECK(!gb_model_size(&empty, 1, 1, 0, &length));
    bytes = malloc(length);
    CHECK(bytes && !gb_model_write_begin(&writer, bytes, length, &empty, fields, 1, 1, 0, 1, 1) &&
          !gb_model_prepare(&model, bytes, length, &error) && !gb_model_image_count(model));
    struct gb_model_value value;
    CHECK(!gb_model_get(model, 0, 0, &value) && value.kind == GB_VALUE_IMAGE && !value.present);
    gb_model_release(model);
    free(bytes);
}

/* ---- 4. Model preparer service (live worker + fault injection) ----------- */

enum ms_wait_for { MS_READY, MS_RESULT, MS_CLOSED };

static void ms_await(struct gb_reactor *r, struct gb_model_service *s, enum ms_wait_for wanted)
{
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_model_service_status status;
        CHECK(test_now() < end && gb_model_service_progress(s) == 0 &&
              gb_model_service_status(s, &status) == 0);
        if (wanted == MS_READY    ? status.ready
            : wanted == MS_RESULT ? status.result_pending
                                  : status.closed)
            return;
        CHECK(!status.closed);
        struct gb_io_event events[32];
        size_t count;
        CHECK(gb_reactor_poll(r, events, 32, end, &count) == 0);
        for (size_t i = 0; i < count; ++i)
            CHECK(gb_event_dispatch(&events[i]) == 0);
    }
}

static void ms_stop(struct gb_reactor *r, struct gb_model_service **s)
{
    CHECK(gb_model_service_stop(*s, test_deadline()) == 0);
    ms_await(r, *s, MS_CLOSED);
    CHECK(gb_model_service_destroy(s) == 0 && !*s);
}

static void test_model_service_live(void)
{
    char exe[PATH_MAX];
    gb_test_build_path(exe, sizeof(exe), "libexec/gaybar-prepare");
    unsigned before = open_descriptor_count();
    struct gb_reactor *r;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(gb_reactor_create(&r, &config, &diagnostic) == 0);
    /* File-preparer opcodes and model byte budgets are independent wire fields. */
    const uint64_t budgets[] = {
        GB_SEED_REQUEST_MAGIC - 1,
        GB_SEED_REQUEST_MAGIC,
        GB_SEED_REQUEST_MAGIC + 1,
#if SIZE_MAX > UINT32_MAX
        (UINT64_C(1) << 32) + GB_SEED_REQUEST_MAGIC - 1,
        (UINT64_C(1) << 32) + GB_SEED_REQUEST_MAGIC,
        (UINT64_C(1) << 32) + GB_SEED_REQUEST_MAGIC + 1,
#endif
    };
    struct gb_preparer_limits limits = {budgets[sizeof(budgets) / sizeof(*budgets) - 1],
                                        8 * 1024 * 1024, 12};
    struct gb_model_service *s;
    CHECK(gb_model_service_start(&s, r, 11, exe, &limits, test_deadline()) == 0);
    uint64_t sequence = 123;
    CHECK(gb_model_service_submit_image(s, (struct gb_bytes){}, 1024, test_deadline(), &sequence) ==
              -EBUSY &&
          sequence == 123 && gb_model_service_destroy(&s) == -EBUSY);
    ms_await(r, s, MS_READY);
    const struct gb_column_spec spec = {GB_BYTES_LITERAL("count"), {}, GB_VALUE_U64, false};
    uint32_t length;
    CHECK(gb_model_size(&spec, 1, 1, 0, &length) == 0);
    uint8_t *named = malloc(4 + 3 + length);
    CHECK(named);
    gb_put_u32(named, 3);
    memcpy(named + 4, "\xe2\x82\xac", 3);
    uint8_t *image = named + 7;
    struct gb_model *retained[2] = {};
    for (unsigned i = 0; i < 8; ++i) {
        struct gb_model_writer writer;
        struct gb_write_column field;
        CHECK(gb_model_write_begin(&writer, image, length, &spec, &field, 1, 1, 0, 17, 31) == 0 &&
              gb_model_write_id(&writer, 0, 91) == 0 &&
              gb_model_write_u64(&writer, 0, 0, 100 + i) == 0);
        gb_put_u32(named, 3);
        memcpy(named + 4, "\xe2\x82\xac", 3);
        if (!i) {
            int source_fd = memfd_create("gb-model-range", MFD_CLOEXEC | MFD_ALLOW_SEALING);
            CHECK(source_fd >= 0 && pwrite(source_fd, image, length, 3) == (ssize_t)length);
            for (unsigned test = 0; test < 4; ++test) {
                if (test == 1)
                    CHECK(
                        !fcntl(source_fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK));
                uint32_t start = test == 1 ? 4u : 3u;
                uint32_t size = test == 2 ? length - 1 : length;
                CHECK(!gb_model_service_submit_file(s, GB_BYTES_LITERAL("file"), source_fd, start,
                                                    size, 1u << 20, test_deadline(), &sequence));
                ms_await(r, s, MS_RESULT);
                struct gb_model_service_result got;
                CHECK(gb_model_service_next(s, &got) == 1 && got.sequence == sequence);
                if (test == 3) {
                    struct gb_model_value val;
                    CHECK(!got.status && gb_model_row_id(got.model, 0) == 91 &&
                          !gb_model_get(got.model, 0, 0, &val) && val.integer == 100);
                    gb_model_release(got.model);
                } else
                    CHECK(got.status == -EPROTO && !got.model);
            }
            for (size_t test = 0; test < sizeof(budgets) / sizeof(*budgets); ++test) {
                CHECK(!gb_model_service_submit_file(s, GB_BYTES_LITERAL("file"), source_fd, 3,
                                                    length, (size_t)budgets[test], test_deadline(),
                                                    &sequence));
                ms_await(r, s, MS_RESULT);
                struct gb_model_service_result got;
                struct gb_model_value val;
                CHECK(gb_model_service_next(s, &got) == 1 && got.sequence == sequence &&
                      !got.status && gb_model_row_id(got.model, 0) == 91 &&
                      !gb_model_get(got.model, 0, 0, &val) && val.integer == 100);
                gb_model_release(got.model);
            }
            CHECK(!close(source_fd));
        }
        int expected = 0;
        uint32_t offset = 0, bytes = 7 + length;
        size_t budget = (size_t)limits.artifact_bytes;
        if (i == 2) {
            named[4] = 0;
            expected = -EILSEQ;
            offset = 4;
        } else if (i == 3) {
            image[0] = 0;
            expected = -EPROTO;
            offset = 7;
        } else if (i == 4) {
            budget = 1;
            expected = -EMSGSIZE;
            offset = 11;
        } else if (i == 5) {
            bytes = 3;
            expected = -EPROTO;
        } else if (i == 6) {
            gb_put_u32(named, UINT32_MAX);
            expected = -EPROTO;
        }
        CHECK(gb_model_service_submit_image(s, (struct gb_bytes){image, length}, 0, test_deadline(),
                                            &sequence) == -EINVAL);
        CHECK(gb_model_service_submit_image(s, (struct gb_bytes){image, length},
                                            (size_t)limits.artifact_bytes + 1, test_deadline(),
                                            &sequence) == -EPERM);
        CHECK(gb_model_service_submit_image(s, (struct gb_bytes){image, length}, budget,
                                            test_now() - 1, &sequence) == -ETIMEDOUT);
        if (!i)
            CHECK(gb_model_service_submit_image(s, (struct gb_bytes){image, length}, budget,
                                                test_deadline(), &sequence) == 0);
        else
            CHECK(gb_model_service_submit(s, (struct gb_bytes){named, bytes}, budget,
                                          test_deadline(), &sequence) == 0);
        uint64_t rejected = 999;
        CHECK(gb_model_service_submit(s, (struct gb_bytes){named, bytes}, budget, test_deadline(),
                                      &rejected) == -EBUSY &&
              rejected == 999);
        ms_await(r, s, MS_RESULT);
        CHECK(gb_model_service_submit(s, (struct gb_bytes){named, bytes}, budget, test_deadline(),
                                      &rejected) == -EBUSY);
        if (i == 7) {
            CHECK(gb_model_service_stop(s, test_deadline()) == 0);
            ms_await(r, s, MS_CLOSED);
            CHECK(gb_model_service_destroy(&s) == -EBUSY);
        }
        struct gb_model_service_result result;
        CHECK(gb_model_service_next(s, &result) == 1);
        CHECK(result.sequence == sequence && result.status == expected &&
              result.error_offset == offset && (result.model != nullptr) == !expected);
        CHECK(gb_model_service_next(s, &result) == 0);
        if (!i || i == 7)
            retained[i != 0] = result.model;
        else
            gb_model_release(result.model);
    }
    memset(named, 0xff, length + 7);
    free(named);
    CHECK(gb_model_service_destroy(&s) == 0);
    for (unsigned i = 0; i < 2; ++i) {
        struct gb_model_value value;
        CHECK(gb_model_row_id(retained[i], 0) == 91 &&
              gb_model_get(retained[i], 0, 0, &value) == 0 && value.integer == 100 + 7 * i);
        gb_model_release(retained[i]);
    }
    CHECK(gb_model_service_start(&s, r, 12, exe, &limits, test_deadline()) == 0);
    ms_await(r, s, MS_READY);
    uint32_t large = 4 * 1024 * 1024;
    uint8_t *input = calloc(1, large);
    CHECK(input && gb_model_service_submit_image(s, (struct gb_bytes){input, large},
                                                 (size_t)limits.artifact_bytes, test_deadline(),
                                                 &sequence) == 0);
    CHECK(gb_model_service_stop(s, test_deadline()) == 0 && gb_model_service_destroy(&s) == -EBUSY);
    ms_await(r, s, MS_CLOSED);
    struct gb_model_service_result result;
    CHECK(gb_model_service_next(s, &result) == 1 && result.sequence == sequence &&
          result.status == -ECANCELED && !result.model && !result.error_offset);
    memset(input, 0xa5, large);
    free(input);
    CHECK(gb_model_service_destroy(&s) == 0);
    CHECK(gb_model_service_start(&s, r, 13, exe, &limits, test_deadline()) == 0);
    ms_stop(r, &s);
    CHECK(gb_model_service_start(&s, r, 14, exe, &limits, test_deadline()) == 0);
    ms_await(r, s, MS_READY);
    ms_stop(r, &s);
    {
        struct gb_model_service_group *grp = nullptr;
        struct gb_preparer_limits grp_limits = {8 * 1024 * 1024, 8 * 1024 * 1024, 12};
        struct gb_preparer_limits m1_limits = {1u << 20, 1u << 20, 12};
        struct gb_preparer_limits m2_limits = {2u << 20, 1u << 20, 12};
        CHECK(gb_model_service_group_create(&grp, r, 20, exe, &grp_limits, test_deadline()) == 0);
        struct gb_model_service *m1 = nullptr, *m2 = nullptr;
        CHECK(gb_model_service_start_grouped(&m1, grp, 21, &m1_limits, test_deadline()) == 0);
        CHECK(gb_model_service_start_grouped(&m2, grp, 22, &m2_limits, test_deadline()) == 0);
        CHECK(gb_model_service_start_grouped(&s, grp, 21, &m1_limits, test_deadline()) == -EEXIST);
        ms_await(r, m1, MS_READY);
        ms_await(r, m2, MS_READY);
        uint8_t img1[256], img2[256];
        struct gb_model_writer w1, w2;
        struct gb_write_column f1, f2;
        CHECK(gb_model_write_begin(&w1, img1, length, &spec, &f1, 1, 1, 0, 17, 31) == 0 &&
              gb_model_write_id(&w1, 0, 101) == 0 && gb_model_write_u64(&w1, 0, 0, 777) == 0);
        CHECK(gb_model_write_begin(&w2, img2, length, &spec, &f2, 1, 1, 0, 17, 31) == 0 &&
              gb_model_write_id(&w2, 0, 202) == 0 && gb_model_write_u64(&w2, 0, 0, 888) == 0);
        uint64_t seq1 = 0, seq2 = 0;
        CHECK(gb_model_service_submit_image(m1, (struct gb_bytes){img1, length}, (2u << 20),
                                            test_deadline(), &seq1) == -EPERM);
        /* Submit two members back-to-back, abort m1 mid-flight, and verify m2 still completes! */
        CHECK(gb_model_service_submit_image(m1, (struct gb_bytes){img1, length}, (1u << 20),
                                            test_deadline(), &seq1) == 0);
        CHECK(gb_model_service_submit_image(m2, (struct gb_bytes){img2, length}, (1u << 20),
                                            test_deadline(), &seq2) == 0);
        CHECK(gb_model_service_abort(m1, -ECANCELED) == 0);
        struct gb_model_service_result r1 = {}, r2 = {};
        CHECK(gb_model_service_next(m1, &r1) == 1 && r1.sequence == seq1 &&
              r1.status == -ECANCELED && !r1.model);
        CHECK(gb_model_service_destroy(&m1) == 0 && !m1);
        ms_await(r, m2, MS_RESULT);
        struct gb_model_value gv = {};
        CHECK(gb_model_service_next(m2, &r2) == 1 && r2.sequence == seq2 && !r2.status &&
              r2.model && gb_model_row_id(r2.model, 0) == 202 &&
              gb_model_get(r2.model, 0, 0, &gv) == 0 && gv.integer == 888);
        gb_model_release(r2.model);
        CHECK(gb_model_service_stop(m2, test_deadline()) == 0);
        CHECK(gb_model_service_destroy(&m2) == 0 && !m2);
        CHECK(gb_model_service_group_stop(grp, test_deadline()) == 0);
        uint64_t gend = test_deadline();
        for (;;) {
            bool gclosed = false;
            uint32_t gmembers = 0;
            CHECK(gb_model_service_group_progress(grp) == 0 &&
                  gb_model_service_group_status(grp, &gmembers, nullptr, &gclosed, nullptr) == 0 &&
                  gmembers == 0);
            if (gclosed)
                break;
            CHECK(test_now() < gend);
            struct gb_io_event gevents[16];
            size_t gcount = 0;
            CHECK(gb_reactor_poll(r, gevents, 16, gend, &gcount) == 0);
            for (size_t gi = 0; gi < gcount; ++gi)
                CHECK(gb_event_dispatch(&gevents[gi]) == 0);
        }
        CHECK(gb_model_service_group_destroy(&grp) == 0 && !grp);
    }
    CHECK(gb_reactor_destroy(&r) == 0 && open_descriptor_count() == before);
}

static uint8_t ms_reply[12];

static struct gb_model_service *ms_fresh(void)
{
    ms_head = ms_count = ms_aborts = ms_takes = 0;
    CHECK(ms_resource == -1);
    ms_adoption_error = 0;
    ms_start_error = 0;
    ms_partial_start = false;
    struct gb_preparer_limits limits = {1024, 1024, 12};
    struct gb_model_service *s = nullptr;
    CHECK(gb_model_service_start(&s, (void *)ms_notices, 7, "/trusted", &limits, test_deadline()) ==
              0 &&
          s != nullptr);
    ms_notices[ms_count++] = (struct gb_worker_notice){.kind = GB_WORKER_NOTICE_READY};
    CHECK(gb_model_service_progress(s) == 0);
    static const uint8_t dummy_payload[100] = {};
    uint64_t seq = 0;
    CHECK(gb_model_service_submit(s, (struct gb_bytes){dummy_payload, sizeof(dummy_payload)}, 1024,
                                  test_deadline(), &seq) == 0 &&
          seq == 9);
    ms_head = ms_count = 0;
    gb_put_u32(ms_reply, 8);
    gb_put_u32(ms_reply + 4, (uint32_t)-EILSEQ);
    gb_put_u32(ms_reply + 8, 4);
    return s;
}

static void ms_enqueue(enum gb_worker_notice_kind kind, int status)
{
    CHECK(ms_count < 8);
    ms_notices[ms_count++] = (struct gb_worker_notice){.kind = kind,
                                                       .status = status,
                                                       .sequence = 9,
                                                       .bytes = ms_reply,
                                                       .length = 12,
                                                       .records = 1};
}

static void ms_closed_failure(struct gb_model_service **handle, int expected)
{
    struct gb_model_service *s = *handle;
    struct gb_model_service_status st;
    struct gb_model_service_result result;
    CHECK(gb_model_service_status(s, &st) == 0 && st.busy && !st.result_pending && st.closing &&
          !st.closed && gb_model_service_next(s, &result) == 0);
    ms_enqueue(GB_WORKER_NOTICE_CLOSED, expected);
    CHECK(gb_model_service_progress(s) == 0 && gb_model_service_status(s, &st) == 0 && st.closed &&
          !st.busy && st.result_pending && gb_model_service_next(s, &result) == 1 &&
          result.status == expected && result.sequence == 9 && !result.model);
    CHECK(gb_model_service_destroy(handle) == 0 && !*handle);
}

static int ms_image_fd(void)
{
    struct gb_column_spec spec = {GB_BYTES_LITERAL("x"), {}, GB_VALUE_U64, false};
    uint8_t wire[128];
    struct gb_model_writer writer;
    struct gb_write_column column;
    uint32_t length;
    CHECK(gb_model_size(&spec, 1, 1, 0, &length) == 0);
    CHECK(gb_model_write_begin(&writer, wire, length, &spec, &column, 1, 1, 0, 1, 1) == 0 &&
          gb_model_write_u64(&writer, 0, 0, 42) == 0);
    struct gb_model_error error;
    int fd;
    CHECK(gb_model_prepare_file(&fd, wire, length, 1024, &error) == 0);
    gb_put_u32(ms_reply + 4, 0);
    gb_put_u32(ms_reply + 8, 0);
    return fd;
}

static void test_model_service_faults(void)
{
    ms_fault_active = true;
    for (unsigned mode = 0; mode < 10; ++mode) {
        struct gb_model_service *s = ms_fresh();
        ms_enqueue(GB_WORKER_NOTICE_RESULT, 0);
        struct gb_worker_notice *n = &ms_notices[0];
        switch (mode) {
        case 0:
            ++n->sequence;
            break;
        case 1:
            n->length = 11;
            break;
        case 2:
            n->records = 2;
            break;
        case 3:
            gb_put_u32(ms_reply, 7);
            break;
        case 4:
            gb_put_u32(ms_reply + 4, 1);
            break;
        case 5:
            gb_put_u32(ms_reply + 8, 101);
            break;
        case 6:
            n->has_resource = true;
            break;
        case 7:
            gb_put_u32(ms_reply + 4, 0);
            n->has_resource = true;
            break;
        case 8:
            gb_put_u32(ms_reply + 4, 0);
            break;
        case 9:
            n->status = -EIO;
            break;
        }
        CHECK(gb_model_service_progress(s) == 0 && ms_aborts == 1 && !ms_takes);
        ms_closed_failure(&s, -EPROTO);
    }
    for (unsigned mode = 0; mode < 4; ++mode) {
        struct gb_model_service *s = ms_fresh();
        ms_resource = ms_image_fd();
        int fd = ms_resource;
        ms_enqueue(GB_WORKER_NOTICE_RESULT, 0);
        ms_notices[0].has_resource = true;
        if (mode == 0)
            ms_adoption_error = -EPROTO;
        else if (mode == 1)
            ms_adoption_error = -ENOMEM;
        else if (mode == 2)
            ms_adoption_error = -EPERM;
        CHECK(gb_model_service_progress(s) == 0 && ms_takes == 1 && ms_resource == -1 &&
              fcntl(fd, F_GETFD) == -1 && errno == EBADF);
        if (mode == 0 || mode == 2) {
            ms_closed_failure(&s, mode == 0 ? -EPROTO : -EPERM);
            continue;
        }
        struct gb_model_service_status st;
        CHECK(gb_model_service_status(s, &st) == 0 && !st.busy && st.result_pending && !st.closing);
        if (mode == 3) {
            ms_enqueue(GB_WORKER_NOTICE_FAILED, -ECHILD);
            ms_enqueue(GB_WORKER_NOTICE_CLOSED, -ECHILD);
            CHECK(gb_model_service_progress(s) == 0 && gb_model_service_status(s, &st) == 0 &&
                  st.closed && st.result_pending);
        }
        struct gb_model_service_result result;
        CHECK(gb_model_service_next(s, &result) == 1 && result.status == (mode == 1 ? -ENOMEM : 0));
        if (mode == 3) {
            struct gb_model_value value;
            CHECK(gb_model_get(result.model, 0, 0, &value) == 0 && value.integer == 42);
            gb_model_release(result.model);
        } else {
            CHECK(!result.model);
            ms_enqueue(GB_WORKER_NOTICE_CLOSED, 0);
            CHECK(gb_model_service_progress(s) == 0);
        }
        CHECK(gb_model_service_destroy(&s) == 0);
    }
    struct gb_model_service *s = ms_fresh();
    ms_enqueue(GB_WORKER_NOTICE_FAILED, -ETIMEDOUT);
    CHECK(gb_model_service_progress(s) == 0 && ms_aborts == 1);
    ms_closed_failure(&s, -ETIMEDOUT);
    for (unsigned partial = 0; partial < 2; ++partial) {
        ms_head = ms_count = ms_aborts = ms_takes = 0;
        ms_start_error = -ENOMEM;
        ms_partial_start = partial;
        struct gb_preparer_limits limits = {1024, 1024, 12};
        struct gb_model_service *p;
        CHECK(gb_model_service_start(&p, (void *)ms_notices, 7, "/trusted", &limits,
                                     test_deadline()) == -ENOMEM &&
              !!p == !!partial);
        if (p) {
            CHECK(gb_model_service_destroy(&p) == -EBUSY);
            ms_enqueue(GB_WORKER_NOTICE_CLOSED, -ENOMEM);
            CHECK(gb_model_service_progress(p) == 0 && gb_model_service_destroy(&p) == 0 && !p);
        }
    }
    ms_fault_active = false;
}

/* ---- 5. Text bindings, fault injection, compiled programs & executor ----- */

static struct gb_model *bind_fixture_model(uint64_t integer, double real, bool present,
                                           struct gb_bytes text)
{
    const struct gb_column_spec schema[] = {{GB_BYTES_LITERAL("u"), {}, GB_VALUE_U64, false},
                                            {GB_BYTES_LITERAL("f"), {}, GB_VALUE_F64, true},
                                            {GB_BYTES_LITERAL("b"), {}, GB_VALUE_BOOL, false},
                                            {GB_BYTES_LITERAL("t"), {}, GB_VALUE_TEXT, false}};
    uint32_t size;
    CHECK(gb_model_size(schema, 4, 1, text.length, &size) == 0);
    uint8_t *bytes = malloc(size);
    CHECK(bytes);
    struct gb_write_column columns[4];
    struct gb_model_writer writer;
    CHECK(gb_model_write_begin(&writer, bytes, size, schema, columns, 4, 1, text.length, 1, 1) ==
          0);
    CHECK(gb_model_write_id(&writer, 0, 42) == 0);
    CHECK(gb_model_write_u64(&writer, 0, 0, integer) == 0);
    if (present)
        CHECK(gb_model_write_f64(&writer, 0, 1, real) == 0);
    CHECK(gb_model_write_bool(&writer, 0, 2, true) == 0);
    CHECK(gb_model_write_text(&writer, 0, 3, text) == 0);
    struct gb_model *result;
    struct gb_model_error error;
    CHECK(gb_model_prepare(&result, bytes, size, &error) == 0);
    free(bytes);
    return result;
}

static unsigned bind_turns;

static int bind_begin_one(struct gb_binding *b, struct gb_model *const *models, uint32_t count)
{
    CHECK(count == 1);
    struct gb_binding_source source = {.model = models[0]};
    return gb_binding_begin(b, &source, 1);
}

static int bind_finish(struct gb_binding *b)
{
    int result;
    bind_turns = 0;
    do {
        result = gb_binding_progress(b);
        CHECK(++bind_turns < 100000);
    } while (!result);
    CHECK(!gb_binding_busy(b));
    return result;
}

static void snapshot_equals(struct gb_text_snapshot *s, const char *expected)
{
    struct gb_bytes text = gb_text_snapshot_bytes(s);
    CHECK(text.length == strlen(expected) &&
          (!text.length || !memcmp(text.data, expected, text.length)));
}

static void bind_numeric(void)
{
    const struct gb_binding_cell cells[] = {
        {.source = 0, .row = 42, .column = GB_BYTES_LITERAL("u")},
        {.source = 0, .row = 42, .column = GB_BYTES_LITERAL("f")},
        {.source = 0, .row = 42, .column = GB_BYTES_LITERAL("b")},
        {.source = 0, .row = 42, .column = GB_BYTES_LITERAL("t")},
        {.source = 0, .row = 43, .column = GB_BYTES_LITERAL("t")},
        {.source = 0, .row = 42, .column = GB_BYTES_LITERAL("missing")}};
    struct gb_binding_part parts[] = {
        {.format = GB_BIND_VALUE, .cell = 0},
        {.format = GB_BIND_LITERAL, .text = GB_BYTES_LITERAL(" ")},
        {.format = GB_BIND_PERCENT, .cell = 1, .precision = 2, .text = GB_BYTES_LITERAL("?")},
        {.format = GB_BIND_LITERAL, .text = GB_BYTES_LITERAL(" ")},
        {.format = GB_BIND_IEC, .cell = 0, .precision = 2},
        {.format = GB_BIND_LITERAL, .text = GB_BYTES_LITERAL(" ")},
        {.format = GB_BIND_VALUE, .cell = 2},
        {.format = GB_BIND_LITERAL, .text = GB_BYTES_LITERAL(" ")},
        {.format = GB_BIND_VALUE, .cell = 3},
        {.format = GB_BIND_VALUE, .cell = 4, .text = GB_BYTES_LITERAL("R")},
        {.format = GB_BIND_VALUE, .cell = 5, .text = GB_BYTES_LITERAL("C")},
        {.format = GB_BIND_IEC, .cell = 1, .text = GB_BYTES_LITERAL("K")}};
    struct gb_binding *b;
    CHECK(gb_binding_create(&b, 1, cells, 6, parts, 12, 8192) == 0);
    struct gb_model *m = bind_fixture_model(UINT64_MAX, 1.25, true, GB_BYTES_LITERAL("𝛌"));
    CHECK(bind_begin_one(b, &m, 1) == 0);
    CHECK(bind_begin_one(b, &m, 1) == -EBUSY);
    gb_model_release(m);
    CHECK(bind_finish(b) == 2);
    struct gb_text_snapshot *first = gb_binding_snapshot(b);
    snapshot_equals(first, "18446744073709551615 125.00% 16.00 EiB true 𝛌RCK");
    CHECK(gb_text_snapshot_revision(first) == 1);
    m = bind_fixture_model(UINT64_MAX, 1.250001, true, GB_BYTES_LITERAL("𝛌"));
    CHECK(bind_begin_one(b, &m, 1) == 0);
    CHECK(bind_finish(b) == 1);
    struct gb_text_snapshot *same = gb_binding_snapshot(b);
    CHECK(same == first);
    gb_text_snapshot_release(same);
    gb_model_release(m);
    m = bind_fixture_model(1024, -0.125, true, GB_BYTES_LITERAL("ok"));
    CHECK(bind_begin_one(b, &m, 1) == 0 && bind_finish(b) == 2);
    struct gb_text_snapshot *second = gb_binding_snapshot(b);
    snapshot_equals(second, "1024 -12.50% 1.00 KiB true okRCK");
    snapshot_equals(first, "18446744073709551615 125.00% 16.00 EiB true 𝛌RCK");
    CHECK(gb_text_snapshot_revision(second) == 2);
    gb_model_release(m);
    m = bind_fixture_model(0, 0, false, GB_BYTES_LITERAL(""));
    CHECK(bind_begin_one(b, &m, 1) == 0 && bind_finish(b) == 2);
    same = gb_binding_snapshot(b);
    snapshot_equals(same, "0 ? 0.00 B true RCK");
    gb_text_snapshot_release(same);
    gb_model_release(m);
    m = nullptr;
    CHECK(bind_begin_one(b, &m, 1) == 0 && bind_finish(b) == 2);
    same = gb_binding_snapshot(b);
    snapshot_equals(same, " ?   RCK");
    gb_text_snapshot_release(same);
    gb_binding_destroy(&b);
    snapshot_equals(second, "1024 -12.50% 1.00 KiB true okRCK");
    gb_text_snapshot_release(first);
    gb_text_snapshot_release(second);
}

static void bind_precision(void)
{
    struct gb_binding_cell cell = {.row = 42, .column = GB_BYTES_LITERAL("f")};
    struct gb_binding_part part = {.format = GB_BIND_VALUE, .precision = 5000};
    struct gb_binding *b;
    CHECK(gb_binding_create(&b, 1, &cell, 1, &part, 1, 6000) == 0);
    struct gb_model *m = bind_fixture_model(0, 0.5, true, (struct gb_bytes){});
    CHECK(bind_begin_one(b, &m, 1) == 0 && bind_finish(b) == 2);
    struct gb_text_snapshot *s = gb_binding_snapshot(b);
    struct gb_bytes text = gb_text_snapshot_bytes(s);
    CHECK(text.length == 5002 && !memcmp(text.data, "0.5", 3));
    for (uint32_t i = 3; i < text.length; ++i)
        CHECK(text.data[i] == '0');
    gb_text_snapshot_release(s);
    gb_model_release(m);
    m = bind_fixture_model(0, DBL_TRUE_MIN, true, (struct gb_bytes){});
    CHECK(bind_begin_one(b, &m, 1) == 0 && bind_finish(b) == 2);
    s = gb_binding_snapshot(b);
    text = gb_text_snapshot_bytes(s);
    CHECK(text.length == 5002 && text.data[325] == '4' && text.data[1075] == '5');
    for (uint32_t i = 1076; i < text.length; ++i)
        CHECK(text.data[i] == '0');
    gb_text_snapshot_release(s);
    gb_model_release(m);
    gb_binding_destroy(&b);
    part.format = GB_BIND_PERCENT;
    part.precision = 1074;
    CHECK(gb_binding_create(&b, 1, &cell, 1, &part, 1, 6000) == 0);
    m = bind_fixture_model(0, DBL_MAX, true, (struct gb_bytes){});
    CHECK(bind_begin_one(b, &m, 1) == 0 && bind_finish(b) == 2);
    s = gb_binding_snapshot(b);
    text = gb_text_snapshot_bytes(s);
    CHECK(text.length == 1387 && text.data[311] == '.' && text.data[text.length - 1] == '%');
    gb_text_snapshot_release(s);
    gb_model_release(m);
    gb_binding_destroy(&b);
}

static void bind_large_and_failure(void)
{
    enum { SIZE = 200000 };
    uint8_t *bytes = malloc(SIZE);
    CHECK(bytes);
    memset(bytes, 'a', SIZE);
    struct gb_binding_cell cell = {.row = 42, .column = GB_BYTES_LITERAL("t")};
    struct gb_binding_part part = {.format = GB_BIND_VALUE};
    struct gb_binding *b;
    CHECK(gb_binding_create(&b, 1, &cell, 1, &part, 1, SIZE) == 0);
    struct gb_model *m = bind_fixture_model(0, 0, true, (struct gb_bytes){bytes, SIZE});
    CHECK(bind_begin_one(b, &m, 1) == 0 && bind_finish(b) == 2 && bind_turns > 1);
    struct gb_text_snapshot *s = gb_binding_snapshot(b);
    CHECK(bind_begin_one(b, &m, 1) == 0 && bind_finish(b) == 1 && bind_turns > 1);
    gb_model_release(m);
    bytes[SIZE - 1] = 'b';
    m = bind_fixture_model(0, 0, true, (struct gb_bytes){bytes, SIZE});
    CHECK(bind_begin_one(b, &m, 1) == 0 && bind_finish(b) == 2 && bind_turns > 1);
    CHECK(gb_text_snapshot_bytes(s).data[SIZE - 1] == 'a');
    gb_text_snapshot_release(s);
    gb_model_release(m);
    gb_binding_destroy(&b);
    CHECK(gb_binding_create(&b, 1, &cell, 1, &part, 1, 3) == 0);
    m = bind_fixture_model(0, 0, true, GB_BYTES_LITERAL("abc"));
    CHECK(bind_begin_one(b, &m, 1) == 0 && bind_finish(b) == 2);
    s = gb_binding_snapshot(b);
    gb_model_release(m);
    m = bind_fixture_model(0, 0, true, GB_BYTES_LITERAL("abcd"));
    CHECK(bind_begin_one(b, &m, 1) == 0 && bind_finish(b) == -EMSGSIZE);
    snapshot_equals(s, "abc");
    gb_model_release(m);
    m = bind_fixture_model(0, 0, true, GB_BYTES_LITERAL("x"));
    CHECK(bind_begin_one(b, &m, 1) == 0 && bind_finish(b) == 2);
    snapshot_equals(s, "abc");
    gb_text_snapshot_release(s);
    gb_model_release(m);
    gb_binding_destroy(&b);
    part = (struct gb_binding_part){.format = GB_BIND_LITERAL, .text = {(uint8_t *)"\xff", 1}};
    CHECK(gb_binding_create(&b, 0, nullptr, 0, &part, 1, 16) == -EINVAL && !b);
    free(bytes);
}

static void bind_health_and_capture(void)
{
    char literal[] = "live", stale[] = " (stale)";
    struct gb_binding_part parts[] = {
        {.format = GB_BIND_LITERAL, .text = {(uint8_t *)literal, 4}},
        {.format = GB_BIND_STALE, .source = 0, .text = {(uint8_t *)stale, 8}}};
    struct gb_binding *b;
    CHECK(gb_binding_create(&b, 1, nullptr, 0, parts, 2, 32) == 0);
    memset(literal, 'x', 4);
    memset(stale, 'x', 8);
    struct gb_binding_source source = {};
    CHECK(gb_binding_begin(b, &source, 1) == 0);
    source.stale = true;
    CHECK(bind_finish(b) == 2);
    struct gb_text_snapshot *s = gb_binding_snapshot(b);
    snapshot_equals(s, "live");
    CHECK(gb_binding_begin(b, &source, 1) == 0 && bind_finish(b) == 2);
    struct gb_text_snapshot *next = gb_binding_snapshot(b);
    snapshot_equals(next, "live (stale)");
    snapshot_equals(s, "live");
    gb_text_snapshot_release(next);
    source.stale = false;
    CHECK(gb_binding_begin(b, &source, 1) == 0 && bind_finish(b) == 2);
    next = gb_binding_snapshot(b);
    snapshot_equals(next, "live");
    gb_binding_destroy(&b);
    gb_text_snapshot_release(next);
    gb_text_snapshot_release(s);
    CHECK(gb_binding_create(&b, 0, nullptr, 0, nullptr, 0, 1) == 0);
    CHECK(gb_binding_begin(b, nullptr, 0) == 0 && bind_finish(b) == 2);
    CHECK(gb_binding_begin(b, nullptr, 0) == 0 && bind_finish(b) == 1);
    s = gb_binding_snapshot(b);
    CHECK(gb_text_snapshot_bytes(s).length == 0);
    gb_text_snapshot_release(s);
    gb_binding_destroy(&b);
}

static void test_bindings(void)
{
    bind_numeric();
    bind_precision();
    bind_large_and_failure();
    bind_health_and_capture();
}

static int bind_fault_finish(struct gb_binding *b)
{
    int result;
    unsigned turns = 0;
    do {
        result = gb_binding_progress(b);
        CHECK(++turns < 128);
    } while (!result);
    return result;
}

static void test_binding_faults(void)
{
    gb_binding_set_turn_budget_for_test(1, 1);
    mb_alloc_active = true;
    mb_track_allocs = false;
    mb_locale_fail = false;
    struct gb_binding_part parts[] = {
        {.format = GB_BIND_LITERAL, .text = GB_BYTES_LITERAL("prefix")},
        {.format = GB_BIND_STALE, .source = 0, .text = GB_BYTES_LITERAL(" suffix")}};
    struct gb_binding *b;
    for (size_t failed = 0; failed < 6; ++failed) {
        mb_fail_at = failed;
        mb_calls = 0;
        CHECK(gb_binding_create(&b, 1, nullptr, 0, parts, 2, 32) == -ENOMEM && !b);
    }
    mb_fail_at = SIZE_MAX;
    mb_locale_fail = true;
    CHECK(gb_binding_create(&b, 1, nullptr, 0, parts, 2, 32) == -ENOMEM && !b);
    mb_locale_fail = false;
    CHECK(gb_binding_create(&b, 1, nullptr, 0, parts, 2, 32) == 0);
    struct gb_binding_source source = {};
    mb_calls = 0;
    mb_fail_at = 0;
    CHECK(gb_binding_begin(b, &source, 1) == 0 && bind_fault_finish(b) == -ENOMEM &&
          !gb_binding_busy(b));
    CHECK(!gb_binding_snapshot(b));
    mb_fail_at = SIZE_MAX;
    CHECK(gb_binding_begin(b, &source, 1) == 0 && bind_fault_finish(b) == 2);
    struct gb_text_snapshot *s = gb_binding_snapshot(b);
    source.stale = true;
    mb_calls = 0;
    mb_fail_at = 0;
    CHECK(gb_binding_begin(b, &source, 1) == 0 && bind_fault_finish(b) == -ENOMEM &&
          !gb_binding_busy(b));
    snapshot_equals(s, "prefix");
    mb_fail_at = SIZE_MAX;
    CHECK(gb_binding_begin(b, &source, 1) == 0 && bind_fault_finish(b) == 2);
    struct gb_text_snapshot *next = gb_binding_snapshot(b);
    snapshot_equals(next, "prefix suffix");
    snapshot_equals(s, "prefix");
    *(uint64_t *)next = UINT64_MAX;
    source.stale = false;
    CHECK(gb_binding_begin(b, &source, 1) == 0 && bind_fault_finish(b) == -EOVERFLOW);
    struct gb_text_snapshot *cur = gb_binding_snapshot(b);
    CHECK(!gb_binding_busy(b) && cur == next);
    gb_text_snapshot_release(cur);
    CHECK(gb_binding_begin(b, &source, 1) == 0);
    CHECK(gb_binding_progress(b) == 0);
    gb_binding_destroy(&b);
    snapshot_equals(next, "prefix suffix");
    snapshot_equals(s, "prefix");
    gb_text_snapshot_release(s);
    gb_text_snapshot_release(next);

    const struct gb_binding_code_part code[] = {
        {.format = GB_BIND_LITERAL, .text_length = 6},
        {.format = GB_BIND_STALE, .text = 6, .text_length = 7}};
    const struct gb_binding_program program = {.parts = code,
                                               .strings = GB_BYTES_LITERAL("prefix suffix"),
                                               .source_count = 1,
                                               .part_count = 2};
    for (size_t failed = 0; failed < 3; ++failed) {
        mb_calls = 0;
        mb_fail_at = failed;
        CHECK(gb_binding_from_prepared(&b, &program, false, 0, 32) == -ENOMEM && !b);
    }
    mb_fail_at = SIZE_MAX;
    mb_locale_fail = true;
    CHECK(gb_binding_from_prepared(&b, &program, false, 0, 32) == -ENOMEM && !b);
    mb_locale_fail = false;
    mb_calls = 0;
    CHECK(gb_binding_from_prepared(&b, &program, false, 0, 32) == 0 && mb_calls == 3);
    source.stale = false;
    CHECK(gb_binding_begin(b, &source, 1) == 0 && bind_fault_finish(b) == 2);
    s = gb_binding_snapshot(b);
    source.stale = true;
    mb_calls = 0;
    mb_fail_at = 0;
    CHECK(gb_binding_begin(b, &source, 1) == 0 && bind_fault_finish(b) == -ENOMEM &&
          !gb_binding_busy(b));
    mb_fail_at = SIZE_MAX;
    CHECK(gb_binding_begin(b, &source, 1) == 0 && bind_fault_finish(b) == 2);
    next = gb_binding_snapshot(b);
    gb_binding_destroy(&b);
    snapshot_equals(s, "prefix");
    snapshot_equals(next, "prefix suffix");
    gb_text_snapshot_release(s);
    gb_text_snapshot_release(next);
    mb_alloc_active = false;
    gb_binding_set_turn_budget_for_test(0, 0);
}

static struct gb_declarations *cb_compile(const char *source)
{
    struct gb_schema_error error;
    int fd;
    int r = gb_declarations_prepare_file(
        &fd, (struct gb_bytes){(const uint8_t *)source, (uint32_t)strlen(source)}, 1 << 28, &error);
    CHECK(!r);
    struct gb_declarations *d;
    CHECK(gb_declarations_map_trusted(&d, fd, 1 << 28) == 0 && close(fd) == 0);
    return d;
}

static uint32_t cb_view(const struct gb_declarations *d, const char *name)
{
    for (uint32_t i = 0; i < gb_declarations_view_count(d); ++i) {
        const struct gb_decl_view *v = gb_declarations_view(d, i);
        struct gb_config_value source;
        CHECK(gb_config_get(gb_declarations_input(d), v->source, &source) == 0);
        if (source.key.length == strlen(name) && !memcmp(source.key.data, name, source.key.length))
            return v->root;
    }
    CHECK(false);
    return 0;
}

static void cb_invariants(const struct gb_declarations *d)
{
    for (uint32_t i = 0; i < gb_declarations_node_count(d); ++i) {
        const struct gb_decl_node *node = gb_declarations_node(d, i);
        if (node->kind != GB_VIEW_TEXT)
            continue;
        struct gb_decl_content_program p;
        if (!(node->flags & GB_NODE_CONTENT_PLAN)) {
            struct gb_bytes literal;
            CHECK(gb_declarations_content_program(d, i, &p) == -ENODATA &&
                  gb_declarations_text_literal(d, i, &literal) == 0);
            continue;
        }
        CHECK(gb_declarations_content_program(d, i, &p) == 0 && p.program.part_count);
        bool current = false, dynamic = false;
        for (uint32_t j = 0; j < p.program.source_count; ++j) {
            struct gb_config_value table;
            CHECK(p.sources[j].provider < gb_declarations_provider_count(d) &&
                  gb_config_get(gb_declarations_input(d), p.sources[j].table, &table) == 0 &&
                  table.kind == GB_CONFIG_STRING && gb_model_identifier(table.text));
        }
        for (uint32_t j = 0; j < p.program.cell_count; ++j) {
            const struct gb_binding_code_cell *c = &p.program.cells[j];
            CHECK(c->source < p.program.source_count && !(c->flags & ~GB_BIND_CURRENT_ROW) &&
                  c->column <= p.program.strings.length &&
                  c->column_length <= p.program.strings.length - c->column &&
                  gb_model_identifier(
                      (struct gb_bytes){p.program.strings.data + c->column, c->column_length}));
            current |= (c->flags & GB_BIND_CURRENT_ROW) != 0;
        }
        CHECK(current == p.program.requires_row);
        for (uint32_t j = 0; j < p.program.part_count; ++j) {
            const struct gb_binding_code_part *part = &p.program.parts[j];
            CHECK(part->format >= GB_BIND_LITERAL && part->format <= GB_BIND_STALE &&
                  part->text <= p.program.strings.length &&
                  part->text_length <= p.program.strings.length - part->text);
            if (part->format != GB_BIND_LITERAL) {
                dynamic = true;
                CHECK(part->operand < (part->format == GB_BIND_STALE ? p.program.source_count
                                                                     : p.program.cell_count));
            }
            struct gb_config_value origin;
            CHECK(gb_config_get(gb_declarations_input(d), p.origins[j].source, &origin) == 0 &&
                  (origin.kind == GB_CONFIG_ARRAY || origin.kind == GB_CONFIG_STRING) &&
                  p.origins[j].first <= p.origins[j].end &&
                  p.origins[j].end <= (origin.kind == GB_CONFIG_ARRAY ? origin.children.count
                                                                      : origin.text.length));
        }
        CHECK(dynamic);
    }
}

static struct gb_model *cb_model(uint64_t base)
{
    const struct gb_column_spec schema[] = {{GB_BYTES_LITERAL("ratio"), {}, GB_VALUE_F64, false},
                                            {GB_BYTES_LITERAL("bytes"), {}, GB_VALUE_U64, false},
                                            {GB_BYTES_LITERAL("名:称"), {}, GB_VALUE_TEXT, false}};
    uint32_t length;
    CHECK(gb_model_size(schema, 3, 2, 4, &length) == 0);
    uint8_t *wire = malloc(length);
    CHECK(wire);
    struct gb_write_column columns[3];
    struct gb_model_writer writer;
    CHECK(gb_model_write_begin(&writer, wire, length, schema, columns, 3, 2, 4, 1, 1) == 0);
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(gb_model_write_id(&writer, i, i ? UINT64_MAX : 7) == 0 &&
              gb_model_write_f64(&writer, i, 0, i ? 0.5 : 0.125) == 0 &&
              gb_model_write_u64(&writer, i, 1, base << i) == 0 &&
              gb_model_write_text(&writer, i, 2,
                                  i ? GB_BYTES_LITERAL("β") : GB_BYTES_LITERAL("α")) == 0);
    }
    struct gb_model *m;
    struct gb_model_error error;
    CHECK(gb_model_prepare(&m, wire, length, &error) == 0);
    free(wire);
    return m;
}

static void cb_equal_text(struct gb_bytes a, const char *expected)
{
    CHECK(a.length == strlen(expected) && (!a.length || !memcmp(a.data, expected, a.length)));
}

static struct gb_binding *cb_native(const struct gb_binding_program *p, uint64_t row,
                                    uint32_t quota)
{
    struct gb_binding_cell *cells = calloc(p->cell_count ? p->cell_count : 1, sizeof(*cells));
    struct gb_binding_part *parts = calloc(p->part_count ? p->part_count : 1, sizeof(*parts));
    CHECK(cells && parts);
    for (uint32_t i = 0; i < p->cell_count; ++i) {
        const struct gb_binding_code_cell *c = &p->cells[i];
        cells[i] =
            (struct gb_binding_cell){.row = c->flags & GB_BIND_CURRENT_ROW ? row : c->row,
                                     .source = c->source,
                                     .column = {p->strings.data + c->column, c->column_length}};
    }
    for (uint32_t i = 0; i < p->part_count; ++i) {
        const struct gb_binding_code_part *s = &p->parts[i];
        parts[i] = (struct gb_binding_part){
            .format = s->format,
            .cell = s->operand,
            .precision = s->precision,
            .text = s->text_length ? (struct gb_bytes){p->strings.data + s->text, s->text_length}
                                   : (struct gb_bytes){}};
    }
    struct gb_binding *b;
    CHECK(gb_binding_create(&b, p->source_count, cells, p->cell_count, parts, p->part_count,
                            quota) == 0);
    free(cells);
    free(parts);
    return b;
}

static void cb_evaluate(const struct gb_decl_content_program *p, uint64_t row, const char *expected,
                        struct gb_binding_source *sources)
{
    struct gb_binding *b, *control = cb_native(&p->program, row, 65536);
    CHECK(gb_binding_from_prepared(&b, &p->program, true, row, 65536) == 0);
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(gb_binding_begin(b, sources, p->program.source_count) == 0 &&
              gb_binding_begin(control, sources, p->program.source_count) == 0 &&
              bind_finish(b) == (i ? 1 : 2) && bind_finish(control) == (i ? 1 : 2));
        struct gb_text_snapshot *text = gb_binding_snapshot(b),
                                *other = gb_binding_snapshot(control);
        cb_equal_text(gb_text_snapshot_bytes(text), expected);
        cb_equal_text(gb_text_snapshot_bytes(other), expected);
        CHECK(gb_text_snapshot_revision(text) == 1 && gb_text_snapshot_revision(other) == 1);
        gb_text_snapshot_release(text);
        gb_text_snapshot_release(other);
    }
    struct gb_text_snapshot *held = gb_binding_snapshot(b);
    gb_binding_destroy(&b);
    gb_binding_destroy(&control);
    cb_equal_text(gb_text_snapshot_bytes(held), expected);
    gb_text_snapshot_release(held);
}

static void cb_values(void)
{
    struct gb_declarations *d = cb_compile(
        "schema 1\n"
        "provider p module=p.wasm\n"
        "provider q module=q.wasm\n"
        "view fixed type=text format=\"{{{ratio:.2%}}} {bytes:iec}/{bytes:.0f} {missing}\" { "
        "source provider=p table=rows row=\"18446744073709551615\" }\n"
        "view row type=text format=\"{ratio:.1%} {bytes:iec}\" { source provider=p table=rows "
        "row=current }\n"
        "view mixed type=text {\n"
        "    source provider=p table=rows row=7\n"
        "    parts {\n"
        "        - text=A\n"
        "        - text=B\n"
        "        - column=\"名:称\"\n"
        "        - text=\":\"\n"
        "        - column=bytes { source provider=q table=other row=\"18446744073709551615\" }\n"
        "        - text=\":\"\n"
        "        - column=ratio format=percent precision=1\n"
        "        - stale=\" stale\" { source provider=q table=other row=current }\n"
        "    }\n"
        "}\n"
        "view health type=text {\n"
        "    source provider=p table=rows row=current\n"
        "    parts { - stale=\" stale\" }\n"
        "}\n"
        "view literal type=text format=\"{{const}}\" { source provider=p table=rows row=current }\n"
        "view empty type=text {\n"
        "    source provider=p table=rows row=current\n"
        "    parts {\n"
        "        - text=a\n"
        "        - stale=\"\"\n"
        "        - text=b\n"
        "    }\n"
        "}\n"
        "view alias type=text {\n"
        "    source provider=p table=rows row=current\n"
        "    parts {\n"
        "        - column=ratio format=percent\n"
        "        - text=\"/\"\n"
        "        - column=ratio format=percent { source provider=p table=rows row=7 }\n"
        "    }\n"
        "}\n"
        "view precise type=text format=\"{ratio:.4294967295f}\" { source provider=p table=rows "
        "row=7 }\n"
        "output view=literal\n");
    cb_invariants(d);
    struct gb_binding_source sources[] = {{.model = cb_model(1024)},
                                          {.model = cb_model(4096), .stale = true}};
    struct gb_decl_content_program p;
    CHECK(gb_declarations_content_program(d, cb_view(d, "fixed"), &p) == 0 &&
          p.program.source_count == 1 && p.program.cell_count == 3 && !p.program.requires_row &&
          p.program.cells[0].row == UINT64_MAX);
    cb_evaluate(&p, 7, "{50.00%} 2.0 KiB/2048 —", sources);
    CHECK(gb_declarations_content_program(d, cb_view(d, "row"), &p) == 0 &&
          p.program.requires_row && p.program.cell_count == 2);
    struct gb_binding *rejected;
    CHECK(gb_binding_from_prepared(&rejected, &p.program, false, 0, 100) == -EINVAL && !rejected);
    cb_evaluate(&p, 7, "12.5% 1.0 KiB", sources);
    cb_evaluate(&p, UINT64_MAX, "50.0% 2.0 KiB", sources);
    CHECK(gb_declarations_content_program(d, cb_view(d, "alias"), &p) == 0 &&
          p.program.source_count == 1 && p.program.cell_count == 2 && p.program.requires_row);
    cb_evaluate(&p, 7, "12.5%/12.5%", sources);
    cb_evaluate(&p, UINT64_MAX, "50.0%/12.5%", sources);
    CHECK(gb_declarations_content_program(d, cb_view(d, "mixed"), &p) == 0 &&
          !p.program.requires_row && p.program.source_count == 2 && p.program.cell_count == 3 &&
          p.sources[0].provider == 0 && p.sources[1].provider == 1);
    CHECK(p.origins[0].first == 0 && p.origins[0].end == 2);
    cb_evaluate(&p, 0, "ABα:8192:12.5% stale", sources);
    CHECK(gb_declarations_content_program(d, cb_view(d, "health"), &p) == 0 &&
          !p.program.requires_row && !p.program.cell_count);
    struct gb_binding_source health = {.stale = true};
    cb_evaluate(&p, 0, " stale", &health);
    struct gb_bytes literal;
    CHECK(gb_declarations_text_literal(d, cb_view(d, "literal"), &literal) == 0);
    cb_equal_text(literal, "{const}");
    CHECK(gb_declarations_text_literal(d, cb_view(d, "empty"), &literal) == 0);
    cb_equal_text(literal, "ab");
    CHECK(gb_declarations_content_program(d, cb_view(d, "precise"), &p) == 0 &&
          p.program.parts[0].precision == UINT32_MAX);
    struct gb_binding *limited;
    CHECK(gb_binding_from_prepared(&limited, &p.program, false, 0, 100) == 0);
    struct gb_binding_source absent = {};
    CHECK(gb_binding_begin(limited, &absent, 1) == 0 && bind_finish(limited) == 2);
    struct gb_text_snapshot *held = gb_binding_snapshot(limited);
    CHECK(gb_binding_begin(limited, sources, 1) == 0 && bind_finish(limited) == -EMSGSIZE);
    struct gb_text_snapshot *unchanged = gb_binding_snapshot(limited);
    CHECK(held == unchanged);
    gb_text_snapshot_release(unchanged);
    gb_binding_destroy(&limited);
    for (unsigned i = 0; i < 2; ++i)
        gb_model_release(sources[i].model);
    gb_declarations_destroy(&d);
    cb_equal_text(gb_text_snapshot_bytes(held), "—");
    gb_text_snapshot_release(held);
}

static void cb_wide(void)
{
    char *source = nullptr;
    size_t length;
    FILE *f = open_memstream(&source, &length);
    CHECK(f);
    fputs("schema 1\n"
          "provider p module=p.wasm\n"
          "view main type=text { source provider=p table=c00000; parts {\n",
          f);
    for (unsigned i = 0; i < 20000; ++i)
        fprintf(f, "%s- column=c%05u\n", i ? "" : "", i % 10000);
    fputs("}}\n"
          "output view=main\n",
          f);
    CHECK(fclose(f) == 0);
    struct gb_declarations *d = cb_compile(source);
    free(source);
    cb_invariants(d);
    struct gb_decl_content_program p;
    CHECK(gb_declarations_content_program(d, cb_view(d, "main"), &p) == 0 &&
          p.program.source_count == 1 && p.program.cell_count == 10000 &&
          p.program.part_count == 20000 && p.program.strings.length == 60003);
    for (uint32_t i = 0; i < 20000; ++i)
        CHECK(p.program.parts[i].operand == i % 10000 && p.origins[i].first == i &&
              p.origins[i].end == i + 1);
    gb_declarations_destroy(&d);
}

static void cb_invalid(void)
{
    const char *formats[] = {
        "{", "}", "{}", "{ratio:unknown}", "{ratio:.f}", "{ratio:.4294967296f}", "{ratio:{bytes}}"};
    for (size_t i = 0; i < sizeof(formats) / sizeof(*formats); ++i) {
        char source[512];
        snprintf(source, sizeof(source),
                 "schema 1\n"
                 "provider p module=p.wasm\n"
                 "view a type=text format=\"%s\" { source provider=p table=t }\n"
                 "output view=a\n",
                 formats[i]);
        struct gb_schema_error error;
        int fd;
        CHECK(gb_declarations_prepare_file(
                  &fd, (struct gb_bytes){(const uint8_t *)source, (uint32_t)strlen(source)},
                  1 << 20, &error) < 0 &&
              fd == -1 && error.error && error.message[0] && error.start < error.end);
    }
}

static bool cb_reference_format(const char *format, char *out)
{
    size_t at = 0, n = 0;
    while (format[at]) {
        char c = format[at++];
        if (c == 'a') {
            out[n++] = c;
            continue;
        }
        if (format[at] == c) {
            out[n++] = c;
            ++at;
            continue;
        }
        if (c == '}')
            return false;
        size_t first = at;
        while (format[at] == 'a')
            ++at;
        if (at == first || format[at] != '}')
            return false;
        if (at - first == 1)
            out[n++] = '7';
        else {
            memcpy(out + n, "—", 3);
            n += 3;
        }
        ++at;
    }
    out[n] = 0;
    return true;
}

static void cb_exhaustive_formats(void)
{
    const struct gb_column_spec schema = {GB_BYTES_LITERAL("a"), {}, GB_VALUE_U64, false};
    uint8_t bytes[256];
    uint32_t length;
    struct gb_model_writer writer;
    struct gb_write_column column;
    CHECK(gb_model_size(&schema, 1, 1, 0, &length) == 0 && length <= sizeof(bytes) &&
          gb_model_write_begin(&writer, bytes, length, &schema, &column, 1, 1, 0, 1, 1) == 0 &&
          gb_model_write_u64(&writer, 0, 0, 7) == 0);
    struct gb_model_error model_error;
    struct gb_binding_source source = {};
    CHECK(gb_model_prepare(&source.model, bytes, length, &model_error) == 0);
    uint32_t count = 1;
    for (unsigned size = 0; size <= 6; ++size, count *= 3) {
        for (uint32_t pattern = 0; pattern < count; ++pattern) {
            char format[8] = {}, expected[32], input[512];
            uint32_t digits = pattern;
            for (unsigned i = 0; i < size; ++i, digits /= 3)
                format[i] = "a{}"[digits % 3];
            bool valid = cb_reference_format(format, expected);
            snprintf(input, sizeof(input),
                     "schema 1\n"
                     "provider p module=p.wasm\n"
                     "view a type=text format=\"%s\" { source provider=p table=t }\n"
                     "output view=a\n",
                     format);
            struct gb_schema_error error;
            int fd;
            int r = gb_declarations_prepare_file(
                &fd, (struct gb_bytes){(const uint8_t *)input, (uint32_t)strlen(input)}, 1 << 20,
                &error);
            CHECK(valid ? !r : r < 0 && fd == -1);
            if (!valid)
                continue;
            struct gb_declarations *d;
            CHECK(gb_declarations_map_trusted(&d, fd, 1 << 20) == 0 && close(fd) == 0);
            struct gb_bytes literal;
            struct gb_decl_content_program program;
            if (!gb_declarations_text_literal(d, cb_view(d, "a"), &literal))
                cb_equal_text(literal, expected);
            else {
                CHECK(gb_declarations_content_program(d, cb_view(d, "a"), &program) == 0);
                cb_evaluate(&program, 0, expected, &source);
            }
            gb_declarations_destroy(&d);
        }
    }
    gb_model_release(source.model);
}

static void test_compiled_bindings(void)
{
    cb_values();
    cb_wide();
    cb_invalid();
    cb_exhaustive_formats();
}

static void test_binding_executor(void)
{
    struct gb_column_spec schema = {GB_BYTES_LITERAL("value"), {}, GB_VALUE_U64, false};
    uint32_t size;
    CHECK(gb_model_size(&schema, 1, 2, 0, &size) == 0);
    uint8_t *wire = malloc(size);
    CHECK(wire);
    struct gb_write_column column;
    struct gb_model_writer writer;
    CHECK(gb_model_write_begin(&writer, wire, size, &schema, &column, 1, 2, 0, 1, 1) == 0 &&
          gb_model_write_id(&writer, 0, 7) == 0 && gb_model_write_id(&writer, 1, 99) == 0 &&
          gb_model_write_u64(&writer, 0, 0, 123) == 0 &&
          gb_model_write_u64(&writer, 1, 0, 456) == 0);
    struct gb_model *model;
    struct gb_model_error model_error;
    CHECK(gb_model_prepare(&model, wire, size, &model_error) == 0);
    free(wire);
    const struct gb_binding_code_cell cell = {
        .source = 0, .column_length = 5, .flags = GB_BIND_CURRENT_ROW};
    const struct gb_binding_code_part part = {.format = GB_BIND_VALUE};
    const struct gb_binding_program program = {.cells = &cell,
                                               .parts = &part,
                                               .strings = GB_BYTES_LITERAL("value"),
                                               .source_count = 1,
                                               .cell_count = 1,
                                               .part_count = 1,
                                               .requires_row = true};
    struct gb_binding *executor;
    struct gb_text_budget *budget;
    CHECK(gb_text_budget_create(&budget, 1 << 20) == 0 &&
          gb_binding_executor_create(&executor, 1 << 24, budget) == 0);
    struct gb_binding_source source = {.model = model, .current_row_known = true, .current_row = 0};
    CHECK(gb_binding_executor_begin(executor, &program, true, 7, &source, 1, nullptr) == 0 &&
          bind_finish(executor) == 2);
    struct gb_text_snapshot *a = gb_binding_snapshot(executor);
    CHECK(gb_text_snapshot_allocation(a) < 128);
    snapshot_equals(a, "123");
    source.current_row = 1;
    CHECK(gb_binding_executor_begin(executor, &program, true, 99, &source, 1, nullptr) == 0 &&
          bind_finish(executor) == 2);
    struct gb_text_snapshot *b = gb_binding_snapshot(executor);
    snapshot_equals(b, "456");
    CHECK(gb_binding_executor_begin(executor, &program, true, 7, &source, 1, a) == -EINVAL);
    struct gb_text_snapshot *unchanged = gb_binding_snapshot(executor);
    CHECK(unchanged == b);
    gb_text_snapshot_release(unchanged);
    source.current_row = 0;
    CHECK(gb_binding_executor_begin(executor, &program, true, 7, &source, 1, a) == 0 &&
          bind_finish(executor) == 1);
    unchanged = gb_binding_snapshot(executor);
    CHECK(unchanged == a);
    gb_text_snapshot_release(unchanged);
    source.model = nullptr;
    source.current_row_known = false;
    CHECK(gb_binding_executor_begin(executor, &program, true, 7, &source, 1, a) == 0 &&
          bind_finish(executor) == 2);
    struct gb_text_snapshot *empty = gb_binding_snapshot(executor);
    CHECK(!gb_text_snapshot_bytes(empty).length && gb_text_snapshot_allocation(empty) < 128);
    const uint32_t count = 200000;
    uint8_t *large = malloc(count);
    CHECK(large);
    memset(large, 'a', count);
    struct gb_binding_code_part literal = {.format = GB_BIND_LITERAL, .text_length = count};
    struct gb_binding_program large_program = {
        .parts = &literal, .part_count = 1, .strings = {large, count}};
    CHECK(gb_binding_executor_begin(executor, &large_program, false, 0, nullptr, 0, nullptr) == 0 &&
          bind_finish(executor) == 2);
    struct gb_text_snapshot *long_text = gb_binding_snapshot(executor);
    CHECK(gb_text_snapshot_bytes(long_text).length == count &&
          gb_text_snapshot_allocation(long_text) < count * 2);
    CHECK(gb_binding_executor_begin(executor, &large_program, false, 0, nullptr, 0, long_text) ==
              0 &&
          bind_finish(executor) == 1);
    uint8_t *replacement = malloc(count);
    CHECK(replacement);
    memcpy(replacement, large, count);
    replacement[count - 1] = 'b';
    large_program.strings.data = replacement;
    CHECK(gb_binding_executor_begin(executor, &large_program, false, 0, nullptr, 0, long_text) ==
              0 &&
          bind_finish(executor) == 2);
    struct gb_text_snapshot *changed = gb_binding_snapshot(executor);
    CHECK(gb_text_snapshot_bytes(changed).data[count - 1] == 'b' &&
          gb_text_snapshot_bytes(long_text).data[count - 1] == 'a');
    gb_binding_destroy(&executor);
    gb_model_release(model);
    snapshot_equals(a, "123");
    snapshot_equals(b, "456");
    gb_text_snapshot_release(a);
    gb_text_snapshot_release(b);
    gb_text_snapshot_release(empty);
    gb_text_snapshot_release(long_text);
    gb_text_snapshot_release(changed);
    free(large);
    free(replacement);
    CHECK(gb_text_budget_used(budget) < 128);
    gb_text_budget_release(budget);
    struct gb_text_budget *tiny;
    CHECK(gb_text_budget_create(&tiny, 64) == 0 &&
          gb_binding_executor_create(&executor, 4096, tiny) == 0);
    struct gb_binding_program blank = {0};
    CHECK(gb_binding_executor_begin(executor, &blank, false, 0, nullptr, 0, nullptr) == 0 &&
          bind_finish(executor) == 2);
    struct gb_text_snapshot *blank_text = gb_binding_snapshot(executor);
    CHECK(gb_text_budget_used(tiny) > 32 &&
          gb_binding_executor_begin(executor, &blank, false, 0, nullptr, 0, blank_text) == 0 &&
          bind_finish(executor) == 1);
    literal.text_length = 1;
    blank.parts = &literal;
    blank.part_count = 1;
    blank.strings = GB_BYTES_LITERAL("x");
    CHECK(gb_binding_executor_begin(executor, &blank, false, 0, nullptr, 0, blank_text) == 0 &&
          bind_finish(executor) == -ENOSPC);
    unchanged = gb_binding_snapshot(executor);
    CHECK(unchanged == blank_text);
    gb_text_snapshot_release(unchanged);
    gb_binding_executor_cancel(executor);
    gb_binding_destroy(&executor);
    gb_text_snapshot_release(blank_text);
    CHECK(gb_text_budget_used(tiny) < 32);
    gb_text_budget_release(tiny);
}

/* ---- 6. Prepared row ordinals & immutable-model row caching -------------- */

static struct gb_model *row_fixture(bool middle)
{
    const struct gb_column_spec schema[] = {{GB_BYTES_LITERAL("a"), {}, GB_VALUE_U64, false},
                                            {GB_BYTES_LITERAL("b"), {}, GB_VALUE_U64, false}};
    uint32_t length, count = middle ? 3 : 2;
    CHECK(gb_model_size(schema, 2, count, 0, &length) == 0);
    uint8_t *wire = malloc(length);
    CHECK(wire);
    struct gb_write_column columns[2];
    struct gb_model_writer writer;
    CHECK(gb_model_write_begin(&writer, wire, length, schema, columns, 2, count, 0, 1, 1) == 0);
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t id = !i ? 7 : i == count - 1 ? UINT64_MAX : 8;
        uint64_t a = !i ? 10 : i == count - 1 ? 30 : 50;
        CHECK(gb_model_write_id(&writer, i, id) == 0 && gb_model_write_u64(&writer, i, 0, a) == 0 &&
              gb_model_write_u64(&writer, i, 1, a + 10) == 0);
    }
    struct gb_model *model;
    struct gb_model_error error;
    CHECK(gb_model_prepare(&model, wire, length, &error) == 0);
    free_sized(wire, length);
    return model;
}

static void row_finish(struct gb_binding *b, const char *expected)
{
    int r = bind_finish(b);
    CHECK(r == 1 || r == 2);
    struct gb_text_snapshot *text = gb_binding_snapshot(b);
    snapshot_equals(text, expected);
    gb_text_snapshot_release(text);
}

static void test_binding_rows(void)
{
    mb_count_lookups = true;
    mb_lookups = 0;
    const struct gb_binding_code_cell cells[] = {
        {.column = 0, .column_length = 1, .flags = GB_BIND_CURRENT_ROW},
        {.column = 1, .column_length = 1, .flags = GB_BIND_CURRENT_ROW},
        {.row = 7, .column = 0, .column_length = 1}};
    const struct gb_binding_code_part parts[] = {{GB_BIND_VALUE, 0, 0, 2, 1},
                                                 {GB_BIND_LITERAL, 0, 0, 3, 1},
                                                 {GB_BIND_VALUE, 1, 0, 2, 1},
                                                 {GB_BIND_LITERAL, 0, 0, 3, 1},
                                                 {GB_BIND_VALUE, 2, 0, 2, 1}};
    const struct gb_binding_program program = {.cells = cells,
                                               .parts = parts,
                                               .strings = GB_BYTES_LITERAL("ab?/"),
                                               .source_count = 1,
                                               .cell_count = 3,
                                               .part_count = 5,
                                               .requires_row = true};
    struct gb_model *first = row_fixture(false), *second = row_fixture(true);
    struct gb_binding *b;
    CHECK(gb_binding_from_prepared(&b, &program, true, UINT64_MAX, 1024) == 0);
    struct gb_binding_source source = {.model = first};
    CHECK(gb_binding_begin(b, &source, 1) == 0);
    row_finish(b, "30/40/10");
    CHECK(mb_lookups == 2);
    mb_lookups = 0;
    CHECK(gb_binding_begin(b, &source, 1) == 0);
    row_finish(b, "30/40/10");
    CHECK(mb_lookups == 1);
    mb_lookups = 0;
    source.current_row_known = true;
    source.current_row = 1;
    CHECK(gb_binding_begin(b, &source, 1) == 0);
    row_finish(b, "30/40/10");
    CHECK(mb_lookups == 1);
    struct gb_text_snapshot *held = gb_binding_snapshot(b);
    source.current_row = 0;
    CHECK(gb_binding_begin(b, &source, 1) == -EINVAL && !gb_binding_busy(b));
    source.current_row = UINT32_MAX;
    CHECK(gb_binding_begin(b, &source, 1) == -EINVAL && !gb_binding_busy(b));
    source.model = nullptr;
    CHECK(gb_binding_begin(b, &source, 1) == -EINVAL && !gb_binding_busy(b));
    struct gb_text_snapshot *unchanged = gb_binding_snapshot(b);
    CHECK(unchanged == held && mb_lookups == 1);
    gb_text_snapshot_release(unchanged);
    gb_text_snapshot_release(held);
    gb_binding_destroy(&b);

    CHECK(gb_binding_from_prepared(&b, &program, true, 8, 1024) == 0);
    source = (struct gb_binding_source){.model = first};
    mb_lookups = 0;
    CHECK(gb_binding_begin(b, &source, 1) == 0);
    row_finish(b, "?/?/10");
    CHECK(mb_lookups == 2);
    mb_lookups = 0;
    CHECK(gb_binding_begin(b, &source, 1) == 0);
    row_finish(b, "?/?/10");
    CHECK(mb_lookups == 1);
    source.model = second;
    mb_lookups = 0;
    CHECK(gb_binding_begin(b, &source, 1) == 0);
    row_finish(b, "50/60/10");
    CHECK(mb_lookups == 2);
    source.current_row_known = true;
    source.current_row = 2;
    CHECK(gb_binding_begin(b, &source, 1) == -EINVAL);
    source.current_row = 1;
    mb_lookups = 0;
    CHECK(gb_binding_begin(b, &source, 1) == 0);
    row_finish(b, "50/60/10");
    CHECK(mb_lookups == 1);
    gb_binding_destroy(&b);
    gb_model_release(first);
    gb_model_release(second);
    mb_count_lookups = false;
}

/* ---- 7. Action argument binding, typed oracle & allocation accounting ---- */

static const char ab_configuration[] = "schema 1\n"
                                       "provider p module=bundle:mpd.wasm\n"
                                       "view main type=repeat {\n"
                                       "    source provider=p table=t\n"
                                       "    text test {\n"
                                       "        actions {\n"
                                       "            click provider=p action=probe {\n"
                                       "                source provider=p table=t row=current\n"
                                       "                args {\n"
                                       "                    a @cell=number\n"
                                       "                    b @cell=label\n"
                                       "                    c @cell=label\n"
                                       "                    d {\n"
                                       "                        - -7\n"
                                       "                        - @event=seat\n"
                                       "                        - { @literal @cell=raw }\n"
                                       "                    }\n"
                                       "                    e @event=x\n"
                                       "                    f @cell=ratio\n"
                                       "                    g @cell=enabled\n"
                                       "                }\n"
                                       "            }\n"
                                       "        }\n"
                                       "    }\n"
                                       "}\n"
                                       "output view=main\n";

static struct gb_declarations *ab_compile_source(struct gb_bytes source)
{
    struct gb_declarations *d = nullptr;
    struct gb_schema_error error;
    int fd = -1;
    int r = gb_declarations_prepare_file(&fd, source, 1 << 24, &error);
    CHECK(!r && gb_declarations_map_trusted(&d, fd, 1 << 24) == 0 && close(fd) == 0);
    return d;
}

static struct gb_declarations *ab_compile(void)
{
    return ab_compile_source(GB_BYTES_LITERAL(ab_configuration));
}

static uint32_t ab_action(const struct gb_declarations *d)
{
    return gb_declarations_action_group(d, gb_declarations_node(d, 1)->actions)->first;
}

static struct gb_model *ab_model(struct gb_bytes text, bool present)
{
    const struct gb_column_spec schema[] = {
        {GB_BYTES_LITERAL("number"), {}, GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("label"), {}, GB_VALUE_TEXT, true},
        {GB_BYTES_LITERAL("ratio"), {}, GB_VALUE_F64, false},
        {GB_BYTES_LITERAL("enabled"), {}, GB_VALUE_BOOL, false}};
    uint32_t size;
    uint32_t text_bytes = present ? text.length + 5 : 5;
    CHECK(gb_model_size(schema, 4, 2, text_bytes, &size) == 0);
    uint8_t *bytes = malloc(size);
    CHECK(bytes);
    struct gb_write_column columns[4];
    struct gb_model_writer w;
    CHECK(gb_model_write_begin(&w, bytes, size, schema, columns, 4, 2, text_bytes, 1, 1) == 0);
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(gb_model_write_id(&w, i, i ? UINT64_MAX : 7) == 0 &&
              gb_model_write_u64(&w, i, 0, i ? UINT64_MAX : 7) == 0 &&
              gb_model_write_f64(&w, i, 2, 0.125) == 0 && gb_model_write_bool(&w, i, 3, true) == 0);
        if (!i || present)
            CHECK(gb_model_write_text(&w, i, 1, i ? text : GB_BYTES_LITERAL("seven")) == 0);
    }
    struct gb_model *out = nullptr;
    struct gb_model_error error;
    CHECK(gb_model_prepare(&out, bytes, size, &error) == 0);
    free(bytes);
    return out;
}

static struct gb_action_events ab_events(void)
{
    struct gb_action_events out = {};
    out.values[GB_EVENT_SEAT] = (struct gb_action_event_value){UINT64_MAX, GB_CONFIG_U64, true};
    double x = -0.50390625;
    out.values[GB_EVENT_X].kind = GB_CONFIG_F64;
    out.values[GB_EVENT_X].present = true;
    memcpy(&out.values[GB_EVENT_X].bits, &x, sizeof(x));
    return out;
}

static int ab_finish(struct gb_action_builder *b)
{
    int r;
    unsigned turns = 0;
    do {
        r = gb_action_builder_progress(b, 1, 7);
        CHECK(++turns < 1000000);
        if (!r) {
            struct gb_action_image *none = nullptr;
            CHECK(!gb_action_builder_take(b, &none) && !none);
        }
    } while (!r);
    return r;
}

static uint8_t *ab_oracle(const struct gb_declarations *d, struct gb_bytes label, uint32_t *length)
{
    struct gb_config_value nodes[12] = {
        {.kind = GB_CONFIG_TABLE, .children = {1, 7}},
        {.key = GB_BYTES_LITERAL("a"), .kind = GB_CONFIG_U64, .bits = UINT64_MAX},
        {.key = GB_BYTES_LITERAL("b"), .kind = GB_CONFIG_STRING, .text = label},
        {.key = GB_BYTES_LITERAL("c"), .kind = GB_CONFIG_STRING, .text = label},
        {.key = GB_BYTES_LITERAL("d"), .kind = GB_CONFIG_ARRAY, .children = {8, 3}},
        {.key = GB_BYTES_LITERAL("e"), .kind = GB_CONFIG_F64},
        {.key = GB_BYTES_LITERAL("f"), .kind = GB_CONFIG_F64},
        {.key = GB_BYTES_LITERAL("g"), .kind = GB_CONFIG_BOOL, .bits = 1},
        {.kind = GB_CONFIG_I64},
        {.kind = GB_CONFIG_U64, .bits = UINT64_MAX},
        {.kind = GB_CONFIG_TABLE, .children = {11, 1}},
        {.key = GB_BYTES_LITERAL("@cell"),
         .kind = GB_CONFIG_STRING,
         .text = GB_BYTES_LITERAL("raw")}};
    double x = -0.50390625, ratio = 0.125;
    int64_t negative = -7;
    memcpy(&nodes[5].bits, &x, 8);
    memcpy(&nodes[6].bits, &ratio, 8);
    memcpy(&nodes[8].bits, &negative, 8);
    struct gb_decl_action_program p;
    CHECK(gb_declarations_action_program(d, ab_action(d), &p) == 0 && p.count == 12 &&
          p.bindings.cell_count == 4);
    for (unsigned i = 0; i < 12; ++i) {
        struct gb_config_value origin;
        CHECK(gb_config_get(gb_declarations_input(d), gb_argument_source(&p.nodes[i]), &origin) ==
              0);
        nodes[i].start = origin.start;
        nodes[i].end = origin.end;
    }
    uint8_t *bytes = malloc(1 << 20);
    CHECK(bytes);
    gb_put_u32(bytes, 5);
    memcpy(bytes + 4, "probe", 5);
    uint32_t payload;
    CHECK(gb_config_encode(bytes + 9, (1 << 20) - 9, nodes, 12,
                           gb_declarations_input(d)->origin_limit, &payload, nullptr) == 0);
    *length = 9 + payload;
    return bytes;
}

static void ab_lifetime_and_types(struct gb_bytes label)
{
    struct gb_declarations *d = ab_compile();
    struct gb_model *m = ab_model(label, true);
    uint32_t length;
    uint8_t *expected = ab_oracle(d, label, &length);
    struct gb_action_builder *b = nullptr;
    CHECK(gb_action_builder_create(&b, 1 << 20) == 0);
    struct gb_binding_source input = {.model = m, .current_row_known = true, .current_row = 1};
    struct gb_action_events event = ab_events();
    CHECK(gb_action_builder_begin(b, d, ab_action(d), &input, 1, true, UINT64_MAX, &event,
                                  length) == 0);
    CHECK(gb_action_builder_begin(b, d, ab_action(d), &input, 1, true, UINT64_MAX, &event,
                                  length) == -EBUSY);
    gb_declarations_destroy(&d);
    gb_model_release(m);
    input = (struct gb_binding_source){};
    event = (struct gb_action_events){};
    CHECK(ab_finish(b) == 1);
    struct gb_action_image *image = nullptr;
    CHECK(gb_action_builder_take(b, &image) == 1 && image && !gb_action_builder_busy(b));
    const struct gb_action *view = gb_action_image_view(image);
    struct gb_action decoded;
    CHECK(view && view->image.length == length && !memcmp(view->image.data, expected, length) &&
          gb_action_open(&decoded, view->image) == 0 &&
          decoded.arguments.count == view->arguments.count &&
          decoded.arguments.keys == view->arguments.keys &&
          decoded.arguments.text == view->arguments.text);
    gb_action_image_acquire(image);
    gb_action_builder_destroy(&b);
    CHECK(!memcmp(view->image.data, expected, length));
    gb_action_image_release(image);
    CHECK(!memcmp(view->image.data, expected, length));
    gb_action_image_release(image);
    free(expected);
}

static void ab_failures(struct gb_bytes label)
{
    struct gb_declarations *d = ab_compile();
    struct gb_model *m = ab_model(label, true), *nullable = ab_model(label, false);
    uint32_t length;
    uint8_t *expected = ab_oracle(d, label, &length);
    struct gb_action_builder *b = nullptr;
    CHECK(gb_action_builder_create(&b, 1 << 20) == 0);
    for (unsigned scenario = 0; scenario < 6; ++scenario) {
        struct gb_binding_source input = {.model = m, .current_row_known = true, .current_row = 1};
        struct gb_action_events event = ab_events();
        uint32_t limit = length;
        int error = -ENODATA;
        if (scenario == 0)
            input.model = nullptr;
        if (scenario == 1) {
            input.stale = true;
            error = -ESTALE;
        }
        if (scenario == 2) {
            input.current_row = 0;
            error = -ESTALE;
        }
        if (scenario == 3)
            event.values[GB_EVENT_X].present = false;
        if (scenario == 4)
            input.model = nullable;
        if (scenario == 5) {
            --limit;
            error = -EMSGSIZE;
        }
        CHECK(gb_action_builder_begin(b, d, ab_action(d), &input, 1, true, UINT64_MAX, &event,
                                      limit) == 0);
        CHECK(ab_finish(b) == error && !gb_action_builder_busy(b));
        struct gb_action_build_error detail = gb_action_builder_error(b);
        CHECK(detail.error == error && detail.argument < 12 && detail.end > detail.start);
        struct gb_action_image *none = nullptr;
        CHECK(gb_action_builder_take(b, &none) == 0 && !none);
        input = (struct gb_binding_source){.model = m};
        event = ab_events();
        CHECK(gb_action_builder_begin(b, d, ab_action(d), &input, 1, true, UINT64_MAX, &event,
                                      length) == 0 &&
              ab_finish(b) == 1 && gb_action_builder_take(b, &none) == 1);
        CHECK(!memcmp(gb_action_image_view(none)->image.data, expected, length));
        gb_action_image_release(none);
    }
    struct gb_binding_source input = {.model = m};
    struct gb_action_events event = ab_events();
    for (unsigned stop = 0; stop < 80; ++stop) {
        CHECK(gb_action_builder_begin(b, d, ab_action(d), &input, 1, true, UINT64_MAX, &event,
                                      length) == 0);
        for (unsigned i = 0; i < stop; ++i)
            CHECK(gb_action_builder_progress(b, 1, 1) >= 0);
        gb_action_builder_cancel(b);
        CHECK(!gb_action_builder_busy(b));
    }
    gb_action_builder_destroy(&b);
    gb_model_release(m);
    gb_model_release(nullable);
    gb_declarations_destroy(&d);
    free(expected);
}

static void ab_allocation_faults(void)
{
    struct gb_declarations *d = ab_compile();
    struct gb_model *m = ab_model(GB_BYTES_LITERAL("retained"), true);
    struct gb_binding_source input = {.model = m};
    struct gb_action_events event = ab_events();
    uint32_t length;
    uint8_t *expected = ab_oracle(d, GB_BYTES_LITERAL("retained"), &length);
    mb_alloc_active = true;
    mb_track_allocs = true;
    mb_live = mb_retained = 0;
    size_t total = 0;
    for (size_t attempt = 0; attempt <= total; ++attempt) {
        CHECK(!mb_live && !mb_retained);
        mb_calls = 0;
        mb_fail_at = attempt ? attempt - 1 : SIZE_MAX;
        struct gb_action_builder *b = nullptr;
        struct gb_action_image *first = nullptr, *next = nullptr;
        int r = gb_action_builder_create(&b, 1 << 20);
        for (unsigned generation = 0; !r && generation < 2; ++generation) {
            r = gb_action_builder_begin(b, d, ab_action(d), &input, 1, true, UINT64_MAX, &event,
                                        length);
            if (!r) {
                r = ab_finish(b);
                if (r == 1) {
                    CHECK(gb_action_builder_take(b, generation ? &next : &first) == 1);
                    r = 0;
                }
            }
        }
        if (!attempt) {
            CHECK(!r);
            total = mb_calls;
            CHECK(total == 5);
        } else {
            CHECK(r == -ENOMEM);
            mb_fail_at = SIZE_MAX;
            if (b) {
                CHECK(!gb_action_builder_busy(b) &&
                      !gb_action_builder_begin(b, d, ab_action(d), &input, 1, true, UINT64_MAX,
                                               &event, length) &&
                      ab_finish(b) == 1 && gb_action_builder_take(b, &next) == 1);
            }
        }
        if (b)
            CHECK(gb_action_builder_allocation(b) == mb_retained);
        gb_action_builder_destroy(&b);
        struct gb_action_image *held[] = {first, next};
        for (unsigned i = 0; i < 2; ++i)
            if (held[i]) {
                const struct gb_action *view = gb_action_image_view(held[i]);
                CHECK(view->image.length == length && !memcmp(view->image.data, expected, length));
                gb_action_image_release(held[i]);
            }
        CHECK(!mb_live && !mb_retained);
    }
    mb_fail_at = SIZE_MAX;
    mb_track_allocs = false;
    mb_alloc_active = false;
    free(expected);
    gb_model_release(m);
    gb_declarations_destroy(&d);
}

static void ab_keyboard_text(void)
{
    struct gb_declarations *d =
        ab_compile_source(GB_BYTES_LITERAL("schema 1\n"
                                           "provider p module=x.wasm\n"
                                           "view main type=text text=key {\n"
                                           "    actions {\n"
                                           "        key provider=p action=key {\n"
                                           "            args {\n"
                                           "                a @event=text\n"
                                           "                b @event=text\n"
                                           "            }\n"
                                           "        }\n"
                                           "    }\n"
                                           "}\n"
                                           "output view=main\n"));
    uint32_t id = gb_declarations_action_group(d, gb_declarations_node(d, 0)->actions)->first;
    struct gb_action_builder *b = nullptr;
    CHECK(!gb_action_builder_create(&b, 1u << 19));
    struct gb_action_events e = {};
    e.values[GB_EVENT_TEXT] = (struct gb_action_event_value){0, GB_CONFIG_STRING, true};
    uint8_t text[8192];
    for (size_t i = 0; i < sizeof(text); i += 4)
        memcpy(text + i, "🌙", 4);
    e.text = (struct gb_bytes){text, sizeof(text)};
    CHECK(gb_action_builder_begin(b, d, id, nullptr, 0, false, 0, &e, 1024) == -EMSGSIZE);
    text[0] = 0xff;
    CHECK(gb_action_builder_begin(b, d, id, nullptr, 0, false, 0, &e, 1u << 18) == -EILSEQ);
    memcpy(text, "🌙", 4);
    CHECK(!gb_action_builder_begin(b, d, id, nullptr, 0, false, 0, &e, 1u << 18));
    memset(text, 0, sizeof(text));
    CHECK(ab_finish(b) == 1);
    struct gb_action_image *image = nullptr;
    CHECK(gb_action_builder_take(b, &image) == 1);
    for (uint32_t i = 1; i <= 2; ++i) {
        struct gb_config_value v;
        CHECK(!gb_config_get(&gb_action_image_view(image)->arguments, i, &v) &&
              v.kind == GB_CONFIG_STRING && v.text.length == sizeof(text));
        for (uint32_t at = 0; at < v.text.length; at += 4)
            CHECK(!memcmp(v.text.data + at, "🌙", 4));
    }
    gb_action_image_release(image);
    e.text = (struct gb_bytes){};
    CHECK(!gb_action_builder_begin(b, d, id, nullptr, 0, false, 0, &e, 1024) && ab_finish(b) == 1);
    CHECK(gb_action_builder_take(b, &image) == 1);
    gb_action_image_release(image);
    gb_action_builder_destroy(&b);
    gb_declarations_destroy(&d);
}

static void ab_row_identities(void)
{
    struct gb_declarations *d = ab_compile_source(
        GB_BYTES_LITERAL("schema 1\n"
                         "provider t module=bundle:tray.wasm\n"
                         "view main type=repeat {\n"
                         "    source provider=t table=items\n"
                         "    text item {\n"
                         "        actions {\n"
                         "            click provider=t action=do {\n"
                         "                source provider=t table=items row=current\n"
                         "                args {\n"
                         "                    a @row_id=#true\n"
                         "                    b @row_id=#true\n"
                         "                    c { @row_id provider=t table=items row=7 }\n"
                         "                }\n"
                         "            }\n"
                         "        }\n"
                         "    }\n"
                         "}\n"
                         "output view=main\n"));
    struct gb_decl_action_program program;
    CHECK(!gb_declarations_action_program(d, ab_action(d), &program) &&
          program.bindings.source_count == 1 && program.bindings.cell_count == 2 &&
          program.bindings.requires_row);
    struct gb_model *m = ab_model(GB_BYTES_LITERAL("label"), true);
    struct gb_action_builder *b = nullptr;
    CHECK(!gb_action_builder_create(&b, 1 << 18));
    for (unsigned i = 0; i < 6; ++i) {
        struct gb_binding_source src = {.model = i == 5 ? nullptr : m,
                                        .stale = i == 3,
                                        .current_row_known = i == 1 || i == 2,
                                        .current_row = i == 1 ? 1 : 0};
        CHECK(!gb_action_builder_begin(b, d, ab_action(d), &src, 1, true, i == 4 ? 8 : UINT64_MAX,
                                       nullptr, 4096));
        int result = ab_finish(b);
        if (i < 2) {
            struct gb_action_image *image = nullptr;
            CHECK(result == 1 && gb_action_builder_take(b, &image) == 1);
            const struct gb_config *args = &gb_action_image_view(image)->arguments;
            for (uint32_t j = 1; j <= 3; ++j) {
                struct gb_config_value v;
                CHECK(!gb_config_get(args, j, &v) && v.kind == GB_CONFIG_U64 &&
                      v.bits == (j == 3 ? 7 : UINT64_MAX));
            }
            gb_action_image_release(image);
        } else
            CHECK(result == (i == 5 ? -ENODATA : i == 4 ? -ENOENT : -ESTALE));
    }
    gb_action_builder_destroy(&b);
    gb_model_release(m);
    gb_declarations_destroy(&d);
}

static void test_action_bindings(void)
{
    ab_row_identities();
    static uint8_t label[32768];
    for (size_t i = 0; i < sizeof(label); i += 2) {
        label[i] = 0xce;
        label[i + 1] = 0xb1;
    }
    ab_lifetime_and_types((struct gb_bytes){label, sizeof(label)});
    ab_failures(GB_BYTES_LITERAL("αβ"));
    ab_allocation_faults();
    ab_keyboard_text();
    CHECK(!mb_live && !mb_retained);
}

static void test_presentation_order_and_dense_rows(void)
{
    const struct gb_column_spec value = {GB_BYTES_LITERAL("v"), {}, GB_VALUE_U64, false};
    uint32_t prefix, size;
    CHECK(!gb_model_size(&value, 1, 3, 0, &prefix) && !gb_model_indexed_size(prefix, 3, &size));
    uint8_t bytes[512];
    CHECK(size <= sizeof(bytes));
    struct gb_write_column fields[3];
    struct gb_model_writer w;
    CHECK(!gb_model_write_begin(&w, bytes, prefix, &value, fields, 1, 3, 0, 1, 9));
    const uint64_t ids[] = {UINT64_MAX, 0, 37};
    uint8_t *index = gb_model_write_rank_plane(bytes, prefix);
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK(!gb_model_write_id(&w, i, ids[i]) && !gb_model_write_u64(&w, i, 0, i));
        gb_put_u32(index + 4 * i, (i + 1) % 3);
    }
    struct gb_model *m = nullptr;
    struct gb_model_error err;
    for (unsigned mapped = 0; mapped < 2; ++mapped) {
        if (mapped) {
            int fd = -1;
            CHECK(!gb_model_prepare_file(&fd, bytes, size, SIZE_MAX, &err) &&
                  !gb_model_map_trusted(&m, fd, SIZE_MAX, &err) && !close(fd));
        } else
            CHECK(!gb_model_prepare(&m, bytes, size, &err));
        struct gb_model_row_changes changes;
        gb_model_changes_begin(&changes, nullptr, m);
        for (uint32_t i = 0; i < 3; ++i) {
            uint32_t pos;
            struct gb_model_row_change change;
            CHECK(gb_model_row_id(m, i) == ids[i] && !gb_model_find_row(m, ids[i], &pos) &&
                  pos == i);
            CHECK(gb_model_changes_next(&changes, &change) && change.id == ids[(i + 1) % 3] &&
                  change.row == (i + 1) % 3);
        }
        gb_model_changes_end(&changes);
        gb_model_release(m);
        m = nullptr;
    }
    gb_put_u32(index + 8, 2);
    CHECK(gb_model_prepare(&m, bytes, size, &err) == -EPROTO);
    gb_put_u32(index + 8, 3);
    CHECK(gb_model_prepare(&m, bytes, size, &err) == -EPROTO);
    const struct gb_column_spec dense[] = {
        {GB_BYTES_LITERAL("a"), {}, GB_WIRE_U16, false},
        {GB_BYTES_LITERAL("b"), {}, GB_WIRE_U32, true},
        {GB_BYTES_LITERAL("c"), {}, GB_WIRE_FIXED_TEXT(7), true},
    };
    CHECK(!gb_model_dense_size(dense, 3, 2, 0, &size) && size < sizeof(bytes));
    CHECK(!gb_model_write_begin_dense(&w, bytes, size, dense, fields, 3, 2, 0, 4, 5));
    CHECK(!gb_model_write_id(&w, 1, 1) && gb_model_write_id(&w, 1, 2) == -EINVAL);
    CHECK(!gb_model_write_u64(&w, 1, 0, UINT16_MAX) && !gb_model_write_u64(&w, 1, 1, UINT32_MAX));
    CHECK(gb_model_write_u64(&w, 1, 0, UINT16_MAX + 1u) == -ERANGE &&
          gb_model_write_u64(&w, 1, 1, (uint64_t)UINT32_MAX + 1) == -ERANGE &&
          gb_model_write_text(&w, 1, 2, GB_BYTES_LITERAL("short")) == -EINVAL);
    CHECK(!gb_model_write_text(&w, 1, 2, GB_BYTES_LITERAL("#0a67bc")));
    int fd = -1;
    CHECK(!gb_model_prepare_file(&fd, bytes, size, SIZE_MAX, &err) &&
          !gb_model_map_trusted(&m, fd, SIZE_MAX, &err) && !close(fd));
    struct gb_model_value read;
    CHECK(!gb_model_get(m, 1, 0, &read) && read.kind == GB_VALUE_U64 && read.integer == UINT16_MAX);
    CHECK(!gb_model_get(m, 1, 1, &read) && read.kind == GB_VALUE_U64 && read.integer == UINT32_MAX);
    CHECK(!gb_model_get(m, 1, 2, &read) && read.kind == GB_VALUE_TEXT && read.text.length == 7 &&
          !memcmp(read.text.data, "#0a67bc", 7));
    CHECK(!gb_model_get(m, 0, 2, &read) && !read.present);
    gb_model_release(m);
    w.values[w.stride + fields[2].offset] = 0xff;
    CHECK(gb_model_prepare(&m, bytes, size, &err) == -EILSEQ);
    uint8_t ascii[GB_WIRE_FIXED_MAX];
    memset(ascii, 'a', sizeof(ascii));
    for (uint32_t width = 1; width <= sizeof(ascii); ++width) {
        struct gb_column_spec fixed = {
            GB_BYTES_LITERAL("x"), {}, GB_WIRE_FIXED_TEXT(width), (width % 2) != 0};
        CHECK(!gb_model_dense_size(&fixed, 1, 1, 0, &size) && size <= sizeof(bytes));
        CHECK(!gb_model_write_begin_dense(&w, bytes, size, &fixed, fields, 1, 1, 0, 1, 1));
        CHECK(!gb_model_write_text(&w, 0, 0, (struct gb_bytes){ascii, width}));
        CHECK(!gb_model_prepare_file(&fd, bytes, size, SIZE_MAX, &err) &&
              !gb_model_map_trusted(&m, fd, SIZE_MAX, &err) && !close(fd));
        CHECK(!gb_model_get(m, 0, 0, &read) && read.kind == GB_VALUE_TEXT &&
              read.text.length == width && !memcmp(read.text.data, ascii, width));
        gb_model_release(m);
        m = nullptr;
    }
}

int main(void)
{
    test_presentation_order_and_dense_rows();
    test_model_core();
    test_model_text();
    test_model_resources();
    test_model_service_live();
    test_model_service_faults();
    test_bindings();
    test_binding_faults();
    test_compiled_bindings();
    test_binding_executor();
    test_binding_rows();
    test_action_bindings();
    puts("model_binding_suite: typed models, UTF-8 intervals, image catalogs, preparer service, "
         "text/compiled/executor/row bindings & action bindings passed");
    return 0;
}
