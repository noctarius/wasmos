import {ipc, startup} from "./wasmos";
import {WASMOS_ERR_NONE} from "./wasmos_status";

const SVC_IPC_LOOKUP_REQ: i32 = 0x221;
const SVC_IPC_LOOKUP_RESP: i32 = 0x2a1;

const GFX_IPC_ABI_MAGIC: i32 = 0x47465850;
const GFX_IPC_ABI_VERSION: i32 = 2;
const GFX_IPC_CREATE_WINDOW: i32 = 0x0200;
const GFX_IPC_GET_SURFACE_SPEC: i32 = 0x0210;
const GFX_IPC_ATTACH_SURFACE: i32 = 0x0211;
const GFX_IPC_DETACH_SURFACE: i32 = 0x0212;
const GFX_IPC_PRESENT_WINDOW: i32 = 0x0205;
const GFX_IPC_EVENTS_PENDING: i32 = 0x021c;
const GFX_IPC_FETCH_EVENTS: i32 = 0x021d;
const GFX_IPC_RESP: i32 = 0x0280;
/* abi/opcodes.yaml, system band: the kernel's word that a peer ended. */
const WASMOS_IPC_HANGUP: i32 = 0xff03;
const GFX_IPC_DESTROY_WINDOW: i32 = 0x0201;
const GFX_IPC_SET_WINDOW_TITLE: i32 = 0x020e;

const GFX_EVENT_NONE: i32 = 0;
const GFX_EVENT_POINTER: i32 = 4;
const GFX_EVENT_CLOSE_REQUEST: i32 = 5;
const GFX_EVENT_RESIZE: i32 = 6;

const PAGE_SIZE: i32 = 4096;
const TITLE_BYTES_MAX: i32 = 127;
// The compositor only reads the title, so the borrow carries READ alone.
const BUFFER_GRANT_READ: i32 = 0x1;
// The compositor writes fetched events into the event buffer.
const BUFFER_GRANT_WRITE: i32 = 0x2;
// gfx_event_record_t (gfx_ipc.h): window_id, event_type, arg1, arg2, arg3.
const EVENT_RECORD_WORDS: i32 = 5;
const EVENT_RECORD_BYTES: i32 = EVENT_RECORD_WORDS * 4;
const EVENT_BATCH: i32 = 32;


@external("wasmos", "ipc_endpoint_owner") declare function ipc_endpoint_owner(endpoint: i32): i32;


@external("wasmos", "xfer_buffer_acquire") declare function xfer_buffer_acquire(
    minimumSize: i32,
): i32;


@external("wasmos", "xfer_buffer_borrow") declare function xfer_buffer_borrow(
    grantee: i32,
    bufferId: i32,
    flags: i32,
): i32;


@external("wasmos", "xfer_buffer_map") declare function xfer_buffer_map(bufferId: i32): i32;


@external("wasmos", "xfer_buffer_unmap") declare function xfer_buffer_unmap(bufferId: i32): i32;


@external("wasmos", "xfer_buffer_release") declare function xfer_buffer_release(bufferId: i32): i32;


@external("wasmos", "xfer_buffer_read") declare function xfer_buffer_read(
    bufferId: i32,
    dst: usize,
    len: i32,
    offset: i32,
): i32;


@external("wasmos", "sched_yield") declare function sched_yield(): i32;

// Bit masks for the pointer button state carried by GFX_EVENT_POINTER, for use
// with Context.pointerPressed and Context.activate.
export const POINTER_LEFT: u32 = 1;
export const POINTER_RIGHT: u32 = 2;
export const POINTER_MIDDLE: u32 = 4;

// Axis-aligned rectangle in window pixels. Used for hit-testing, not drawing;
// the Surface methods take loose coordinates.
export class Rect {
    constructor(
        public x: i32 = 0,
        public y: i32 = 0,
        public w: i32 = 0,
        public h: i32 = 0,
    ) {}
}

// A clickable region. This binding is immediate-mode: a Button carries only its
// bounds, has no appearance of its own, and does not join any component tree.
// The app draws it each frame and asks Context.activate whether it was clicked.
export class Button {
    bounds: Rect;

    constructor(x: i32 = 0, y: i32 = 0, w: i32 = 0, h: i32 = 0) {
        this.bounds = new Rect(x, y, w, h);
    }

    // Move/resize the region. Typically called every frame from the renderer so
    // the hit area follows the layout it just drew.
    setBounds(x: i32, y: i32, w: i32, h: i32): void {
        this.bounds.x = x;
        this.bounds.y = y;
        this.bounds.w = w;
        this.bounds.h = h;
    }
}

function alignUp(value: i32, alignment: i32): i32 {
    return (value + (alignment - 1)) & ~(alignment - 1);
}

function packVersionOpcode(version: i32, opcode: i32): i32 {
    return (version << 16) | (opcode & 0xffff);
}

function packName16(name: string): StaticArray<i32> {
    const args = new StaticArray<i32>(4);
    const bytes = Uint8Array.wrap(String.UTF8.encode(name, true));
    for (let i = 0; i < 16 && i < bytes.length - 1; i++) {
        const slot = i >> 2;
        const shift = (i & 3) << 3;
        unchecked((args[slot] = unchecked(args[slot]) | ((bytes[i] as i32) << shift)));
    }
    return args;
}

function copyBytes(dst: i32, src: Uint8Array, len: i32): void {
    memory.copy(dst, src.dataStart as usize, len as usize);
}

function zeroMemory(dst: i32, len: i32): void {
    memory.fill(dst, 0, len);
}

// Drawing interface over the window's shared buffer, obtained from
// Context.beginFrame and only meaningful until the matching endFrame. Every
// method writes 0xAARRGGBB pixels directly with no blending, and clips to the
// window; drawing before a buffer is mapped is a silent no-op. The pixels of a
// new frame are whatever the previous frame left, so a full clear is the
// caller's job.
export class Surface {
    constructor(private ctx: Context) {}

    // Overwrite the whole window with a single colour.
    clear(color: u32): void {
        this.fillRect(0, 0, this.ctx.contentWidth(), this.ctx.contentHeight(), color);
    }

    // Fill a rectangle, clipped to the window. A non-positive width or height
    // draws nothing.
    fillRect(x: i32, y: i32, w: i32, h: i32, color: u32): void {
        this.ctx.fillRectInternal(x, y, w, h, color);
    }

    // Draw a `thickness`-pixel border inset inside the rectangle (the edges are
    // painted within it, not around it). A non-positive thickness draws nothing.
    strokeRect(x: i32, y: i32, w: i32, h: i32, thickness: i32, color: u32): void {
        this.ctx.strokeRectInternal(x, y, w, h, thickness, color);
    }

    // Fill a disc of `radius` pixels centred on (cx, cy). Unantialiased, and a
    // non-positive radius draws nothing.
    fillCircle(cx: i32, cy: i32, radius: i32, color: u32): void {
        this.ctx.fillCircleInternal(cx, cy, radius, color);
    }

    // Draw one digit from the built-in 3x5 bitmap font with its top-left at
    // (x, y), each font pixel expanded to `scale` screen pixels. Only 0-8 are
    // available; see drawDigit3x5Internal.
    drawDigit3x5(x: i32, y: i32, digit: i32, scale: i32, color: u32): void {
        this.ctx.drawDigit3x5Internal(x, y, digit, scale, color);
    }
}

// One compositor window plus its shared framebuffer and input state.
//
// This is a self-contained immediate-mode client, not a binding to the C libui:
// it speaks the gfx IPC protocol directly and offers no components, layout,
// text rendering or event callbacks. A frame is beginFrame -> draw -> endFrame,
// and input is polled with pump/pointerPressed rather than dispatched.
export class Context {
    private procEndpoint: i32 = -1;
    private gfxEndpoint: i32 = -1;
    // Endpoint the compositor queues the window's events for; it is the
    // window's owner (source of CREATE_WINDOW). GFX_IPC_EVENTS_PENDING and the
    // replies to the event fetches arrive there, and pump() blocks on it, so an
    // idle UI sleeps rather than polling. Other requests use ipc.call's private
    // reply endpoint; compositor ownership is per-process so that separation
    // is allowed.
    private eventEndpoint: i32 = -1;
    // The event buffer this client owns and lends the compositor WRITE, and
    // the request id of the fetch waiting for its reply (0 for none).
    private eventBufferId: i32 = 0;
    private fetchRequestId: i32 = 0;
    private nextFetchId: i32 = 1;
    private gfxOwnerPid: i32 = -1;
    private windowId: i32 = -1;
    private width: i32 = 0;
    private height: i32 = 0;
    private strideBytes: i32 = 0;
    private bufferId: i32 = 0;
    private borrowId: i32 = -1;
    private mappedPtr: i32 = 0;
    private mappedLen: i32 = 0;
    private titleBufferId: i32 = -1;
    private titleBorrowId: i32 = -1;
    private titlePtr: i32 = 0;
    private closeRequestedFlag: bool = false;
    private peerGoneFlag: bool = false;
    private pointerXValue: i32 = 0;
    private pointerYValue: i32 = 0;
    private pointerButtonsValue: u32 = 0;
    private previousButtons: u32 = 0;
    private surface: Surface = new Surface(this);

    // Create a `width` x `height` window titled `title`, returning null on any
    // failure. Takes the process-manager endpoint from startup argument 0, so
    // it only works in a spawned WASMOS app, and blocks while it looks the gfx
    // service up (retrying up to 4096 times with sched_yield before giving up).
    // A returned Context owns a window, its surface and two font buffers
    // that destroy() releases.
    //
    // TODO: Once the AssemblyScript build grows a real Wasm link step, replace
    // the transport-backed implementation here with the shared C libui shim ABI.
    static open(width: i32, height: i32, title: string): Context | null {
        const procEndpoint = startup.arg(0);
        if (procEndpoint <= 0 || width <= 0 || height <= 0) {
            return null;
        }

        const ctx = new Context();
        ctx.procEndpoint = procEndpoint;
        ctx.gfxEndpoint = ctx.lookupService("gfx");
        if (ctx.gfxEndpoint <= 0) {
            return null;
        }
        ctx.gfxOwnerPid = ipc_endpoint_owner(ctx.gfxEndpoint);
        if (ctx.gfxOwnerPid <= 0) {
            return null;
        }
        ctx.eventEndpoint = ipc.createEndpoint();
        if (ctx.eventEndpoint < 0) {
            return null;
        }

        // Create the window sourced from the event endpoint so it becomes the
        // window owner its events are queued for; block for the reply there.
        if (
            !ipc.reply(
                ctx.gfxEndpoint,
                ctx.eventEndpoint,
                GFX_IPC_CREATE_WINDOW,
                1,
                width,
                height,
                GFX_IPC_ABI_MAGIC,
                packVersionOpcode(GFX_IPC_ABI_VERSION, GFX_IPC_CREATE_WINDOW),
            )
        ) {
            return null;
        }
        const create = ipc.recv(ctx.eventEndpoint);
        if (create == null || create.type != 0x0280 || create.arg0 != WASMOS_ERR_NONE) {
            return null;
        }

        ctx.windowId = create.arg1;
        ctx.width = width;
        ctx.height = height;
        if (
            !ctx.ensureTitleBuffer() ||
            !ctx.setTitle(title) ||
            !ctx.allocateBuffer(width, height) ||
            !ctx.bindEvents()
        ) {
            ctx.destroy();
            return null;
        }
        return ctx;
    }

    // Release the window, the shared buffer and both mappings, and reset the ids
    // so a second call is harmless. Drawing after this does nothing. Releasing
    // the title buffer cascade-revokes the compositor's borrow of it, so there
    // is nothing to unborrow explicitly.
    destroy(): void {
        if (this.eventBufferId > 0) {
            let _release = xfer_buffer_release(this.eventBufferId);
        }
        this.eventBufferId = 0;
        this.fetchRequestId = 0;
        if (this.titleBufferId > 0) {
            if (this.titlePtr != 0) {
                let _unmap = xfer_buffer_unmap(this.titleBufferId);
            }
            let _release = xfer_buffer_release(this.titleBufferId);
        }
        this.titleBufferId = -1;
        this.titleBorrowId = -1;
        this.titlePtr = 0;
        if (this.windowId > 0 && this.gfxEndpoint > 0) {
            let _ = ipc.call(this.gfxEndpoint, GFX_IPC_DESTROY_WINDOW, this.windowId, 0, 0, 0);
        }
        // Withdrawn after the window is destroyed: DETACH is refused while the
        // surface is still the window's current buffer.
        this.releaseSurface();
        this.windowId = -1;
    }

    // True once the compositor has asked this window to close. Only updated by
    // pump, so it changes between iterations of the app's own loop.
    shouldClose(): bool {
        return this.closeRequestedFlag;
    }

    // Marks the window gone when the last ipc.call ended because the
    // compositor was gone (ipc.peerGone), like the hangup in pump.
    private notePeerGone(): void {
        if (ipc.peerGone()) {
            this.peerGoneFlag = true;
            this.closeRequestedFlag = true;
        }
    }

    // True once the compositor ended, taking the window with it; shouldClose()
    // is true then too. An app exits with WASMOS_PEER_GONE, and a supervised
    // one is started again against the restarted compositor.
    peerGone(): bool {
        return this.peerGoneFlag;
    }

    // Current window size in pixels. It changes when pump handles a resize
    // event, so a layout computed from it is only valid for the current frame.
    contentWidth(): i32 {
        return this.width;
    }

    contentHeight(): i32 {
        return this.height;
    }

    // Last pointer position seen for this window, in window pixels. Retains the
    // last value while the pointer is elsewhere; it is not clamped or reset.
    pointerX(): i32 {
        return this.pointerXValue;
    }

    pointerY(): i32 {
        return this.pointerYValue;
    }

    // Start a frame. Returns the context's single Surface — the same object
    // every time, not a new buffer — so drawing is always into the currently
    // mapped shared buffer.
    beginFrame(): Surface {
        return this.surface;
    }

    // Flush the shared buffer and present it. Returns true when the compositor
    // acknowledged the present, false when the window is not fully set up, the
    // flush failed, or the compositor refused (which also happens when the
    // window resized underneath this frame).
    //
    // No write-back before the present: xfer_buffer_map places the surface's own
    // frames in this app's linear memory, so the pixels just written ARE what
    // the compositor reads through its borrow (tests/test_xfer_map_alias.py).
    endFrame(): bool {
        if (
            this.bufferId <= 0 ||
            this.mappedPtr == 0 ||
            this.gfxEndpoint <= 0 ||
            this.windowId <= 0 ||
            this.bufferId == 0
        ) {
            return false;
        }
        const reply = ipc.call(
            this.gfxEndpoint,
            GFX_IPC_PRESENT_WINDOW,
            this.windowId,
            this.bufferId,
            0,
            0,
        );
        this.notePeerGone();
        return reply != null && reply.type == 0x0280 && reply.arg0 == WASMOS_ERR_NONE;
    }

    // Block for one message on the event endpoint and act on it: the
    // compositor's GFX_IPC_EVENTS_PENDING starts a fetch, and the fetch's reply
    // carries the window's events, which are processed. Returns the number of
    // events handled (0 for any other message). The caller loops, so the
    // thread sleeps in the kernel between messages instead of polling.
    // `limit` is ignored.
    pump(limit: i32 = 8): i32 {
        this.previousButtons = this.pointerButtonsValue;
        const reply = ipc.recv(this.eventEndpoint);
        // Only the compositor sends to the event endpoint, so the kernel's
        // hangup there means the compositor ended.
        if (reply != null && reply.type == WASMOS_IPC_HANGUP) {
            this.peerGoneFlag = true;
            this.closeRequestedFlag = true;
            return 1;
        }
        if (reply == null || reply.source != this.gfxEndpoint) {
            return 0;
        }
        if (reply.type == GFX_IPC_EVENTS_PENDING) {
            this.fetchEvents();
            return 0;
        }
        if (this.fetchRequestId == 0 || reply.requestId != this.fetchRequestId) {
            return 0;
        }
        this.fetchRequestId = 0;
        if (reply.type != GFX_IPC_RESP || reply.arg0 != WASMOS_ERR_NONE) {
            return 0;
        }
        let count = reply.arg1;
        if (count > EVENT_BATCH) {
            count = EVENT_BATCH;
        }
        // Copied out before the next fetch can rewrite the buffer.
        const records = new StaticArray<i32>(EVENT_BATCH * EVENT_RECORD_WORDS);
        if (
            count > 0 &&
            xfer_buffer_read(
                this.eventBufferId,
                changetype<usize>(records),
                count * EVENT_RECORD_BYTES,
                0,
            ) != 0
        ) {
            count = 0;
        }
        if (reply.arg2 > 0) {
            this.fetchEvents();
        }
        let handled = 0;
        for (let i = 0; i < count; i++) {
            if (
                this.applyEvent(
                    records[i * EVENT_RECORD_WORDS + 1],
                    records[i * EVENT_RECORD_WORDS + 2],
                    records[i * EVENT_RECORD_WORDS + 3],
                )
            ) {
                handled++;
            }
        }
        return handled;
    }

    // One fetched event: its type and two payload words. False for
    // GFX_EVENT_NONE.
    private applyEvent(eventType: i32, arg1: i32, arg2: i32): bool {
        if (eventType == GFX_EVENT_NONE) {
            return false;
        }
        if (eventType == GFX_EVENT_POINTER) {
            if (arg1 == this.windowId) {
                this.pointerXValue = arg2 & 0xfff;
                this.pointerYValue = (arg2 >>> 12) & 0xfff;
                this.pointerButtonsValue = ((arg2 >>> 24) & 0xff) as u32;
            }
        } else if (eventType == GFX_EVENT_CLOSE_REQUEST && arg1 == this.windowId) {
            this.closeRequestedFlag = true;
        } else if (eventType == GFX_EVENT_RESIZE && arg1 == this.windowId) {
            const newWidth = arg2 & 0xffff;
            const newHeight = (arg2 >>> 16) & 0xffff;
            if (newWidth > 0 && newHeight > 0) {
                this.resizeTo(newWidth, newHeight);
            }
        }
        return true;
    }

    // Ask for the window's queued events from the event endpoint, unless a
    // fetch is already out; pump() takes the reply. Never waits.
    private fetchEvents(): void {
        if (this.fetchRequestId != 0 || this.eventBufferId <= 0) {
            return;
        }
        const id = this.nextFetchId++;
        if (
            ipc.reply(
                this.gfxEndpoint,
                this.eventEndpoint,
                GFX_IPC_FETCH_EVENTS,
                id,
                this.eventBufferId,
                0,
                EVENT_BATCH * EVENT_RECORD_BYTES,
                0,
            )
        ) {
            this.fetchRequestId = id;
        }
    }

    // Own the event buffer, lend it to the compositor WRITE, and fetch
    // whatever is already queued.
    private bindEvents(): bool {
        const bid = xfer_buffer_acquire(EVENT_BATCH * EVENT_RECORD_BYTES);
        if (bid <= 0) {
            return false;
        }
        if (xfer_buffer_borrow(this.gfxEndpoint, bid, BUFFER_GRANT_WRITE) <= 0) {
            let _ = xfer_buffer_release(bid);
            return false;
        }
        this.eventBufferId = bid;
        this.fetchEvents();
        return true;
    }

    // Set the window title, returning true when the compositor acknowledged it.
    // The string is UTF-8 encoded into a transfer buffer lent to the compositor
    // and truncated to 127 bytes — by byte, so it can split a multi-byte
    // sequence. Blocks for one compositor round trip.
    setTitle(title: string): bool {
        if (!this.ensureTitleBuffer()) {
            return false;
        }
        const bytes = Uint8Array.wrap(String.UTF8.encode(title, false));
        let len = bytes.length;
        if (len <= 0) {
            len = 1;
            store<u8>(this.titlePtr, 0);
        } else {
            if (len > TITLE_BYTES_MAX) {
                len = TITLE_BYTES_MAX;
            }
            copyBytes(this.titlePtr, bytes, len);
            store<u8>(this.titlePtr + len, 0);
        }
        // No write-back: the mapping IS the buffer's frames
        // (tests/test_xfer_map_alias.py), so the bytes written above are already
        // what the compositor reads through its borrow.
        const reply = ipc.call(
            this.gfxEndpoint,
            GFX_IPC_SET_WINDOW_TITLE,
            this.windowId,
            this.titleBufferId,
            this.titleBorrowId,
            len,
        );
        this.notePeerGone();
        return reply != null && reply.type == 0x0280 && reply.arg0 == WASMOS_ERR_NONE;
    }

    // True when the last known pointer position lies inside `rect`, with the
    // left/top edges inside and the right/bottom edges outside. Says nothing
    // about button state.
    hitTest(rect: Rect): bool {
        return (
            this.pointerXValue >= rect.x &&
            this.pointerYValue >= rect.y &&
            this.pointerXValue < rect.x + rect.w &&
            this.pointerYValue < rect.y + rect.h
        );
    }

    // True on the frame where `button` is clicked: a press edge for `mask`
    // combined with the pointer being inside the button's bounds. Call it once
    // per frame after pump — the edge stays true until the next pump.
    activate(button: Button, mask: u32 = POINTER_LEFT): bool {
        return this.pointerPressed(mask) && this.hitTest(button.bounds);
    }

    // True when any button in `mask` is down now and was up at the previous
    // pump, i.e. a press edge rather than a held button. Releases are not
    // reported.
    pointerPressed(mask: u32): bool {
        return (this.pointerButtonsValue & mask) != 0 && (this.previousButtons & mask) == 0;
    }

    // Yield the CPU to the scheduler. pump already blocks until an event
    // arrives, so this is only needed by a loop that also does work between
    // frames and wants to be a good citizen.
    yield(): void {
        let _ = sched_yield();
    }

    // Implementation behind Surface.fillRect. Public only because Surface holds
    // the Context by reference rather than the framebuffer; prefer the Surface
    // methods. Clips to the window and no-ops without a mapped buffer.
    fillRectInternal(x: i32, y: i32, w: i32, h: i32, color: u32): void {
        if (this.mappedPtr == 0 || w <= 0 || h <= 0) {
            return;
        }
        let x0 = x < 0 ? 0 : x;
        let y0 = y < 0 ? 0 : y;
        let x1 = x + w;
        let y1 = y + h;
        if (x1 > this.width) x1 = this.width;
        if (y1 > this.height) y1 = this.height;
        if (x0 >= x1 || y0 >= y1) {
            return;
        }
        for (let yy = y0; yy < y1; yy++) {
            const row = this.mappedPtr + yy * this.strideBytes;
            for (let xx = x0; xx < x1; xx++) {
                store<u32>(row + (xx << 2), color);
            }
        }
    }

    // Implementation behind Surface.strokeRect: four inset edge fills. A
    // thickness above half the rectangle overdraws the middle.
    strokeRectInternal(x: i32, y: i32, w: i32, h: i32, thickness: i32, color: u32): void {
        if (thickness <= 0 || w <= 0 || h <= 0) {
            return;
        }
        this.fillRectInternal(x, y, w, thickness, color);
        this.fillRectInternal(x, y + h - thickness, w, thickness, color);
        this.fillRectInternal(x, y, thickness, h, color);
        this.fillRectInternal(x + w - thickness, y, thickness, h, color);
    }

    // Implementation behind Surface.fillCircle: a hard-edged distance test over
    // the bounding box, so the edge is aliased and cost is O(radius^2).
    fillCircleInternal(cx: i32, cy: i32, radius: i32, color: u32): void {
        if (radius <= 0 || this.mappedPtr == 0) {
            return;
        }
        const r2 = radius * radius;
        for (let dy = -radius; dy <= radius; dy++) {
            const yy = cy + dy;
            if (yy < 0 || yy >= this.height) continue;
            for (let dx = -radius; dx <= radius; dx++) {
                if (dx * dx + dy * dy > r2) continue;
                const xx = cx + dx;
                if (xx < 0 || xx >= this.width) continue;
                store<u32>(this.mappedPtr + yy * this.strideBytes + (xx << 2), color);
            }
        }
    }

    // Draws digits 0-8 from a 3x5 bitmap font, scaled by `scale`.
    // FIXME: the glyph table has no '9', so drawDigit3x5(9) draws nothing.
    drawDigit3x5Internal(x: i32, y: i32, digit: i32, scale: i32, color: u32): void {
        if (digit < 0 || digit > 8 || scale <= 0) {
            return;
        }
        const glyphs = StaticArray.fromArray<i32>([
            0b111101101101111, 0b010110010010111, 0b111001111100111, 0b111001111001111,
            0b101101111001001, 0b111100111001111, 0b111100111101111, 0b111001001001001,
            0b111101111101111,
        ]);
        const bits = unchecked(glyphs[digit]);
        for (let row = 0; row < 5; row++) {
            for (let col = 0; col < 3; col++) {
                const bit = 14 - (row * 3 + col);
                if (((bits >> bit) & 1) != 0) {
                    this.fillRectInternal(x + col * scale, y + row * scale, scale, scale, color);
                }
            }
        }
    }

    private lookupService(name: string): i32 {
        const packed = packName16(name);
        for (let attempt = 0; attempt < 4096; attempt++) {
            const reply = ipc.call(
                this.procEndpoint,
                SVC_IPC_LOOKUP_REQ,
                unchecked(packed[0]),
                unchecked(packed[1]),
                unchecked(packed[2]),
                unchecked(packed[3]),
            );
            if (reply != null && reply.type == SVC_IPC_LOOKUP_RESP && reply.arg0 != -1) {
                return reply.arg0;
            }
            let _ = sched_yield();
        }
        return -1;
    }

    // The title buffer is OWNED here and lent READ to the compositor, per the
    // transfer-buffer contract: the client of an exchange owns the buffer and
    // the server is a transient grantee. The borrow addresses the compositor's
    // ENDPOINT, so no pid lookup is involved.
    private ensureTitleBuffer(): bool {
        if (this.titleBufferId > 0 && this.titlePtr != 0) {
            return true;
        }
        this.titleBufferId = xfer_buffer_acquire(PAGE_SIZE);
        if (this.titleBufferId <= 0) {
            return false;
        }
        this.titleBorrowId = xfer_buffer_borrow(
            this.gfxEndpoint,
            this.titleBufferId,
            BUFFER_GRANT_READ,
        );
        if (this.titleBorrowId <= 0) {
            let _ = xfer_buffer_release(this.titleBufferId);
            this.titleBufferId = -1;
            return false;
        }
        this.titlePtr = xfer_buffer_map(this.titleBufferId);
        if (this.titlePtr < 0) {
            this.titlePtr = 0;
            let _ = xfer_buffer_release(this.titleBufferId);
            this.titleBufferId = -1;
            this.titleBorrowId = -1;
            return false;
        }
        zeroMemory(this.titlePtr, PAGE_SIZE);
        return true;
    }

    private resizeTo(width: i32, height: i32): bool {
        if (width == this.width && height == this.height) {
            return true;
        }
        this.width = width;
        this.height = height;
        return this.allocateBuffer(width, height);
    }

    // The surface is OWNED here and lent READ to the compositor: a server cannot
    // own a buffer it hands to a client, because release is owner-only and
    // nothing tells a server when a client stopped reading.
    private allocateBuffer(width: i32, height: i32): bool {
        this.releaseSurface();

        const spec = ipc.call(this.gfxEndpoint, GFX_IPC_GET_SURFACE_SPEC, this.windowId, 0, 0, 0);
        this.notePeerGone();
        if (spec == null || spec.type != 0x0280 || spec.arg0 != WASMOS_ERR_NONE) {
            return false;
        }
        this.strideBytes = spec.arg1;
        const surfaceBytes = spec.arg2;
        if (surfaceBytes <= 0) {
            return false;
        }
        const bid = xfer_buffer_acquire(surfaceBytes);
        if (bid <= 0) {
            return false;
        }
        const borrow = xfer_buffer_borrow(this.gfxEndpoint, bid, BUFFER_GRANT_READ);
        if (borrow <= 0) {
            let _ = xfer_buffer_release(bid);
            return false;
        }
        const mapped = xfer_buffer_map(bid);
        if (mapped < 0) {
            let _ = xfer_buffer_release(bid);
            return false;
        }
        const attach = ipc.call(
            this.gfxEndpoint,
            GFX_IPC_ATTACH_SURFACE,
            this.windowId,
            bid,
            borrow,
            0,
        );
        this.notePeerGone();
        if (attach == null || attach.type != 0x0280 || attach.arg0 != WASMOS_ERR_NONE) {
            let _unmap = xfer_buffer_unmap(bid);
            let _release = xfer_buffer_release(bid);
            return false;
        }
        this.bufferId = bid;
        this.borrowId = borrow;
        this.mappedPtr = mapped;
        this.mappedLen = this.strideBytes * height;
        return true;
    }

    // Withdraw and release the lent surface, in that order: releasing under a
    // live borrow would leave the compositor reading revoked frames, and only
    // the acknowledged detach tells it to drop its mapping.
    private releaseSurface(): void {
        if (this.bufferId <= 0) {
            return;
        }
        let _detach = ipc.call(
            this.gfxEndpoint,
            GFX_IPC_DETACH_SURFACE,
            this.windowId,
            this.bufferId,
            0,
            0,
        );
        let _unmap = xfer_buffer_unmap(this.bufferId);
        let _release = xfer_buffer_release(this.bufferId);
        this.bufferId = 0;
        this.borrowId = 0;
        this.mappedPtr = 0;
        this.mappedLen = 0;
    }
}
