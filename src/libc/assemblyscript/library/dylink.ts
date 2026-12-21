// The runtime support of an AssemblyScript main module that loads shared
// libraries (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
// Languages"). wasmos-asc stages this file only into such a module and
// re-exports it from the module's entry.
//
// The runtime's allocator owns the memory above __heap_base and grows it as it
// needs, so libc.wlp keeps no heap of its own there: its malloc, free and
// realloc call the __wasmos_app_* exports below. libc passes no null pointer
// and no zero size to them. When the runtime cannot grow the memory it aborts:
// libc's malloc, calloc and realloc trap the process rather than return NULL.
//
// TODO(#686): the runtime grows its heap through any pages the kernel
// committed for a transfer-buffer mapping (xfer_buffer_map), which libc's own
// heap skips; a library allocation after such a mapping can overlap it and
// corrupt the mapped data.
//
// asc's abort(msg, file, line, column) is bound to wasmosAbort, not to an env
// import: in a link set an env function import binds to a library's export of
// that name first (doc 41, "Symbol Resolution"), and libc.wlp's abort takes no
// arguments, which refuses the link set. wasmosAbort ends the process as
// trapped, as the env.abort host call does.

export function __wasmos_app_malloc(size: usize): usize {
    return heap.alloc(size);
}

export function __wasmos_app_free(ptr: usize): void {
    heap.free(ptr);
}

export function __wasmos_app_realloc(ptr: usize, size: usize): usize {
    return heap.realloc(ptr, size);
}

export function wasmosAbort(msg: usize, file: usize, line: u32, column: u32): void {
    unreachable();
}
