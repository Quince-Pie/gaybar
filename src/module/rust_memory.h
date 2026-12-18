#ifndef GAYBAR_MODULE_RUST_MEMORY_H
#define GAYBAR_MODULE_RUST_MEMORY_H
#include <stddef.h>
/* Rust GlobalAlloc bridge to the C SDK's heap. Valid Rust Layout arguments;
 * buffers never leave this Wasm instance. One module invocation thread. */
void *gb_rust_allocate(size_t size, size_t alignment);
void *gb_rust_reallocate(void *pointer, size_t old, size_t size, size_t alignment);
void gb_rust_deallocate(void *pointer, size_t size, size_t alignment);
#endif
