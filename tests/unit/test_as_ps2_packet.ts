/* test_as_ps2_packet.ts - a PS/2 packet's movement, decoded.
 *
 * Regression: #424 -- QEMU's PS/2 mouse adds up the moves it is given until
 * the guest reads the next packet and sends up to 255 counts at once, with the
 * ninth (sign) bit in the header byte. The driver read each movement byte as a
 * signed 8-bit value and ignored that bit, so on a slow guest a burst of small
 * moves arrived as one packet of over 127 counts and turned into a move the
 * other way: a resize drag on the terminal's handle came out short or went
 * nowhere, and the next press missed the window and took its focus.
 */

import {notifyStep, ps2DeltaX, ps2DeltaY} from "./ps2_packet";
import {runShuffled, TestCase} from "./shuffle";

/* The sync bit, no buttons, positive X and Y. */
const HEADER: i32 = 0x08;

function testSmallMovesDecodeBothWays(): i32 {
    if (ps2DeltaX(HEADER, 16) != 16) return 101;
    if (ps2DeltaX(HEADER | 0x10, 0xf0) != -16) return 102;
    /* PS/2 counts Y upwards; the screen counts it downwards. */
    if (ps2DeltaY(HEADER, 16) != -16) return 103;
    if (ps2DeltaY(HEADER | 0x20, 0xf0) != 16) return 104;
    return 0;
}

function testMovesPast127KeepTheirDirection(): i32 {
    if (ps2DeltaX(HEADER, 160) != 160) return 201;
    if (ps2DeltaX(HEADER, 255) != 255) return 202;
    if (ps2DeltaX(HEADER | 0x10, 0x60) != -160) return 203;
    if (ps2DeltaX(HEADER | 0x10, 0x01) != -255) return 204;
    if (ps2DeltaY(HEADER, 160) != -160) return 205;
    if (ps2DeltaY(HEADER | 0x20, 0x38) != 200) return 206;
    return 0;
}

function testALargeMoveSplitsIntoStepsThatAddUp(): i32 {
    let left: i32 = 255;
    let sum: i32 = 0;
    let steps: i32 = 0;
    while (left != 0) {
        const s = notifyStep(left);
        if (s > 127 || s < -127) return 301;
        left -= s;
        sum += s;
        steps += 1;
    }
    if (sum != 255) return 302;
    if (steps != 3) return 303;
    if (notifyStep(-200) != -127) return 304;
    if (notifyStep(-5) != -5) return 305;
    return 0;
}

/** 0 if every case passed, else the failing case's marker. */
export function runTests(): i32 {
    const cases: StaticArray<TestCase> = [
        testSmallMovesDecodeBothWays,
        testMovesPast127KeepTheirDirection,
        testALargeMoveSplitsIntoStepsThatAddUp,
    ];
    return runShuffled(cases);
}
