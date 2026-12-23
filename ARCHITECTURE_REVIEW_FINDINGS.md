# Architecture Review Findings

Findings from checking the architecture documents against the source at
`2dbc8636`. The documentation was corrected in the same change; this report lists
what the documentation change does not fix: suspected code bugs, contract
conflicts that need a decision, stale source text, and review coverage.

**Method and limits.** Everything here comes from reading source. Nothing was
built, run, or reproduced, and no regression test exists for any finding.
"Confirmed" means the cited code was read a second time and does what is
described, not that the failure was observed. Severity is an estimate.
Line numbers refer to `2dbc8636`.

## Suspected bugs, confirmed by a second reading

### High

| # | Location | Finding | Consequence |
|---|----------|---------|-------------|
| H1 | `src/services/fs_manager/fs_manager.c`, `fsmgr_emit_mounts` (222) | The mount listing is built in a 768-byte buffer and stops when full. It reports success either way. The partition manager (`handleMountsReply`, `partition_manager.zig` 1176) uses the listing to decide whether a partition is mounted before moving or retiring it. | With enough mounts, a mounted partition reads as free. Its LBA window can move or its device can be retired under a live filesystem. |
| H2 | `src/services/net_stack/net_stack.c`, `mbedtls_hardware_poll` (~1710) | Once the 256-byte entropy pool drains, a xorshift generator supplies the entropy. A source `TODO` acknowledges it. | Later TLS handshakes are seeded with predictable data. Related: #251, #649. |
| H3 | `src/services/vt/vt_main.c`, `vt_on_message` (`VT_IPC_SERIAL_INPUT_REQ` ~2136, `KBD_IPC_KEY_NOTIFY` ~2440) | Neither message is checked against the expected sender. `FBTEXT_IPC_GEOMETRY_CHANGED` in the same switch is. | A process that can reach the vt endpoint can inject input into a shell. #690 is the same class of defect in the filesystem backends. |
| H4 | `src/kernel/xfer_buffer/xfer_buffer.c`, `xfer_buffer_unborrow_locked` (~720), `borrow_revoke_tree` (247) | Only the named borrow is checked for an active DMA mapping. The cascade then clears `dma_active` on every downstream reborrow. | An upstream borrower can drop a borrow while a downstream driver's device access is in progress, and the owner can then free the backing. Contradicts doc 12. `xfer_buffer_release_owned_locked` has the same effect, but its comment describes the cascade as intended. |
| H5 | `src/drivers/fs/wfs/wfs_alloc.c` (455), `src/tools/mkfs_wfs/wfs_mkfs.c` (252, 682) | Inline objects are written, but nothing sets `WFS_FEATURE_INCOMPAT_INLINE_DATA`. | A reader without inline support mounts the volume and reads file data as extents. The flag exists to prevent that (WFS specification, §6 and §7). |

### Medium

| # | Location | Finding | Consequence |
|---|----------|---------|-------------|
| M1 | `src/kernel/syscall.c`, `IPC_CALL` (1053) | `ipc_recv_blocking_for` returns `IPC_EMPTY` on a spurious wake and says the caller should retry. The syscall returns it to ring 3. | A call fails although its reply is still coming. The late reply stays queued. |
| M2 | `src/services/device_manager/device_manager_rules.c`, `extract_op_value` (120), `parse_block_fs_rule_line` (549) | An over-long value is reported like a non-matching key, so the token is skipped. A comment in the parser requires rejecting the rule. | A rule loses its matcher and matches more devices. An `ENV{MOUNT}` of 16 or more characters on a `RUN` rule becomes `/`. |
| M3 | `src/services/net_stack/net_stack.c` (2714) | `NET_IPC_SEND`, `RECV`, `POLL`, and `STACK_*` fall through into `NET_IPC_IF_HWADDR`. | Unimplemented requests answer success with the MAC address. |
| M4 | same handler | `arg0` (interface index) is ignored, contrary to `abi/opcodes.yaml`. | A caller asking for another interface gets the first one's MAC address. |
| M5 | `src/drivers/block/virtio_blk/virtio_blk.zig` (~1067) | LBAs up to `0xFFFFFFFF` are accepted, then converted to `i32` with `@intCast`. | An LBA of `0x80000000` or more traps or is undefined, depending on the build mode. Related: #358. |
| M6 | `src/drivers/include/wasmos_driver_abi.h` (~468), `net_stack.c` (437, 529) | The UDP record's `port` is documented as network order. net-stack stores and uses lwIP's host-order value. | A client that follows the header uses a byte-swapped port. |
| M7 | `src/services/device_manager/device_manager.c`, `handle_query_message_fields` (3474) | Outside the query loop, record requests are answered with `FS_IPC_ERROR` instead of `DEVMGR_IPC_ERROR`. | A client that waits for the documented reply type does not recognize the refusal. Related: #719. |
| M8 | `device_manager.c`, `dm_handle_inventory_message` (2448) | `DEVMGR_UNPUBLISH_DEVICE_DESC` has no case in the idle inventory path. | The request is dropped, although its handler promises an answer. Related: #717. |
| M9 | `src/services/sysinit/init.c`, `sysinit_on_exec_spawn_reply` (221); `src/libc/src/script.c`, `wasmos_script_runner_complete` (1033) | A failed `exec` completes with exit code 0, and the runner ignores the failure code for `exec`. | `${?}` reads success after a program failed to start. |
| M10 | `scripts/sdk/wasmos-clang` (~345), `src/kernel/wasmos_app.c` (1522) | The `-pie` memory floor counts `stack_pages` as 64 KiB pages; the kernel uses 4 KiB pages. | Valid `max_memory` values are refused. |
| M11 | `src/kernel/arch/x86_64/ioapic.c`, `find_xsdt_phys` (168) | The XSDT address is read from the RSDP without a null or revision check. The function's comment requires a non-null RSDP; `boot.c` can pass none, or an ACPI 1.0 one. | A fault or a wild pointer at boot on such firmware. |
| M12 | `src/kernel/warp_driver.cpp`, `warp_driver_start_module` (189) | If a start function throws, the previous page-table root is not restored. The comment says so. | The caller continues on the module's page tables. Whether callers recover was not traced. |
| M13 | `src/kernel/arch/x86_64/cpu_x86_64.c`, `x86_user_exception_handler` (654) | #BR, #NP, #MF, and #XM from ring 3 are not handled as process faults (`TODO(ring3-phase5)`). | A guest that raises one can panic the kernel, contrary to the containment property. |
| M14 | `src/drivers/net/virtio_net/virtio_net.c` (849, 906) | Without `VIRTIO_NET_F_STATUS`, the link is reported down. The virtio specification says to assume it is active. | No network on a device without that feature. |

### Low

| # | Location | Finding |
|---|----------|---------|
| L1 | `xfer_buffer.c`, `xfer_buffer_acquire_locked` (498) | The backing frames leak when `object_alloc` fails. |
| L2 | `src/kernel/arch/x86_64/msi_x86_64.c` (30) | MSIs target APIC ID 0. Wrong if the BSP has another ID. Related: #261. |
| L3 | `src/boot/boot.c`, `elf_is_valid` (846) | Only the ELF magic is checked, not the class or machine. |
| L4 | `src/kernel/capability.c` (196, 666 onward) | A manifest-only `dma.buffer` grant sets a window and a budget, but every DMA check also requires a spawn profile, so the grant permits nothing. |
| L5 | `src/drivers/block/partition/partition_manager.zig`, `readTable` | The backup GPT header is never tried. |
| L6 | `src/services/volume_manager/volume_manager.zig` (379) | A device that gains a partition table keeps advertising its old volume (`TODO`). |
| L7 | `src/services/gfx_compositor/gfx_compositor.zig` (~3910) | Display-mode errors other than `UNSUPPORTED` become `INVALID`, so `MODE_SET_BUSY` is lost. |
| L8 | `src/services/cli/cli.c`, `cli_parse_name_value` (385) | `set` and `export` cut a value to 95 characters without a message. |
| L9 | `src/kernel/warp/link.cpp` (1718), `src/kernel/wasm3/link.c` (2237) | `env_unset` returns errors for invalid names under WARP and 0 under wasm3. The IDL promises 0. |
| L10 | `src/kernel/native_driver.c`, `nd_dma_region_alloc` (1001) | Regions are not reclaimed when the driver exits (`TODO(nd-vm)`). |
| L11 | `src/services/font_service/font_service.zig`, `initialize` | Returns bare `-1` and `-2`. Related: #146. |
| L12 | `src/kernel/arch/x86_64/irq_x86_64.c`, `irq_configure` (312) | Returns a bare `-1` to a guest (`FIXME`). |

## Reported once, not confirmed

These come from a single reading.

- `src/kernel/memory.c`, `mm_rebind_wasm_linear_locked` (637): frees the page
  count derived from the old size, not the number of pages backed. Only tests are
  said to call it.
- `IPC_CALL` registers no `ipc_peer_await`. A server that dies before it ever
  sends to the caller may leave the caller blocked.
- `src/drivers/fs/tmpfs/fs_tmpfs.zig`: `RMDIR` may succeed on a directory that is
  a client's working directory.
- `virtio_net.c`, `handle_link_get`: the most recent caller takes over link
  notifications.
- `net_stack.c`, `net_stack_finish_bind`: a rebound interface keeps its old MAC
  address.
- Native `console_write` with a controlling slot does not wait, so backpressure
  covers only the WASM path.
- `kernel_threading_selftest_runtime.c` (336-346): prints three markers without
  checking what they name.
- `scripts/qemu_ring3_halt_test.py`: does not require seven ring-3 markers the
  kernel emits.

## Already tracked

| Finding | Issue |
|---------|-------|
| `wasmos_sys_spawn_path_sync` names no path buffer, so every call is refused | #667 |
| An unclosed `if` in a sourced script affects its parent | #277 |
| `mutex_try_lock` and `mutex_unlock` are declared for guests but not exported; the two `mutex.h` copies differ | #332, #286 |
| `active_service` is never set | #345 |
| Native services trust client-claimed buffer sizes | #555 |
| Every damaged present is a full repaint | #560 |
| Bare `-1` across boundaries | #146, #664, #727 |

## Decisions needed

1. **Event lock and endpoint lock.** Documents 07 and 29 place the event lock
   outside the endpoint lock. `src/kernel/include/ipc.h` mandates the reverse, and
   the source follows it. Both documents carry a note. Document 30 repeats the
   old order.
2. **Leaf locks.** `docs/LOCK_HIERARCHY.md` required `g_thread_table_lock`,
   `g_contexts_lock`, and `g_wasm3_heap_lock` to be leaf locks. The source nests
   other locks under them. Decide whether the code or the rule is wrong.
3. **Allocation under IPC and scheduler locks.** The cross-group rule forbids
   mixing the two lock groups, but table and queue growth allocates memory under
   scheduler and IPC locks. The document records this as an exception.
4. **RX doorbell.** The contract is a doorbell on an empty to non-empty edge only.
   net-stack sends one after every delivery.
5. **WFS replay in the `ERROR` state.** The specification requires replay whenever
   the state is not `CLEAN`. The driver replays only `DIRTY`, on purpose
   (`wfs_super.c`, ~183).
6. **Library stack size and assets.** Document 41 described a manifest-set library
   stack size and library asset access. Neither is implemented, and both are now
   marked so.
7. **IPC direct switch.** Document 30 remains a proposal (#199).

## Stale source text

- Still naming the removed `mm_shared_create` (#192): `src/kernel/physmem.c` (577),
  `src/kernel/include/serial.h` (150).
- `abi/opcodes.yaml`: `PROC_IPC_SPAWN_PATH` calls `arg0` reserved, but it carries
  flags.
- `abi/hostcalls.yaml`: `futex_wait` documents `-1` on timeout; the code returns
  `IPC_ERR_TIMEOUT`.
- `src/kernel/include/process.h`: says a kernel worker loops internally and ends
  when it returns. By one reading, the dispatcher calls it again.
- Unused code: `src/kernel/wasm_chardev.c`, `WASMOS_INITFS_ENTRY_FLAG_BOOTSTRAP`,
  and `need_fat` in the device manager, which is only ever cleared.
- `docs/STATUS.md`: older entries are contradicted by others in the same file.
  Line 2499 predates the WFS journal that line 2986 describes. Lines 1551 and
  3166 mention the `virtio.net` lookup that line 38 says is gone. Not edited.
- `README.md` describes document 12 as a rollout plan with validation gates.
  Not edited.

## Review coverage

Not checked, or checked only lightly:

- 32: design sections 26-35 and 39-43 were skimmed. The native coroutine structs
  were not compared field by field.
- 20: the toolkit, workbench, and file chooser text was checked for names only.
- 02 and 03: some statements were checked against other documents, not the source.
- 06 and 38: several aarch64 statements, including MADT parsing, SError handling,
  and ECAM.
- 10: keyring persistence and the signing pipeline.
- 28: thread placement and affinity.
- 39: CPU cost figures and SoundFont sizes.
- WFS: timestamp conversion, write ordering, and the individual fsck steps.
