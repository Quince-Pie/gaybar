#ifndef GAYBAR_PROTOCOL_PREEDIT_H
#define GAYBAR_PROTOCOL_PREEDIT_H
#include "value.h"
#include "worker/wire.h"
#ifdef __cplusplus
extern "C" {
#endif
enum {
    GB_PREEDIT_MAGIC = 0x314d4947, /* GIM1 */
    GB_PREEDIT_HEADER = 32,
    GB_PREEDIT_RUN = 12,
    GB_PREEDIT_WHOLE = 1,
    GB_PREEDIT_SELECTION = 2,
    GB_PREEDIT_PREDICTION = 4,
    GB_PREEDIT_PREFIX = 8,
    GB_PREEDIT_SUFFIX = 16,
    GB_PREEDIT_SPELLING = 32,
    GB_PREEDIT_ERROR = 64,
    GB_PREEDIT_CURSOR_RANGE = 128
};
/* Canonical nonempty UTF-8, maximal style runs with exclusive UTF-8 and UTF-16
 * ends. The original directed cursor and its UTF-16 projection are retained.
 * Both endpoints -1 denotes a hidden cursor. An empty composition has no image. */
struct gb_preedit_view {
    struct gb_bytes image, text;
    const uint8_t *runs;
    uint32_t count;
    int32_t begin, end, begin16, end16;
};
int gb_preedit_open(struct gb_bytes bytes, struct gb_preedit_view *out);
#ifdef __cplusplus
}
#endif
#endif
