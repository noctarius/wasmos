//! dylink_rust - a Rust main module that takes the service runtime from
//! libsys.wlp and its heap from libc.wlp (docs/architecture/41-dynamic-libraries.md,
//! "Consumers in Other Languages"). It is a fixed-layout main module: the
//! libraries are placed in its library region, between its shadow stack and its
//! data.
//!
//! The runtime in libsys.wlp resumes a task and dispatches a continuation whose
//! functions are in this module, through the link set's table. libc.wlp's
//! allocator hands out a block of this module's heap, at or above the
//! __heap_base it was linked with, so above all of its data and bss, and the
//! module fills it without touching its own initialised data.
#![no_std]
#![no_main]

use core::ffi::c_void;
use core::panic::PanicInfo;
mod wasmos;

use wasmos::coroutine::{Continuation, Coroutine, Future, Runtime, TaskResult};

#[panic_handler]
fn panic(_info: &PanicInfo) -> ! {
    loop {}
}

unsafe extern "C" {
    fn malloc(size: usize) -> *mut u8;
    fn free(ptr: *mut u8);
    /// The linker's end of this module's data and bss: where its heap starts.
    static __heap_base: u8;
}

/// Initialised data of this module; libc.wlp's heap starts above it.
static mut CANARY: [u32; 4] = [0x1234_5678, 0x9abc_def0, 0x0f1e_2d3c, 0x4b5a_6978];

/// Larger than the library region, so a heap placed below this module's data
/// would reach it.
const BLOCK_SIZE: usize = 384 * 1024;

unsafe extern "C" fn count_to_three(user: *mut c_void, out: *mut usize) -> i32 {
    let steps = unsafe { &mut *(user as *mut u32) };
    *steps += 1;
    if *steps < 3 {
        return TaskResult::YIELDED;
    }
    unsafe { *out = 7 };
    TaskResult::COMPLETE
}

unsafe extern "C" fn times_six(_user: *mut c_void, value: usize, out: *mut usize) -> i32 {
    unsafe { *out = value * 6 };
    0
}

fn heap_leaves_data_intact() -> bool {
    let block = unsafe { malloc(BLOCK_SIZE) };
    if block.is_null() {
        return false;
    }
    let canary = core::ptr::addr_of!(CANARY);
    let above = block as usize >= core::ptr::addr_of!(__heap_base) as usize;
    if above {
        unsafe { core::ptr::write_bytes(block, 0xa5, BLOCK_SIZE) };
    }
    let seen = unsafe { core::ptr::read_volatile(canary) };
    unsafe { free(block) };
    above && seen == [0x1234_5678, 0x9abc_def0, 0x0f1e_2d3c, 0x4b5a_6978]
}

fn main(_args: &[&str]) -> i32 {
    let mut runtime = Runtime::new();
    let mut task = Coroutine::new();
    let mut then = Continuation::new();
    let mut steps: u32 = 0;
    runtime.init();
    let user = &mut steps as *mut u32 as *mut c_void;
    let done: *mut Future = match task.start(&mut runtime, count_to_three, user) {
        Some(future) => future,
        None => return 1,
    };
    let product: *mut Future = match unsafe { &mut *done }.then(
        &mut runtime,
        &mut then,
        Some(times_six),
        None,
        core::ptr::null_mut(),
    ) {
        Some(future) => future,
        None => return 1,
    };
    let _ = runtime.run();
    let value = match unsafe { &*product }.poll() {
        Some(Ok(value)) => value,
        Some(Err(_)) => 0,
        None => {
            let _ = wasmos::std::puts(b"dylink_rust: not settled\n");
            return 1;
        }
    };
    let heap = if heap_leaves_data_intact() {
        "ok"
    } else {
        "clobbered"
    };
    let _ = wasmos::std::printf(format_args!(
        "dylink_rust: {} {} heap {}\n",
        steps, value, heap
    ));
    0
}
