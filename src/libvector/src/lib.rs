//! libvector.wlp: 2D vector graphics behind the C API of wasmos/libvector.h,
//! rendered by Vello's CPU renderer (vello_cpu 0.5.0: the u8 pipeline at the
//! scalar SIMD level, glyph runs outlined by skrifa), built as a WASMOS shared
//! library (docs/architecture/41-dynamic-libraries.md). The header documents
//! each function's contract; this file documents how it maps onto vello_cpu.
//!
//! A canvas owns a vello_cpu RenderContext (the recorded scene and the drawing
//! state: paint, stroke, fill rule, transform), the Resources its glyph runs
//! cache outlines in, a premultiplied RGBA8 pixmap of its size, and the path
//! being built. Filling or stroking records the path into the scene;
//! wasmos_vector_render rasterises the scene into the pixmap.
//!
//! A font is a copy of an OpenType or TrueType file's bytes in a reference-
//! counted blob. A glyph run takes a reference to it, so a font may be freed
//! while a scene still holds runs drawn in it. Text is laid out left to right,
//! one glyph per character, mapped through the font's cmap and advanced by its
//! horizontal metrics at the font's default instance: no shaping, kerning or
//! bidirectional text.
//!
//! Every argument is checked before vello_cpu sees it, since a panic ends the
//! process (panic = "abort").
#![no_std]

extern crate alloc;

use alloc::boxed::Box;
use alloc::vec::Vec;
use core::panic::PanicInfo;
use skrifa::MetadataProvider;
use skrifa::instance::{LocationRef, Size};
use vello_cpu::color::{AlphaColor, Srgb};
use vello_cpu::kurbo::{Affine, BezPath, Cap, Circle, Join, Point, RoundedRect, Shape, Stroke};
use vello_cpu::peniko::{
    Blob, ColorStop, ColorStops, Extend, Fill, FontData, Gradient, LinearGradientPosition,
};
use vello_cpu::{Glyph, Level, Pixmap, RenderContext, RenderSettings, Resources};
use wasmos_libc_alloc::LibcAlloc;

// The packed codes of abi/errors.yaml, generated (scripts/gen_abi_errors.py):
// not formatted or linted here.
#[path = "../../../abi/generated/rust/wasmos_status.rs"]
#[rustfmt::skip]
#[allow(dead_code, clippy::all)]
mod status;

use status::{
    WASMOS_ERR_NONE, WASMOS_ERR_VECTOR_FONT_INVALID, WASMOS_ERR_VECTOR_GRADIENT,
    WASMOS_ERR_VECTOR_NO_POINT, WASMOS_ERR_VECTOR_SIZE, WASMOS_ERR_VECTOR_TEXT_INVALID,
    WASMOS_INVAL,
};

#[global_allocator]
static ALLOCATOR: LibcAlloc = LibcAlloc;

#[cfg(not(target_arch = "wasm32"))]
unsafe extern "C" {
    fn abort() -> !;
}

/// A panic, an allocation failure included, traps the calling instance, which
/// ends the process (doc 41, "The Link-Set Profile", rule 6).
#[panic_handler]
fn panic(_info: &PanicInfo) -> ! {
    #[cfg(target_arch = "wasm32")]
    core::arch::wasm32::unreachable();
    #[cfg(not(target_arch = "wasm32"))]
    unsafe {
        abort()
    }
}

/// WASMOS_VECTOR_MAX_PX: vello_cpu sizes its contexts and pixmaps in u16.
const MAX_PX: u32 = u16::MAX as u32;

/// The tolerance, in pixels, of the cubic segments a circle or a rounded
/// corner is approximated by.
const SHAPE_TOLERANCE: f64 = 0.1;

/// The SIMD level a canvas renders at: the target's baseline, which on wasm32
/// without simd128 (WARP compiles no WebAssembly SIMD) is the scalar fallback.
/// A native build for the host oracle forces the same level with the
/// `fallback` feature.
fn level() -> Level {
    #[cfg(feature = "fallback")]
    return Level::fallback();
    #[cfg(not(feature = "fallback"))]
    return Level::baseline();
}

pub struct Canvas {
    ctx: RenderContext,
    resources: Resources,
    pixmap: Pixmap,
    path: BezPath,
}

pub struct Font {
    data: FontData,
}

fn color(rgba: u32) -> AlphaColor<Srgb> {
    AlphaColor::from_rgba8(
        (rgba >> 24) as u8,
        (rgba >> 16) as u8,
        (rgba >> 8) as u8,
        rgba as u8,
    )
}

fn finite(values: &[f64]) -> bool {
    values.iter().all(|v| v.is_finite())
}

/// The canvas `c` names, None for NULL.
///
/// # Safety
/// `c` is NULL or a live canvas from wasmos_vector_canvas_new.
unsafe fn canvas<'a>(c: *mut Canvas) -> Option<&'a mut Canvas> {
    unsafe { c.as_mut() }
}

/// Appends `el` to the path when it has a current point.
fn extend(c: &mut Canvas, el: vello_cpu::kurbo::PathEl) -> i32 {
    if c.path.elements().is_empty() {
        return WASMOS_ERR_VECTOR_NO_POINT;
    }
    c.path.push(el);
    WASMOS_ERR_NONE
}

/// # Safety
/// `out` is NULL or points to a writable canvas pointer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_canvas_new(
    width: u32,
    height: u32,
    out: *mut *mut Canvas,
) -> i32 {
    if out.is_null() {
        return WASMOS_INVAL;
    }
    if width == 0 || height == 0 || width > MAX_PX || height > MAX_PX {
        return WASMOS_ERR_VECTOR_SIZE;
    }
    let (w, h) = (width as u16, height as u16);
    let settings = RenderSettings {
        level: level(),
        num_threads: 0,
    };
    let c = Box::new(Canvas {
        ctx: RenderContext::new_with(w, h, settings),
        resources: Resources::new(),
        pixmap: Pixmap::new(w, h),
        path: BezPath::new(),
    });
    unsafe { out.write(Box::into_raw(c)) };
    WASMOS_ERR_NONE
}

/// # Safety
/// `c` is NULL or a live canvas, not used again.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_canvas_free(c: *mut Canvas) {
    if !c.is_null() {
        drop(unsafe { Box::from_raw(c) });
    }
}

/// RenderContext::reset drops the scene and restores vello_cpu's default
/// state: black, a 1 px stroke with bevel joins and butt caps, the non-zero
/// rule, the identity transform.
///
/// # Safety
/// `c` is NULL or a live canvas.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_reset(c: *mut Canvas) -> i32 {
    let Some(c) = (unsafe { canvas(c) }) else {
        return WASMOS_INVAL;
    };
    c.ctx.reset();
    c.path.truncate(0);
    WASMOS_ERR_NONE
}

/// # Safety
/// `c` is NULL or a live canvas.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_move_to(c: *mut Canvas, x: f64, y: f64) -> i32 {
    let Some(c) = (unsafe { canvas(c) }) else {
        return WASMOS_INVAL;
    };
    if !finite(&[x, y]) {
        return WASMOS_INVAL;
    }
    c.path.move_to((x, y));
    WASMOS_ERR_NONE
}

/// # Safety
/// `c` is NULL or a live canvas.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_line_to(c: *mut Canvas, x: f64, y: f64) -> i32 {
    let Some(c) = (unsafe { canvas(c) }) else {
        return WASMOS_INVAL;
    };
    if !finite(&[x, y]) {
        return WASMOS_INVAL;
    }
    extend(c, vello_cpu::kurbo::PathEl::LineTo(Point::new(x, y)))
}

/// # Safety
/// `c` is NULL or a live canvas.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_cubic_to(
    c: *mut Canvas,
    x1: f64,
    y1: f64,
    x2: f64,
    y2: f64,
    x: f64,
    y: f64,
) -> i32 {
    let Some(c) = (unsafe { canvas(c) }) else {
        return WASMOS_INVAL;
    };
    if !finite(&[x1, y1, x2, y2, x, y]) {
        return WASMOS_INVAL;
    }
    extend(
        c,
        vello_cpu::kurbo::PathEl::CurveTo(Point::new(x1, y1), Point::new(x2, y2), Point::new(x, y)),
    )
}

/// # Safety
/// `c` is NULL or a live canvas.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_close(c: *mut Canvas) -> i32 {
    let Some(c) = (unsafe { canvas(c) }) else {
        return WASMOS_INVAL;
    };
    extend(c, vello_cpu::kurbo::PathEl::ClosePath)
}

/// kurbo's Circle as four cubic segments.
///
/// # Safety
/// `c` is NULL or a live canvas.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_circle(c: *mut Canvas, cx: f64, cy: f64, r: f64) -> i32 {
    let Some(c) = (unsafe { canvas(c) }) else {
        return WASMOS_INVAL;
    };
    if !finite(&[cx, cy, r]) || r < 0.0 {
        return WASMOS_INVAL;
    }
    for el in Circle::new((cx, cy), r).path_elements(SHAPE_TOLERANCE) {
        c.path.push(el);
    }
    WASMOS_ERR_NONE
}

/// kurbo's RoundedRect, which clamps the radius to half the shorter side.
///
/// # Safety
/// `c` is NULL or a live canvas.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_rounded_rect(
    c: *mut Canvas,
    x0: f64,
    y0: f64,
    x1: f64,
    y1: f64,
    r: f64,
) -> i32 {
    let Some(c) = (unsafe { canvas(c) }) else {
        return WASMOS_INVAL;
    };
    if !finite(&[x0, y0, x1, y1, r]) || r < 0.0 {
        return WASMOS_INVAL;
    }
    for el in RoundedRect::new(x0, y0, x1, y1, r).path_elements(SHAPE_TOLERANCE) {
        c.path.push(el);
    }
    WASMOS_ERR_NONE
}

/// kurbo's Affine takes the coefficients in the same order, [a b c d e f].
///
/// # Safety
/// `c` is NULL or a live canvas.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_set_transform(
    c: *mut Canvas,
    a: f64,
    b: f64,
    cc: f64,
    d: f64,
    e: f64,
    f: f64,
) -> i32 {
    let Some(c) = (unsafe { canvas(c) }) else {
        return WASMOS_INVAL;
    };
    if !finite(&[a, b, cc, d, e, f]) {
        return WASMOS_INVAL;
    }
    c.ctx.set_transform(Affine::new([a, b, cc, d, e, f]));
    WASMOS_ERR_NONE
}

/// # Safety
/// `c` is NULL or a live canvas.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_set_color(c: *mut Canvas, rgba: u32) -> i32 {
    let Some(c) = (unsafe { canvas(c) }) else {
        return WASMOS_INVAL;
    };
    c.ctx.set_paint(color(rgba));
    WASMOS_ERR_NONE
}

/// peniko's linear gradient with Extend::Pad.
///
/// # Safety
/// `c` is NULL or a live canvas; `offsets` and `colors` are NULL or point to
/// `count` readable elements each.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_set_linear_gradient(
    c: *mut Canvas,
    x0: f64,
    y0: f64,
    x1: f64,
    y1: f64,
    offsets: *const f32,
    colors: *const u32,
    count: u32,
) -> i32 {
    let Some(c) = (unsafe { canvas(c) }) else {
        return WASMOS_INVAL;
    };
    if offsets.is_null() || colors.is_null() || !finite(&[x0, y0, x1, y1]) {
        return WASMOS_INVAL;
    }
    if count < 2 {
        return WASMOS_ERR_VECTOR_GRADIENT;
    }
    let offsets = unsafe { core::slice::from_raw_parts(offsets, count as usize) };
    let colors = unsafe { core::slice::from_raw_parts(colors, count as usize) };
    let mut previous = 0.0f32;
    for &o in offsets {
        if !(previous..=1.0).contains(&o) {
            return WASMOS_ERR_VECTOR_GRADIENT;
        }
        previous = o;
    }
    let mut stops = ColorStops::new();
    for (&o, &rgba) in offsets.iter().zip(colors) {
        stops.push(ColorStop::from((o, color(rgba))));
    }
    let gradient = Gradient {
        kind: LinearGradientPosition {
            start: Point::new(x0, y0),
            end: Point::new(x1, y1),
        }
        .into(),
        stops,
        extend: Extend::Pad,
        ..Default::default()
    };
    c.ctx.set_paint(gradient);
    WASMOS_ERR_NONE
}

/// kurbo's Stroke with both caps alike and its default miter limit (4).
///
/// # Safety
/// `c` is NULL or a live canvas.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_set_stroke(
    c: *mut Canvas,
    width: f64,
    join: u32,
    cap: u32,
) -> i32 {
    let Some(c) = (unsafe { canvas(c) }) else {
        return WASMOS_INVAL;
    };
    let join = match join {
        0 => Join::Miter,
        1 => Join::Round,
        2 => Join::Bevel,
        _ => return WASMOS_INVAL,
    };
    let cap = match cap {
        0 => Cap::Butt,
        1 => Cap::Square,
        2 => Cap::Round,
        _ => return WASMOS_INVAL,
    };
    if !width.is_finite() || width < 0.0 {
        return WASMOS_INVAL;
    }
    c.ctx
        .set_stroke(Stroke::new(width).with_join(join).with_caps(cap));
    WASMOS_ERR_NONE
}

/// # Safety
/// `c` is NULL or a live canvas.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_set_fill_rule(c: *mut Canvas, rule: u32) -> i32 {
    let Some(c) = (unsafe { canvas(c) }) else {
        return WASMOS_INVAL;
    };
    let rule = match rule {
        0 => Fill::NonZero,
        1 => Fill::EvenOdd,
        _ => return WASMOS_INVAL,
    };
    c.ctx.set_fill_rule(rule);
    WASMOS_ERR_NONE
}

/// # Safety
/// `c` is NULL or a live canvas.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_fill(c: *mut Canvas) -> i32 {
    let Some(c) = (unsafe { canvas(c) }) else {
        return WASMOS_INVAL;
    };
    c.ctx.fill_path(&c.path);
    c.path.truncate(0);
    WASMOS_ERR_NONE
}

/// # Safety
/// `c` is NULL or a live canvas.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_stroke(c: *mut Canvas) -> i32 {
    let Some(c) = (unsafe { canvas(c) }) else {
        return WASMOS_INVAL;
    };
    c.ctx.stroke_path(&c.path);
    c.path.truncate(0);
    WASMOS_ERR_NONE
}

/// flush is a no-op for the single-threaded dispatcher and keeps render valid
/// for any other.
///
/// # Safety
/// `c` is NULL or a live canvas.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_render(c: *mut Canvas) -> i32 {
    let Some(c) = (unsafe { canvas(c) }) else {
        return WASMOS_INVAL;
    };
    c.ctx.flush();
    c.ctx.render(&mut c.pixmap, &mut c.resources);
    WASMOS_ERR_NONE
}

/// # Safety
/// `c` is NULL or a live canvas.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_pixels(c: *const Canvas) -> *const u8 {
    match unsafe { c.as_ref() } {
        Some(c) => c.pixmap.data_as_u8_slice().as_ptr(),
        None => core::ptr::null(),
    }
}

/// # Safety
/// `bytes` is NULL or points to `len` readable bytes; `out` is NULL or points
/// to a writable font pointer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_font_new(
    bytes: *const u8,
    len: u32,
    out: *mut *mut Font,
) -> i32 {
    if bytes.is_null() || out.is_null() {
        return WASMOS_INVAL;
    }
    let copy: Vec<u8> = unsafe { core::slice::from_raw_parts(bytes, len as usize) }.to_vec();
    if skrifa::FontRef::new(&copy).is_err() {
        return WASMOS_ERR_VECTOR_FONT_INVALID;
    }
    let font = Box::new(Font {
        data: FontData::new(Blob::from(copy), 0),
    });
    unsafe { out.write(Box::into_raw(font)) };
    WASMOS_ERR_NONE
}

/// # Safety
/// `f` is NULL or a live font, not used again.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_font_free(f: *mut Font) {
    if !f.is_null() {
        drop(unsafe { Box::from_raw(f) });
    }
}

/// The glyphs of `text` at `size` pixels per em, the first one's origin at
/// (x, y) on the baseline, each next one advanced by the previous one's
/// advance width; a character the cmap does not map is glyph 0 (.notdef).
/// Returns the glyphs and the run's total advance.
fn layout(font: &Font, text: &str, size: f32, x: f32, y: f32) -> (Vec<Glyph>, f32) {
    let mut glyphs = Vec::new();
    // The bytes parsed when the font was made, so they parse again.
    let Ok(font_ref) = skrifa::FontRef::new(font.data.data.data()) else {
        return (glyphs, 0.0);
    };
    let charmap = font_ref.charmap();
    let metrics = font_ref.glyph_metrics(Size::new(size), LocationRef::default());
    let mut pen = 0.0f32;
    for ch in text.chars() {
        let id = charmap.map(ch).unwrap_or_default();
        glyphs.push(Glyph {
            id: id.to_u32(),
            x: x + pen,
            y,
        });
        pen += metrics.advance_width(id).unwrap_or(0.0);
    }
    (glyphs, pen)
}

/// The `len` bytes at `text` as UTF-8.
///
/// # Safety
/// `text` points to `len` readable bytes.
unsafe fn utf8<'a>(text: *const u8, len: u32) -> Result<&'a str, i32> {
    let bytes = unsafe { core::slice::from_raw_parts(text, len as usize) };
    core::str::from_utf8(bytes).map_err(|_| WASMOS_ERR_VECTOR_TEXT_INVALID)
}

/// # Safety
/// `f` is NULL or a live font; `text` is NULL or points to `len` readable
/// bytes; `advance` is NULL or points to a writable float.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wasmos_vector_measure_text(
    f: *const Font,
    text: *const u8,
    len: u32,
    size: f32,
    advance: *mut f32,
) -> i32 {
    let Some(font) = (unsafe { f.as_ref() }) else {
        return WASMOS_INVAL;
    };
    if text.is_null() || advance.is_null() || !size.is_finite() || size < 0.0 {
        return WASMOS_INVAL;
    }
    let text = match unsafe { utf8(text, len) } {
        Ok(t) => t,
        Err(e) => return e,
    };
    unsafe { advance.write(layout(font, text, size, 0.0, 0.0).1) };
    WASMOS_ERR_NONE
}

/// glifo's glyph run, unhinted, filled with the canvas's paint under its
/// transform.
///
/// # Safety
/// `c` is NULL or a live canvas; `f` is NULL or a live font; `text` is NULL or
/// points to `len` readable bytes; `advance` is NULL or points to a writable
/// float.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn wasmos_vector_fill_text(
    c: *mut Canvas,
    f: *const Font,
    text: *const u8,
    len: u32,
    size: f32,
    x: f32,
    y: f32,
    advance: *mut f32,
) -> i32 {
    let (Some(c), Some(font)) = (unsafe { canvas(c) }, unsafe { f.as_ref() }) else {
        return WASMOS_INVAL;
    };
    if text.is_null() || !size.is_finite() || size < 0.0 || !x.is_finite() || !y.is_finite() {
        return WASMOS_INVAL;
    }
    let text = match unsafe { utf8(text, len) } {
        Ok(t) => t,
        Err(e) => return e,
    };
    let (glyphs, width) = layout(font, text, size, x, y);
    // The error names glyphs glifo skipped for want of an outline (a bitmap-
    // only glyph); they draw nothing and every other glyph draws.
    let _ = c
        .ctx
        .glyph_run(&mut c.resources, &font.data)
        .font_size(size)
        .hint(false)
        .fill_glyphs(glyphs.into_iter());
    if !advance.is_null() {
        unsafe { advance.write(width) };
    }
    WASMOS_ERR_NONE
}
