"""Compressed audio through `play`'s decoders, measured from the card's recording.

`play` picks a decoder by a file's first bytes and decodes it with
libaudiocodec (src/libaudiocodec: stb_vorbis, dr_mp3, dr_flac) into an audio
stream rendered on the service's space announcements
(docs/architecture/39-audio.md, "Music"). The test plays one tone per format,
each a sine at half scale for one second -- Ogg Vorbis at 523 Hz and MP3 at
587 Hz (stereo, 44.1 kHz), FLAC at 698 Hz (mono, 32 kHz) -- and QEMU records
what the card plays. Each tone then plays again from a start position
(`play --start`, a decoder seek), which must leave exactly the rest of it.
The recording must hold the six stretches in order, each at its frequency,
length and level: a decoder that drops or repeats frames, a wrong rate or
channel count, a seek that lands elsewhere, or a stream that ends early all
show up as a measurable difference. Underrun silence is cut before measuring, as in
test_audio_playback: under emulation the decoder can run slower than real
time, which is a timing matter, not a content one.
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

from qemu_test_framework import QemuSession, default_config, requires_package
from tests.test_audio_playback import DEVICE_READY, PLAY, segments

SOUNDS = "/wasmos/system/sounds"
# What play is run on, in order: (file, --start in ms, what play reports for
# it, frequency, length in seconds). Each tone plays whole, then each again
# from a start position, which seeks its decoder before the first frame.
TONES = (
    ("tone523.ogg", 0, b"play: Ogg Vorbis, 44100 Hz, 2 channel(s)", 523.0, 1.0),
    ("tone587.mp3", 0, b"play: MP3, 44100 Hz, 2 channel(s)", 587.0, 1.0),
    ("tone698.flac", 0, b"play: FLAC, 32000 Hz, 1 channel(s)", 698.0, 1.0),
    ("tone523.ogg", 250, b"play: Ogg Vorbis, 44100 Hz, 2 channel(s)", 523.0, 0.75),
    ("tone587.mp3", 500, b"play: MP3, 44100 Hz, 2 channel(s)", 587.0, 0.5),
    ("tone698.flac", 750, b"play: FLAC, 32000 Hz, 1 channel(s)", 698.0, 0.25),
)
# What a half-scale tone reads as in a virtio-snd recording.
LEVEL = 16384
# Silence the test leaves between two plays once the first has drained:
# several times segments()' 50 ms split, so host scheduling jitter cannot
# close the gap.
SEPARATION_S = 0.25
# abi/errors.yaml: audio_codec is domain 31 and UNKNOWN_FORMAT its code 1; a
# packed code is -((domain << 16) | code).
AUDIO_CODEC_UNKNOWN_FORMAT = -((31 << 16) | 1)


@requires_package("system/drivers/virtio_snd.wap")
@requires_package("system/services/audio.wap")
class DecoderPlaybackTest(unittest.TestCase):
    session = None
    wav_path = None
    keep = False

    @classmethod
    def setUpClass(cls):
        # WASMOS_DECODER_RECORDING names a path to keep the recording at.
        cls.wav_path = os.environ.get("WASMOS_DECODER_RECORDING")
        cls.keep = bool(cls.wav_path)
        if not cls.keep:
            fd, cls.wav_path = tempfile.mkstemp(
                prefix="wasmos-decoders-", suffix=".wav"
            )
            os.close(fd)
        cfg = default_config()
        cfg.extra_args = (
            "-audiodev",
            f"wav,id=snd0,path={cls.wav_path},out.frequency=48000",
            "-device",
            "virtio-sound-pci,audiodev=snd0",
        )
        cls.session = QemuSession(cfg, timeout_s=300, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        cls.session.require_boot_mount()
        # The prompt does not wait for the card: the driver registers on its
        # own schedule (see test_audio_playback). Kernel-log lines can be
        # missing from the serial console, so the syslog is consulted too.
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

    def _play(self, args):
        """Run play to its last line; the output from the command on."""
        assert self.session is not None
        start = self.session.send_command(f"{PLAY} {args}")
        ok = self.session.expect_from(
            start, re.compile(rb"play: (done|.*\(-?\d+\))"), timeout_s=120
        )
        self.assertTrue(
            ok, f"play never finished.\n--- tail ---\n{self.session.tail()}\n"
        )
        return self.session.buf[start:]

    def test_a_each_format_plays(self):
        """Each file is recognised by its first bytes, decoded at its own rate
        and channel count, and played to its last frame -- from its start, or
        from where `--start` put the decoder."""
        for name, start_ms, report, _hz, seconds in TONES:
            with self.subTest(name=name, start_ms=start_ms):
                args = f"--start {start_ms} " if start_ms else ""
                out = self._play(f"{args}{SOUNDS}/{name}")
                self.assertIn(
                    b"play: done",
                    out,
                    f"play failed.\n--- tail ---\n{self.session.tail()}\n"
                    f"--- syslog ---\n{self.session.syslog_tail()}\n",
                )
                self.assertIn(report, out)
                rate = int(re.search(rb", (\d+) Hz,", report).group(1))
                m = re.search(rb"play: wrote (\d+) frames", out)
                self.assertIsNotNone(m, f"no position report.\n{self.session.tail()}")
                self.assertEqual(int(m.group(1)), round(rate * seconds))
                self._let_the_card_drain(out, rate)

    def _let_the_card_drain(self, out, rate):
        """Wait out the frames play left in flight, plus SEPARATION_S.

        play exits with its last frames still queued on the card (its "in
        flight" count; about 40 ms, docs/architecture/39-audio.md "Position
        and Latency"), and segments() splits two tones only on 50 ms of
        silence. The next play started at once can begin within that, and the
        two tones read as one stretch (#1306). The card renders in real time,
        so a host-side wait is what separates them in the recording."""
        m = re.search(rb"in flight (\d+)", out)
        in_flight_s = int(m.group(1)) / rate if m else 0.0
        time.sleep(in_flight_s + SEPARATION_S)

    def test_b_a_file_of_no_known_format_is_refused(self):
        """A file that is neither WAV, MIDI nor a compressed format play
        decodes -- here the boot volume's startup.nsh, a text file every image
        carries -- is refused with AUDIO_CODEC.UNKNOWN_FORMAT before any stream
        is opened."""
        out = self._play("/boot/startup.nsh")
        m = re.search(rb"play: not a playable [^\n]*\((-?\d+)\)", out)
        self.assertIsNotNone(m, f"play did not refuse the file.\n{self.session.tail()}")
        self.assertEqual(int(m.group(1)), AUDIO_CODEC_UNKNOWN_FORMAT)

    def test_c_the_card_played_every_tone_unchanged(self):
        """The recording holds the tones in order, each at its frequency,
        length and level; a tone started part way in lasts only what was left
        of it. QEMU finalises the WAV header when it exits, so the session is
        halted first."""
        assert self.session is not None
        why = self.session.halt()
        self.assertIsNone(why, why)
        self.session.close()
        type(self).session = None

        rate, channels, spans = segments(self.wav_path)
        self.assertEqual((rate, channels), (48000, 2))
        self.assertEqual(len(spans), len(TONES), f"audible stretches: {spans}")
        for (seconds, freq, peak, _gaps, _first, _last), (
            name,
            _start,
            _r,
            want_hz,
            want_s,
        ) in zip(spans, TONES):
            self.assertLess(
                abs(seconds - want_s), 0.005, f"{name} lasted {seconds:.3f} s"
            )
            self.assertLess(
                abs(freq - want_hz), want_hz * 0.01, f"{name}: measured {freq:.1f} Hz"
            )
            self.assertLess(
                abs(peak - LEVEL),
                LEVEL // 10,
                f"{name} peaks at {peak}, expected {LEVEL}",
            )


if __name__ == "__main__":
    unittest.main()
