"""General MIDI through the midi service, measured from the card's recording.

`play /boot/system/sounds/notes.mid` hands the midi service a Standard MIDI
File (src/utils/play/make_notes_mid.py): General MIDI flute, A4 for 500 ms,
then A5 from the moment A4 ends. The service plays it with the system's
SoundFont (/boot/system/sounds/gm.sf2) through an audio stream of its own
(docs/architecture/39-audio.md, "Music"), and QEMU records what the card plays.

The recording must hold the song at its pitches and its timing: 440 Hz first,
880 Hz taking over 500 ms after the song's first sound. The service renders on
the audio service's space announcements and counts time in frames rendered,
so the timing holds however slowly the guest runs; underrun silence (exact
zeros the card played for an empty period) is cut before measuring, as in
test_audio_playback.

Skipped when the build installs no SoundFont (WASMOS_MIDI_SOUNDFONT_NONE).

Run it under both runtimes.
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
    PLAY,
    cut_underruns,
    left_channel,
    tone_level,
)

SONG = "/boot/system/sounds/notes.mid"
# The SoundFont loads on the first song: tens of MB read and converted, slow
# under emulation.
PLAY_TIMEOUT_S = 600
# Where A5 takes over from A4, after the song's first sound.
NOTE_S = 0.5
WINDOW_S = 0.02


@requires_package("system/drivers/virtio_snd.wap")
@unittest.skipIf(
    build_config_enabled("WASMOS_MIDI_SOUNDFONT_NONE"),
    "the build installs no SoundFont",
)
@requires_package("system/services/audio.wap", "system/services/midi.wap")
class MidiPlaybackTest(unittest.TestCase):
    session = None
    wav_path = None

    @classmethod
    def setUpClass(cls):
        cls.wav_path = os.environ.get("WASMOS_MIDI_RECORDING")
        cls.keep = bool(cls.wav_path)
        if not cls.keep:
            fd, cls.wav_path = tempfile.mkstemp(prefix="wasmos-midi-", suffix=".wav")
            os.close(fd)
        cfg = default_config()
        cfg.extra_args = (
            "-audiodev",
            f"wav,id=snd0,path={cls.wav_path},out.frequency=48000",
            "-device",
            "virtio-sound-pci,audiodev=snd0",
        )
        cls.session = QemuSession(cfg, timeout_s=PLAY_TIMEOUT_S + 180, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        deadline = time.time() + 90
        while time.time() < deadline:
            if cls.session.expect_from(0, DEVICE_READY, timeout_s=3):
                return
            if DEVICE_READY.decode() in cls.session.syslog_tail(65536):
                return
        raise AssertionError(
            f"the audio service never opened its device stream.\n"
            f"--- tail ---\n{cls.session.tail()}\n"
        )

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.close()
        if not cls.keep and cls.wav_path and os.path.exists(cls.wav_path):
            os.unlink(cls.wav_path)

    def test_a_the_song_plays_to_its_end(self):
        """play reads the file, the midi service loads its SoundFont and plays
        the song, and play exits once the service announces its end."""
        start = self.session.send_command(f"{PLAY} {SONG}")
        done = re.compile(rb"play: (done|.*\(-?\d+\))")
        ok = self.session.expect_from(start, done, timeout_s=PLAY_TIMEOUT_S)
        out = self.session.buf[start:]
        self.assertTrue(
            ok and b"play: done" in out,
            f"play did not finish the song.\n--- tail ---\n{self.session.tail()}\n"
            f"--- syslog ---\n{self.session.syslog_tail()}\n",
        )
        self.assertIn(b"play: MIDI file", out)

    def test_a_z_a_song_with_nothing_to_play_ends(self):
        """A song with a program change and no notes renders no frame, so the
        audio service never announces space for it; it must end all the same.

        Regression: #494 review -- the end of a song was noticed only on a
        space announcement, so a song that rendered nothing never ended and
        `play` waited for it forever.
        """
        start = self.session.send_command(f"{PLAY} /boot/system/sounds/empty.mid")
        done = re.compile(rb"play: (done|.*\(-?\d+\))")
        ok = self.session.expect_from(start, done, timeout_s=120)
        self.assertTrue(
            ok and b"play: done" in self.session.buf[start:],
            f"play never saw the empty song end.\n--- tail ---\n{self.session.tail()}\n",
        )

    def test_a_z_z_a_song_started_part_way_plays_from_there(self):
        """`play --start 500` seeks the song before playing it
        (MIDI_IPC_SEEK_REQ): A5's note starts exactly there, A4's before it,
        so only A5 is heard (measured in test_b)."""
        start = self.session.send_command(f"{PLAY} --start 500 {SONG}")
        done = re.compile(rb"play: (done|.*\(-?\d+\))")
        ok = self.session.expect_from(start, done, timeout_s=PLAY_TIMEOUT_S)
        self.assertTrue(
            ok and b"play: done" in self.session.buf[start:],
            f"play did not finish the song from 500 ms.\n--- tail ---\n{self.session.tail()}\n",
        )

    def test_b_the_card_played_the_notes_in_time(self):
        """A4, then A5 500 ms after the song's first sound, each in tune: more
        energy at its own pitch than a semitone to either side."""
        assert self.session is not None
        why = self.session.halt()
        self.assertIsNone(why, why)
        self.session.close()
        type(self).session = None

        rate = 48000
        audio, _gaps = cut_underruns(left_channel(self.wav_path))
        loud = [i for i, v in enumerate(audio) if abs(v) > 300]
        self.assertTrue(loud, "the recording is silent")
        first = loud[0]
        window = int(rate * WINDOW_S)

        def dominant(at):
            chunk = audio[at : at + window]
            return tone_level(chunk, 440, rate), tone_level(chunk, 880, rate)

        takeover = None
        at = first
        while at + window < len(audio):
            low, high = dominant(at)
            if high > 2 * low and high > 200:
                takeover = at
                break
            at += window // 4
        self.assertIsNotNone(takeover, "880 Hz never took over from 440 Hz")
        seconds = (takeover - first) / rate
        self.assertLess(
            abs(seconds - NOTE_S),
            0.02,
            f"A5 took over {seconds:.3f} s after the song's first sound",
        )

        semitone = 2 ** (1 / 12)
        for hz, centre in (
            (440, first + int(0.25 * rate)),
            (880, takeover + int(0.2 * rate)),
        ):
            chunk = audio[centre : centre + int(0.1 * rate)]
            at_note = tone_level(chunk, hz, rate)
            self.assertGreater(
                at_note, 2 * tone_level(chunk, hz * semitone, rate), f"{hz} Hz is sharp"
            )
            self.assertGreater(
                at_note, 2 * tone_level(chunk, hz / semitone, rate), f"{hz} Hz is flat"
            )

        # The song played from 500 ms is the recording's last sound, after
        # the silence between the commands. That silence is exact zeros, which
        # cut_underruns removes, so it is found in the uncut recording: A5
        # from the song's first frame, no A4 in it.
        raw = left_channel(self.wav_path)
        raw_loud = [i for i, v in enumerate(raw) if abs(v) > 300]
        gap = rate // 5
        begin = raw_loud[-1]
        for i in reversed(raw_loud):
            if begin - i > gap:
                break
            begin = i
        self.assertGreater(
            begin, raw_loud[0] + rate, "no second song after the full one"
        )
        chunk = raw[begin : begin + int(0.1 * rate)]
        a5, a4 = tone_level(chunk, 880, rate), tone_level(chunk, 440, rate)
        self.assertGreater(
            a5, 4 * a4, f"the song from 500 ms starts with A5 {a5:.0f} vs A4 {a4:.0f}"
        )


if __name__ == "__main__":
    unittest.main()
