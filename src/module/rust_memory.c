#define _POSIX_C_SOURCE 200809L
#include "rust_memory.h"
#include <stdlib.h>
#include <string.h>

void *gb_rust_allocate(size_t size, size_t alignment)
{
    void *pointer;
    if (alignment <= alignof(max_align_t))
        pointer = malloc(size ? size : 1);
    else if (posix_memalign(&pointer, alignment, size ? size : 1))
        pointer = nullptr;
    return pointer;
}
void gb_rust_deallocate(void *pointer, size_t size, size_t alignment)
{
    (void)alignment;
    (void)size;
    free(pointer);
}
void *gb_rust_reallocate(void *pointer, size_t old, size_t size, size_t alignment)
{
    if (alignment <= alignof(max_align_t))
        return realloc(pointer, size ? size : 1);
    void *next = gb_rust_allocate(size, alignment);
    if (next) {
        memcpy(next, pointer, old < size ? old : size);
        gb_rust_deallocate(pointer, old, alignment);
    }
    return next;
}
