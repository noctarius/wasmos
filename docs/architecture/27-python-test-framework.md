## Python QEMU Test Framework

> **Documentation status: Implemented reference.** Everything described here is
> implemented.

This document describes the Python test automation framework used for
integration testing in WASMOS.  All test scripts and the shared library live
in `scripts/`.  Integration test cases live in `tests/`.

---

### Overview

The framework drives a real QEMU virtual machine, observes its serial output,
and optionally controls its keyboard, mouse, display and NIC link via the QEMU
Machine Protocol (QMP).  All test assertions are based on runtime behaviour — serial output
markers, exit codes, or state transitions — not on source text.

Three components make up the framework:

| Component     | Source                           | Role                                              |
|---------------|----------------------------------|---------------------------------------------------|
| `QemuConfig`  | `scripts/qemu_test_framework.py` | Describes a QEMU session (firmware, ESP, monitor) |
| `QemuSession` | `scripts/qemu_test_framework.py` | Launches QEMU, exposes serial I/O and expect API  |
| `QemuMonitor` | `scripts/qemu_test_framework.py` | QMP client: input injection, screenshots, HMP     |

---

### QemuConfig

`QemuConfig` is a Python dataclass that fully describes a QEMU session.
`build_qemu_cmd(cfg)` turns it into the command line.

```python
@dataclass
class QemuConfig:
    ovmf_code:       str           # UEFI code firmware (required)
    ovmf_vars:       str           # UEFI variable store ("" = none)
    esp_dir:         str           # EFI System Partition directory
    userfs_image:    str  = ""     # GPT disk image mounted at /user
    wfs_image:       str  = ""     # Raw WFS volume on the third disk
    wfs_virtio_image: str = ""     # Second WFS volume; attached by the test that wants it
    system_image:    str  = ""     # System volume wasmos.img at /wasmos (virtio-blk)
    system_snapshot: bool = True   # Throwaway overlay over system_image
    volume_prepare:  Callable = None  # Called on a copy of the staged wasmos/ tree
    examples_image:  str  = ""     # Examples volume examples.img at /examples (virtio-blk)
    examples_prepare: Callable = None # Called on a copy of the staged examples/ tree
    wfs_snapshot:    bool = True   # Throwaway overlay over wfs_image
    userfs_snapshot: bool = True   # Throwaway overlay over userfs_image
    nographic:       bool = True   # Headless mode (-nographic)
    display:         str  = ""     # Display backend (gtk, sdl, cocoa, …)
    syslog_path:     str  = ""     # Kernel-log capture file ("" = one per session)
    klog_port:       str  = ""     # "virtio" (default) or "com2" (x86_64 only)
    vserial_ports:   tuple = ()    # Named virtserialports on the klog bus, host side a Unix socket;
                                   # devices vsdev<i> (vserial_unplug/replug), console "klogcon"
    vserial_socket_dir: str = ""   # Where those sockets live ("" = a /tmp dir per session)
    vserial_bus_props: tuple = ()  # Klog bus properties: ("max_ports=1",) = no MULTIPORT
    arch:            str  = ""     # Guest architecture ("" = WASMOS_ARCH)
    qemu_binary:     str  = ""     # "" = WASMOS_QEMU, else qemu-system-<arch>
    kernel_options:  tuple = ()    # Appended to \kernel.cmdline of a private ESP copy
    enable_monitor:  bool = False  # Auto-create a QMP socket
    monitor_socket:  str  = ""     # Explicit QMP socket path
    smp_count:       int  = 1      # -smp
    memory:          str  = ""     # -m; "" = WASMOS_QEMU_MEMORY, else 512M
    nic_model:       str  = "virtio-net-pci"  # "none" = no NIC
    netdev:          str  = "user,id=net0"
    rng_device:      str  = "virtio-rng-pci"  # "" = no entropy source
    display_devices: tuple = None  # Replaces the architecture's display device
    extra_args:      tuple = ()    # Verbatim QEMU arguments
```

The machine, display and input devices of an architecture come from its `ARCHES`
entry in `scripts/buildgen/toolchains.py`.

#### Environment overrides

`default_config(build_dir="out/default")` builds the configuration from environment
variables. Every `run-qemu*` Ninja target (`scripts/system/BUILD.py`) exports
the paths its build directory resolved, so a test run through a target boots
that tree's artifacts:

| Variable                   | Field            | Notes                                     |
|----------------------------|------------------|-------------------------------------------|
| `WASMOS_OVMF_CODE`         | `ovmf_code`      | Required; set from `buildgen-tools.json`  |
| `WASMOS_OVMF_VARS`         | `ovmf_vars`      | Optional writable vars image              |
| `WASMOS_ESP`               | `esp_dir`        | Default: `<build_dir>/esp`                |
| `WASMOS_KERNEL`            | (build dir)      | Locates the tree's kernel and host tools  |
| `WASMOS_USERFS_IMAGE`      | `userfs_image`   | Default: `user.img` beside the ESP        |
| `WASMOS_WFS_IMAGE`         | `wfs_image`      | Default: `<build_dir>/wfs.img`            |
| `WASMOS_WFS_VIRTIO_IMAGE`  | `wfs_virtio_image` | Default: `<build_dir>/wfs_virtio.img`   |
| `WASMOS_SYSTEM_IMAGE`      | `system_image`   | Default: `<build_dir>/wasmos.img`; virtio-blk slot `0x19` on every architecture |
| `WASMOS_EXAMPLES_IMAGE`    | `examples_image` | Default: `<build_dir>/examples.img`; virtio-blk slot `0x18`; empty, or a path that does not exist, attaches none |
| `WASMOS_GAMES_IMAGE`       | (tests)          | `games.img`, empty when not built         |
| `WASMOS_ARCH`, `WASMOS_QEMU` | `arch`, `qemu_binary` | The tree's architecture and QEMU    |
| `WASMOS_QEMU_MEMORY`       | `memory`         | `WASMOS_QEMU_MEMORY_MB`; `512M` when unset |
| `WASMOS_QEMU_SMP_COUNT`    | `smp_count`      | `WASMOS_QEMU_SMP_CPUS` for an SMP kernel, else `1` |
| `WASMOS_QEMU_MONITOR`      | `enable_monitor` | On by default; `0` disables the QMP socket |
| `WASMOS_QEMU_MONITOR_SOCK` | `monitor_socket` | Explicit socket path (implies monitor on) |
| `WASMOS_QEMU_KLOG_PORT`    | `klog_port`      | `virtio` or `com2`                        |
| `WASMOS_QEMU_NIC_MODEL`, `WASMOS_QEMU_NETDEV` | `nic_model`, `netdev` | NIC device and backend |

Read by the harness itself rather than into the configuration:

| Variable | Effect |
|----------|--------|
| `WASMOS_QEMU_ACCEL` | `-accel` value; unset, KVM or HVF is picked for a host-native guest, else TCG |
| `WASMOS_QEMU_SYSLOG_DIR` | Where per-session kernel-log captures go (default: the temp directory) |
| `WASMOS_QEMU_STALL_DUMP`, `WASMOS_QEMU_STALL_DUMP_MAX` | `0` disables the stall dump; at most this many per session (2) |
| `WASMOS_QEMU_DIAG_DOORBELL` | `0` boots aarch64 sessions without the diagnosis doorbell |
| `WASMOS_TEST_TIMEOUT_SCALE` | Multiplies every wait's budget |
| `WASMOS_TEST_PREBUILT` | `1` when the tree was built on another host (`scripts/ci_battery_handoff.py`); a test that needs the build toolchain skips, and a missing build output fails instead of skipping |

#### The ESP

The ESP holds only the bootstrap set and is mounted read-only at `/boot`
([System Volumes](42-system-volumes-and-search-paths.md), step 3), so every
session boots the shared `<build-dir>/esp`, attached as
`format=raw,snapshot=on,file=fat:<esp>`: QEMU's vvfat never sees a guest write
(#676), and a firmware write lands in the overlay. A session with
`kernel_options` boots a private copy instead, since the options are appended
to its `kernel.cmdline`; the copy (about 10 MiB) is removed by `close()`, or via
`atexit`. A test that inspects a staged package on the host reads it from the
system tree, `system_tree_dir()` (`<build-dir>/wasmos`), or an example, probe
or example library from the examples tree, `examples_tree_dir()`
(`<build-dir>/examples`).

Nothing in the boot waits for `/examples` (doc 42), so `require_prompt` of a
session with an examples image attached also waits for its mount
(`require_examples_mount`: fs-wfs's `fs.backend registered mount=/examples`).
`examples_prepare` gives a session a private examples volume the way
`volume_prepare` below does the system volume (`prepare_examples_image`,
formatted under `EXAMPLES_VOLUME_UUID`).

#### A private system volume

The system reads `/wasmos`, not the ESP (doc 42), so a test that changes a
system file -- keys, device rules, fonts, certificates, keymaps, sysinit --
sets `volume_prepare`. `QemuSession.start()` copies `<build-dir>/wasmos` into
a temporary directory, calls `volume_prepare(tree)` on it, and formats the
result into a private image with `mkfs_wfs --populate` under the uuid
`kernel.cmdline` names (`system_volume_uuid`), so the initfs rule mounts it
as it mounts the build's image (`prepare_system_image`; about 0.5 s on
aarch64). The image is removed by `close()` or via `atexit`. A test that
asserts persistence across boots calls `prepare_system_image(cfg, into,
prepare)` itself, sets `system_image` to the result and `system_snapshot` to
False, and boots it twice (`tests/test_trust.py`, `tests/test_keymap.py`).

---

### QemuSession

`QemuSession(cfg, timeout_s=120, echo=True, force_stop_on_timeout=True,
panic_is_fatal=True)` wraps a `subprocess.Popen` for the architecture's QEMU and
accumulates its stdout into a grow-only byte buffer (`self.buf`).  QEMU is
launched with `-serial mon:stdio` so serial output and the embedded HMP
monitor share the same pipe.  The kernel log goes to its own port and is
captured into `session.syslog_path`.  With `klog_port="virtio"` that capture ends
with the virtio_serial driver, so a test that reads panic or late shutdown output
sets `"com2"`, which the kernel writes itself.

#### Lifecycle

```python
# Context manager (recommended)
with QemuSession(cfg, timeout_s=120) as session:
    ...

# Manual
session = QemuSession(cfg)
session.start()   # launches QEMU, optionally connects QemuMonitor
# … test body …
session.close()   # sends Ctrl-A x, terminates process, cleans up
```

`session.monitor` is `None` unless `cfg.enable_monitor` or
`cfg.monitor_socket` is set, in which case it is a connected `QemuMonitor`
instance.

#### Serial output API

| Method                                  | Returns | Description                                                |
|-----------------------------------------|---------|------------------------------------------------------------|
| `send(line)`                            | —       | Write `line` and `\r\n` to QEMU's stdin (serial input)     |
| `send_keys(keys)`                       | —       | Write `keys` as they are, with no Enter                    |
| `require_prompt(...)`                   | —       | Wait for the first prompt; failure names what boot reached |
| `send_command(cmd, timeout_s)`          | `int`   | Type a command; returns the offset where its output starts |
| `expect_echo(start, cmd, timeout_s)`    | `int` or `None` | Offset past the CLI's echo of `cmd`                |
| `expect(needle, timeout_s)`             | `bool`  | Wait until `needle` appears anywhere in `buf`              |
| `expect_from(start, needle, timeout_s)` | `bool`  | Like `expect`, but only searches `buf[start:]`             |
| `await_output(needle, timeout_s, count)` | `bool` | Wait until all output holds `needle` `count` times         |
| `await_boot_complete(timeout_s)`        | `str`   | Wait for the supervisor's boot milestone; `""` or why not  |
| `settle(timeout_s=30)`                  | `bool`  | Type a probe word; wait for the shell to echo it, erase it |
| `mark()`                                | `int`   | Return `len(buf)` — a cursor for later `expect_from` calls |
| `tail(max_bytes=2048)`                  | `str`   | Last N bytes of output for failure diagnostics             |
| `syslog_tail(max_bytes)`, `syslog_wait_count(needle, count, timeout_s)` | `str` | Read the captured kernel log |
| `halt(timeout_s=30)`, `wait_for_exit(timeout_s=5)` | reason or `None`, `bool` | Power the guest off; wait for QEMU to exit |
| `boot_diagnosis()`                      | `str`   | How far boot got, and any panic, in a sentence             |
| `force_stop()`                          | —       | Send `Ctrl-A x` to kill QEMU immediately                   |

`needle` may be `bytes`, `str`, or a compiled `re.Pattern[bytes]`.

`timeout_s` defaults to `session.timeout_s` (set in constructor).  When `expect`
misses its deadline it dumps the stall state, and with
`force_stop_on_timeout=True` (the default) calls `force_stop` before returning
`False`.  `expect_from`, `expect_echo`, `send_command` and `await_output` never
stop the VM.  The first `expect` that matches the CLI prompt also runs
`settle()`, because the prompt appears while services are still starting -- the
serial driver that carries keystrokes among them -- and the vt repaints it after
every log line, so only an echo proves typed keys reach the shell.

The stall dump prints what every vCPU executes, symbolised against the tree's
kernel, and asks the guest for a diagnosis (`request_guest_diagnosis()`), which
prints every CPU's frame and backtrace and the thread table (doc 25, "Diagnosis
Requests and the Per-CPU Block"). On x86_64 that is the monitor's `nmi`. On
aarch64, whose `virt` machine has no NMI, it is a byte written to the diagnosis
doorbell (`ring_diag_doorbell()`): `start()` adds a second `-serial` on a Unix
socket and the boot option `debug.diag_doorbell=0x9040000,40` naming it, unless
`QemuConfig.diag_doorbell` is false, `WASMOS_QEMU_DIAG_DOORBELL=0`, the
kernel log takes the second UART, or the QEMU binary's `virt` maps no second
PL011 (`qemu_maps_diag_doorbell`: the binary's `info mtree` with two serial
ports, cached per binary; QEMU 8.2 has none). Without the doorbell an aarch64
session has no diagnosis trigger: `request_guest_diagnosis()` raises
`GuestDiagnosisUnavailable`, the stall dump logs why
(`diag_doorbell_absent`) and goes on, and `test_diag_dump` skips. The option is
one of the session's `kernel_options`, so it travels in a private ESP copy's
`kernel.cmdline`. `has_diag_doorbell()` says whether the session has one.

Output reading raises `GuestPanicked` once a complete panic dump has arrived
(unless `panic_is_fatal=False`) and `GuestRestarted` when the firmware banner
reappears after a prompt.

Three properties of that buffer bound what a test can conclude:

- `GuestPanicked` is raised from the output pump, after the chunk carrying the
  closing `END KERNEL PANIC` line is appended to `buf` and before `expect`
  scans it. A test that catches it to inspect the marker reads `session.buf`,
  not the return value of an `expect`.
- `GuestRestarted` is armed only after the first prompt. A reset leaves `buf`
  holding the pre-reset output, so a later `expect` can match stale text. A
  triple fault prints no panic (the panic handler is what faulted); the only
  evidence is the firmware banner.
- `buf` holds serial bytes only. Stall-dump lines go to the harness's stdout,
  so `b"[stall-dump]" in session.buf` is always False; read
  `session._stall_dumps > 0`. `boot_diagnosis()` finds the last panic block from
  its opening `KERNEL PANIC` banner (a search for the bare phrase lands on the
  closing `END KERNEL PANIC` line) and ignores the `[diag]` and `[nmi]` lines
  the stall dump itself induces.

#### Expect and mark pattern

Use `mark()` + `expect_from()` to assert ordering of serial events:

```python
session.expect(b"[kernel] kmain")

before = session.mark()
trigger_event()
assert session.expect_from(before, b"[net-stack] link", timeout_s=10)
```

This is safer than a plain `expect` because `expect` would also match an earlier
occurrence of the needle that was already in the buffer.  For a CLI command use
`send_command()` and search from the offset it returns: a mark taken before
sending also covers the echo, so a needle that occurs in the command text matches
before the command has run.

---

### QemuMonitor

`QemuMonitor` speaks the QEMU Machine Protocol (QMP) over a Unix-domain socket
(`AF_UNIX`, `SOCK_STREAM`).  QMP uses newline-delimited JSON — one object per
line — giving structured, machine-readable responses without text-parsing
fragility.

The `-qmp unix:<path>,server,wait=off` QEMU flag is added automatically by
`build_qemu_cmd` when `cfg.monitor_socket` is non-empty.  When
`cfg.enable_monitor=True` and no path is given, `QemuSession.start()` creates a
temporary directory under `/tmp` (kept short to respect macOS's 104-byte
`AF_UNIX` path limit), auto-generates the socket path, and cleans it up via
`atexit`.

#### QMP handshake

On `connect()`, the monitor:
1. Receives the QEMU greeting (`{"QMP": {"version": …}}`).
2. Sends `{"execute": "qmp_capabilities"}` to enter command mode.
3. Discards the `{"return": {}}` acknowledgement.

Connection retries with 0.1 s delays up to a configurable deadline (default
10 s; `QemuSession.start` uses 15 s).

#### Keyboard API

All keyboard methods use `input-send-event` with `{"type": "qcode"}` key
descriptors.  qcode names follow QEMU's `QKeyCode` enum in `qapi/ui.json`
(e.g. `"a"`, `"ret"`, `"ctrl"`, `"shift"`, `"esc"`, `"f1"`, `"backspace"`).

| Method                         | Description                                                  |
|--------------------------------|--------------------------------------------------------------|
| `key_down(key)`                | Send a key-press event (key stays held)                      |
| `key_up(key)`                  | Send a key-release event                                     |
| `key_press(key)`               | `key_down` then `key_up`                                     |
| `send_key(*keys, hold_ms=100)` | Hold a chord for `hold_ms` ms, then release in reverse order |
| `type_text(text, delay_s=0)`   | Inject ASCII text character by character via `_QCODE_MAP`    |

`type_text` uses the module-level `_QCODE_MAP` which covers the full
US-ASCII printable range (32–126) plus `\n`, `\t`, backspace (`\x08`), and ESC
(`\x1b`).  Each entry is a `(qcode_name, needs_shift)` pair.  Characters not
in the map are silently skipped.  The optional `delay_s` parameter inserts a
pause between keystrokes (default 0).

#### Mouse API

| Method                                              | Description                                                             |
|-----------------------------------------------------|-------------------------------------------------------------------------|
| `mouse_move_rel(dx, dy)`                            | Move relative to current position (pixels)                              |
| `mouse_move_abs(x, y, screen_w=1024, screen_h=768)` | Move to absolute screen coordinates, converted to QEMU's 0–0x7FFF range |
| `mouse_button_down(button)`                         | Press and hold a button (`"left"`, `"middle"`, `"right"`, wheel)        |
| `mouse_button_up(button)`                           | Release a button                                                        |
| `click(button)`                                     | Press then release                                                      |
| `double_click(button, delay_s=0.05)`                | Two clicks with an inter-click pause                                    |
| `scroll(clicks)`                                    | Positive = wheel-down, negative = wheel-up                              |

`mouse_button_down`/`click` send QMP button names. `GuestPointer.press(button)`
and raw `monitor.hmp("mouse_button <mask>")` use the HMP bit mask: 1 = left,
2 = RIGHT, 4 = middle (QEMU's help text lists the last two the other way
round); `mouse_button 0` releases.

#### Placing the pointer (GuestPointer)

A relative move is not a position until the guest says so: QEMU's PS/2 mouse
holds motion back until the next input event and virtio-input drops reports
the guest has no buffer for (doc 20, "/sys/gfx/pointer"). A test that clicks a
target places the pointer with `GuestPointer(session)`, which reads the
compositor's position back from `/sys/gfx/pointer` through the serial shell:

| Method                   | Description                                                                      |
|--------------------------|----------------------------------------------------------------------------------|
| `read()`                 | The compositor's pointer position, `(x, y)`                                      |
| `move_to(x, y)`          | Move there; returns once two reads in a row find it there (raises otherwise)     |
| `press(button=1)`        | Press and release where the pointer is, short of the compositor's click limit   |
| `click(x, y, button=1)`  | `move_to`, then `press`                                                          |
| `drag(dx, dy, button=1)` | Press, move with the button held (dropped motion sent again), release once the guest has the pointer at the end of the move or a screen edge stopped it; returns where it was released |

Targets come from the guest where an app can report them: an app reports
where its window is (`GFX_IPC_GET_WINDOW_POSITION`, libui's
`ui_window_locate`) on a `[test]` line, as gfx_smoke does for its windows and
the libui demo's controls (`tests/test_libui_click.py`,
`tests/test_gfx_keyboard.py`). A pointer test needs a display device but no
host window: `cfg.nographic = False` with `cfg.display = "none"`.

#### Status queries

| Method           | Returns                               |
|------------------|---------------------------------------|
| `query_status()` | `{"running": bool, "status": str, …}` |
| `query_mice()`   | List of mouse device dicts            |

#### Link control

`QemuSession.set_link(up: bool, nic: str = "nic0")` forces the emulated NIC
link up or down via the QEMU monitor (requires the monitor). QEMU
flips the virtio-net `VIRTIO_NET_S_LINK_UP` config-status bit, which the driver
forwards to net-stack as `NETDRV_IPC_LINK_NOTIFY`. Used by
`tests/test_net_stack_link_notify_e2e.py`.

#### HMP passthrough and raw execute

```python
# Human Monitor Protocol command via QMP passthrough
output = session.monitor.hmp("info pci")
output = session.monitor.hmp("sendkey ctrl-alt-delete")

# Raw QMP command with arbitrary arguments
resp = session.monitor.execute("query-block")

# Arguments with hyphens in their names (not valid Python identifiers)
resp = session.monitor.execute(
    "human-monitor-command",
    arguments={"command-line": "info registers"},
)
```

`execute()` and `hmp()` append the async `{"event": …}` objects they read while
waiting to `monitor.events`, and raise `RuntimeError` on QMP error responses.
`monitor.poll_events()` makes a round trip and returns `monitor.events`, every
event QEMU has sent so far. QEMU rate-limits some events (`VSERPORT_CHANGE` to
one per second per device, keeping the latest), so a test reads the state an
event stream settles on rather than its exact sequence.

#### Screenshots

```python
# Capture display as PNG (default) — no external tools required
path = session.monitor.screendump()           # auto-named under /tmp
path = session.monitor.screendump("/tmp/before_click.png")

# Raw PPM if PNG conversion is not wanted
path = session.monitor.screendump(fmt="ppm")
```

`screendump(path=None, fmt="png")` calls the HMP `screendump` command to
capture the VGA display as a PPM file, then converts it to PNG via
`_ppm_to_png()`.  The intermediate PPM is written to a temp file and deleted
after conversion.  `path` defaults to an auto-named file under `/tmp`.

`_ppm_to_png()` tries **Pillow** (`PIL.Image`) first for better compression;
if Pillow is not installed it falls back to a pure-Python implementation using
only `struct` and `zlib` from the standard library, so the feature works in a
plain Python environment with no third-party packages.

The PNG file can be read directly by image-processing tools or base64-encoded
for use with multimodal LLM APIs:

```python
import base64

path = session.monitor.screendump()
with open(path, "rb") as f:
    b64 = base64.b64encode(f.read()).decode()
# Provide b64 to an LLM client as an image_url or base64 image block.
```

**Constraint**: `screendump` captures the VGA framebuffer.  In `-nographic`
mode QEMU disables the display; the dump will be blank or return an HMP error.
A session needs `nographic=False` (plus a `display` backend or a virtual
framebuffer) for screenshots to contain meaningful content. A headless test
sets `nographic=False`, `display="none"` (the display device exists, with no
host window) and `enable_monitor=True`; `tests/test_unicode_keyboard.py` is the
reference.

---

### Writing a Test

Integration tests live in `tests/test_*.py` and use Python's `unittest`
framework with `setUpClass`/`tearDownClass` to share one QEMU session across
all methods in a test case.  Every file under `tests/` is listed in exactly one
battery of `tests/batteries.json`; `scripts/run_unittest_suite.py
--verify-batteries` enforces it.

A test whose subject may be absent declares it with a decorator:
`requires_package("<path>", ...)` (relative to `/wasmos`, or an absolute
`/examples/...` path), `requires_option("WASMOS_...")` or
`requires_arch(..., reason=...)`.  A test that needs a build output -- a staged
file, an image, the SDK -- declares it with `requires_build_output(path, ...,
reason=...)`, or `skip_unless_built(...)` inside the test: it skips when the
output is absent, and fails on a prebuilt tree, where an absent output is an
incomplete hand-over rather than an unbuilt target.  `flaky(issue)` marks a test
with a known intermittent failure: it still fails, and the CI report files the
failure as a warning on that issue.

```python
import unittest
import sys, os
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "scripts"))
from qemu_test_framework import QemuSession, default_config

class TestCliPs(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        cls.session.close()

    def test_ps_lists_processes(self):
        out = self.session.send_command("ps")
        self.assertTrue(self.session.expect_from(out, b"ppid", timeout_s=10))
        self.assertTrue(self.session.expect_from(out, b"wamos> ", timeout_s=10))
```

#### Test with keyboard/mouse injection

```python
class TestKeyboardInput(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cfg.enable_monitor = True        # enable QMP socket
        cfg.nographic = False            # required for graphical display
        cfg.display = "gtk"
        cls.session = QemuSession(cfg, timeout_s=120)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        cls.session.close()

    def test_type_in_cli(self):
        m = self.session.mark()
        self.session.monitor.type_text("help\n")
        self.assertTrue(self.session.expect_from(m, b"commands:"))
```

---

### Standalone Scripts

| Script                                   | Purpose                                                    |
|------------------------------------------|------------------------------------------------------------|
| `scripts/qemu_halt_test.py`              | Boot + halt smoke gate (pre-commit)                        |
| `scripts/qemu_bringup_test.py`           | Boot until a kernel marker, for a port that has no CLI yet |
| `scripts/qemu_sched_stress_test.py`      | SMP scheduler stress marker                                |
| `scripts/qemu_ring3_halt_test.py`        | Ring3 isolation + syscall marker assertions                |
| `scripts/qemu_ring3_fault_storm_test.py` | Scheduler liveness under repeated fault load               |
| `scripts/qemu_ui_test.py`                | UI + serial boot smoke with display backend auto-detection |
| `scripts/run_unittest_suite.py`          | `unittest` runner for `tests/`, whole or one battery       |
| `scripts/ci_battery_handoff.py`          | `run-qemu-cli-test` replayed from a tree built elsewhere   |

---

### Constraints

**No parallel QEMU runs.**  All integration targets of a build directory share
`out/<dir>/esp` (a directory QEMU serves as a writable FAT disk).  Running two QEMU tests concurrently causes `Error deleting` races
and boot-config corruption.  Always run one target at a time.

**Tests assert runtime behaviour only.**  Serial output markers, exit codes,
and state transitions are valid.  Source-text presence checks (regex/string
matching against repository files) are forbidden — they are brittle and do not
verify behaviour.

**QMP monitor requires QEMU ≥ 2.x** for `input-send-event`.  All current
development environments meet this requirement.

**`type_text` uses the US-ASCII keyboard layout** (the `_QCODE_MAP` table is
built for a standard US keyboard).  Characters outside the printable ASCII range
or unmapped symbols are silently skipped.
