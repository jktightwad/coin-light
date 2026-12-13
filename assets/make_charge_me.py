"""Build a voice clip header (22050 Hz mono int16 PCM) from an MP3/WAV.
Used for "Charge me" (defaults) and "You're making me homesick":
  python -P -E assets/make_charge_me.py --src assets/homesick_original.mp3 --out include/homesick.h --name HOMESICK

The ESP32 can't play MP3: every clip becomes PCM in a header. Processing chain:
  1. decode (Python `soundfile`), mono
  2. low-pass + decimate 44.1 -> 22.05 kHz (NumPy only; local SciPy is broken vs NumPy 2)
  3. high-pass HPF_HZ: drops low voice energy the slim speaker can't reproduce anyway
  4. optional presence lift (peaking EQ at PRESENCE_HZ): speech clarity range, where small
     speakers are most efficient and ears most sensitive -> sounds louder for the same level
  5. downward compressor (only turns loud parts down, never lifts quiet ones: lifting
     them raised breath/MP3 noise and sounded staticky) + gate for the gaps
  6. normalize + boost, then a look-ahead limiter: smooth gain reduction just before
     each peak, no waveshaping (a tanh soft clipper sounded staticky)
  7. trim silence, write the header
--raw skips 3-6 (resample, trim and normalize to -1 dBFS only).
--hpf HZ sets the high-pass (default 300), --nocomp skips the compressor/gate,
--trim DB lowers the finished clip (after the limiter), e.g. -6 for more amp headroom.
--fadeout MS fades the end out over MS (the voice_numbers words are cut off while still loud,
which sounded like an extra "f": "threef").

Usage (from the project root):
  python -P -E assets/make_charge_me.py [--src F] [--out F] [--name N] [--boost DB]
                                         [--presence DB] [--raw]
Defaults build the chosen clip (include/charge_me.h): owner's loud MP3, presence +6 dB,
boost +6 dB. It was picked by ear on 2026-12-12 from four variants (as "4"); the others were:
  1  --src assets/charge_me_original.mp3 --presence 0 --boost 6
  2  --src assets/charge_me_original.mp3 --presence 6 --boost 8
  3  --raw                                  (loud MP3 as is)
Prints how much the limiter turned the clip down: past ~6 dB it starts to sound pumped.
"""
import argparse
import numpy as np
import soundfile as sf

ap = argparse.ArgumentParser()
ap.add_argument("--src", default="assets/charge_me_loud_original.mp3")
ap.add_argument("--out", default="include/charge_me.h")
ap.add_argument("--name", default="CHARGE")
ap.add_argument("--boost", type=float, default=6.0)
ap.add_argument("--presence", type=float, default=6.0)
ap.add_argument("--raw", action="store_true")
ap.add_argument("--hpf", type=float, default=300.0)
ap.add_argument("--nocomp", action="store_true")
ap.add_argument("--trim", type=float, default=0.0)
ap.add_argument("--fadeout", type=float, default=0.0)
ap.add_argument("--wav", default=None, help="also write the result as a WAV")
args = ap.parse_args()

RATE = 22050
HPF_HZ = args.hpf
PRESENCE_HZ = 2500.0
PRESENCE_Q = 0.8
THRESH_DB = -20.0      # compressor threshold (dB below the clip's peak, short-term RMS)
RATIO = 2.5
GATE_DB = -40.0        # below this (dB below peak) the gaps are turned down
CEILING = 0.95         # limiter ceiling (fraction of full scale)
LOOKAHEAD_MS = 3.0
RELEASE_MS = 60.0


def biquad(x, b, a):
    b, a = np.asarray(b) / a[0], np.asarray(a) / a[0]
    y = np.zeros_like(x)
    x1 = x2 = y1 = y2 = 0.0
    for i, v in enumerate(x):
        out = b[0] * v + b[1] * x1 + b[2] * x2 - a[1] * y1 - a[2] * y2
        x2, x1, y2, y1 = x1, v, y1, out
        y[i] = out
    return y


x, sr = sf.read(args.src, dtype="float64", always_2d=True)
x = x.mean(axis=1)

# 2. resample to 22050
if sr == 2 * RATE:
    n = np.arange(127) - 63
    fc = 10000 / sr
    h = 2 * fc * np.sinc(2 * fc * n) * np.hanning(127)
    x = np.convolve(x, h / h.sum(), mode="same")[::2]
else:
    assert sr == RATE, f"expected 44100 or 22050 Hz, got {sr}"

lim_db = 0.0
if args.raw:
    x = x / np.abs(x).max() * 0.89          # -1 dBFS
else:
    # 3. 2nd-order Butterworth high-pass (RBJ biquad)
    w0 = 2 * np.pi * HPF_HZ / RATE
    alpha = np.sin(w0) / (2 * np.sqrt(0.5))
    cw = np.cos(w0)
    x = biquad(x, [(1 + cw) / 2, -(1 + cw), (1 + cw) / 2], [1 + alpha, -2 * cw, 1 - alpha])

    # 4. presence lift (RBJ peaking EQ)
    if args.presence:
        A = 10 ** (args.presence / 40)
        w0 = 2 * np.pi * PRESENCE_HZ / RATE
        alpha = np.sin(w0) / (2 * PRESENCE_Q)
        cw = np.cos(w0)
        x = biquad(x, [1 + alpha * A, -2 * cw, 1 - alpha * A], [1 + alpha / A, -2 * cw, 1 - alpha / A])
    x = x / np.abs(x).max()

    # 5. downward compressor + gate on a smoothed RMS envelope (5 ms attack, 80 ms release)
    if not args.nocomp:
        att = np.exp(-1 / (0.005 * RATE))
        rel = np.exp(-1 / (0.080 * RATE))
        env = 0.0
        gain = np.ones_like(x)
        for i, v in enumerate(x):
            p = v * v
            env = att * env + (1 - att) * p if p > env else rel * env + (1 - rel) * p
            lvl = 10 * np.log10(env + 1e-12)
            if lvl > THRESH_DB:
                gain[i] = 10 ** (-(lvl - THRESH_DB) * (1 - 1 / RATIO) / 20)
            elif lvl < GATE_DB:
                gain[i] = 10 ** (max(lvl - GATE_DB, -20) / 20)
        k = int(0.002 * RATE)                   # smooth the gain itself (2 ms): no buzz
        gain = np.convolve(gain, np.ones(k) / k, mode="same")
        x = x * gain

    # 6. normalize + boost, then look-ahead limiter
    x = x / np.abs(x).max() * 10 ** (args.boost / 20)
    L = int(LOOKAHEAD_MS / 1000 * RATE)
    need = np.minimum(1.0, CEILING / np.maximum(np.abs(x), 1e-9))   # gain each sample needs
    pad_need = np.pad(need, (L, L), constant_values=1.0)
    gmin = np.array([pad_need[i:i + 2 * L + 1].min() for i in range(len(x))])  # min over +/- L
    gs = np.convolve(np.pad(gmin, (L // 2, L - L // 2 - 1), mode="edge"), np.ones(L) / L, mode="valid")
    relc = np.exp(-1 / (RELEASE_MS / 1000 * RATE))
    g = np.empty_like(gs)
    cur = 1.0
    for i, v in enumerate(gs):
        cur = v if v < cur else cur + (1 - relc) * (v - cur)   # down at once, back up slowly
        g[i] = cur
    x = x * g
    lim_db = 20 * np.log10(g.min())

x = x * 10 ** (args.trim / 20)              # --trim: overall level down

# 7. trim silence (10 ms kept each side)
idx = np.nonzero(np.abs(x) > 0.02)[0]
pad = int(0.01 * RATE)
x = x[max(0, idx[0] - pad): idx[-1] + pad]
if args.fadeout:
    k = min(len(x), int(args.fadeout / 1000 * RATE))
    x[-k:] *= np.cos(np.linspace(0, np.pi / 2, k)) ** 2   # smooth (raised-cosine) fade
pcm = np.round(x * 32767).astype("<i2")

if args.wav:
    sf.write(args.wav, pcm, RATE, subtype="PCM_16")
desc = ("raw: resampled, trimmed, normalized" if args.raw else
        f"HPF {HPF_HZ:.0f} Hz, presence {args.presence:g} dB, "
        f"{'no compressor' if args.nocomp else 'compressed'}, boost {args.boost:g} dB, look-ahead limiter")
if args.trim:
    desc += f", trim {args.trim:g} dB"
if args.fadeout:
    desc += f", fade-out {args.fadeout:g} ms"
lines = [f'// Voice clip from {args.src.split("/")[-1]}, {RATE} Hz, mono,',
         f"// 16-bit signed PCM. Made by assets/make_charge_me.py ({desc}).",
         "#pragma once", "#include <stdint.h>",
         f"#define {args.name}_SAMPLE_RATE {RATE}",
         f"#define {args.name}_NUM_SAMPLES {len(pcm)}",
         f"const int16_t {args.name.lower()}_pcm[{args.name}_NUM_SAMPLES] = {{"]
for i in range(0, len(pcm), 16):
    lines.append("  " + ", ".join(str(v) for v in pcm[i:i + 16]) + ",")
lines.append("};")
open(args.out, "w", newline="\n").write("\n".join(lines) + "\n")

f = pcm / 32768
r = np.sqrt(np.convolve(f ** 2, np.ones(441) / 441, "valid"))
print(f"{args.out}: {len(pcm)} samples, {len(pcm) / RATE:.2f} s; peak "
      f"{20 * np.log10(np.abs(f).max()):.1f} dBFS, rms {20 * np.log10(np.sqrt(np.mean(f ** 2))):.1f} dBFS, "
      f"p90 window {20 * np.log10(np.percentile(r, 90)):.1f} dBFS; limiter max {lim_db:.1f} dB")
