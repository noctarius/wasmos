//! The global allocator of a Rust library in a WASMOS link set: libc's
//! `malloc`, `calloc`, `realloc` and `free`, the one allocator of the link set
//! (docs/architecture/41-dynamic-libraries.md, "The Link-Set Profile", rule
//! 5). On WASMOS the functions bind to libc.wlp, which the library NEEDS; a
//! native build of the crate (a host oracle) binds them to the host's C
//! library.
//!
//! A crate installs it with
//! `#[global_allocator] static ALLOCATOR: LibcAlloc = LibcAlloc;`.
#![no_std]

use core::alloc::{GlobalAlloc, Layout};

unsafe extern "C" {
    fn malloc(size: usize) -> *mut u8;
    fn calloc(count: usize, size: usize) -> *mut u8;
    fn free(ptr: *mut u8);
    fn realloc(ptr: *mut u8, size: usize) -> *mut u8;
}

/// The alignment of every block libc's allocator returns: alignof(max_align_t),
/// 16 on wasm32 (HEAP_ALIGN, src/libc/src/stdlib.c) and on the 64-bit hosts a
/// native build runs on.
pub const MALLOC_ALIGN: usize = 16;

/// The allocator. A layout aligned to at most MALLOC_ALIGN is one libc block.
/// A layout aligned beyond it takes `size + align` bytes from `malloc`, and
/// the block's address is kept in the word below the aligned pointer handed
/// out, which `dealloc` frees. libc has no aligned allocation function.
pub struct LibcAlloc;

impl LibcAlloc {
    unsafe fn alloc_over_aligned(layout: Layout) -> *mut u8 {
        let Some(total) = layout.size().checked_add(layout.align()) else {
            return core::ptr::null_mut();
        };
        let block = unsafe { malloc(total) };
        if block.is_null() {
            return block;
        }
        // At least one word above the block's start, so the word below the
        // aligned pointer lies inside the block.
        let start = block as usize + core::mem::size_of::<usize>();
        let aligned = (start + layout.align() - 1) & !(layout.align() - 1);
        let ptr = aligned as *mut u8;
        unsafe { (ptr as *mut usize).sub(1).write(block as usize) };
        ptr
    }
}

unsafe impl GlobalAlloc for LibcAlloc {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        if layout.align() <= MALLOC_ALIGN {
            unsafe { malloc(layout.size()) }
        } else {
            unsafe { Self::alloc_over_aligned(layout) }
        }
    }

    /// Zeroed memory from `calloc`. LLVM folds `malloc` followed by a clear
    /// into `calloc` at higher optimisation levels, so routing it there keeps
    /// a library's imports the same whatever its profile.
    unsafe fn alloc_zeroed(&self, layout: Layout) -> *mut u8 {
        if layout.align() <= MALLOC_ALIGN {
            return unsafe { calloc(1, layout.size()) };
        }
        let ptr = unsafe { Self::alloc_over_aligned(layout) };
        if !ptr.is_null() {
            unsafe { core::ptr::write_bytes(ptr, 0, layout.size()) };
        }
        ptr
    }

    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
        if layout.align() <= MALLOC_ALIGN {
            unsafe { free(ptr) };
        } else {
            unsafe { free((ptr as *mut usize).sub(1).read() as *mut u8) };
        }
    }

    unsafe fn realloc(&self, ptr: *mut u8, layout: Layout, new_size: usize) -> *mut u8 {
        if layout.align() <= MALLOC_ALIGN {
            return unsafe { realloc(ptr, new_size) };
        }
        let new_layout = unsafe { Layout::from_size_align_unchecked(new_size, layout.align()) };
        let new_ptr = unsafe { Self::alloc_over_aligned(new_layout) };
        if !new_ptr.is_null() {
            let n = core::cmp::min(layout.size(), new_size);
            unsafe { core::ptr::copy_nonoverlapping(ptr, new_ptr, n) };
            unsafe { self.dealloc(ptr, layout) };
        }
        new_ptr
    }
}
