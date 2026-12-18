#include "zone_data.h"
#include <errno.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/ucal.h>
#include <unicode/uloc.h>
#include <unicode/ures.h>
#include <unicode/ustring.h>

static constexpr uint64_t DOMAIN_END = (uint64_t)INT64_MAX + 1;
struct slice {
    uint64_t end;
    uint32_t reference, origin;
};
struct reference {
    int64_t final_millis;
    uint32_t start, length;
};
static_assert(sizeof(struct slice) == 16 && sizeof(struct reference) == 16);
struct gb_civil_zone_data {
    struct slice *slices;
    struct reference *references;
    UChar *ids;
    size_t allocation, budget;
    uint32_t slice_count, slice_capacity, reference_count, reference_capacity, id_count,
        id_capacity;
    char region[ULOC_COUNTRY_CAPACITY];
};
struct loader {
    struct gb_civil_zone_data *data;
    UResourceBundle *names, *zones, *mapping;
    UCalendar *dates;
};
static int error_code(UErrorCode status)
{
    return status == U_MEMORY_ALLOCATION_ERROR ? -ENOMEM : -EINVAL;
}
static int fail(struct gb_civil_zone_data_error *error, int code, UErrorCode status,
                uint32_t origin)
{
    if (error)
        *error = (struct gb_civil_zone_data_error){code, status, origin};
    return code;
}
static int grow_plan(const struct gb_civil_zone_data *d, uint32_t current, uint32_t need,
                     size_t width, uint32_t *next_out, size_t *bytes_out, size_t *total_out)
{
    uint32_t next = current ? current : 1;
    while (next < need)
        next = next > UINT32_MAX / 2 ? UINT32_MAX : next * 2;
    size_t previous, bytes, total;
    if (ckd_mul(&previous, (size_t)current, width) || ckd_mul(&bytes, (size_t)next, width) ||
        ckd_add(&total, d->allocation - previous, bytes))
        return -EOVERFLOW;
    if (total > d->budget) {
        next = need;
        if (ckd_mul(&bytes, (size_t)next, width) ||
            ckd_add(&total, d->allocation - previous, bytes))
            return -EOVERFLOW;
        if (total > d->budget)
            return -ENOSPC;
    }
    *next_out = next;
    *bytes_out = bytes;
    *total_out = total;
    return 0;
}
static void *scratch(struct gb_civil_zone_data *d, size_t bytes)
{
    if (bytes > d->budget - d->allocation)
        return nullptr;
    void *p = malloc(bytes);
    if (p)
        d->allocation += bytes;
    return p;
}
static void discard(struct gb_civil_zone_data *d, void *p, size_t bytes)
{
    if (p) {
        free_sized(p, bytes);
        d->allocation -= bytes;
    }
}
static int scratch_error(const struct gb_civil_zone_data *d, size_t bytes)
{
    return bytes > d->budget - d->allocation ? -ENOSPC : -ENOMEM;
}
static int target_region(struct gb_civil_zone_data *d, const char *locale, UErrorCode *status)
{
    uloc_getCountry(locale, d->region, sizeof(d->region), status);
    if (U_FAILURE(*status))
        return error_code(*status);
    if (*d->region)
        return 0;
    int32_t needed = uloc_addLikelySubtags(locale, nullptr, 0, status);
    if (U_FAILURE(*status) && *status != U_BUFFER_OVERFLOW_ERROR)
        return error_code(*status);
    if (needed < 0 || needed == INT32_MAX)
        return -EOVERFLOW;
    size_t bytes = (size_t)needed + 1;
    char *expanded = scratch(d, bytes);
    if (!expanded)
        return scratch_error(d, bytes);
    *status = U_ZERO_ERROR;
    uloc_addLikelySubtags(locale, expanded, needed + 1, status);
    uloc_getCountry(expanded, d->region, sizeof(d->region), status);
    discard(d, expanded, bytes);
    return U_FAILURE(*status) ? error_code(*status) : 0;
}
static int64_t date(struct loader *l, const UChar *s, int32_t length, UErrorCode *status)
{
    if ((length != 10 && length != 16) || s[4] != '-' || s[7] != '-' ||
        (length == 16 && (s[10] != ' ' || s[13] != ':'))) {
        *status = U_INVALID_FORMAT_ERROR;
        return 0;
    }
    const int32_t starts[] = {0, 5, 8, 11, 14}, widths[] = {4, 2, 2, 2, 2};
    int32_t values[5] = {};
    for (unsigned field = 0; field < (length == 16 ? 5u : 3u); ++field)
        for (int32_t n = 0; n < widths[field]; ++n) {
            UChar c = s[starts[field] + n];
            if (c < '0' || c > '9') {
                *status = U_INVALID_FORMAT_ERROR;
                return 0;
            }
            values[field] = values[field] * 10 + c - '0';
        }
    ucal_clear(l->dates);
    ucal_set(l->dates, UCAL_EXTENDED_YEAR, values[0]);
    ucal_set(l->dates, UCAL_MONTH, values[1] - 1);
    ucal_set(l->dates, UCAL_DATE, values[2]);
    ucal_set(l->dates, UCAL_HOUR_OF_DAY, values[3]);
    ucal_set(l->dates, UCAL_MINUTE, values[4]);
    UDate millis = ucal_getMillis(l->dates, status);
    if (U_FAILURE(*status))
        return 0;
    if (millis < -9007199254740991.0 || millis > 9007199254740991.0 ||
        millis != (UDate)(int64_t)millis) {
        *status = U_INVALID_FORMAT_ERROR;
        return 0;
    }
    return (int64_t)millis;
}
static int64_t final_rule(struct loader *l, const UChar *id, int32_t length, UErrorCode *status)
{
    int32_t low = 0, high = ures_getSize(l->names), found = -1;
    while (low < high) {
        int32_t mid = low + (high - low) / 2, n;
        const UChar *name = ures_getStringByIndex(l->names, mid, &n, status);
        if (U_FAILURE(*status))
            return INT64_MAX;
        int32_t order = u_strCompare(id, length, name, n, false);
        if (!order) {
            found = mid;
            break;
        }
        if (order < 0)
            high = mid;
        else
            low = mid + 1;
    }
    if (found < 0) {
        if (l->data->reference_count)
            *status = U_INVALID_FORMAT_ERROR;
        return INT64_MAX; /* Valid custom fixed-offset zones have no Olson entry. */
    }
    UResourceBundle *zone = ures_getByIndex(l->zones, found, nullptr, status);
    if (U_SUCCESS(*status) && ures_getType(zone) == URES_INT) {
        int32_t alias = ures_getInt(zone, status);
        if (alias < 0 || alias >= ures_getSize(l->zones))
            *status = U_INVALID_FORMAT_ERROR;
        ures_getByIndex(l->zones, alias, zone, status);
    }
    if (U_SUCCESS(*status) && ures_getType(zone) != URES_TABLE)
        *status = U_INVALID_FORMAT_ERROR;
    UResourceBundle *year = ures_getByKey(zone, "finalYear", nullptr, status);
    int64_t result = INT64_MAX;
    if (*status == U_MISSING_RESOURCE_ERROR)
        *status = U_ZERO_ERROR;
    else if (U_SUCCESS(*status)) {
        int32_t value = ures_getInt(year, status);
        ucal_clear(l->dates);
        ucal_set(l->dates, UCAL_EXTENDED_YEAR, value);
        ucal_set(l->dates, UCAL_MONTH, 0);
        ucal_set(l->dates, UCAL_DATE, 1);
        UDate millis = ucal_getMillis(l->dates, status);
        if (U_SUCCESS(*status) && millis >= -9007199254740991.0 && millis <= 9007199254740991.0 &&
            millis == (UDate)(int64_t)millis)
            result = (int64_t)millis;
        else if (U_SUCCESS(*status))
            *status = U_INVALID_FORMAT_ERROR;
    }
    ures_close(year);
    ures_close(zone);
    return result;
}
static int reference(struct loader *l, const UChar *id, int32_t length, uint32_t *out,
                     UErrorCode *status)
{
    struct gb_civil_zone_data *d = l->data;
    if (!id || length <= 0 || u_memchr(id, 0, length))
        return -EINVAL;
    /* ICU 79.1 has at most 17 mappings per zone. Exact identity interning avoids
     * another table/allocation, without imposing that observed count as a limit. */
    for (uint32_t i = 0; i < d->reference_count; ++i) {
        const struct reference *r = &d->references[i];
        if (r->length == (uint32_t)length && d->ids &&
            !memcmp(d->ids + r->start, id, (size_t)length * sizeof(*id))) {
            *out = i;
            return 0;
        }
    }
    if ((uint32_t)length > UINT32_MAX - d->id_count || d->reference_count == UINT32_MAX)
        return -EOVERFLOW;
    int64_t final = final_rule(l, id, length, status);
    if (U_FAILURE(*status))
        return error_code(*status);
    if (!d->references || d->reference_count + 1 > d->reference_capacity) {
        uint32_t next;
        size_t bytes, total;
        int r = grow_plan(d, d->reference_capacity, d->reference_count + 1, sizeof(*d->references),
                          &next, &bytes, &total);
        if (r)
            return r;
        struct reference *refs = realloc(d->references, bytes);
        if (!refs)
            return -ENOMEM;
        d->references = refs;
        d->reference_capacity = next;
        d->allocation = total;
    }
    if (!d->ids || d->id_count + (uint32_t)length > d->id_capacity) {
        uint32_t next;
        size_t bytes, total;
        int r = grow_plan(d, d->id_capacity, d->id_count + (uint32_t)length, sizeof(*d->ids), &next,
                          &bytes, &total);
        if (r)
            return r;
        UChar *ids = realloc(d->ids, bytes);
        if (!ids)
            return -ENOMEM;
        d->ids = ids;
        d->id_capacity = next;
        d->allocation = total;
    }
    memcpy(d->ids + d->id_count, id, (size_t)length * sizeof(*id));
    *out = d->reference_count;
    d->references[d->reference_count++] = (struct reference){final, d->id_count, (uint32_t)length};
    d->id_count += (uint32_t)length;
    return 0;
}
static int append(struct gb_civil_zone_data *d, uint64_t end, uint32_t ref, uint32_t origin)
{
    if (d->slice_count == UINT32_MAX)
        return -EOVERFLOW;
    if (!d->slices || d->slice_count + 1 > d->slice_capacity) {
        uint32_t next;
        size_t bytes, total;
        int r = grow_plan(d, d->slice_capacity, d->slice_count + 1, sizeof(*d->slices), &next,
                          &bytes, &total);
        if (r)
            return r;
        struct slice *slices = realloc(d->slices, bytes);
        if (!slices)
            return -ENOMEM;
        d->slices = slices;
        d->slice_capacity = next;
        d->allocation = total;
    }
    d->slices[d->slice_count++] = (struct slice){end, ref, origin};
    return 0;
}
static uint64_t clipped(int64_t millis)
{
    if (millis <= 0)
        return 0;
    if ((uint64_t)millis > (DOMAIN_END - 1) / 1'000'000)
        return DOMAIN_END;
    return (uint64_t)millis * 1'000'000;
}
static int regional(struct loader *l, const UChar *meta, int32_t length, uint32_t *out,
                    UErrorCode *status)
{
    struct gb_civil_zone_data *d = l->data;
    if (length <= 0)
        return -EINVAL;
    size_t bytes = (size_t)length + 1;
    char *key = scratch(d, bytes);
    if (!key)
        return scratch_error(d, bytes);
    int r = 0;
    for (int32_t i = 0; i < length; ++i) {
        if (!meta[i] || meta[i] > 127) {
            r = -EINVAL;
            break;
        }
        key[i] = (char)meta[i];
    }
    key[length] = 0;
    UResourceBundle *mapping = r ? nullptr : ures_getByKey(l->mapping, key, nullptr, status);
    if (*status == U_MISSING_RESOURCE_ERROR) {
        *status = U_ZERO_ERROR;
        *out = 0;
    } else if (!r && U_SUCCESS(*status)) {
        int32_t n;
        const UChar *id = nullptr;
        if (*d->region)
            id = ures_getStringByKey(mapping, d->region, &n, status);
        if (*status == U_MISSING_RESOURCE_ERROR)
            *status = U_ZERO_ERROR;
        if (!id && U_SUCCESS(*status))
            id = ures_getStringByKey(mapping, "001", &n, status);
        if (*status == U_MISSING_RESOURCE_ERROR) {
            *status = U_ZERO_ERROR;
            *out = 0;
        } else if (U_SUCCESS(*status))
            r = reference(l, id, n, out, status);
    }
    if (!r && U_FAILURE(*status))
        r = error_code(*status);
    ures_close(mapping);
    discard(d, key, bytes);
    return r;
}
int gb_civil_zone_data_create(struct gb_civil_zone_data **out, struct gb_bytes input,
                              const char *locale, bool generic, size_t budget,
                              struct gb_civil_zone_data_error *error)
{
    if (!out || *out || !locale || !input.data || !input.length || input.length > INT32_MAX ||
        memchr(input.data, 0, input.length))
        return fail(error, -EINVAL, U_ILLEGAL_ARGUMENT_ERROR, UINT32_MAX);
    if (budget < sizeof(struct gb_civil_zone_data))
        return fail(error, -ENOSPC, U_ZERO_ERROR, UINT32_MAX);
    struct gb_civil_zone_data *d = calloc(1, sizeof(*d));
    if (!d)
        return fail(error, -ENOMEM, U_MEMORY_ALLOCATION_ERROR, UINT32_MAX);
    d->allocation = sizeof(*d);
    d->budget = budget;
    struct loader l = {.data = d};
    UResourceBundle *root = nullptr, *info = nullptr, *zones = nullptr, *entries = nullptr,
                    *entry = nullptr;
    UChar *zone = nullptr, *canonical = nullptr;
    size_t zone_bytes = 0, canonical_bytes = 0, key_bytes = 0;
    char *key = nullptr;
    uint32_t origin = UINT32_MAX;
    UErrorCode status = U_ZERO_ERROR;
    int32_t length, canonical_length = 0;
    int r = 0;
    u_strFromUTF8(nullptr, 0, &length, (const char *)input.data, (int32_t)input.length, &status);
    if ((U_FAILURE(status) && status != U_BUFFER_OVERFLOW_ERROR) || length == INT32_MAX) {
        r = error_code(status);
        goto done;
    }
    zone_bytes = ((size_t)length + 1) * sizeof(*zone);
    zone = scratch(d, zone_bytes);
    if (!zone) {
        r = scratch_error(d, zone_bytes);
        goto done;
    }
    status = U_ZERO_ERROR;
    u_strFromUTF8(zone, length + 1, &length, (const char *)input.data, (int32_t)input.length,
                  &status);
    if (U_FAILURE(status)) {
        r = error_code(status);
        goto done;
    }
    for (int32_t capacity = 32;;) {
        canonical_bytes = (size_t)capacity * sizeof(*canonical);
        canonical = scratch(d, canonical_bytes);
        if (!canonical) {
            r = scratch_error(d, canonical_bytes);
            goto done;
        }
        status = U_ZERO_ERROR;
        canonical_length =
            ucal_getCanonicalTimeZoneID(zone, length, canonical, capacity, nullptr, &status);
        if (status != U_BUFFER_OVERFLOW_ERROR)
            break;
        discard(d, canonical, canonical_bytes);
        canonical = nullptr;
        if (canonical_length < 0 || canonical_length == INT32_MAX) {
            r = -EOVERFLOW;
            goto done;
        }
        capacity = canonical_length + 1;
    }
    if (U_FAILURE(status) || canonical_length <= 0 ||
        (canonical_length == 11 && !u_memcmp(canonical, u"Etc/Unknown", 11))) {
        r = U_FAILURE(status) ? error_code(status) : -EINVAL;
        goto done;
    }
    static const UChar utc[] = {'U', 'T', 'C'};
    status = U_ZERO_ERROR;
    l.dates = ucal_open(utc, 3, "", UCAL_GREGORIAN, &status);
    if (U_SUCCESS(status)) {
        ucal_setAttribute(l.dates, UCAL_LENIENT, false);
        ucal_setGregorianChange(l.dates, -9007199254740991.0, &status);
    }
    zones = ures_openDirect(nullptr, "zoneinfo64", &status);
    l.names = ures_getByKey(zones, "Names", nullptr, &status);
    l.zones = ures_getByKey(zones, "Zones", nullptr, &status);
    if (U_FAILURE(status)) {
        r = error_code(status);
        goto done;
    }
    uint32_t own;
    r = reference(&l, canonical, canonical_length, &own, &status);
    if (r)
        goto done;
    if (own != 0)
        abort();
    if (generic && (r = target_region(d, locale, &status)))
        goto done;
    key_bytes = (size_t)canonical_length + 1;
    key = scratch(d, key_bytes);
    if (!key) {
        r = scratch_error(d, key_bytes);
        goto done;
    }
    for (int32_t i = 0; i < canonical_length; ++i) {
        if (!canonical[i] || canonical[i] > 127) {
            r = -EINVAL;
            goto done;
        }
        key[i] = canonical[i] == '/' ? ':' : (char)canonical[i];
    }
    key[canonical_length] = 0;
    root = ures_openDirect(nullptr, "metaZones", &status);
    info = ures_getByKey(root, "metazoneInfo", nullptr, &status);
    if (generic)
        l.mapping = ures_getByKey(root, "mapTimezones", nullptr, &status);
    if (U_FAILURE(status)) {
        r = error_code(status);
        goto done;
    }
    entries = ures_getByKey(info, key, nullptr, &status);
    if (status == U_MISSING_RESOURCE_ERROR) {
        status = U_ZERO_ERROR;
        goto done;
    }
    if (U_FAILURE(status) || ures_getType(entries) != URES_ARRAY) {
        r = U_FAILURE(status) ? error_code(status) : -EINVAL;
        goto done;
    }
    int64_t previous = INT64_MIN;
    uint64_t covered = 0;
    for (int32_t i = 0; i < ures_getSize(entries); ++i) {
        origin = (uint32_t)i;
        UResourceBundle *next = ures_getByIndex(entries, i, entry, &status);
        if (next)
            entry = next;
        if (U_FAILURE(status) || !next) {
            r = error_code(U_FAILURE(status) ? status : U_INTERNAL_PROGRAM_ERROR);
            break;
        }
        int32_t size = ures_getSize(entry), n;
        const UChar *meta = ures_getStringByIndex(entry, 0, &n, &status);
        if (U_FAILURE(status) || (size != 1 && size != 3) || n <= 0) {
            r = U_FAILURE(status) ? error_code(status) : -EINVAL;
            break;
        }
        int64_t from = 0, to = INT64_C(253402300740000);
        if (size == 3) {
            int32_t fn, tn;
            const UChar *fs = ures_getStringByIndex(entry, 1, &fn, &status);
            const UChar *ts = ures_getStringByIndex(entry, 2, &tn, &status);
            if (U_SUCCESS(status))
                from = date(&l, fs, fn, &status);
            if (U_SUCCESS(status))
                to = date(&l, ts, tn, &status);
        }
        if (U_FAILURE(status) || from >= to || from < previous) {
            r = U_FAILURE(status) ? error_code(status) : -EINVAL;
            break;
        }
        previous = to;
        uint64_t start = clipped(from), end = clipped(to);
        if (start == end)
            continue;
        if (start > covered && (r = append(d, start, 0, UINT32_MAX)))
            break;
        uint32_t ref = 0;
        if (generic && (r = regional(&l, meta, n, &ref, &status)))
            break;
        r = append(d, end, ref, origin);
        if (r)
            break;
        covered = end;
    }
    if (!r && covered && covered < DOMAIN_END)
        r = append(d, DOMAIN_END, 0, UINT32_MAX);
done:
    ures_close(entry);
    ures_close(entries);
    ures_close(l.mapping);
    ures_close(info);
    ures_close(root);
    ures_close(l.zones);
    ures_close(l.names);
    ures_close(zones);
    ucal_close(l.dates);
    discard(d, zone, zone_bytes);
    discard(d, canonical, canonical_bytes);
    discard(d, key, key_bytes);
    if (r) {
        gb_civil_zone_data_destroy(&d);
        return fail(error, r, status, origin);
    }
    *out = d;
    if (error)
        *error = (struct gb_civil_zone_data_error){};
    return 0;
}
void gb_civil_zone_data_destroy(struct gb_civil_zone_data **out)
{
    if (!out || !*out)
        return;
    struct gb_civil_zone_data *d = *out;
    discard(d, d->slices, (size_t)d->slice_capacity * sizeof(*d->slices));
    discard(d, d->references, (size_t)d->reference_capacity * sizeof(*d->references));
    discard(d, d->ids, (size_t)d->id_capacity * sizeof(*d->ids));
    if (d->allocation != sizeof(*d))
        abort();
    free_sized(d, sizeof(*d));
    *out = nullptr;
}
size_t gb_civil_zone_data_allocation(const struct gb_civil_zone_data *d)
{
    return d ? d->allocation : 0;
}
uint32_t gb_civil_zone_data_references(const struct gb_civil_zone_data *d)
{
    return d ? d->reference_count : 0;
}
uint32_t gb_civil_zone_data_slices(const struct gb_civil_zone_data *d)
{
    return d ? d->slice_count : 0;
}
const char *gb_civil_zone_data_region(const struct gb_civil_zone_data *d)
{
    return d ? d->region : nullptr;
}
int gb_civil_zone_data_reference(const struct gb_civil_zone_data *d, uint32_t index,
                                 struct gb_civil_zone_reference *out)
{
    if (!d || !out || index >= d->reference_count)
        return -EINVAL;
    const struct reference *r = &d->references[index];
    *out = (struct gb_civil_zone_reference){d->ids + r->start, r->length, r->final_millis};
    return 0;
}
int gb_civil_zone_data_lookup(const struct gb_civil_zone_data *d, uint64_t at,
                              struct gb_civil_zone_slice *out)
{
    if (!d || !out || at > INT64_MAX)
        return -EINVAL;
    if (!d->slice_count) {
        *out = (struct gb_civil_zone_slice){DOMAIN_END, 0, UINT32_MAX, false};
        return 0;
    }
    uint32_t low = 0, high = d->slice_count;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        if (at < d->slices[mid].end)
            high = mid;
        else
            low = mid + 1;
    }
    if (low == d->slice_count)
        return -EPROTO;
    const struct slice *s = &d->slices[low];
    *out = (struct gb_civil_zone_slice){s->end, s->reference, s->origin, s->origin != UINT32_MAX};
    return 0;
}
