// ps - list processes. `ps` and `ps all` print the table; `ps tree` and `ps all`
// print the parent/child tree. Any other argument prints the table.
// `--human` (or `-h`), anywhere on the line, prints the memory columns in
// binary units (K, M, G) instead of bytes.
//
// The ring column (and `ring=` in the tree) is the privilege ring the
// process's code runs in, the value of /sys/proc/<pid>/ring: 3 once any of
// its threads was set up to run at CPL 3 / EL0 -- a ring-3 native image, a
// WARP process from its first guest call on, so a freshly spawned one can
// briefly read 0 -- and 0 for code that only runs in the kernel.
//
// Memory columns: linmem is the guest linear memory the runtime committed,
// kstack the kernel stacks of the process's threads, kmem every other kernel
// allocation held for it (the runtime's code and module state, its package
// image, a native driver's image; for a WARP module running without a
// linear-memory slot, its linear memory too), and mem the sum of the three.
// Every process the kernel counts is reported: the tables are sized from
// proc_count() at run time, and output goes out in buffer-sized chunks.
const std = @import("std");
const wasmos = @import("wasmos.zig");
const human_bytes = @import("human.zig");

extern "wasmos" fn proc_count() callconv(.c) i32;
extern "wasmos" fn proc_info_stats(
    index: i32,
    name_ptr: i32,
    name_len: i32,
    parent_ptr: i32,
    stats_ptr: i32,
) callconv(.c) i32;
extern "wasmos" fn sync_user_read(ptr: i32, len: i32) callconv(.c) i32;
extern "wasmos" fn sched_ticks() callconv(.c) i32;

// Must match wasmos_proc_stats_t layout in src/libc/include/wasmos/api.h.
// The leading fields occupy exactly 32 bytes (six u32 plus the 8-byte
// runtime_tag), so the first u64 lands at offset 32 with no padding; the
// two trailing u32s (last_cpu, ring) fill the record to 80 bytes. The
// comptime block below fails the build if either assumption breaks.
const ProcStats = extern struct {
    state: u32,
    block_reason: u32,
    runtime_tag: [8]u8,
    thread_count: u32,
    live_thread_count: u32,
    current_tid: u32,
    context_id: u32,
    cpu_ticks: u64,
    linmem_bytes: u64,
    thread_kstack_total_bytes: u64,
    runtime_bytes: u64,
    mem_total_bytes: u64,
    last_cpu: u32,
    ring: u32,
};

comptime {
    if (@offsetOf(ProcStats, "cpu_ticks") != 32) @compileError("ProcStats layout mismatch: cpu_ticks offset");
    if (@offsetOf(ProcStats, "ring") != 76) @compileError("ProcStats layout mismatch: ring offset");
    if (@sizeOf(ProcStats) != 80) @compileError("ProcStats layout mismatch: total size");
}

// Per-process tables, sized from proc_count() in main. They live in linear
// memory the allocator grows (never on the shadow stack), which the kernel's
// proc_info_stats accepts as a destination.
var g_pids: []u32 = &.{};
var g_parents: []u32 = &.{};
var g_names: [][32]u8 = &.{};
var g_stats: []ProcStats = &.{};
var g_visited: []bool = &.{};
var g_out_buf: [4096]u8 = undefined;
// One formatted line. Global, not a local of print: print inlines into the
// recursive printTreeNode, and a 512-byte local per frame would overflow the
// 8 KiB shadow stack on a deep process tree.
var g_line: [512]u8 = undefined;

/// Output assembled in a fixed buffer and written out whenever the next piece
/// does not fit, so a listing of any length is written whole.
const OutBuf = struct {
    buf: []u8,
    len: usize = 0,

    fn append(self: *OutBuf, bytes: []const u8) void {
        if (bytes.len > self.buf.len - self.len) self.flush();
        if (bytes.len > self.buf.len) {
            wasmos.stdlib.write(bytes) catch {};
            return;
        }
        @memcpy(self.buf[self.len .. self.len + bytes.len], bytes);
        self.len += bytes.len;
    }

    fn print(self: *OutBuf, comptime fmt: []const u8, args: anytype) void {
        const text = std.fmt.bufPrint(&g_line, fmt, args) catch g_line[0..];
        self.append(text);
    }

    fn flush(self: *OutBuf) void {
        if (self.len == 0) return;
        wasmos.stdlib.write(self.buf[0..self.len]) catch {};
        self.len = 0;
    }
};

fn stateName(state: u32) []const u8 {
    return switch (state) {
        1 => "ready",
        2 => "run",
        3 => "blk",
        4 => "zmb",
        else => "unk",
    };
}

// One formatted figure per memory column.
var g_figures: [4][24]u8 = undefined;
// The thr/live figure, formatted before the row so the row can pad it to the
// width of its header.
var g_threads: [24]u8 = undefined;

fn figure(slot: usize, bytes: u64, human: bool) []const u8 {
    if (human) return human_bytes.format(&g_figures[slot], bytes);
    return std.fmt.bufPrint(&g_figures[slot], "{d}", .{bytes}) catch g_figures[slot][0..0];
}

fn printTable(out: *OutBuf, count: usize, human: bool) void {
    if (human) {
        out.append(" pid ppid state runtime  ring thr/live  cpu linmem kstack   kmem    mem cpu(ticks) name\n");
    } else {
        out.append(" pid ppid state runtime  ring thr/live  cpu linmem(bytes) kstack(bytes) kmem(bytes)  mem(bytes) cpu(ticks) name\n");
    }
    for (0..count) |i| {
        if (g_pids[i] == 0) continue;
        const s = &g_stats[i];
        const runtime_str = std.mem.sliceTo(&s.runtime_tag, 0);
        const linmem = figure(0, s.linmem_bytes, human);
        const kstack = figure(1, s.thread_kstack_total_bytes, human);
        const kmem = figure(2, s.runtime_bytes, human);
        const mem = figure(3, s.mem_total_bytes, human);
        const threads = std.fmt.bufPrint(&g_threads, "{d}/{d}", .{ s.thread_count, s.live_thread_count }) catch g_threads[0..0];
        if (human) {
            out.print(
                "{d:>4} {d:>4} {s:<5} {s:<8} {d:>4} {s:>8} {d:>4} {s:>6} {s:>6} {s:>6} {s:>6} {d:>10} {s}\n",
                .{
                    g_pids[i],                       g_parents[i], stateName(s.state), runtime_str,
                    s.ring,                          threads,      s.last_cpu,         linmem,
                    kstack,                          kmem,         mem,                s.cpu_ticks,
                    std.mem.sliceTo(&g_names[i], 0),
                },
            );
        } else {
            out.print(
                "{d:>4} {d:>4} {s:<5} {s:<8} {d:>4} {s:>8} {d:>4} {s:>13} {s:>13} {s:>11} {s:>11} {d:>10} {s}\n",
                .{
                    g_pids[i],                       g_parents[i], stateName(s.state), runtime_str,
                    s.ring,                          threads,      s.last_cpu,         linmem,
                    kstack,                          kmem,         mem,                s.cpu_ticks,
                    std.mem.sliceTo(&g_names[i], 0),
                },
            );
        }
    }
}

fn findIndexByPid(count: usize, pid: u32) ?usize {
    for (0..count) |i| {
        if (g_pids[i] == pid) return i;
    }
    return null;
}

fn printTreeNode(out: *OutBuf, index: usize, count: usize, depth: u32) void {
    if (index >= count or depth > 16 or g_visited[index]) return;
    g_visited[index] = true;

    var d: u32 = 0;
    while (d < depth) : (d += 1) {
        out.append("  ");
    }

    const runtime_str = std.mem.sliceTo(&g_stats[index].runtime_tag, 0);
    out.print("{s} (pid {d}, runtime={s}, ring={d}, cpu={d})\n", .{
        std.mem.sliceTo(&g_names[index], 0),
        g_pids[index],
        runtime_str,
        g_stats[index].ring,
        g_stats[index].last_cpu,
    });

    const pid = g_pids[index];
    for (0..count) |i| {
        if (g_parents[i] == pid and i != index) {
            printTreeNode(out, i, count, depth + 1);
        }
    }
}

/// Program entry point; returns 0, or 1 when the tables cannot be allocated.
pub fn main() u8 {
    const args = wasmos.cliArgs();
    // The first argument that is not a flag selects the listing.
    var human = false;
    var mode: []const u8 = "";
    for (args) |arg| {
        if (std.mem.eql(u8, arg, "--human") or std.mem.eql(u8, arg, "-h")) {
            human = true;
        } else if (mode.len == 0) {
            mode = arg;
        }
    }
    const show_tree = std.mem.eql(u8, mode, "tree") or std.mem.eql(u8, mode, "all");
    // Show the table for anything that isn't the explicit "tree" subcommand.
    // This keeps ps robust to stale/garbage CLI args (the per-context xfer
    // buffer is not zeroed on alloc, so a no-arg spawn can parse recycled
    // bytes as args). The consumer tolerates it because zeroing the buffer
    // kernel-side triggers the unresolved WARP ring3-entry fault.
    // TODO: zero the per-context xfer buffer on alloc once that fault is fixed.
    const show_table = !std.mem.eql(u8, mode, "tree");
    var out = OutBuf{ .buf = g_out_buf[0..] };

    const count_raw = proc_count();
    if (count_raw <= 0) {
        wasmos.stdlib.write("no processes\n") catch {};
        return 0;
    }
    const count: usize = @intCast(count_raw);
    const a = std.heap.wasm_allocator;
    g_pids = a.alloc(u32, count) catch return outOfMemory();
    g_parents = a.alloc(u32, count) catch return outOfMemory();
    g_names = a.alloc([32]u8, count) catch return outOfMemory();
    g_stats = a.alloc(ProcStats, count) catch return outOfMemory();
    g_visited = a.alloc(bool, count) catch return outOfMemory();

    for (0..count) |i| {
        // proc_info_stats writes into the allocator-owned tables, which lie in
        // committed linear memory the kernel accepts as a user destination.
        g_parents[i] = 0;
        const pid = proc_info_stats(
            @intCast(i),
            @intCast(@intFromPtr(&g_names[i][0])),
            @intCast(g_names[i].len),
            @intCast(@intFromPtr(&g_parents[i])),
            @intCast(@intFromPtr(&g_stats[i])),
        );
        if (pid <= 0 or
            sync_user_read(@intCast(@intFromPtr(&g_names[i][0])), @intCast(g_names[i].len)) != 0 or
            sync_user_read(@intCast(@intFromPtr(&g_parents[i])), @intCast(@sizeOf(u32))) != 0 or
            sync_user_read(@intCast(@intFromPtr(&g_stats[i])), @intCast(@sizeOf(ProcStats))) != 0)
        {
            g_pids[i] = 0;
            g_parents[i] = 0;
            g_names[i][0] = 0;
            g_visited[i] = false;
            continue;
        }
        g_pids[i] = @intCast(pid);
        g_visited[i] = false;
    }

    // The total is the kernel's count (proc_count); the per-state figures are
    // counted from the rows just read, so they describe the table's snapshot.
    var by_state: [6]usize = @splat(0);
    for (0..count) |i| {
        if (g_pids[i] == 0) continue;
        const st = g_stats[i].state;
        by_state[if (st >= 1 and st <= 4) st else 5] += 1;
    }
    out.print("processes: {d} (run {d}, ready {d}, blk {d}, zmb {d})\n", .{
        count, by_state[2], by_state[1], by_state[3], by_state[4],
    });
    out.print("sched: ticks {d}\n", .{sched_ticks()});

    if (show_table) {
        printTable(&out, count, human);
    }

    if (show_tree) {
        out.append("tree:\n");
        for (0..count) |i| {
            if (g_pids[i] == 0) continue;
            const par_idx = findIndexByPid(count, g_parents[i]);
            if (g_parents[i] == 0 or par_idx == null or g_parents[i] == g_pids[i]) {
                printTreeNode(&out, i, count, 0);
            }
        }
        for (0..count) |i| {
            if (g_pids[i] != 0 and !g_visited[i]) {
                printTreeNode(&out, i, count, 0);
            }
        }
    }

    out.flush();

    return 0;
}

fn outOfMemory() u8 {
    wasmos.stdlib.write("ps: out of memory for the process table\n") catch {};
    return 1;
}
