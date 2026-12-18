#include "key.h"
#include "error.h"
#include "utf8.h"
void gb_key_result_write(uint8_t *p, const struct gb_key_result *r)
{
    gb_put_u32(p, r->text.length);
    gb_put_u32(p + 4, (uint32_t)r->status);
    gb_put_u32(p + 8, r->keysym);
    gb_put_u32(p + 12, r->modifiers);
    gb_put_u32(p + 16, r->consumed);
    gb_put_u32(p + 20, r->base);
    gb_put_u32(p + 24, r->flags);
}
int gb_key_result_read(struct gb_bytes b, struct gb_key_result *out)
{
    if (!out || !b.data || b.length < GB_KEY_RESULT)
        return -GB_EPROTO;
    const uint8_t *p = b.data;
    uint32_t n = gb_get_u32(p);
    struct gb_key_result r = {gb_get_u32(p + 8),     gb_get_u32(p + 12), gb_get_u32(p + 16),
                              gb_get_u32(p + 20),    gb_get_u32(p + 24), (int32_t)gb_get_u32(p + 4),
                              {p + GB_KEY_RESULT, n}};
    if (n > b.length - GB_KEY_RESULT || r.status > 0 ||
        (r.status && (n || r.flags || r.modifiers || r.consumed || r.base || r.keysym)) ||
        (r.modifiers & ~63u) || (r.consumed & ~r.modifiers) || r.flags & ~3u || r.base > 0x10ffff ||
        (r.base >= 0xd800 && r.base <= 0xdfff) ||
        (n && gb_utf8_portable_prefix(r.text.data, n) != n))
        return -GB_EPROTO;
    *out = r;
    return 0;
}
