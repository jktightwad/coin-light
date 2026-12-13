"""Convert a 16-bit mono WAV into a C header of int16 samples for the firmware.

Usage: python wav_to_header.py <in.wav> <out.h> <NAME> [comment]
Trims leading/trailing silence and normalizes the peak to ~-1 dBFS.
Defines <NAME>_SAMPLE_RATE, <NAME>_NUM_SAMPLES and the array <name>_pcm.
"""
import sys
import wave

import numpy as np

src, dst, name = sys.argv[1], sys.argv[2], sys.argv[3]
comment = sys.argv[4] if len(sys.argv) > 4 else src

with wave.open(src, "rb") as w:
    assert w.getnchannels() == 1 and w.getsampwidth() == 2, "need 16-bit mono"
    rate = w.getframerate()
    x = np.frombuffer(w.readframes(w.getnframes()), dtype="<i2").astype(np.float64)

thresh = 0.01 * np.abs(x).max()
idx = np.nonzero(np.abs(x) > thresh)[0]
pad = int(0.01 * rate)  # keep 10 ms either side
x = x[max(0, idx[0] - pad): idx[-1] + pad]
x = np.round(x / np.abs(x).max() * 0.89 * 32767).astype(np.int16)

lines = [f"// {comment}, {rate} Hz, mono, 16-bit signed PCM, silence trimmed, peak -1 dBFS",
         "#pragma once", "#include <stdint.h>",
         f"#define {name}_SAMPLE_RATE {rate}",
         f"#define {name}_NUM_SAMPLES {len(x)}",
         f"const int16_t {name.lower()}_pcm[{name}_NUM_SAMPLES] = {{"]
for i in range(0, len(x), 16):
    lines.append("  " + ", ".join(str(v) for v in x[i:i + 16]) + ",")
lines.append("};")
open(dst, "w", newline="\n").write("\n".join(lines) + "\n")
print(f"{dst}: {len(x)} samples, {len(x) / rate:.2f} s, {len(x) * 2} bytes")
