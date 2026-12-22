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
//!
//! It takes CBOR and vector images from libcbor.wlp and libvg.wlp as well,
//! through the SDK's bindings: a map written with libcbor's writer reads back
//! by key, and an 8x4 SVG rectangle measures 8 x 4 and rasterizes opaque red.
#![no_std]
#![no_main]

use core::ffi::c_void;
use core::panic::PanicInfo;
mod wasmos;

use wasmos::coroutine::{Continuation, Coroutine, Future, Runtime, TaskResult};
use wasmos::{libcbor, libvg};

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

/// Writes {"n": 42, "s": "hi"} and reads both values back by key into `n` and
/// `text`, returning the first failing call's code and the text's length.
fn cbor_round_trip(n: &mut u64, text: &mut [u8; 8]) -> (i32, u32) {
    let mut writer: *mut libcbor::Writer = core::ptr::null_mut();
    let mut reader: *mut libcbor::Reader = core::ptr::null_mut();
    let mut len: u32 = 0;
    let mut rc = unsafe { libcbor::wasmos_cbor_writer_new(&mut writer) };
    unsafe {
        if rc == 0 {
            rc = libcbor::wasmos_cbor_writer_begin_map(writer, 2);
        }
        if rc == 0 {
            rc = libcbor::wasmos_cbor_writer_put_text(writer, b"n".as_ptr(), 1);
        }
        if rc == 0 {
            rc = libcbor::wasmos_cbor_writer_put_uint(writer, 42);
        }
        if rc == 0 {
            rc = libcbor::wasmos_cbor_writer_put_text(writer, b"s".as_ptr(), 1);
        }
        if rc == 0 {
            rc = libcbor::wasmos_cbor_writer_put_text(writer, b"hi".as_ptr(), 2);
        }
        if rc == 0 {
            rc = libcbor::wasmos_cbor_writer_end(writer);
        }
        let mut data: *const u8 = core::ptr::null();
        if rc == 0 {
            rc = libcbor::wasmos_cbor_writer_data(writer, &mut data, &mut len);
        }
        if rc == 0 {
            rc = libcbor::wasmos_cbor_reader_new(data, len, &mut reader);
        }
        if rc == 0 {
            rc = libcbor::wasmos_cbor_reader_enter(reader);
        }
        if rc == 0 {
            rc = libcbor::wasmos_cbor_reader_find(reader, b"s".as_ptr(), 1);
        }
        if rc == 0 {
            rc = libcbor::wasmos_cbor_reader_get_text(
                reader,
                text.as_mut_ptr(),
                text.len() as u32,
                &mut len,
            );
        }
        if rc == 0 {
            rc = libcbor::wasmos_cbor_reader_find(reader, b"n".as_ptr(), 1);
        }
        if rc == 0 {
            rc = libcbor::wasmos_cbor_reader_get_uint(reader, n);
        }
        if rc == 0 {
            rc = libcbor::wasmos_cbor_reader_leave(reader);
        }
        libcbor::wasmos_cbor_reader_free(reader);
        libcbor::wasmos_cbor_writer_free(writer);
    }
    (rc, if rc == 0 { len } else { 0 })
}

/// An 8 x 4 opaque red rectangle.
const RECTANGLE_SVG: &[u8] = b"<svg xmlns='http://www.w3.org/2000/svg' width='8' height='4'>\
<rect width='8' height='4' fill='#ff0000'/></svg>";

/// Parses RECTANGLE_SVG into `w` and `h` and rasterizes it at 8 x 4 into
/// `rgba`, returning the first failing call's code.
fn vg_rectangle(w: &mut f32, h: &mut f32, rgba: &mut [u8; 8 * 4 * 4]) -> i32 {
    let mut image: *mut libvg::Image = core::ptr::null_mut();
    unsafe {
        let mut rc = libvg::wasmos_vg_parse_svg(
            RECTANGLE_SVG.as_ptr(),
            RECTANGLE_SVG.len() as u32,
            &mut image,
        );
        if rc == 0 {
            rc = libvg::wasmos_vg_size(image, w, h);
        }
        if rc == 0 {
            rc = libvg::wasmos_vg_rasterize(image, 8, 4, rgba.as_mut_ptr(), 8 * 4);
        }
        libvg::wasmos_vg_free(image);
        rc
    }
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
    let mut n: u64 = 0;
    let mut text = [0u8; 8];
    let (cbor_rc, text_len) = cbor_round_trip(&mut n, &mut text);
    let text = core::str::from_utf8(&text[..text_len as usize]).unwrap_or("?");
    let (mut w, mut h) = (0.0f32, 0.0f32);
    let mut rgba = [0u8; 8 * 4 * 4];
    let vg_rc = vg_rectangle(&mut w, &mut h, &mut rgba);
    let px = (8 + 2) * 4;
    let _ = wasmos::std::printf(format_args!(
        "dylink_rust: cbor {} {} {} vg {} {} {} {} {}\n",
        cbor_rc,
        n,
        text,
        vg_rc,
        w as i32,
        h as i32,
        rgba[px],
        rgba[px + 3]
    ));
    0
}
