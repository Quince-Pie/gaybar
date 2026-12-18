//! The Rust codec and C provider SDK share the module's existing allocator.
//! Pointers never leave this Wasm instance; imports remain the SDK's imports.
use std::alloc::{GlobalAlloc, Layout};

struct ProviderAllocator;

unsafe extern "C" {
    fn gb_rust_allocate(size: usize, align: usize) -> *mut u8;
    fn gb_rust_deallocate(ptr: *mut u8, size: usize, align: usize);
    fn gb_rust_reallocate(ptr: *mut u8, old: usize, size: usize, align: usize) -> *mut u8;
}

unsafe impl GlobalAlloc for ProviderAllocator {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        unsafe { gb_rust_allocate(layout.size(), layout.align()) }
    }
    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
        unsafe { gb_rust_deallocate(ptr, layout.size(), layout.align()) }
    }
    unsafe fn realloc(&self, ptr: *mut u8, layout: Layout, size: usize) -> *mut u8 {
        unsafe { gb_rust_reallocate(ptr, layout.size(), size, layout.align()) }
    }
}

#[global_allocator]
static ALLOCATOR: ProviderAllocator = ProviderAllocator;
