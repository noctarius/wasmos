#!/usr/bin/env python3
import argparse
import atexit
import json
import os
import re
import selectors
import socket
import struct
import subprocess
import unittest
import zlib
import sys
import tempfile
import time
import shutil
import platform
from dataclasses import dataclass, replace
from typing import Callable, Optional, Pattern, Union

# The per-architecture QEMU machine description is buildgen's ARCHES table, so
# the harness and the run-qemu targets boot the same machine.
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "buildgen"))
from toolchains import ARCHES  # noqa: E402


@dataclass
class QemuConfig:
    ovmf_code: str
    ovmf_vars: str
    esp_dir: str
    userfs_image: str = ""
    # A raw WFS volume, attached as a third disk (block unit 2). Unlike the two
    # FAT disks this cannot be a synthetic FAT directory, so it is an image
    # mkfs_wfs built; absent, the guest simply has no WFS unit to mount.
    wfs_image: str = ""
    # A SECOND WFS volume, for a test that wants one filesystem reached over two
    # transports. Separate from wfs_image rather than the same file attached
    # twice, because the two must be distinguishable: mkfs_wfs gives each image
    # its own uuid, and a mount rule that names a volume by identity cannot tell
    # apart two attachments of one file. Attached by the test that wants it, not
    # by build_qemu_command.
    wfs_virtio_image: str = ""
    # The system volume wasmos.img (docs/architecture/42-system-volumes-and-
    # search-paths.md), attached over virtio-blk at SYSTEM_VIRTIO_BLK_ADDR on
    # every architecture and mounted at /wasmos by the initfs rule that selects
    # the volume `system.volume=` names. Always a snapshot=on overlay: nothing
    # in normal operation writes the system volume, and every boot starts from
    # the pristine image. Empty: WASMOS_SYSTEM_IMAGE, else
    # out/default/wasmos.img; absent, the guest has no /wasmos.
    system_image: str = ""
    # Whether the system image gets a snapshot=on overlay. A test that has to
    # prove a write reached /wasmos -- a saved configuration surviving a reboot
    # -- clears it and attaches its own image (prepare_system_image), because
    # writes then land in the file named by system_image and stay there.
    system_snapshot: bool = True
    # Called with the path of a private copy of the staged system tree
    # (wasmos/ beside system_image) before the session boots, to rearrange what
    # a test is about: keys, rules, fonts, packages, sysinit. The session then
    # boots a private wasmos.img formatted from the copy under the uuid the
    # ESP's kernel.cmdline names, so the initfs rule mounts it at /wasmos in
    # place of the shared image (docs/architecture/42-system-volumes-and-
    # search-paths.md, "Test Harness").
    volume_prepare: Optional[Callable[[str], None]] = None
    # The examples volume examples.img (docs/architecture/42-system-volumes-
    # and-search-paths.md), attached over virtio-blk at EXAMPLES_VIRTIO_BLK_ADDR
    # on every architecture and mounted at /examples by the system rule that
    # names EXAMPLES_VOLUME_UUID. Always a snapshot=on overlay, like the system
    # image: a write to /examples (the hellos' long-name check) lasts one boot.
    # Empty: WASMOS_EXAMPLES_IMAGE, else out/default/examples.img; a
    # WASMOS_EXAMPLES_IMAGE set empty (a tree built without the volume) or a
    # path that does not exist attaches none, and the guest has no /examples.
    examples_image: str = ""
    # Called with the path of a private copy of the staged examples tree
    # (examples/ beside examples_image) before the session boots, to rearrange
    # a probe; the session then boots a private examples.img formatted from the
    # copy under EXAMPLES_VOLUME_UUID (prepare_examples_image), as
    # volume_prepare does for /wasmos.
    examples_prepare: Optional[Callable[[str], None]] = None
    # Whether the WFS drive gets a throwaway copy-on-write overlay. True keeps
    # the suite repeatable; a test that has to prove a write REACHED the media --
    # the clean-unmount flag surviving a halt, say -- sets it False and must then
    # supply its own scratch copy of the image, because writes land in the file
    # named by wfs_image and stay there.
    wfs_snapshot: bool = True
    # Whether the /user GPT image gets a throwaway overlay. Same contract as
    # wfs_snapshot above, and on for the same reason.
    userfs_snapshot: bool = True
    nographic: bool = True
    display: str = ""
    # File the guest's kernel-log port is captured into: the kernel log and
    # nothing else, complete and in order whatever the vt is doing, whichever
    # slot COM1 is bound to. Empty: QemuSession.start creates one per session in
    # WASMOS_QEMU_SYSLOG_DIR (default: the temp dir), kept only when a timeout
    # reported it.
    syslog_path: str = ""
    # Which port carries the kernel log into syslog_path:
    #   "virtio" (default) -- a virtio console (virtio-serial-pci at a fixed
    #       slot, virtconsole port 0) that the virtio_serial driver feeds from
    #       the kmsg ring. It starts when device-manager spawns that driver and
    #       replays the ring from boot, but carries nothing after the driver is
    #       gone: no panic, no end of a shutdown.
    #   "com2" -- the second UART, which the kernel writes itself
    #       (log.serial=com2 is added to this session's kernel options): from
    #       the first lines of boot through a panic, with no driver involved.
    #       For kernel self-test trees and tests that read shutdown or panic
    #       output. x86_64 only: QEMU virt has a single UART. Override the
    #       default with WASMOS_QEMU_KLOG_PORT.
    klog_port: str = ""
    # Named ports on the kernel-log port's virtio-serial bus (klogbus, with
    # klog_port "virtio"): each name becomes a virtserialport whose host side is
    # a Unix socket QEMU serves (server=on,wait=off), so the port's host side is
    # closed until a test connects to QemuSession.vserial_socket(name). Port
    # numbers follow the order given, after the console's port 0. Each port
    # is a device with an id (QemuSession.vserial_device_id), so a test can
    # unplug and plug it again and read its VSERPORT_CHANGE events; the
    # console is device "klogcon".
    vserial_ports: tuple = ()
    # The directory holding those sockets. Empty: QemuSession.start creates
    # one under /tmp (Unix socket paths are limited to 104 bytes on macOS).
    vserial_socket_dir: str = ""
    # QEMU properties of that virtio-serial bus device, e.g. ("max_ports=1",),
    # a device that offers no VIRTIO_CONSOLE_F_MULTIPORT (the console port
    # alone, no control queues, no named port), or ("vectors=0",), one with no
    # MSI-X table, which puts the driver on its INTx line.
    vserial_bus_props: tuple = ()
    # Guest architecture, a key of toolchains.ARCHES; it selects the QEMU
    # binary, machine and firmware layout. Empty: WASMOS_ARCH, else x86_64.
    arch: str = ""
    # The qemu-system binary. Empty: WASMOS_QEMU, else qemu-system-<arch> from
    # PATH.
    qemu_binary: str = ""
    # Boot options appended to this session's \kernel.cmdline, e.g.
    # ("linmem.slots=36",). The options go into a private copy of the ESP (the
    # bootstrap set, about 10 MiB), never the shared one other sessions boot.
    # Every other session boots the shared ESP, which is read-only
    # (docs/architecture/42-system-volumes-and-search-paths.md, "Test
    # Harness"); a test that rearranges system files does so on its own system
    # volume (volume_prepare).
    kernel_options: tuple = ()
    # QMP monitor: set enable_monitor=True to have QemuSession auto-create the
    # socket, or set monitor_socket directly to a path to use a specific one.
    enable_monitor: bool = False
    monitor_socket: str = ""
    # aarch64: give the kernel a diagnosis doorbell (#993). QEMU virt refuses the
    # monitor's `nmi`, so the stall dump writes a byte to a second PL011 that
    # the kernel owns instead (docs/architecture/25-diagnostics-status.md): the
    # session adds that UART as the second `-serial`, backed by a Unix socket
    # (diag_doorbell_socket, created by QemuSession.start), and names it to the
    # kernel with `debug.diag_doorbell=0x9040000,40` -- the address and INTID
    # virt gives its second UART. The option is one of the session's
    # kernel_options, so it travels in a private copy of the ESP. Ignored on
    # x86_64, whose stall dump sends the monitor NMI, and with klog_port
    # "com2". WASMOS_QEMU_DIAG_DOORBELL=0 turns it off.
    diag_doorbell: bool = True
    diag_doorbell_socket: str = ""
    smp_count: int = 1
    # Guest RAM, a QEMU -m size. Empty takes WASMOS_QEMU_MEMORY (the build
    # passes Kconfig's WASMOS_QEMU_MEMORY_MB), else 512M.
    memory: str = ""
    # NIC model attached via user-mode networking so the virtio-net driver has a
    # device to probe.  Set to "none" (or WASMOS_QEMU_NIC_MODEL=none) to omit.
    nic_model: str = "virtio-net-pci"
    # QEMU netdev backend spec (everything after `-netdev`). Defaults to
    # user-mode (SLIRP) NAT with QEMU's built-in DHCP server. Override via the
    # WASMOS_QEMU_NETDEV env var to bridge onto a real network. Must keep
    # `id=net0` so the paired `-device ...,netdev=net0` still matches. Examples:
    #   macOS bridge to LAN:  vmnet-bridged,id=net0,ifname=en0   (needs sudo)
    #   macOS Apple NAT+DHCP:  vmnet-shared,id=net0              (needs sudo)
    #   Linux tap:             tap,id=net0,ifname=tap0,script=no,downscript=no
    netdev: str = "user,id=net0"
    # The entropy device every boot carries for the virtio-rng driver
    # (transitional 1AF4:1005). A test appends device options here --
    # `vectors=0` puts the driver on its INTx path.
    rng_device: str = "virtio-rng-pci"
    # The display device arguments, replacing the architecture's own
    # (toolchains.ARCHES[...].qemu_display) when not None: () boots with no
    # display device, ("-device", "virtio-gpu-pci") with a virtio GPU. None keeps
    # the architecture's default.
    display_devices: Optional[tuple] = None
    # Extra QEMU arguments appended verbatim after the standard device set, for a
    # test that needs a device the whole suite must not carry -- an attached
    # virtio-blk disk, say. A tuple so the default stays immutable.
    extra_args: tuple = ()
    # The GIC version QEMU virt emulates on aarch64: "2" (a GICv2 with a GICv2m
    # MSI frame) or "3" (a GICv3 with an ITS). Empty takes
    # WASMOS_QEMU_GIC_VERSION, else the machine's own (gic-version=3 in
    # toolchains.ARCHES). Refused on an architecture without a GIC.
    gic_version: str = ""
    # The MSI controller QEMU virt builds beside its GIC on aarch64: "its" or
    # "gicv2m", passed as virt's msi= property (11.2 has it, 10.0 and 8.2 do
    # not; see qemu_virt_takes_msi). Empty leaves the machine's own choice,
    # which is an ITS on a GICv3 under TCG or KVM and a GICv2m frame on a
    # GICv3 under HVF.
    msi_controller: str = ""
    # QEMU CPU properties appended to the -cpu model, e.g. "rdrand=off" for an
    # x86_64 CPU without RDRAND. Empty adds none.
    cpu_props: str = ""
    # A QEMU CPU model that replaces the default one, e.g. "cortex-a72" for an
    # ARMv8.0 aarch64 core without LSE. Only TCG emulates a named model on any
    # host (a hardware accelerator runs the host's CPU), so the session runs
    # under TCG whatever WASMOS_QEMU_ACCEL says. Empty keeps the default.
    cpu_model: str = ""

    def __post_init__(self) -> None:
        # Fill the optional disks in from the environment when a caller built the
        # config positionally: a field a caller did not name would otherwise keep
        # its dataclass default, which for a disk means the guest never sees it.
        if not self.wfs_image:
            self.wfs_image = os.environ.get(
                "WASMOS_WFS_IMAGE", os.path.join("out", "default", "wfs.img")
            )
        if not self.memory:
            self.memory = os.environ.get("WASMOS_QEMU_MEMORY", "512M")
        if not self.klog_port:
            self.klog_port = os.environ.get("WASMOS_QEMU_KLOG_PORT", "virtio")
        if not self.arch:
            self.arch = os.environ.get("WASMOS_ARCH", "x86_64")
        if self.arch not in ARCHES:
            raise ValueError(
                f"unknown guest architecture {self.arch!r} (have: {', '.join(ARCHES)})"
            )
        if self.klog_port == "com2" and self.arch != "x86_64":
            raise ValueError(
                f"klog_port 'com2' needs a second UART; {self.arch} has none"
            )
        if (
            self.vserial_ports or self.vserial_bus_props
        ) and self.klog_port != "virtio":
            raise ValueError(
                "vserial_ports and vserial_bus_props apply to the kernel-log port's "
                "virtio-serial bus, which klog_port 'virtio' adds"
            )
        if not self.gic_version:
            self.gic_version = os.environ.get("WASMOS_QEMU_GIC_VERSION", "").strip()
        if self.gic_version:
            if self.gic_version not in ("2", "3"):
                raise ValueError(
                    f"gic_version {self.gic_version!r}: QEMU virt takes 2 or 3"
                )
            if not any("gic-version=" in a for a in ARCHES[self.arch].qemu_machine):
                raise ValueError(f"gic_version needs a GIC; {self.arch} has none")
        if self.msi_controller:
            if self.msi_controller not in ("its", "gicv2m"):
                raise ValueError(
                    f"msi_controller {self.msi_controller!r}: QEMU virt takes its or gicv2m"
                )
            if not any("gic-version=" in a for a in ARCHES[self.arch].qemu_machine):
                raise ValueError(f"msi_controller needs a GIC; {self.arch} has none")
        if not self.qemu_binary:
            self.qemu_binary = os.environ.get("WASMOS_QEMU", f"qemu-system-{self.arch}")
        if not self.wfs_virtio_image:
            self.wfs_virtio_image = os.environ.get(
                "WASMOS_WFS_VIRTIO_IMAGE",
                os.path.join("out", "default", "wfs_virtio.img"),
            )
        if not self.system_image:
            self.system_image = os.environ.get(
                "WASMOS_SYSTEM_IMAGE",
                os.path.join(default_build_dir("out/default"), "wasmos.img"),
            )
        if not self.examples_image:
            self.examples_image = default_examples_image(os.path.join("out", "default"))
        if self.userfs_image:
            return
        env_userfs = os.environ.get("WASMOS_USERFS_IMAGE", "")
        if env_userfs:
            self.userfs_image = env_userfs


def vserial_device_id(index: int) -> str:
    """The QEMU device id of QemuConfig.vserial_ports[index]."""
    return f"vsdev{index}"


def vserial_socket_path(socket_dir: str, index: int) -> str:
    """The host socket of QemuConfig.vserial_ports[index]."""
    return os.path.join(socket_dir, f"port{index}.sock")


def _read_build_tools(build_dir: str) -> dict:
    """The tool paths ./configure resolved for a build directory
    (<build_dir>/buildgen-tools.json), or {} when it has none."""
    path = os.path.join(build_dir, "buildgen-tools.json")
    if not os.path.exists(path):
        return {}
    with open(path, "r", encoding="utf-8") as handle:
        return json.load(handle)


def default_kernel_path(build_dir: str = "out/default") -> str:
    """Path to the kernel image the tests should boot.

    Honours WASMOS_KERNEL, which the run targets set to their own
    <build-dir>/kernel.elf. Without it every test resolved the literal "build"
    directory, so a suite launched from any other configuration's tree (another
    architecture's or SMP setting's, say) copied the DEFAULT tree's kernel over
    its ESP and silently tested the wrong kernel -- while reporting a pass.
    """
    return os.environ.get("WASMOS_KERNEL", os.path.join(build_dir, "kernel.elf"))


CLI_PROMPT = b"wamos> "


# One complete guest log line: a bracketed tag ("[net-stack]", "[test]",
# "[diag]") through its newline. Service logs and the CLI share COM1; klog writes
# a whole line at once while the CLI echoes keystroke by keystroke, so a log line
# can land between two echoed characters, but only ever as a whole line.
_INJECTED_LOG_LINE = rb"(?:\[[^\]\r\n]+\][^\n]*\n)*"


def match_is_final(pattern: Pattern[bytes], view: bytes) -> bool:
    """Whether `pattern` matches `view` with a match more output cannot change.

    The serial pump stops wherever the bytes happen to be, so `view` can end
    inside a number or a word. A match ending on a letter or digit at the very
    end of `view` may be the front of a longer one ("1278x7" of "1278x747"):
    it is final only once a byte follows it. A match ending anywhere else, or
    on any other byte (a prompt's trailing space, a line end), is final at
    once. Regression: #1077.
    """
    m = pattern.search(view)
    if m is None:
        return False
    end = m.end()
    return end < len(view) or end == 0 or not view[end - 1 : end].isalnum()


def find_echo(buf: bytes, start: int, cmd: str) -> Optional[tuple]:
    """Locate the CLI's echo of `cmd` at or after `start` as (begin, end).

    `begin` is the first echoed byte and `end` is one past the last, so output
    the command produced starts at `end`. Between two echoed bytes the echo may
    contain whole bracket-tagged log lines and nothing else: a partial line, an
    untagged line, a bare newline or a missing keystroke is a different stream
    from the one that was typed, and is reported as no echo. Without injected
    lines the span equals a plain search for the command's bytes.
    """
    needle = cmd.encode("utf-8")
    if not needle:
        return None
    pattern = _INJECTED_LOG_LINE.join(
        re.escape(needle[i : i + 1]) for i in range(len(needle))
    )
    match = re.compile(pattern).search(bytes(buf), max(start, 0))
    if not match:
        return None
    return match.start(), match.end()


# How the vt redraws an open line when a log line arrives while it is open
# (src/services/vt/vt_outmux.c): the line is erased -- "\r" + CSI K, or for a
# wrapped line "\r" + CSI n A + CSI J -- the whole log line is printed, and the
# open line is repainted after it.
_ERASE_AFTER_CR = re.compile(rb"(?:\x1b\[\d+A)?\x1b\[[KJ]")
_MERGE_ERASE = re.compile(rb"\r" + _ERASE_AFTER_CR.pattern)


def find_command_line_end(buf: bytes, echo_end: int, cmd: str) -> tuple:
    """Return (offset, settled): where the command's output starts.

    `echo_end` is find_echo's end of the echoed characters. The CLI writes the
    line's newline after them, and a log line arriving in between makes the vt
    erase the still-open line, print the log line and repaint the line after it.
    The repaint carries whatever else was on that line -- the prompt, a previous
    command's output left without a newline -- so it must not be counted as this
    command's output. Each such repaint (erase, one log line, the line ending in
    the command again) is stepped over, and so is the newline that ends the
    line.

    Nothing else is. Kernel log the kernel writes straight to COM1 (a vt console
    ring that overflowed) arrives without an erase and can precede the newline;
    for a command like `kmaps all` it IS the output, so the offset stops before
    it.

    `settled` is False while the bytes after the offset could still turn out to
    be a repaint or a newline -- nothing yet, a lone "\r", or a repaint still
    arriving -- so the caller should wait for more.
    """
    data = bytes(buf)
    needle = cmd.encode("utf-8")
    pos = echo_end
    while True:
        rest = data[pos:]
        if not rest or rest == b"\r":
            return pos, False
        if rest.startswith(b"\n"):
            return pos + 1, True
        if rest.startswith(b"\r\n"):
            return pos + 2, True
        if not rest.startswith(b"\r\x1b"):
            return pos, True
        erase = _MERGE_ERASE.match(data, pos)
        if not erase:
            # An escape sequence still arriving, or one that is not the merge's.
            return pos, len(rest) >= 8
        log_end = data.find(b"\n", erase.end())
        if log_end < 0:
            return pos, False
        repaint_end = data.find(b"\n", log_end + 1)
        repaint = (
            data[log_end + 1 :] if repaint_end < 0 else data[log_end + 1 : repaint_end]
        )
        at = repaint.find(needle)
        if at >= 0 and at + len(needle) <= len(repaint):
            # The repaint ends with the full command; anything typed later (none
            # here) would follow it. Continue after it.
            pos = log_end + 1 + at + len(needle)
            continue
        if repaint_end < 0:
            return pos, False
        return pos, True


# A console log line as a terminal shows it: a bracketed tag, then the message.
_LOG_LINE = re.compile(rb"^\[[A-Za-z0-9_.@/-]+\] ")


def shown_line(line: bytes) -> bytes:
    """What a terminal shows for one console line (`line` holds no newline).

    Each carriage return starts the column over. After one, the vt's erase
    (_MERGE_ERASE) clears the line, so what follows it is all that shows --
    "/ wamos> \\r\\x1b[K[tag] message" shows the log line alone; without an
    erase, what follows overwrites the line one byte per column. Bytes stand
    for columns, which holds for the ASCII the tests compare."""
    parts = line.split(b"\r")
    shown = parts[0]
    for part in parts[1:]:
        erase = _ERASE_AFTER_CR.match(part)
        shown = part[erase.end() :] if erase else part + shown[len(part) :]
    return shown


def command_output_lines(transcript: bytes) -> list:
    """The lines a command printed, as a terminal shows them.

    `transcript` starts at send_command's offset, past the echoed command and
    its newline, and runs past the next prompt. The output is every line before
    the line holding that prompt: what follows it -- a second prompt, a log line
    the vt printed over one -- depends on how much the console had written when
    the prompt wait returned. Each line is taken as shown_line renders it, and
    the bracket-tagged log lines services and the runtime write to the same
    console ("[warp-driver] start: cat") are left out."""
    at = transcript.find(CLI_PROMPT)
    if at >= 0:
        transcript = transcript[: transcript.rfind(b"\n", 0, at) + 1]
    lines = transcript.replace(b"\r\n", b"\n").split(b"\n")[:-1]
    shown = [shown_line(line) for line in lines]
    return [line for line in shown if not _LOG_LINE.match(line)]


# Guest-state capture on a stalled command. A wedged guest answers nothing, and
# the serial log then ends mid-sentence with no indication of what stopped --
# which is the whole difficulty of the intermittent whole-session hang (see
# #166). QEMU knows what every vCPU is doing even when the guest does
# not, so on a timeout the session asks it and symbolises the result against the
# kernel image. Disabled by setting WASMOS_QEMU_STALL_DUMP=0.
_STALL_DUMP_ENABLED = os.environ.get("WASMOS_QEMU_STALL_DUMP", "1") != "0"
# Per session. One dump answers "what is each CPU doing"; repeating it for every
# later command of a dead session just buries the first one.
_STALL_DUMP_MAX = int(os.environ.get("WASMOS_QEMU_STALL_DUMP_MAX", "2") or "2")

# Multiplies every expect()/settle() deadline. A CI runner is far slower than a
# developer's machine -- boots that take 12s locally have taken over 120s there
# -- and raising each test's literal timeout would slow local runs for a problem
# they do not have. WASMOS_TEST_TIMEOUT_SCALE lets CI buy patience in one place.
_TIMEOUT_SCALE = float(os.environ.get("WASMOS_TEST_TIMEOUT_SCALE", "1") or "1")


def _split_guest_samples(lines):
    """The [diag] lines of each guest sample, in order."""
    blocks = []
    current = None
    for line in lines:
        if "--- guest sample" in line:
            current = []
            blocks.append(current)
        elif current is not None:
            current.append(line)
    return blocks


class GuestRestarted(RuntimeError):
    """The guest reset while a test was driving it.

    Its own type so a caller can tell it from an ordinary assertion failure: a
    reset is an environment event, not a property of the thing being asserted,
    and the tests that hit it were asserting something unrelated.
    """


class GuestPanicked(RuntimeError):
    """The guest panicked while a test was driving it.

    Its own type, like GuestRestarted, and for the same reason: a panic is not
    a property of whatever was being asserted. Everything after it is a dead
    machine answering nothing, so a test that keeps going fails on whichever
    assertion happens to come next and reports THAT as the problem.

    This is not hypothetical. A boot that panicked `init_no_sysinit` -- no
    userspace at all -- was reported as `FAIL: test_dhcp_lease_brings_interface_up`
    and written off as a flaky networking test. The DHCP lease was never the
    issue; the guest had no services.

    A test that MEANS to panic the guest passes panic_is_fatal=False.
    """


def _first_group(pattern, text, group=1, flags=0):
    """The first match's group, or None. Keeps the diagnosis readable."""
    m = re.search(pattern, text, flags)
    if not m:
        return None
    return m.group(group)


def _parse_diag_threads(block):
    """{tid: {name, state, disp}} from one guest sample's [diag] thread lines."""
    out = {}
    for line in block:
        m = re.search(r"tid=(\d+) pid=\d+ (\S+) st=(\S+).*disp=(\d+)", line)
        if m:
            out[m.group(1)] = {
                "name": m.group(2),
                "state": m.group(3),
                "disp": m.group(4),
            }
    return out


def _parse_rips(regs_text):
    """{cpu_id: pc} from `info registers -a`: RIP on x86_64, PC on aarch64."""
    out = {}
    cpu_id = None
    for line in regs_text.splitlines():
        stripped = line.strip()
        m = re.match(r"CPU#(\d+)", stripped)
        if m:
            cpu_id = m.group(1)
            continue
        m = re.match(r"(?:RIP|PC)=([0-9a-fA-F]+)", stripped)
        if m and cpu_id is not None:
            out[cpu_id] = int(m.group(1), 16)
    return out


# Everything the kernel executes lives in the higher half; anything below it is
# guest or firmware code, which the kernel image cannot name. The half starts
# lower on aarch64 (TTBR1, 48-bit VA).
_KERNEL_VA_BASES = {"x86_64": 0xFFFFFFFF80000000, "aarch64": 0xFFFFFF8000000000}
_KERNEL_VA_BASE = _KERNEL_VA_BASES.get(
    os.environ.get("WASMOS_ARCH", "x86_64"), 0xFFFFFFFF80000000
)


def _resolve_kernel_addrs(kernel, addrs):
    """addr -> "func at file:line", via scripts/decode_kernel_panic.py.

    That module is the project's address resolver: it uses addr2line rather than
    a symbol table, so it answers with a source location instead of
    `symbol+offset`, and it already knows how to find llvm-addr2line from the
    build's own toolchain. Resolving addresses a second way here would be one
    more copy of a rule to drift.

    Best-effort: anything missing (the module, the tool, the image) yields an
    empty map and the caller prints raw addresses.
    """
    if not addrs or not kernel or not os.path.exists(kernel):
        return {}
    try:
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import decode_kernel_panic as panic
    except Exception:
        return {}
    try:
        tool = panic.discover_addr2line(os.environ.get("LLVM_ADDR2LINE", ""), kernel)
        if not tool:
            return {}
        hexed = [f"{a:016x}" for a in sorted(set(addrs))]
        return panic.resolve_addresses(tool, kernel, hexed)
    except Exception:
        return {}


def default_userfs_image(esp_dir: str = "", explicit: str = "") -> str:
    """Path to the /user GPT image, or "" when there is none to attach.

    Resolution order: an explicit argument, then WASMOS_USERFS_IMAGE, then
    `user.img` beside the ESP -- which is where the build writes it, and which
    keeps a runner launched against one configuration's tree from attaching
    another's disk. Returns "" when nothing resolves to a file that exists: a
    suite that never touches /user still runs, and one that does fails on the
    mount it cares about rather than on a QEMU argument.
    """
    candidate = explicit or os.environ.get("WASMOS_USERFS_IMAGE", "")
    if not candidate and esp_dir:
        candidate = os.path.join(os.path.dirname(os.path.abspath(esp_dir)), "user.img")
    return candidate if candidate and os.path.exists(candidate) else ""


def default_build_dir(build_dir: str = "out/default") -> str:
    """The build tree a test belongs to.

    Derived from WASMOS_KERNEL rather than exported separately, because every
    run target already sets that to its own <build-dir>/kernel.elf.
    """
    kernel = os.environ.get("WASMOS_KERNEL")
    if kernel:
        return os.path.dirname(kernel) or build_dir
    return build_dir


def _build_config_lines(build_dir: str) -> list:
    """The stripped lines of the tree under test's .config. A tree that
    ./configure produced always has one, and every run target points
    WASMOS_KERNEL into its own tree; without the file no option has an answer,
    so this raises instead of reading every option as off."""
    path = os.path.join(default_build_dir(build_dir), ".config")
    try:
        with open(path, encoding="utf-8") as fh:
            return [line.strip() for line in fh]
    except OSError as err:
        raise RuntimeError(
            f"{path} is missing: the tree under test (WASMOS_KERNEL's directory, "
            "else out/default) was not produced by ./configure, or was copied "
            "without its .config"
        ) from err


def build_config_enabled(symbol: str, build_dir: str = "out/default") -> bool:
    """Whether the tree under test was configured with Kconfig `symbol` set
    (`CONFIG_<symbol>=y` in its .config). For a test whose subject a choice
    replaces -- the supervised clock unit under WASMOS_RTC_EFI -- rather than
    one that a configuration breaks. Raises RuntimeError when the tree has no
    .config."""
    return f"CONFIG_{symbol}=y" in _build_config_lines(build_dir)


def default_examples_image(build_dir: str) -> str:
    """The examples image a session attaches when QemuConfig names none:
    WASMOS_EXAMPLES_IMAGE when it is set (the run targets set it, empty in a
    configuration without the volume), else examples.img in the tree under
    test (default_build_dir) -- but nothing when that tree's .config switches
    WASMOS_EXAMPLES_VOLUME off, so an examples.img an earlier configuration
    left there is not attached."""
    if "WASMOS_EXAMPLES_IMAGE" in os.environ:
        return os.environ["WASMOS_EXAMPLES_IMAGE"]
    try:
        if build_config_disabled("WASMOS_EXAMPLES_VOLUME", build_dir):
            return ""
    except RuntimeError:
        pass  # no .config: the default, on
    return os.path.join(default_build_dir(build_dir), "examples.img")


def build_config_disabled(symbol: str, build_dir: str = "out/default") -> bool:
    """Whether the tree under test switched Kconfig bool `symbol` off
    (`# CONFIG_<symbol> is not set` or `=n` in its .config). False when the
    .config does not name the symbol, so a default-on option reads as on.
    Raises RuntimeError when the tree has no .config."""
    lines = _build_config_lines(build_dir)
    return f"# CONFIG_{symbol} is not set" in lines or f"CONFIG_{symbol}=n" in lines


def requires_option(symbol: str, on: tuple = ()):
    """Skip a test or test class when the tree under test switched off the
    default-on Kconfig bool `symbol`, which takes the test's subject out of the
    image, such as the boot self-tests. The subject is then absent, not
    broken. A test whose subject is a component's package uses
    requires_package. `on` limits the requirement to those guest architectures
    -- the virtio GPU is aarch64's display but nothing on x86_64."""
    if on and guest_arch() not in on:
        return unittest.skipIf(False, "")
    return unittest.skipIf(
        build_config_disabled(symbol), f"the tree is configured without {symbol}"
    )


def flaky(issue: int):
    """Mark a test method or class as a known flaky one, tracked by `issue`.

    The marker changes nothing about how the test runs: it fails as any test
    does. scripts/unittest_results.py records it beside the outcome, and
    scripts/ci_test_report.py reports the failure of a marked test as a
    warning on that issue instead of failing the CI job. A marker names an
    open issue; it goes when the issue is fixed."""
    if isinstance(issue, bool) or not isinstance(issue, int) or issue <= 0:
        raise ValueError("flaky() needs the number of the issue that tracks it")

    def mark(target):
        target.wasmos_flaky_issue = issue
        return target

    return mark


def switched_off_packages(build_dir: str = "out/default") -> set:
    """The packages the tree under test leaves out because the configuration
    switched their component off: the "remove" lists of the staging plans
    (scripts/system/BUILD.py esp), the system tree's (<build-dir>/
    wasmos-plan.json) as paths relative to /wasmos, such as
    "system/drivers/virtio_net.wap", and the examples tree's
    (<build-dir>/examples-plan.json) as absolute /examples paths, such as
    "/examples/probes/aotfat.wap". Empty when the tree has no plan, so a package
    reads as present."""
    found = set()
    for plan, prefix in (
        ("wasmos-plan.json", ""),
        ("examples-plan.json", "/examples/"),
    ):
        path = os.path.join(default_build_dir(build_dir), plan)
        try:
            with open(path, encoding="utf-8") as fh:
                found |= {prefix + d for d in json.load(fh).get("remove", [])}
        except (OSError, ValueError):
            pass
    return found


# Where the CLI looks up a bare command name: its default PATH
# (src/services/cli/cli.c, CLI_DEFAULT_PATH), as switched_off_packages names
# the packages there: relative to /wasmos, or absolute on /examples.
COMMAND_DIRS = (
    "apps",
    "system/services",
    "system/drivers",
    "system/utils",
    "/examples/hello",
    "/examples/apps",
    "/examples/probes",
)


def skip_if_switched_off(line: str, build_dir: str = "out/default") -> None:
    """Raise unittest.SkipTest when the command `line` runs a package the tree
    under test switched off: its command word (the first, or the one after the
    CLI's `spawn`/`exec`) names one through the CLI's command lookup
    (COMMAND_DIRS), or any word names one by its /wasmos or /examples path,
    with or without the .wap suffix."""
    off = switched_off_packages(build_dir)
    if not off:
        return
    words = line.split()
    named = set()
    for w in words:
        if w.startswith("/wasmos/"):
            named |= {w[len("/wasmos/") :], w[len("/wasmos/") :] + ".wap"}
        elif w.startswith("/examples/"):
            named |= {w, w + ".wap"}
    if words and words[0] in ("spawn", "exec"):
        words = words[1:]
    if words and "/" not in words[0]:
        named |= {f"{d}/{words[0]}.wap" for d in COMMAND_DIRS}
    hit = sorted(named & off)
    if hit:
        raise unittest.SkipTest(f"the tree is configured without {', '.join(hit)}")


def requires_package(*dests: str, on: tuple = ()):
    """Skip a test or test class when the tree under test switched off the
    component that installs any of `dests` (paths as switched_off_packages
    names them: "system/drivers/virtio_net.wap" on /wasmos,
    "/examples/probes/aotfat.wap" on /examples). The subject is then absent, not broken;
    a package missing for any other reason fails the test. `on` limits the
    requirement to those guest architectures -- the virtio GPU is aarch64's
    display but nothing on x86_64."""
    if on and guest_arch() not in on:
        return unittest.skipIf(False, "")
    off = sorted(switched_off_packages() & set(dests))
    return unittest.skipIf(
        bool(off), f"the tree is configured without {', '.join(off)}"
    )


def prebuilt_tree() -> bool:
    """Whether the tree under test was built on another host and handed over
    (WASMOS_TEST_PREBUILT=1, set by scripts/ci_battery_handoff.py run)."""
    return os.environ.get("WASMOS_TEST_PREBUILT") == "1"


def _build_output_absent(paths: tuple, reason: str) -> Optional[str]:
    """The message for build outputs among `paths` that do not exist, or None
    when all do. An empty path counts as absent."""
    missing = [p for p in paths if not p or not os.path.exists(p)]
    if not missing:
        return None
    return f"{reason} (missing: {', '.join(repr(p) for p in missing)})"


def skip_unless_built(*paths: str, reason: str) -> None:
    """Raise unittest.SkipTest when a build output a test needs -- a staged
    file, an image, the SDK -- does not exist: the developer has not built it.
    On a prebuilt tree the build ran elsewhere and everything it produced was
    handed over, so an absent output is an incomplete hand-over and the test
    FAILS instead of dropping out of the run unnoticed. For use inside a test or
    setUpClass; requires_build_output is the decorator form."""
    message = _build_output_absent(paths, reason)
    if message is None:
        return
    if prebuilt_tree():
        raise AssertionError(f"prebuilt tree is missing a build output: {message}")
    raise unittest.SkipTest(message)


def requires_build_output(*paths: str, reason: str):
    """Decorate a test or test class that needs build outputs `paths`: skipped
    when they are absent, failed on a prebuilt tree (skip_unless_built). A
    subject a configuration leaves out uses requires_option or
    requires_package instead, which skip on any tree."""
    message = _build_output_absent(paths, reason)
    if message is None:
        return lambda target: target
    if not prebuilt_tree():
        return unittest.skip(message)
    failure = f"prebuilt tree is missing a build output: {message}"

    def fail(target):
        if isinstance(target, type):

            def set_up_class(cls):
                raise AssertionError(failure)

            target.setUpClass = classmethod(set_up_class)
            return target

        def failed(*_args, **_kwargs):
            raise AssertionError(failure)

        failed.__name__ = target.__name__
        failed.__doc__ = target.__doc__
        return failed

    return fail


# The demo apps sysinit starts on the desktop when they are installed
# (WASMOS_APP_CALCULATOR, WASMOS_APP_GFX_SMOKE), and what each prints once its
# windows are open: calculator's line, and gfx_smoke's last one.
DEMO_APPS_READY = {
    "apps/calculator.wap": b"[calculator] ready",
    "apps/gfx_smoke.wap": b"[test] libui demo ready",
}
DEMO_APPS = tuple(DEMO_APPS_READY)


def await_desktop_apps(session, timeout_s: int = 120) -> None:
    """Wait until the demo apps sysinit starts beside the shell have opened
    their windows, those of them the tree installs (DEMO_APPS_READY).

    The compositor focuses a window on its first frame. A demo window whose
    first frame lands after a window a test opened takes the keyboard focus
    from it, and keys the test types go to the demo app. A test that types
    into, or reads the focus of, a window it opens calls this before opening
    it. The ready lines precede the first frame, so a short settle follows.
    A missing line is not an error here: the test's own checks report the
    window it could not drive."""
    off = switched_off_packages()
    markers = [m for pkg, m in DEMO_APPS_READY.items() if pkg not in off]
    if not markers:
        return
    for marker in markers:
        session.expect_from(0, marker, timeout_s=timeout_s)
    session._pump(2.0)


def default_host_tool_path(name: str, build_dir: str = "out/default") -> str:
    """Path to a host tool built by the tree under test.

    Same defect as default_kernel_path fixed, one tool later: a hardcoded
    "<dir>/<tool>" makes a suite launched from a defconfig tree look for a
    binary that tree never built, and fail on a path rather than on behaviour.
    """
    return os.path.join(default_build_dir(build_dir), name)


def default_config(build_dir: str = "out/default") -> QemuConfig:
    tools = _read_build_tools(build_dir)
    arch = ARCHES[os.environ.get("WASMOS_ARCH", "x86_64")]
    ovmf_code = os.environ.get(
        "WASMOS_OVMF_CODE", tools.get(arch.firmware_code_tool, "")
    )
    ovmf_vars = os.environ.get(
        "WASMOS_OVMF_VARS", tools.get(arch.firmware_vars_tool, "")
    )
    esp_dir = os.environ.get("WASMOS_ESP", os.path.join(build_dir, "esp"))
    userfs_image = default_userfs_image(esp_dir)
    wfs_image = os.environ.get("WASMOS_WFS_IMAGE", os.path.join(build_dir, "wfs.img"))
    wfs_virtio_image = os.environ.get(
        "WASMOS_WFS_VIRTIO_IMAGE", os.path.join(build_dir, "wfs_virtio.img")
    )
    system_image = os.environ.get(
        "WASMOS_SYSTEM_IMAGE", os.path.join(default_build_dir(build_dir), "wasmos.img")
    )
    examples_image = default_examples_image(build_dir)
    # On by default: the monitor is what makes dump_stall_state possible, and a
    # stall that produces no diagnosis is the failure mode this is here to end.
    enable_monitor = os.environ.get("WASMOS_QEMU_MONITOR", "1") != "0"
    monitor_socket = os.environ.get("WASMOS_QEMU_MONITOR_SOCK", "")
    smp_count = int(os.environ.get("WASMOS_QEMU_SMP_COUNT", "1"))
    nic_model = os.environ.get("WASMOS_QEMU_NIC_MODEL", "virtio-net-pci")
    netdev = os.environ.get("WASMOS_QEMU_NETDEV", "user,id=net0")
    if not ovmf_code:
        raise RuntimeError(
            "OVMF_CODE not set (WASMOS_OVMF_CODE or buildgen-tools.json)"
        )
    return QemuConfig(
        ovmf_code=ovmf_code,
        ovmf_vars=ovmf_vars,
        arch=arch.name,
        qemu_binary=os.environ.get("WASMOS_QEMU", tools.get(arch.qemu_tool, "")),
        esp_dir=esp_dir,
        userfs_image=userfs_image,
        wfs_image=wfs_image,
        wfs_virtio_image=wfs_virtio_image,
        system_image=system_image,
        examples_image=examples_image,
        enable_monitor=enable_monitor,
        monitor_socket=monitor_socket,
        smp_count=smp_count,
        nic_model=nic_model,
        netdev=netdev,
    )


# A volume image's size from its tree, as scripts/system/BUILD.py volume_image
# computes it: the tree plus a tenth plus the headroom, at least the minimum.
SYSTEM_IMAGE_MIN_MIB = 32
SYSTEM_IMAGE_HEADROOM_MIB = 16


def system_volume_uuid(esp_dir: str) -> str:
    """The system volume's uuid as the ESP's kernel.cmdline names it
    (`system.volume=<uuid>`), the identity the initfs rule mounts at /wasmos."""
    with open(os.path.join(esp_dir, "kernel.cmdline"), "r", encoding="ascii") as f:
        for option in f.read().split():
            if option.startswith("system.volume="):
                return option[len("system.volume=") :]
    raise RuntimeError(f"{esp_dir}/kernel.cmdline names no system.volume")


def system_tree_dir(cfg: Optional["QemuConfig"] = None) -> str:
    """The staged system tree, out/<dir>/wasmos beside the system image: what
    /wasmos holds, under the same relative paths. A test that inspects a
    staged file on the host (a package's size, a key) reads it here; the ESP
    holds only the bootstrap set."""
    cfg = cfg or default_config()
    return os.path.join(os.path.dirname(os.path.abspath(cfg.system_image)), "wasmos")


# The uuid the build formats examples.img with (EXAMPLES_UUID,
# scripts/system/BUILD.py), which the /examples rule names.
EXAMPLES_VOLUME_UUID = "5741534d4f532d6578616d706c657331"


def examples_tree_dir(cfg: Optional["QemuConfig"] = None) -> str:
    """The staged examples tree, out/<dir>/examples beside the system image:
    what /examples holds, under the same relative paths (hello/, apps/,
    probes/, lib/). A test that inspects a staged probe or example library on
    the host reads it here; neither the ESP nor the system tree holds one."""
    cfg = cfg or default_config()
    return os.path.join(os.path.dirname(os.path.abspath(cfg.system_image)), "examples")


def prepare_system_image(
    cfg: "QemuConfig",
    into: str,
    prepare: Optional[Callable[[str], None]] = None,
) -> str:
    """A private system image for one session or test: copies the staged tree
    beside cfg.system_image (out/<dir>/wasmos) to `into`/wasmos, lets `prepare`
    rearrange the copy, and formats `into`/wasmos.img from it with the build's
    mkfs_wfs (WASMOS_MKFS_WFS, else beside the image) under the uuid the ESP's
    kernel.cmdline names, so the initfs rule mounts it at /wasmos. The image is
    sparse, as every image the build formats is (docs/BUILD_SYSTEM.md). Returns
    the image's path."""
    build_dir = os.path.dirname(os.path.abspath(cfg.system_image))
    return _prepare_volume_image(
        build_dir, "wasmos", system_volume_uuid(cfg.esp_dir), into, prepare
    )


def prepare_examples_image(
    cfg: "QemuConfig",
    into: str,
    prepare: Optional[Callable[[str], None]] = None,
) -> str:
    """A private examples image for one session: copies the staged examples
    tree (examples_tree_dir) to `into`/examples, lets `prepare` rearrange the
    copy, and formats `into`/examples.img from it under EXAMPLES_VOLUME_UUID,
    so the /examples rule mounts it. Returns the image's path."""
    build_dir = os.path.dirname(os.path.abspath(cfg.system_image))
    return _prepare_volume_image(
        build_dir, "examples", EXAMPLES_VOLUME_UUID, into, prepare
    )


def _prepare_volume_image(
    build_dir: str,
    name: str,
    uuid: str,
    into: str,
    prepare: Optional[Callable[[str], None]],
) -> str:
    """`into`/<name>.img formatted under `uuid` from a copy of the staged tree
    <build_dir>/<name>, which `prepare` may rearrange first; sized as
    scripts/system/BUILD.py volume_image sizes the build's image."""
    tree = os.path.join(into, name)
    shutil.copytree(os.path.join(build_dir, name), tree, symlinks=True)
    if prepare:
        prepare(tree)
    kib = 0
    for parent, _, files in os.walk(tree):
        for file in files:
            kib += (os.lstat(os.path.join(parent, file)).st_size + 1023) // 1024
    mib = max(
        SYSTEM_IMAGE_MIN_MIB, (kib + kib // 10) // 1024 + SYSTEM_IMAGE_HEADROOM_MIB
    )
    image = os.path.join(into, f"{name}.img")
    mkfs = os.environ.get("WASMOS_MKFS_WFS") or os.path.join(build_dir, "mkfs_wfs")
    subprocess.run(
        [
            mkfs,
            "--quiet",
            "--sparse",
            "--uuid",
            uuid,
            "--populate",
            tree,
            image,
            f"{mib}M",
        ],
        check=True,
    )
    return image


def guest_arch() -> str:
    """The architecture the suite boots: WASMOS_ARCH, which every run target
    sets, else x86_64."""
    return os.environ.get("WASMOS_ARCH", "x86_64")


def guest_qemu_binary() -> str:
    """The qemu-system binary for the guest architecture, resolved as a session
    resolves it when the config names none: WASMOS_QEMU, else
    qemu-system-<arch> from PATH. For probing the binary before a session
    exists, such as asking it for `-display help`."""
    return os.environ.get("WASMOS_QEMU") or f"qemu-system-{guest_arch()}"


# Where the harness's own disks sit on an architecture without IDE (aarch64),
# where all three are virtio-blk: the ESP, the /user image (cfg.userfs_image)
# and the WFS image (cfg.wfs_image, mounted at /wfs). Each slot is pinned,
# because a virtio-blk unit is derived from it -- (slot << 3) | function -- and
# an automatic slot moves with the devices a test adds. 0x4 is where the ESP
# landed before it was pinned; 0x1a and 0x1b are clear of the slots tests pin
# (5, 6, 7), of the games disk (8) and of the console and input devices at
# 0x1c..0x1e.
BOOT_VIRTIO_BLK_ADDR = "0x4.0"
USER_VIRTIO_BLK_ADDR = "0x1a.0"
WFS_VIRTIO_BLK_ADDR = "0x1b.0"
# The system volume (cfg.system_image, mounted at /wasmos), over virtio-blk on
# EVERY architecture (docs/architecture/42-system-volumes-and-search-paths.md,
# Decision 7): on x86_64 three of the four IDE units are taken. The run targets
# pin it to the same slot (WASMOS_VIRTIO_ADDR, scripts/system/BUILD.py).
SYSTEM_VIRTIO_BLK_ADDR = "0x19.0"
# The examples volume (cfg.examples_image, mounted at /examples), over virtio-blk
# on every architecture beside the system volume. The run targets pin it to the
# same slot (EXAMPLES_VIRTIO_ADDR, scripts/system/BUILD.py).
EXAMPLES_VIRTIO_BLK_ADDR = "0x18.0"


@dataclass(frozen=True)
class StorageLayout:
    """Block ids of the harness's disks on one architecture, as the guest
    publishes them. Tests name disks through this rather than by literal, so
    the same assertions hold on x86_64 (ATA) and aarch64 (virtio-blk)."""

    # The driver that publishes all three, as `blkinfo` prints it (driver=).
    driver: str
    # The ESP: a `fat:` drive, which QEMU presents with a classic MBR and one
    # FAT partition (<boot_disk>p1).
    boot_disk: str
    boot_unit: int
    # The /user image: GPT, one FAT partition labelled for the /user rule.
    user_disk: str
    user_unit: int
    # The WFS image: a filesystem on the whole disk, no partition table.
    wfs_disk: str
    wfs_unit: int


def storage_layout() -> StorageLayout:
    """The harness's disks on the guest architecture."""
    if ARCHES[guest_arch()].qemu_ide:
        return StorageLayout(
            driver="ata",
            boot_disk="block:ata:0",
            boot_unit=0,
            user_disk="block:ata:1",
            user_unit=1,
            wfs_disk="block:ata:2",
            wfs_unit=2,
        )

    def unit(addr: str) -> int:
        return int(addr.split(".")[0], 16) << 3

    boot, user, wfs = (
        unit(BOOT_VIRTIO_BLK_ADDR),
        unit(USER_VIRTIO_BLK_ADDR),
        unit(WFS_VIRTIO_BLK_ADDR),
    )
    return StorageLayout(
        driver="virtio-blk",
        boot_disk=f"block:virtio-blk:{boot}",
        boot_unit=boot,
        user_disk=f"block:virtio-blk:{user}",
        user_unit=user,
        wfs_disk=f"block:virtio-blk:{wfs}",
        wfs_unit=wfs,
    )


def wfs_block_id() -> str:
    """Block id of the disk holding the build's WFS image (/wfs)."""
    return storage_layout().wfs_disk


def requires_arch(*arches: str, reason: str):
    """Skip a test or test class unless the guest is one of `arches`.

    For a test whose subject an architecture does not have -- x86_64's ATA
    disks, PS/2 controller or second COM port, or something aarch64 does not
    have yet -- rather than one that fails there. `reason` names what is
    missing and, for a gap that is planned work, where it is tracked
    (an issue labelled `arch:aarch64`); it is printed with the skip, so a battery's
    output says what it did not cover on that architecture.
    """
    arch = guest_arch()
    return unittest.skipUnless(arch in arches, f"not on {arch}: {reason}")


def _host_arch() -> str:
    machine = platform.machine().lower()
    return {"amd64": "x86_64", "arm64": "aarch64"}.get(machine, machine)


def default_accel(guest_arch: str) -> str:
    """The accelerator a session uses when WASMOS_QEMU_ACCEL does not name one:
    KVM when the host exposes a usable /dev/kvm (Linux CI runners), HVF for an
    aarch64 guest on an Apple Silicon host, TCG otherwise -- and TCG whenever
    the guest is not the host's own architecture, which no hardware accelerator
    can run. An x86_64 guest is not given HVF: wasmos is validated on x86_64
    under TCG only."""
    if guest_arch != _host_arch():
        return "tcg"
    if os.access("/dev/kvm", os.R_OK | os.W_OK):
        return "kvm"
    if platform.system() == "Darwin" and guest_arch == "aarch64":
        return "hvf"
    return "tcg"


def qemu_machine_args(
    machine: tuple, gic_version: str, msi_controller: str = ""
) -> list:
    """The ARCHES machine arguments, with QEMU virt's gic-version=N replaced by
    gic_version when one is given (QemuConfig.gic_version), and msi=X appended
    to the machine when msi_controller is (QemuConfig.msi_controller)."""
    args = list(machine)
    if gic_version:
        args = [
            re.sub(r"gic-version=\w+", f"gic-version={gic_version}", a) for a in args
        ]
    if msi_controller:
        args = [f"{a},msi={msi_controller}" if "gic-version=" in a else a for a in args]
    return args


_virt_msi_probe_cache: dict = {}


def qemu_virt_takes_msi(qemu_binary: str) -> bool:
    """Whether `qemu_binary`'s virt machine has the msi= property
    (QemuConfig.msi_controller). QEMU 8.2's and 10.0's do not: they build an
    ITS on a GICv3 and a GICv2m frame on a GICv2, with no way to ask for the
    other.
    Asked of the binary's virt,help and cached per binary for the process."""
    if qemu_binary in _virt_msi_probe_cache:
        return _virt_msi_probe_cache[qemu_binary]
    found = False
    try:
        proc = subprocess.run(
            [qemu_binary, "-M", "virt,help"],
            capture_output=True,
            text=True,
            timeout=30,
        )
        found = any(ln.strip().startswith("msi=") for ln in proc.stdout.splitlines())
    except (OSError, subprocess.SubprocessError):
        found = False
    _virt_msi_probe_cache[qemu_binary] = found
    return found


# QEMU virt's second PL011 (base, INTID), the diagnosis doorbell's UART on
# aarch64: mapped when a second -serial is given, in QEMU 10.0 and 11.2.
DIAG_DOORBELL_MMIO = 0x09040000
DIAG_DOORBELL_INTID = 40
# What `info mtree` shows for the second UART where virt maps one.
_DIAG_DOORBELL_REGION = re.compile(
    rf"\b{DIAG_DOORBELL_MMIO:016x}-{DIAG_DOORBELL_MMIO + 0xFFF:016x}\b.*\bpl011\b"
)
_doorbell_probe_cache: dict = {}


def qemu_maps_diag_doorbell(qemu_binary: str) -> bool:
    """Whether `qemu_binary`'s virt machine maps a second PL011 at
    DIAG_DOORBELL_MMIO when given a second -serial. QEMU 8.2's does not (only
    newer virt machines have the second UART), and the kernel then finds no
    PL011 there and boots without a doorbell. Asked of the binary itself --
    its memory tree with two serial ports, the machine stopped before it runs
    -- and cached per binary for the process."""
    if qemu_binary in _doorbell_probe_cache:
        return _doorbell_probe_cache[qemu_binary]
    found = False
    try:
        proc = subprocess.run(
            [
                qemu_binary,
                "-M",
                "virt",
                "-S",
                "-display",
                "none",
                "-nodefaults",
                "-serial",
                "null",
                "-serial",
                "null",
                "-monitor",
                "stdio",
            ],
            input="info mtree\nquit\n",
            capture_output=True,
            text=True,
            timeout=30,
        )
        found = any(_DIAG_DOORBELL_REGION.search(ln) for ln in proc.stdout.splitlines())
    except (OSError, subprocess.SubprocessError):
        found = False
    _doorbell_probe_cache[qemu_binary] = found
    return found


class GuestDiagnosisUnavailable(RuntimeError):
    """The session has no way to ask the guest for a diagnosis: an aarch64
    guest without the doorbell (QEMU virt has no NMI to fall back on)."""


def build_qemu_cmd(cfg: QemuConfig) -> list:
    arch = ARCHES[cfg.arch]
    accel = os.environ.get("WASMOS_QEMU_ACCEL", "").strip() or default_accel(cfg.arch)
    # A hardware accelerator runs the host CPU model; "max" under TCG enables
    # every feature the emulator implements. A named model is TCG's alone.
    if cfg.cpu_model:
        accel = "tcg"
        cpu = cfg.cpu_model
    else:
        cpu = "host" if accel in ("kvm", "hvf") and arch.name == "aarch64" else "max"
    if cfg.cpu_props:
        cpu += "," + cfg.cpu_props
    cmd = [
        cfg.qemu_binary or f"qemu-system-{arch.name}",
        *qemu_machine_args(arch.qemu_machine, cfg.gic_version, cfg.msi_controller),
        *(arch.qemu_display if cfg.display_devices is None else cfg.display_devices),
        *arch.qemu_input,
        "-m",
        cfg.memory,
        "-cpu",
        cpu,
    ]
    if accel and accel != "tcg":
        cmd += ["-accel", accel]
    if cfg.smp_count > 1:
        cmd += ["-smp", str(cfg.smp_count)]
    cmd += ["-serial", "mon:stdio"]
    if cfg.syslog_path and cfg.klog_port == "com2":
        cmd += ["-serial", f"file:{cfg.syslog_path}"]
    elif cfg.syslog_path:
        # Slot 0x1e keeps the other devices where they are: a virtio-blk
        # disk's identity is derived from its slot (block:virtio-blk:40).
        bus = ",".join(
            ("virtio-serial-pci,id=klogbus,addr=0x1e", *cfg.vserial_bus_props)
        )
        cmd += [
            "-device",
            bus,
            "-chardev",
            f"file,id=klog,path={cfg.syslog_path}",
            "-device",
            "virtconsole,bus=klogbus.0,chardev=klog,id=klogcon",
        ]
        for index, name in enumerate(cfg.vserial_ports):
            path = vserial_socket_path(cfg.vserial_socket_dir, index)
            cmd += [
                "-chardev",
                f"socket,id=vsport{index},path={path},server=on,wait=off",
                "-device",
                f"virtserialport,bus=klogbus.0,chardev=vsport{index},name={name},"
                f"id={vserial_device_id(index)}",
            ]
    if cfg.diag_doorbell_socket:
        # The second -serial, which virt maps at DIAG_DOORBELL_MMIO.
        cmd += [
            "-chardev",
            f"socket,id=diagbell,path={cfg.diag_doorbell_socket},server=on,wait=off",
            "-serial",
            "chardev:diagbell",
        ]
    cmd += [
        "-drive",
        f"if=pflash,format=raw,readonly=on,file={cfg.ovmf_code}",
    ]
    if cfg.nographic:
        cmd += ["-nographic"]
    else:
        if cfg.display:
            cmd += ["-display", cfg.display]
    if cfg.ovmf_vars:
        cmd += ["-drive", f"if=pflash,format=raw,file={cfg.ovmf_vars}"]
    # The ESP is read-only (docs/architecture/42-system-volumes-and-search-
    # paths.md, Decision 1): QEMU's vvfat without `rw:`, under a snapshot=on
    # overlay because an IDE disk refuses a read-only node. vvfat never sees a
    # guest write, which it cannot carry (#676); /boot mounts read-only
    # (ENV{RO}), and a firmware write lands in the overlay, discarded when
    # QEMU exits. The run targets attach it the same way (esp_drive,
    # scripts/system/BUILD.py).
    if arch.qemu_ide:
        cmd += ["-drive", f"format=raw,snapshot=on,file=fat:{cfg.esp_dir}"]
    else:
        # Pinned like every other disk: a virtio-blk unit is derived from its
        # slot, and an automatic slot moves with the devices a test adds.
        cmd += [
            "-drive",
            f"if=none,id=espdisk,format=raw,snapshot=on,file=fat:{cfg.esp_dir}",
            "-device",
            f"virtio-blk-pci,drive=espdisk,id=espdiskdev,addr={BOOT_VIRTIO_BLK_ADDR}",
        ]
    if cfg.userfs_image:
        # A raw GPT image, not a `fat:` directory: the /user volume is a real
        # partition with a label, which is what its mount rule matches on.
        #
        # Overlaid for the same reason the WFS drive is: it is a build artifact
        # the suites read as a fixed input, and a guest write would otherwise
        # land in the file permanently -- nothing regenerates an image the guest
        # has made newer than its inputs. A test that needs a write to /user to
        # survive clears cfg.userfs_snapshot and supplies its own copy.
        snapshot = "snapshot=on," if cfg.userfs_snapshot else ""
        if arch.qemu_ide:
            cmd += ["-drive", f"format=raw,{snapshot}file={cfg.userfs_image}"]
        else:
            cmd += [
                "-drive",
                f"if=none,id=userdisk,format=raw,{snapshot}file={cfg.userfs_image}",
                "-device",
                f"virtio-blk-pci,drive=userdisk,id=userdiskdev,addr={USER_VIRTIO_BLK_ADDR}",
            ]
    if cfg.wfs_image and os.path.exists(cfg.wfs_image) and arch.qemu_ide:
        # if=ide,index=2 explicitly: index 2 is the secondary channel's master,
        # which is the unit the device-manager rule for WFS matches. Relying on
        # the implicit assignment leaves which channel it lands on up to QEMU.
        #
        # media=disk is load-bearing. Left out, QEMU makes the secondary master a
        # CD-ROM, and the guest's IDENTIFY aborts with the ATAPI signature
        # (status DRDY|ERR, error ABRT, LBA1/2 = 0x14/0xEB) — which reads exactly
        # like an absent drive unless you look at the signature.
        #
        # snapshot=on is equally load-bearing now that the guest WRITES to this
        # volume: without it a run's writes land in the image file and stay
        # there, so the read fixtures stop holding the bytes they assert and the
        # suite passes once and fails afterwards. Each boot therefore gets a
        # throwaway overlay and starts from the pristine mkfs image.
        #
        # cfg.wfs_snapshot turns it off for the one kind of test that cannot use
        # an overlay, because what it asserts is that a write reached the media.
        # Such a test owns a scratch copy of the image; it must never point
        # wfs_image at the shared build/wfs.img, which nothing regenerates once
        # a guest has made it newer than its inputs.
        snapshot = "snapshot=on," if cfg.wfs_snapshot else ""
        cmd += [
            "-drive",
            f"if=ide,index=2,media=disk,format=raw,{snapshot}file={cfg.wfs_image}",
        ]
    elif cfg.wfs_image and os.path.exists(cfg.wfs_image):
        # No IDE (aarch64): the same image over virtio-blk. The /wfs rule matches
        # the volume's uuid, not its transport, so it mounts there unchanged.
        # The slot is pinned, as every test disk's is: a virtio-blk unit is
        # derived from it (storage_layout), and an automatic slot would move
        # with the devices before it. The snapshot rule is the IDE drive's, for
        # the same reason.
        snapshot = "snapshot=on," if cfg.wfs_snapshot else ""
        cmd += [
            "-drive",
            f"if=none,id=wfsdisk,format=raw,{snapshot}file={cfg.wfs_image}",
            "-device",
            f"virtio-blk-pci,drive=wfsdisk,id=wfsdiskdev,addr={WFS_VIRTIO_BLK_ADDR}",
        ]
    if cfg.system_image and os.path.exists(cfg.system_image):
        # Pinned like every other disk, and snapshot=on like the WFS drive: a
        # guest write never reaches the shared build image. cfg.system_snapshot
        # turns it off for a test that supplies its own image.
        snapshot = "snapshot=on," if cfg.system_snapshot else ""
        cmd += [
            "-drive",
            f"if=none,id=systemdisk,format=raw,{snapshot}file={cfg.system_image}",
            "-device",
            f"virtio-blk-pci,drive=systemdisk,id=systemdiskdev,addr={SYSTEM_VIRTIO_BLK_ADDR}",
        ]
    if cfg.examples_image and os.path.exists(cfg.examples_image):
        # Pinned and under a snapshot=on overlay, as the system disk is.
        cmd += [
            "-drive",
            f"if=none,id=examplesdisk,format=raw,snapshot=on,file={cfg.examples_image}",
            "-device",
            f"virtio-blk-pci,drive=examplesdisk,id=examplesdiskdev,addr={EXAMPLES_VIRTIO_BLK_ADDR}",
        ]
    if cfg.nic_model and cfg.nic_model != "none":
        # Give the NIC a stable device id so the monitor can target it with
        # `set_link nic0 on|off` (QemuSession.set_link) to exercise link events.
        # The netdev backend defaults to user-mode SLIRP but can be overridden
        # (e.g. vmnet-bridged) via WASMOS_QEMU_NETDEV; it must keep id=net0.
        rom = "" if arch.qemu_nic_option_rom else ",romfile="
        cmd += [
            "-netdev",
            cfg.netdev,
            "-device",
            f"{cfg.nic_model},netdev=net0,id=nic0{rom}",
        ]
    cmd += ["-device", cfg.rng_device]
    cmd += list(cfg.extra_args)
    if cfg.monitor_socket:
        cmd += ["-qmp", f"unix:{cfg.monitor_socket},server,wait=off"]
    return cmd


# Maps ASCII characters to (qcode_name, needs_shift) for QMP input-send-event.
# qcode names follow QEMU's QKeyCode enum (qapi/ui.json).
_QCODE_MAP: dict = {
    " ": ("spc", False),
    "!": ("1", True),
    '"': ("apostrophe", True),
    "#": ("3", True),
    "$": ("4", True),
    "%": ("5", True),
    "&": ("7", True),
    "'": ("apostrophe", False),
    "(": ("9", True),
    ")": ("0", True),
    "*": ("8", True),
    "+": ("equal", True),
    ",": ("comma", False),
    "-": ("minus", False),
    ".": ("dot", False),
    "/": ("slash", False),
    ":": ("semicolon", True),
    ";": ("semicolon", False),
    "<": ("comma", True),
    "=": ("equal", False),
    ">": ("dot", True),
    "?": ("slash", True),
    "@": ("2", True),
    "[": ("bracket_left", False),
    "\\": ("backslash", False),
    "]": ("bracket_right", False),
    "^": ("6", True),
    "_": ("minus", True),
    "`": ("grave_accent", False),
    "{": ("bracket_left", True),
    "|": ("backslash", True),
    "}": ("bracket_right", True),
    "~": ("grave_accent", True),
    "\n": ("ret", False),
    "\t": ("tab", False),
    "\x08": ("backspace", False),
    "\x1b": ("esc", False),
    **{d: (d, False) for d in "0123456789"},
    **{c: (c, False) for c in "abcdefghijklmnopqrstuvwxyz"},
    **{c: (c.lower(), True) for c in "ABCDEFGHIJKLMNOPQRSTUVWXYZ"},
}


def _ppm_to_png(ppm_path: str, png_path: str) -> None:
    """Convert a P6 PPM file to PNG.

    Tries Pillow (PIL) first for better compression; falls back to a
    pure-Python implementation using only stdlib struct + zlib.
    """
    try:
        from PIL import Image as _Image

        _Image.open(ppm_path).save(png_path)
        return
    except ImportError:
        pass

    with open(ppm_path, "rb") as fh:
        # Read the three required header tokens, skipping comment lines.
        tokens: list = []
        while len(tokens) < 3:
            line = fh.readline().strip()
            if line and not line.startswith(b"#"):
                tokens.append(line)
        if tokens[0] != b"P6":
            raise ValueError(f"not a P6 PPM file: {ppm_path!r}")
        w, h = map(int, tokens[1].split())
        maxval = int(tokens[2])
        raw = fh.read()

    if maxval != 255:
        raise ValueError(f"unsupported PPM maxval {maxval}: only 255 is handled")

    def _chunk(tag: bytes, data: bytes) -> bytes:
        body = tag + data
        return (
            struct.pack(">I", len(data))
            + body
            + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)
        )

    stride = w * 3
    # Prepend filter-type byte 0 (None) to each scanline, then zlib-compress.
    filtered = b"".join(b"\x00" + raw[y * stride : (y + 1) * stride] for y in range(h))

    with open(png_path, "wb") as fh:
        fh.write(b"\x89PNG\r\n\x1a\n")
        fh.write(_chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)))
        fh.write(_chunk(b"IDAT", zlib.compress(filtered, 6)))
        fh.write(_chunk(b"IEND", b""))


class QemuMonitor:
    """QMP client for QEMU monitor control (keyboard, mouse, status queries).

    Uses QEMU Machine Protocol (QMP) over a Unix-domain socket.  The preferred
    way to obtain an instance is via QemuSession.monitor after starting a
    session with QemuConfig.enable_monitor=True.

    Keyboard injection uses QMP qcode names (e.g. 'a', 'ret', 'ctrl', 'esc').
    Mouse injection supports both relative and absolute movement plus buttons.
    Any HMP command not covered by the typed methods is reachable via hmp().
    """

    def __init__(self, socket_path: str, timeout_s: float = 5.0) -> None:
        self.socket_path = socket_path
        self.timeout_s = timeout_s
        self._sock: Optional[socket.socket] = None
        self._buf = b""
        # Async events ({"event": ...}) read while waiting for command replies,
        # oldest first. poll_events() reads the ones QEMU has sent since.
        self.events: list = []

    # --- Connection lifecycle ---

    def connect(self, timeout_s: float = 10.0) -> None:
        """Connect to the QMP socket and negotiate capabilities.

        Retries with short delays until the socket is ready or the deadline
        is reached.  QEMU typically makes the socket available within a few
        hundred milliseconds of launch.
        """
        deadline = time.time() + timeout_s
        last_exc: Optional[Exception] = None
        while time.time() < deadline:
            try:
                sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                sock.settimeout(self.timeout_s)
                sock.connect(self.socket_path)
                self._sock = sock
                self._buf = b""
                self._read_object()  # discard QMP greeting {"QMP": ...}
                self._send_object({"execute": "qmp_capabilities"})
                self._read_object()  # discard {"return": {}}
                return
            except (ConnectionRefusedError, FileNotFoundError, OSError) as exc:
                last_exc = exc
                if self._sock:
                    try:
                        self._sock.close()
                    except Exception:
                        pass
                    self._sock = None
                time.sleep(0.1)
        raise RuntimeError(
            f"QemuMonitor: cannot connect to {self.socket_path!r}: {last_exc}"
        )

    def close(self) -> None:
        if self._sock:
            try:
                self._sock.close()
            except Exception:
                pass
            self._sock = None

    def __enter__(self) -> "QemuMonitor":
        return self

    def __exit__(self, *_args) -> None:
        self.close()

    # --- QMP wire protocol ---

    def _send_object(self, obj: dict) -> None:
        if not self._sock:
            raise RuntimeError("QemuMonitor: not connected")
        self._sock.sendall((json.dumps(obj) + "\n").encode("utf-8"))

    def _read_object(self) -> dict:
        """Read the next newline-delimited JSON object from the QMP stream."""
        while True:
            idx = self._buf.find(b"\n")
            if idx >= 0:
                line = self._buf[:idx].strip()
                self._buf = self._buf[idx + 1 :]
                if line:
                    return json.loads(line.decode("utf-8"))
                continue
            if not self._sock:
                raise RuntimeError("QemuMonitor: connection closed")
            chunk = self._sock.recv(4096)
            if not chunk:
                raise RuntimeError("QemuMonitor: server closed connection")
            self._buf += chunk

    def execute(self, cmd: str, arguments: Optional[dict] = None, **kwargs) -> dict:
        """Execute a QMP command and return the response dict.

        arguments: optional dict for QMP argument names that contain hyphens
                   and cannot be expressed as Python keyword arguments.
        kwargs: additional arguments merged into the arguments dict.

        Async event objects ({"event": ...}) read while waiting for the reply
        are appended to self.events.  Raises RuntimeError on QMP errors.
        """
        msg: dict = {"execute": cmd}
        args: dict = {}
        if arguments:
            args.update(arguments)
        if kwargs:
            args.update(kwargs)
        if args:
            msg["arguments"] = args
        self._send_object(msg)
        while True:
            resp = self._read_object()
            if "return" in resp:
                return resp
            if "error" in resp:
                desc = resp["error"].get("desc", str(resp["error"]))
                raise RuntimeError(f"QMP error for {cmd!r}: {desc}")
            if "event" in resp:
                self.events.append(resp)

    def poll_events(self) -> list:
        """Every async event QEMU has sent so far (self.events), after a
        round trip that reads the ones not yet read."""
        self.execute("query-status")
        return self.events

    def hmp(self, cmd: str) -> str:
        """Execute an HMP command via the QMP human-monitor-command passthrough.

        Returns the text output produced by the HMP command (may be empty).
        Use this for monitor commands not exposed by the typed API, e.g.:
            session.monitor.hmp("info pci")
            session.monitor.hmp("sendkey ctrl-alt-delete")
        """
        self._send_object(
            {
                "execute": "human-monitor-command",
                "arguments": {"command-line": cmd},
            }
        )
        while True:
            resp = self._read_object()
            if "return" in resp:
                return resp["return"]
            if "error" in resp:
                desc = resp["error"].get("desc", str(resp["error"]))
                raise RuntimeError(f"QemuMonitor hmp error: {desc}")
            if "event" in resp:
                self.events.append(resp)

    # --- Keyboard ---

    def key_down(self, key: str) -> None:
        """Send a key-press event (key stays held until key_up).

        key must be a QMP qcode name, e.g. 'a', 'ret', 'ctrl', 'shift', 'esc',
        'f1', 'left', 'up', 'home', 'pgup', 'tab', 'backspace', 'spc'.
        """
        self.execute(
            "input-send-event",
            events=[
                {
                    "type": "key",
                    "data": {"down": True, "key": {"type": "qcode", "data": key}},
                }
            ],
        )

    def key_up(self, key: str) -> None:
        """Send a key-release event."""
        self.execute(
            "input-send-event",
            events=[
                {
                    "type": "key",
                    "data": {"down": False, "key": {"type": "qcode", "data": key}},
                }
            ],
        )

    def key_press(self, key: str) -> None:
        """Send a key-down then key-up for a single key."""
        self.key_down(key)
        self.key_up(key)

    def send_key(self, *keys: str, hold_ms: int = 100) -> None:
        """Hold a key chord for hold_ms milliseconds then release all keys.

        Keys are pressed in order and released in reverse order, matching
        how a user would type a chord.  Example:
            session.monitor.send_key('ctrl', 'alt', 'delete')
        """
        for k in keys:
            self.key_down(k)
        time.sleep(hold_ms / 1000.0)
        for k in reversed(keys):
            self.key_up(k)

    def type_text(self, text: str, delay_s: float = 0.0) -> None:
        """Inject ASCII text as keyboard events using the built-in qcode map.

        Unsupported characters (non-ASCII or unmapped) are silently skipped.
        delay_s: optional pause between each keystroke (default 0).
        """
        for ch in text:
            entry = _QCODE_MAP.get(ch)
            if entry is None:
                continue
            qcode, needs_shift = entry
            if needs_shift:
                self.key_down("shift")
            self.key_press(qcode)
            if needs_shift:
                self.key_up("shift")
            if delay_s > 0.0:
                time.sleep(delay_s)

    # --- Mouse ---

    def mouse_move_rel(self, dx: int, dy: int) -> None:
        """Move the mouse pointer by (dx, dy) pixels relative to its current position."""
        events = []
        if dx:
            events.append({"type": "rel", "data": {"axis": "x", "value": dx}})
        if dy:
            events.append({"type": "rel", "data": {"axis": "y", "value": dy}})
        if events:
            self.execute("input-send-event", events=events)

    def mouse_move_abs(
        self, x: int, y: int, screen_w: int = 1024, screen_h: int = 768
    ) -> None:
        """Move the mouse pointer to an absolute screen position.

        x and y are pixel coordinates within a screen_w × screen_h display.
        They are converted to QEMU's internal 0–0x7FFF range.
        """
        ax = int(x * 0x7FFF / max(screen_w - 1, 1))
        ay = int(y * 0x7FFF / max(screen_h - 1, 1))
        self.execute(
            "input-send-event",
            events=[
                {
                    "type": "abs",
                    "data": {"axis": "x", "value": max(0, min(0x7FFF, ax))},
                },
                {
                    "type": "abs",
                    "data": {"axis": "y", "value": max(0, min(0x7FFF, ay))},
                },
            ],
        )

    def mouse_button_down(self, button: str = "left") -> None:
        """Press a mouse button without releasing it.

        button: 'left', 'middle', 'right', 'wheel-up', or 'wheel-down'.
        """
        self.execute(
            "input-send-event",
            events=[{"type": "btn", "data": {"down": True, "button": button}}],
        )

    def mouse_button_up(self, button: str = "left") -> None:
        """Release a mouse button."""
        self.execute(
            "input-send-event",
            events=[{"type": "btn", "data": {"down": False, "button": button}}],
        )

    def click(self, button: str = "left") -> None:
        """Click a mouse button (press then release)."""
        self.mouse_button_down(button)
        self.mouse_button_up(button)

    def double_click(self, button: str = "left", delay_s: float = 0.05) -> None:
        """Double-click a mouse button with an inter-click pause."""
        self.click(button)
        time.sleep(delay_s)
        self.click(button)

    def scroll(self, clicks: int) -> None:
        """Scroll the mouse wheel.  Positive clicks scroll down, negative up."""
        button = "wheel-down" if clicks > 0 else "wheel-up"
        for _ in range(abs(clicks)):
            self.click(button)

    # --- Status queries ---

    def query_status(self) -> dict:
        """Return the QEMU VM running status dict (e.g. {'running': True, ...})."""
        return self.execute("query-status").get("return", {})

    def query_mice(self) -> list:
        """Return the list of input mouse devices known to QEMU."""
        return self.execute("query-mice").get("return", [])

    # --- Screenshots ---

    def screendump(self, path: Optional[str] = None, fmt: str = "png") -> str:
        """Capture a screenshot of the QEMU graphical display.

        path: destination file path. If None, a temp file is created under /tmp.
        fmt:  'png' (default) or 'ppm'.  PNG is converted from QEMU's native
              PPM output using _ppm_to_png(), which tries Pillow first and
              falls back to a pure-Python stdlib implementation.

        Returns the path of the saved image file.

        Note: screendump captures the VGA display.  In -nographic mode the
        display is disabled and the dump will be blank or return an HMP error.
        """
        if fmt not in ("png", "ppm"):
            raise ValueError(f"unsupported fmt {fmt!r}: choose 'png' or 'ppm'")

        if path is None:
            fd, path = tempfile.mkstemp(
                suffix=f".{fmt}", prefix="wasmos-screen-", dir="/tmp"
            )
            os.close(fd)

        if fmt == "ppm":
            self.hmp(f"screendump {path}")
            return path

        # Dump native PPM to a temp file, convert to PNG, clean up the PPM.
        fd, ppm_path = tempfile.mkstemp(
            suffix=".ppm", prefix="wasmos-screen-", dir="/tmp"
        )
        os.close(fd)
        try:
            self.hmp(f"screendump {ppm_path}")
            _ppm_to_png(ppm_path, path)
        finally:
            try:
                os.unlink(ppm_path)
            except OSError:
                pass
        return path


class QemuSession:
    def __init__(
        self,
        cfg: QemuConfig,
        timeout_s: int = 120,
        echo: bool = True,
        force_stop_on_timeout: bool = True,
        panic_is_fatal: bool = True,
    ):
        self.cfg = cfg
        self.timeout_s = timeout_s
        self.echo = echo
        self.force_stop_on_timeout = force_stop_on_timeout
        # A guest panic ends the session by default. Only a test that induces
        # one deliberately turns this off; every other test asserting against a
        # panicked guest is asserting against a dead machine.
        self.panic_is_fatal = panic_is_fatal
        self.proc: Optional[subprocess.Popen] = None
        self._stall_dumps = 0
        # Dumps whose first monitor command QEMU answered. Only these can have
        # provoked anything: a dump that found the monitor already closed found
        # QEMU already gone. See boot_diagnosis.
        self._stall_dumps_sampled = 0
        self._syslog_reports = 0
        # COM2 capture file, set by start(); see QemuConfig.syslog_path.
        self.syslog_path = cfg.syslog_path
        # Guest-reset detection. The scan starts only once a prompt has been
        # seen: the banner is also printed by the FIRST boot, where it means
        # nothing.
        self._restarted = False
        self._panicked = False
        self._saw_prompt = False
        self._restart_scan = 0
        self.selector: Optional[selectors.BaseSelector] = None
        self.buf = b""
        self._esp_runtime_dir: Optional[str] = None
        self._system_runtime_dir: Optional[str] = None
        self._examples_runtime_dir: Optional[str] = None
        self._examples_attached = False
        self.monitor: Optional[QemuMonitor] = None
        self._monitor_tmp_dir: Optional[str] = None
        # The diagnosis doorbell's socket directory and connection (aarch64;
        # QemuConfig.diag_doorbell), the connection opened by the first ring.
        self._doorbell_tmp_dir: Optional[str] = None
        self._vserial_tmp_dir: Optional[str] = None
        self._vserial_socket_dir = ""
        self._doorbell_socket_path = ""
        self._doorbell: Optional[socket.socket] = None
        # Why an aarch64 session has no doorbell, for the stall dump and tests.
        self.diag_doorbell_absent = ""
        # Cleared until the first CLI prompt has been waited out; see _cli_ready.
        self._cli_settled = False

    def _cleanup_system_runtime_dir(self) -> None:
        if self._system_runtime_dir:
            shutil.rmtree(self._system_runtime_dir, ignore_errors=True)
            self._system_runtime_dir = None
        if self._examples_runtime_dir:
            shutil.rmtree(self._examples_runtime_dir, ignore_errors=True)
            self._examples_runtime_dir = None

    def _cleanup_esp_runtime_dir(self) -> None:
        if not self._esp_runtime_dir:
            return
        shutil.rmtree(self._esp_runtime_dir, ignore_errors=True)
        self._esp_runtime_dir = None

    def _cleanup_vserial_tmp_dir(self) -> None:
        if not self._vserial_tmp_dir:
            return
        shutil.rmtree(self._vserial_tmp_dir, ignore_errors=True)
        self._vserial_tmp_dir = None

    def vserial_socket(self, name: str) -> str:
        """The host socket of the named port `name` (QemuConfig.vserial_ports)
        of the running session."""
        if name not in self.cfg.vserial_ports or not self._vserial_socket_dir:
            raise KeyError(f"no virtio-serial port named {name!r} in this session")
        return vserial_socket_path(
            self._vserial_socket_dir, self.cfg.vserial_ports.index(name)
        )

    def vserial_device_id(self, name: str) -> str:
        """The QEMU device id of the named port `name`."""
        if name not in self.cfg.vserial_ports:
            raise KeyError(f"no virtio-serial port named {name!r} in this session")
        return vserial_device_id(self.cfg.vserial_ports.index(name))

    def vserial_unplug(self, name: str) -> None:
        """Unplugs the named port `name`: the device announces DEVICE_REMOVE.
        Its host socket stays, without a port behind it."""
        if not self.monitor:
            raise RuntimeError("vserial_unplug needs the QMP monitor")
        self.monitor.execute("device_del", id=self.vserial_device_id(name))

    def vserial_replug(self, name: str) -> None:
        """Plugs the named port `name` back in after vserial_unplug, on the
        same host socket: the device announces DEVICE_ADD, at the lowest free
        port number. QEMU tells the new port nothing of a host connection made
        before it, so a test reconnects to the socket afterwards."""
        if not self.monitor:
            raise RuntimeError("vserial_replug needs the QMP monitor")
        index = self.cfg.vserial_ports.index(name)
        self.monitor.execute(
            "device_add",
            driver="virtserialport",
            bus="klogbus.0",
            chardev=f"vsport{index}",
            name=name,
            id=vserial_device_id(index),
        )

    def _cleanup_doorbell_tmp_dir(self) -> None:
        if not self._doorbell_tmp_dir:
            return
        shutil.rmtree(self._doorbell_tmp_dir, ignore_errors=True)
        self._doorbell_tmp_dir = None

    @staticmethod
    def _diag_doorbell_absent_reason(cfg: QemuConfig) -> str:
        """Why an aarch64 session gets no diagnosis doorbell, or "" when it gets
        one (QemuConfig.diag_doorbell)."""
        if not cfg.diag_doorbell:
            return "QemuConfig.diag_doorbell is off"
        if os.environ.get("WASMOS_QEMU_DIAG_DOORBELL", "1") == "0":
            return "WASMOS_QEMU_DIAG_DOORBELL=0"
        if cfg.klog_port == "com2":
            return "the kernel log takes the second UART"
        qemu = cfg.qemu_binary or "qemu-system-aarch64"
        if not qemu_maps_diag_doorbell(qemu):
            return f"{qemu}'s virt machine maps no second PL011 at 0x{DIAG_DOORBELL_MMIO:x}"
        return ""

    def has_diag_doorbell(self) -> bool:
        """Whether this session's guest has the diagnosis doorbell (aarch64,
        QemuConfig.diag_doorbell)."""
        return bool(self._doorbell_socket_path)

    def ring_diag_doorbell(self) -> None:
        """Ask the guest for a diagnosis dump through its doorbell UART: one
        byte written to the second -serial, whose receive interrupt the kernel
        answers with the `[diag]` per-CPU block and thread table. The connection
        stays open for the session: QEMU's socket chardev takes one client."""
        if not self._doorbell_socket_path:
            raise RuntimeError("this session has no diagnosis doorbell")
        if self._doorbell is None:
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            sock.settimeout(5.0)
            sock.connect(self._doorbell_socket_path)
            self._doorbell = sock
        self._doorbell.sendall(b"!")

    def request_guest_diagnosis(self) -> None:
        """Ask the guest for a diagnosis dump the way its architecture allows:
        the doorbell on aarch64, the monitor NMI on x86_64 (which reaches CPU 0,
        and CPU 0 asks the others)."""
        if self.has_diag_doorbell():
            self.ring_diag_doorbell()
            return
        if self.cfg.arch == "aarch64":
            raise GuestDiagnosisUnavailable(
                "no diagnosis trigger on aarch64 without the doorbell: "
                + (self.diag_doorbell_absent or "the session has none")
            )
        if not self.monitor:
            raise RuntimeError("no monitor and no diagnosis doorbell")
        self.monitor.hmp("nmi")

    def _cleanup_monitor_tmp_dir(self) -> None:
        if not self._monitor_tmp_dir:
            return
        shutil.rmtree(self._monitor_tmp_dir, ignore_errors=True)
        self._monitor_tmp_dir = None

    def start(self) -> None:
        if not os.path.exists(self.cfg.ovmf_code):
            raise FileNotFoundError(f"OVMF code not found: {self.cfg.ovmf_code}")
        if self.cfg.ovmf_vars and not os.path.exists(self.cfg.ovmf_vars):
            raise FileNotFoundError(f"OVMF vars not found: {self.cfg.ovmf_vars}")
        if not os.path.isdir(self.cfg.esp_dir):
            raise FileNotFoundError(f"ESP dir not found: {self.cfg.esp_dir}")

        runtime_cfg = self.cfg
        if runtime_cfg.arch == "aarch64" and not runtime_cfg.diag_doorbell_socket:
            self.diag_doorbell_absent = self._diag_doorbell_absent_reason(runtime_cfg)
        if runtime_cfg.arch == "aarch64" and not self.diag_doorbell_absent:
            # /tmp keeps the path under the 104-byte Unix socket limit, as for
            # the QMP socket below.
            self._doorbell_tmp_dir = tempfile.mkdtemp(prefix="wasmos-bell-", dir="/tmp")
            atexit.register(self._cleanup_doorbell_tmp_dir)
            option = (
                f"debug.diag_doorbell=0x{DIAG_DOORBELL_MMIO:x},{DIAG_DOORBELL_INTID}"
            )
            runtime_cfg = replace(
                runtime_cfg,
                diag_doorbell_socket=os.path.join(self._doorbell_tmp_dir, "bell.sock"),
                kernel_options=(*runtime_cfg.kernel_options, option),
            )
        if (
            self.cfg.klog_port == "com2"
            and "log.serial=com2" not in self.cfg.kernel_options
        ):
            runtime_cfg = replace(
                runtime_cfg,
                kernel_options=(*runtime_cfg.kernel_options, "log.serial=com2"),
            )
        if runtime_cfg.kernel_options:
            # The one file a session changes on the ESP is kernel.cmdline, so
            # the bootstrap set is copied and the options appended there.
            temp_root = tempfile.mkdtemp(prefix="wasmos-esp-")
            runtime_esp = os.path.join(temp_root, "esp")
            shutil.copytree(runtime_cfg.esp_dir, runtime_esp)
            cmdline_path = os.path.join(runtime_esp, "kernel.cmdline")
            shipped = ""
            if os.path.exists(cmdline_path):
                with open(cmdline_path, "r", encoding="ascii") as f:
                    shipped = f.read().strip()
            with open(cmdline_path, "w", encoding="ascii") as f:
                f.write(" ".join([shipped, *runtime_cfg.kernel_options]).strip() + "\n")
            # replace() keeps every other field of the configuration.
            runtime_cfg = replace(runtime_cfg, esp_dir=runtime_esp)
            self._esp_runtime_dir = temp_root
            atexit.register(self._cleanup_esp_runtime_dir)
        if runtime_cfg.volume_prepare:
            # The ESP above is final, so the uuid is read from the kernel.cmdline
            # this session boots.
            temp_root = tempfile.mkdtemp(prefix="wasmos-sys-")
            image = prepare_system_image(
                runtime_cfg, temp_root, runtime_cfg.volume_prepare
            )
            runtime_cfg = replace(runtime_cfg, system_image=image, volume_prepare=None)
            self._system_runtime_dir = temp_root
            atexit.register(self._cleanup_system_runtime_dir)
        if runtime_cfg.examples_prepare:
            # Formatted from the build's examples tree, beside the build's system
            # image: cfg.system_image may be a prepared copy by now.
            temp_root = tempfile.mkdtemp(prefix="wasmos-ex-")
            image = prepare_examples_image(
                replace(runtime_cfg, system_image=self.cfg.system_image),
                temp_root,
                runtime_cfg.examples_prepare,
            )
            runtime_cfg = replace(
                runtime_cfg, examples_image=image, examples_prepare=None
            )
            self._examples_runtime_dir = temp_root
            atexit.register(self._cleanup_system_runtime_dir)
        # Whether build_qemu_cmd attaches an examples volume, which
        # require_prompt then waits for.
        self._examples_attached = bool(
            runtime_cfg.examples_image and os.path.exists(runtime_cfg.examples_image)
        )

        if runtime_cfg.vserial_ports and not runtime_cfg.vserial_socket_dir:
            self._vserial_tmp_dir = tempfile.mkdtemp(prefix="wasmos-vser-", dir="/tmp")
            atexit.register(self._cleanup_vserial_tmp_dir)
            runtime_cfg = replace(runtime_cfg, vserial_socket_dir=self._vserial_tmp_dir)
        self._vserial_socket_dir = runtime_cfg.vserial_socket_dir

        # Auto-generate a QMP socket path when monitor is enabled but no path given.
        # /tmp is used to keep the path short (Unix socket path limit is 104 bytes on
        # macOS) and avoid leaving sockets in unexpected locations.
        monitor_socket = runtime_cfg.monitor_socket
        if runtime_cfg.enable_monitor and not monitor_socket:
            tmp_dir = tempfile.mkdtemp(prefix="wasmos-qmp-", dir="/tmp")
            self._monitor_tmp_dir = tmp_dir
            atexit.register(self._cleanup_monitor_tmp_dir)
            monitor_socket = os.path.join(tmp_dir, "qmp.sock")
            runtime_cfg = replace(
                runtime_cfg,
                enable_monitor=True,
                monitor_socket=monitor_socket,
            )

        if not runtime_cfg.syslog_path:
            fd, syslog_path = tempfile.mkstemp(
                prefix="wasmos-syslog-",
                suffix=".log",
                dir=os.environ.get("WASMOS_QEMU_SYSLOG_DIR") or None,
            )
            os.close(fd)
            runtime_cfg = replace(runtime_cfg, syslog_path=syslog_path)
        self.syslog_path = runtime_cfg.syslog_path
        self._doorbell_socket_path = runtime_cfg.diag_doorbell_socket

        cmd = build_qemu_cmd(runtime_cfg)
        self.proc = subprocess.Popen(
            cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            bufsize=0,
        )
        self.selector = selectors.DefaultSelector()
        self.selector.register(self.proc.stdout, selectors.EVENT_READ)
        self.buf = b""

        if monitor_socket:
            self.monitor = QemuMonitor(monitor_socket)
            try:
                self.monitor.connect(timeout_s=15.0)
            except RuntimeError:
                self._skip_if_guest_ram_refused()
                raise

    def _skip_if_guest_ram_refused(self) -> None:
        """Skips the running test (unittest.SkipTest) when QEMU exited at start
        because the host refused to allocate the guest RAM ("cannot set up
        guest memory"), a limit of the host's address space or overcommit, not
        a failure of the guest. Any other exit or message is left to the caller."""
        if not self.proc or not self.proc.stdout:
            return
        try:
            self.proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            return
        out = self.proc.stdout.read() or b""
        if b"cannot set up guest memory" in out:
            self.close()
            raise unittest.SkipTest(
                "the host refused to allocate the guest RAM (its user address "
                "space or overcommit limit is too small): "
                + out.decode("utf-8", "replace").strip().splitlines()[-1]
            )

    def close(self) -> None:
        if self.monitor:
            try:
                self.monitor.close()
            except Exception:
                pass
            self.monitor = None
        if self._doorbell:
            try:
                self._doorbell.close()
            except Exception:
                pass
            self._doorbell = None
        self._cleanup_doorbell_tmp_dir()
        self._cleanup_vserial_tmp_dir()

        if not self.proc:
            return
        self._discard_unreported_syslog()
        try:
            if self.proc.poll() is None:
                try:
                    self.force_stop()
                    self.proc.terminate()
                    self.proc.wait(timeout=5)
                except Exception:
                    self.proc.kill()
        finally:
            if self.selector:
                try:
                    if self.proc and self.proc.stdout:
                        try:
                            self.selector.unregister(self.proc.stdout)
                        except Exception:
                            pass
                    self.selector.close()
                finally:
                    self.selector = None

            if self.proc:
                if self.proc.stdin:
                    try:
                        self.proc.stdin.close()
                    except Exception:
                        pass
                if self.proc.stdout:
                    try:
                        self.proc.stdout.close()
                    except Exception:
                        pass
            self.proc = None
            self._cleanup_esp_runtime_dir()
            self._cleanup_system_runtime_dir()

    def __enter__(self):
        self.start()
        return self

    def __exit__(self, exc_type, exc, tb):
        self.close()

    def send(self, line: str) -> None:
        """Type `line` and Enter. Skips the running test (unittest.SkipTest)
        when the line runs a package the tree switched off
        (skip_if_switched_off): the command's subject is absent, not broken."""
        skip_if_switched_off(line)
        self.send_keys(line.encode("utf-8") + b"\r\n")

    def send_keys(self, keys: bytes) -> None:
        """Type `keys` as they are, with no Enter after them."""
        if not self.proc or not self.proc.stdin:
            raise RuntimeError("QEMU process not running")
        if self.proc.poll() is not None:
            return
        try:
            self.proc.stdin.write(keys)
            self.proc.stdin.flush()
        except BrokenPipeError:
            return

    def set_link(self, up: bool, nic: str = "nic0") -> str:
        """Force the emulated NIC link up or down via the QEMU monitor.

        Requires the session to have been started with a monitor
        (QemuConfig.enable_monitor=True). QEMU flips the virtio-net
        VIRTIO_NET_S_LINK_UP config-status bit, which the driver polls and
        forwards to net-stack as NETDRV_IPC_LINK_NOTIFY. Returns the raw HMP
        output (normally empty on success).
        """
        if self.monitor is None:
            raise RuntimeError(
                "set_link requires a monitor; start with enable_monitor=True"
            )
        return self.monitor.hmp(f"set_link {nic} {'on' if up else 'off'}")

    def force_stop(self) -> None:
        if not self.proc or not self.proc.stdin:
            return
        if self.proc.poll() is not None:
            return
        try:
            self.proc.stdin.write(b"\x01x")
            self.proc.stdin.flush()
        except Exception:
            return

    def _pump(self, timeout_s: float) -> None:
        if not self.selector or not self.proc:
            return
        deadline = time.time() + timeout_s
        while time.time() < deadline:
            if self.proc.poll() is not None:
                return
            events = self.selector.select(timeout=0.1)
            for key, _ in events:
                chunk = key.fileobj.read(4096)
                if not chunk:
                    continue
                if self.echo:
                    sys.stdout.buffer.write(chunk)
                    sys.stdout.buffer.flush()
                self.buf += chunk
                self._note_restart()
                self._note_panic()

    # The firmware's first line on a cold start. Seeing it AFTER the guest has
    # already reached a prompt means the machine reset -- a triple fault, which
    # produces no panic because the panic handler is what faulted.
    _RESTART_MARK = b"BdsDxe: loading Boot"

    def _note_panic(self) -> None:
        """Notice a guest panic as soon as its reason line arrives.

        Anchored on the reason rather than on the banner, because the reason is
        the whole value of raising here and it is printed immediately after --
        raising on the banner alone would report "the guest panicked" and make
        the caller go and read the log for which panic.

        Raises rather than recording, on the same grounds as a reset: there is
        no useful work left in the session. Fires once, with the flag set
        before the raise, so teardown can still close.

        It does NOT stop the VM, which is where this differs from the reset
        path. A reset destroys the machine under test -- the state every later
        assertion refers to went with it -- so there is nothing to preserve. A
        panicked guest is still sitting there halted, with its registers and
        memory intact, which is the best evidence this harness ever gets:
        killing it would throw that away and risk truncating a dump that is
        still arriving. Teardown closes the session in the ordinary way.
        """
        if self._panicked or not self.panic_is_fatal:
            return
        # Anchored on the CLOSING banner, so the whole dump is in hand: the
        # block carries a backtrace per CPU and raising on the opening line
        # would report a panic parsed from whatever had arrived by then.
        #
        # A dump that never finishes -- a fault inside the panic handler --
        # simply does not trigger this, and the session then fails the ordinary
        # way on a timeout, where boot_diagnosis names the panic from the
        # partial block. That is the right fallback rather than a special case.
        if b"END KERNEL PANIC" not in self.buf:
            return
        self._panicked = True
        # boot_diagnosis already parses a panic block into a sentence naming the
        # reason, the vector, the CPU and the faulting rip.
        raise GuestPanicked(
            f"the guest PANICKED mid-session, so nothing after this point is a "
            f"reply to anything before it and whatever this test was asserting "
            f"was never reached.\n{self.boot_diagnosis()}\n"
            f"--- tail ---\n{self.tail()}\n"
        )

    def _note_restart(self) -> None:
        """Notice a guest reset, loudly, as soon as the banner arrives.

        A reset is the most misleading failure this harness can have, because
        nothing after it is a reply to anything before it and `self.buf` still
        holds the whole pre-reset session. A test that waits for a string its
        FIRST boot already printed matches immediately, concludes the guest is
        healthy, and then fails several commands later on something unrelated --
        which is how a reset was once reported as a block device refusing a
        write.

        Raises GuestRestarted rather than recording and continuing. There is no
        useful work left in the session: the machine under test is gone, the
        state every later assertion refers to went with it, and anything the test
        does from here measures a different boot. Failing at the reset also puts
        the error where the cause is, instead of several commands later on
        whatever first noticed something missing.

        Raised from the read pump, so it reaches the test through whichever
        expect/send/settle was running. Fires exactly once -- the flag is set
        before the raise -- so teardown can still close the session.
        """
        if self._restarted or not self._saw_prompt:
            return
        if self._RESTART_MARK not in self.buf[self._restart_scan :]:
            return
        self._restarted = True
        tail = self.tail()
        self.force_stop()
        raise GuestRestarted(
            "the guest REBOOTED mid-session (firmware banner after a prompt), so "
            "nothing after this point is a reply to anything before it. A triple "
            "fault leaves no panic, because the panic handler is what faulted.\n"
            f"--- tail ---\n{tail}\n"
        )

    @property
    def restarted(self) -> bool:
        """Whether the guest reset after first reaching a prompt."""
        return self._restarted

    def syslog_tail(self, max_bytes: int = 4096) -> str:
        """The last `max_bytes` of the COM2 kernel log, or "" when there is none."""
        path = self.syslog_path
        if not path or max_bytes <= 0:
            return ""
        try:
            with open(path, "rb") as f:
                f.seek(0, os.SEEK_END)
                size = f.tell()
                f.seek(max(0, size - max_bytes))
                return f.read().decode("utf-8", errors="replace")
        except OSError:
            return ""

    def syslog_wait_count(self, needle: str, count: int, timeout_s: float) -> str:
        """Polls the kernel log until `needle` occurs at least `count` times.
        Returns the log then, or "" on timeout."""
        deadline = time.monotonic() + timeout_s
        while True:
            log = self.syslog_tail(1 << 20)
            if log.count(needle) >= count:
                return log
            if time.monotonic() >= deadline:
                return ""
            time.sleep(0.2)

    def _discard_unreported_syslog(self) -> None:
        """Delete a session-created COM2 capture that no timeout ever pointed at.

        Every session gets one, so keeping them all would grow the temp dir by a
        file per test class forever; the one a failure report named is the one
        worth keeping. A path the caller supplied is the caller's to manage.
        """
        if self.cfg.syslog_path or self._syslog_reports or not self.syslog_path:
            return
        try:
            os.unlink(self.syslog_path)
        except OSError:
            pass

    def report_syslog(self, reason: str) -> None:
        """Print where the COM2 kernel log is and its tail, once or twice per session.

        COM1 shows the kernel log only while vt-1 is the serial-bound slot, and
        only as fast as the vt drains it; COM2 has every line the kernel wrote,
        in order, which is the record a timeout needs.
        """
        if self._syslog_reports >= _STALL_DUMP_MAX:
            return
        self._syslog_reports += 1
        tail = self.syslog_tail()
        print(f"=== [syslog] {reason}: {self.syslog_path} ===", flush=True)
        if tail:
            print(tail.rstrip(), flush=True)

    def dump_stall_state(self, reason: str) -> str:
        """Report what every vCPU is executing, symbolised against the kernel.

        Called when a command times out. A wedged guest produces no further
        output, so the serial log alone cannot say whether the machine is
        spinning on a lock, parked in hlt with nobody to wake it, or looping in
        one driver -- and those have different fixes. QEMU can answer that from
        outside regardless of the guest's state.

        Best-effort by construction: a missing monitor, addr2line or kernel image
        each degrade the dump rather than failing the test that asked for it.
        Rate-limited per session, because every later command of a dead session
        would otherwise repeat it.

        Addresses are printed in the same shape as a kernel panic dump
        (`--- CPU n` / `rip=<16 hex>`), so a saved CI log can be piped through
        `scripts/decode_kernel_panic.py` unchanged.
        """
        self.report_syslog(reason)
        if not _STALL_DUMP_ENABLED or self.monitor is None:
            return ""
        if self._stall_dumps >= _STALL_DUMP_MAX:
            return ""
        self._stall_dumps += 1
        try:
            cpus = self.monitor.hmp("info cpus")
            self._stall_dumps_sampled += 1
            # Two samples: a CPU spinning on a lock moves within one function,
            # a parked one does not. Telling those apart is most of the answer,
            # and the second sample costs half a second.
            regs = self.monitor.hmp("info registers -a")
            time.sleep(0.5)
            regs2 = self.monitor.hmp("info registers -a")
        except Exception as exc:  # a closed monitor must not mask the real failure
            text = f"[stall-dump] monitor unavailable: {exc}"
            print(text, flush=True)
            return text

        kernel = os.environ.get("WASMOS_KERNEL", "") or default_kernel_path()
        first = _parse_rips(regs)
        second = _parse_rips(regs2)
        kernel_addrs = [
            rip
            for rips in (first, second)
            for rip in rips.values()
            if rip >= _KERNEL_VA_BASE
        ]
        resolved = _resolve_kernel_addrs(kernel, kernel_addrs)

        def describe(rip):
            if rip < _KERNEL_VA_BASE:
                return "user/guest"
            return resolved.get(f"{rip:016x}", "kernel (unresolved)")

        lines = [
            f"=== [stall-dump] {reason} ===",
            f"[stall-dump] kernel={kernel}",
        ]
        for line in cpus.splitlines():
            if line.strip():
                lines.append(f"[stall-dump] {line.strip()}")
        for cpu_id, rip in first.items():
            moved = second.get(cpu_id)
            if moved is None:
                motion = ""
            elif moved == rip:
                motion = "  (unchanged)"
            else:
                motion = f"  (moved to {moved:016x} {describe(moved)})"
            lines.append(f"--- CPU {cpu_id}")
            lines.append(f"[stall-dump] rip={rip:016x} {describe(rip)}{motion}")
        # Ask the guest itself which threads are blocked and on what, and where
        # each CPU is. The RIP sample says whether anything is running; only the
        # thread table says why not. The request is the one a wedged kernel
        # still answers: the monitor NMI on x86_64, the doorbell UART's FIQ on
        # aarch64 (request_guest_diagnosis). Either is deliverable however the
        # guest is stuck, the receiving CPU asks every other one for its own
        # frame and backtrace, and the handlers write through the unlocked
        # serial path.
        # Twice, a second apart, for the same reason the RIP sample is taken
        # twice: one snapshot cannot separate a thread that is RUNNING because a
        # CPU is executing it from one left RUNNING that no longer runs. Across
        # two samples the first advances its tick count and the second does not.
        # The per-CPU `cur_tid` cannot answer this on its own -- it is the last
        # thread that CPU dispatched, which stays set while the CPU idles.
        for attempt in (1, 2):
            try:
                self.request_guest_diagnosis()
                deadline = time.time() + 3.0
                mark = len(self.buf)
                while time.time() < deadline:
                    self._pump(0.2)
                    if b"[diag] live=" in self.buf[mark:]:
                        break
                guest = self.buf[mark:].decode("utf-8", "replace")
                lines.append(f"[stall-dump] --- guest sample {attempt} ---")
                for line in guest.splitlines():
                    if "[diag]" in line or "[nmi]" in line:
                        lines.append(f"[stall-dump] {line.strip()}")
            except GuestDiagnosisUnavailable as exc:
                lines.append(f"[stall-dump] guest thread dump unavailable: {exc}")
                break
            except Exception as exc:
                lines.append(
                    f"[stall-dump] guest thread dump {attempt} unavailable: {exc}"
                )
            if attempt == 1:
                time.sleep(1.0)

        # Verdict, from the two samples. A thread that is RUNNING in both and
        # was not dispatched in between is executing nowhere -- it is on no run
        # queue either, since an enqueue requires READY, so nothing will ever
        # pick it up. The per-thread dispatch counter is what makes this sound:
        # ticks_total only advances when a timer interrupt lands on the thread,
        # so an event-driven service sits at 0 for its whole life and any
        # verdict built on it fires on a healthy guest.
        samples = [_parse_diag_threads(b) for b in _split_guest_samples(lines)]
        if len(samples) == 2 and samples[0] and samples[1]:
            stuck = [
                f"tid={tid} {samples[0][tid]['name']} disp={samples[0][tid]['disp']}"
                for tid in samples[0]
                if tid in samples[1]
                and samples[0][tid]["state"] == "running"
                and samples[1][tid]["state"] == "running"
                and samples[0][tid]["disp"] == samples[1][tid]["disp"]
                and samples[0][tid]["name"] != "idle"
            ]
            if stuck:
                lines.append(
                    "[stall-dump] VERDICT: RUNNING across both samples and never "
                    f"dispatched between them -- not executing: {', '.join(stuck)}"
                )
            else:
                lines.append(
                    "[stall-dump] VERDICT: every RUNNING thread was dispatched "
                    "between the samples; if nothing is runnable the wait is "
                    "between processes, not a lost thread"
                )
        lines.append("=== [stall-dump] end ===")
        text = "\n".join(lines)
        print(text, flush=True)
        return text

    def expect(
        self, needle: Union[bytes, str, Pattern[bytes]], timeout_s: Optional[int] = None
    ) -> bool:
        if isinstance(needle, str):
            needle_b = needle.encode("utf-8")
            pattern = None
        elif isinstance(needle, bytes):
            needle_b = needle
            pattern = None
        else:
            needle_b = b""
            pattern = needle

        limit = timeout_s if timeout_s is not None else self.timeout_s
        deadline = time.time() + limit * _TIMEOUT_SCALE
        while time.time() < deadline:
            if pattern:
                if match_is_final(pattern, self.buf):
                    return self._cli_ready(needle_b)
            else:
                if needle_b in self.buf:
                    return self._cli_ready(needle_b)
            self._pump(0.2)
        # Nothing followed a match at the end of the output: it was whole.
        if pattern and pattern.search(self.buf):
            return self._cli_ready(needle_b)
        self.dump_stall_state(f"expect({needle_b[:40]!r}) timed out")
        if self.force_stop_on_timeout:
            self.force_stop()
        return False

    def _cli_ready(self, needle: bytes) -> bool:
        """Hook on a successful expect(): the FIRST CLI prompt is not readiness.

        The prompt appears as soon as the shell is up, while services behind it
        are still starting. A test that begins driving the console there races
        the rest of boot, and on a loaded machine the remaining startup work
        starves the CLI past a per-command timeout -- surfacing as "prompt not
        found after 'ls'" when nothing was wrong with ls.

        Rather than have every test remember to settle, the primitive stops
        reporting the prompt as found until typed keys reach the shell (settle).
        Only the first match settles: a later prompt is a command completing,
        which the shell could only have done with the input path live.
        """
        if self._cli_settled or CLI_PROMPT not in needle:
            return True
        self._cli_settled = True
        # From here a firmware banner means a RESET rather than this boot.
        self._saw_prompt = True
        self._restart_scan = len(self.buf)
        return self.settle()

    def mark(self) -> int:
        return len(self.buf)

    def expect_from(
        self,
        start: int,
        needle: Union[bytes, str, Pattern[bytes]],
        timeout_s: Optional[int] = None,
    ) -> bool:
        """Wait for `needle` in the output produced after `start`.

        Unlike expect(), a timeout here never stops the VM. The two answer
        different questions: expect() waits for a session-level milestone, so a
        timeout there means the session is unusable and killing it is right;
        expect_from() waits for one command's output within a session the caller
        already has, and every caller reports that timeout itself -- often as a
        retry (`if expect_from(...): break`), where a miss is the normal case.

        Stopping the VM here punished the whole test class for one command,
        because the session is created in setUpClass and shared: a single
        missing prompt after `ls` became 14 failures and 13 minutes of timing
        out against a dead machine (CI run 31889615410). Sessions are torn down
        explicitly in tearDownClass, so nothing depended on this kill.
        """
        if isinstance(needle, str):
            needle_b = needle.encode("utf-8")
            pattern = None
        elif isinstance(needle, bytes):
            needle_b = needle
            pattern = None
        else:
            needle_b = b""
            pattern = needle

        limit = timeout_s if timeout_s is not None else self.timeout_s
        deadline = time.time() + limit * _TIMEOUT_SCALE
        while time.time() < deadline:
            if start < 0:
                start = 0
            view = self.buf[start:]
            if pattern:
                if match_is_final(pattern, view):
                    return True
            else:
                if needle_b in view:
                    return True
            self._pump(0.2)
        # Nothing followed a match at the end of the output: it was whole.
        if pattern and pattern.search(self.buf[max(start, 0) :]):
            return True
        self.dump_stall_state(f"expect_from({needle_b[:40]!r}) timed out")
        return False

    def expect_line_from(
        self, start: int, prefix: bytes, timeout_s: Optional[int] = None
    ) -> Optional[bytes]:
        """Wait for a whole line starting with `prefix` in the output after
        `start`; return it without its line ending, or None at the timeout.

        A line is whole once its newline has arrived. The pump stops wherever
        the bytes happen to be, so the prefix alone can be followed by part of
        the line (`... rename ...: o` of `... rename ...: ok`). A line the vt
        erased before its end to print a log line is repainted after the log
        line, and the repaint is the one returned. Like expect_from, a timeout
        never stops the VM.
        """
        line = re.compile(re.escape(prefix) + rb"([^\r\n]*)\r?\n")
        if not self.expect_from(start, line, timeout_s=timeout_s):
            return None
        match = line.search(bytes(self.buf), max(start, 0))
        return prefix + match.group(1)

    def expect_echo(
        self, start: int, cmd: str, timeout_s: Optional[int] = None
    ) -> Optional[int]:
        """Wait for the CLI's echo of `cmd` after `start`; return where it ends.

        The echo is matched with find_echo, so a log line another process printed
        into the middle of it does not hide it. Returns the offset one past the
        last echoed byte, or None on timeout. Like expect_from, a timeout never
        stops the VM.
        """
        limit = timeout_s if timeout_s is not None else self.timeout_s
        deadline = time.time() + limit * _TIMEOUT_SCALE
        while time.time() < deadline:
            found = find_echo(self.buf, start, cmd)
            if found:
                return found[1]
            self._pump(0.2)
        self.dump_stall_state(f"expect_echo({cmd[:40]!r}) timed out")
        return None

    def send_command(self, cmd: str, timeout_s: Optional[int] = None) -> int:
        """Type `cmd` at the CLI and return the offset where its output starts.

        That is past the echoed characters, any repaint of the line the vt
        printed before its newline (which carries the prompt and earlier output),
        and the newline itself (find_command_line_end). Callers search from the returned offset,
        never from a mark taken before sending. The prompt and
        the echo share a line ("/ wamos> mount"): a prompt search from the mark
        can match the prompt that PRECEDES the command, and a needle that also
        occurs in the command text can match its echo, both before the command
        has run.

        Raises AssertionError, which unittest reports as a failure, when the echo
        never arrives.
        """
        mark = self.mark()
        self.send(cmd)
        echo_end = self.expect_echo(mark, cmd, timeout_s=timeout_s)
        if echo_end is None:
            raise AssertionError(
                f"'{cmd}' was never echoed.\n--- tail ---\n{self.tail()}\n"
            )
        limit = timeout_s if timeout_s is not None else self.timeout_s
        deadline = time.time() + limit * _TIMEOUT_SCALE
        while True:
            end, settled = find_command_line_end(self.buf, echo_end, cmd)
            if settled or time.time() >= deadline:
                # Unsettled at the deadline means the guest wrote nothing after
                # the echo; the caller's own wait reports that.
                return end
            self._pump(0.2)

    def settle(self, timeout_s: int = 30) -> bool:
        """Wait until typed keys reach the shell; True once they do.

        The proof is an echo. The shell reads its slot raw and echoes every key
        itself (src/services/cli/cli.c, cli_input_char), so a probe word typed
        without Enter comes back only once the whole input path carries keys:
        the serial driver device-manager starts, the vt it feeds, and the shell
        reading the vt. A prompt proves none of that: the vt repaints the open
        prompt line after every log line (src/services/vt/vt_outmux.c), and
        device-manager keeps starting drivers after the first prompt, the serial
        driver among them. Console silence proves nothing either: a system
        running the gfx demos or a vt never goes quiet.

        Keys typed before the serial driver runs are delivered late, not lost:
        they wait in the UART, and the driver drains it when it starts
        (src/drivers/tty/serial/serial_core.ts). So the probe is typed once and
        waited on; typed again it would pile up on the shell's line. Once it is
        echoed, as many backspaces take it off the line again, so the line is
        empty and nothing was submitted.

        A probe still unechoed is the condition being waited out, not a dead
        VM, so a timeout does not stop the machine. Returns False, after a stall
        dump, when no echo arrives within timeout_s.
        """
        probe = f"settle{os.getpid() % 1000}x{int(time.time() * 1000) % 100000}"
        mark = self.mark()
        self.send_keys(probe.encode("ascii"))
        deadline = time.time() + timeout_s * _TIMEOUT_SCALE
        while time.time() < deadline:
            if find_echo(self.buf, mark, probe):
                self.send_keys(b"\b" * len(probe))
                return True
            self._pump(0.2)
        self.dump_stall_state(
            f"settle: the probe {probe!r} typed at the prompt was never echoed"
        )
        return False

    def await_output(self, needle: bytes, timeout_s: int = 120, count: int = 1) -> bool:
        """Wait until the whole session output holds `needle` `count` times.

        The CLI prompt means the CLI is up and nothing more. The drivers
        device-manager spawns keep coming up after it, at a pace the runtime
        and the accelerator decide: on TCG the prompt can precede the RTC,
        display and second-disk drivers by seconds. A test whose subject
        is one of them waits here for that driver's own marker before asserting
        on it or sending a command that needs it.

        Searches from the start of the output, so a marker printed before the
        call counts. Returns False on timeout without stopping the VM, like
        expect_from; the caller reports it.
        """
        deadline = time.time() + timeout_s * _TIMEOUT_SCALE
        while time.time() < deadline:
            if self.buf.count(needle) >= count:
                return True
            self._pump(0.2)
        return False

    def tail(self, max_bytes: int = 2048) -> str:
        if max_bytes <= 0:
            return ""
        data = self.buf[-max_bytes:]
        return data.decode("utf-8", errors="replace")

    # x86 exception vectors a panic reports in `a=`. Named because "a=0000...0e"
    # is the one piece of a panic that says what KIND of fault it was, and
    # nothing downstream of the log decodes it.
    _VECTORS = {
        0: "#DE divide error",
        3: "#BP breakpoint",
        6: "#UD invalid opcode",
        8: "#DF double fault",
        13: "#GP general protection",
        14: "#PF page fault",
    }

    def boot_diagnosis(self) -> str:
        """What the serial log says went wrong, as a sentence naming a cause.

        A test that waits for the prompt and does not get one knows only that it
        did not get one, so every boot failure -- a panic, a wedge, a guest that
        never started -- used to be reported as "CLI prompt not detected". That
        is the terminal symptom of ALL of them and names none, which is why a CI
        triage begins by opening the raw log to find out what actually happened.

        This reads the log the session already holds and leads with the specific
        thing it finds. Best-effort: an unrecognised failure degrades to the tail,
        which is what the caller would have printed anyway.
        """
        text = self.buf.decode("utf-8", errors="replace")

        if self._restarted:
            return (
                "the guest REBOOTED mid-session (firmware banner after a prompt), "
                "so nothing since is a reply to anything before it -- a triple "
                "fault leaves no panic, because the panic handler is what faulted"
            )

        # The LAST panic, anchored on its opening banner: a dump is bracketed by
        # "KERNEL PANIC" and "END KERNEL PANIC", so searching from the last
        # occurrence of the bare phrase lands on the closing line and reads an
        # empty block.
        starts = [m.start() for m in re.finditer(r"(?<!END )KERNEL PANIC", text)]
        if starts:
            block = text[starts[-1] :]
            reason = _first_group(r"reason\s*:\s*(\S+)", block) or "unknown"
            detail = f"guest panicked: {reason}"
            vec = _first_group(r"^a=0*([0-9a-fA-F]+)\s", block, flags=re.M)
            if vec is not None and reason == "cpu_exception":
                n = int(vec, 16)
                detail += f" ({self._VECTORS.get(n, f'vector {n}')})"
                cr2 = _first_group(r"^a=\S+\s+b=([0-9a-fA-F]+)", block, flags=re.M)
                if cr2 and n == 14:
                    detail += f", cr2=0x{cr2.lstrip('0') or '0'}"
            cpu = _first_group(r"panicking_cpu=(\d+)", block)
            if cpu is not None:
                frame = _first_group(
                    r"--- CPU " + cpu + r" [^-]*pid=(\d+) tid=(\d+) ---", block, group=0
                )
                rip = _first_group(
                    r"--- CPU " + cpu + r"\b.*?\n\s*rip=(\S+)", block, flags=re.S
                )
                detail += f", on CPU {cpu}"
                if rip:
                    detail += f" at rip={rip}"
                if frame:
                    ids = re.search(r"pid=(\d+) tid=(\d+)", frame)
                    if ids:
                        detail += f" (pid={ids.group(1)} tid={ids.group(2)})"
            return detail + " -- decode with scripts/decode_kernel_panic.py"

        # Whether expect() already gave up and dumped stall state. That dump
        # NMIs every vCPU and talks to the monitor, and it can take QEMU with it
        # -- so an exit observed AFTER it is the harness's own doing. Reporting
        # it as the cause reads as "the guest went away", which sends a triage
        # looking for a shutdown that never happened; the guest was alive and
        # wedged at the only moment anything looked.
        #
        # Read from the COUNTER, not from the buffer. The dump is printed; only
        # serial bytes reach self.buf, so its own "[stall-dump] ..." lines are
        # never in there and a marker test silently never fires. That is how the
        # first version of this check shipped broken, with a unit test that
        # passed because it put the marker in the buffer itself.
        #
        # Counted only once QEMU ANSWERED the dump's first command. That command
        # is a read-only `info cpus`, sent before any NMI, so a dump that failed
        # on it touched nothing: the monitor socket was already closed because
        # QEMU had already exited, and that exit is the cause.
        provoked = self._stall_dumps_sampled > 0
        exited = self.proc is not None and self.proc.poll() is not None

        if exited and not provoked:
            detail = f"qemu exited with code {self.proc.returncode} before the prompt"
            if self._stall_dumps > 0:
                detail += (
                    " (its monitor was already closed when the stall dump tried "
                    "to sample it, so the exit came first and is not the dump's doing)"
                )
            return detail

        if not self.buf.strip():
            return "no serial output at all: the guest never reached the kernel"

        # Still alive and still quiet: a wedge. The last thing the GUEST managed
        # to say is the only evidence of how far it got, and is what
        # distinguishes "no driver ever started" from "everything started and the
        # shell did not".
        #
        # Read only what the guest said BEFORE the harness started diagnosing.
        # expect() dumps stall state on a timeout, and that dump asks the guest
        # for a diagnosis (request_guest_diagnosis) -- which makes the GUEST
        # print more: the `[nmi]` line, the `[diag]` per-CPU block and the
        # thread table. Those lines are newer than the
        # stall they describe, so taking the newest one would report the
        # diagnosis back as the symptom.
        #
        # Dropped by PREFIX, which is the only way available: the harness's own
        # "[stall-dump] ..." lines are printed rather than written to self.buf,
        # so there is no marker in here to cut at. `[diag]` and `[nmi]` are what
        # the guest says when it is sampled, and they are what arrives.
        induced = ("[diag]", "[nmi]")
        lines = [
            ln.rstrip()
            for ln in text.splitlines()
            if ln.strip() and not ln.lstrip().startswith(induced)
        ]
        last = lines[-1] if lines else ""
        detail = (
            "no prompt and the guest was still running when it was sampled: "
            f"a stall. Last guest output: {last!r}"
        )
        if exited:
            # Said rather than hidden: a reader chasing a truncated log needs to
            # know the process is gone, and needs to know it is not the reason.
            detail += (
                f" (qemu then exited with code {self.proc.returncode} during the "
                "stall dump, which the NMI sampling can provoke -- a consequence "
                "of diagnosing, not the cause)"
            )
        return detail

    # The supervisor's boot milestone on COM2 (abi/opcodes.yaml,
    # SUPERVISOR_IPC_BOOT_SUBMITTED_REQ): one of the two lines, logged once.
    BOOT_COMPLETE = "[supervisor] boot complete"
    BOOT_FAILED = re.compile(r"\[supervisor\] boot failed: [^\r\n]*")

    # What fs-fat prints once fs-manager has placed /boot and the backend serves
    # it (fs_fat.c, fat_on_registered).
    BOOT_MOUNTED = b"[fat] fs.backend registered mount=/boot"
    # What fs-wfs prints once it serves /examples and has registered the
    # backend fs-manager places there (fs_wfs.c).
    EXAMPLES_MOUNTED = b"[fs-wfs] fs.backend registered mount=/examples"

    def require_boot_mount(
        self, timeout_s: int = 60, close_on_failure: bool = True
    ) -> None:
        """Wait until /boot is served, or raise naming it.

        /boot is a device-manager rule's mount placed by fs-manager, as /user is,
        and neither the prompt nor the boot milestone waits for it
        (docs/architecture/42-system-volumes-and-search-paths.md, "The
        Bootstrap Set"). A test that reads /boot right after the prompt waits
        here first, or it races the mount. Closes the session on failure by
        default, as require_prompt does, since it is called from setUpClass.
        """
        if self.expect_from(0, self.BOOT_MOUNTED, timeout_s=timeout_s):
            return
        tail = self.tail()
        if close_on_failure:
            self.close()
        raise RuntimeError(
            f"/boot was never mounted: no {self.BOOT_MOUNTED.decode()!r} within "
            f"{timeout_s} s\n--- tail ---\n{tail}\n"
        )

    @property
    def examples_attached(self) -> bool:
        """Whether the session boots with an examples volume attached (the
        image QemuConfig.examples_image names exists): one more disk, volume
        and fs-wfs instance than a boot without it."""
        return self._examples_attached

    def require_examples_mount(
        self, timeout_s: int = 60, close_on_failure: bool = True
    ) -> None:
        """Wait until /examples is served, or raise naming it.

        /examples is mounted by a system rule (docs/architecture/42-system-
        volumes-and-search-paths.md), and nothing in the boot waits for it: the
        prompt can come first. A test that runs a hello, an example or a probe
        right after the prompt waits here first, or it races the mount. Closes
        the session on failure by default, as require_prompt does, since it is
        called from setUpClass.
        """
        if self.expect_from(0, self.EXAMPLES_MOUNTED, timeout_s=timeout_s):
            return
        tail = self.tail()
        if close_on_failure:
            self.close()
        raise RuntimeError(
            f"/examples was never mounted: no {self.EXAMPLES_MOUNTED.decode()!r} "
            f"within {timeout_s} s\n--- tail ---\n{tail}\n"
        )

    # The app registry's lines (src/services/appreg/appreg.c): its wait for
    # /examples answered, a pass beginning, and the listing a pass ended with;
    # and the workbench's line for each listing it takes.
    APPREG_EXAMPLES_ANSWERED = b"[appreg] mount wait answered: /examples"
    APPREG_PASS_BEGINS = b"[appreg] pass begins"
    APPREG_LISTED = re.compile(rb"\[appreg\] applications: \d+ \(generation (\d+)\)")
    WORKBENCH_LISTED = re.compile(
        rb"\[workbench\] applications: \d+ \(registry generation (\d+)\)"
    )

    def require_examples_listed(
        self,
        timeout_s: int = 90,
        workbench: bool = False,
        close_on_failure: bool = True,
    ) -> int:
        """Wait until the app registry's listing includes /examples, or raise.

        The registry's first pass does not wait for /examples (doc 23), so a
        listing can predate the mount and lack /examples/apps; the mount runs
        one more pass. This waits for the first pass that BEGAN after the
        registry's wait for /examples was answered to end, and returns the
        listing generation it ended with -- 0 without an examples image, when
        there is nothing to wait for. With `workbench`, it also waits until the
        workbench has taken a listing of that generation or later. A test that
        reads the registry (`pkg list`, a describe, an opener lookup) or the
        workbench's list and expects anything under /examples calls this after
        require_prompt.
        """
        if not self._examples_attached:
            return 0
        self.require_examples_mount(
            timeout_s=timeout_s, close_on_failure=close_on_failure
        )

        def fail(what: str) -> None:
            tail = self.tail()
            if close_on_failure:
                self.close()
            raise RuntimeError(f"{what} within {timeout_s} s\n--- tail ---\n{tail}\n")

        if not self.expect_from(0, self.APPREG_EXAMPLES_ANSWERED, timeout_s=timeout_s):
            fail("the app registry's wait for /examples was never answered")
        answered = bytes(self.buf).find(self.APPREG_EXAMPLES_ANSWERED)
        if not self.expect_from(answered, self.APPREG_PASS_BEGINS, timeout_s=timeout_s):
            fail("no registry pass began after /examples was mounted")
        begins = bytes(self.buf).find(self.APPREG_PASS_BEGINS, answered)
        if not self.expect_from(begins, self.APPREG_LISTED, timeout_s=timeout_s):
            fail("the registry pass that began after /examples was mounted never ended")
        generation = int(self.APPREG_LISTED.search(bytes(self.buf), begins).group(1))
        if workbench:
            deadline = time.time() + timeout_s * _TIMEOUT_SCALE
            while not any(
                int(m.group(1)) >= generation
                for m in self.WORKBENCH_LISTED.finditer(bytes(self.buf))
            ):
                if time.time() >= deadline:
                    fail(f"the workbench never took registry generation {generation}")
                self._pump(0.2)
        return generation

    def await_boot_complete(self, timeout_s: Optional[float] = None) -> str:
        """Wait for the supervisor's boot milestone in the kernel log.

        Returns "" once boot is complete, else a sentence naming why not: the
        supervisor's own "boot failed" line, a guest that went away, or the
        deadline. The prompt is not the milestone -- the shell is one boot unit
        among several, and comes up without waiting for the others.
        """
        limit = timeout_s if timeout_s is not None else self.timeout_s
        deadline = time.time() + limit * _TIMEOUT_SCALE
        while True:
            log = self.syslog_tail(1 << 22)
            if self.BOOT_COMPLETE in log:
                return ""
            failed = self.BOOT_FAILED.search(log)
            if failed:
                return failed.group(0)
            if self.proc is not None and self.proc.poll() is not None:
                return "the guest exited before the boot milestone"
            if time.time() >= deadline:
                return (
                    "no boot milestone: the supervisor logged neither "
                    f"{self.BOOT_COMPLETE!r} nor 'boot failed' within {limit} s"
                )
            self._pump(0.25)

    def require_prompt(
        self,
        prompt: bytes = b"wamos> ",
        timeout_s: Optional[float] = None,
        close_on_failure: bool = True,
        boot_complete: bool = True,
    ) -> None:
        """Wait for `prompt`, or raise naming what went wrong instead.

        Raises RuntimeError whose FIRST line is a cause rather than the symptom,
        followed by the stall dump when there is one -- a wedged guest produces no
        further serial output, so what every vCPU is executing is the only thing
        left that can distinguish a spin from a park.

        Closes the session on failure by default: this is nearly always called
        from setUpClass, and a setUpClass that raises never reaches
        tearDownClass, so anything else leaks the QEMU process for the rest of
        the run. Pass close_on_failure=False when the caller keeps the session.

        With boot_complete (the default) the supervisor's boot milestone must
        follow, and a boot it reports as failed raises naming the unit. Pass
        False for a prompt after the boot one, or a boot that has no
        supervisor. A boot with an examples volume attached then waits for
        /examples as well (require_examples_mount): the volume is not needed to
        boot, and its mount may land after the prompt, but the hellos, examples
        and probes the tests run are there.
        """
        if self.expect(prompt, timeout_s=timeout_s):
            if not boot_complete:
                return
            failure = self.await_boot_complete(timeout_s)
            if not failure:
                if self._examples_attached:
                    self.require_examples_mount(close_on_failure=close_on_failure)
                return
            message = f"{failure}\n--- syslog ---\n{self.syslog_tail()}\n"
            if close_on_failure:
                self.close()
            raise RuntimeError(message)
        diagnosis = self.boot_diagnosis()
        dump = ""
        if "panicked" not in diagnosis:
            try:
                dump = self.dump_stall_state("no prompt")
            except Exception:  # a dump must never replace the failure it describes
                dump = ""
        message = f"{diagnosis}\n" f"--- tail ---\n{self.tail()}\n" + (
            f"--- stall ---\n{dump}\n" if dump else ""
        )
        if close_on_failure:
            self.close()
        raise RuntimeError(message)

    def halt(self, timeout_s: float = 30.0) -> Optional[str]:
        """Type `halt` at the CLI and wait for QEMU to exit; None on success,
        otherwise why it failed.

        Typed keys have to reach the shell first (settle): a prompt seen during
        boot is no proof of that, and a command typed before the serial driver
        runs waits unechoed until it does, past the echo deadline when bring-up
        is slow. The power-off follows the shutdown sequence, which
        waits on each participant, so it gets the same budget a test of that
        sequence does rather than a fixed few seconds."""
        if not self.settle():
            return (
                "typed keys never reached the shell (the settle probe was never echoed)"
            )
        mark = self.mark()
        self.send("halt")
        if self.expect_echo(mark, "halt", timeout_s=20) is None:
            return "'halt' was never echoed"
        if not self.wait_for_exit(timeout_s * _TIMEOUT_SCALE):
            return "halt did not power off QEMU"
        return None

    def wait_for_exit(self, timeout_s: float = 5.0) -> bool:
        if not self.proc:
            return True
        deadline = time.time() + timeout_s
        while time.time() < deadline:
            if self.proc.poll() is not None:
                return True
            self._pump(0.2)
        return self.proc.poll() is not None


# A /sys/gfx/pointer value: the pointer's screen position, "x y".
POINTER_VALUE = re.compile(rb"(?m)^(\d+) (\d+)\r?\n")

# Nudged reads in a row that find the pointer unmoved short of where the motion
# sent puts it before GuestPointer takes the read as its position: the rest of
# the motion was dropped (virtio-input), not held.
POINTER_UNMOVED_READS = 3


class GuestPointer:
    """The guest's pointer, moved with QEMU's relative mouse and read back from
    /sys/gfx/pointer, which the compositor renders from its own position when
    the file is opened (docs/architecture/20-graphics-framebuffer-and-compositor.md).

    A relative move is not where the pointer is until the guest says so:

    - QEMU's PS/2 mouse (hw/input/ps2.c) adds every move to the motion it
      holds and turns that into packets of at most 127 counts only when an
      input event syncs it, and only while its 16-byte queue has room. Motion
      past the room stays in QEMU, whatever the guest reads, until the next
      input event. It is never dropped.
    - virtio-input drops a report the guest has no buffer for.
    - QEMU samples the buttons only when it builds a packet: a press and
      release made while the queue is full never reach the guest.

    So GuestPointer keeps where the motion it sent puts the pointer
    (`expected`) and reads the compositor's position back. While the two
    differ, each read is preceded by an empty move, the input event that
    makes QEMU release what it holds. A read that stays short of `expected`
    for POINTER_UNMOVED_READS nudged reads is taken as the position (motion
    was dropped) and corrected from. A click presses only once two reads in a
    row find the pointer on its target with all the motion sent applied, so
    nothing but empty packets can be queued ahead of the press.
    """

    def __init__(self, session: "QemuSession", timeout_s: int = 60):
        self.session = session
        self.timeout_s = timeout_s

    def read(self) -> tuple:
        """The position the compositor has for the pointer, (x, y). Matches only
        a whole line, and waits for the shell's prompt after it, so the next
        command is typed to the shell and not to cat."""
        start = self.session.send_command(
            "cat /sys/gfx/pointer", timeout_s=self.timeout_s
        )
        if not self.session.expect_from(start, POINTER_VALUE, timeout_s=self.timeout_s):
            raise AssertionError(
                "/sys/gfx/pointer was not read\n"
                f"--- tail ---\n{self.session.tail()}\n"
            )
        m = POINTER_VALUE.search(self.session.buf[start:])
        self.session.expect_from(start + m.end(), CLI_PROMPT, timeout_s=self.timeout_s)
        return int(m.group(1)), int(m.group(2))

    def move(self, dx: int, dy: int, step: int = 127) -> None:
        """Send a relative move of (dx, dy) in steps of at most `step` counts;
        (0, 0) sends one empty move. 127 is the most one PS/2 packet carries;
        every step is one virtio-input report, which the guest may drop, so
        fewer steps lose less."""
        mon = self.session.monitor
        while True:
            sx = max(-step, min(step, dx))
            sy = max(-step, min(step, dy))
            mon.hmp(f"mouse_move {sx} {sy}")
            dx -= sx
            dy -= sy
            if not dx and not dy:
                return

    def settle(self, expected: tuple, deadline: float) -> tuple:
        """Read until the pointer is at `expected`, nudging QEMU before each
        read; returns `expected`, or the position the pointer stayed at for
        POINTER_UNMOVED_READS nudged reads short of it. Raises AssertionError
        past `deadline` (time.time())."""
        at = self.read()
        unmoved = 0
        while at != expected:
            if time.time() >= deadline:
                raise AssertionError(
                    f"the pointer is at {at}, not yet at {expected}\n"
                    f"--- tail ---\n{self.session.tail()}\n"
                )
            self.move(0, 0)
            prev, at = at, self.read()
            unmoved = unmoved + 1 if at == prev else 0
            if unmoved >= POINTER_UNMOVED_READS:
                break
        return at

    def move_to(self, x: int, y: int) -> None:
        """Bring the pointer to screen (x, y); returns once two reads in a row
        find it there with all the motion sent applied. Raises AssertionError
        when it is not there within the timeout."""
        deadline = time.time() + self.timeout_s * _TIMEOUT_SCALE
        target = (x, y)
        at = self.read()
        while True:
            if at == target:
                at = self.read()
                if at == target:
                    return
                continue
            if time.time() >= deadline:
                raise AssertionError(
                    f"the pointer stopped at {at}, not at {target}\n"
                    f"--- tail ---\n{self.session.tail()}\n"
                )
            self.move(x - at[0], y - at[1])
            at = self.settle(target, deadline)

    def press(self, button: int = 1) -> None:
        """Click `button` (HMP mask: 1 left, 2 right, 4 middle) where the
        pointer is, held long enough that the press and the release are two
        packets apart and short of the compositor's click limit
        (POINTER_GESTURE_CLICK_TICKS, 400 ms). Call it after move_to, which
        leaves no motion queued ahead of the press."""
        mon = self.session.monitor
        mon.hmp(f"mouse_button {button}")
        self.session._pump(0.15)
        mon.hmp("mouse_button 0")

    def click(self, x: int, y: int, button: int = 1) -> None:
        """Move to (x, y), then press(button)."""
        self.move_to(x, y)
        self.press(button)

    def drag(self, dx: int, dy: int, button: int = 1) -> tuple:
        """Press `button` where the pointer is, move by (dx, dy) with it held,
        and release once the guest has the pointer at the end of the move, or
        where it stopped short of it: motion the guest dropped is sent again
        while the button is held, and a pointer that a resend no longer moves
        is clamped at a screen edge. Returns where it was released. The button
        is released whatever is raised. Call it after move_to, which leaves no
        motion queued ahead of the press, so the press is sampled where the
        pointer was read."""
        deadline = time.time() + self.timeout_s * _TIMEOUT_SCALE
        at = self.read()
        target = (at[0] + dx, at[1] + dy)
        mon = self.session.monitor
        mon.hmp(f"mouse_button {button}")
        try:
            self.move(dx, dy)
            at = self.settle(target, deadline)
            while at != target:
                self.move(target[0] - at[0], target[1] - at[1])
                moved = self.settle(target, deadline)
                if moved == at:
                    break
                at = moved
        finally:
            mon.hmp("mouse_button 0")
        return at


def main():
    parser = argparse.ArgumentParser(description="QEMU test framework smoke run.")
    parser.add_argument("--ovmf-code", default="")
    parser.add_argument("--ovmf-vars", default="")
    parser.add_argument("--esp", default="")
    parser.add_argument("--userfs-image", dest="userfs_image", default="")
    parser.add_argument("--timeout", type=int, default=120)
    parser.add_argument("--smp", type=int, default=1)
    args = parser.parse_args()

    if args.ovmf_code or args.esp:
        userfs = default_userfs_image(args.esp, args.userfs_image)
        cfg = QemuConfig(
            args.ovmf_code, args.ovmf_vars, args.esp, userfs, smp_count=args.smp
        )
    else:
        cfg = default_config()

    with QemuSession(cfg, timeout_s=args.timeout) as session:
        if not session.expect(b"wamos> "):
            return 1
        session.send("halt")
        if not session.wait_for_exit(5):
            sys.stderr.write("FAIL: halt did not power off QEMU\n")
            return 1
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
