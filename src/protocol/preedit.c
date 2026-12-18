#include "preedit.h"
#include "error.h"
#include "utf8.h"

int gb_preedit_open(struct gb_bytes b, struct gb_preedit_view *out)
{
    if (!out || !b.data || b.length < GB_PREEDIT_HEADER || gb_get_u32(b.data) != GB_PREEDIT_MAGIC ||
        gb_get_u32(b.data + 4) != b.length)
        return -GB_EPROTO;
    const uint8_t *p = b.data;
    uint32_t len = gb_get_u32(p + 8), n = gb_get_u32(p + 12),
             remaining = b.length - GB_PREEDIT_HEADER;
    if (!len || len > INT32_MAX || len > remaining || !n || n > len ||
        (uint64_t)n * GB_PREEDIT_RUN != remaining - len)
        return -GB_EPROTO;
    struct gb_preedit_view v = {b,
                                {p + b.length - len, len},
                                p + GB_PREEDIT_HEADER,
                                n,
                                (int32_t)gb_get_u32(p + 16),
                                (int32_t)gb_get_u32(p + 20),
                                (int32_t)gb_get_u32(p + 24),
                                (int32_t)gb_get_u32(p + 28)};
    if ((v.begin < 0 || v.end < 0) &&
        (v.begin != -1 || v.end != -1 || v.begin16 != -1 || v.end16 != -1))
        return -GB_EPROTO;
    if (v.begin > (int32_t)len || v.end > (int32_t)len)
        return -GB_EPROTO;
    uint32_t pos = 0, units = 0, prev = UINT32_MAX;
    int32_t a = -1, z = -1;
    for (uint32_t i = 0; i < n; ++i) {
        const uint8_t *run = v.runs + i * GB_PREEDIT_RUN;
        uint32_t end = gb_get_u32(run), mask = gb_get_u32(run + 8);
        if (end <= pos || end > len || mask > 255 || mask == prev)
            return -GB_EPROTO;
        int32_t low = v.begin < v.end ? v.begin : v.end, high = v.begin > v.end ? v.begin : v.end;
        bool range = low >= 0 && (int32_t)pos >= low && (int32_t)pos < high;
        if (range != ((mask & GB_PREEDIT_CURSOR_RANGE) != 0) ||
            (low != high && (((int32_t)pos < low && low < (int32_t)end) ||
                             ((int32_t)pos < high && high < (int32_t)end))))
            return -GB_EPROTO;
        while (pos < end) {
            if (pos == (uint32_t)v.begin)
                a = (int32_t)units;
            if (pos == (uint32_t)v.end)
                z = (int32_t)units;
            uint32_t width = gb_utf8_scalar(v.text.data + pos, end - pos);
            if (!width || v.text.data[pos] == 0)
                return -GB_EPROTO;
            pos += width;
            units += 1u + (width == 4);
        }
        if (gb_get_u32(run + 4) != units)
            return -GB_EPROTO;
        prev = mask;
    }
    if (pos == (uint32_t)v.begin)
        a = (int32_t)units;
    if (pos == (uint32_t)v.end)
        z = (int32_t)units;
    if (pos != len || a != v.begin16 || z != v.end16 || (v.begin >= 0 && (a < 0 || z < 0)))
        return -GB_EPROTO;
    *out = v;
    return 0;
}
