"""Build the voice headers from the owner's sounds_v3 set (assets/sounds_v3/*.wav, 2026-12-12),
with the sounds_v4 fixes (assets/sounds_v4/*.wav) taking precedence: one, five (v3 had "onet",
"fives") and "Stop, you're making me homesick".

These WAVs are already final (22050 Hz mono 16-bit, -1 dBFS peak, natural decay to ~-60 dB,
processed by the owner's generator): samples are copied as they are. No trimming either:
cutting the quiet tails is what made the old number clips sound like "threef".

Writes:
  include/voice_numbers.h   zero..nine, point, volts   (VN_<WORD>), plus VN_<WORD>_TIGHT_SAMPLES:
                            the length without the quiet tail (ends 10 ms after the last 10 ms
                            window above TIGHT_DB), for a tighter voltage readout (firmware
                            option; the samples themselves are not cut)
  include/charge_me.h       "Charge me"                (CHARGE)
  include/homesick.h        "You're making me homesick" (HOMESICK)
  include/five_alt.h        v4 five_alt_softer_v, VOICE_TEST comparison only (FIVE_ALT)
(The v3 coin sounded the same as include/coin_sound.h to the owner: not used.)

Usage (from the project root):  python -P -E assets/make_v3.py
"""
import numpy as np
import soundfile as sf

import os

SRC_DIRS = ["assets/sounds_v4/", "assets/sounds_v3/"]   # first match wins
TIGHT_DB = -35.0
WORDS = ["zero", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine",
         "point", "volts"]


def load(f):
    path = next(d + f for d in SRC_DIRS if os.path.exists(d + f))
    print("  using", path)
    x, sr = sf.read(path, dtype="int16")
    assert sr == 22050 and x.ndim == 1, f"{f}: expected 22050 Hz mono, got {sr} Hz {x.shape}"
    return x


def array(name, x):
    out = [f"#define {name}_NUM_SAMPLES {len(x)}",
           f"const int16_t {name.lower()}_pcm[{name}_NUM_SAMPLES] = {{"]
    for i in range(0, len(x), 16):
        out.append("  " + ", ".join(str(v) for v in x[i:i + 16]) + ",")
    out.append("};")
    return out


def tight_len(x):
    f = x.astype(np.float64) / 32768
    n = 220                                              # 10 ms at 22050 Hz
    db = [20 * np.log10(np.sqrt(np.mean(f[i:i + n] ** 2)) + 1e-9) for i in range(0, len(f) - n + 1, n)]
    last = max(i for i, v in enumerate(db) if v > TIGHT_DB)
    return min(len(x), (last + 2) * n)


def header(path, comment, body, rate_name=None):
    lines = [f"// {comment}", "// 22050 Hz mono 16-bit PCM, samples as supplied. Made by assets/make_v3.py.",
             "#pragma once", "#include <stdint.h>"]
    if rate_name:
        lines.append(f"#define {rate_name}_SAMPLE_RATE 22050")
    open(path, "w", newline="\n").write("\n".join(lines + body) + "\n")


body, total = [], 0
for w in WORDS:
    x = load(w + ".wav")
    total += len(x)
    t = tight_len(x)
    body += ["", f"#define VN_{w.upper()}_TIGHT_SAMPLES {t}   // {(len(x) - t) / 22.05:.0f} ms quiet tail"]
    body += array("VN_" + w.upper(), x)
header("include/voice_numbers.h", "Spoken battery voltage words from the owner's sounds_v3 set.", body)
print(f"voice_numbers.h: {total / 22050:.2f} s, {total * 2 // 1024} KB")

homesick = ("stop_youre_making_me_homesick.wav" if os.path.exists("assets/sounds_v4/stop_youre_making_me_homesick.wav")
            else "youre_making_me_homesick.wav")
for f, out, name, text in [
        ("charge_me.wav", "include/charge_me.h", "CHARGE", '"Charge me" from the owner\'s sounds_v3 set.'),
        (homesick, "include/homesick.h", "HOMESICK", f"Homesick clip ({homesick}) from the owner's sound set."),
        ("five_alt_softer_v.wav", "include/five_alt.h", "FIVE_ALT",
         '"five" with a softer v (sounds_v4), VOICE_TEST comparison only.')]:
    x = load(f)
    header(out, text, array(name, x), rate_name=name)
    print(f"{out}: {len(x) / 22050:.2f} s, {len(x) * 2 // 1024} KB")
