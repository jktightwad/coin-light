"""Build include/voice_numbers.h (spoken battery voltage) from assets/voice_numbers/*.mp3.

Each word (zero..nine, point, volts) goes through the same chain as "Charge me"
(assets/make_charge_me.py defaults: HPF, presence lift, compressor, +6 dB, look-ahead limiter)
so the readout is as loud as the other voice clips. The firmware strings the words together
with a short gap: "three point six five volts".

Usage (from the project root):  python -P -E assets/make_numbers.py
"""
import os
import re
import subprocess
import sys
import tempfile

WORDS = ["zero", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine",
         "point", "volts"]
SRC_DIR = "assets/voice_numbers"
OUT = "include/voice_numbers.h"

parts = []
with tempfile.TemporaryDirectory() as tmp:
    for w in WORDS:
        hdr = os.path.join(tmp, w + ".h")
        name = "VN_" + w.upper()
        subprocess.run([sys.executable, "-P", "-E", "assets/make_charge_me.py",
                        "--src", f"{SRC_DIR}/{w}.mp3", "--out", hdr, "--name", name],
                       check=True, stdout=subprocess.DEVNULL)
        text = open(hdr).read()
        n = int(re.search(rf"#define {name}_NUM_SAMPLES (\d+)", text).group(1))
        body = text[text.index("const int16_t"):]
        parts.append((w, name, n, body))

lines = ["// Spoken battery voltage words, 22050 Hz mono 16-bit PCM.",
         "// Made by assets/make_numbers.py from assets/voice_numbers/*.mp3 (owner-supplied).",
         "#pragma once", "#include <stdint.h>", ""]
for w, name, n, body in parts:
    lines.append(f"#define {name}_NUM_SAMPLES {n}")
    lines.append(body.rstrip())
    lines.append("")
open(OUT, "w", newline="\n").write("\n".join(lines))
total = sum(n for _, _, n, _ in parts)
print(f"{OUT}: {len(parts)} words, {total} samples ({total / 22050:.2f} s), {total * 2 // 1024} KB")
for w, _, n, _ in parts:
    print(f"  {w:6s} {n / 22050:.2f} s")
