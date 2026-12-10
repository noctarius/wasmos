/* PS/2 mouse driver.
 *
 * The driver is one coroutine, and it IS the entry point: registration, device
 * bring-up, the ready notification and the event loop read top to bottom, and
 * every point where it waits for IPC is a call that suspends. Because
 * initialize() is exported, tools/as_coroutine_transform.mjs keeps its signature
 * and hands the lowered task to libc's pump, which owns the coroutine runtime.
 *
 * Registration goes through the event loop, not a blocking ipc_recv on the
 * SERVICE endpoint: send-then-receive-until-the-reply-arrives discards every
 * unrelated message, so a client subscribe landing in that window is lost and
 * its sender waits forever. The polled fallback is a bounded wait driven by the
 * pump's idle hook, and the no-endpoint path parks; yielding in either place
 * pegs a core.
 *
 * The bounded sched_yield loops in the controller handshake below are NOT that
 * kind of spin: they wait on a hardware status register during bring-up, have a
 * hard iteration limit, and there is nothing to park on.
 */

import {io, std, startup} from "./wasmos";
import {notifyStep, ps2DeltaX, ps2DeltaY} from "./ps2_packet";
import {defaultLoop, EventLoop, IpcFuture, IpcMessage, OnIdle, ReplyStatus} from "./eventloop";
import {AWAIT_PENDING, Box} from "./coroutine";
import {WASMOS_ERR_DRIVER_ENDPOINT_CREATE, WASMOS_ERR_DRIVER_REGISTER} from "./wasmos_status";
import {
    io_out8,
    io_wait,
    ipc_create_endpoint,
    ipc_send,
    irq_ack,
    irq_route_ipc,
    sched_yield,
} from "./wasmos_imports";

/* TODO(mouse-startup): wire mouse driver into device-manager startup policy
 * once compositor pointer-event routing is implemented end-to-end. */

/* i8042 PS/2 controller. Port 0x64 is one address serving two registers by
 * direction -- reading it returns status, writing it issues a controller command
 * -- which is why the two names below share a value. 0x60 is the data port,
 * shared with the keyboard driver.
 *
 * The three status bits gate every access. OBF (bit 0) means a byte is waiting
 * for the host; IBF (bit 1) means the controller has not yet consumed the last
 * byte written, so a write must wait for it to CLEAR. AUX (0x20) tags a pending
 * byte as coming from the mouse: this driver reads only when it is set, and the
 * keyboard driver skips exactly those bytes, which is how one data port feeds
 * both. Reading 0x60 clears OBF and must precede the IRQ ack. */
const CTRL_STATUS_PORT: i32 = 0x64;
const CTRL_CMD_PORT: i32 = 0x64;
const CTRL_DATA_PORT: i32 = 0x60;

const STATUS_OBF: i32 = 0x01;
const STATUS_IBF: i32 = 0x02;
const STATUS_AUX: i32 = 0x20;

const SVC_IPC_REGISTER_REQ: i32 = 0x220;
const SVC_IPC_REGISTER_RESP: i32 = 0x2a0;
const PROC_IPC_NOTIFY_READY: i32 = 0x20c;

const MOUSE_IPC_SUBSCRIBE_REQ: i32 = 0x810;
const MOUSE_IPC_SUBSCRIBE_RESP: i32 = 0x890;
const MOUSE_IPC_MOVE_NOTIFY: i32 = 0x811;

const MOUSE_IRQ: i32 = 12;
const MOUSE_IPC_IRQ_EVENT: i32 = 0xff00;
/* "mous" + "e": the registry takes a packed name across two argument words. */
const MOUSE_NAME_PACKED: i32 = 0x73756f6d;
const MOUSE_NAME_TAIL: i32 = 0x65;

/* Subscriber slots. A subscribe beyond this is REFUSED (reported back as a
 * non-zero status), not queued and not displacing an existing subscriber. */
const MAX_SUBSCRIBERS: i32 = 4;
/* Idle wait when the device is polled rather than IRQ-driven. This is the pump's
 * idleIntervalMs, and its value IS the waiting strategy: it stays 0 on the
 * IRQ-driven path, meaning the pump parks indefinitely and an idle mouse costs
 * no CPU because packets arrive as IPC. It is set to this bounded value only on
 * the polling fallback, where nothing wakes the process and the idle hook must
 * drain the controller itself. */
const POLL_INTERVAL_MS: i32 = 10;

const g_loop: EventLoop = defaultLoop;
let g_mouse_ep: i32 = -1;
let g_packet_state: i32 = 0;
/* The buttons the last notify published. */
let g_buttons: i32 = 0;
let g_packet0: i32 = 0;
let g_packet1: i32 = 0;
let g_packet2: i32 = 0;
/* Bytes per movement packet: 3, or 4 once the device answered the
 * IntelliMouse handshake (initMouseDevice) and reports its wheel in the 4th. */
let g_packet_size: i32 = 3;
/* PS/2 device ID of a mouse in IntelliMouse (wheel) mode. */
const MOUSE_ID_INTELLIMOUSE: i32 = 3;
const g_subscribers: StaticArray<i32> = new StaticArray<i32>(MAX_SUBSCRIBERS);

// --------------------------------------------------------------- suspensions

/**
 * Wait for the next message no handler claimed. The re-arm belongs here: a
 * coroutine resumes by re-running this call, so the future must still be
 * settled at that moment and pending again before the next wait.
 */
@suspend
function awaitMessage(loop: EventLoop, out: Box): i32 {
    const status = loop.nextMessage().await(out);
    if (status != AWAIT_PENDING) {
        loop.rearmMessage();
    }
    return status;
}

/** Wait for a request's reply. */
@suspend
function awaitReply(request: IpcFuture, out: Box): i32 {
    return request.future.await(out);
}

// ------------------------------------------------------------------ clients

function addSubscriber(ep: i32): i32 {
    for (let i = 0; i < MAX_SUBSCRIBERS; ++i) {
        /* Ignore duplicate registrations. */
        if (unchecked(g_subscribers[i]) == ep) {
            return 0;
        }
    }
    for (let i = 0; i < MAX_SUBSCRIBERS; ++i) {
        if (unchecked(g_subscribers[i]) < 0) {
            unchecked((g_subscribers[i] = ep));
            return 0;
        }
    }
    return -1; /* full */
}

/* One-way notifications: no reply is expected, so they carry no request id and
 * need no intent. */
function notifySubscribers(dx: i32, dy: i32, buttons: i32, wheel: i32): void {
    for (let i = 0; i < MAX_SUBSCRIBERS; ++i) {
        const ep = unchecked(g_subscribers[i]);
        if (ep >= 0) {
            ipc_send(ep, g_mouse_ep, MOUSE_IPC_MOVE_NOTIFY, 0, dx, dy, buttons, wheel);
        }
    }
}

// ------------------------------------------------------------------- device

/* A refused status read ends the flush: retrying cannot make the capability
 * appear, and there is no way to tell whether the buffer still holds a byte. */
function flushOutputBuffer(): void {
    for (let i = 0; i < 64; ++i) {
        const st = io.in8(CTRL_STATUS_PORT);
        if (st < 0 || (st & STATUS_OBF) == 0) {
            return;
        }
        io.in8(CTRL_DATA_PORT);
        io_wait();
    }
}

function waitInputReady(limit: i32 = 100000): bool {
    for (let i = 0; i < limit; ++i) {
        const st = io.in8(CTRL_STATUS_PORT);
        /* A refused read will be refused every time: fail now, do not spin. */
        if (st < 0) {
            return false;
        }
        if ((st & STATUS_IBF) == 0) {
            return true;
        }
        if ((i & 0xff) == 0) {
            sched_yield();
        }
        io_wait();
    }
    return false;
}

function sendControllerCommand(cmd: i32): bool {
    if (!waitInputReady()) {
        return false;
    }
    io_out8(CTRL_CMD_PORT, cmd);
    io_wait();
    return true;
}

function sendMouseCommand(cmd: i32): bool {
    if (!sendControllerCommand(0xd4)) {
        return false;
    }
    if (!waitInputReady()) {
        return false;
    }
    io_out8(CTRL_DATA_PORT, cmd);
    io_wait();
    return true;
}

/* Returns the byte, -1 for "nothing pending" -- which a refused status read
 * joins, since without it nothing is known -- or -2 when the pending byte came
 * from the keyboard port rather than the AUX port. */
function readAuxByte(): i32 {
    const st = io.in8(CTRL_STATUS_PORT);
    if (st < 0 || (st & STATUS_OBF) == 0) {
        return -1;
    }
    if ((st & STATUS_AUX) == 0) {
        /* A keyboard byte: leave it for the keyboard driver. */
        return -2;
    }
    const byte = io.in8(CTRL_DATA_PORT);
    return byte < 0 ? -1 : byte;
}

function readAuxAck(limit: i32 = 50000): i32 {
    for (let i = 0; i < limit; ++i) {
        const v = readAuxByte();
        if (v >= 0) {
            return v;
        }
        if ((i & 0xff) == 0) {
            sched_yield();
        }
        io_wait();
    }
    return -1;
}

/* Read any byte from port 0x60 regardless of the AUX flag. Used for controller
 * command responses (CCB read etc.) that are not AUX data. */
function readDataByte(limit: i32 = 50000): i32 {
    for (let i = 0; i < limit; ++i) {
        const st = io.in8(CTRL_STATUS_PORT);
        /* A refused read will be refused every time: fail now, do not spin. */
        if (st < 0) {
            return -1;
        }
        if ((st & STATUS_OBF) != 0) {
            const byte = io.in8(CTRL_DATA_PORT);
            return byte < 0 ? -1 : byte;
        }
        if ((i & 0xff) == 0) {
            sched_yield();
        }
        io_wait();
    }
    return -1;
}

function initMouseDevice(): void {
    flushOutputBuffer();

    /* Enable the AUX port (clears the clock-disable bit in the CCB). */
    sendControllerCommand(0xa8);

    /* Read the Controller Command Byte and set bit 1 (AUX interrupt enable).
     * Without this, IRQ 12 never fires even though the AUX port is active. */
    if (waitInputReady()) {
        io_out8(CTRL_CMD_PORT, 0x20);
        io_wait();
        const ccb: i32 = readDataByte(4096);
        if (ccb >= 0) {
            const newCcb: i32 = ccb | 0x02;
            if (waitInputReady()) {
                io_out8(CTRL_CMD_PORT, 0x60);
                io_wait();
                if (waitInputReady()) {
                    io_out8(CTRL_DATA_PORT, newCcb);
                    io_wait();
                }
            }
        }
    }

    /* Restore defaults (0xF6), then enable data reporting (0xF4) so the device
     * streams movement packets. Fail-open: some virtual or slow controllers
     * delay their ACKs, and mouse support must never block system bootstrap. */
    sendMouseCommand(0xf6);
    readAuxAck(4096);

    /* IntelliMouse handshake: setting the sample rate to 200, 100, 80 in turn
     * makes a wheel mouse switch to 4-byte packets and answer Get Device ID
     * (0xF2) with 3; any other mouse keeps answering 0 and 3-byte packets.
     * Fail-open like the rest: without the answer the packets stay 3 bytes. */
    setSampleRate(200);
    setSampleRate(100);
    setSampleRate(80);
    sendMouseCommand(0xf2);
    if (readAuxAck(4096) == 0xfa && readAuxAck(4096) == MOUSE_ID_INTELLIMOUSE) {
        g_packet_size = 4;
    }
    /* The rate the handshake left set; streaming starts from here. */
    setSampleRate(100);

    sendMouseCommand(0xf4);
    readAuxAck(4096);
}

/* Set Sample Rate (0xF3): the command and its argument each get an ACK. */
function setSampleRate(rate: i32): void {
    sendMouseCommand(0xf3);
    readAuxAck(4096);
    sendMouseCommand(rate);
    readAuxAck(4096);
}

/** Accumulates a PS/2 packet (g_packet_size bytes) and publishes a completed
 * one. */
function handleAuxByte(byte: i32): void {
    if (g_packet_state == 0) {
        /* Packet sync: bit 3 must be set on the first byte. */
        if ((byte & 0x08) == 0) {
            return;
        }
        g_packet0 = byte;
        g_packet_state = 1;
        return;
    }
    if (g_packet_state == 1) {
        g_packet1 = byte;
        g_packet_state = 2;
        return;
    }
    if (g_packet_state == 2 && g_packet_size == 4) {
        g_packet2 = byte;
        g_packet_state = 3;
        return;
    }

    g_packet_state = 0;
    const p0 = g_packet0;
    const p1 = g_packet1;
    const p2 = g_packet_size == 4 ? g_packet2 : byte;
    /* IntelliMouse's 4th byte is the wheel, two's complement, positive toward
     * the user; the notify counts away from the user (evdev REL_WHEEL). */
    const wheel: i32 = g_packet_size == 4 ? -((byte << 24) >> 24) : 0;

    if ((p0 & 0xc0) != 0) {
        /* Overflow bits set: drop the packet. */
        return;
    }

    /* A packet moves up to 255 counts each way; MOUSE_IPC_MOVE_NOTIFY carries
     * at most 127, so a larger move goes out as several notifies. Buttons and
     * wheel belong to where the move ENDS: the compositor hit-tests a press at
     * the notify that carries it, so every step but the last repeats the
     * buttons already published and carries no wheel (as virtio-input does). */
    let dx: i32 = ps2DeltaX(p0, p1);
    let dy: i32 = ps2DeltaY(p0, p2);
    const buttons: i32 = p0 & 0x07;
    do {
        const sx = notifyStep(dx);
        const sy = notifyStep(dy);
        dx -= sx;
        dy -= sy;
        const last = dx == 0 && dy == 0;
        notifySubscribers(sx, sy, last ? buttons : g_buttons, last ? wheel : 0);
    } while (dx != 0 || dy != 0);
    g_buttons = buttons;
}

/** The registry's reply is only useful if it reports success. */
class RegisterReply extends ReplyStatus {
    call(reply: IpcMessage): i32 {
        return reply.type == SVC_IPC_REGISTER_RESP && reply.arg0 == 0
            ? 0
            : WASMOS_ERR_DRIVER_REGISTER;
    }
}

/** Drains the controller between polls when the device is not IRQ-driven. */
class AuxDrain extends OnIdle {
    call(): void {
        for (;;) {
            const byte = readAuxByte();
            if (byte < 0) {
                return;
            }
            handleAuxByte(byte);
            io_wait();
        }
    }
}

// ------------------------------------------------------------- the whole job

/**
 * The driver, in order. Each await is a point where it stops and the process
 * parks; between them this is ordinary code.
 */
@coroutine
export function initialize(): i32 {
    // proc.endpoint comes from the spawn-info contract, not an entry arg.
    let procEndpoint: i32 = startup.procEndpoint();
    let slot: i32 = 0;
    for (slot = 0; slot < MAX_SUBSCRIBERS; ++slot) {
        unchecked((g_subscribers[slot] = -1));
    }

    g_mouse_ep = ipc_create_endpoint();
    if (g_mouse_ep < 0) {
        std.printf("[mouse] no IPC endpoint\n");
        return WASMOS_ERR_DRIVER_ENDPOINT_CREATE;
    }
    g_loop.init(g_mouse_ep, 1);

    let registration: IpcFuture = new IpcFuture(new RegisterReply());
    if (
        registration.send(
            g_loop,
            procEndpoint,
            g_mouse_ep,
            SVC_IPC_REGISTER_REQ,
            MOUSE_NAME_PACKED,
            MOUSE_NAME_TAIL,
            0,
            0,
        ) === null
    ) {
        return WASMOS_ERR_DRIVER_REGISTER;
    }
    /* Client traffic racing the handshake is dispatched while this waits, rather
     * than dropped. Reaching the next line IS the success case: a rejected await
     * fails the coroutine rather than returning. */
    let registered: i32 = awaitReply(registration);

    initMouseDevice();

    let irqRouted: i32 = irq_route_ipc(MOUSE_IRQ, g_mouse_ep);
    if (irqRouted == 0) {
        std.printf("[mouse] driver starting (IRQ-driven)\n");
    } else {
        /* AUX bytes do not arrive as IPC, so the pump reads them between bounded
         * waits instead of parking indefinitely. */
        std.printf("[mouse] IRQ route failed, falling back to polling\n");
        g_loop.idle = new AuxDrain();
        g_loop.idleIntervalMs = POLL_INTERVAL_MS;
    }

    /* The process manager acks this; awaiting the ack consumes it rather than
     * leaving it to arrive later as an unrecognised message. */
    let ready: IpcFuture = new IpcFuture(null);
    if (ready.send(g_loop, procEndpoint, g_mouse_ep, PROC_IPC_NOTIFY_READY, 0, 0, 0, 0) !== null) {
        let acked: i32 = awaitReply(ready);
    }

    for (;;) {
        let msg: IpcMessage = awaitMessage(g_loop);
        if (msg.type == MOUSE_IPC_SUBSCRIBE_REQ) {
            if (msg.source >= 0) {
                let ok: i32 = addSubscriber(msg.source);
                ipc_send(
                    msg.source,
                    g_mouse_ep,
                    MOUSE_IPC_SUBSCRIBE_RESP,
                    msg.requestId,
                    ok,
                    0,
                    0,
                    0,
                );
            }
        } else if (msg.type == MOUSE_IPC_IRQ_EVENT) {
            let byte: i32 = readAuxByte();
            /* Ack only after the data-port read: that read clears OBF, which is
             * what lets the i8042 drop the line. The kernel programs ISA IRQs
             * level-triggered in IOAPIC mode (src/kernel/arch/x86_64/ioapic.c),
             * so unmasking with OBF still set re-delivers at once. */
            irq_ack(MOUSE_IRQ);
            if (byte >= 0) {
                handleAuxByte(byte);
            }
        }
        /* Any other message type is not part of this protocol; dropping it is
         * deliberate. */
    }
}
