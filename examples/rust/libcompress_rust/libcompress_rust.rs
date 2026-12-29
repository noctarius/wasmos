//! libcompress_rust - a Rust main module that compresses and writes and reads
//! a zip archive with libcompress.wlp through the SDK's binding
//! (wasmos/libcompress.h; docs/architecture/41-dynamic-libraries.md,
//! "Consumers in Other Languages"). It is a fixed-layout main module: the
//! libraries -- libcompress.wlp and the codec libraries it needs -- are placed
//! in its library region.
//!
//! It prints "libcompress_rust: methods <mask> gzip <rc> <rc> <n> <same>
//! detect <method> stream <rc> <n> zip <rc> <count> <rc> <n> <same> unknown
//! <rc>": the methods the build carries (wasmos_compress_methods, in
//! decimal), 448 bytes of "wasmos " gzip-compressed and decompressed (both 0,
//! the length, and 1 when the bytes came back), the method detected in the
//! gzip bytes (3), the gzip bytes decompressed by an AUTO stream one byte at
//! a time (WASMOS_COMPRESS_END, 448), a zip archive of the 448 bytes deflated
//! written and read back (0, 1 entry, 0, 448, 1), and the detection of
//! "hello" (UNKNOWN_FORMAT).
#![no_std]
#![no_main]

use core::panic::PanicInfo;
mod libcompress;
mod wasmos;

use libcompress as lc;

#[panic_handler]
fn panic(_info: &PanicInfo) -> ! {
    loop {}
}

const ROUND_LEN: usize = 448;

fn main(_args: &[&str]) -> i32 {
    let methods = unsafe { lc::wasmos_compress_methods() };
    let mut data = [0u8; ROUND_LEN];
    for (i, b) in data.iter_mut().enumerate() {
        *b = b"wasmos "[i % 7];
    }
    let mut packed = [0u8; 1100];
    let mut back = [0u8; ROUND_LEN];
    let (mut zlen, mut n) = (0u32, 0u32);
    let (crc, drc, detected) = unsafe {
        let crc = lc::wasmos_compress_compress(
            lc::GZIP,
            lc::LEVEL_DEFAULT,
            data.as_ptr(),
            ROUND_LEN as u32,
            packed.as_mut_ptr(),
            packed.len() as u32,
            &mut zlen,
        );
        let drc = lc::wasmos_compress_decompress(
            lc::GZIP,
            packed.as_ptr(),
            zlen,
            back.as_mut_ptr(),
            back.len() as u32,
            &mut n,
        );
        (crc, drc, lc::wasmos_compress_detect(packed.as_ptr(), zlen))
    };
    let same = (back == data) as i32;

    let mut stream: *mut lc::Stream = core::ptr::null_mut();
    let mut step_rc = unsafe { lc::wasmos_compress_new(lc::AUTO, lc::DECODE, 0, &mut stream) };
    let (mut fed, mut made) = (0u32, 0u32);
    let mut streamed = [0u8; ROUND_LEN];
    while step_rc == 0 && fed < zlen {
        let (mut used, mut produced) = (0u32, 0u32);
        let mode = if fed + 1 == zlen { lc::FINISH } else { lc::RUN };
        step_rc = unsafe {
            lc::wasmos_compress_step(
                stream,
                packed.as_ptr().add(fed as usize),
                1,
                &mut used,
                streamed.as_mut_ptr().add(made as usize),
                ROUND_LEN as u32 - made,
                &mut produced,
                mode,
            )
        };
        fed += used;
        made += produced;
    }
    unsafe { lc::wasmos_compress_free(stream) };

    let mut zip: *mut lc::Zip = core::ptr::null_mut();
    let mut reader: *mut lc::Zip = core::ptr::null_mut();
    let (mut count, mut zn) = (0u32, 0u32);
    let mut zipped = [0u8; ROUND_LEN];
    let mut read_rc = -1;
    let zip_rc = unsafe {
        let mut rc = lc::wasmos_compress_zip_create(&mut zip);
        if rc == 0 {
            rc = lc::wasmos_compress_zip_add(
                zip,
                b"a.txt".as_ptr(),
                5,
                data.as_ptr(),
                ROUND_LEN as u32,
                lc::ZIP_DEFLATE,
                lc::LEVEL_DEFAULT,
                0,
            );
        }
        if rc == 0 {
            rc = lc::wasmos_compress_zip_finish(zip);
        }
        let mut bytes: *const u8 = core::ptr::null();
        let mut len = 0u32;
        if rc == 0 {
            rc = lc::wasmos_compress_zip_data(zip, &mut bytes, &mut len);
        }
        if rc == 0 {
            rc = lc::wasmos_compress_zip_open(bytes, len, &mut reader);
        }
        if rc == 0 {
            rc = lc::wasmos_compress_zip_count(reader, &mut count);
        }
        if rc == 0 {
            read_rc = lc::wasmos_compress_zip_read(
                reader,
                0,
                zipped.as_mut_ptr(),
                ROUND_LEN as u32,
                &mut zn,
            );
        }
        lc::wasmos_compress_zip_free(reader);
        lc::wasmos_compress_zip_free(zip);
        rc
    };
    let zip_same = (zipped == data) as i32;
    let unknown = unsafe { lc::wasmos_compress_detect(b"hello".as_ptr(), 5) };

    let _ = wasmos::std::printf(format_args!(
        "libcompress_rust: methods {} gzip {} {} {} {} detect {} stream {} {} zip {} {} {} {} {} unknown {}\n",
        methods, crc, drc, n, same, detected, step_rc, made, zip_rc, count, read_rc, zn, zip_same,
        unknown
    ));
    0
}
