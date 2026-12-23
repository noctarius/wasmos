/* uart16550.ts - the 16550 UART backend: x86_64 COM ports, reached through an
 * I/O window. The driver around it is serial_core.ts; this file is the chip.
 *
 * Registers are byte offsets in the window: +0 the receive/transmit holding
 * register (and, with DLAB set, the low divisor byte), +1 the Interrupt Enable
 * Register (high divisor byte under DLAB), +2 the FIFO control register, +3 the
 * line control register holding DLAB, +4 modem control, +5 the Line Status
 * Register. Only those used more than once are named; the rest appear as bare
 * offsets in init(), where the write order matters more than the names. In the
 * line status register bit 0 (0x01) is "receive data available" and bit 5
 * (0x20) is "transmit holding register empty". */

import {io} from "./wasmos";
import {io_region_out8} from "./wasmos_imports";
import {REGION, runSerial, Uart} from "./serial_core";
import {CONSOLE_PORT} from "./serial_name";

const REG_IER: i32 = 1;
const REG_LCR: i32 = 3;
const REG_STATUS: i32 = 5;

/* Line control as the kernel leaves COM1, and COM2 when present, at boot
 * (platform_x86_64.c, at 115200 baud): 8 data bits, no parity, one stop bit,
 * DLAB clear. */
const LCR_8N1: i32 = 0x03;

/* COM1's IRQ; its base is CONSOLE_PORT. */
const CONSOLE_IRQ: i32 = 4;

class Uart16550 extends Uart {
    constructor() {
        super();
        this.base = CONSOLE_PORT;
        this.irq = CONSOLE_IRQ;
    }

    windowLabel(): string {
        return "io";
    }

    /* COM1 is the console when the firmware names none. */
    defaultConsole(): bool {
        return this.base == CONSOLE_PORT;
    }

    /* The console UART is shared while this runs: the kernel transmits on it
     * from any CPU, under no lock this driver takes -- all console output until
     * the vt registers its console ring, the vt's serial-bound slot after that
     * (serial_owner_write), and panic and stall reports at any time
     * (src/kernel/serial.c). So init() changes nothing a concurrent byte passes
     * through:
     *  - DLAB (LCR bit 7) is set only on a port whose line control is not
     *    already 8N1. While DLAB is set, offset 0 is the divisor latch, so a
     *    byte another writer sends then sets the divisor and is never
     *    transmitted (16550 datasheet, register summary). A port already at
     *    8N1 was set up before -- COM1 and COM2 by the kernel at 115200, any
     *    other by the firmware -- and keeps its divisor.
     *  - FCR is written with neither reset bit: bit 2 would discard what the
     *    transmit FIFO holds, bit 1 what the receive FIFO holds (it may hold
     *    keys typed before the driver started). On a port whose FIFO is
     *    already on (COM1, COM2) the write changes nothing else. On any other
     *    port it turns the FIFO on, and a 16550 clears both FIFOs whenever FCR
     *    bit 0 changes; no other writer uses such a port, and the serial core
     *    drains its receive side before init() (runSerial). */
    init(): void {
        io_region_out8(REGION, REG_IER, 0x00); /* disable interrupts during setup */
        if (io.regionIn8(REGION, REG_LCR) != LCR_8N1) {
            io_region_out8(REGION, REG_LCR, 0x80); /* DLAB on */
            io_region_out8(REGION, 0, 0x01); /* divisor low (115200) */
            io_region_out8(REGION, 1, 0x00); /* divisor high */
            io_region_out8(REGION, REG_LCR, LCR_8N1); /* DLAB off */
        }
        io_region_out8(REGION, 2, 0xc1); /* FIFO enable, 14-byte threshold, no reset */
        io_region_out8(REGION, 4, 0x0b); /* DTR|RTS|OUT2 (OUT2 gates IRQ to the PIC) */
        io_region_out8(REGION, REG_IER, 0x01); /* enable "received data available" interrupt */
    }

    disableInterrupts(): void {
        io_region_out8(REGION, REG_IER, 0x00);
    }

    txReady(): bool {
        const status = io.regionIn8(REGION, REG_STATUS);
        return status >= 0 && (status & 0x20) != 0;
    }

    rxReady(): bool {
        const status = io.regionIn8(REGION, REG_STATUS);
        return status >= 0 && (status & 0x01) != 0;
    }

    write(value: i32): void {
        io_region_out8(REGION, 0, value);
    }

    read(): i32 {
        const byte = io.regionIn8(REGION, 0);
        return byte < 0 ? -1 : byte;
    }

    /* Reading the receive buffer clears the 16550's receive interrupt. */
    clearRxInterrupt(): void {}
}

export function initialize(): i32 {
    return runSerial(new Uart16550());
}
