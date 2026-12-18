#include "typography.h"
#include "worker/wire.h"
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

struct gb_typography {
    struct gb_declarations *declarations;
    struct gb_text_style style;
    struct gb_linear_color fg_linear, dec_linear;
    bool fg_wide, dec_wide;
    struct gb_typography_origin origins[GB_TYPO_COUNT];
    uint8_t *bytes;
    uint32_t *unclaimed;
    uint32_t length, capacity, unclaimed_count, unclaimed_capacity;
    uint32_t offsets[6], lengths[6];
    uint32_t spans_set;
    size_t allocation, budget;
};
struct pair {
    uint32_t key, value, order;
};
static const char *const names[GB_TYPO_COUNT] = {"baseline_shift",
                                                 "decoration_color",
                                                 "decoration_mode",
                                                 "decoration_style",
                                                 "decoration_thickness",
                                                 "decorations",
                                                 "direction",
                                                 "ellipsis",
                                                 "features",
                                                 "font_fallback",
                                                 "font_family",
                                                 "font_hinting",
                                                 "font_optical_sizing",
                                                 "font_palette",
                                                 "font_size",
                                                 "font_style",
                                                 "font_synthesis",
                                                 "font_weight",
                                                 "font_width",
                                                 "foreground",
                                                 "letter_spacing",
                                                 "line_height",
                                                 "locale",
                                                 "max_lines",
                                                 "palette_overrides",
                                                 "soft_hyphens",
                                                 "subpixel_position",
                                                 "text_align",
                                                 "text_antialiasing",
                                                 "variations",
                                                 "word_spacing"};
static int failure(struct gb_style_error *e, int r, uint32_t usage, uint32_t value)
{
    if (e)
        *e = (struct gb_style_error){r, usage, value};
    return r;
}
static bool equal(struct gb_bytes b, const char *s)
{
    size_t n = strlen(s);
    return b.length == n && (!n || !memcmp(b.data, s, n));
}
static int name_compare(struct gb_bytes a, const char *b)
{
    size_t n = strlen(b), common = a.length < n ? a.length : n;
    int r = common ? memcmp(a.data, b, common) : 0;
    return r ? r : (a.length > n) - (a.length < n);
}
static enum gb_typography_field field(struct gb_bytes name)
{
    unsigned low = 0, high = GB_TYPO_COUNT;
    while (low < high) {
        unsigned middle = low + (high - low) / 2;
        if (name_compare(name, names[middle]) > 0)
            low = middle + 1;
        else
            high = middle;
    }
    return low < GB_TYPO_COUNT && !name_compare(name, names[low]) ? (enum gb_typography_field)low
                                                                  : GB_TYPO_COUNT;
}
static bool inherited(enum gb_typography_field f)
{
    return f != GB_TYPO_BASELINE && f != GB_TYPO_LINES && f != GB_TYPO_ELLIPSIS;
}
bool gb_typography_property(struct gb_bytes name)
{
    return field(name) != GB_TYPO_COUNT;
}
static struct gb_bytes *span(struct gb_text_style *s, unsigned i)
{
    switch (i) {
    case 0:
        return &s->families;
    case 1:
        return &s->locale;
    case 2:
        return &s->ellipsis;
    case 3:
        return &s->features;
    case 4:
        return &s->variations;
    default:
        return &s->palette_overrides;
    }
}
static int grow(struct gb_typography *t, uint32_t extra)
{
    uint32_t end;
    if (ckd_add(&end, t->length, extra))
        return -EOVERFLOW;
    if (end <= t->capacity)
        return 0;
    uint32_t next = t->capacity ? t->capacity : 64;
    while (next < end)
        if (ckd_mul(&next, next, 2)) {
            next = end;
            break;
        }
    if (next - t->capacity > t->budget - t->allocation) {
        if (end - t->capacity > t->budget - t->allocation)
            return -ENOSPC;
        next = end;
    }
    void *p = realloc(t->bytes, next);
    if (!p)
        return -ENOMEM;
    t->bytes = p;
    t->allocation += next - t->capacity;
    t->capacity = next;
    return 0;
}
static int append(struct gb_typography *t, const void *data, uint32_t count)
{
    int r = grow(t, count);
    if (!r) {
        if (count)
            memcpy(t->bytes + t->length, data, count);
        t->length += count;
    }
    return r;
}
static int blob(struct gb_typography *t, unsigned index, struct gb_bytes value)
{
    t->offsets[index] = t->length;
    t->lengths[index] = value.length;
    t->spans_set |= 1u << index;
    return append(t, value.data, value.length);
}
static int resolve(const struct gb_style_reader *reader, uint32_t handle, struct gb_config_value *v,
                   uint32_t usage, uint32_t *actual, struct gb_style_error *error)
{
    struct gb_style_value value;
    int r = reader->get(reader->context, handle, &value, error);
    if (r) {
        if (error)
            error->usage = usage;
        return r;
    }
    *v = value.value;
    *actual = value.resolved;
    return 0;
}
static int number(struct gb_config_value v, float *out)
{
    double n;
    if (v.kind == GB_CONFIG_F64)
        memcpy(&n, &v.bits, sizeof(n));
    else if (v.kind == GB_CONFIG_U64)
        n = (double)v.bits;
    else if (v.kind == GB_CONFIG_I64) {
        int64_t value;
        memcpy(&value, &v.bits, sizeof(value));
        n = (double)value;
    } else
        return -EINVAL;
    float value = (float)n;
    if (!isfinite(n) || !isfinite(value) || (n != 0 && value == 0))
        return -ERANGE;
    *out = value == 0 ? 0 : value;
    return 0;
}
static int integer(struct gb_config_value v, uint32_t maximum, uint32_t *out)
{
    uint64_t n;
    if (v.kind == GB_CONFIG_U64)
        n = v.bits;
    else if (v.kind == GB_CONFIG_I64) {
        int64_t value;
        memcpy(&value, &v.bits, sizeof(value));
        if (value < 0)
            return -ERANGE;
        n = (uint64_t)value;
    } else if (v.kind == GB_CONFIG_F64) {
        double value;
        memcpy(&value, &v.bits, sizeof(value));
        if (!isfinite(value) || value < 0 || value > maximum || floor(value) != value)
            return -ERANGE;
        n = (uint64_t)value;
    } else
        return -EINVAL;
    if (n > maximum)
        return -ERANGE;
    *out = (uint32_t)n;
    return 0;
}
static int choice(struct gb_config_value v, const char *const *choices, unsigned count,
                  uint32_t *out)
{
    if (v.kind != GB_CONFIG_STRING)
        return -EINVAL;
    for (unsigned i = 0; i < count; ++i)
        if (equal(v.text, choices[i])) {
            *out = i;
            return 0;
        }
    return -EINVAL;
}
static int hex(uint8_t c)
{
    return c >= '0' && c <= '9'   ? c - '0'
           : c >= 'a' && c <= 'f' ? c - 'a' + 10
           : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                  : -1;
}
static bool css_space(uint8_t c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}
static void css_trim(const uint8_t **p, const uint8_t *end)
{
    while (*p < end && css_space(**p))
        ++*p;
}
static bool css_prefix_ci(const uint8_t **p, const uint8_t *end, const char *kw)
{
    size_t n = strlen(kw);
    if ((size_t)(end - *p) < n)
        return false;
    for (size_t i = 0; i < n; ++i) {
        uint8_t c = (*p)[i];
        if (c >= 'A' && c <= 'Z')
            c = (uint8_t)(c - 'A' + 'a');
        if (c != (uint8_t)kw[i])
            return false;
    }
    *p += n;
    return true;
}
static int css_number(const uint8_t **p, const uint8_t *end, double *out)
{
    css_trim(p, end);
    const uint8_t *s = *p;
    if (s == end)
        return -EINVAL;
    int sign = 1;
    if (*s == '+' || *s == '-') {
        if (*s == '-')
            sign = -1;
        ++s;
    }
    uint64_t mant = 0;
    int exp10 = 0, digits = 0;
    while (s < end && *s >= '0' && *s <= '9') {
        ++digits;
        if (mant <= (UINT64_MAX - 9) / 10)
            mant = mant * 10 + (uint64_t)(*s - '0');
        else
            ++exp10;
        ++s;
    }
    if (s < end && *s == '.') {
        ++s;
        while (s < end && *s >= '0' && *s <= '9') {
            ++digits;
            if (mant <= (UINT64_MAX - 9) / 10) {
                mant = mant * 10 + (uint64_t)(*s - '0');
                --exp10;
            }
            ++s;
        }
    }
    if (!digits)
        return -EINVAL;
    if (s < end && (*s == 'e' || *s == 'E')) {
        const uint8_t *es = s + 1;
        int esign = 1;
        if (es < end && (*es == '+' || *es == '-')) {
            if (*es == '-')
                esign = -1;
            ++es;
        }
        if (es == end || *es < '0' || *es > '9')
            return -EINVAL;
        int eval = 0;
        while (es < end && *es >= '0' && *es <= '9') {
            if (eval < 10000)
                eval = eval * 10 + (*es - '0');
            ++es;
        }
        exp10 += esign * eval;
        s = es;
    }
    double val = (double)sign * (double)mant * pow(10.0, (double)exp10);
    if (!isfinite(val))
        return -ERANGE;
    *p = s;
    *out = val;
    return 0;
}
static double srgb_eotf_ext(double c)
{
    double a = fabs(c);
    double v = a <= 0.04045 ? a / 12.92 : pow((a + 0.055) / 1.055, 2.4);
    return copysign(v, c);
}
static uint8_t linear_to_srgb_u8(double c)
{
    if (!(c > 0.0))
        return 0;
    if (c >= 1.0)
        return 255;
    double s = c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055;
    double byte = floor(s * 255.0 + 0.5);
    return byte <= 0.0 ? 0 : byte >= 255.0 ? 255 : (uint8_t)byte;
}
static uint32_t pack_srgb_argb(double r, double g, double b, double a)
{
    double ca = a <= 0.0 ? 0.0 : a >= 1.0 ? 1.0 : a;
    uint32_t ua = (uint32_t)floor(ca * 255.0 + 0.5);
    uint32_t ur = linear_to_srgb_u8(r);
    uint32_t ug = linear_to_srgb_u8(g);
    uint32_t ub = linear_to_srgb_u8(b);
    return (ua << 24) | (ur << 16) | (ug << 8) | ub;
}
static struct gb_linear_color linear_from_argb(uint32_t argb)
{
    return (struct gb_linear_color){.r = gb_srgb_u8_to_linear((uint8_t)(argb >> 16)),
                                    .g = gb_srgb_u8_to_linear((uint8_t)(argb >> 8)),
                                    .b = gb_srgb_u8_to_linear((uint8_t)argb),
                                    .a = (float)(((argb >> 24) & 255u) / 255.0)};
}
static int css_alpha(const uint8_t **p, const uint8_t *end, bool comma_mode, double *alpha)
{
    *alpha = 1.0;
    css_trim(p, end);
    if (*p == end || **p == ')')
        return 0;
    if (comma_mode ? **p != ',' : **p != '/')
        return -EINVAL;
    ++*p;
    double v;
    int r = css_number(p, end, &v);
    if (r)
        return r;
    if (*p < end && **p == '%') {
        ++*p;
        v /= 100.0;
    }
    *alpha = v < 0.0 ? 0.0 : v > 1.0 ? 1.0 : v;
    return 0;
}
int gb_style_linear_color(struct gb_config_value v, struct gb_linear_color *linear,
                          uint32_t *srgb_argb, bool *wide_or_hdr)
{
    if ((!linear && !srgb_argb) || v.kind != GB_CONFIG_STRING)
        return -EINVAL;
    struct gb_bytes b = v.text;
    const uint8_t *p = b.data, *end = b.data + b.length;
    css_trim(&p, end);
    while (end > p && css_space(end[-1]))
        --end;
    if (p == end)
        return -EINVAL;
    struct gb_bytes trimmed = {p, (uint32_t)(end - p)};
    if (equal(trimmed, "transparent")) {
        if (linear)
            *linear = (struct gb_linear_color){0, 0, 0, 0};
        if (srgb_argb)
            *srgb_argb = 0;
        if (wide_or_hdr)
            *wide_or_hdr = false;
        return 0;
    }
    if (*p == '#') {
        if (trimmed.length != 4 && trimmed.length != 5 && trimmed.length != 7 &&
            trimmed.length != 9)
            return -EINVAL;
        uint32_t rgba = 0;
        unsigned digits = trimmed.length <= 5 ? 1 : 2, channels = (trimmed.length - 1) / digits;
        for (unsigned i = 0; i < channels; ++i) {
            int first = hex(trimmed.data[1 + i * digits]);
            int last = digits == 1 ? first : hex(trimmed.data[2 + i * digits]);
            if (first < 0 || last < 0)
                return -EINVAL;
            rgba = rgba << 8 | (uint32_t)(first * 16 + last);
        }
        if (channels == 3)
            rgba = rgba << 8 | 255;
        uint32_t argb = rgba >> 8 | rgba << 24;
        if (srgb_argb)
            *srgb_argb = argb;
        if (linear)
            *linear = linear_from_argb(argb);
        if (wide_or_hdr)
            *wide_or_hdr = false;
        return 0;
    }
    if (end[-1] != ')')
        return -EINVAL;
    const uint8_t *body_end = end - 1;
    double lr = 0, lg = 0, lb = 0, la = 1.0;
    bool is_wide = false;
    if (css_prefix_ci(&p, body_end, "rgba(") || css_prefix_ci(&p, body_end, "rgb(")) {
        double ch[3];
        bool comma = false, pct_seen = false;
        for (unsigned i = 0; i < 3; ++i) {
            if (i > 0) {
                css_trim(&p, body_end);
                if (i == 1 && p < body_end && *p == ',')
                    comma = true;
                if (comma) {
                    if (p == body_end || *p != ',')
                        return -EINVAL;
                    ++p;
                }
            }
            int r = css_number(&p, body_end, &ch[i]);
            if (r)
                return r;
            bool pct = p < body_end && *p == '%';
            if (pct) {
                ++p;
                ch[i] /= 100.0;
            } else {
                ch[i] /= 255.0;
            }
            if (i == 0)
                pct_seen = pct;
            else if (comma && pct != pct_seen)
                return -EINVAL;
            ch[i] = ch[i] < 0.0 ? 0.0 : ch[i] > 1.0 ? 1.0 : ch[i];
        }
        int r = css_alpha(&p, body_end, comma, &la);
        if (r)
            return r;
        css_trim(&p, body_end);
        if (p != body_end)
            return -EINVAL;
        lr = srgb_eotf_ext(ch[0]);
        lg = srgb_eotf_ext(ch[1]);
        lb = srgb_eotf_ext(ch[2]);
    } else if (css_prefix_ci(&p, body_end, "oklch(")) {
        double L, C, H;
        int r = css_number(&p, body_end, &L);
        if (r)
            return r;
        if (p < body_end && *p == '%') {
            ++p;
            L /= 100.0;
        }
        if (L < 0.0)
            return -EINVAL;
        r = css_number(&p, body_end, &C);
        if (r)
            return r;
        if (p < body_end && *p == '%') {
            ++p;
            C = C * 0.4 / 100.0;
        }
        if (C < 0.0)
            return -EINVAL;
        r = css_number(&p, body_end, &H);
        if (r)
            return r;
        double h_rad;
        if (css_prefix_ci(&p, body_end, "deg"))
            h_rad = H * (3.14159265358979323846 / 180.0);
        else if (css_prefix_ci(&p, body_end, "grad"))
            h_rad = H * (3.14159265358979323846 / 200.0);
        else if (css_prefix_ci(&p, body_end, "rad"))
            h_rad = H;
        else if (css_prefix_ci(&p, body_end, "turn"))
            h_rad = H * (2.0 * 3.14159265358979323846);
        else
            h_rad = H * (3.14159265358979323846 / 180.0);
        r = css_alpha(&p, body_end, false, &la);
        if (r)
            return r;
        css_trim(&p, body_end);
        if (p != body_end)
            return -EINVAL;
        double ok_a = C * cos(h_rad), ok_b = C * sin(h_rad);
        double l_ = L + 0.3963377774 * ok_a + 0.2158037573 * ok_b;
        double m_ = L - 0.1055613458 * ok_a - 0.0638541728 * ok_b;
        double s_ = L - 0.0894841775 * ok_a - 1.2914855480 * ok_b;
        double l3 = l_ * l_ * l_, m3 = m_ * m_ * m_, s3 = s_ * s_ * s_;
        lr = +4.0767416621 * l3 - 3.3077115913 * m3 + 0.2309699292 * s3;
        lg = -1.2684380046 * l3 + 2.6097574011 * m3 - 0.3413193965 * s3;
        lb = -0.0041960863 * l3 - 0.7034186147 * m3 + 1.7076147010 * s3;
        is_wide = true;
    } else if (css_prefix_ci(&p, body_end, "color(")) {
        css_trim(&p, body_end);
        enum { CS_SRGB, CS_SRGB_LIN, CS_P3, CS_REC2020, CS_REC2020_LIN } cs;
        if (css_prefix_ci(&p, body_end, "srgb-linear") && p < body_end && css_space(*p))
            cs = CS_SRGB_LIN;
        else if (css_prefix_ci(&p, body_end, "srgb") && p < body_end && css_space(*p))
            cs = CS_SRGB;
        else if (css_prefix_ci(&p, body_end, "display-p3") && p < body_end && css_space(*p))
            cs = CS_P3;
        else if (css_prefix_ci(&p, body_end, "rec2020-linear") && p < body_end && css_space(*p))
            cs = CS_REC2020_LIN;
        else if (css_prefix_ci(&p, body_end, "rec2020") && p < body_end && css_space(*p))
            cs = CS_REC2020;
        else
            return -EINVAL;
        double ch[3];
        for (unsigned i = 0; i < 3; ++i) {
            int r = css_number(&p, body_end, &ch[i]);
            if (r)
                return r;
            if (p < body_end && *p == '%') {
                ++p;
                ch[i] /= 100.0;
            }
        }
        int r = css_alpha(&p, body_end, false, &la);
        if (r)
            return r;
        css_trim(&p, body_end);
        if (p != body_end)
            return -EINVAL;
        if (cs == CS_SRGB) {
            lr = srgb_eotf_ext(ch[0]);
            lg = srgb_eotf_ext(ch[1]);
            lb = srgb_eotf_ext(ch[2]);
        } else if (cs == CS_SRGB_LIN) {
            lr = ch[0];
            lg = ch[1];
            lb = ch[2];
        } else if (cs == CS_P3) {
            double pr = srgb_eotf_ext(ch[0]);
            double pg = srgb_eotf_ext(ch[1]);
            double pb = srgb_eotf_ext(ch[2]);
            /* Neutral-preserving Display-P3 D65 -> Linear sRGB D65. */
            double rg = pr - pg, gb = pg - pb;
            lr = pg + 1.2249401762805586 * rg;
            lg = pg - 0.0420569547096881 * rg;
            lb = pg - 0.0196375545903345 * rg - 1.0982736001409667 * gb;
        } else {
            double br = ch[0], bg = ch[1], bb = ch[2];
            if (cs == CS_REC2020) {
                static const double alpha = 1.09929682680944, beta = 0.018053968510807;
                double src[3] = {br, bg, bb};
                for (unsigned i = 0; i < 3; ++i) {
                    double a = fabs(src[i]);
                    double lin_v =
                        a < 4.5 * beta ? a / 4.5 : pow((a + alpha - 1.0) / alpha, 1.0 / 0.45);
                    src[i] = copysign(lin_v, src[i]);
                }
                br = src[0];
                bg = src[1];
                bb = src[2];
            }
            double rg = br - bg, gb = bg - bb;
            lr = bg + 1.6604910021084345 * rg + 0.072849863319884883 * gb;
            lg = bg - 0.12455047452159074 * rg + 0.0083494226043694768 * gb;
            lb = bg - 0.018150763354905303 * rg - 1.1187296613629127 * gb;
        }
        is_wide = true;
    } else
        return -EINVAL;
    float fr = (float)lr, fg = (float)lg, fb = (float)lb, fa = (float)la;
    if (!isfinite(fr) || !isfinite(fg) || !isfinite(fb) || !isfinite(fa))
        return -ERANGE;
    if (linear)
        *linear = (struct gb_linear_color){fr, fg, fb, fa};
    if (srgb_argb)
        *srgb_argb = pack_srgb_argb(lr, lg, lb, la);
    if (wide_or_hdr)
        *wide_or_hdr =
            is_wide || lr < 0.0 || lg < 0.0 || lb < 0.0 || lr > 1.0 || lg > 1.0 || lb > 1.0;
    return 0;
}
int gb_style_color(struct gb_config_value v, uint32_t *out)
{
    return gb_style_linear_color(v, nullptr, out, nullptr);
}
static int tag(struct gb_bytes s, uint32_t *out)
{
    if (s.length != 4)
        return -EINVAL;
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) {
        if (s.data[i] < 32 || s.data[i] > 126)
            return -EINVAL;
        value = value << 8 | s.data[i];
    }
    *out = value;
    return 0;
}
static int decimal(struct gb_bytes s, uint32_t maximum, uint32_t *out)
{
    if (!s.length)
        return -EINVAL;
    uint32_t value = 0;
    for (uint32_t i = 0; i < s.length; ++i) {
        uint32_t digit = (uint32_t)s.data[i] - '0';
        if (digit > 9 || ckd_mul(&value, value, 10) || ckd_add(&value, value, digit) ||
            value > maximum)
            return -ERANGE;
    }
    *out = value;
    return 0;
}
static int feature(struct gb_bytes text, struct pair *p)
{
    uint32_t start = 0;
    p->value = 1;
    if (text.length == 5 && (text.data[0] == '-' || text.data[0] == '+')) {
        start = 1;
        p->value = text.data[0] == '+';
    }
    if (text.length - start < 4 || tag((struct gb_bytes){text.data + start, 4}, &p->key))
        return -EINVAL;
    if (text.length == start + 4)
        return 0;
    if (start || text.length < 6 || text.data[4] != '=')
        return -EINVAL;
    return decimal((struct gb_bytes){text.data + 5, text.length - 5}, INT32_MAX, &p->value);
}
static int pair_order(const struct pair *a, const struct pair *b)
{
    return a->key != b->key ? (a->key > b->key) - (a->key < b->key)
                            : (a->order > b->order) - (a->order < b->order);
}
static void pair_swap(struct pair *a, struct pair *b)
{
    struct pair t = *a;
    *a = *b;
    *b = t;
}
static void pair_sift(struct pair *p, size_t count, size_t root)
{
    while (root < count / 2) {
        size_t child = root * 2 + 1;
        if (child + 1 < count && pair_order(&p[child], &p[child + 1]) < 0)
            ++child;
        if (pair_order(&p[root], &p[child]) >= 0)
            break;
        pair_swap(&p[root], &p[child]);
        root = child;
    }
}
static int pairs(struct gb_typography *t, const struct gb_style_reader *reader, unsigned bank,
                 struct gb_config_value v, uint32_t usage, uint32_t value_source,
                 struct gb_style_error *error)
{
    bool string = bank == 3 && v.kind == GB_CONFIG_STRING;
    if (!string && v.kind != GB_CONFIG_TABLE && !(bank == 3 && v.kind == GB_CONFIG_ARRAY))
        return failure(error, -EINVAL, usage, value_source);
    uint32_t count = string ? 1 : v.children.count;
    if (!count) {
        t->offsets[bank] = t->length;
        t->lengths[bank] = 0;
        t->spans_set |= 1u << bank;
        return 0;
    }
    size_t n = count;
    size_t bytes;
    if (ckd_mul(&bytes, n, sizeof(struct pair)))
        return -EOVERFLOW;
    if (bytes > t->budget - t->allocation)
        return -ENOSPC;
    struct pair *p = calloc(n, sizeof(struct pair));
    if (!p)
        return -ENOMEM;
    t->allocation += bytes;
    int r = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t actual = value_source;
        struct gb_config_value item = v;
        if (!string)
            r = resolve(reader, v.children.first + i, &item, usage, &actual, error);
        if (r)
            break;
        p[i] = (struct pair){.order = i};
        if (bank == 3 && (string || v.kind == GB_CONFIG_ARRAY)) {
            r = item.kind == GB_CONFIG_STRING ? feature(item.text, &p[i]) : -EINVAL;
        } else {
            r = bank == 5 ? decimal(item.key, UINT16_MAX - 1, &p[i].key) : tag(item.key, &p[i].key);
            if (!r && bank == 3) {
                if (item.kind == GB_CONFIG_BOOL)
                    p[i].value = (uint32_t)item.bits;
                else
                    r = integer(item, INT32_MAX, &p[i].value);
            } else if (!r && bank == 4) {
                float axis;
                r = number(item, &axis);
                if (!r)
                    memcpy(&p[i].value, &axis, sizeof(axis));
            } else if (!r) {
                r = gb_style_color(item, &p[i].value);
            }
        }
        if (r) {
            failure(error, r, usage, actual);
            break;
        }
    }
    if (!r) {
        for (size_t i = n / 2; i > 0; --i)
            pair_sift(p, n, i - 1);
        for (size_t i = n; i > 1; --i) {
            pair_swap(&p[0], &p[i - 1]);
            pair_sift(p, i - 1, 0);
        }
        t->offsets[bank] = t->length;
        t->spans_set |= 1u << bank;
        uint32_t written = 0;
        for (uint32_t i = 0; i < count;) {
            uint32_t end = i + 1;
            while (end < count && p[end].key == p[i].key)
                ++end;
            if (end - i > 1 && v.kind == GB_CONFIG_TABLE) {
                r = failure(error, -EEXIST, usage, value_source);
                break;
            }
            uint8_t encoded[8];
            gb_put_u32(encoded, p[end - 1].key);
            gb_put_u32(encoded + 4, p[end - 1].value);
            if ((r = append(t, encoded, sizeof(encoded))))
                break;
            if (ckd_add(&written, written, 8)) {
                r = -EOVERFLOW;
                break;
            }
            i = end;
        }
        t->lengths[bank] = written;
    }
    t->allocation -= bytes;
    free_sized(p, bytes);
    return r;
}
static int families(struct gb_typography *t, const struct gb_style_reader *reader,
                    struct gb_config_value v, uint32_t use, uint32_t actual,
                    struct gb_style_error *error)
{
    bool single = v.kind == GB_CONFIG_STRING;
    if (!single && v.kind != GB_CONFIG_ARRAY)
        return -EINVAL;
    uint32_t start = t->length, count = single ? 1 : v.children.count;
    t->offsets[0] = start;
    t->spans_set |= 1;
    for (uint32_t i = 0; i < count; ++i) {
        struct gb_config_value item = v;
        uint32_t selected = actual;
        int r = single ? 0 : resolve(reader, v.children.first + i, &item, use, &selected, error);
        if (r)
            return r;
        if (item.kind != GB_CONFIG_STRING || !item.text.length ||
            memchr(item.text.data, 0, item.text.length))
            return failure(error, -EINVAL, use, selected);
        uint8_t prefix[4];
        gb_put_u32(prefix, item.text.length);
        if ((r = append(t, prefix, 4)) || (r = append(t, item.text.data, item.text.length)))
            return r;
    }
    t->lengths[0] = t->length - start;
    return 0;
}
static int decorations(const struct gb_style_reader *reader, struct gb_config_value v, uint32_t use,
                       uint32_t actual, uint32_t *out, struct gb_style_error *error)
{
    bool single = v.kind == GB_CONFIG_STRING;
    if (!single && v.kind != GB_CONFIG_ARRAY)
        return -EINVAL;
    uint32_t mask = 0, count = single ? 1 : v.children.count;
    for (uint32_t i = 0; i < count; ++i) {
        struct gb_config_value item = v;
        uint32_t selected = actual, choice_;
        int r = single ? 0 : resolve(reader, v.children.first + i, &item, use, &selected, error);
        if (r)
            return r;
        static const char *const options[] = {"none", "underline", "overline", "line-through"};
        r = choice(item, options, 4, &choice_);
        if (r)
            return failure(error, r, use, selected);
        if (choice_)
            mask |= 1u << (choice_ - 1);
    }
    *out = mask;
    return 0;
}
static int apply(struct gb_typography *t, const struct gb_style_reader *reader,
                 enum gb_typography_field f, struct gb_config_value v, uint32_t use,
                 uint32_t actual, struct gb_style_error *error)
{
    struct gb_text_style *s = &t->style;
    uint32_t n = 0, flag = 0;
    float number_ = 0;
    int r = 0;
    switch (f) {
    case GB_TYPO_FAMILY:
        return families(t, reader, v, use, actual, error);
    case GB_TYPO_FEATURES:
        return pairs(t, reader, 3, v, use, actual, error);
    case GB_TYPO_VARIATIONS:
        return pairs(t, reader, 4, v, use, actual, error);
    case GB_TYPO_PALETTE_OVERRIDES:
        return pairs(t, reader, 5, v, use, actual, error);
    case GB_TYPO_LOCALE:
    case GB_TYPO_ELLIPSIS:
        if (v.kind != GB_CONFIG_STRING ||
            (f == GB_TYPO_LOCALE && memchr(v.text.data, 0, v.text.length)))
            return -EINVAL;
        return blob(t, f == GB_TYPO_LOCALE ? 1 : 2, v.text);
    case GB_TYPO_FOREGROUND:
        r = gb_style_linear_color(v, &t->fg_linear, &s->foreground, &t->fg_wide);
        break;
    case GB_TYPO_DECORATION_COLOR:
        if (v.kind == GB_CONFIG_STRING && equal(v.text, "currentColor")) {
            s->flags |= GB_TEXT_DECORATION_FOREGROUND;
            s->decoration_color = 0;
            t->dec_linear = (struct gb_linear_color){0, 0, 0, 0};
            t->dec_wide = false;
        } else {
            r = gb_style_linear_color(v, &t->dec_linear, &s->decoration_color, &t->dec_wide);
            s->flags &= ~(uint32_t)GB_TEXT_DECORATION_FOREGROUND;
        }
        break;
    case GB_TYPO_DECORATIONS:
        return decorations(reader, v, use, actual, &s->decoration, error);
    case GB_TYPO_DIRECTION: {
        static const char *const options[] = {"ltr", "rtl"};
        r = choice(v, options, 2, &n);
        flag = GB_TEXT_RTL;
        break;
    }
    case GB_TYPO_DECORATION_MODE: {
        static const char *const options[] = {"gaps", "through"};
        r = choice(v, options, 2, &n);
        flag = GB_TEXT_DECORATION_THROUGH;
        break;
    }
    case GB_TYPO_SLANT: {
        static const char *const options[] = {"normal", "italic", "oblique"};
        r = choice(v, options, 3, &s->slant);
        break;
    }
    case GB_TYPO_HINTING: {
        static const char *const options[] = {"none", "slight", "normal", "full"};
        r = choice(v, options, 4, &s->hinting);
        break;
    }
    case GB_TYPO_EDGING: {
        static const char *const options[] = {"none", "grayscale", "subpixel"};
        r = choice(v, options, 3, &s->edging);
        break;
    }
    case GB_TYPO_OPTICAL: {
        static const char *const options[] = {"none", "auto"};
        r = choice(v, options, 2, &s->optical_sizing);
        break;
    }
    case GB_TYPO_ALIGN: {
        static const char *const options[] = {"left", "right", "center", "justify", "start", "end"};
        r = choice(v, options, 6, &s->align);
        break;
    }
    case GB_TYPO_DECORATION_STYLE: {
        static const char *const options[] = {"solid", "double", "dotted", "dashed", "wavy"};
        r = choice(v, options, 5, &s->decoration_style);
        break;
    }
    case GB_TYPO_WEIGHT:
        if (v.kind == GB_CONFIG_STRING && equal(v.text, "normal"))
            s->weight = 400;
        else if (v.kind == GB_CONFIG_STRING && equal(v.text, "bold"))
            s->weight = 700;
        else
            r = integer(v, 1000, &s->weight);
        break;
    case GB_TYPO_WIDTH:
        r = integer(v, 9, &s->width);
        if (!r && !s->width)
            r = -ERANGE;
        break;
    case GB_TYPO_LINES:
        r = integer(v, UINT32_MAX, &s->lines);
        break;
    case GB_TYPO_PALETTE:
        r = integer(v, UINT16_MAX - 1, &s->palette);
        break;
    case GB_TYPO_FALLBACK:
    case GB_TYPO_SYNTHESIS:
    case GB_TYPO_SOFT_HYPHENS:
    case GB_TYPO_SUBPIXEL:
        if (v.kind != GB_CONFIG_BOOL)
            return -EINVAL;
        n = (uint32_t)v.bits;
        flag = f == GB_TYPO_FALLBACK       ? GB_TEXT_FALLBACK
               : f == GB_TYPO_SYNTHESIS    ? GB_TEXT_SYNTHESIS
               : f == GB_TYPO_SOFT_HYPHENS ? GB_TEXT_SOFT_HYPHENS
                                           : GB_TEXT_SUBPIXEL;
        break;
    case GB_TYPO_BASELINE:
    case GB_TYPO_SIZE:
    case GB_TYPO_LETTER_SPACING:
    case GB_TYPO_WORD_SPACING:
    case GB_TYPO_LINE_HEIGHT:
    case GB_TYPO_DECORATION_THICKNESS:
        if (f == GB_TYPO_LINE_HEIGHT && v.kind == GB_CONFIG_STRING && equal(v.text, "normal"))
            number_ = 0;
        else
            r = number(v, &number_);
        if (!r && (f == GB_TYPO_LINE_HEIGHT || f == GB_TYPO_DECORATION_THICKNESS) && number_ < 0)
            r = -ERANGE;
        if (!r && f == GB_TYPO_SIZE && number_ <= 0)
            r = -ERANGE;
        if (!r) {
            float *target = f == GB_TYPO_SIZE             ? &s->size
                            : f == GB_TYPO_BASELINE       ? &s->baseline_shift
                            : f == GB_TYPO_LETTER_SPACING ? &s->letter_spacing
                            : f == GB_TYPO_WORD_SPACING   ? &s->word_spacing
                            : f == GB_TYPO_LINE_HEIGHT    ? &s->line_height
                                                          : &s->decoration_thickness;
            *target = number_;
        }
        break;
    default:
        return -EINVAL;
    }
    if (!r && flag)
        s->flags = n ? s->flags | flag : s->flags & ~flag;
    return r;
}
/* Field copies are used only for explicit controls and inherited initialization.
 * Variable fields are always copied into this result's owned arena. */
static int copy_field(struct gb_typography *t, enum gb_typography_field f,
                      const struct gb_text_style *s)
{
    struct gb_text_style *d = &t->style;
    switch (f) {
    case GB_TYPO_FAMILY:
        return blob(t, 0, s->families);
    case GB_TYPO_LOCALE:
        return blob(t, 1, s->locale);
    case GB_TYPO_ELLIPSIS:
        return blob(t, 2, s->ellipsis);
    case GB_TYPO_FEATURES:
        return blob(t, 3, s->features);
    case GB_TYPO_VARIATIONS:
        return blob(t, 4, s->variations);
    case GB_TYPO_PALETTE_OVERRIDES:
        return blob(t, 5, s->palette_overrides);
#define COPY(member)                                                                               \
    do {                                                                                           \
        d->member = s->member;                                                                     \
        return 0;                                                                                  \
    } while (false)
    case GB_TYPO_BASELINE:
        COPY(baseline_shift);
    case GB_TYPO_SIZE:
        COPY(size);
    case GB_TYPO_DECORATION_COLOR:
        d->flags = (d->flags & ~(uint32_t)GB_TEXT_DECORATION_FOREGROUND) |
                   (s->flags & GB_TEXT_DECORATION_FOREGROUND);
        COPY(decoration_color);
    case GB_TYPO_DECORATION_STYLE:
        COPY(decoration_style);
    case GB_TYPO_DECORATION_THICKNESS:
        COPY(decoration_thickness);
    case GB_TYPO_DECORATIONS:
        COPY(decoration);
    case GB_TYPO_HINTING:
        COPY(hinting);
    case GB_TYPO_OPTICAL:
        COPY(optical_sizing);
    case GB_TYPO_PALETTE:
        COPY(palette);
    case GB_TYPO_SLANT:
        COPY(slant);
    case GB_TYPO_WEIGHT:
        COPY(weight);
    case GB_TYPO_WIDTH:
        COPY(width);
    case GB_TYPO_FOREGROUND:
        COPY(foreground);
    case GB_TYPO_LETTER_SPACING:
        COPY(letter_spacing);
    case GB_TYPO_LINE_HEIGHT:
        COPY(line_height);
    case GB_TYPO_LINES:
        COPY(lines);
    case GB_TYPO_ALIGN:
        COPY(align);
    case GB_TYPO_EDGING:
        COPY(edging);
    case GB_TYPO_WORD_SPACING:
        COPY(word_spacing);
#undef COPY
    default: {
        uint32_t flag = f == GB_TYPO_DIRECTION         ? GB_TEXT_RTL
                        : f == GB_TYPO_DECORATION_MODE ? GB_TEXT_DECORATION_THROUGH
                        : f == GB_TYPO_FALLBACK        ? GB_TEXT_FALLBACK
                        : f == GB_TYPO_SYNTHESIS       ? GB_TEXT_SYNTHESIS
                        : f == GB_TYPO_SOFT_HYPHENS    ? GB_TEXT_SOFT_HYPHENS
                                                       : GB_TEXT_SUBPIXEL;
        d->flags = (d->flags & ~flag) | (s->flags & flag);
        return 0;
    }
    }
}
static int control(const struct gb_style_reader *reader, struct gb_config_value v, uint32_t usage,
                   int *operation, struct gb_style_error *error)
{
    *operation = 0;
    if (v.kind != GB_CONFIG_TABLE || v.children.count != 1)
        return 0;
    struct gb_config_value child;
    uint32_t actual;
    int r = resolve(reader, v.children.first, &child, usage, &actual, error);
    if (r)
        return r;
    if (child.kind == GB_CONFIG_BOOL && child.bits)
        *operation = equal(child.key, "inherit")   ? 1
                     : equal(child.key, "initial") ? 2
                     : equal(child.key, "unset")   ? 3
                                                   : 0;
    return 0;
}
int gb_typography_prepare(struct gb_typography **out, const struct gb_style_reader *reader,
                          const struct gb_typography *parent, size_t budget,
                          struct gb_style_error *error)
{
    if (!out || !reader || !reader->declarations || !reader->get || !reader->property)
        return -EINVAL;
    if (error)
        *error = (struct gb_style_error){};
    if (parent && reader->declarations != parent->declarations)
        return failure(error, -EXDEV, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
    uint32_t count = reader->properties;
    size_t unknown, initial;
    if (ckd_mul(&unknown, (size_t)count, sizeof(uint32_t)) ||
        ckd_add(&initial, unknown, sizeof(struct gb_typography)))
        return -EOVERFLOW;
    if (initial > budget)
        return -ENOSPC;
    struct gb_typography *t = calloc(1, sizeof(*t));
    if (!t)
        return -ENOMEM;
    *t = (struct gb_typography){.declarations = reader->declarations,
                                .allocation = initial,
                                .budget = budget,
                                .unclaimed_capacity = count};
    gb_declarations_acquire(t->declarations);
    t->unclaimed = unknown ? malloc(unknown) : nullptr;
    int r = unknown && !t->unclaimed ? -ENOMEM : 0;
    struct gb_text_style defaults = gb_text_style_default();
    struct gb_linear_color default_fg = linear_from_argb(defaults.foreground);
    t->style = parent ? parent->style : defaults;
    t->fg_linear = parent ? parent->fg_linear : default_fg;
    t->fg_wide = parent ? parent->fg_wide : false;
    t->dec_linear = parent ? parent->dec_linear : (struct gb_linear_color){0, 0, 0, 0};
    t->dec_wide = parent ? parent->dec_wide : false;
    t->style.baseline_shift = defaults.baseline_shift;
    t->style.lines = defaults.lines;
    t->style.ellipsis = defaults.ellipsis;
    for (unsigned f = 0; f < GB_TYPO_COUNT; ++f)
        t->origins[f] = parent && inherited((enum gb_typography_field)f)
                            ? parent->origins[f]
                            : (struct gb_typography_origin){GB_SCHEMA_NONE, GB_SCHEMA_NONE};
    for (uint32_t i = 0; !r && i < count; ++i) {
        struct gb_style_value item;
        r = reader->property(reader->context, i, &item, error);
        if (r)
            break;
        uint32_t source = item.usage, actual = item.resolved;
        enum gb_typography_field f = field(item.value.key);
        if (f == GB_TYPO_COUNT) {
            t->unclaimed[t->unclaimed_count++] = source;
            continue;
        }
        struct gb_config_value v = item.value;
        int operation;
        r = control(reader, v, source, &operation, error);
        if (r)
            break;
        if (operation) {
            bool from_parent = operation == 1 || (operation == 3 && inherited(f));
            r = copy_field(t, f, from_parent && parent ? &parent->style : &defaults);
            if (!r && f == GB_TYPO_FOREGROUND) {
                t->fg_linear = from_parent && parent ? parent->fg_linear : default_fg;
                t->fg_wide = from_parent && parent ? parent->fg_wide : false;
            } else if (!r && f == GB_TYPO_DECORATION_COLOR) {
                t->dec_linear =
                    from_parent && parent ? parent->dec_linear : (struct gb_linear_color){0};
                t->dec_wide = from_parent && parent ? parent->dec_wide : false;
            }
        } else {
            r = apply(t, reader, f, v, source, actual, error);
        }
        t->origins[f] = (struct gb_typography_origin){source, actual};
        if (r && error && !error->error)
            failure(error, r, source, actual);
    }
    for (unsigned i = 0; !r && i < 6; ++i)
        if (!(t->spans_set & (1u << i)))
            r = blob(t, i, *span(&t->style, i));
    if (!r) {
        for (unsigned i = 0; i < 6; ++i)
            *span(&t->style, i) = (struct gb_bytes){
                t->lengths[i] ? t->bytes + t->offsets[i] : nullptr, t->lengths[i]};
        uint32_t bytes;
        r = gb_text_prefix_size(&t->style, &bytes);
    }
    if (r) {
        if (error && !error->error)
            failure(error, r, GB_SCHEMA_NONE, GB_SCHEMA_NONE);
        gb_typography_destroy(&t);
        return r;
    }
    *out = t;
    return 0;
}
static int cascade_value(const void *context, uint32_t handle, struct gb_style_value *out,
                         struct gb_style_error *error)
{
    const struct gb_style_cascade *cascade = context;
    struct gb_config_value original, value;
    int r = gb_config_get(gb_style_cascade_input(cascade), handle, &original);
    if (r)
        return failure(error, r, handle, handle);
    uint32_t resolved;
    r = gb_style_cascade_resolve(cascade, handle, &value, &resolved, error);
    if (r)
        return r;
    value.key = original.key;
    *out = (struct gb_style_value){.value = value, .usage = handle, .resolved = resolved};
    return 0;
}
static int cascade_property(const void *context, uint32_t ordinal, struct gb_style_value *value,
                            struct gb_style_error *error)
{
    uint32_t source, table;
    struct gb_bytes name;
    int r = gb_style_cascade_at(context, ordinal, &source, &table, &name);
    if (!r)
        r = cascade_value(context, source, value, error);
    return r ? r : gb_style_cascade_rank(context, ordinal, &value->precedence);
}
int gb_typography_create(struct gb_typography **out, struct gb_style_cascade *cascade,
                         const struct gb_typography *parent, size_t budget,
                         struct gb_style_error *error)
{
    if (!cascade)
        return -EINVAL;
    const struct gb_style_reader reader = {gb_style_cascade_declarations(cascade), cascade,
                                           gb_style_cascade_count(cascade), cascade_property,
                                           cascade_value};
    return gb_typography_prepare(out, &reader, parent, budget, error);
}
void gb_typography_destroy(struct gb_typography **out)
{
    if (!out || !*out)
        return;
    struct gb_typography *t = *out;
    gb_declarations_destroy(&t->declarations);
    free_sized(t->unclaimed, (size_t)t->unclaimed_capacity * sizeof(*t->unclaimed));
    free_sized(t->bytes, t->capacity);
    free_sized(t, sizeof(*t));
    *out = nullptr;
}
const struct gb_text_style *gb_typography_style(const struct gb_typography *t)
{
    return t ? &t->style : nullptr;
}
size_t gb_typography_allocation(const struct gb_typography *t)
{
    return t ? t->allocation : 0;
}
const uint32_t *gb_typography_unclaimed(const struct gb_typography *t, uint32_t *count)
{
    if (count)
        *count = t ? t->unclaimed_count : 0;
    return t ? t->unclaimed : nullptr;
}
int gb_typography_origin(const struct gb_typography *t, enum gb_typography_field f,
                         struct gb_typography_origin *origin)
{
    if (!t || !origin || f < 0 || f >= GB_TYPO_COUNT)
        return -EINVAL;
    *origin = t->origins[f];
    return 0;
}
void gb_typography_linear_colors(const struct gb_typography *t, struct gb_linear_color *fg,
                                 struct gb_linear_color *dec, bool *fg_wide, bool *dec_wide)
{
    if (fg)
        *fg = t ? t->fg_linear : (struct gb_linear_color){0};
    if (dec)
        *dec = t ? t->dec_linear : (struct gb_linear_color){0};
    if (fg_wide)
        *fg_wide = t ? t->fg_wide : false;
    if (dec_wide)
        *dec_wide = t ? t->dec_wide : false;
}
