//! libz_rust - a Rust main module that compresses with libz.wlp through the
//! SDK's binding (wasmos/libz.h; docs/architecture/41-dynamic-libraries.md,
//! "Consumers in Other Languages"). It is a fixed-layout main module: the
//! libraries are placed in its library region.
//!
//! It prints "libz_rust: crc32 <v> adler32 <v> round <rc> <rc> <n> <same>
//! hello <rc> <n> corrupt <rc> truncated <rc> stream <rc> <n>": the CRC-32 of
//! "123456789" and the Adler-32 of "Wikipedia" (their published check values),
//! 448 bytes of "wasmos " compressed as gzip at level 9 and decompressed as
//! WASMOS_Z_AUTO (both 0, the length, and 1 when the bytes came back), CPython's
//! zlib.compress(b"hello") decompressed (0, 5), that stream with its Adler-32's
//! last byte flipped (DATA) and without its last byte (TRUNCATED), and
//! CPython's gzip.compress(b"hello", mtime=0) decompressed through a stream one
//! byte at a time (WASMOS_Z_END, 5).
#![no_std]
#![no_main]

use core::panic::PanicInfo;
mod libz;
mod wasmos;

#[panic_handler]
fn panic(_info: &PanicInfo) -> ! {
    loop {}
}

const ZLIB_HELLO: [u8; 13] = [
    0x78, 0x9c, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x07, 0x00, 0x06, 0x2c, 0x02, 0x15,
];
const GZIP_HELLO: [u8; 25] = [
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x07,
    0x00, 0x86, 0xa6, 0x10, 0x36, 0x05, 0x00, 0x00, 0x00,
];
const ROUND_LEN: usize = 448;

fn main(_args: &[&str]) -> i32 {
    let crc = unsafe { libz::wasmos_z_crc32(0, b"123456789".as_ptr(), 9) };
    let adler = unsafe { libz::wasmos_z_adler32(1, b"Wikipedia".as_ptr(), 9) };

    let mut data = [0u8; ROUND_LEN];
    for (i, b) in data.iter_mut().enumerate() {
        *b = b"wasmos "[i % 7];
    }
    let mut z = [0u8; 640];
    let mut back = [0u8; ROUND_LEN];
    let (mut zlen, mut n) = (0u32, 0u32);
    let (crc_rc, drc) = unsafe {
        let crc_rc = libz::wasmos_z_compress(
            libz::GZIP,
            9,
            data.as_ptr(),
            ROUND_LEN as u32,
            z.as_mut_ptr(),
            z.len() as u32,
            &mut zlen,
        );
        let drc = libz::wasmos_z_decompress(
            libz::AUTO,
            z.as_ptr(),
            zlen,
            back.as_mut_ptr(),
            back.len() as u32,
            &mut n,
        );
        (crc_rc, drc)
    };
    let same = (back == data) as i32;

    let mut out = [0u8; 16];
    let mut hn = 0u32;
    let mut bad = ZLIB_HELLO;
    bad[12] ^= 1;
    let mut ignored = 0u32;
    let (hello_rc, corrupt_rc, truncated_rc) = unsafe {
        (
            libz::wasmos_z_decompress(
                libz::ZLIB,
                ZLIB_HELLO.as_ptr(),
                13,
                out.as_mut_ptr(),
                16,
                &mut hn,
            ),
            libz::wasmos_z_decompress(
                libz::ZLIB,
                bad.as_ptr(),
                13,
                out.as_mut_ptr(),
                16,
                &mut ignored,
            ),
            libz::wasmos_z_decompress(
                libz::ZLIB,
                ZLIB_HELLO.as_ptr(),
                12,
                out.as_mut_ptr(),
                16,
                &mut ignored,
            ),
        )
    };

    let mut stream: *mut libz::Stream = core::ptr::null_mut();
    let mut step_rc = unsafe { libz::wasmos_z_inflate_new(libz::GZIP, &mut stream) };
    let (mut fed, mut made) = (0usize, 0usize);
    let mut streamed = [0u8; 16];
    while step_rc == 0 && fed < GZIP_HELLO.len() {
        let (mut used, mut produced) = (0u32, 0u32);
        let flush = if fed + 1 == GZIP_HELLO.len() {
            libz::FINISH
        } else {
            libz::RUN
        };
        step_rc = unsafe {
            libz::wasmos_z_step(
                stream,
                GZIP_HELLO.as_ptr().add(fed),
                1,
                &mut used,
                streamed.as_mut_ptr().add(made),
                (streamed.len() - made) as u32,
                &mut produced,
                flush,
            )
        };
        fed += used as usize;
        made += produced as usize;
    }
    unsafe { libz::wasmos_z_free(stream) };

    let _ = wasmos::std::printf(format_args!(
        "libz_rust: crc32 {} adler32 {} round {} {} {} {} hello {} {} corrupt {} truncated {} stream {} {}\n",
        crc, adler, crc_rc, drc, n, same, hello_rc, hn, corrupt_rc, truncated_rc, step_rc, made
    ));
    0
}
