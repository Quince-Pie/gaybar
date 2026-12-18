#include "source/content.h"
#include <assert.h>
#include <stdbool.h>
#include <stdckdint.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool deny_growth;
static void *checked_calloc(size_t count, size_t size)
{
    return deny_growth ? NULL : calloc(count, size);
}
#define calloc checked_calloc
#include "header_under_test.h"
#undef calloc

/* A shared hash prefix intentionally puts many distinct witnesses in the same
 * probe chain. Full identity and logical source length must disambiguate them. */
static struct gb_content_id key(unsigned index)
{
    struct gb_content_id id = {.size = 4096 + index % 13};
    id.bytes[0] = (unsigned char)(index % 4);
    memcpy(id.bytes + 12, &index, sizeof(index));
    return id;
}

int main(void)
{
    struct checked_headers h = {};
    struct gb_content_id origin = key(0), resized = origin, edited = origin;
    ++resized.size;
    edited.bytes[31] ^= 1;
    assert(!find_header(&h, &origin)->size);
    remember_header(&h, origin);
    assert(find_header(&h, &origin)->size == origin.size);
    assert(!find_header(&h, &resized)->size && !find_header(&h, &edited)->size);
    resized.size |= header_direct;
    remember_header(&h, resized);
    struct gb_content_id plain = resized;
    plain.size &= ~header_direct;
    assert(find_header(&h, &plain)->size == resized.size);
    assert(find_header(&h, &origin)->size == origin.size);
    remember_header(&h, edited);
    for (unsigned i = 1; i < 1280; ++i) {
        struct gb_content_id id = key(i);
        assert(!find_header(&h, &id)->size);
        if (i % 5 == 0)
            id.size |= header_direct;
        remember_header(&h, id);
    }
    assert(h.count == 1282 && h.capacity >= h.count && h.grown);
    for (unsigned i = 1280; i-- > 0;) {
        struct gb_content_id id = key(i);
        uint64_t expected = id.size | ((i && i % 5 == 0) ? header_direct : 0);
        assert(find_header(&h, &id)->size == expected);
    }
    size_t bytes = h.capacity * sizeof(*h.grown);
    free(h.grown);
    h = (struct checked_headers){};
    for (unsigned i = 0; i < INLINE_HEADERS - INLINE_HEADERS / 4; ++i)
        remember_header(&h, key(i));
    deny_growth = true;
    struct gb_content_id skipped = key(5000);
    remember_header(&h, skipped);
    assert(h.saturated && !h.grown && !find_header(&h, &skipped)->size);
    for (unsigned i = 0; i < h.count; ++i) {
        struct gb_content_id id = key(i);
        assert(find_header(&h, &id)->size == id.size);
    }
    printf("header witness lookup, collision, growth and failure counters passed; %zu-byte "
           "entries, %zu heap bytes at 1282 keys\n",
           sizeof(struct gb_content_id), bytes);
}
