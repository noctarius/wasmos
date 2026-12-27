//! libbz2_rust - a Rust main module that compresses with libbz2.wlp through
//! the SDK's binding (wasmos/libbz2.h;
//! docs/architecture/41-dynamic-libraries.md, "Consumers in Other
//! Languages"). It is a fixed-layout main module: the libraries are placed in
//! its library region.
//!
//! It prints "libbz2_rust: hello <rc> <n> two <rc> <n> round <rc> <rc> <n>
//! <same> corrupt <rc> truncated <rc> stream <rc> <n> max <rc>": the bzip2
//! CLI's stream of "hello hello hello hello hello" decompressed (0, 29), two
//! copies of it back to back (0, 58), 448 bytes of "wasmos " compressed at
//! level 1 and decompressed (both 0, the length, and 1 when the bytes came
//! back), the stream with a byte of its CRC flipped (DATA) and without its
//! last byte (TRUNCATED), the stream decompressed by a small-memory stream
//! one byte at a time (WASMOS_BZ2_END, 29), and a stream capped at level-1
//! blocks refusing its level-9 header (TOO_LARGE).
#![no_std]
#![no_main]

use core::panic::PanicInfo;
mod libbz2;
mod wasmos;

#[panic_handler]
fn panic(_info: &PanicInfo) -> ! {
    loop {}
}

const REF_HELLO: [u8; 46] = [
    0x42, 0x5a, 0x68, 0x39, 0x31, 0x41, 0x59, 0x26, 0x53, 0x59, 0x89, 0xe4, 0xcb, 0x41, 0x00, 0x00,
    0x04, 0x91, 0x00, 0x40, 0x00, 0x02, 0x44, 0xa0, 0x00, 0x30, 0xcd, 0x00, 0x54, 0x86, 0x94, 0xe8,
    0xcd, 0x3a, 0x2a, 0x3c, 0x5d, 0xc9, 0x14, 0xe1, 0x42, 0x42, 0x27, 0x93, 0x2d, 0x04,
];
const ROUND_LEN: usize = 448;

fn main(_args: &[&str]) -> i32 {
    let mut out = [0u8; 64];
    let mut hn = 0u32;
    let hello_rc = unsafe {
        libbz2::wasmos_bz2_decompress(REF_HELLO.as_ptr(), 46, out.as_mut_ptr(), 64, &mut hn)
    };
    let mut two = [0u8; 92];
    two[..46].copy_from_slice(&REF_HELLO);
    two[46..].copy_from_slice(&REF_HELLO);
    let mut tn = 0u32;
    let two_rc =
        unsafe { libbz2::wasmos_bz2_decompress(two.as_ptr(), 92, out.as_mut_ptr(), 64, &mut tn) };

    let mut data = [0u8; ROUND_LEN];
    for (i, b) in data.iter_mut().enumerate() {
        *b = b"wasmos "[i % 7];
    }
    let mut z = [0u8; 1100];
    let mut back = [0u8; ROUND_LEN];
    let (mut zlen, mut n) = (0u32, 0u32);
    let (crc, drc) = unsafe {
        let crc = libbz2::wasmos_bz2_compress(
            libbz2::LEVEL_MIN,
            data.as_ptr(),
            ROUND_LEN as u32,
            z.as_mut_ptr(),
            z.len() as u32,
            &mut zlen,
        );
        let drc = libbz2::wasmos_bz2_decompress(
            z.as_ptr(),
            zlen,
            back.as_mut_ptr(),
            back.len() as u32,
            &mut n,
        );
        (crc, drc)
    };
    let same = (back == data) as i32;

    let mut bad = REF_HELLO;
    bad[44] ^= 1;
    let mut ignored = 0u32;
    let (corrupt_rc, truncated_rc) = unsafe {
        (
            libbz2::wasmos_bz2_decompress(bad.as_ptr(), 46, out.as_mut_ptr(), 64, &mut ignored),
            libbz2::wasmos_bz2_decompress(
                REF_HELLO.as_ptr(),
                45,
                out.as_mut_ptr(),
                64,
                &mut ignored,
            ),
        )
    };

    let mut stream: *mut libbz2::Stream = core::ptr::null_mut();
    let mut step_rc = unsafe { libbz2::wasmos_bz2_decompress_new(libbz2::SMALL, &mut stream) };
    let (mut fed, mut made) = (0usize, 0usize);
    let mut streamed = [0u8; 64];
    while step_rc == 0 && fed < REF_HELLO.len() {
        let (mut used, mut produced) = (0u32, 0u32);
        let mode = if fed + 1 == REF_HELLO.len() {
            libbz2::FINISH
        } else {
            libbz2::RUN
        };
        step_rc = unsafe {
            libbz2::wasmos_bz2_step(
                stream,
                REF_HELLO.as_ptr().add(fed),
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
    unsafe { libbz2::wasmos_bz2_free(stream) };

    let mut capped: *mut libbz2::Stream = core::ptr::null_mut();
    let mut max_rc = unsafe { libbz2::wasmos_bz2_decompress_new(0, &mut capped) };
    if max_rc == 0 {
        max_rc = unsafe { libbz2::wasmos_bz2_set_block_max(capped, libbz2::LEVEL_MIN as u32) };
    }
    if max_rc == 0 {
        let (mut used, mut produced) = (0u32, 0u32);
        max_rc = unsafe {
            libbz2::wasmos_bz2_step(
                capped,
                REF_HELLO.as_ptr(),
                46,
                &mut used,
                out.as_mut_ptr(),
                64,
                &mut produced,
                libbz2::FINISH,
            )
        };
    }
    unsafe { libbz2::wasmos_bz2_free(capped) };

    let _ = wasmos::std::printf(format_args!(
        "libbz2_rust: hello {} {} two {} {} round {} {} {} {} corrupt {} truncated {} stream {} {} max {}\n",
        hello_rc, hn, two_rc, tn, crc, drc, n, same, corrupt_rc, truncated_rc, step_rc, made, max_rc
    ));
    0
}
