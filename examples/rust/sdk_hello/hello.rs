//! sdk_hello (Rust) - the Rust driver's own smoke app.
//!
//! Plain `#![no_std]` Rust against the `wasmos` binding, built by the staged SDK
//! (scripts/sdk/BUILD.py) with no flags but -o and no linker.metadata of its own.
//!
//! `mod wasmos;` is the whole point: in tree an app reaches the binding with an
//! `#[path = "../../../src/libc/rust/wasmos.rs"]` escape, which an out-of-tree app
//! cannot write. The driver stages the binding as a sibling module instead --
//! wasmos.rs beside the app, and its own `pub mod coroutine;` child under
//! wasmos/ -- so a plain declaration resolves.
//!
//! The app also links a C source of its own, helper.c, which scripts/sdk/BUILD.py
//! hands to the driver with `-DSDK_HELLO_ANSWER=42 -DSDK_HELLO_C_HELPER` and
//! `-DSDK_HELLO_GREETING="from the C helper"`: the driver compiles it with the
//! SDK's clang and the caller's defines, one argument each, and the helper does
//! not compile without them.
//!
//! Deliberately minimal. The Rust binding's breadth is covered by
//! examples/rust/hello; what is under test here is the driver.
#![no_std]
#![no_main]

use core::panic::PanicInfo;
mod wasmos;

extern "C" {
    /// helper.c: the value of the SDK_HELLO_ANSWER define it was compiled with.
    fn sdk_hello_answer() -> i32;
    /// helper.c: the SDK_HELLO_GREETING string it was compiled with.
    fn sdk_hello_greeting() -> *const core::ffi::c_char;
}

#[panic_handler]
fn panic(_info: &PanicInfo) -> ! {
    loop {}
}

/// The binding's `wasmos_main` export calls this as `crate::main`. That is a plain
/// Rust call, not an FFI boundary, so the signature carries no `extern "C"` and no
/// `#[no_mangle]`: `&[&str]` has no C representation, and claiming the C ABI for it
/// is what `improper_ctypes_definitions` rejects. `args` is empty because the Rust
/// shim does not tokenize the spawn-info argument string yet (see docs/TASKS.md).
fn main(_args: &[&str]) -> i32 {
    let _ = wasmos::std::puts(b"Hello WASMOS from Rust via the SDK!\n");
    let answer = unsafe { sdk_hello_answer() };
    let greeting = unsafe { core::ffi::CStr::from_ptr(sdk_hello_greeting()) };
    let _ = wasmos::std::print(format_args!(
        "sdkrust: C helper answer={} greeting={}\n",
        answer,
        greeting.to_str().unwrap_or("?")
    ));
    0
}
