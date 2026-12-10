"""How test_audio_playback reads a recording: segments() on synthesized WAV
files, no QEMU.

The playback test measures QEMU's recording of the sound card, and under TCG
that recording has underruns -- runs of exact zeros, sometimes longer than the
50 ms that separates two sounds. segments() must still report one stretch per
sound played, measured with its underrun gaps cut out.

Regression: #470 -- a 63 ms underrun split the 1.0 s tone in two, and the
fixed 2 % frequency match that rejoined it still split a tone when the
fragment before the gap was only 10 ms long (its zero-crossing estimate was
401.7 Hz for a 440 Hz tone).
"""

import math
import os
import struct
import sys
import tempfile
import unittest
import wave

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
for p in (ROOT, SCRIPTS):
    if p not in sys.path:
        sys.path.insert(0, p)

from tests.test_audio_playback import segments  # noqa: E402

RATE = 48000


def tone(hz, seconds, level=16384):
    return [
        int(level * math.sin(2 * math.pi * hz * i / RATE))
        for i in range(int(RATE * seconds))
    ]


def silence(seconds):
    return [0] * int(RATE * seconds)


def with_gap(samples, at_seconds, gap_seconds):
    """`samples` with an underrun inserted: playback stalls, nothing is lost."""
    at = int(RATE * at_seconds)
    return samples[:at] + silence(gap_seconds) + samples[at:]


class SegmentsTest(unittest.TestCase):
    def _segments(self, samples):
        fd, path = tempfile.mkstemp(suffix=".wav")
        os.close(fd)
        try:
            with wave.open(path, "wb") as w:
                w.setnchannels(2)
                w.setsampwidth(2)
                w.setframerate(RATE)
                w.writeframes(b"".join(struct.pack("<hh", v, v) for v in samples))
            _rate, _channels, spans = segments(path)
            return spans
        finally:
            os.unlink(path)

    def _expect(self, spans, sounds):
        self.assertEqual(
            len(spans), len(sounds), f"stretches: {[s[:4] for s in spans]}"
        )
        for (seconds, freq, _peak, _gaps, _first, _last), (want_s, want_hz) in zip(
            spans, sounds
        ):
            self.assertLess(
                abs(seconds - want_s), 0.005, f"{want_hz} Hz lasted {seconds:.4f} s"
            )
            self.assertLess(
                abs(freq - want_hz),
                want_hz * 0.01,
                f"measured {freq:.1f} Hz for {want_hz}",
            )

    def test_a_sequence_of_sounds_is_one_stretch_each(self):
        samples = (
            tone(440, 1.0)
            + silence(0.15)
            + tone(880, 0.5)
            + silence(0.15)
            + tone(660, 0.5)
        )
        self._expect(self._segments(samples), [(1.0, 440), (0.5, 880), (0.5, 660)])

    def test_an_underrun_longer_than_the_sound_gap_does_not_split_a_tone(self):
        samples = with_gap(tone(440, 1.0), 0.27, 0.063) + silence(0.15) + tone(880, 0.5)
        self._expect(self._segments(samples), [(1.0, 440), (0.5, 880)])

    def test_a_short_fragment_before_an_underrun_rejoins_its_tone(self):
        samples = (
            with_gap(tone(440, 1.0), 0.010, 0.063) + silence(0.15) + tone(880, 0.5)
        )
        self._expect(self._segments(samples), [(1.0, 440), (0.5, 880)])

    def test_neighbouring_sounds_of_different_pitch_stay_apart(self):
        samples = tone(440, 0.5) + silence(0.06) + tone(466, 0.5)
        self._expect(self._segments(samples), [(0.5, 440), (0.5, 466)])


if __name__ == "__main__":
    unittest.main()
