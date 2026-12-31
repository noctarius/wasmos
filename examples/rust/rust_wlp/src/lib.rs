//! librustwlp.wlp - a shared library written in Rust
//! (docs/architecture/41-dynamic-libraries.md), loaded by the C main modules
//! rust_wlp_probe (fixed layout) and rust_wlp_pie (position-independent).
//!
//! It is a `dylink.0` side module like libdlprobe.wlp: core and alloc are
//! rebuilt position-independent with it (cargo -Zbuild-std), and fat LTO with
//! hidden default visibility leaves only the `#[no_mangle]` functions below
//! exported, so the module's GOT holds no entry for its own symbols.
//!
//! It exercises what a real Rust library depends on: a constructor run by the
//! loader, a mutable static kept in the link set's memory between calls, calls
//! into the main module directly and through function pointers in both
//! directions, a global allocator over libc.wlp's `malloc` (wasmos-libc-alloc)
//! for layouts within and beyond malloc's alignment, `alloc::vec::Vec` and
//! `alloc::string::String`, and `core::fmt` (integer, hexadecimal, padded and
//! floating-point formatting) through a trait object.
#![no_std]

extern crate alloc;

use alloc::boxed::Box;
use alloc::string::String;
use alloc::vec::Vec;
use core::fmt::Write;
use core::panic::PanicInfo;
use wasmos_libc_alloc::LibcAlloc;

unsafe extern "C" {
    // Defined by the main module.
    fn rust_wlp_scale(value: i32) -> i32;
}

/// libc.wlp's allocator (NEEDED), the one allocator of the link set (doc 41,
/// "The Link-Set Profile", rule 5).
#[global_allocator]
static ALLOCATOR: LibcAlloc = LibcAlloc;

#[panic_handler]
fn panic(_info: &PanicInfo) -> ! {
    core::arch::wasm32::unreachable()
}

/// Set by the constructor, from the main module: 0 until it has run.
static mut BASE: i32 = 0;
/// Calls of rustwlp_compute so far.
static mut CALLS: i32 = 0;

extern "C" fn rustwlp_init() {
    unsafe { BASE = rust_wlp_scale(20) };
}

/// The constructor: rustc lowers a function pointer in `.init_array` to an
/// LLVM global constructor, which wasm-ld calls from `__wasm_call_ctors`, the
/// export the loader runs before the main module's entry (doc 41,
/// "Initialisation").
#[used]
#[unsafe(link_section = ".init_array")]
static INIT: extern "C" fn() = rustwlp_init;

/// BASE + delta, scaled by the main module.
#[unsafe(no_mangle)]
pub extern "C" fn rustwlp_compute(delta: i32) -> i32 {
    unsafe {
        CALLS += 1;
        rust_wlp_scale(BASE + delta)
    }
}

/// Calls of rustwlp_compute so far: the library's data persists in the link
/// set's memory between calls.
#[unsafe(no_mangle)]
pub extern "C" fn rustwlp_calls() -> i32 {
    unsafe { CALLS }
}

/// f(x): a call through the link set's table into whichever module defines f.
#[unsafe(no_mangle)]
pub extern "C" fn rustwlp_apply(f: extern "C" fn(i32) -> i32, x: i32) -> i32 {
    f(x)
}

extern "C" fn twice_plus_base(v: i32) -> i32 {
    v + v + unsafe { BASE }
}

/// A pointer to a function of this library: its own table element.
#[unsafe(no_mangle)]
pub extern "C" fn rustwlp_local() -> extern "C" fn(i32) -> i32 {
    twice_plus_base
}

/// The squares 1..=n pushed into a Vec<u64> one at a time, so it is
/// reallocated as it grows, sorted
/// descending by a closure, and folded into sum + 1000 * first element:
/// n = 10 gives 385 + 100000.
#[unsafe(no_mangle)]
pub extern "C" fn rustwlp_squares(n: u32) -> u64 {
    let mut v: Vec<u64> = Vec::new();
    for i in 1..=u64::from(n) {
        v.push(i * i);
    }
    v.sort_unstable_by(|a, b| b.cmp(a));
    let first = v.first().copied().unwrap_or(0);
    v.iter().sum::<u64>() + 1000 * first
}

/// Formats `value` through core::fmt into a String (a `dyn Write` sink), then
/// copies it NUL-terminated into the caller's buffer of `cap` bytes. Returns
/// the formatted length, which may exceed `cap - 1` when the text was cut.
///
/// # Safety
/// `buf` points to `cap` writable bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rustwlp_format(buf: *mut u8, cap: usize, value: i32) -> usize {
    let mut text = String::new();
    {
        let sink: &mut dyn Write = &mut text;
        let _ = write!(
            sink,
            "{} {:#x} [{:>5}] {:.3}",
            value,
            value,
            value % 1000,
            f64::from(value) / 7.0
        );
    }
    if cap == 0 {
        return text.len();
    }
    let n = core::cmp::min(text.len(), cap - 1);
    unsafe {
        core::ptr::copy_nonoverlapping(text.as_ptr(), buf, n);
        buf.add(n).write(0);
    }
    text.len()
}

/// A layout libc's malloc aligns itself (16 bytes) and one beyond it.
#[repr(align(16))]
struct Align16(u64);
#[repr(align(64))]
struct Align64(u64);

/// Whether boxes of an Align16 and of an Align64 land on their alignment and
/// keep their values: bit 0 for the 16-byte one, which takes a malloc block
/// as it is, bit 1 for the 64-byte one, which takes an over-sized block
/// (wasmos-libc-alloc). 3 when both do.
#[unsafe(no_mangle)]
pub extern "C" fn rustwlp_aligned() -> u32 {
    let small = Box::new(Align16(0x1616));
    let large = Box::new(Align64(0x6464));
    // black_box: the compiler knows the alignment a Box promises and would
    // fold the checks, and the allocations with them.
    let small_at = core::hint::black_box(&*small as *const Align16 as usize);
    let large_at = core::hint::black_box(&*large as *const Align64 as usize);
    let small_ok = small_at.is_multiple_of(16) && small.0 == 0x1616;
    let large_ok = large_at.is_multiple_of(64) && large.0 == 0x6464;
    u32::from(small_ok) | (u32::from(large_ok) << 1)
}
