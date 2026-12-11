#!/usr/bin/env python3
"""Write the committed Ogg Vorbis and MP3 test tones (run by hand).

    make_tone_lossy.py <out.ogg|out.mp3> <hz> <ms> <rate> <channels>

A sine at half scale, encoded with libsndfile through the `soundfile` Python
package (libvorbis for .ogg, LAME for .mp3; both are bundled in its wheels).
No encoder for either format can be assumed on a build host, so the outputs
are committed beside this script; it records how they were made. The tones
are generated here and carry no third-party content (CC0).
"""

import math
import sys

import numpy as np
import soundfile


def main():
    if len(sys.argv) != 6:
        sys.exit(__doc__)
    out, hz, ms, rate, channels = sys.argv[1], *(int(a) for a in sys.argv[2:])
    total = rate * ms // 1000
    t = np.arange(total) / rate
    tone = 0.5 * np.sin(2 * math.pi * hz * t)
    data = np.repeat(tone[:, None], channels, axis=1)
    if out.endswith(".ogg"):
        soundfile.write(out, data, rate, format="OGG", subtype="VORBIS")
    elif out.endswith(".mp3"):
        soundfile.write(out, data, rate, format="MP3", subtype="MPEG_LAYER_III")
    else:
        sys.exit("output must end in .ogg or .mp3")


if __name__ == "__main__":
    main()
