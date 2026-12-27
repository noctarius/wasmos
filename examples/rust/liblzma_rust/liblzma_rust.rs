//! liblzma_rust - a Rust main module that compresses with liblzma.wlp through
//! the SDK's binding (wasmos/liblzma.h;
//! docs/architecture/41-dynamic-libraries.md, "Consumers in Other
//! Languages"). It is a fixed-layout main module: the libraries are placed in
//! its library region.
//!
//! It prints "liblzma_rust: hello <rc> <n> two <rc> <n> round <rc> <rc> <n>
//! <same> corrupt <rc> truncated <rc> stream <rc> <n> max <rc>": the xz
//! CLI's preset-0 stream of "hello hello hello hello hello" decompressed (0,
//! 29), two copies of it with four bytes of stream padding between them (0,
//! 58), 448 bytes of "wasmos " compressed at preset 0 and decompressed (both
//! 0, the length, and 1 when the bytes came back), the stream with a byte of
//! its CRC64 flipped (DATA) and without its last byte (TRUNCATED), the stream
//! decompressed by a stream one byte at a time (WASMOS_LZMA_END, 29), and a
//! stream limited to 64 KiB refusing the stream's 256 KiB dictionary
//! (TOO_LARGE).
#![no_std]
#![no_main]

use core::panic::PanicInfo;
mod liblzma;
mod wasmos;

#[panic_handler]
fn panic(_info: &PanicInfo) -> ! {
    loop {}
}

const REF_HELLO: [u8; 72] = [
    0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00, 0x00, 0x04, 0xe6, 0xd6, 0xb4, 0x46, 0x02, 0x00, 0x21, 0x01,
    0x0c, 0x00, 0x00, 0x00, 0x8f, 0x98, 0x41, 0x9c, 0xe0, 0x00, 0x1c, 0x00, 0x0c, 0x5d, 0x00, 0x34,
    0x19, 0x49, 0xdb, 0x85, 0x5c, 0x67, 0xf2, 0x19, 0x1b, 0x08, 0x00, 0x00, 0x64, 0x78, 0x33, 0x6b,
    0x7c, 0xde, 0x9b, 0x6d, 0x00, 0x01, 0x28, 0x1d, 0x58, 0x77, 0xdd, 0x1e, 0x1f, 0xb6, 0xf3, 0x7d,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x04, 0x59, 0x5a,
];
const ROUND_LEN: usize = 448;

fn main(_args: &[&str]) -> i32 {
    let limit = liblzma::MEMLIMIT_DEFAULT;
    let mut out = [0u8; 64];
    let mut hn = 0u32;
    let hello_rc = unsafe {
        liblzma::wasmos_lzma_decompress(
            REF_HELLO.as_ptr(),
            72,
            out.as_mut_ptr(),
            64,
            limit,
            &mut hn,
        )
    };
    let mut two = [0u8; 148];
    two[..72].copy_from_slice(&REF_HELLO);
    two[76..].copy_from_slice(&REF_HELLO);
    let mut tn = 0u32;
    let two_rc = unsafe {
        liblzma::wasmos_lzma_decompress(two.as_ptr(), 148, out.as_mut_ptr(), 64, limit, &mut tn)
    };

    let mut data = [0u8; ROUND_LEN];
    for (i, b) in data.iter_mut().enumerate() {
        *b = b"wasmos "[i % 7];
    }
    let mut z = [0u8; 1100];
    let mut back = [0u8; ROUND_LEN];
    let (mut zlen, mut n) = (0u32, 0u32);
    let (crc, drc) = unsafe {
        let crc = liblzma::wasmos_lzma_compress(
            liblzma::PRESET_MIN,
            liblzma::CHECK_CRC32,
            data.as_ptr(),
            ROUND_LEN as u32,
            z.as_mut_ptr(),
            z.len() as u32,
            &mut zlen,
        );
        let drc = liblzma::wasmos_lzma_decompress(
            z.as_ptr(),
            zlen,
            back.as_mut_ptr(),
            back.len() as u32,
            limit,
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
            liblzma::wasmos_lzma_decompress(
                bad.as_ptr(),
                72,
                out.as_mut_ptr(),
                64,
                limit,
                &mut ignored,
            ),
            liblzma::wasmos_lzma_decompress(
                REF_HELLO.as_ptr(),
                71,
                out.as_mut_ptr(),
                64,
                limit,
                &mut ignored,
            ),
        )
    };

    let mut stream: *mut liblzma::Stream = core::ptr::null_mut();
    let mut step_rc = unsafe { liblzma::wasmos_lzma_decompress_new(&mut stream) };
    let (mut fed, mut made) = (0usize, 0usize);
    let mut streamed = [0u8; 64];
    while step_rc == 0 && fed < REF_HELLO.len() {
        let (mut used, mut produced) = (0u32, 0u32);
        let mode = if fed + 1 == REF_HELLO.len() {
            liblzma::FINISH
        } else {
            liblzma::RUN
        };
        step_rc = unsafe {
            liblzma::wasmos_lzma_step(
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
    unsafe { liblzma::wasmos_lzma_free(stream) };

    let mut limited: *mut liblzma::Stream = core::ptr::null_mut();
    let mut max_rc = unsafe { liblzma::wasmos_lzma_decompress_new(&mut limited) };
    if max_rc == 0 {
        max_rc = unsafe { liblzma::wasmos_lzma_set_memlimit(limited, 65536) };
    }
    if max_rc == 0 {
        let (mut used, mut produced) = (0u32, 0u32);
        max_rc = unsafe {
            liblzma::wasmos_lzma_step(
                limited,
                REF_HELLO.as_ptr(),
                72,
                &mut used,
                out.as_mut_ptr(),
                64,
                &mut produced,
                liblzma::FINISH,
            )
        };
    }
    unsafe { liblzma::wasmos_lzma_free(limited) };

    let _ = wasmos::std::printf(format_args!(
        "liblzma_rust: hello {} {} two {} {} round {} {} {} {} corrupt {} truncated {} stream {} {} max {}\n",
        hello_rc, hn, two_rc, tn, crc, drc, n, same, corrupt_rc, truncated_rc, step_rc, made, max_rc
    ));
    0
}
