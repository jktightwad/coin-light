# Coin Light

A gift: a small battery-powered light box. Tapping the box wakes it, fades up a COB light panel and
plays the Super Mario Bros. coin sound. Taps while lit replay the sound and restart the hold timer.

## Status
- **Stage 1 (done):** tap wake + light. Compiles (pioarduino 55.03.39, core 3.3.9; needs
  PlatformIO Core >= 6.1.19). Bench-tested in `TEST_MODE 1` on 2026-12-11: ADXL345 taps detected,
  tap lockout works, light fades up/holds/fades down on battery. `TEST_MODE 0` (deep sleep + tap
  wake) works; sleep current measured (see below).
- **Stage 2 (done, flashed 2026-12-12):** audio via MAX98357A I2S amp. `main.cpp`
  is the shipping build: **`TEST_MODE 0`, `BATT_TIMER_TEST 0`, `VOICE_TEST 0`**, flash 67.8%,
  **uploaded to the sealed box over USB on 2026-12-12** (box awake on USB; upload worked, so
  re-flashing without BOOT works). Final build not yet listened to as a whole.
  - A FreeRTOS task plays sounds so the light keeps fading. Uses the **IDF I2S driver directly**
    (`driver/i2s_std.h`) with a small DMA (4 x 64 frames, ~12 ms) because ESP_I2S fixes it at
    ~65 ms, which made taps feel laggy. 22050 Hz stereo, same sample both channels. Amp gain
    15 dB (9 dB was too quiet at 100%).
  - Taps **during** a sound are ignored (light too); the first tap **after** it ends plays at
    once (amp still on, ~12 ms DMA): no gap, no overlap (owner's choice; cut-and-restart and
    queueing were both tried and rejected). The coin decays slowly (~20 dB down at 814 ms of
    884 ms), so its last `coinTailMs` count as "after" (a tap there fades the tail over 3 ms and
    starts the new coin). **300 ms** (owner, by ear; code default and NVS). The speaker doesn't
    self-trigger taps. `tapLockoutMs` 200 (ADXL ring debounce).
  - SD high while playing (10 ms silence before) and 300 ms after (`AMP_IDLE_MS`). 5 ms fade
    in/out. Volume **100%** (code default and NVS), hard cap `VOLUME_MAX_PCT` 100.
  - Coin clip stays unprocessed (a +6 dB limited version sounded wrong: reverted). Still a bit
    quiet in the sealed box; remaining options are acoustic (openings in front of the speaker).
  - Low-battery alert = spoken **"Charge me"** with two dim flashes (see Audio assets).
  - **Easter egg:** the 21st coin within 60 s plays **"You're making me homesick"** instead, then
    the count starts over (`HOMESICK_*`). Count is in RAM, reset by deep sleep (fine: 20 coins
    in a minute keeps the light on). Added 2026-12-12, not yet heard on the box.
  - **Spoken battery voltage** ("three point six five volts", 2 decimals, `READOUT_DECIMALS`):
    (a) every tap while the battery is **low** says it instead of the coin (light as usual;
    "Charge me" still follows when the light goes off); below **cutoff** a tap says it (no
    light) and "Charge me" follows; (b) **5 taps in under 1.5 s** at any time says it at once,
    cutting off whatever is playing. Counted even while a sound plays and **without** the 200 ms
    tap lockout; only ADXL duplicates within 50 ms are filtered; the wake tap counts. (First
    version was 3 s with the lockout: normal fast tapping set it off and blocked "homesick".) Takes a **fresh reading** each time (light switched
    off 20 ms first if lit, to drop most of the sag; may read slightly low). The first version
    used the wake reading, which went stale while the box stayed awake (kept saying 4.08 V after
    USB was unplugged). Any value is spoken, even invalid, for diagnosis.
    **Resolved (2026-12-12):** owner says the reading was not really 5.96 V: "three" is heard as
    "five" (word test `VOICE_TEST` checks this). Earlier note kept for reference: on battery the
    owner heard what sounded like "5.96 V" after a sleep/wake. Either misheard ("three point nine six"?) or a real bad reading **right after a
    deep-sleep wake**: never verified, since TEST_MODE never sleeps and USB keeps it awake.
    Unverified hypothesis: GP1 pulled up during boot charges the 100 nF to ~3 V (x2 = ~6 V),
    and the immediate wake reading sees it before it decays (tau ~50 ms via 1M||1M). If real,
    it also breaks the 6 h / 5 min timer-wake low-battery checks. Readings outside
    2500-4500 mV are now invalid and never change low/critical. TEST_MODE:
    `r` says it. Words 0 ms apart, tails trimmed (owner's pick). Added 2026-12-12, not yet heard.
  - **Voice test done (2026-12-12), `VOICE_TEST 0`.** Owner picked, by ear on the box: readout
    words with **0 ms gap + tight** (`WORD_GAP_MS 0`, `READOUT_TIGHT true`: each word's quiet
    tail below -35 dB, ~60-80 ms, is left out via `VN_*_TIGHT_SAMPLES`) and the v4 `five.wav`
    (not the softer-v alt; `include/five_alt.h` is only used if `VOICE_TEST 1`). The test code
    stays (`VOICE_TEST 1`: taps cycle readout gaps 80/30/0/0+tight, "one, five" vs alt, homesick).
    History: first number clips sounded like "threef" (cut off while loud); v3 fixed most;
    v3 "one"/"five" sounded like "onet"/"fives"; v4 fixed them. The v3 coin sounded the same
    as ours: not used.
  - Audio engine: requests are clip sequences; each request gets a generation number and the
    task fades out (3 ms) any sound older than the newest request. Normal requests are ignored
    while a sound plays; forced ones (5-tap readout) cut in; a tap in the coin tail is a normal
    request made after `soundPlaying` cleared, so it cuts the tail the same way.
  - **Panel fixed at 60% PWM duty** (`maxBrightPct`): looks as bright as 100% to the owner, cut
    the battery sag on USB from ~3.50 V to ~3.68 V and the heat. A tap-rate heat limit
    (100% -> 60% after >5 taps/min) was tried and then removed in favour of always 60%.
  - Why: at 100%, a long run of taps (2026-12-12, on USB) made B+ step from ~3.48 V down ~1 V to
    ~2.44 V and stay there (panel dim, amp squawking, ESP32 on USB did not reset) and the panel
    got **blazing hot**. Suspected, unconfirmed: battery disconnected (protection PCB
    over-current trip or a loose joint), leaving only the USB charger on B+. Panel has no
    current limit (hot LED -> lower Vf -> more current). Box sealed: no meter; serial needs USB,
    which also charges, so battery-only runs can't be logged.
  - TEST_MODE logging kept for debugging: battery mV per tap, lowest mV while lit (20 ms
    sampling, printed at light off with the settings), last reset reason (BROWNOUT is reported
    by the chip). Print-only, never sets low/critical. Serial input needs Line ending LF in the
    VS Code Serial Monitor and only one program on COM9.
  - **Re-flashing the sealed box:** BOOT is not reachable. `TEST_MODE 0` stays awake while a PC is
    attached (`Serial.isPlugged()`): plug in, tap once, upload. **Worked 2026-12-12** (upload over USB to the sealed box). Fallback: keep
    tapping so it stays awake until the upload connects.
- Later: tune tap settings in the finished box.
- **Low-battery alert:** implemented in `main.cpp` (`lowBattAlert()`): two dim flashes, plus
  "Charge me" since stage 2. Tested in `TEST_MODE 1` on 2026-12-11:
  ADC reading matched the meter without calibration (3.875 V on USB), alert flashes worked on
  battery with a raised threshold. **Not yet tested:** the 6 h / 5 min sleep timers in `TEST_MODE 0`.
  Readings below 2500 mV are treated as invalid (divider missing) and never disable the light.
  Calibration factor is stored in NVS (`c<mV>`). `TEST_MODE 1` replaces the sleep timers with a
  check every 10 s. Serial: `v` read, `c<mV>` calibrate to meter, `b<mV>` low, `x<mV>` cutoff.
  - Hardware: B+ -> 1M -> GP1 -> 1M -> GND, 100 nF GP1->GND. ~2 uA. Calibrate once against a meter.
  - Read battery on every wake, before the light starts (panel load sags the reading).
  - Every sleep arms a timer wake alongside ext0: **every 6 h** when the battery is OK (silent
    check; standby drain alone can flatten it if nobody taps), **every 5 min** once low.
  - Measured sag: 3.84 V at rest -> 3.5 V with the panel on; it recovers slowly afterwards.
    So only rested readings (timer wake, power-up; TEST_MODE: 30 s after light off) may SET
    low/critical; any reading may clear. Hysteresis 50 mV. (An earlier version let a
    still-recovering tap-wake reading latch the alert with 100 mV hysteresis: fixed.)
  - Low (**3.6 V** rest): after the coin sound on a tap, say "Charge me" (like the owner's
    Shokz headphones; clip supplied by the owner); each 5-min timer wake
    also says it, like a smoke detector.
  - Cutoff (**3.45 V** rest, ~3.1 V under load): no long light and no coin sound (brownout risk);
    the alert (flashes + "Charge me") continues (owner: flashes barely sag the battery; voice sag TBD).
  - `BATT_TIMER_TEST 1` = test build (1-min checks, low 3.7 V). **Final build has it at 0.**
  - Charging raises the voltage and clears the alert. Thresholds are rough; LiPo SoC vs voltage varies.
- Deferred by owner (not worth chasing for this build): reducing the ~0.56 mA board sleep current.
  The SuperMini's power LED glows dim in sleep; it could be disabled by cutting its trace/resistor.

## Hardware (decided)
| Part | Notes |
|---|---|
| ESP32-S3 SuperMini | On-board LiPo charger (B+/B- pads on back). Native USB on GPIO19/20. See notes below. |
| ADXL345 (GY-291 board) | Hardware single-tap detection on INT1, latched until INT_SOURCE (0x30) is read. I2C addr 0x53 (SDO->GND), CS->VCC. |
| COB panel ("5W") | Owner measured: runs fine at 4 V, ~0.5 A / 2 W. Driven **directly from the LiPo**, no boost converter. Current at 3.5/3.7/4.0/4.2 V still to be measured. Back gets very warm when on continuously; got **blazing hot** in a long tap run (2026-12-12), see heat limit in Status. An aluminium plate would help. `m` scales PWM duty directly (m60 = 60% duty). |
| Logic-level N-MOSFET | **RFP30N06LE** fitted (TO-220, G-D-S, Vgs(th) 1-2 V, datasheet checked). Low-side switch, PWM on gate. Stays cool at panel current. Not IRFZ44N/IRF540. Tab = drain. |
| 1000 mAh 1S LiPo | Has its own protection PCB (owner checked), so over-discharge is cut off by the cell even though firmware has no low-battery cutoff yet. |
| MAX98357A I2S amp | VIN from battery B+ (not 3V3), GND at the B- side (never drain side), 220-470 uF cap at VIN. SD low = shutdown, high = left channel. GAIN unconnected (9 dB) was a bit quiet even at 100% volume (2026-12-12), so **GAIN -> 100k -> GND = 15 dB (max)**. Volume set in firmware with a hard cap. Gain table from memory of datasheet, not re-checked. Bench-test full volume with panel on for brownout/sag. |
| Speaker, 8 ohm 1 W | Slim cavity type, mounted on a side/bottom wall out of the light path. |

Rejected, with reasons: LIS3DH (not on hand, no real advantage), MPU6050 (no simple hardware tap,
slow low-power sampling, GY-521 power LED), LM386 (needs >=4 V), PAM8302/PAM8405 (S3 has no DAC,
would need PWM audio), 3-pin 5 V boost module (no enable pin, passes battery voltage through when idle).

## Pinout (ESP32-S3 SuperMini)
```
Row A (from USB end): 5V  GND  3V3  GP13  GP12  GP11  GP10  GP9  GP8
Row B (from USB end): TX  RX   GP1  GP2   GP3   GP4   GP5   GP6  GP7
```
| Pin | Use |
|---|---|
| GP13 | ADXL345 INT1 -> deep-sleep wake (ext0, level high) |
| GP12 / GP11 | I2C SDA / SCL |
| GP2 | MOSFET gate via 100R, 100k gate->GND |
| GP10 / GP9 / GP8 | I2S BCLK / LRC / DIN (stage 2) |
| GP7 | Amp SD (held low in sleep with rtc_gpio_hold) |
| GP1 | Battery divider (ADC1): B+ -> 1M -> GP1 -> 1M -> GND, 100 nF GP1->GND |
| GP3 | Avoid: strapping pin |

Light: Battery+ (switched) -> panel+ ; panel- -> drain ; source -> battery-.
Battery leads are spliced: + to B+ pad and panel+, - to B- pad and MOSFET source. Only one ground
link between board and battery (B- pad). Nothing on the panel-/drain side may touch board GND
(a mis-wired B- lead once made the panel current run through the board's ground and light it).
Power switch (if used) must be rated >= 1 A.

## ESP32-S3 SuperMini facts (from owner's measurements/notes)
- On battery, the 5V pin outputs ~3.2 V with real current: it is not input-only.
- Measured 2026-12-11 on battery (meter in B+ lead only, panel current excluded), `TEST_MODE 0`:
  **sleep 0.681 mA** (board + ADXL345 together), **awake 37.4 mA** while lit. ADXL (GY-291,
  measured in its VCC lead, low-power 200 Hz) = **0.123 mA**, so the SuperMini itself is ~0.56 mA
  asleep (by subtraction; source within the board, e.g. LED/regulator, not identified). First SuperMini was faulty: drew ~61 mA
  even with RST held; replaced.
- Measuring through a meter: the board won't boot through the mA range (burden voltage). Bridge the
  meter with a jumper, let it sleep, then remove the jumper.
- Upload trouble: hold BOOT while plugging in USB. In normal mode the board deep-sleeps and USB
  disappears, so this is needed to re-flash.
- Enclosure USB: a USB-C breakout on the box wall is wired to a 4-wire USB-C plug (V, G, D+, D-)
  in the SuperMini. CC1/CC2 on the breakout each need 5.1k to GND for C-to-C cables (check
  whether the breakout has them). Re-flash without BOOT: `TEST_MODE 0` stays awake while
  `Serial.isPlugged()` (PC sending USB frames; 1 s debounce), so plug in and tap once. **Worked on 2026-12-12
  on hardware.** Fallback: keep tapping so it stays awake until the upload connects.

## Firmware design
- Sleep: ADXL345 armed (low-power 200 Hz, single tap), ESP32 in deep sleep, light and amp pins held low.
- Wake: ext0 on GP13 high. `setup()` starts the light before anything slow, then re-inits the ADXL345.
- Awake: poll INT1; read INT_SOURCE to clear. State machine OFF -> FADE_UP -> HOLD -> FADE_DOWN.
- Before sleep: read INT_SOURCE to clear the latch. ext0 is level-triggered, so a tap that arrives
  after the clear still wakes it.
- ADXL not found at boot: 3 dim blinks x3, then deep sleep with **timer wake only** (retry every
  10 min, `ADXL_RETRY_S`); ext0 is not armed because a half-connected INT1 could wake it
  repeatedly. Power-on blink is shown only on reset/power-up, not after a retry-timer wake.
  `TEST_MODE 1` blinks forever instead (bench debugging).
- Tap lockout (software debounce): one physical tap was observed to register as several taps.
  `onTap()` sets `ignoreTapsUntil = now + tapLockoutMs` (default 200 ms, value not yet tuned);
  taps before that are read/cleared but ignored.
- `TEST_MODE 1`: never sleeps, prints taps (ignored ones marked, with ms since previous tap),
  serial tuning: `t<n>` threshold (x62.5 mg), `d<n>` duration (x625 us), `l<n>` lockout ms,
  `m<n>` max brightness % (PWM duty, not saved; code fixes it at 60), `s<n>` volume, `e<n>` coin
  tail ms, `p` play coin, `a` play alert, `v`/`c`/`b`/`x` battery, `?` show.
- Stage 2: taps during playback are ignored; the first tap after the sound ends plays at once
  (no queue, no cut-off). The speaker doesn't shake the box enough to self-trigger.

## Audio assets
`include/coin_sound.h`: 22050 Hz mono int16 PCM, 19,496 samples (0.88 s, silence trimmed),
about 39 KB of flash. Source `assets/coin.wav` (identical samples). A +6 dB version (look-ahead
limiter, RMS -8.5 dBFS) sounded **wrong** to the owner on 2026-12-12 and was reverted: keep the
coin clip unprocessed.
**Voice clips (since 2026-12-12): owner's sounds_v3 set**, with **sounds_v4 fixes** taking
precedence (`assets/sounds_v4/`: one, five, five_alt_softer_v, "Stop, you're making me homesick",
which replaces the old homesick phrase) (`assets/sounds_v3/*.wav`, 22050 Hz
mono 16-bit, -1 dBFS peak, natural decay to ~-60 dB, already processed by the owner's generator).
`python -P -E assets/make_v3.py` copies the samples **unchanged, untrimmed** into
`include/voice_numbers.h` (zero..nine, point, volts; 7.7 s, 331 KB), `include/charge_me.h`
(0.83 s), `include/homesick.h` (1.60 s) and `include/five_alt.h` (VOICE_TEST only).
Not yet heard on the box. Previous clips (owner's MP3s processed by `assets/make_charge_me.py`:
HPF 300 Hz, presence EQ, compressor, look-ahead limiter; Charge me "version 4" chosen by ear;
numbers via `assets/make_numbers.py`) can be rebuilt from the sources still in `assets/`.

## Working rules (owner preferences)
- Don't state assumptions as facts; mark anything unverified. Own errors.
- Prefer complete files over partial snippets.
- Keep the circuit simple for point-to-point wiring.
