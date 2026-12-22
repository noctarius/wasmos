/* test_as_runtime_heap.ts - the heap of the runtime every WASMOS
 * AssemblyScript module is built on (asc --runtime minimal, wasmos-asc) never
 * hands out pages it did not grow itself. The kernel commits a transfer-buffer
 * mapping (xfer_buffer_map) at the end of the memory; a memory.grow here
 * stands in for it, since it commits pages at the end of the memory the same
 * way. Regression: #686.
 */

import {runShuffled, TestCase} from "./shuffle";

const BLOCK: usize = 4096;
const MAX_BLOCKS = 64;

/* Commits one page above the memory, as a mapping does, fills it with a
 * pattern and returns its start. */
function foreignPage(): usize {
    const old = memory.grow(1);
    if (old < 0) return 0;
    const start = (<usize>old) << 16;
    for (let i: usize = 0; i < 65536; i++) {
        store<u8>(start + i, <u8>(i * 7));
    }
    return start;
}

function patternIntact(start: usize): bool {
    for (let i: usize = 0; i < 65536; i++) {
        if (load<u8>(start + i) != <u8>(i * 7)) return false;
    }
    return true;
}

function overlaps(block: usize, size: usize, start: usize): bool {
    return block < start + 65536 && block + size > start;
}

/* Blocks allocated after the mapping, until one lies above it, never overlap
 * it, and filling them leaves the mapped bytes as written. */
function testBlocksSkipAForeignCommit(): i32 {
    heap.alloc(16);
    const start = foreignPage();
    if (start == 0) return 101;
    let above = false;
    for (let n = 0; n < MAX_BLOCKS && !above; n++) {
        const block = heap.alloc(BLOCK);
        if (overlaps(block, BLOCK, start)) return 102;
        memory.fill(block, 0x5a, BLOCK);
        above = block >= start + 65536;
    }
    if (!above) return 103;
    if (!patternIntact(start)) return 104;
    return 0;
}

/* The last block does not grow in place over a mapping made after it. */
function testReallocDoesNotGrowIntoAForeignCommit(): i32 {
    const block = heap.alloc(64);
    memory.fill(block, 0x11, 64);
    const start = foreignPage();
    if (start == 0) return 201;
    const size: usize = 256 << 10;
    const grown = heap.realloc(block, size);
    if (overlaps(grown, size, start)) return 202;
    for (let i: usize = 0; i < 64; i++) {
        if (load<u8>(grown + i) != 0x11) return 203;
    }
    memory.fill(grown, 0x5a, size);
    if (!patternIntact(start)) return 204;
    return 0;
}

/** 0 if every case passed, else the failing case's marker. */
export function runTests(): i32 {
    const cases: StaticArray<TestCase> = [
        testBlocksSkipAForeignCommit,
        testReallocDoesNotGrowIntoAForeignCommit,
    ];
    return runShuffled(cases);
}
