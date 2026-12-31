"""The media player (src/utils/player), measured from the card's recording.

player is a libui window that plays a playlist through the audio service:
WAV and the compressed formats (libaudiocodec) as its own stream, MIDI
through the midi service (docs/architecture/39-audio.md, "Music"). It prints
what it does ("player: ..."), which is what the test waits for -- events,
never delays -- and keys reach it as they reach any focused window.

  a playlist      two files on the command line play in order, each to its
                  end, then the playlist ends
  keys            Space pauses and resumes, Right seeks, S stops a long tone
  the chooser     O asks the system file chooser; the path typed there is
                  added and, the player being idle, played, and the keyboard
                  is the player's again once the dialog hides
  MIDI            a Standard MIDI File plays through the midi service to its
                  end (skipped when the build installs no SoundFont)
  the recording   the playlist's two tones are in the recording in order,
                  each at its frequency and length, with no gap between
"""

import os
import re
import sys
import tempfile
import time
import unittest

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
from tests.test_audio_playback import (
    DEVICE_READY,
    cut_underruns,
    left_channel,
    tone_level,
)

PLAYER = "/wasmos/system/utils/player.wap"
SOUNDS = "/wasmos/system/sounds"
# The SoundFont loads on the first song: tens of MB read and converted, slow
# under emulation.
MIDI_TIMEOUT_S = 600


@requires_package("system/drivers/virtio_snd.wap")
@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
@requires_package("system/services/audio.wap", "system/utils/player.wap")
class PlayerTest(unittest.TestCase):
    session = None
    wav_path = None
    keep = False

    @classmethod
    def setUpClass(cls):
        # WASMOS_PLAYER_RECORDING names a path to keep the recording at.
        cls.wav_path = os.environ.get("WASMOS_PLAYER_RECORDING")
        cls.keep = bool(cls.wav_path)
        if not cls.keep:
            fd, cls.wav_path = tempfile.mkstemp(prefix="wasmos-player-", suffix=".wav")
            os.close(fd)
        cfg = default_config()
        # The player is a window: the compositor needs the display device.
        cfg.nographic = False
        cfg.display = "none"
        cfg.extra_args = (
            "-audiodev",
            f"wav,id=snd0,path={cls.wav_path},out.frequency=48000",
            "-device",
            "virtio-sound-pci,audiodev=snd0",
        )
        cls.session = QemuSession(cfg, timeout_s=MIDI_TIMEOUT_S + 300, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=180)
        deadline = time.time() + 90
        while time.time() < deadline:
            if cls.session.expect_from(0, DEVICE_READY, timeout_s=3):
                break
            if DEVICE_READY.decode() in cls.session.syslog_tail(65536):
                break
        else:
            raise AssertionError(f"no audio device stream.\n{cls.session.tail()}")
        # Relative paths keep the command lines short; the player resolves
        # them against the working directory it inherits.
        cls.session.send_command(f"cd {SOUNDS}")

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.close()
        if not cls.keep and cls.wav_path and os.path.exists(cls.wav_path):
            os.unlink(cls.wav_path)

    def _expect(self, start, needle, timeout_s=90):
        """Wait for `needle` (text or a compiled pattern) after `start`; where
        it ends, to wait for what follows it."""
        if isinstance(needle, str):
            needle = re.compile(re.escape(needle.encode()))
        ok = self.session.expect_from(start, needle, timeout_s=timeout_s)
        self.assertTrue(
            ok,
            f"{needle.pattern!r} never arrived.\n--- tail ---\n{self.session.tail()}\n",
        )
        return needle.search(self.session.buf, start).end()

    def _await_chooser(self, start):
        """The chooser logs its lines on the serial console or, as a service,
        in the system log."""
        needle = "[filechooser] open Add to playlist"
        deadline = time.time() + 90
        while time.time() < deadline:
            if self.session.expect_from(start, needle.encode(), timeout_s=3):
                return
            if needle in self.session.syslog_tail(65536):
                return
        self.fail(f"the chooser never opened.\n--- tail ---\n{self.session.tail()}\n")

    def _key(self, qcode):
        self.session.monitor.key_press(qcode)

    def test_a_a_playlist_plays_in_order(self):
        start = self.session.send_command(f"spawn {PLAYER} tone523.ogg tone698.flac")
        self._expect(
            start, "player: playing tone523.ogg (Ogg Vorbis  44100 Hz  stereo)"
        )
        self._expect(start, "player: finished tone523.ogg")
        self._expect(start, "player: playing tone698.flac (FLAC  32000 Hz  mono)")
        self._expect(start, "player: finished tone698.flac")
        self._expect(start, "player: playlist finished")

    def test_b_keys_pause_resume_seek_and_stop(self):
        """The newest window has the keyboard once its first frame is on
        screen: this player."""
        start = self.session.send_command(f"spawn {PLAYER} long440.flac")
        self._expect(start, "player: shown")
        at = self._expect(start, "player: playing long440.flac")
        self._key("spc")
        at = self._expect(at, "player: paused")
        self._key("spc")
        at = self._expect(at, "player: resumed")
        self._key("right")
        at = self._expect(at, re.compile(rb"player: seek \d+ ms"))
        self._key("s")
        self._expect(at, "player: stopped")
        self.assertNotIn(b"player: finished long440.flac", self.session.buf[start:])

    def test_c_a_file_chosen_in_the_chooser_is_added_and_played(self):
        """O opens the system file chooser over the player; the path typed
        there comes back, is added, and plays (the player is idle)."""
        start = self.session.send_command(f"spawn {PLAYER}")
        # A new window takes the keyboard with its first frame on screen;
        # keys sent before that reach the window focused until then, and the
        # first frame would then take the keyboard from the dialog.
        self._expect(start, "player: shown")
        # The chooser can be asked once the player knows its endpoint.
        self._expect(start, "player: chooser ready")
        self._key("o")
        self._await_chooser(start)
        self.session.monitor.type_text(f"{SOUNDS}/tone587.mp3\n", delay_s=0.03)
        at = self._expect(start, f"player: added {SOUNDS}/tone587.mp3")
        at = self._expect(at, "player: playing tone587.mp3 (MP3  44100 Hz  stereo)")
        # The dialog gave the keyboard back to the player when it hid.
        #
        # Regression: review of #541 -- the chooser unlinked its window from
        # the player's before hiding it, so the compositor had no parent to
        # give the focus back to, and the player heard no key until clicked.
        self._key("spc")
        at = self._expect(at, "player: paused")
        self._key("spc")
        at = self._expect(at, "player: resumed")
        self._expect(at, "player: finished tone587.mp3")

    @unittest.skipIf(
        build_config_enabled("WASMOS_MIDI_SOUNDFONT_NONE"),
        "the build installs no SoundFont",
    )
    def test_d_a_midi_file_plays_through_the_midi_service(self):
        start = self.session.send_command(f"spawn {PLAYER} notes.mid")
        at = self._expect(
            start, "player: playing notes.mid (MIDI", timeout_s=MIDI_TIMEOUT_S
        )
        self._expect(at, "player: finished notes.mid", timeout_s=120)

    def test_z_the_playlist_is_in_the_recording(self):
        """The recording holds the playlist's two tones first, in order and
        whole: 523 Hz for a second, then 698 Hz for a second. The player moves
        to the next track without a gap, so the two are one sound; they are
        told apart window by window, by the tone that dominates each. QEMU
        finalises the WAV header when it exits, so the session is halted
        first."""
        assert self.session is not None
        why = self.session.halt()
        self.assertIsNone(why, why)
        self.session.close()
        type(self).session = None
        rate = 48000
        audio, _gaps = cut_underruns(left_channel(self.wav_path))
        window = rate // 25  # 40 ms: 25 Hz apart is told apart
        tones = (440.0, 523.0, 587.0, 698.0)
        runs = []  # [tone, windows]
        for at in range(0, len(audio) - window, window):
            chunk = audio[at : at + window]
            levels = [tone_level(chunk, hz, rate) for hz in tones]
            best = max(range(len(tones)), key=lambda i: levels[i])
            if levels[best] < 16384 * 0.3:
                continue
            if runs and runs[-1][0] == tones[best]:
                runs[-1][1] += 1
            else:
                runs.append([tones[best], 1])
        # A window that straddles two tones can read as a third: runs of one
        # window are seams, not sounds.
        runs = [r for r in runs if r[1] > 1]
        self.assertGreaterEqual(
            len(runs), 2, f"tones heard (Hz, 40 ms windows): {runs}"
        )
        for (hz, count), (name, want_hz) in zip(
            runs, (("tone523.ogg", 523.0), ("tone698.flac", 698.0))
        ):
            self.assertEqual(hz, want_hz, f"{name} is not where it should be: {runs}")
            self.assertLessEqual(
                abs(count - 25), 2, f"{name} lasted {count} windows of 40 ms: {runs}"
            )


if __name__ == "__main__":
    unittest.main()
