/* ps2_packet.ts - decoding a PS/2 mouse packet's movement into the deltas
 * MOUSE_IPC_MOVE_NOTIFY carries. Pure functions, so the host suite runs the
 * code the driver runs (tests/unit/test_as_ps2_packet.ts). */

/* Header bits: the sign of the X and Y movement bytes. */
export const PS2_X_SIGN: i32 = 0x10;
export const PS2_Y_SIGN: i32 = 0x20;

/* The largest step MOUSE_IPC_MOVE_NOTIFY carries: its deltas are signed 8-bit
 * (abi/opcodes.yaml). */
export const NOTIFY_STEP_MAX: i32 = 127;

/* A movement byte with its header sign bit: a 9-bit two's complement count,
 * -256..255. A device that has more movement than one packet holds sends it
 * over several; QEMU's PS/2 mouse adds up the moves it is given until the
 * guest reads the next packet, so a slow guest sees counts past 127. */
export function ps2Delta(header: i32, move: i32, signBit: i32): i32 {
    return (header & signBit) != 0 ? (move & 0xff) - 0x100 : move & 0xff;
}

/* X movement, screen sense. */
export function ps2DeltaX(header: i32, move: i32): i32 {
    return ps2Delta(header, move, PS2_X_SIGN);
}

/* Y movement, screen sense: PS/2 counts Y upwards, the screen downwards. */
export function ps2DeltaY(header: i32, move: i32): i32 {
    return -ps2Delta(header, move, PS2_Y_SIGN);
}

/* The next notify step of a movement still to be published. */
export function notifyStep(remaining: i32): i32 {
    if (remaining > NOTIFY_STEP_MAX) return NOTIFY_STEP_MAX;
    if (remaining < -NOTIFY_STEP_MAX) return -NOTIFY_STEP_MAX;
    return remaining;
}
