#include "format.h"
#include "calendar.h"
#include "worker/wire.h"
#include "zone_names.h"
#include <errno.h>
#include <simdutf_c.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <unicode/ucal.h>
#include <unicode/udat.h>
#include <unicode/uenum.h>
#include <unicode/ufieldpositer.h>
#include <unicode/uloc.h>
#include <unicode/unum.h>
#include <unicode/unumsys.h>
#include <unicode/ures.h>
#include <unicode/ustring.h>

static_assert(_Generic((UChar *)nullptr, char16_t *: true, default: false));
struct bytes {
    uint8_t *data;
    uint32_t length, capacity;
};
struct units {
    UChar *data;
    int32_t length, capacity;
};
enum { WIDE_CLASSES = 6 };
struct wide_token {
    uint32_t start, end, ordinal, link; /* link stores class during construction. */
};
struct number_policy {
    const UNumberFormat *number; /* Borrowed from the date formatter. */
    struct units positive, negative;
    struct bytes zero;
    bool algorithmic;
};
struct wide_plan {
    struct wide_token *tokens;
    uint32_t count, capacity, heads[WIDE_CLASSES], occurrences[WIDE_CLASSES];
    struct number_policy policy[WIDE_CLASSES];
};
struct gb_civil_formatter {
    const void *owner;
    struct gb_civil_pattern *pattern;
    UDateFormat *date;
    UCalendar *calendar;
    UNumberFormat *number;
    UFieldPositionIterator *positions;
    struct wide_plan *wide;
    struct units raw, fraction;
    struct bytes locale, zone, zero, current, candidate;
    struct gb_civil_result result;
    size_t allocation, budget;
    uint32_t output_limit;
};
static thread_local unsigned char formatter_owner;
static int zero_digit(struct gb_civil_formatter *f, UErrorCode *status);
static int wide_class(uint8_t symbol)
{
    static const char symbols[] = "yYurgA";
    const char *at = strchr(symbols, symbol);
    return symbol && at ? (int)(at - symbols) : -1;
}
static int wide_field(int32_t field)
{
    switch (field) {
    case UDAT_YEAR_FIELD:
        return 0;
    case UDAT_YEAR_WOY_FIELD:
        return 1;
    case UDAT_EXTENDED_YEAR_FIELD:
        return 2;
    case UDAT_RELATED_YEAR_FIELD:
        return 3;
    case UDAT_JULIAN_DAY_FIELD:
        return 4;
    case UDAT_MILLISECONDS_IN_DAY_FIELD:
        return 5;
    default:
        return -1;
    }
}
static int fail(struct gb_civil_error *out, enum gb_civil_error_domain domain, int error,
                UErrorCode library, uint32_t start, uint32_t end)
{
    if (out)
        *out = (struct gb_civil_error){error, library, domain, start, end};
    return error;
}
static int library_error(UErrorCode status)
{
    return status == U_MEMORY_ALLOCATION_ERROR                                ? -ENOMEM
           : status == U_INVALID_CHAR_FOUND || status == U_ILLEGAL_CHAR_FOUND ? -EILSEQ
                                                                              : -EINVAL;
}
static int grow(struct gb_civil_formatter *f, void *old, uint32_t capacity, uint32_t needed,
                size_t width, uint32_t limit, void **out, uint32_t *new_capacity)
{
    if (needed > limit)
        return -EMSGSIZE;
    if (needed <= capacity) {
        *out = old;
        *new_capacity = capacity;
        return 0;
    }
    uint32_t next = capacity ? capacity : 64;
    while (next < needed)
        next = next > limit / 2 ? limit : next * 2;
    if (next > limit)
        next = limit;
    size_t previous, bytes, total;
    if (ckd_mul(&previous, (size_t)capacity, width) || ckd_mul(&bytes, (size_t)next, width) ||
        ckd_add(&total, f->allocation - previous, bytes))
        return -EOVERFLOW;
    if (total > f->budget) {
        next = needed;
        if (ckd_mul(&bytes, (size_t)next, width) ||
            ckd_add(&total, f->allocation - previous, bytes))
            return -EOVERFLOW;
        if (total > f->budget)
            return -ENOSPC;
    }
    void *p = realloc(old, bytes);
    if (!p)
        return -ENOMEM;
    f->allocation = total;
    *out = p;
    *new_capacity = next;
    return 0;
}
static int reserve_bytes(struct gb_civil_formatter *f, struct bytes *b, uint32_t needed,
                         uint32_t limit)
{
    void *p;
    uint32_t capacity;
    int r = grow(f, b->data, b->capacity, needed, 1, limit, &p, &capacity);
    if (!r) {
        b->data = p;
        b->capacity = capacity;
    }
    return r;
}
static int reserve_units(struct gb_civil_formatter *f, struct units *b, int32_t needed)
{
    if (needed < 0)
        return -EOVERFLOW;
    void *p;
    uint32_t capacity;
    int r = grow(f, b->data, (uint32_t)b->capacity, (uint32_t)needed, sizeof(*b->data), INT32_MAX,
                 &p, &capacity);
    if (!r) {
        b->data = p;
        b->capacity = (int32_t)capacity;
    }
    return r;
}
static void free_bytes(struct gb_civil_formatter *f, struct bytes *b)
{
    if (b->data)
        free_sized(b->data, b->capacity);
    f->allocation -= b->capacity;
    *b = (struct bytes){};
}
static void free_units(struct gb_civil_formatter *f, struct units *b)
{
    size_t bytes = (size_t)b->capacity * sizeof(*b->data);
    if (b->data)
        free_sized(b->data, bytes);
    f->allocation -= bytes;
    *b = (struct units){};
}
static int from_utf8(struct gb_civil_formatter *f, struct units *out, struct gb_bytes input,
                     UErrorCode *status)
{
    if (input.length > INT32_MAX)
        return -EOVERFLOW;
    int32_t needed;
    *status = U_ZERO_ERROR;
    u_strFromUTF8(nullptr, 0, &needed, (const char *)input.data, (int32_t)input.length, status);
    if (U_FAILURE(*status) && *status != U_BUFFER_OVERFLOW_ERROR)
        return library_error(*status);
    if (needed == INT32_MAX)
        return -EOVERFLOW;
    int r = reserve_units(f, out, needed + 1);
    if (r)
        return r;
    *status = U_ZERO_ERROR;
    u_strFromUTF8(out->data, out->capacity, &out->length, (const char *)input.data,
                  (int32_t)input.length, status);
    return U_FAILURE(*status) ? library_error(*status) : 0;
}
static int copy_string(struct gb_civil_formatter *f, struct bytes *out, struct gb_bytes input)
{
    if (!input.length || !input.data || memchr(input.data, 0, input.length) ||
        input.length == UINT32_MAX)
        return -EINVAL;
    int r = reserve_bytes(f, out, input.length + 1, UINT32_MAX);
    if (!r) {
        memcpy(out->data, input.data, input.length);
        out->data[input.length] = 0;
        out->length = input.length;
    }
    return r;
}
static int canonical_locale(struct gb_civil_formatter *f, struct gb_bytes locale,
                            UErrorCode *status)
{
    struct bytes input = {};
    int r = copy_string(f, &input, locale);
    if (r)
        return r;
    int32_t parsed = 0;
    *status = U_ZERO_ERROR;
    int32_t needed = uloc_forLanguageTag((const char *)input.data, nullptr, 0, &parsed, status);
    if (parsed != (int32_t)locale.length ||
        (U_FAILURE(*status) && *status != U_BUFFER_OVERFLOW_ERROR)) {
        r = -EINVAL;
        goto done;
    }
    if (needed < 0 || needed == INT32_MAX) {
        r = -EOVERFLOW;
        goto done;
    }
    r = reserve_bytes(f, &f->locale, (uint32_t)needed + 1, INT32_MAX);
    if (r)
        goto done;
    *status = U_ZERO_ERROR;
    needed = uloc_forLanguageTag((const char *)input.data, (char *)f->locale.data,
                                 (int32_t)f->locale.capacity, &parsed, status);
    if (U_FAILURE(*status) || parsed != (int32_t)locale.length) {
        r = -EINVAL;
        goto done;
    }
    f->locale.length = (uint32_t)needed;
done:
    free_bytes(f, &input);
    return r;
}
static int keyword(struct gb_civil_formatter *f, const char *key, struct bytes *out,
                   UErrorCode *status)
{
    *status = U_ZERO_ERROR;
    int32_t needed = uloc_getKeywordValue((const char *)f->locale.data, key, nullptr, 0, status);
    if (U_FAILURE(*status) && *status != U_BUFFER_OVERFLOW_ERROR)
        return library_error(*status);
    if (needed == INT32_MAX || needed < 0)
        return -EOVERFLOW;
    int r = reserve_bytes(f, out, (uint32_t)needed + 1, INT32_MAX);
    if (r)
        return r;
    *status = U_ZERO_ERROR;
    needed = uloc_getKeywordValue((const char *)f->locale.data, key, (char *)out->data,
                                  (int32_t)out->capacity, status);
    if (U_FAILURE(*status))
        return library_error(*status);
    out->length = (uint32_t)needed;
    return 0;
}
static int preferences(struct gb_civil_formatter *f, UErrorCode *status)
{
    struct bytes value = {};
    int r = keyword(f, "calendar", &value, status);
    if (!r && value.length) {
        UEnumeration *names =
            ucal_getKeywordValuesForLocale("calendar", (const char *)f->locale.data, false, status);
        bool found = false;
        if (U_SUCCESS(*status) && names) {
            int32_t length;
            const char *name;
            while ((name = uenum_next(names, &length, status)))
                if ((uint32_t)length == value.length && !memcmp(name, value.data, value.length))
                    found = true;
        }
        uenum_close(names);
        if (U_FAILURE(*status) || !found)
            r = -EINVAL;
    }
    if (!r)
        r = keyword(f, "numbers", &value, status);
    if (!r && value.length) {
        const char *name = (const char *)value.data;
        bool special =
            !strcmp(name, "native") || !strcmp(name, "traditional") || !strcmp(name, "finance");
        UNumberingSystem *numbering = special ? unumsys_open((const char *)f->locale.data, status)
                                              : unumsys_openByName(name, status);
        if (U_FAILURE(*status) || !numbering)
            r = -EINVAL;
        unumsys_close(numbering);
    }
    free_bytes(f, &value);
    return r;
}
static int locale_available(struct gb_civil_formatter *f, UErrorCode *status)
{
    char language[ULOC_LANG_CAPACITY];
    *status = U_ZERO_ERROR;
    uloc_getLanguage((const char *)f->locale.data, language, sizeof(language), status);
    if (U_FAILURE(*status))
        return library_error(*status);
    if (!*language)
        return 0; /* An explicitly undefined language selects root data. */
    UResourceBundle *bundle = ures_open(nullptr, (const char *)f->locale.data, status);
    int r = U_FAILURE(*status) || *status == U_USING_DEFAULT_WARNING ? -EINVAL : 0;
    ures_close(bundle);
    return r;
}
static int canonical_pattern(struct gb_civil_formatter *f, struct units *out, UErrorCode *status)
{
    struct gb_civil_pattern_cursor cursor = {};
    struct gb_civil_pattern_item item;
    int r;
    struct units literal = {};
    uint32_t counts[WIDE_CLASSES] = {};
    while ((r = gb_civil_pattern_next(f->pattern, &cursor, &item)) > 0) {
        int kind = wide_class(item.symbol);
        if (kind >= 0) {
            uint32_t ordinal = counts[kind]++;
            if (item.width > 10) {
                if (!f->wide) {
                    if (sizeof(*f->wide) > f->budget - f->allocation) {
                        r = -ENOSPC;
                        break;
                    }
                    f->wide = calloc(1, sizeof(*f->wide));
                    if (!f->wide) {
                        r = -ENOMEM;
                        break;
                    }
                    f->allocation += sizeof(*f->wide);
                }
                struct wide_plan *w = f->wide;
                void *grown;
                uint32_t capacity;
                r = grow(f, w->tokens, w->capacity, w->count + 1, sizeof(*w->tokens), UINT32_MAX,
                         &grown, &capacity);
                if (r)
                    break;
                w->tokens = grown;
                w->capacity = capacity;
                w->tokens[w->count++] =
                    (struct wide_token){item.start, item.end, ordinal, (uint32_t)kind};
            }
        }
        uint32_t width = item.symbol ? item.width : 0;
        if (item.symbol == 'S' && width > 3)
            width = 3;
        if (kind >= 0 && width > 10)
            width = 10;
        uint64_t extra = item.symbol ? width : 0;
        bool quote = false;
        if (!item.symbol) {
            r = from_utf8(f, &literal, item.text, status);
            if (r)
                break;
            extra = (uint64_t)literal.length;
            for (int32_t i = 0; i < literal.length; ++i) {
                extra += literal.data[i] == '\'';
                quote |= literal.data[i] != '\'';
            }
            extra += quote ? 2u : 0u;
        }
        if (extra > INT32_MAX - (uint32_t)out->length - 1) {
            r = -EOVERFLOW;
            break;
        }
        r = reserve_units(f, out, out->length + (int32_t)extra + 1);
        if (r)
            break;
        if (item.symbol)
            for (uint32_t i = 0; i < width; ++i)
                out->data[out->length++] = item.symbol;
        else {
            if (quote)
                out->data[out->length++] = '\'';
            for (int32_t i = 0; i < literal.length; ++i) {
                out->data[out->length++] = literal.data[i];
                if (literal.data[i] == '\'')
                    out->data[out->length++] = '\'';
            }
            if (quote)
                out->data[out->length++] = '\'';
        }
        out->data[out->length] = 0;
    }
    free_units(f, &literal);
    if (f->wide)
        memcpy(f->wide->occurrences, counts, sizeof(counts));
    return r;
}
static int number_attribute(struct gb_civil_formatter *f, const UNumberFormat *number,
                            UNumberFormatTextAttribute attribute, struct units *out,
                            UErrorCode *status)
{
    *status = U_ZERO_ERROR;
    int32_t length = unum_getTextAttribute(number, attribute, nullptr, 0, status);
    if (U_FAILURE(*status) && *status != U_BUFFER_OVERFLOW_ERROR)
        return library_error(*status);
    if (!length)
        return 0;
    if (length < 0 || length == INT32_MAX)
        return -EOVERFLOW;
    int r = reserve_units(f, out, length + 1);
    if (r)
        return r;
    *status = U_ZERO_ERROR;
    out->length = unum_getTextAttribute(number, attribute, out->data, out->capacity, status);
    return U_FAILURE(*status) ? library_error(*status) : 0;
}
static int wide_prepare(struct gb_civil_formatter *f, UErrorCode *status)
{
    struct wide_plan *w = f->wide;
    if (!w)
        return 0;
    uint32_t tails[WIDE_CLASSES];
    bool needed[WIDE_CLASSES] = {};
    for (uint32_t i = 0; i < w->count; ++i)
        needed[w->tokens[i].link] = true;
    struct units digit = {};
    int r = 0;
    for (unsigned i = 0; i < WIDE_CLASSES; ++i) {
        w->heads[i] = tails[i] = UINT32_MAX;
        if (!needed[i])
            continue;
        struct number_policy *p = &w->policy[i];
        p->number = udat_getNumberFormatForField(f->date, (UChar) "yYurgA"[i]);
        if (!p->number) {
            r = -EPROTO;
            break;
        }
        *status = U_ZERO_ERROR;
        (void)unum_getTextAttribute(p->number, UNUM_DEFAULT_RULESET, nullptr, 0, status);
        p->algorithmic = U_SUCCESS(*status) || *status == U_BUFFER_OVERFLOW_ERROR;
        if (p->algorithmic)
            continue; /* ICU's algorithmic date numbering deliberately ignores padding. */
        if (*status != U_UNSUPPORTED_ERROR) {
            r = library_error(*status);
            break;
        }
        if (unum_getAttribute(p->number, UNUM_GROUPING_USED) != 0) {
            r = -EPROTO; /* SimpleDateFormat fixes all numeric date formats to ungrouped. */
            break;
        }
        r = number_attribute(f, p->number, UNUM_POSITIVE_PREFIX, &p->positive, status);
        if (!r)
            r = number_attribute(f, p->number, UNUM_NEGATIVE_PREFIX, &p->negative, status);
        if (r)
            break;
        *status = U_ZERO_ERROR;
        int32_t n = unum_getSymbol(p->number, UNUM_ZERO_DIGIT_SYMBOL, nullptr, 0, status);
        if ((U_FAILURE(*status) && *status != U_BUFFER_OVERFLOW_ERROR) || n <= 0 ||
            n == INT32_MAX) {
            r = -EPROTO;
            break;
        }
        r = reserve_units(f, &digit, n + 1);
        if (r)
            break;
        *status = U_ZERO_ERROR;
        digit.length =
            unum_getSymbol(p->number, UNUM_ZERO_DIGIT_SYMBOL, digit.data, digit.capacity, status);
        if (U_FAILURE(*status)) {
            r = library_error(*status);
            break;
        }
        *status = U_ZERO_ERROR;
        u_strToUTF8(nullptr, 0, &n, digit.data, digit.length, status);
        if ((U_FAILURE(*status) && *status != U_BUFFER_OVERFLOW_ERROR) || n <= 0) {
            r = -EILSEQ;
            break;
        }
        r = reserve_bytes(f, &p->zero, (uint32_t)n, INT32_MAX);
        if (r)
            break;
        *status = U_ZERO_ERROR;
        u_strToUTF8((char *)p->zero.data, (int32_t)p->zero.capacity, &n, digit.data, digit.length,
                    status);
        if (U_FAILURE(*status)) {
            r = -EILSEQ;
            break;
        }
        p->zero.length = (uint32_t)n;
    }
    free_units(f, &digit);
    if (r)
        return r;
    uint32_t count = 0;
    for (uint32_t i = 0; i < w->count; ++i) {
        struct wide_token t = w->tokens[i];
        uint32_t kind = t.link;
        if (w->policy[kind].algorithmic)
            continue;
        t.link = UINT32_MAX;
        w->tokens[count] = t;
        if (tails[kind] == UINT32_MAX)
            w->heads[kind] = count;
        else
            w->tokens[tails[kind]].link = count;
        tails[kind] = count++;
    }
    size_t old = (size_t)w->capacity * sizeof(*w->tokens),
           size = (size_t)count * sizeof(*w->tokens);
    if (!count) {
        free_sized(w->tokens, old);
        w->tokens = nullptr;
    } else if (count != w->capacity) {
        void *grown = realloc(w->tokens, size);
        if (!grown)
            return -ENOMEM;
        w->tokens = grown;
    }
    w->count = w->capacity = count;
    f->allocation = f->allocation - old + size;
    if (!count) {
        f->allocation -= sizeof(*w);
        free_sized(w, sizeof(*w));
        f->wide = nullptr;
    }
    return 0;
}
int gb_civil_formatter_create(struct gb_civil_formatter **out,
                              const struct gb_civil_options *options, struct gb_civil_error *error)
{
    if (!out || *out || !options || options->locale.length > INT32_MAX ||
        options->timezone.length > INT32_MAX)
        return fail(error, GB_CIVIL_ARGUMENT, -EINVAL, U_ZERO_ERROR, 0, 0);
    if (options->allocation_bytes < sizeof(struct gb_civil_formatter))
        return fail(error, GB_CIVIL_RESOURCE, -ENOSPC, U_ZERO_ERROR, 0, 0);
    struct gb_civil_formatter *f = calloc(1, sizeof(*f));
    if (!f)
        return fail(error, GB_CIVIL_RESOURCE, -ENOMEM, U_ZERO_ERROR, 0, 0);
    *f = (struct gb_civil_formatter){.owner = &formatter_owner,
                                     .allocation = sizeof(*f),
                                     .budget = options->allocation_bytes,
                                     .output_limit = options->output_bytes};
    struct gb_civil_pattern_error pe;
    UErrorCode status = U_ZERO_ERROR;
    enum gb_civil_error_domain domain = GB_CIVIL_PATTERN;
    uint32_t start = 0, end = options->pattern.length;
    struct units zone = {}, canonical = {}, pattern = {};
    int r = gb_civil_pattern_compile(&f->pattern, options->pattern, f->budget - f->allocation, &pe);
    if (r) {
        start = pe.start;
        end = pe.end;
        goto done;
    }
    f->allocation += gb_civil_pattern_allocation(f->pattern);
    domain = GB_CIVIL_LOCALE;
    end = options->locale.length;
    r = canonical_locale(f, options->locale, &status);
    if (!r)
        r = locale_available(f, &status);
    if (!r)
        r = preferences(f, &status);
    if (r)
        goto done;
    domain = GB_CIVIL_ZONE;
    end = options->timezone.length;
    if (!options->timezone.length || !options->timezone.data ||
        memchr(options->timezone.data, 0, options->timezone.length)) {
        r = -EINVAL;
        goto done;
    }
    r = from_utf8(f, &zone, options->timezone, &status);
    if (r)
        goto done;
    UBool system = false;
    int32_t needed;
    r = reserve_units(f, &canonical, 32);
    if (r)
        goto done;
    for (;;) {
        status = U_ZERO_ERROR;
        needed = ucal_getCanonicalTimeZoneID(zone.data, zone.length, canonical.data,
                                             canonical.capacity, &system, &status);
        if (status != U_BUFFER_OVERFLOW_ERROR) {
            if (U_FAILURE(status) || needed <= 0) {
                r = -EINVAL;
                goto done;
            }
            canonical.length = needed;
            break;
        }
        if (needed == INT32_MAX) {
            r = -EOVERFLOW;
            goto done;
        }
        r = reserve_units(f, &canonical, needed + 1);
        if (r)
            goto done;
    }
    status = U_ZERO_ERROR;
    u_strToUTF8(nullptr, 0, &needed, canonical.data, canonical.length, &status);
    if ((U_FAILURE(status) && status != U_BUFFER_OVERFLOW_ERROR) || needed < 0 ||
        needed == INT32_MAX) {
        r = -EINVAL;
        goto done;
    }
    r = reserve_bytes(f, &f->zone, (uint32_t)needed + 1, INT32_MAX);
    if (r)
        goto done;
    status = U_ZERO_ERROR;
    u_strToUTF8((char *)f->zone.data, (int32_t)f->zone.capacity, &needed, canonical.data,
                canonical.length, &status);
    f->zone.length = (uint32_t)needed;
    if (U_FAILURE(status) || !strcmp((const char *)f->zone.data, "Etc/Unknown")) {
        r = -EINVAL;
        goto done;
    }
    domain = GB_CIVIL_PATTERN;
    end = options->pattern.length;
    r = canonical_pattern(f, &pattern, &status);
    if (r)
        goto done;
    status = U_ZERO_ERROR;
    static const UChar empty[] = {0};
    f->date = udat_open(UDAT_PATTERN, UDAT_PATTERN, (const char *)f->locale.data, zone.data,
                        zone.length, pattern.data ? pattern.data : empty, pattern.length, &status);
    if (U_FAILURE(status) || !f->date) {
        r = library_error(status);
        goto done;
    }
    udat_setLenient(f->date, false);
    status = U_ZERO_ERROR;
    f->calendar = ucal_clone(udat_getCalendar(f->date), &status);
    if (U_FAILURE(status) || !f->calendar) {
        r = library_error(status);
        goto done;
    }
    if (gb_civil_pattern_fraction_width(f->pattern) > 3) {
        status = U_ZERO_ERROR;
        const UNumberFormat *number = udat_getNumberFormatForField(f->date, 'S');
        if (!number) {
            r = -EPROTO;
            goto done;
        }
        f->number = unum_clone(number, &status);
        if (U_SUCCESS(status))
            f->positions = ufieldpositer_open(&status);
        if (U_FAILURE(status) || !f->number || !f->positions) {
            r = library_error(status);
            goto done;
        }
        unum_setAttribute(f->number, UNUM_GROUPING_USED, false);
        unum_setAttribute(f->number, UNUM_MAX_INTEGER_DIGITS, INT32_MAX);
        if (gb_civil_pattern_fraction_width(f->pattern) > 9) {
            r = zero_digit(f, &status);
            if (r)
                goto done;
        }
    }
    r = wide_prepare(f, &status);
    if (!r && f->wide && f->wide->count && !f->positions) {
        status = U_ZERO_ERROR;
        f->positions = ufieldpositer_open(&status);
        if (U_FAILURE(status) || !f->positions)
            r = library_error(status);
    }
done:
    free_units(f, &zone);
    free_units(f, &canonical);
    free_units(f, &pattern);
    if (r) {
        gb_civil_formatter_destroy(&f);
        return fail(error, domain, r, status, start, end);
    }
    *out = f;
    if (error)
        *error = (struct gb_civil_error){};
    return 0;
}
static int raw_format(struct gb_civil_formatter *f, UDate millis, UErrorCode *status)
{
    *status = U_ZERO_ERROR;
    ucal_setMillis(f->calendar, millis, status);
    if (U_FAILURE(*status))
        return library_error(*status);
    for (;;) {
        *status = U_ZERO_ERROR;
        int32_t length = udat_formatCalendarForFields(f->date, f->calendar, f->raw.data,
                                                      f->raw.capacity, f->positions, status);
        if (*status != U_BUFFER_OVERFLOW_ERROR) {
            if (U_FAILURE(*status))
                return library_error(*status);
            f->raw.length = length;
            return 0;
        }
        if (length < 0 || length == INT32_MAX)
            return -EOVERFLOW;
        int r = reserve_units(f, &f->raw, length + 1);
        if (r)
            return r;
    }
}
static int number_format(struct gb_civil_formatter *f, uint32_t value, uint32_t width,
                         UErrorCode *status)
{
    if (width > INT32_MAX)
        return -EOVERFLOW;
    unum_setAttribute(f->number, UNUM_MIN_INTEGER_DIGITS, (int32_t)width);
    for (;;) {
        *status = U_ZERO_ERROR;
        int32_t length = unum_formatInt64(f->number, value, f->fraction.data, f->fraction.capacity,
                                          nullptr, status);
        if (*status != U_BUFFER_OVERFLOW_ERROR) {
            if (U_FAILURE(*status))
                return library_error(*status);
            f->fraction.length = length;
            return 0;
        }
        if (length < 0 || length == INT32_MAX)
            return -EOVERFLOW;
        int r = reserve_units(f, &f->fraction, length + 1);
        if (r)
            return r;
    }
}
struct writer {
    struct gb_civil_formatter *formatter;
    uint32_t length;
    bool comparing, probe;
};
static int zero_digit(struct gb_civil_formatter *f, UErrorCode *status)
{
    int r = number_format(f, 0, 1, status);
    if (r)
        return r;
    int32_t needed;
    *status = U_ZERO_ERROR;
    u_strToUTF8(nullptr, 0, &needed, f->fraction.data, f->fraction.length, status);
    if ((U_FAILURE(*status) && *status != U_BUFFER_OVERFLOW_ERROR) || needed < 0)
        return -EILSEQ;
    r = reserve_bytes(f, &f->zero, (uint32_t)needed, INT32_MAX);
    if (r)
        return r;
    if (needed) {
        *status = U_ZERO_ERROR;
        u_strToUTF8((char *)f->zero.data, (int32_t)f->zero.capacity, &needed, f->fraction.data,
                    f->fraction.length, status);
        if (U_FAILURE(*status))
            return -EILSEQ;
    }
    f->zero.length = (uint32_t)needed;
    return 0;
}
static int append_bytes(struct writer *w, const uint8_t *data, uint32_t length)
{
    struct gb_civil_formatter *f = w->formatter;
    uint32_t total;
    if (ckd_add(&total, w->length, length))
        return -EOVERFLOW;
    if (total > f->output_limit)
        return -EMSGSIZE;
    if (w->comparing && (total > f->current.length ||
                         (length && memcmp(f->current.data + w->length, data, length)))) {
        w->comparing = false;
        if (!w->probe) {
            int r = reserve_bytes(f, &f->candidate, total, f->output_limit);
            if (r)
                return r;
            if (w->length)
                memcpy(f->candidate.data, f->current.data, w->length);
        }
    }
    if (!w->comparing && !w->probe) {
        int r = reserve_bytes(f, &f->candidate, total, f->output_limit);
        if (r)
            return r;
        if (length)
            memcpy(f->candidate.data + w->length, data, length);
    }
    w->length = total;
    return 0;
}
static int append_zeros(struct writer *w, const struct bytes *zero, uint32_t count)
{
    uint64_t total = (uint64_t)count * zero->length;
    if (total > w->formatter->output_limit - w->length)
        return -EMSGSIZE;
    if (!total)
        return 0;
    if (w->probe && (!w->comparing || total + w->length > w->formatter->current.length)) {
        w->comparing = false;
        w->length += (uint32_t)total;
        return 0; /* Prepared zero bytes are valid; the complete size was checked. */
    }
    uint8_t repeated[512];
    if (zero->length > sizeof(repeated)) {
        while (count--) {
            int r = append_bytes(w, zero->data, zero->length);
            if (r)
                return r;
        }
        return 0;
    }
    uint32_t repeats = (uint32_t)sizeof(repeated) / zero->length;
    if (repeats > count)
        repeats = count;
    uint32_t bytes = repeats * zero->length, filled = zero->length;
    memcpy(repeated, zero->data, filled);
    while (filled < bytes) {
        uint32_t next = bytes - filled < filled ? bytes - filled : filled;
        memcpy(repeated + filled, repeated, next);
        filled += next;
    }
    while (total) {
        if (w->probe && !w->comparing) {
            w->length += (uint32_t)total;
            break;
        }
        uint32_t chunk = total < bytes ? (uint32_t)total : bytes;
        int r = append_bytes(w, repeated, chunk);
        if (r)
            return r;
        total -= chunk;
    }
    return 0;
}
static int append(struct writer *w, const UChar *data, int32_t length)
{
    for (int32_t at = 0; at < length;) {
        int32_t count = length - at;
        if (count > 128) {
            count = 128;
            if (data[at + count - 1] >= 0xd800 && data[at + count - 1] <= 0xdbff)
                --count;
        }
        char encoded[384];
        simdutf_result converted =
            simdutf_convert_utf16_to_utf8_with_errors(data + at, (size_t)count, encoded);
        if (converted.error != SIMDUTF_ERROR_SUCCESS || converted.count > sizeof(encoded))
            return -EILSEQ;
        int r = append_bytes(w, (const uint8_t *)encoded, (uint32_t)converted.count);
        if (r)
            return r;
        at += count;
    }
    return 0;
}
static bool prefix_matches(const UChar *data, int32_t length, const struct units *prefix)
{
    return prefix->length <= length &&
           (!prefix->length || !memcmp(data, prefix->data, (size_t)prefix->length * sizeof(*data)));
}
static int integer_begin(const struct number_policy *policy, const UChar *data, int32_t length,
                         int32_t *begin, UErrorCode *status)
{
    bool positive = prefix_matches(data, length, &policy->positive);
    bool negative = prefix_matches(data, length, &policy->negative);
    if (!positive && !negative)
        return -EPROTO;
    if (positive && negative && policy->positive.length != policy->negative.length) {
        /* Ambiguous affixes require the formatter's own sign interpretation.
         * Only wide numeric fields take this path; the native field remains
         * at ten digits, independently of the requested padding width. */
        int32_t consumed = 0;
        *status = U_ZERO_ERROR;
        int64_t value = unum_parseInt64(policy->number, data, length, &consumed, status);
        if (U_FAILURE(*status) || consumed != length)
            return -EPROTO;
        *begin = value < 0 ? policy->negative.length : policy->positive.length;
    } else
        *begin = positive ? policy->positive.length : policy->negative.length;
    return 0;
}
static int format_result(struct gb_civil_formatter *f, struct gb_civil_instant instant,
                         struct gb_civil_result *out, bool *equal, struct gb_civil_error *error)
{
    if (!f || (!out && !equal))
        return fail(error, GB_CIVIL_ARGUMENT, -EINVAL, U_ZERO_ERROR, 0, 0);
    if (f->owner != &formatter_owner)
        return fail(error, GB_CIVIL_ARGUMENT, -EXDEV, U_ZERO_ERROR, 0, 0);
    if (instant.nanoseconds >= 1'000'000'000)
        return fail(error, GB_CIVIL_INSTANT, -ERANGE, U_ZERO_ERROR, 0, 0);
    int64_t millis;
    if (ckd_mul(&millis, instant.seconds, INT64_C(1000)) ||
        ckd_add(&millis, millis, (int64_t)(instant.nanoseconds / 1'000'000)) ||
        millis < -INT64_C(9007199254740991) || millis > INT64_C(9007199254740991))
        return fail(error, GB_CIVIL_INSTANT, -ERANGE, U_ZERO_ERROR, 0, 0);
    if (out && f->result.revision == UINT64_MAX)
        return fail(error, GB_CIVIL_RESOURCE, -EOVERFLOW, U_ZERO_ERROR, 0, 0);
    if (!out && !f->result.revision)
        return fail(error, GB_CIVIL_ARGUMENT, -ENODATA, U_ZERO_ERROR, 0, 0);
    UErrorCode status;
    int r = raw_format(f, (UDate)millis, &status);
    if (r)
        return fail(error, GB_CIVIL_LIBRARY, r, status, 0, 0);
    struct writer writer = {f, 0, true, !out};
    int32_t consumed = 0;
    uint32_t fraction = 0;
    uint32_t wide_ordinals[WIDE_CLASSES] = {}, wide_next[WIDE_CLASSES] = {};
    if (f->wide)
        memcpy(wide_next, f->wide->heads, sizeof(wide_next));
    if (f->positions) {
        int32_t begin, end, field;
        while ((field = ufieldpositer_next(f->positions, &begin, &end)) >= 0) {
            int kind = wide_field(field);
            if (kind >= 0 && f->wide && f->wide->heads[kind] != UINT32_MAX) {
                uint32_t ordinal = wide_ordinals[kind]++, next = wide_next[kind];
                if (next == UINT32_MAX)
                    continue;
                const struct wide_token *t = &f->wide->tokens[next];
                if (ordinal < t->ordinal)
                    continue;
                if (ordinal != t->ordinal || begin < consumed || end < begin ||
                    end > f->raw.length) {
                    r = -EPROTO;
                    break;
                }
                const struct number_policy *p = &f->wide->policy[kind];
                int32_t prefix;
                r = integer_begin(p, f->raw.data + begin, end - begin, &prefix, &status);
                if (!r && begin + prefix > consumed)
                    r = append(&writer, f->raw.data + consumed, begin + prefix - consumed);
                if (!r)
                    r = append_zeros(&writer, &p->zero, t->end - t->start - 10);
                if (r)
                    break;
                consumed = begin + prefix;
                wide_next[kind] = t->link;
                continue;
            }
            if (field != UDAT_FRACTIONAL_SECOND_FIELD || !f->number)
                continue;
            struct gb_civil_pattern_item item;
            if (begin < consumed || end < begin || end > f->raw.length ||
                gb_civil_pattern_fraction(f->pattern, fraction++, &item)) {
                r = -EPROTO;
                break;
            }
            if (item.width <= 3)
                continue;
            r = begin > consumed ? append(&writer, f->raw.data + consumed, begin - consumed) : 0;
            uint32_t digits = item.width < 9 ? item.width : 9;
            uint32_t value = instant.nanoseconds;
            for (uint32_t i = digits; i < 9; ++i)
                value /= 10;
            if (!r)
                r = number_format(f, value, digits, &status);
            if (!r)
                r = append(&writer, f->fraction.data, f->fraction.length);
            if (!r && item.width > 9) {
                r = append_zeros(&writer, &f->zero, item.width - 9);
            }
            if (r)
                break;
            consumed = end;
        }
        if (!r && f->number && fraction != gb_civil_pattern_fractions(f->pattern))
            r = -EPROTO;
        if (!r && f->wide)
            for (unsigned i = 0; i < WIDE_CLASSES; ++i)
                if (f->wide->heads[i] != UINT32_MAX &&
                    (wide_next[i] != UINT32_MAX || wide_ordinals[i] != f->wide->occurrences[i]))
                    r = -EPROTO;
    }
    if (!r && f->raw.length > consumed)
        r = append(&writer, f->raw.data + consumed, f->raw.length - consumed);
    if (r)
        return fail(error, GB_CIVIL_LIBRARY, r, status, 0, 0);
    if (!out) {
        *equal = writer.comparing && writer.length == f->current.length;
        if (error)
            *error = (struct gb_civil_error){};
        return 0;
    }
    if (writer.comparing && writer.length != f->current.length) {
        r = reserve_bytes(f, &f->candidate, writer.length, f->output_limit);
        if (r)
            return fail(error, GB_CIVIL_RESOURCE, r, U_ZERO_ERROR, 0, 0);
        if (writer.length)
            memcpy(f->candidate.data, f->current.data, writer.length);
        writer.comparing = false;
    }
    if (!writer.comparing) {
        f->candidate.length = writer.length;
        struct bytes old = f->current;
        f->current = f->candidate;
        f->candidate = old;
    }
    f->result = (struct gb_civil_result){.text = {f->current.data, f->current.length},
                                         .instant = instant,
                                         .revision = f->result.revision + 1};
    *out = f->result;
    if (error)
        *error = (struct gb_civil_error){};
    return 0;
}
int gb_civil_formatter_render(struct gb_civil_formatter *f, struct gb_civil_instant instant,
                              struct gb_civil_result *out, struct gb_civil_error *error)
{
    return format_result(f, instant, out, nullptr, error);
}
int gb_civil_formatter_compare(struct gb_civil_formatter *f, struct gb_civil_instant instant,
                               bool *equal, struct gb_civil_error *error)
{
    return format_result(f, instant, nullptr, equal, error);
}
void gb_civil_formatter_destroy(struct gb_civil_formatter **out)
{
    if (!out || !*out)
        return;
    struct gb_civil_formatter *f = *out;
    if (f->owner != &formatter_owner)
        abort();
    ufieldpositer_close(f->positions);
    unum_close(f->number);
    ucal_close(f->calendar);
    udat_close(f->date);
    f->allocation -= gb_civil_pattern_allocation(f->pattern);
    gb_civil_pattern_release(f->pattern);
    free_units(f, &f->raw);
    free_units(f, &f->fraction);
    free_bytes(f, &f->locale);
    free_bytes(f, &f->zone);
    free_bytes(f, &f->zero);
    free_bytes(f, &f->current);
    free_bytes(f, &f->candidate);
    if (f->wide) {
        for (unsigned i = 0; i < WIDE_CLASSES; ++i) {
            free_units(f, &f->wide->policy[i].positive);
            free_units(f, &f->wide->policy[i].negative);
            free_bytes(f, &f->wide->policy[i].zero);
        }
        size_t size = (size_t)f->wide->capacity * sizeof(*f->wide->tokens);
        if (f->wide->tokens)
            free_sized(f->wide->tokens, size);
        f->allocation -= sizeof(*f->wide) + size;
        free_sized(f->wide, sizeof(*f->wide));
    }
    if (f->allocation != sizeof(*f))
        abort();
    free_sized(f, sizeof(*f));
    *out = nullptr;
}
size_t gb_civil_formatter_allocation(const struct gb_civil_formatter *f)
{
    return f ? f->allocation : 0;
}
struct gb_bytes gb_civil_formatter_zone(const struct gb_civil_formatter *f)
{
    return f ? (struct gb_bytes){f->zone.data, f->zone.length} : (struct gb_bytes){};
}
struct gb_bytes gb_civil_formatter_locale(const struct gb_civil_formatter *f)
{
    return f ? (struct gb_bytes){f->locale.data, f->locale.length} : (struct gb_bytes){};
}
int gb_civil_formatter_calendar(struct gb_civil_formatter *f, struct gb_civil_calendar **out,
                                struct gb_civil_error *error)
{
    if (!f || !out || *out)
        return fail(error, GB_CIVIL_ARGUMENT, -EINVAL, U_ZERO_ERROR, 0, 0);
    if (f->owner != &formatter_owner)
        return fail(error, GB_CIVIL_ARGUMENT, -EXDEV, U_ZERO_ERROR, 0, 0);
    UErrorCode status = U_ZERO_ERROR;
    int r = gb_civil_calendar_create(out, f->pattern, f->calendar, &status);
    if (r)
        return fail(error, GB_CIVIL_LIBRARY, r, status, 0, 0);
    if (error)
        *error = (struct gb_civil_error){};
    return 0;
}
const struct gb_civil_pattern *gb_civil_formatter_pattern(const struct gb_civil_formatter *f)
{
    return f ? f->pattern : nullptr;
}
int gb_civil_formatter_zone_names(struct gb_civil_formatter *f, struct gb_civil_zone_names **out,
                                  size_t budget, struct gb_civil_error *error)
{
    if (!f || !out || *out)
        return fail(error, GB_CIVIL_ARGUMENT, -EINVAL, U_ZERO_ERROR, 0, 0);
    if (f->owner != &formatter_owner)
        return fail(error, GB_CIVIL_ARGUMENT, -EXDEV, U_ZERO_ERROR, 0, 0);
    struct gb_civil_zone_data_error native;
    int r =
        gb_civil_zone_names_create(out, gb_civil_formatter_zone(f), (const char *)f->locale.data,
                                   gb_civil_pattern_has(f->pattern, 'v'), budget, &native);
    if (r)
        return fail(error, GB_CIVIL_LIBRARY, r, (UErrorCode)native.library_error, 0, 0);
    if (error)
        *error = (struct gb_civil_error){};
    return 0;
}

struct gb_civil_month_grid {
    const void *owner;
    struct gb_civil_formatter *header_fmt, *weekday_fmt, *day_fmt, *date_fmt;
    struct gb_civil_calendar *day_boundary;
    UCalendar *cal;
    uint8_t *output;
    uint32_t output_capacity, output_length;
    uint64_t revision;
    uint8_t first_day_icu;
};

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static uint8_t icu_to_iso_dow(int32_t icu_dow)
{
    if (icu_dow < 1 || icu_dow > 7)
        return 1;
    return icu_dow == 1 ? 7 : (uint8_t)(icu_dow - 1);
}

static struct gb_civil_instant millis_to_instant(UDate ms)
{
    int64_t ims = (int64_t)ms;
    int64_t sec = ims / 1000;
    int64_t rem = ims % 1000;
    if (rem < 0) {
        --sec;
        rem += 1000;
    }
    return (struct gb_civil_instant){sec, (uint32_t)(rem * 1'000'000)};
}

int gb_civil_month_grid_create(struct gb_civil_month_grid **out,
                               const struct gb_civil_month_grid_options *options,
                               struct gb_civil_error *error)
{
    if (!out || *out || !options || options->first_day_icu > 7 ||
        options->output_bytes < GB_CIVIL_GRID_MIN_BYTES)
        return fail(error, GB_CIVIL_ARGUMENT, -EINVAL, U_ZERO_ERROR, 0, 0);
    if (options->allocation_bytes < sizeof(struct gb_civil_month_grid) + options->output_bytes)
        return fail(error, GB_CIVIL_RESOURCE, -ENOSPC, U_ZERO_ERROR, 0, 0);
    struct gb_civil_month_grid *g = calloc(1, sizeof(*g));
    if (!g)
        return fail(error, GB_CIVIL_RESOURCE, -ENOMEM, U_ZERO_ERROR, 0, 0);
    g->owner = &formatter_owner;
    g->first_day_icu = options->first_day_icu;
    g->output_capacity = options->output_bytes;
    g->output = calloc(1, g->output_capacity);
    if (!g->output) {
        gb_civil_month_grid_destroy(&g);
        return fail(error, GB_CIVIL_RESOURCE, -ENOMEM, U_ZERO_ERROR, 0, 0);
    }
    size_t per_fmt = (options->allocation_bytes - sizeof(*g) - g->output_capacity) / 4;
    if (per_fmt < 4096)
        per_fmt = 4096;
    struct gb_bytes hpat =
        options->header_pattern.length ? options->header_pattern : GB_BYTES_LITERAL("LLLL yyyy");
    struct gb_bytes dpat =
        options->date_pattern.length ? options->date_pattern : GB_BYTES_LITERAL("yyyy-MM-dd");
    const struct gb_civil_options specs[4] = {
        {hpat, options->locale, options->timezone, per_fmt, 256},
        {GB_BYTES_LITERAL("ccc"), options->locale, options->timezone, per_fmt, 64},
        {GB_BYTES_LITERAL("d"), options->locale, options->timezone, per_fmt, 32},
        {dpat, options->locale, options->timezone, per_fmt, 64}};
    struct gb_civil_formatter **targets[4] = {&g->header_fmt, &g->weekday_fmt, &g->day_fmt,
                                              &g->date_fmt};
    for (unsigned i = 0; i < 4; ++i) {
        int r = gb_civil_formatter_create(targets[i], &specs[i], error);
        if (r) {
            gb_civil_month_grid_destroy(&g);
            return r;
        }
    }
    int r = gb_civil_formatter_calendar(g->date_fmt, &g->day_boundary, error);
    if (r) {
        gb_civil_month_grid_destroy(&g);
        return r;
    }
    UErrorCode status = U_ZERO_ERROR;
    g->cal = ucal_clone(g->header_fmt->calendar, &status);
    if (U_FAILURE(status) || !g->cal) {
        gb_civil_month_grid_destroy(&g);
        return fail(error, GB_CIVIL_LIBRARY, library_error(status), status, 0, 0);
    }
    *out = g;
    if (error)
        *error = (struct gb_civil_error){};
    return 0;
}

void gb_civil_month_grid_destroy(struct gb_civil_month_grid **out)
{
    if (!out || !*out)
        return;
    struct gb_civil_month_grid *g = *out;
    if (g->owner != &formatter_owner)
        abort();
    ucal_close(g->cal);
    gb_civil_calendar_destroy(&g->day_boundary);
    gb_civil_formatter_destroy(&g->header_fmt);
    gb_civil_formatter_destroy(&g->weekday_fmt);
    gb_civil_formatter_destroy(&g->day_fmt);
    gb_civil_formatter_destroy(&g->date_fmt);
    if (g->output)
        free_sized(g->output, g->output_capacity);
    free_sized(g, sizeof(*g));
    *out = nullptr;
}

int gb_civil_month_grid_begin(struct gb_civil_month_grid *g, uint64_t at, int32_t month_offset,
                              struct gb_civil_result *out, struct gb_civil_error *error)
{
    if (!g || !out || at > INT64_MAX)
        return fail(error, GB_CIVIL_ARGUMENT, !g || !out ? -EINVAL : -ERANGE, U_ZERO_ERROR, 0, 0);
    if (g->owner != &formatter_owner)
        return fail(error, GB_CIVIL_ARGUMENT, -EXDEV, U_ZERO_ERROR, 0, 0);
    if (month_offset < -12000 || month_offset > 12000)
        return fail(error, GB_CIVIL_ARGUMENT, -ERANGE, U_ZERO_ERROR, 0, 0);
    UErrorCode status = U_ZERO_ERROR;
    ucal_setMillis(g->cal, (UDate)(at / 1'000'000), &status);
    int32_t today_era = ucal_get(g->cal, UCAL_ERA, &status);
    int32_t today_year = ucal_get(g->cal, UCAL_YEAR, &status);
    int32_t today_month = ucal_get(g->cal, UCAL_MONTH, &status);
    int32_t today_day = ucal_get(g->cal, UCAL_DAY_OF_MONTH, &status);
    ucal_set(g->cal, UCAL_DAY_OF_MONTH, 1);
    ucal_set(g->cal, UCAL_HOUR_OF_DAY, 12);
    ucal_set(g->cal, UCAL_MINUTE, 0);
    ucal_set(g->cal, UCAL_SECOND, 0);
    ucal_set(g->cal, UCAL_MILLISECOND, 0);
    if (month_offset)
        ucal_add(g->cal, UCAL_MONTH, month_offset, &status);
    UDate first_ms = ucal_getMillis(g->cal, &status);
    int32_t target_era = ucal_get(g->cal, UCAL_ERA, &status);
    int32_t target_year = ucal_get(g->cal, UCAL_YEAR, &status);
    int32_t target_month = ucal_get(g->cal, UCAL_MONTH, &status);
    int32_t first_dow = g->first_day_icu ? (int32_t)g->first_day_icu
                                         : ucal_getAttribute(g->cal, UCAL_FIRST_DAY_OF_WEEK);
    if (first_dow < 1 || first_dow > 7)
        first_dow = UCAL_MONDAY;
    int32_t dow_of_first = ucal_get(g->cal, UCAL_DAY_OF_WEEK, &status);
    if (U_FAILURE(status))
        return fail(error, GB_CIVIL_LIBRARY, library_error(status), status, 0, 0);
    struct gb_civil_result title_res;
    int r =
        gb_civil_formatter_render(g->header_fmt, millis_to_instant(first_ms), &title_res, error);
    if (r)
        return r;
    if (title_res.text.length > UINT16_MAX)
        return fail(error, GB_CIVIL_RESOURCE, -EMSGSIZE, U_ZERO_ERROR, 0, 0);
    uint8_t *buf = g->output;
    memset(buf, 0, GB_CIVIL_GRID_MIN_BYTES);
    uint32_t cursor = GB_CIVIL_GRID_MIN_BYTES;
    if (title_res.text.length > g->output_capacity - cursor)
        return fail(error, GB_CIVIL_RESOURCE, -EMSGSIZE, U_ZERO_ERROR, 0, 0);
    memcpy(buf + cursor, title_res.text.data, title_res.text.length);
    cursor += title_res.text.length;
    gb_put_u32(buf, GB_CIVIL_GRID_MAGIC);
    gb_put_u32(buf + 4, (uint32_t)target_year);
    gb_put_u32(buf + 8, (uint32_t)(target_month + 1));
    gb_put_u32(buf + 12, (uint32_t)month_offset);
    buf[16] = icu_to_iso_dow(first_dow);
    put_u16(buf + 20, (uint16_t)title_res.text.length);

    int32_t lead = (dow_of_first - first_dow + 7) % 7;
    if (lead)
        ucal_add(g->cal, UCAL_DATE, -lead, &status);
    uint8_t wd_saved[7][64];
    uint16_t wd_lens[7] = {};
    uint8_t cell_labels[GB_CIVIL_GRID_CELLS][32];
    uint16_t cell_label_lens[GB_CIVIL_GRID_CELLS] = {};
    uint8_t cell_dates[GB_CIVIL_GRID_CELLS][64];
    uint16_t cell_date_lens[GB_CIVIL_GRID_CELLS] = {};

    for (uint32_t i = 0; i < GB_CIVIL_GRID_CELLS; ++i) {
        UDate cell_ms = ucal_getMillis(g->cal, &status);
        int32_t era = ucal_get(g->cal, UCAL_ERA, &status);
        int32_t year = ucal_get(g->cal, UCAL_YEAR, &status);
        int32_t month = ucal_get(g->cal, UCAL_MONTH, &status);
        int32_t day = ucal_get(g->cal, UCAL_DAY_OF_MONTH, &status);
        int32_t dow = ucal_get(g->cal, UCAL_DAY_OF_WEEK, &status);
        UCalendarWeekdayType wtype =
            ucal_getDayOfWeekType(g->cal, (UCalendarDaysOfWeek)dow, &status);
        if (U_FAILURE(status))
            return fail(error, GB_CIVIL_LIBRARY, library_error(status), status, 0, 0);
        struct gb_civil_instant inst = millis_to_instant(cell_ms);
        if (i < 7) {
            struct gb_civil_result wd_res;
            r = gb_civil_formatter_render(g->weekday_fmt, inst, &wd_res, error);
            if (r)
                return r;
            if (wd_res.text.length > sizeof(wd_saved[i]))
                return fail(error, GB_CIVIL_RESOURCE, -EMSGSIZE, U_ZERO_ERROR, 0, 0);
            memcpy(wd_saved[i], wd_res.text.data, wd_res.text.length);
            wd_lens[i] = (uint16_t)wd_res.text.length;
        }
        struct gb_civil_result lbl_res, dt_res;
        r = gb_civil_formatter_render(g->day_fmt, inst, &lbl_res, error);
        if (!r)
            r = gb_civil_formatter_render(g->date_fmt, inst, &dt_res, error);
        if (r)
            return r;
        if (lbl_res.text.length > sizeof(cell_labels[i]) ||
            dt_res.text.length > sizeof(cell_dates[i]))
            return fail(error, GB_CIVIL_RESOURCE, -EMSGSIZE, U_ZERO_ERROR, 0, 0);
        memcpy(cell_labels[i], lbl_res.text.data, lbl_res.text.length);
        cell_label_lens[i] = (uint16_t)lbl_res.text.length;
        memcpy(cell_dates[i], dt_res.text.data, dt_res.text.length);
        cell_date_lens[i] = (uint16_t)dt_res.text.length;

        uint8_t flags = 0;
        if (era == target_era && year == target_year && month == target_month)
            flags |= GB_CIVIL_CELL_IN_MONTH;
        if (era == today_era && year == today_year && month == today_month && day == today_day)
            flags |= GB_CIVIL_CELL_IS_TODAY;
        if (wtype == UCAL_WEEKEND || wtype == UCAL_WEEKEND_ONSET)
            flags |= GB_CIVIL_CELL_IS_WEEKEND;
        uint8_t *cp = buf + GB_CIVIL_GRID_HEADER_BYTES + i * GB_CIVIL_GRID_CELL_BYTES;
        gb_put_u32(cp, (uint32_t)year);
        put_u16(cp + 4, (uint16_t)(month + 1));
        put_u16(cp + 6, (uint16_t)day);
        cp[8] = icu_to_iso_dow(dow);
        cp[9] = flags;
        put_u16(cp + 10, cell_label_lens[i]);
        put_u16(cp + 12, cell_date_lens[i]);
        ucal_add(g->cal, UCAL_DATE, 1, &status);
    }
    if (U_FAILURE(status))
        return fail(error, GB_CIVIL_LIBRARY, library_error(status), status, 0, 0);
    for (unsigned i = 0; i < 7; ++i) {
        if (wd_lens[i] > g->output_capacity - cursor)
            return fail(error, GB_CIVIL_RESOURCE, -EMSGSIZE, U_ZERO_ERROR, 0, 0);
        put_u16(buf + 22 + i * 2, wd_lens[i]);
        memcpy(buf + cursor, wd_saved[i], wd_lens[i]);
        cursor += wd_lens[i];
    }
    for (uint32_t i = 0; i < GB_CIVIL_GRID_CELLS; ++i) {
        uint32_t need = (uint32_t)cell_label_lens[i] + cell_date_lens[i];
        if (need > g->output_capacity - cursor)
            return fail(error, GB_CIVIL_RESOURCE, -EMSGSIZE, U_ZERO_ERROR, 0, 0);
        memcpy(buf + cursor, cell_labels[i], cell_label_lens[i]);
        cursor += cell_label_lens[i];
        memcpy(buf + cursor, cell_dates[i], cell_date_lens[i]);
        cursor += cell_date_lens[i];
    }
    status = U_ZERO_ERROR;
    r = gb_civil_calendar_begin(g->day_boundary, at, INT64_MAX, &status);
    if (r)
        return fail(error, GB_CIVIL_LIBRARY, r, status, 0, 0);
    g->output_length = cursor;
    ++g->revision;
    *out = (struct gb_civil_result){
        .text = {g->output, g->output_length},
        .instant = {(int64_t)(at / 1'000'000'000), (uint32_t)(at % 1'000'000'000)},
        .revision = g->revision};
    if (error)
        *error = (struct gb_civil_error){};
    return 0;
}

int gb_civil_month_grid_advance(struct gb_civil_month_grid *g, uint32_t work, uint64_t *next_at,
                                bool *change, struct gb_civil_error *error)
{
    if (!g || !next_at || !change)
        return fail(error, GB_CIVIL_ARGUMENT, -EINVAL, U_ZERO_ERROR, 0, 0);
    if (g->owner != &formatter_owner)
        return fail(error, GB_CIVIL_ARGUMENT, -EXDEV, U_ZERO_ERROR, 0, 0);
    if (!g->revision)
        return fail(error, GB_CIVIL_ARGUMENT, -ESTALE, U_ZERO_ERROR, 0, 0);
    struct gb_civil_calendar_span span = {};
    UErrorCode status = U_ZERO_ERROR;
    int r = gb_civil_calendar_advance(g->day_boundary, work, &span, &status);
    if (r < 0)
        return fail(error, GB_CIVIL_LIBRARY, r, status, 0, 0);
    if (r > 0) {
        *next_at = span.end;
        *change = span.boundary;
    }
    if (error)
        *error = (struct gb_civil_error){};
    return r;
}
