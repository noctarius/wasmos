"""PCM playback through the audio service on a virtio-snd card.

`play` opens a stream on the audio service, which mixes it into the device
stream of the virtio-snd driver (docs/architecture/39-audio.md). QEMU records
what the card plays: `-audiodev wav` writes a host WAV file, and that file is
the oracle. The test plays a known tone and checks the recording's frequency,
length and level, so a wrong format, a resampling slip, a dropped period or a
stream that never started all show up as a measurable difference.

CI runs it under WARP (the audio battery is not in wasm3's compatibility
tier); run it under wasm3 by hand when a change touches that runtime.
"""

import math
import os
import re
import struct
import sys
import tempfile
import time
import unittest
import wave

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import (
    QemuSession,
    default_config,
    guest_arch,
    requires_package,
)

PLAY = "/boot/system/utils/play.wap"
# What the audio service logs once it has adopted a card.
DEVICE_READY = b"[audio] device stream open"


# A run of exact zeros this long inside a tone is underrun silence the driver
# played, not part of the tone: a sine at half scale is never exactly zero for
# more than a sample or two.
UNDERRUN_RUN = 16


def cut_underruns(samples):
    """`samples` without its runs of UNDERRUN_RUN or more exact zeros, and how
    many such runs there were."""
    kept, run, gaps = [], [], 0
    for v in samples:
        if v == 0:
            run.append(v)
            continue
        if len(run) >= UNDERRUN_RUN:
            gaps += 1
        else:
            kept.extend(run)
        run = []
        kept.append(v)
    return kept, gaps


def measure(left, first, last, rate):
    """(seconds, frequency_hz, peak, underrun_runs, first, last) of the
    stretch left[first..last], with its underrun runs cut out."""
    kept, gaps = cut_underruns(left[first : last + 1])
    crossings = sum(1 for a, b in zip(kept, kept[1:]) if (a < 0 <= b) or (a >= 0 > b))
    seconds = len(kept) / rate
    return (
        seconds,
        crossings / 2 / seconds,
        max(abs(v) for v in kept),
        gaps,
        first,
        last,
    )


def segments(path):
    """Split a 16-bit WAV recording into its audible stretches and measure each.

    Stretches are first split on at least 50 ms of silence. Underruns are a
    timing matter, not a content one -- the card plays silence for a period
    the ring could not fill -- and under emulation one can last longer than
    that, splitting one sound in two. So neighbouring stretches with the same
    frequency (same_sound) are merged back: the sounds played in sequence
    differ in frequency. Each stretch is measured with its runs of exact zeros
    cut out: (seconds, frequency_hz, peak, underrun_runs, first, last), with
    the recording's rate and channel count. The left channel is measured.
    """
    with wave.open(path, "rb") as w:
        rate = w.getframerate()
        channels = w.getnchannels()
        width = w.getsampwidth()
        raw = w.readframes(w.getnframes())
    if width != 2:
        raise AssertionError(f"recording is {8 * width}-bit, expected 16")
    count = len(raw) // (2 * channels)
    left = struct.unpack_from(f"<{count * channels}h", raw)[::channels]
    loud = [i for i, v in enumerate(left) if abs(v) > 1000]
    spans = []
    for i in loud:
        if spans and i - spans[-1][1] < rate // 20:
            spans[-1][1] = i
        else:
            spans.append([i, i])
    out = []
    for first, last in spans:
        stretch = measure(left, first, last, rate)
        if out and same_sound(out[-1], stretch):
            out[-1] = measure(left, out[-1][4], last, rate)
        else:
            out.append(stretch)
    return rate, channels, out


def same_sound(a, b):
    """Whether two neighbouring stretches carry the same frequency, within what
    a zero-crossing count can tell apart: 2 %, plus up to one crossing too
    many or too few in each, which over a stretch of s seconds is 1/(2s) Hz --
    so a fragment of a few milliseconds left before an underrun still joins
    the tone it belongs to."""
    tolerance = 0.02 * max(a[1], b[1]) + 1.0 / (2.0 * a[0]) + 1.0 / (2.0 * b[0])
    return abs(a[1] - b[1]) <= tolerance


def left_channel(path):
    with wave.open(path, "rb") as w:
        channels = w.getnchannels()
        raw = w.readframes(w.getnframes())
    count = len(raw) // (2 * channels)
    return struct.unpack_from(f"<{count * channels}h", raw)[::channels]


def tone_level(samples, hz, rate):
    """Amplitude of the `hz` component of `samples` (Goertzel): a sine of
    amplitude A over a whole number of periods measures A."""
    k = 2.0 * math.cos(2.0 * math.pi * hz / rate)
    s1 = s2 = 0.0
    for v in samples:
        s1, s2 = v + k * s1 - s2, s1
    power = s1 * s1 + s2 * s2 - k * s1 * s2
    return 2.0 * math.sqrt(max(power, 0.0)) / len(samples)


class _PlaybackCases:
    """The playback cases, run once per sound card: CARD names the QEMU
    device. Every card plays the same canonical stream, so the recording is
    measured the same way whichever card produced it."""

    CARD = ""
    # What a half-scale (16384) tone reads as in the recording: the card's own
    # mixer is set to unity gain, but a card QEMU models with a different gain
    # law records at a different level.
    LEVEL = 16384
    session = None
    wav_path = None

    keep = False

    @classmethod
    def setUpClass(cls):
        # WASMOS_AUDIO_RECORDING names a path to keep the recording at.
        cls.wav_path = os.environ.get("WASMOS_AUDIO_RECORDING")
        cls.keep = bool(cls.wav_path)
        if not cls.keep:
            fd, cls.wav_path = tempfile.mkstemp(prefix="wasmos-audio-", suffix=".wav")
            os.close(fd)
        cfg = default_config()
        cfg.extra_args = (
            "-audiodev",
            f"wav,id=snd0,path={cls.wav_path},out.frequency=48000",
            "-device",
            f"{cls.CARD},audiodev=snd0",
        )
        cls.session = QemuSession(cfg, timeout_s=180, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        cls._await_device_stream()

    @classmethod
    def _await_device_stream(cls):
        """Wait until the audio service has adopted the card.

        The prompt does not wait for it: the driver is spawned by a
        device-manager rule and registers on its own schedule, and until the
        service has opened its device stream it rightly refuses a stream with
        AUDIO.NO_DEVICE. Kernel-log lines can be missing from the serial
        console, so the syslog is consulted too."""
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

    def _play(self, args, expect=None):
        assert self.session is not None
        start = self.session.send_command(f"{PLAY} {args}")
        ok = self.session.expect_from(
            start, re.compile(rb"play: (done|.*\(-?\d+\))"), timeout_s=60
        )
        self.assertTrue(
            ok, f"play never finished.\n--- tail ---\n{self.session.tail()}\n"
        )
        out = self.session.buf[start:]
        self.assertIn(
            b"play: done",
            out,
            f"play failed.\n--- tail ---\n{self.session.tail()}\n"
            f"--- syslog ---\n{self.session.syslog_tail()}\n",
        )
        if expect:
            self.assertIn(expect, out)

    def test_a_tone_plays(self):
        """`play --tone 440 --ms 1000`: a 48 kHz stereo S16 stream.

        Once the service has taken every frame, play asks for the stream's
        position: the card cannot have played more than was written, and what
        it has not played yet is in flight below the service. The converter
        holds back one frame until the stream closes, so the two together
        cover every frame but that one."""
        start = self.session.mark()
        self._play("--tone 440 --ms 1000")
        m = re.search(
            rb"play: wrote (\d+) frames, played (\d+), in flight (\d+)",
            self.session.buf[start:],
        )
        self.assertIsNotNone(m, f"no position report.\n{self.session.tail()}")
        wrote, played, in_flight = (int(g) for g in m.groups())
        self.assertEqual(wrote, 48000)
        self.assertLessEqual(played, wrote)
        self.assertGreaterEqual(played + in_flight, wrote - 1)

    def test_b_a_wav_file_plays(self):
        """The sample sound: 880 Hz for 500 ms, mono S16 at 22050 Hz, which the
        service duplicates to stereo and resamples to 48 kHz."""
        self._play(
            "/boot/system/sounds/tone880.wav", b"play: 22050 Hz, 1 channel(s), 16-bit"
        )

    def test_b_quieter_stream_plays_at_its_own_volume(self):
        """`--volume 50` sets the stream's own volume: a 550 Hz tone at half
        the level of the others (measured in test_e)."""
        self._play("--volume 50 --tone 550 --ms 500")

    def test_c_a_split_frame_does_not_stall_play(self):
        """A stereo S16 file at 44100 Hz whose 18-byte "fmt " chunk puts the
        data at byte 46, so play's first 4096-byte read ends 2 bytes into a
        frame.

        Regression: Copilot review on #457 -- play kept the partial frame but
        read on only once nothing was pending, so it waited for space the
        service would never announce and never finished.
        """
        self._play(
            "/boot/system/sounds/tone660.wav", b"play: 44100 Hz, 2 channel(s), 16-bit"
        )

    def test_d_two_streams_play_at_once(self):
        """A tone started in the background and the sample sound played over
        it are two client streams the service mixes into one device stream."""
        assert self.session is not None
        mark = self.session.mark()
        self.session.send(f"spawn {PLAY} --tone 440 --ms 2000")
        self._play("/boot/system/sounds/tone880.wav")
        ok = self.session.expect_from(
            mark, re.compile(rb"play: done[\s\S]*play: done"), timeout_s=60
        )
        self.assertTrue(
            ok,
            f"the background tone never finished.\n--- tail ---\n{self.session.tail()}\n",
        )

    def test_e_the_card_played_every_stream_unchanged(self):
        """The recording holds the tone, then the two files, each at its
        frequency, length and level -- every frame played once, none lost or
        repeated -- then a tone and a file played together: windows of the mix carry both tones at
        full level.

        The recording is the canonical stream (S16LE stereo 48 kHz; the
        backend records at that rate, so QEMU does not resample it). QEMU
        finalises the WAV header when it exits, so the session is halted
        first.
        """
        assert self.session is not None
        why = self.session.halt()
        self.assertIsNone(why, why)
        self.session.close()
        type(self).session = None

        rate, channels, spans = segments(self.wav_path)
        self.assertEqual((rate, channels), (48000, 2))
        # The four single tones (the third at half volume), then the mix: the last thing played, whose
        # stretches (its streams overlap and stop overlapping, so its frequency
        # shifts, and an underrun can split it) all belong to it.
        self.assertGreaterEqual(len(spans), 5, f"audible stretches: {spans}")
        for (seconds, freq, peak, _gaps, _first, _last), (
            want_s,
            want_hz,
            level,
        ) in zip(
            spans,
            (
                (1.0, 440.0, self.LEVEL),
                (0.5, 880.0, self.LEVEL),
                (0.5, 550.0, self.LEVEL // 2),
                (0.5, 660.0, self.LEVEL),
            ),
        ):
            self.assertLess(
                abs(seconds - want_s),
                0.005,
                f"{want_hz} Hz tone lasted {seconds:.3f} s",
            )
            self.assertLess(
                abs(freq - want_hz), want_hz * 0.01, f"measured {freq:.1f} Hz"
            )
            self.assertLess(
                abs(peak - level),
                level // 10,
                f"{want_hz} Hz tone peaks at {peak}, expected {level}",
            )

        # 50 ms windows hold whole periods of both tones (22 and 44). A window
        # of the mix carries each at its own level, LEVEL; a window of one
        # alone carries the other at none. Underrun silence is cut first, as
        # for the lengths above.
        left = left_channel(self.wav_path)
        mixed, _gaps = cut_underruns(left[spans[4][4] : spans[-1][5] + 1])
        window = rate // 20
        both = 0
        for at in range(0, len(mixed) - window, window):
            chunk = mixed[at : at + window]
            low, high = tone_level(chunk, 440, rate), tone_level(chunk, 880, rate)
            if low > self.LEVEL * 0.85 and high > self.LEVEL * 0.85:
                both += 1
        self.assertGreaterEqual(
            both, 6, f"{both} windows of the mix carried both tones at full level"
        )


@requires_package("system/drivers/virtio_snd.wap")
@requires_package("system/services/audio.wap")
class VirtioSndPlaybackTest(_PlaybackCases, unittest.TestCase):
    """virtio-snd, on both architectures."""

    CARD = "virtio-sound-pci"


@requires_package("system/drivers/virtio_snd.wap")
@requires_package("system/services/audio.wap")
class VirtioSndIntxPlaybackTest(_PlaybackCases, unittest.TestCase):
    """virtio-snd without MSI-X (vectors=0): the driver falls back to the PCI
    pin, routed before pci-bus arms INTx."""

    CARD = "virtio-sound-pci,vectors=0"


@unittest.skipUnless(guest_arch() == "x86_64", "AC'97 is x86_64 only")
@requires_package("system/drivers/ac97.wap")
@requires_package("system/services/audio.wap")
class Ac97PlaybackTest(_PlaybackCases, unittest.TestCase):
    """Intel AC'97 on its PCI interrupt pin, x86_64 only."""

    CARD = "AC97"
    # The driver sets PCM-out gain to 0x0808, 0 dB per AC'97 2.3. QEMU reads
    # the 5-bit field as linear attenuation instead (hw/audio/ac97.c,
    # get_volume: 255 * (31 - 8) / 31 of full scale), so the recording is
    # 0.74 of the stream; 0x00 would be unity there but +12 dB on hardware.
    LEVEL = 16384 * 189 // 255


# abi/errors.yaml: audio is domain 29 and NO_DEVICE its code 1; a packed code
# is -((domain << 16) | code).
AUDIO_NO_DEVICE = -((29 << 16) | 1)


class AudioWithoutCardTest(unittest.TestCase):
    """A system without a sound card boots as before, its audio service runs,
    and a stream is refused with AUDIO.NO_DEVICE rather than hanging."""

    session = None

    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=180, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.close()

    def test_play_is_refused_with_no_device(self):
        assert self.session is not None
        start = self.session.send_command(f"{PLAY} --tone 440 --ms 200")
        pattern = re.compile(rb"play: the audio service refused the stream \((-?\d+)\)")
        self.assertTrue(
            self.session.expect_from(start, pattern, timeout_s=60),
            f"play was not refused.\n--- tail ---\n{self.session.tail()}\n",
        )
        code = int(pattern.search(self.session.buf[start:]).group(1))
        self.assertEqual(code, AUDIO_NO_DEVICE)


if __name__ == "__main__":
    unittest.main()
