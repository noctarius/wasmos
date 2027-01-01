# WASM driver and service traps

Read before sizing a module's memory, writing a Zig driver, or bringing up a
device. Applies to services too (`skills/wasmos-system-service`).

## Memory and stack

- **The default shadow stack is 4 KiB** (`[link] stack_size`, `docs/toolchain.md`).
  A local array of 4 KiB or more (a path buffer) overflows it, and WARP reports
  the overflow as "Could not extend linear memory" (`handleExtensionRequest`
  refuses a request past 4 GiB). Make such buffers `static`
  (`src/services/fs_manager/fs_manager.c`), or raise `stack_size`.
- **A module that needs more than one 64 KiB page declares `[link]
  initial_memory`** (`src/services/keyring/linker.metadata`); a large static
  table otherwise fails at link, naming the initial memory as too small. `fs-fat`
  holds a full `fat_op_ctx_t` (about 20 KiB on wasm32) per client slot and per
  quiesce kind, so each new static context raises `initial_memory` in
  `src/drivers/fs/fat/linker.metadata`.
- **`memory.grow` works under WARP but only below `max_memory`.** `max_memory`
  MUST exceed `initial_memory`, or the heap cannot grow and `initial == max` is a
  silent ceiling (`src/services/fs_manager/linker.metadata`). A ceiling set too
  low surfaces at run time as a failed `malloc` or a refused spawn, not as a link
  error. Read the real limits from the module's memory section.
- **Keep Zig statics zero-initialized.** `scripts/wasm_stack_check.py` caps
  `stack pointer + data_end` at 32 KiB and measures data segments only; a
  zero-initialized static lives in bss and costs nothing, while a `-1` default
  in a large array becomes data. Use zero as the "empty" sentinel.

## Zig

- **A Zig driver is an async service**: manifest entry `async_initialize`, an
  exported `wasmos_async_service` config, and a root task that parks on a future
  (`src/drivers/fs/tmpfs/fs_tmpfs.zig`). A root task that returns
  `TaskResult.complete` ends the runner's loop and the process exits.
  `src/libc/zig/driver.zig` offers no select loop by design.
- **Zig and AssemblyScript analyze lazily**: a library function with no caller
  is never compiled, so an error in it passes the build. Type-check a new one
  with a probe that calls it.
- **`export fn sin` that calls `@sin` recurses**: `@sin` lowers to the C symbol
  of the same name, and the stack fence trips. Name exported C math wrappers
  `codec_*` (`docs/architecture/39-audio.md` names the embedder `audiocodec_*`).

## Device bring-up

- Prepare only local state first, then in order: PCI lookup, MSI/INTx setup,
  queues, class registration, ready. Register the service or class only once
  the driver can move data; a registered driver that cannot serve is found by
  clients.
- Under QEMU a quiesced virtio device keeps DMAing, and timed polling hides a
  lost interrupt (virtio-rng's timed poll masks it). To test the INTx path force
  it with `vectors=0` on the device (`scripts/qemu_test_framework.py`,
  `tests/test_audio_playback.py`).
