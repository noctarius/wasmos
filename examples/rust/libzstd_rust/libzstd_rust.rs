//! libzstd_rust - a Rust main module that compresses with libzstd.wlp through
//! the SDK's binding (wasmos/libzstd.h;
//! docs/architecture/41-dynamic-libraries.md, "Consumers in Other
//! Languages"). It is a fixed-layout main module: the libraries are placed in
//! its library region.
//!
//! It prints "libzstd_rust: size <n> hello <rc> <n> round <rc> <rc> <n>
//! <same> corrupt <rc> truncated <rc> stream <rc> <n>": the content size
//! CPython's compression.zstd recorded for "hello hello hello hello hello"
//! (29), the zstd CLI's streamed frame of it decompressed (0, 29), 448 bytes of
//! "wasmos " compressed at level 19 and decompressed (both 0, the length, and 1
//! when the bytes came back), the CLI frame with its checksum's last byte
//! flipped (DATA) and without its last byte (TRUNCATED), and CPython's frame
//! decompressed through a stream one byte at a time (WASMOS_ZSTD_END, 29),
//! its window capped at 1 KiB, which that frame fits.
#![no_std]
#![no_main]

use core::panic::PanicInfo;
mod libzstd;
mod wasmos;

#[panic_handler]
fn panic(_info: &PanicInfo) -> ! {
    loop {}
}

const REF_SIZED: [u8; 21] = [
    0x28, 0xb5, 0x2f, 0xfd, 0x20, 0x1d, 0x65, 0x00, 0x00, 0x30, 0x68, 0x65, 0x6c, 0x6c, 0x6f, 0x20,
    0x01, 0x00, 0xa9, 0x4b, 0x11,
];
const REF_STREAMED: [u8; 25] = [
    0x28, 0xb5, 0x2f, 0xfd, 0x04, 0x58, 0x65, 0x00, 0x00, 0x30, 0x68, 0x65, 0x6c, 0x6c, 0x6f, 0x20,
    0x01, 0x00, 0xa9, 0x4b, 0x11, 0x87, 0x4e, 0x20, 0x0a,
];
const ROUND_LEN: usize = 448;

fn main(_args: &[&str]) -> i32 {
    let mut size = 0u64;
    unsafe { libzstd::wasmos_zstd_content_size(REF_SIZED.as_ptr(), 21, &mut size) };

    let mut out = [0u8; 64];
    let mut hn = 0u32;
    let hello_rc = unsafe {
        libzstd::wasmos_zstd_decompress(REF_STREAMED.as_ptr(), 25, out.as_mut_ptr(), 64, &mut hn)
    };

    let mut data = [0u8; ROUND_LEN];
    for (i, b) in data.iter_mut().enumerate() {
        *b = b"wasmos "[i % 7];
    }
    let mut z = [0u8; 640];
    let mut back = [0u8; ROUND_LEN];
    let (mut zlen, mut n) = (0u32, 0u32);
    let (crc, drc) = unsafe {
        let crc = libzstd::wasmos_zstd_compress(
            19,
            data.as_ptr(),
            ROUND_LEN as u32,
            z.as_mut_ptr(),
            z.len() as u32,
            &mut zlen,
        );
        let drc = libzstd::wasmos_zstd_decompress(
            z.as_ptr(),
            zlen,
            back.as_mut_ptr(),
            back.len() as u32,
            &mut n,
        );
        (crc, drc)
    };
    let same = (back == data) as i32;

    let mut bad = REF_STREAMED;
    bad[24] ^= 1;
    let mut ignored = 0u32;
    let (corrupt_rc, truncated_rc) = unsafe {
        (
            libzstd::wasmos_zstd_decompress(bad.as_ptr(), 25, out.as_mut_ptr(), 64, &mut ignored),
            libzstd::wasmos_zstd_decompress(
                REF_STREAMED.as_ptr(),
                24,
                out.as_mut_ptr(),
                64,
                &mut ignored,
            ),
        )
    };

    let mut stream: *mut libzstd::Stream = core::ptr::null_mut();
    let mut step_rc = unsafe { libzstd::wasmos_zstd_decompress_new(&mut stream) };
    if step_rc == 0 {
        step_rc = unsafe { libzstd::wasmos_zstd_set_window_max(stream, libzstd::WINDOW_LOG_MIN) };
    }
    let (mut fed, mut made) = (0usize, 0usize);
    let mut streamed = [0u8; 64];
    while step_rc == 0 && fed < REF_SIZED.len() {
        let (mut used, mut produced) = (0u32, 0u32);
        let mode = if fed + 1 == REF_SIZED.len() {
            libzstd::FINISH
        } else {
            libzstd::RUN
        };
        step_rc = unsafe {
            libzstd::wasmos_zstd_step(
                stream,
                REF_SIZED.as_ptr().add(fed),
                1,
                &mut used,
                streamed.as_mut_ptr().add(made),
                (streamed.len() - made) as u32,
                &mut produced,
                mode,
            )
        };
        fed += used as usize;
        made += produced as usize;
    }
    unsafe { libzstd::wasmos_zstd_free(stream) };

    let _ = wasmos::std::printf(format_args!(
        "libzstd_rust: size {} hello {} {} round {} {} {} {} corrupt {} truncated {} stream {} {}\n",
        size, hello_rc, hn, crc, drc, n, same, corrupt_rc, truncated_rc, step_rc, made
    ));
    0
}
