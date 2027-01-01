# Integration-test traps

Read before writing or debugging a test in the areas below. Each line is a
rule and the reason it holds.

## Which build a run used
- `default_config()` points at the default build directory, not the one just
  staged. Confirm which ESP booted (`WASMOS_ESP`, the tree's `run-qemu-cli-test`
  line) before trusting a result.
- A battery run prints `[test] battery <name> status failed`; read that, not
  only the exit code. Let QEMU exit fully before the next run: the ESP and disk
  images are shared, and an overlap shows as `Error deleting`.
- A change to a libc/SDK header owes a run of the battery that owns
  `tests/test_sdk_headers.py`, which compiles every public header standalone.
  A new `libui_<x>.h` fragment that is not self-contained joins `NOT_STANDALONE`
  there with its umbrella.
- CI battery jobs install no Rust wasm32 target, so a host test that calls
  `wasmos-rustc` fails with E0463. Check SDK driver behavior through the SDK
  smoke apps (`scripts/sdk/BUILD.py`, `tests/test_sdk_hello.py`).

## Editing the manifest and the host-tools battery
- Edit `tests/batteries.json` as text. A `json.dumps` round trip escapes
  em-dashes and reflows every array.
- A `needs_qemu: false` test never calls `default_config()` (it raises on a
  runner without OVMF). Build the session from
  `QemuSession(QemuConfig(ovmf_code="", ovmf_vars="", esp_dir=""))`.
- The `host-tools` CI job compiles the packer by hand with a `cc` line in
  `.github/workflows/ci.yml`. A new source or include directory of
  `scripts/make_wasmos_app*` or the TinyVG codec joins that line too.
- `scripts/quality.sh` stages its own copies of the Rust/AssemblyScript
  bindings for lint. A new binding file joins that staging list.

## Switched-off components
- A Kconfig symbol with unmet dependencies is ABSENT from `.config`, and
  `build_config_disabled` reads an absent symbol as on. Use `requires_package`,
  which reads the package plan.
- A test that reaches a component only through a shell builtin (`ls`) or a
  display name (`apps run X`) is invisible to the send-time skip. Declare
  `requires_package`.

## Storage
- Durability is unobservable by default: the WFS drive is attached with
  `snapshot=on`. Only `QemuConfig.wfs_snapshot=False` on a scratch copy shows
  that a write reached media, and the test carries a control that asserts the
  NOT-clean state.
- FAT lists uppercase 8.3 names; match names case-insensitively.
- On CI's QEMU 8.2.2, vvfat corrupts fragmented reads of `/boot`; a test that
  reads a large file uses `/user`. A vvfat directory holds at most 94 entries,
  so new probes go under `/boot/examples`.
- A boot-created root directory (`sysinit.rc`) joins `BOOT_CREATED_ROOT_DIRS`
  in `tests/test_vfs_root_mount.py`.

## Mounts and shared sessions
- Backends register asynchronously, so a test waits for the mount table to
  settle (`_await_mount_table` in `tests/test_vfs_root_mount.py`).
- A test standing in a mount uses its OWN runtime mount. Cases of a shared
  session run in alphabetical order, so another case's mount is not there.
- A service log line can split the CLI echo of a command. "Never echoed" is not
  lost input: `grep -c` for the exact echo in the captured output first.
- Tests assert on devmgr and service log text. When renaming a log line, sweep
  `tests/` with the untruncated grep; `| head` hides the files that matter.
- A kernel-log line reaches the test on either port (virtio console or COM2);
  the vt relay to COM1 loses the race to power-off. Await it with
  `syslog_wait_count()`.

## Ordering and determinism
- An ordering test built on a timing margin needs a structural hold instead,
  e.g. a FAT mount on a missing disk holds placement for 15 s.
- Deterministic supervisor hold: `svc stop <unit>`, spawn `cat` of an unread
  file (its pipe blocks), wait for the hold log line with
  `syslog_wait_count()`, then `svc start <unit>`
  (`tests/test_partition_manager_disk_arrival.py`).
- A host-side echo server in a network test arms its deadline right before the
  guest spawns the client, never in `setUpClass`: a slow boot expires it, and
  the symptom is "connected but no echo". Read the host side's log first.
- A test-only marker printed while no RX subscriber exists can hide a real
  frame. Hold inbound frames with a QEMU `filter-buffer` (`id=rxhold`, long
  `interval`) and release with `qom-set rxhold status off`
  (`tests/test_virtio_net_e2e.py`).
- Reproduce a load-sensitive flake with CPU burner processes; kill each by PID.

## Graphics, GUI and audio
- A test that reads the screen sets `nographic=False`, `display="none"` (the
  device without a host window) and `enable_monitor=True`, then
  `session.monitor.screendump(path, fmt="ppm")`
  (`tests/test_unicode_keyboard.py`).
- A dialog must HIDE before its parent is unlinked, else focus never returns.
  Press keys only after the app's own "shown" marker (`tests/test_player.py`).
- Audio: QEMU's `-audiodev wav` needs `out.frequency=48000`; the WAV header is
  final only after QEMU exits. Under TCG the driver underruns, so cut runs of
  exact zeros (`cut_underruns`) and assert the content, not its continuity
  (`tests/test_audio_playback.py`).

## CI triage
- `gh run view --log-failed` can hang. Use
  `timeout 90 gh api repos/noctarius/wasmos/actions/jobs/<id>/logs`.
- Capture a failed job's log BEFORE `gh run rerun --failed`, which discards it.
- A rerun of a failed `pull_request` job reuses the old merge SHA. Merge main
  into the branch instead.
- Attribute a flake by construction before spending a rerun: find green and red
  runs whose diff is docs-only (`git diff --stat`, `gh run view --json jobs`).
