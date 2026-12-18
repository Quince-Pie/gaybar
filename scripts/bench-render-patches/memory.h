#include <assert.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifdef GSP_TRACE_ALLOC
union tracked_header {
    struct {
        size_t size;
    } m;
    max_align_t align;
};
static size_t live_alloc_bytes, patch_peak_bytes, patch_alloc_calls, allocation_attempts,
    fail_on = SIZE_MAX;
static void *track_malloc(size_t n)
{
    if (allocation_attempts++ == fail_on || n > SIZE_MAX - sizeof(union tracked_header))
        return NULL;
    union tracked_header *p = malloc(sizeof(*p) + n);
    if (p) {
        p->m.size = n;
        live_alloc_bytes += n;
        if (live_alloc_bytes > patch_peak_bytes)
            patch_peak_bytes = live_alloc_bytes;
        patch_alloc_calls++;
    }
    return p ? p + 1 : NULL;
}
static void track_free(void *p)
{
    if (!p)
        return;
    union tracked_header *h = (union tracked_header *)p - 1;
    assert(live_alloc_bytes >= h->m.size);
    live_alloc_bytes -= h->m.size;
    free(h);
}
static void *track_calloc(size_t n, size_t z)
{
    if (z && n > SIZE_MAX / z)
        return NULL;
    void *p = track_malloc(n * z);
    if (p)
        memset(p, 0, n * z);
    return p;
}
static void *track_realloc(void *p, size_t n)
{
    if (!p)
        return track_malloc(n);
    union tracked_header *h = (union tracked_header *)p - 1;
    void *q = track_malloc(n);
    if (q) {
        memcpy(q, p, h->m.size < n ? h->m.size : n);
        track_free(p);
    }
    return q;
}
#define malloc track_malloc
#define calloc track_calloc
#define realloc track_realloc
#define free track_free
#endif
