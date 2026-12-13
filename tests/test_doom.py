"""Doom (examples/c/doom over libs/doomgeneric) boots, renders and takes keys.

The app is the first gfx client whose every request to the compositor is an
event-loop intent, and the one guest that loads a 28 MiB data file through
libc's stdio. What each stage pins:

  window ready        the bring-up chain of intents -- await the "gfx" name,
                      CREATE_WINDOW, GET_SURFACE_SPEC, the client-owned surface,
                      ATTACH_SURFACE -- completed without a blocking call
  frames presented 1  the engine found its IWAD on the games volume (/games,
                      mounted by the uuid rule), read the WAD directory and the
                      lumps of the title screen, and its first frame composited
  frames presented 35 the game loop keeps running: tics advance against
                      DG_GetTicksMs, DG_SleepMs parks and returns, and each
                      PRESENT is answered before the next frame is copied in
  keys and bindings   each key reaches the window press AND release, by
                      position, and the play bindings are the modern layout:
                      W/S/A/D move and strafe, Space fires, E uses, Shift runs,
                      the arrows turn (Regression: 2026-12-03-doom-fire-ctrl-
                      only: fire was bound to Ctrl alone, and on a macOS host
                      Ctrl+arrow is taken by the desktop, so a player could not
                      fire while turning). Ctrl reaching the window at all pins
                      the vt forwarding modifiers as keys of their own
  fullscreen on/off   Alt+Enter is the port's own hotkey: it never reaches
                      Doom (Alt alone still does, as strafe), and each switch
                      re-attaches a surface at the window's new extent -- a
                      resize retires the old one -- and frames are presented
                      into it
  quit                F10, y quits cleanly: the exit functions run and the port
                      destroys its window (Regression: 2026-12-03-doom-quit-
                      trap: the engine registers G_CheckDemoStatus, which
                      returns a value, as a void exit function; wasm's
                      call_indirect checks the signature, so every quit trapped
                      before the window was torn down)
  saved fullscreen    a Doom started after one that switched to fullscreen
                      comes up in fullscreen: the port's own settings file
                      round-trips (doomgeneric never saves Doom's config)
  grip drag           dragging the window's resize grip re-attaches a surface
                      per step and every retired one is detached and released
                      (Regression: 2026-12-03-doom-grip-resize-leak: a grip drag
                      leaves the retired surface the window's current buffer,
                      so its immediate DETACH was refused BUSY and the surface
                      leaked, with a slot of the shared native mapping pool)
  sound effects       with a sound card attached, the port's sound module
                      (doom_sound.c) opens a stream on the audio service and the
                      attract-mode demo's effects reach the card: QEMU's WAV
                      recording of it holds audible sound in both channels
  music               the title screen's song, converted from MUS and played
                      by the midi service, is in the recording BEFORE the
                      demo's first effect: the music module (doom_sound.c)
                      found the service, opened the song and played it. A
                      build without a SoundFont plays the effects without
                      music, and the port says why
  focus loss          keys held when the window loses focus are released in
                      Doom (Regression: 2026-12-03-doom-stuck-keys-on-focus-
                      loss: releases go to the focused window, so a held W kept
                      the player walking and a held Alt turned the next Enter
                      into a fullscreen toggle)

The games image is attached with snapshot=on: Doom writes its config and
savegames beside the WADs, and a test must not change the fixture.

CI configures without the games image, so the test skips there: start-up takes
minutes under TCG (see the R_Init note below), and building the image
downloads the WAD pack. It runs wherever the tree is
configured with WASMOS_GAMES_IMAGE, the default.
"""

import os
import re
import sys
import struct
import tempfile
import time
import unittest
import wave
from dataclasses import replace

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import (
    QemuSession,
    build_config_enabled,
    default_config,
    requires_package,
)
from tests.test_audio_playback import PLAY

# GAMES_VIRTIO_ADDR in scripts/system/BUILD.py: the slot the run targets give
# the games disk. The /games rule matches the volume's uuid, not the slot, so
# this only has to stay clear of the slots other tests pin (5 and 6).
GAMES_VIRTIO_ADDR = "0x8.0"
# Doom key codes (libs/doomgeneric/doomgeneric/doomkeys.h).
DOOM_KEY_ALT = b"doom=0xb8"
DOOM_KEY_ENTER = b"doom=0x0d"
FULLSCREEN_ON = re.compile(rb"\[doom\] fullscreen on (\d+)x(\d+)\r")


def _games_config(games_image: str):
    cfg = replace(
        default_config(),
        extra_args=(
            "-drive",
            f"file={games_image},format=raw,if=none,snapshot=on,id=games0",
            "-device",
            f"virtio-blk-pci,drive=games0,id=games,addr={GAMES_VIRTIO_ADDR}",
        ),
    )
    cfg.enable_monitor = True
    return cfg


@requires_package("system/drivers/virtio_blk.wap", on=("x86_64",))
class DoomTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        games_image = os.environ.get("WASMOS_GAMES_IMAGE", "")
        if not games_image or not os.path.exists(games_image):
            raise unittest.SkipTest(
                f"no games image at {games_image!r}; the tree was configured "
                "without WASMOS_GAMES_IMAGE"
            )
        cls.session = QemuSession(_games_config(games_image), timeout_s=900, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=180)
        start = cls.session.send_command("spawn /boot/apps/doom -keylog", timeout_s=60)
        cls.started = start

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _expect(self, needle: bytes, timeout_s: float, what: str) -> None:
        if not self.session.expect_from(self.started, needle, timeout_s=timeout_s):
            self.fail(f"{what}\n--- tail ---\n{self.session.tail()}")

    def test_a_window_comes_up_and_frames_are_presented(self):
        self._expect(b"[doom] window ready", 60, "Doom's window never came up")
        # R_Init reads every texture and sprite lump, a seek and a read each.
        # libc's stream buffer serves most from memory: seconds under HVF, but
        # several minutes under TCG, which this budget still allows.
        self._expect(
            b"[doom] frames presented 1\r",
            600,
            "Doom never presented a frame (IWAD not found on /games, or the "
            "engine failed during start-up)",
        )
        self._expect(
            b"[doom] frames presented 35\r", 120, "Doom stopped presenting frames"
        )

    @requires_package(
        "system/drivers/keyboard.wap", "system/drivers/mouse.wap", on=("x86_64",)
    )
    @requires_package("system/drivers/virtio_input.wap", on=("aarch64",))
    def test_b_keys_reach_doom_with_their_bindings(self):
        mon = self.session.monitor
        if mon is None:
            self.skipTest("QMP monitor not connected")
        self._expect(
            b"[doom] frames presented 1\r", 600, "Doom never presented a frame"
        )
        # (QMP qcode, Doom key code, the binding the key triggers in play)
        for qcode, doom_key, action in (
            ("ctrl", 0x9D, None),  # a modifier reaches the window on its own
            ("spc", 0x20, "fire"),
            ("e", 0x65, "use"),
            ("w", 0x77, "forward"),
            ("s", 0x73, "back"),
            ("a", 0x61, "strafe-left"),
            ("d", 0x64, "strafe-right"),
            ("shift", 0xB6, "run"),
            ("up", 0xAD, None),  # an extended key, by scancode
            ("left", 0xAC, "turn-left"),
        ):
            down = f"doom=0x{doom_key:02x} down".encode()
            if action:
                down += f" {action}".encode()
            up = f"doom=0x{doom_key:02x} up".encode()
            mark = self.session.mark()
            mon.key_down(qcode)
            time.sleep(0.2)
            mon.key_up(qcode)
            self._expect_from(mark, down, 10, f"{qcode}: press as {down!r}")
            self._expect_from(mark, up, 10, f"{qcode}: release")

    def _toggle_fullscreen(self, mon) -> int:
        mark = self.session.mark()
        mon.key_down("alt")
        time.sleep(0.1)
        mon.key_press("ret")
        time.sleep(0.1)
        mon.key_up("alt")
        return mark

    @requires_package(
        "system/drivers/keyboard.wap", "system/drivers/mouse.wap", on=("x86_64",)
    )
    @requires_package("system/drivers/virtio_input.wap", on=("aarch64",))
    def test_c_alt_enter_toggles_fullscreen(self):
        mon = self.session.monitor
        if mon is None:
            self.skipTest("QMP monitor not connected")
        self._expect(
            b"[doom] frames presented 1\r", 600, "Doom never presented a frame"
        )

        mark = self._toggle_fullscreen(mon)
        if not self.session.expect_from(mark, FULLSCREEN_ON, timeout_s=30):
            self.fail(
                "Alt+Enter did not switch Doom to fullscreen\n--- tail ---\n"
                f"{self.session.tail()}"
            )
        match = FULLSCREEN_ON.search(self.session.buf[mark:])
        width, height = int(match.group(1)), int(match.group(2))
        self.assertTrue(
            width >= 640 and height >= 400 and (width, height) != (640, 400),
            f"fullscreen extent {width}x{height} is not the display's",
        )
        self._expect_from(
            mark,
            f"[doom] presenting {width}x{height}\r".encode(),
            30,
            "no frame was presented into the fullscreen surface",
        )
        self._expect_from(mark, DOOM_KEY_ALT + b" down", 10, "Alt never reached Doom")
        self.assertNotIn(
            DOOM_KEY_ENTER,
            self.session.buf[mark:],
            "the Enter of the Alt+Enter hotkey reached Doom",
        )

        mark = self._toggle_fullscreen(mon)
        self._expect_from(
            mark, b"[doom] fullscreen off\r", 30, "Alt+Enter did not leave fullscreen"
        )
        self._expect_from(
            mark,
            b"[doom] presenting 640x400\r",
            30,
            "no frame was presented after leaving fullscreen",
        )
        self.assertNotIn(
            DOOM_KEY_ENTER,
            self.session.buf[mark:],
            "the Enter of the Alt+Enter hotkey reached Doom",
        )

    def _spawn_doom(self, args: str = "") -> int:
        """Start another Doom; its window takes focus on its first frame. The
        first instance keeps running unfocused, so markers are matched from
        the returned mark on."""
        mark = self.session.mark()
        self.session.send_command(
            f"spawn /boot/apps/doom -keylog {args}".strip(), timeout_s=60
        )
        self._expect_from(
            mark, b"[doom] frames presented 1\r", 600, "Doom never presented a frame"
        )
        return mark

    def _quit(self, mon, menu_open: bool) -> None:
        """F10, y. Doom ignores its F-keys while the menu is open, and any key
        pressed during the title loop opens it."""
        mark = self.session.mark()
        if menu_open:
            mon.key_press("esc")
            time.sleep(1)
        mon.key_press("f10")
        time.sleep(1)
        mon.key_press("y")
        self._expect_from(mark, b"[doom] exit frames", 60, "Doom did not quit")

    @requires_package(
        "system/drivers/keyboard.wap", "system/drivers/mouse.wap", on=("x86_64",)
    )
    @requires_package("system/drivers/virtio_input.wap", on=("aarch64",))
    def test_d_quit_and_the_saved_fullscreen_choice(self):
        mon = self.session.monitor
        if mon is None:
            self.skipTest("QMP monitor not connected")
        self._expect(
            b"[doom] frames presented 1\r", 600, "Doom never presented a frame"
        )
        mark = self._spawn_doom()
        self._toggle_fullscreen(mon)
        self._expect_from(mark, FULLSCREEN_ON, 30, "Alt+Enter did not switch")
        self._quit(mon, menu_open=True)

        mark = self._spawn_doom()
        self._expect_from(
            mark,
            FULLSCREEN_ON,
            30,
            "a Doom started after quitting in fullscreen came up windowed",
        )
        self._quit(mon, menu_open=False)

    def _centred_doom(self, mon):
        """A fresh Doom, which opens centred on the display, switched to
        fullscreen and back, which restores it there. -window: test_d leaves
        the saved choice at fullscreen.
        Returns (mark, display width, display height)."""
        mark = self._spawn_doom("-window")
        self._toggle_fullscreen(mon)
        self._expect_from(mark, FULLSCREEN_ON, 30, "Alt+Enter did not switch")
        match = FULLSCREEN_ON.search(self.session.buf[mark:])
        off = self._toggle_fullscreen(mon)
        self._expect_from(
            off, b"[doom] presenting 640x400\r", 30, "fullscreen off never presented"
        )
        return mark, int(match.group(1)), int(match.group(2))

    def _move_pointer(self, mon, dx: int, dy: int, step: int = 16) -> None:
        while dx or dy:
            sx = max(-step, min(step, dx))
            sy = max(-step, min(step, dy))
            mon.hmp(f"mouse_move {sx} {sy}")
            dx -= sx
            dy -= sy
            time.sleep(0.02)

    @requires_package(
        "system/drivers/keyboard.wap", "system/drivers/mouse.wap", on=("x86_64",)
    )
    @requires_package("system/drivers/virtio_input.wap", on=("aarch64",))
    def test_e_grip_drag_releases_every_retired_surface(self):
        mon = self.session.monitor
        if mon is None:
            self.skipTest("QMP monitor not connected")
        self._expect(
            b"[doom] frames presented 1\r", 600, "Doom never presented a frame"
        )
        _, display_w, display_h = self._centred_doom(mon)
        # The centred window's outer rect: 640x400 content plus a 1 px border
        # and a 24 px title bar (gfx_compositor.zig CHROME_*); the resize grip
        # is its bottom-right 12x12 corner.
        grip_x = (display_w - 640) // 2 + 642 - 6
        grip_y = (display_h - 400) // 2 + 425 - 6
        mark = self.session.mark()
        self._move_pointer(mon, -4096, -4096, step=256)  # clamps to (0, 0)
        self._move_pointer(mon, grip_x, grip_y)
        time.sleep(0.3)
        mon.hmp("mouse_button 1")
        time.sleep(0.2)
        self._move_pointer(mon, -100, -60)
        time.sleep(0.3)
        mon.hmp("mouse_button 0")
        if not self.session.expect_from(
            mark, re.compile(rb"\[doom\] presenting (?!640x400)\d+x\d+\r"), 15
        ):
            self.fail(f"the grip drag never resized Doom\n{self.session.tail()}")
        time.sleep(1)
        self._quit(mon, menu_open=True)
        self.assertNotIn(
            b"surface detach failed",
            self.session.buf[mark:],
            "a retired surface was refused its detach and leaked",
        )
        self.assertIn(
            b"retired=0\r",
            self.session.buf[mark:],
            "Doom exited still holding retired surfaces",
        )

    @requires_package(
        "system/drivers/keyboard.wap", "system/drivers/mouse.wap", on=("x86_64",)
    )
    @requires_package("system/drivers/virtio_input.wap", on=("aarch64",))
    def test_f_focus_loss_releases_held_keys(self):
        mon = self.session.monitor
        if mon is None:
            self.skipTest("QMP monitor not connected")
        self._expect(
            b"[doom] frames presented 1\r", 600, "Doom never presented a frame"
        )
        self._spawn_doom()
        mon.key_down("w")
        mon.key_down("alt")
        time.sleep(0.3)
        # A second Doom takes focus on its first frame. Nothing has been
        # released yet, so a release logged now is the first Doom's own.
        mark = self._spawn_doom()
        try:
            self._expect_from(
                mark, b"doom=0x77 up", 15, "a held W stayed down after focus loss"
            )
            self._expect_from(
                mark, b"doom=0xb8 up", 15, "a held Alt stayed down after focus loss"
            )
        finally:
            mon.key_up("alt")
            mon.key_up("w")

    def _expect_from(self, mark: int, needle: bytes, timeout_s: float, what: str):
        if not self.session.expect_from(mark, needle, timeout_s=timeout_s):
            self.fail(f"{what}\n--- tail ---\n{self.session.tail()}")


# What the audio service logs once it has adopted a card, the port once its
# effects stream runs, once the midi service plays its first song, once the OPL
# music stream runs, and at the demo's first sound effect.
AUDIO_DEVICE_READY = b"[audio] device stream open"
DOOM_SOUND_RUNNING = b"[doom] sound stream running"
# Songs are numbered in the order Doom registers them; the title's is the first.
DOOM_TITLE_MUSIC = b"[doom] music: playing song 1 "
DOOM_NO_SOUNDFONT = b"[doom] music: the midi service has no SoundFont"
DOOM_MUSIC_OPL = b"[doom] music: playing through the OPL emulation"
DOOM_OPL_RUNNING = b"[doom] music: OPL stream running"
DOOM_FIRST_EFFECT = b"[doom] sound: first effect"
# QEMU's wav backend writes a 44-byte RIFF header, then S16LE stereo frames.
WAV_HEADER_BYTES = 44
WAV_FRAME_BYTES = 4
WAV_RATE = 48000
# What the card must have played after the first effect before the recording
# is measured: the demo's opening seconds, its shots and doors.
AFTER_EFFECT_SECONDS = 10


class _DoomSound:
    """Doom's music and sound effects reach the sound card.

    The attract-mode demo starts on its own after the title screen and fires,
    opens doors and kills monsters within seconds, so no key is needed. The
    effects are mixed by the port and played through the audio service; QEMU
    records the card to a WAV file. What is pinned is that sound arrives --
    audible, in both channels, at a level that is neither a trickle nor
    clipping noise -- not its exact content, which depends on the demo's
    timing under emulation.

    Music comes first: the title screen's song plays for seconds before the
    demo starts, and no effect plays before the demo. When the port logs its
    first effect, the recording so far -- QEMU appends to the WAV file as the
    card plays -- can hold nothing but music, so the length of the file at that
    moment cuts the recording into a music-only head and the rest.

    A variant names the music backend: `DOOM_ARGS` for Doom's command line,
    `_prepare_music` for what the backend needs before Doom starts, and
    `_check_music_log` for what the port must have logged by the first
    effect; `_head_has_music` says whether the head must be audible.
    """

    DOOM_ARGS = ""
    session = None
    wav_path = None
    keep = False

    @classmethod
    def setUpClass(cls):
        games_image = os.environ.get("WASMOS_GAMES_IMAGE", "")
        if not games_image or not os.path.exists(games_image):
            raise unittest.SkipTest(
                f"no games image at {games_image!r}; the tree was configured "
                "without WASMOS_GAMES_IMAGE"
            )
        # WASMOS_AUDIO_RECORDING names a path to keep the recordings at; each
        # variant inserts its class name before the extension.
        keep_at = os.environ.get("WASMOS_AUDIO_RECORDING", "")
        cls.keep = bool(keep_at)
        if cls.keep:
            stem, ext = os.path.splitext(keep_at)
            cls.wav_path = f"{stem}-{cls.__name__}{ext or '.wav'}"
        else:
            fd, cls.wav_path = tempfile.mkstemp(prefix="wasmos-doom-", suffix=".wav")
            os.close(fd)
        cfg = _games_config(games_image)
        cfg = replace(
            cfg,
            extra_args=cfg.extra_args
            + (
                "-audiodev",
                f"wav,id=snd0,path={cls.wav_path},out.frequency={WAV_RATE}",
                "-device",
                "virtio-sound-pci,audiodev=snd0",
            ),
        )
        cls.session = QemuSession(cfg, timeout_s=900, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=180)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.close()
        if not cls.keep and cls.wav_path and os.path.exists(cls.wav_path):
            os.unlink(cls.wav_path)

    def _prepare_music(self):
        pass

    def _check_music_log(self, log, effect_at):
        raise NotImplementedError

    def _head_has_music(self):
        return True

    def _await_recorded(self, frames, timeout_s):
        """Wait until the recording holds `frames` frames: the card has played
        them. A recording that stops growing fails the test at `timeout_s`."""
        want = WAV_HEADER_BYTES + frames * WAV_FRAME_BYTES
        deadline = time.time() + timeout_s
        while os.path.getsize(self.wav_path) < want:
            if time.time() > deadline:
                self.fail(
                    f"the card played {os.path.getsize(self.wav_path)} bytes, "
                    f"not {want}\n--- tail ---\n{self.session.tail()}"
                )
            # Keep reading the console while the card plays.
            self.session._pump(0.5)

    def test_the_demo_is_heard(self):
        assert self.session is not None
        deadline = time.time() + 90
        while not (
            self.session.expect_from(0, AUDIO_DEVICE_READY, timeout_s=3)
            or AUDIO_DEVICE_READY.decode() in self.session.syslog_tail(65536)
        ):
            if time.time() > deadline:
                self.fail(
                    f"the audio service never opened its device stream\n{self.session.tail()}"
                )
        self._prepare_music()
        start = self.session.send_command(
            f"spawn /boot/apps/doom {self.DOOM_ARGS}".strip(), timeout_s=60
        )
        self.assertTrue(
            self.session.expect_from(start, DOOM_SOUND_RUNNING, timeout_s=600),
            f"Doom's sound stream never ran\n--- tail ---\n{self.session.tail()}",
        )
        # The stream opens early in start-up, minutes before the first frame
        # under TCG (R_Init), and the demo's first effect follows the title
        # screen. The port logs that effect; the mixer then needs the game to
        # keep running to put it, and what follows, into the ring.
        self.assertTrue(
            self.session.expect_from(start, DOOM_FIRST_EFFECT, timeout_s=900),
            f"Doom never started a sound effect\n--- tail ---\n{self.session.tail()}",
        )
        # Taken as soon as the harness sees the marker. The port logs the
        # effect before mixing it, so the head holds music only, apart from
        # what the card plays during the harness's read latency (a fraction of
        # a second, against the half second of music required below); the
        # marker order checked next is what pins music before effects.
        head_bytes = os.path.getsize(self.wav_path)
        log = bytes(self.session.buf[start:])
        effect_at = log.find(DOOM_FIRST_EFFECT)
        self._check_music_log(log, effect_at)
        head_frames = max(0, head_bytes - WAV_HEADER_BYTES) // WAV_FRAME_BYTES
        self._await_recorded(
            head_frames + AFTER_EFFECT_SECONDS * WAV_RATE, timeout_s=600
        )
        why = self.session.halt()
        self.assertIsNone(why, why)
        self.session.close()
        type(self).session = None

        with wave.open(self.wav_path, "rb") as w:
            rate, channels = w.getframerate(), w.getnchannels()
            raw = w.readframes(w.getnframes())
        self.assertEqual((rate, channels), (WAV_RATE, 2))
        samples = struct.unpack_from(f"<{len(raw) // 2}h", raw)
        head = samples[: 2 * head_frames]
        music_frames = sum(
            1
            for i in range(0, len(head), 2)
            if abs(head[i]) > 512 or abs(head[i + 1]) > 512
        )
        if self._head_has_music():
            # Half a second of the title song, of the seconds it plays; the
            # rest of the head is start-up silence.
            self.assertGreater(
                music_frames,
                rate // 2,
                f"audible frames before the first effect: {music_frames} of {head_frames}",
            )
        left, right = samples[0::2], samples[1::2]
        audible_left = sum(1 for v in left if abs(v) > 512)
        audible_right = sum(1 for v in right if abs(v) > 512)
        clipped = sum(1 for v in samples if v in (32767, -32768))
        audible = audible_left + audible_right
        # Half a second of audible sound per channel is well under what one
        # shotgun blast and a door give; a silent card gives none.
        self.assertGreater(
            audible_left, rate // 2, f"left audible frames: {audible_left}"
        )
        self.assertGreater(
            audible_right, rate // 2, f"right audible frames: {audible_right}"
        )
        # Against the audible samples: start-up silence (minutes under TCG)
        # and underruns must not dilute a clipped mix into a passing ratio.
        self.assertLess(
            clipped, audible // 100, f"clipped samples: {clipped} of {audible} audible"
        )


@requires_package("system/drivers/virtio_snd.wap")
@requires_package("system/drivers/virtio_blk.wap", on=("x86_64",))
@requires_package("system/services/audio.wap", "system/services/midi.wap")
class DoomSoundTest(_DoomSound, unittest.TestCase):
    """Music through the midi service (`-music midi`).

    The midi service loads its SoundFont on the first song it is given, which
    under TCG takes far longer than the title screen shows. The test plays an
    empty song before starting Doom so the font is loaded, and the title song
    starts while the title is up.
    """

    DOOM_ARGS = "-music midi"

    def _has_soundfont(self):
        return not build_config_enabled("WASMOS_MIDI_SOUNDFONT_NONE")

    def _prepare_music(self):
        if not self._has_soundfont():
            return
        loaded = self.session.send_command(f"{PLAY} /boot/system/sounds/empty.mid")
        done = re.compile(rb"play: (done|.*\(-?\d+\))")
        self.assertTrue(
            self.session.expect_from(loaded, done, timeout_s=600)
            and b"play: done" in self.session.buf[loaded:],
            f"the midi service did not play the empty song\n{self.session.tail()}",
        )

    def _check_music_log(self, log, effect_at):
        if self._has_soundfont():
            music_at = log.find(DOOM_TITLE_MUSIC)
            self.assertTrue(
                0 <= music_at < effect_at,
                f"the title music did not play before the first effect\n"
                f"--- tail ---\n{self.session.tail()}",
            )
        else:
            self.assertIn(DOOM_NO_SOUNDFONT, log)

    def _head_has_music(self):
        return self._has_soundfont()


@requires_package("system/drivers/virtio_snd.wap")
@requires_package("system/drivers/virtio_blk.wap", on=("x86_64",))
@requires_package("system/services/audio.wap")
class DoomOplSoundTest(_DoomSound, unittest.TestCase):
    """Music through the OPL emulation, Doom's default: its music device is the
    Sound Blaster unless configured otherwise, so Doom starts with no argument.
    chocolate-doom's OPL driver plays the WAD's GENMIDI instruments on
    Nuked-OPL3 into the port's own music stream (examples/c/doom/doom_opl.c).
    No SoundFont is involved, so nothing is loaded before Doom starts.

    OPL music renders in real time only under WARP; a wasm3 kernel plays the
    OPL device through the midi service, so the test needs a WARP tree."""

    @classmethod
    def setUpClass(cls):
        if build_config_enabled("WASMOS_WASM_RUNTIME_WASM3"):
            raise unittest.SkipTest(
                "OPL music needs WARP; wasm3 plays it through the midi service"
            )
        super().setUpClass()

    def _check_music_log(self, log, effect_at):
        self.assertIn(
            DOOM_MUSIC_OPL, log, f"Doom did not choose OPL music\n{self.session.tail()}"
        )
        running_at = log.find(DOOM_OPL_RUNNING)
        self.assertTrue(
            0 <= running_at < effect_at,
            f"the OPL music stream did not run before the first effect\n"
            f"--- tail ---\n{self.session.tail()}",
        )


if __name__ == "__main__":
    unittest.main()
