#include "text.h"
#include "api.h"
#include "protocol/utf8.h"
#include "worker/wire.h"
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <string.h>

static const uint8_t default_family[] = {10,  0,   0,   0,   's', 'a', 'n',
                                         's', '-', 's', 'e', 'r', 'i', 'f'};
struct gb_text_style gb_text_style_default(void)
{
    return (struct gb_text_style){.size = 13,
                                  .decoration_thickness = 1,
                                  .foreground = UINT32_C(0xfff1f1f1),
                                  .weight = 400,
                                  .width = 5,
                                  .hinting = 1,
                                  .edging = 1,
                                  .align = 4,
                                  .flags = GB_TEXT_SUBPIXEL | GB_TEXT_DECORATION_FOREGROUND |
                                           GB_TEXT_FALLBACK | GB_TEXT_SOFT_HYPHENS,
                                  .families = {default_family, sizeof(default_family)},
                                  .locale = GB_BYTES_LITERAL("und"),
                                  .ellipsis = GB_BYTES_LITERAL("\xe2\x80\xa6")};
}
static float get_float(const uint8_t *p)
{
    uint32_t bits = gb_get_u32(p);
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}
static void put_float(uint8_t *p, float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    gb_put_u32(p, bits);
}
static bool text_valid(struct gb_bytes bytes, bool identifier)
{
    return !bytes.length || (bytes.data && (!identifier || !memchr(bytes.data, 0, bytes.length)) &&
                             gb_utf8_portable_prefix(bytes.data, bytes.length) == bytes.length);
}
static bool tag_valid(uint32_t tag)
{
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t c = tag & 255;
        if (c < 32 || c > 126)
            return false;
        tag >>= 8;
    }
    return true;
}
static int scalars(const struct gb_text_style *s)
{
    return !s || !isfinite(s->size) || s->size <= 0 || !isfinite(s->letter_spacing) ||
                   !isfinite(s->word_spacing) || !isfinite(s->line_height) || s->line_height < 0 ||
                   !isfinite(s->baseline_shift) || !isfinite(s->decoration_thickness) ||
                   s->decoration_thickness < 0 || s->weight > 1000 || s->width < 1 ||
                   s->width > 9 || s->slant > 2 || s->hinting > 3 ||
                   s->edging > GB_TEXT_EDGING_SUBPIXEL || s->align > 5 ||
                   (s->flags & ~(uint32_t)GB_TEXT_FLAGS) || s->decoration > 7 ||
                   s->decoration_style > 4 || s->palette >= UINT16_MAX || s->optical_sizing > 1
               ? -EINVAL
               : 0;
}
static int prefix_size(const struct gb_text_style *s, uint32_t header, uint32_t *length)
{
    if (!length || scalars(s))
        return -EINVAL;
    if (!text_valid(s->locale, true) || !text_valid(s->ellipsis, false) ||
        (s->families.length && !s->families.data))
        return -EILSEQ;
    for (uint32_t at = 0; at < s->families.length;) {
        if (s->families.length - at < 4)
            return -EPROTO;
        uint32_t n = gb_get_u32(s->families.data + at);
        at += 4;
        if (!n || n > s->families.length - at ||
            !text_valid((struct gb_bytes){s->families.data + at, n}, true))
            return -EILSEQ;
        at += n;
    }
    struct gb_bytes arrays[] = {s->features, s->variations, s->palette_overrides};
    for (unsigned a = 0; a < 3; ++a) {
        struct gb_bytes array = arrays[a];
        if (array.length % 8 || (array.length && !array.data))
            return -EPROTO;
        uint32_t previous = 0;
        for (uint32_t at = 0; at < array.length; at += 8) {
            uint32_t key = gb_get_u32(array.data + at), value = gb_get_u32(array.data + at + 4);
            if ((at && key <= previous) || (a < 2 && !tag_valid(key)) ||
                (a == 0 && value > INT32_MAX) ||
                (a == 1 && !isfinite(get_float(array.data + at + 4))) ||
                (a == 2 && key >= UINT16_MAX))
                return -EINVAL;
            previous = key;
        }
    }
    uint64_t size = (uint64_t)header + s->families.length + s->locale.length + s->ellipsis.length +
                    s->features.length + s->variations.length + s->palette_overrides.length;
    if (size > UINT32_MAX)
        return -EOVERFLOW;
    *length = (uint32_t)size;
    return 0;
}
int gb_text_prefix_size(const struct gb_text_style *style, uint32_t *length)
{
    return prefix_size(style, GB_RENDER_HEADER, length);
}
int gb_text_profile_size(const struct gb_text_style *style, uint32_t *length)
{
    return prefix_size(style, GB_TEXT_PROFILE_HEADER, length);
}
static bool overlap(const void *a, size_t an, const void *b, size_t bn)
{
    uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
    return an && bn && (x <= y ? y - x < an : x - y < bn);
}
static int write_prefix(const struct gb_text_style *s, uint32_t text_bytes, uint8_t *out,
                        uint32_t capacity, uint32_t *length, bool profile)
{
    uint32_t size;
    uint32_t header = profile ? GB_TEXT_PROFILE_HEADER : GB_RENDER_HEADER;
    int r = prefix_size(s, header, &size);
    if (r)
        return r;
    if (!out || !length)
        return -EINVAL;
    if (text_bytes > UINT32_MAX - size)
        return -EOVERFLOW;
    if (size > capacity)
        return -ENOSPC;
    struct gb_bytes spans[] = {s->families, s->locale,     s->ellipsis,
                               s->features, s->variations, s->palette_overrides};
    if (overlap(out, size, s, sizeof(*s)) || overlap(out, size, length, sizeof(*length)))
        return -EINVAL;
    for (unsigned i = 0; i < 6; ++i)
        if (overlap(out, size, spans[i].data, spans[i].length) ||
            overlap(length, sizeof(*length), spans[i].data, spans[i].length))
            return -EINVAL;
    if (overlap(length, sizeof(*length), s, sizeof(*s)))
        return -EINVAL;
    memset(out, 0, header);
    gb_put_u32(out, profile ? GB_TEXT_PROFILE : GB_RENDER_TEXT);
    gb_put_u32(out + 4, size + text_bytes);
    uint8_t *first = out + (profile ? 8 : 48), *names = out + (profile ? 16 : 60),
            *rest = out + (profile ? 24 : 72);
    gb_put_u32(first, s->foreground);
    put_float(first + 4, s->size);
    gb_put_u32(names, s->families.length);
    gb_put_u32(names + 4, s->locale.length);
    if (!profile)
        gb_put_u32(out + 68, text_bytes);
    gb_put_u32(rest, s->flags);
    gb_put_u32(rest + 4, s->lines);
    gb_put_u32(rest + 8, s->weight);
    gb_put_u32(rest + 12, s->width);
    gb_put_u32(rest + 16, s->slant);
    gb_put_u32(rest + 20, s->hinting);
    gb_put_u32(rest + 24, s->edging);
    gb_put_u32(rest + 28, s->align);
    put_float(rest + 32, s->letter_spacing);
    put_float(rest + 36, s->word_spacing);
    put_float(rest + 40, s->line_height);
    put_float(rest + 44, s->baseline_shift);
    gb_put_u32(rest + 48, s->features.length / 8);
    gb_put_u32(rest + 52, s->variations.length / 8);
    gb_put_u32(rest + 56, s->palette);
    gb_put_u32(rest + 60, s->palette_overrides.length / 8);
    gb_put_u32(rest + 64, s->ellipsis.length);
    gb_put_u32(rest + 68, s->decoration);
    gb_put_u32(rest + 72, s->decoration_style);
    gb_put_u32(rest + 76, s->decoration_color);
    put_float(rest + 80, s->decoration_thickness);
    gb_put_u32(rest + 84, s->optical_sizing);
    uint32_t at = header;
    for (unsigned i = 0; i < 6; ++i) {
        if (spans[i].length)
            memcpy(out + at, spans[i].data, spans[i].length);
        at += spans[i].length;
    }
    *length = size;
    return 0;
}
int gb_text_prefix_write(const struct gb_text_style *s, uint32_t text_bytes, uint8_t *out,
                         uint32_t capacity, uint32_t *length)
{
    return write_prefix(s, text_bytes, out, capacity, length, false);
}
int gb_text_geometry_resolve(struct gb_text_geometry *g)
{
    if (!g || !g->identity || !gb_scale_canonical(g->scale) || g->stride % 4 ||
        !isfinite(g->padding) || g->padding < 0)
        return -EINVAL;
    uint32_t w = gb_scale_extent(g->scale, g->width), h = gb_scale_extent(g->scale, g->height);
    if (!w || !h || w > g->stride / 4)
        return -EINVAL;
    g->pixel_width = w;
    g->pixel_height = h;
    return 0;
}
int gb_text_geometry_validate(const struct gb_text_geometry *g)
{
    if (!g)
        return -EINVAL;
    struct gb_text_geometry derived = *g;
    int r = gb_text_geometry_resolve(&derived);
    return r || derived.pixel_width != g->pixel_width || derived.pixel_height != g->pixel_height
               ? -EINVAL
               : 0;
}
int gb_text_place(uint8_t *header, const struct gb_text_geometry *g)
{
    if (!header || gb_text_geometry_validate(g) || gb_get_u32(header) != GB_RENDER_TEXT)
        return -EINVAL;
    struct gb_text_geometry copy = *g;
    g = &copy;
    gb_put_u64(header + 8, g->offset);
    gb_put_u64(header + 16, g->identity);
    gb_put_u32(header + 24, g->width);
    gb_put_u32(header + 28, g->height);
    gb_put_u64(header + 32, g->scale);
    gb_put_u32(header + 40, g->stride);
    gb_put_u32(header + 44, g->background);
    put_float(header + 56, g->padding);
    return 0;
}
int gb_text_place_subpixel(uint8_t *header, uint32_t subpixel)
{
    if (!header || gb_get_u32(header) != GB_RENDER_TEXT || subpixel > GB_SUBPIXEL_VERTICAL_BGR)
        return -EINVAL;
    header[157] = (uint8_t)(subpixel + 1u);
    return 0;
}
bool gb_text_header_subpixel(const uint8_t *header, uint32_t *out)
{
    if (!header || gb_get_u32(header) != GB_RENDER_TEXT || !header[157] ||
        header[157] > GB_SUBPIXEL_VERTICAL_BGR + 1u)
        return false;
    if (out)
        *out = (uint32_t)(header[157] - 1u);
    return true;
}
int gb_text_profile_write(const struct gb_text_style *style, uint8_t *output, uint32_t capacity,
                          uint32_t *length)
{
    return write_prefix(style, 0, output, capacity, length, true);
}
int gb_text_run_validate(const struct gb_text_run *run)
{
    if (!run || !run->identity || (run->text.length && !run->text.data))
        return -EINVAL;
    struct gb_text_style style;
    int result = gb_text_profile_decode(run->profile, &style);
    if (result)
        return result;
    uint32_t prefix;
    result = gb_text_profile_size(&style, &prefix);
    if (result)
        return result;
    return !run->text.length ||
                   gb_utf8_portable_prefix(run->text.data, run->text.length) == run->text.length
               ? 0
               : -EILSEQ;
}
static int decode_style(const uint8_t *first, const uint8_t *names, const uint8_t *rest,
                        const uint8_t *bytes, uint32_t length, uint32_t text_bytes,
                        bool allow_subpixel_tag, struct gb_text_style *s, struct gb_bytes *text)
{
    uint32_t raw_opt = gb_get_u32(rest + 84);
    if (allow_subpixel_tag &&
        ((raw_opt >> 16) != 0 || ((raw_opt >> 8) & 0xffu) > GB_SUBPIXEL_VERTICAL_BGR + 1u))
        return -EINVAL;
    struct gb_text_style value = {.size = get_float(first + 4),
                                  .foreground = gb_get_u32(first),
                                  .flags = gb_get_u32(rest),
                                  .lines = gb_get_u32(rest + 4),
                                  .weight = gb_get_u32(rest + 8),
                                  .width = gb_get_u32(rest + 12),
                                  .slant = gb_get_u32(rest + 16),
                                  .hinting = gb_get_u32(rest + 20),
                                  .edging = gb_get_u32(rest + 24),
                                  .align = gb_get_u32(rest + 28),
                                  .letter_spacing = get_float(rest + 32),
                                  .word_spacing = get_float(rest + 36),
                                  .line_height = get_float(rest + 40),
                                  .baseline_shift = get_float(rest + 44),
                                  .palette = gb_get_u32(rest + 56),
                                  .decoration = gb_get_u32(rest + 68),
                                  .decoration_style = gb_get_u32(rest + 72),
                                  .decoration_color = gb_get_u32(rest + 76),
                                  .decoration_thickness = get_float(rest + 80),
                                  .optical_sizing =
                                      allow_subpixel_tag ? (raw_opt & 0xffu) : raw_opt};
    if (scalars(&value))
        return -EINVAL;
    uint64_t sizes[] = {gb_get_u32(names),
                        gb_get_u32(names + 4),
                        gb_get_u32(rest + 64),
                        (uint64_t)gb_get_u32(rest + 48) * 8,
                        (uint64_t)gb_get_u32(rest + 52) * 8,
                        (uint64_t)gb_get_u32(rest + 60) * 8,
                        text_bytes};
    struct gb_bytes spans[7];
    uint32_t at = 0;
    for (unsigned i = 0; i < 7; ++i) {
        if (sizes[i] > length - at)
            return -EPROTO;
        spans[i] = (struct gb_bytes){bytes + at, (uint32_t)sizes[i]};
        at += (uint32_t)sizes[i];
    }
    if (at != length)
        return -EPROTO;
    value.families = spans[0];
    value.locale = spans[1];
    value.ellipsis = spans[2];
    value.features = spans[3];
    value.variations = spans[4];
    value.palette_overrides = spans[5];
    *s = value;
    *text = spans[6];
    return 0;
}
int gb_text_decode(const uint8_t *bytes, uint32_t length, struct gb_text_style *s,
                   struct gb_text_geometry *g, struct gb_bytes *text)
{
    if (!bytes || !s || !g || !text || length < GB_RENDER_HEADER ||
        gb_get_u32(bytes) != GB_RENDER_TEXT || gb_get_u32(bytes + 4) != length)
        return -EPROTO;
    if (overlap(s, sizeof(*s), bytes, length) || overlap(g, sizeof(*g), bytes, length) ||
        overlap(text, sizeof(*text), bytes, length) || overlap(s, sizeof(*s), g, sizeof(*g)) ||
        overlap(s, sizeof(*s), text, sizeof(*text)) || overlap(g, sizeof(*g), text, sizeof(*text)))
        return -EINVAL;
    struct gb_text_geometry place = {.offset = gb_get_u64(bytes + 8),
                                     .identity = gb_get_u64(bytes + 16),
                                     .width = gb_get_u32(bytes + 24),
                                     .height = gb_get_u32(bytes + 28),
                                     .scale = gb_get_u64(bytes + 32),
                                     .stride = gb_get_u32(bytes + 40),
                                     .background = gb_get_u32(bytes + 44),
                                     .padding = get_float(bytes + 56)};
    if (gb_text_geometry_resolve(&place))
        return -EINVAL;
    int result = decode_style(bytes + 48, bytes + 60, bytes + 72, bytes + GB_RENDER_HEADER,
                              length - GB_RENDER_HEADER, gb_get_u32(bytes + 68), true, s, text);
    if (!result)
        *g = place;
    return result;
}
int gb_text_profile_decode(struct gb_bytes profile, struct gb_text_style *output)
{
    if (!output || overlap(output, sizeof(*output), profile.data, profile.length))
        return -EINVAL;
    const uint8_t *bytes = profile.data;
    if (!bytes || profile.length < GB_TEXT_PROFILE_HEADER || gb_get_u32(bytes) != GB_TEXT_PROFILE ||
        gb_get_u32(bytes + 4) != profile.length)
        return -EPROTO;
    struct gb_bytes text;
    return decode_style(bytes + 8, bytes + 16, bytes + 24, bytes + GB_TEXT_PROFILE_HEADER,
                        profile.length - GB_TEXT_PROFILE_HEADER, 0, false, output, &text);
}
