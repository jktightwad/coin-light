"""Build include/voice_test.h for the VOICE_TEST comparison on the box.

History (2026-12-12):
  Round 1: owner's "three"/"five" with four processing versions: all sounded like "threef",
  "fivef". Cause: those word clips are cut off while still loud (~0.44 s fixed lengths).
  Round 2: fade-outs 0/40/80/120 ms: superseded before it was heard.
  Round 3 (this file): six voices from the owner's three_five_tests_v2.zip (each file says
  "three ... five ... three ... five", already processed by the owner: full-precision model,
  speed 0.9, 3:1 compression, 300 Hz high-pass, +5 dB at 3.5 kHz). The first "three" and
  first "five" of each are taken (they end naturally; some files' last word is cut off at the
  end of the file) and only levelled (--raw, -1 dBFS peak): no further processing here.

Order played on the box: 1 af_heart, 2 af_bella, 3 af_sarah, 4 af_nova, 5 bf_emma,
6 am_michael (male).

Usage (from the project root):
  python -P -E assets/make_voice_test.py <folder with the test_*.mp3 files>
"""
import os
import subprocess
import sys
import tempfile

import numpy as np
import soundfile as sf

VOICES = ["af_heart", "af_bella", "af_sarah", "af_nova", "bf_emma", "am_michael"]
WORDS = ["THREE", "FIVE"]
OUT = "include/voice_test.h"
src_dir = sys.argv[1]


def split_words(x, sr):
    """Words are separated by stretches of digital silence: return (start, end) of each."""
    quiet = np.abs(x) < 1e-4
    n = int(0.1 * sr)                       # silence must last 100 ms to count as a gap
    words, start, run = [], None, 0
    for i, q in enumerate(quiet):
        if not q:
            if start is None:
                start = i
            run = 0
        elif start is not None:
            run += 1
            if run >= n:
                words.append((start, i - run + 1))
                start, run = None, 0
    if start is not None:
        words.append((start, len(x)))
    return words


lines = ["// VOICE_TEST round 3: \"three\", \"five\" in six voices (owner's three_five_tests_v2.zip).",
         "// Made by assets/make_voice_test.py. Order: " + ", ".join(VOICES) + ".",
         "#pragma once", "#include <stdint.h>", ""]
with tempfile.TemporaryDirectory() as tmp:
    for vi, voice in enumerate(VOICES, 1):
        x, sr = sf.read(os.path.join(src_dir, f"test_{voice}.mp3"), dtype="float64", always_2d=True)
        x = x.mean(axis=1)
        words = split_words(x, sr)
        assert len(words) == 4, f"{voice}: expected 4 words, found {len(words)}"
        for wi, word in enumerate(WORDS):
            a, b = words[wi]
            wav = os.path.join(tmp, f"{voice}_{word}.wav")
            sf.write(wav, x[a:b], sr, subtype="FLOAT")
            name = f"VT_{vi}_{word}"
            hdr = os.path.join(tmp, name + ".h")
            r = subprocess.run([sys.executable, "-P", "-E", "assets/make_charge_me.py", "--raw",
                                "--src", wav, "--out", hdr, "--name", name],
                               check=True, capture_output=True, text=True)
            print(f"{vi} {voice:10s} {word:5s} " + r.stdout.strip().split(": ", 1)[1])
            text = open(hdr).read()
            body = text[text.index(f"#define {name}_NUM_SAMPLES"):]
            lines += [body.rstrip(), ""]
open(OUT, "w", newline="\n").write("\n".join(lines))
print("wrote", OUT)
