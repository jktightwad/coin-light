// Coin Light - final: tap wake + light + coin sound + low-battery alert
// Board: ESP32-S3 SuperMini, Arduino-ESP32 core 3.x
// PlatformIO: see platformio.ini (pioarduino platform, Arduino core 3.3.x)
//
// Wiring (see notes at bottom of file)
//   ADXL345 (GY-291): GND->GND, VCC->3V3, CS->3V3, SDO->GND, INT1->GP13, SDA->GP12, SCL->GP11
//   Light:  panel+ -> battery+ (switched), panel- -> MOSFET drain, source -> battery-,
//           gate -> GP2 via 100R, 100k gate->source
//   Battery sense: B+ -> 1M -> GP1 -> 1M -> GND, 100 nF GP1->GND
//   Amp (MAX98357A): BCLK->GP10, LRC->GP9, DIN->GP8, SD->GP7, VIN->B+, GND->B- side

#include <Arduino.h>
#include <Wire.h>
#include <Preferences.h>
#include "driver/i2s_std.h"
#include "esp_sleep.h"
#include "esp_system.h"   // esp_reset_reason (TEST_MODE: shows brownout resets)
#include "driver/rtc_io.h"
#include "coin_sound.h"
// Low-battery voice prompt "Charge me" (owner's loud MP3, presence lift, +6 dB, limiter;
// chosen by ear from 4 variants). Built by assets/make_charge_me.py.
#include "charge_me.h"
// "You're making me homesick" (owner's MP3, same processing as Charge me): replaces the coin
// when someone taps out more than HOMESICK_SOUNDS coins within HOMESICK_WINDOW_MS.
#include "homesick.h"
#include "voice_numbers.h"   // spoken battery voltage: zero..nine, point, volts

// ---------------- Mode ----------------
// 1 = never sleeps; prints taps/battery on USB serial and accepts tuning commands.
// 0 = normal use: deep sleep until a tap or a battery-check timer.
#define TEST_MODE 0

// 1 = battery timer test build (checks every 1 min, low threshold 3.7 V). 0 for the real box.
#define BATT_TIMER_TEST 0

// 1 = voice test, instead of the coin; each tap plays the next step:
//   1-4) the battery voltage with word gaps 80 ms (current) / 30 ms / 0 ms / 0 ms + tight
//        (each word's quiet tail, ~60-80 ms below -35 dB, left out)
//   5)   "one, five" (v4 fixes), pause, "five" with the softer v (v4 alt)
//   6)   "Stop, you're making me homesick" (v4)
// Starts at 1 after each deep sleep (the wake tap is 1). No serial needed. 0 to ship.
#define VOICE_TEST 0
#if VOICE_TEST
#include "five_alt.h"        // v4 "five" with a softer v, for comparison only (assets/make_v3.py)
#endif

// ---------------- Pins ----------------
const int PIN_BATT    = 1;   // battery divider (ADC1)
const int PIN_SCL     = 11;
const int PIN_SDA     = 12;
const int PIN_TAP_INT = 13;  // ADXL345 INT1 (RTC GPIO: wakes from deep sleep)
const int PIN_LIGHT   = 2;   // MOSFET gate (PWM)
const int PIN_I2S_BCLK = 10;
const int PIN_I2S_LRC  = 9;
const int PIN_I2S_DIN  = 8;
const int PIN_AMP_SD  = 7;   // MAX98357A SD: LOW = shutdown, HIGH = on (left channel)

// ---------------- Light ----------------
const uint32_t PWM_FREQ  = 25000;  // above hearing range
const uint8_t  PWM_BITS  = 10;
const uint32_t PWM_MAX   = (1u << PWM_BITS) - 1;
// Panel brightness, % of PWM duty (serial cmd "m"). Fixed at 60%: owner found it looks just as
// bright as 100%, and it cut the battery sag (3.50 -> 3.68 V on USB) and the heat. At 100% a
// long run of taps made the panel blazing hot and the battery cut out (2026-12-12).
uint8_t  maxBrightPct    = 60;
const uint32_t FADE_UP_MS   = 250;
const uint32_t HOLD_MS      = 5000; // restarted by each new tap
const uint32_t FADE_DOWN_MS = 1000;
const uint32_t PULSE_MS     = 120;  // quick dip on re-tap so you can see it registered

// ---------------- Audio ----------------
// Volume is a percentage of full scale, saved in NVS (serial cmd "s"). VOLUME_MAX_PCT is a
// hard cap: lower it if full volume overdrives the speaker or browns out the battery.
const uint8_t  VOLUME_MAX_PCT     = 100;
uint8_t        volumePct          = 100;  // owner: max (2026-12-12); NVS value overrides
const uint32_t AMP_WAKE_MS        = 10;   // silence after SD goes high, before the sound
// I2S DMA: 4 x 64 frames = ~12 ms of buffering, so a tap is heard quickly. (The ESP_I2S
// library fixes it at 6 x 240 = ~65 ms, which is why the IDF driver is used directly.)
const uint32_t DMA_DESC_NUM       = 4;
const uint32_t DMA_FRAME_NUM      = 64;
const uint32_t AMP_IDLE_MS        = 300;  // amp stays on this long after a sound, ready for a replay
const uint32_t RAMP_MS            = 5;    // fade in/out at the start and end of a sound
// One sound at a time: taps during a sound are ignored; the first tap after it ends plays
// at once (the amp is still on, ~12 ms DMA), so sounds chain with no gap and no overlap.
// The coin clip decays slowly: it is ~20 dB down by 814 ms but runs to 884 ms. The last
// coinTailMs count as "after the sound": taps are accepted, and a tap there fades the rest
// of the tail out over TAIL_CUT_MS and starts the new coin. Saved in NVS (serial cmd "e").
uint16_t coinTailMs = 300;   // owner tuned by ear (e300); NVS value overrides
const uint32_t TAIL_CUT_MS = 3;
static_assert(CHARGE_SAMPLE_RATE == COIN_SAMPLE_RATE && HOMESICK_SAMPLE_RATE == COIN_SAMPLE_RATE,
              "all clips must share the I2S rate");
// Easter egg: the 21st coin within 60 s plays "homesick" instead, then counting starts over
// (so the next 20 taps are coins again).
const uint8_t  HOMESICK_SOUNDS    = 20;
const uint32_t HOMESICK_WINDOW_MS = 60000;
uint32_t coinTimes[HOMESICK_SOUNDS];   // when the last coins started (ring buffer)
uint8_t  coinCount = 0;                // valid entries, up to HOMESICK_SOUNDS
uint8_t  coinNext  = 0;                // next slot to write = oldest entry once full

// ---------------- ADXL345 ----------------
const uint8_t ADXL_ADDR = 0x53;     // SDO tied to GND
const uint8_t REG_DEVID          = 0x00;
const uint8_t REG_THRESH_TAP     = 0x1D;  // 62.5 mg/LSB
const uint8_t REG_DUR            = 0x21;  // 625 us/LSB
const uint8_t REG_LATENT         = 0x22;
const uint8_t REG_WINDOW         = 0x23;
const uint8_t REG_TAP_AXES       = 0x2A;
const uint8_t REG_ACT_TAP_STATUS = 0x2B;
const uint8_t REG_BW_RATE        = 0x2C;
const uint8_t REG_POWER_CTL      = 0x2D;
const uint8_t REG_INT_ENABLE     = 0x2E;
const uint8_t REG_INT_MAP        = 0x2F;
const uint8_t REG_INT_SOURCE     = 0x30;  // reading clears the latched interrupt
const uint8_t REG_DATA_FORMAT    = 0x31;
const uint8_t INT_SINGLE_TAP     = 0x40;

uint8_t tapThreshold = 40;  // x62.5 mg = 2.5 g   (serial cmd "t")
uint8_t tapDuration  = 24;  // x625 us  = 15 ms   (serial cmd "d")

// Software lockout: one physical tap can make the ADXL345 report several taps
// (the board rings). Taps within this window after an accepted tap are ignored.
// Taps while a sound plays are ignored; the first tap after it ends counts at once. (The
// speaker doesn't shake the box enough to self-trigger: owner tested 2026-12-12.)
uint16_t tapLockoutMs = 200;  // (serial cmd "l")
uint32_t ignoreTapsUntil = 0; // millis()
uint32_t lastRawTapMs = 0;    // TEST_MODE: shows the gap between reported taps

// ---------------- Battery ----------------
// Read at rest (light off): the panel's ~0.5 A sags the LiPo (measured 3.84 -> 3.5 V) and it
// takes a while to recover afterwards. So only "rested" readings may SET low/critical:
// timer wakes (a full interval after the light was last on), power-up, and in TEST_MODE
// readings at least BATT_REST_MS after the light went off. Any reading may CLEAR them.
const float    BATT_DIVIDER     = 2.0f;    // 1M / 1M
const uint16_t BATT_HYST_MV     = 50;      // must rise this far above a threshold to clear it
const uint16_t BATT_MIN_VALID_MV = 2500;   // below this the reading is bogus (divider missing)
const uint16_t BATT_MAX_VALID_MV = 4500;   // above this too: a 1S LiPo can't exceed ~4.2 V
const uint32_t BATT_PAUSE_MS     = 20;     // light off this long before a readout reading
const uint32_t BATT_REST_MS     = 30000;   // TEST_MODE: light off this long before a reading counts
// Low: alert ("Charge me" + flashes). Cutoff: no long light and no coin sound, because the
// surge could brown out the ESP32; the alert is kept.
uint16_t battLowMv = BATT_TIMER_TEST ? 3700 : 3600;  // rest mV (serial cmd "b")
uint16_t battCutMv = 3450;                           // rest mV (serial cmd "x")
float    battCal   = 1.0f;                 // meter / ADC ratio, saved in NVS (serial cmd "c")
uint16_t battMv    = 0;                    // last reading, calibrated
RTC_DATA_ATTR bool battLow      = false;   // kept through deep sleep for the hysteresis
RTC_DATA_ATTR bool battCritical = false;

// Deep-sleep battery check: silent every 6 h, alert every 5 min once low.
const uint64_t BATT_CHECK_OK_S  = BATT_TIMER_TEST ? 60 : 6ULL * 3600;
const uint64_t BATT_CHECK_LOW_S = BATT_TIMER_TEST ? 60 : 5ULL * 60;
// TEST_MODE stand-in for those timers (no deep sleep): check, print and alert this often.
const uint32_t TEST_BATT_PERIOD_MS = 10000;
uint32_t lastBattCheckMs = 0;

bool alertPending = false;   // play the low-battery alert once the light is off

Preferences prefs;

// ---------------- State ----------------
enum LightState { OFF, FADE_UP, HOLD, FADE_DOWN };
LightState state = OFF;
float level = 0.0f;        // 0..1 perceived brightness
float fadeFrom = 0.0f;
uint32_t stateStart = 0;
bool pulsing = false;
uint32_t pulseStart = 0;

// ======================================================
void adxlWrite(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(ADXL_ADDR);
  Wire.write(reg);
  Wire.write(val);
  Wire.endTransmission();
}

uint8_t adxlRead(uint8_t reg) {
  Wire.beginTransmission(ADXL_ADDR);
  Wire.write(reg);
  Wire.endTransmission(false);
  Wire.requestFrom(ADXL_ADDR, (uint8_t)1);
  return Wire.available() ? Wire.read() : 0;
}

bool adxlInit() {
  if (adxlRead(REG_DEVID) != 0xE5) return false;
  adxlWrite(REG_POWER_CTL, 0x00);      // standby while configuring
  adxlWrite(REG_INT_ENABLE, 0x00);
  adxlWrite(REG_DATA_FORMAT, 0x0B);    // full resolution, +/-16 g, INT active-high
  adxlWrite(REG_BW_RATE, 0x1B);        // low-power mode, 200 Hz
  adxlWrite(REG_THRESH_TAP, tapThreshold);
  adxlWrite(REG_DUR, tapDuration);
  adxlWrite(REG_LATENT, 0);            // double-tap disabled
  adxlWrite(REG_WINDOW, 0);
  adxlWrite(REG_TAP_AXES, 0x07);       // X, Y and Z
  adxlWrite(REG_INT_MAP, 0x00);        // everything to INT1
  adxlWrite(REG_INT_ENABLE, INT_SINGLE_TAP);
  adxlRead(REG_INT_SOURCE);            // clear anything pending
  adxlWrite(REG_POWER_CTL, 0x08);      // measure
  return true;
}

// ======================================================
// Audio: a FreeRTOS task plays sounds so the light keeps fading meanwhile. A request is a
// sequence of clips (one clip, or words of the voltage readout with WORD_GAP_MS between).
// requestSound() returns at once. Normally a request while a sound plays is ignored (owner:
// no queue, no cut-off; only a tap after the sound counts); the coin's quiet tail counts as
// after. A forced request (voltage on 5 quick taps) cuts the current sound short instead.
// Every request gets a new generation number; the task fades out and drops a sound as soon
// as a newer request exists (that is also how a tap in the coin tail restarts the coin).
// soundPlaying = a sound is being played; audioBusy = the task is running / amp on
// (no sleep until both clear).
enum Clip : uint8_t {
  CLIP_COIN, CLIP_CHARGE, CLIP_HOMESICK,
  CLIP_D0, CLIP_D1, CLIP_D2, CLIP_D3, CLIP_D4, CLIP_D5, CLIP_D6, CLIP_D7, CLIP_D8, CLIP_D9,
  CLIP_POINT, CLIP_VOLTS,
  CLIP_FIVE_ALT,                                    // VOICE_TEST only (empty otherwise)
  CLIP_PAUSE,                                       // VOICE_TEST_PAUSE_MS of silence
  CLIP_COUNT
};
struct ClipData { const int16_t *pcm; size_t len; size_t tight; };   // tight: length without
                                                                    // the quiet tail (words only)
const ClipData CLIPS[CLIP_COUNT] = {
  {coin_pcm, COIN_NUM_SAMPLES}, {charge_pcm, CHARGE_NUM_SAMPLES}, {homesick_pcm, HOMESICK_NUM_SAMPLES},
  {vn_zero_pcm, VN_ZERO_NUM_SAMPLES, VN_ZERO_TIGHT_SAMPLES},   {vn_one_pcm, VN_ONE_NUM_SAMPLES, VN_ONE_TIGHT_SAMPLES},
  {vn_two_pcm, VN_TWO_NUM_SAMPLES, VN_TWO_TIGHT_SAMPLES},     {vn_three_pcm, VN_THREE_NUM_SAMPLES, VN_THREE_TIGHT_SAMPLES},
  {vn_four_pcm, VN_FOUR_NUM_SAMPLES, VN_FOUR_TIGHT_SAMPLES},   {vn_five_pcm, VN_FIVE_NUM_SAMPLES, VN_FIVE_TIGHT_SAMPLES},
  {vn_six_pcm, VN_SIX_NUM_SAMPLES, VN_SIX_TIGHT_SAMPLES},     {vn_seven_pcm, VN_SEVEN_NUM_SAMPLES, VN_SEVEN_TIGHT_SAMPLES},
  {vn_eight_pcm, VN_EIGHT_NUM_SAMPLES, VN_EIGHT_TIGHT_SAMPLES}, {vn_nine_pcm, VN_NINE_NUM_SAMPLES, VN_NINE_TIGHT_SAMPLES},
  {vn_point_pcm, VN_POINT_NUM_SAMPLES, VN_POINT_TIGHT_SAMPLES}, {vn_volts_pcm, VN_VOLTS_NUM_SAMPLES, VN_VOLTS_TIGHT_SAMPLES},
#if VOICE_TEST
  {five_alt_pcm, FIVE_ALT_NUM_SAMPLES},
#else
  {nullptr, 0},
#endif
  {nullptr, 0},   // CLIP_PAUSE
};
const uint8_t  SEQ_MAX      = 20;
const uint32_t WORD_GAP_MS  = 0;      // between readout words (owner picked 0 + tight by ear)
const bool     READOUT_TIGHT = true;  // leave out each word's quiet tail (~60-80 ms below -35 dB)
const uint32_t VOICE_TEST_GAP_MS   = 400;    // between words
const uint32_t VOICE_TEST_PAUSE_MS = 1200;   // extra, between the parts of the test
struct SoundReq { uint8_t n; uint8_t clips[SEQ_MAX]; uint16_t gapMs; bool tight; uint32_t gen; };

i2s_chan_handle_t txChan = nullptr;
bool audioOk = false;
volatile bool audioBusy = false;
volatile bool soundPlaying = false;
volatile uint32_t soundGen = 0;      // generation of the newest request
QueueHandle_t soundQueue = nullptr;  // length 1, written with xQueueOverwrite: newest wins

const size_t AUDIO_CHUNK = DMA_FRAME_NUM;   // frames per write
int16_t audioBuf[AUDIO_CHUNK * 2];          // stereo: same sample on left and right

void writeBuf(size_t frames) {
  size_t written = 0;
  i2s_channel_write(txChan, audioBuf, frames * 2 * sizeof(int16_t), &written, portMAX_DELAY);
}

void writeSilence(uint32_t ms) {
  memset(audioBuf, 0, sizeof(audioBuf));
  size_t frames = (size_t)COIN_SAMPLE_RATE * ms / 1000;
  while (frames) {
    size_t n = min(frames, AUDIO_CHUNK);
    writeBuf(n);
    frames -= n;
  }
}

// Plays one clip. Returns false if a newer request superseded it (the rest is faded out over
// TAIL_CUT_MS). With coinTail, the last coinTailMs count as "after the sound": taps count.
bool playOne(uint8_t clip, int32_t gain256, uint32_t gen, bool coinTail, bool tight) {
  const int16_t *pcm = CLIPS[clip].pcm;
  const size_t total = (tight && CLIPS[clip].tight) ? CLIPS[clip].tight : CLIPS[clip].len;
  const size_t rampLen = COIN_SAMPLE_RATE * RAMP_MS / 1000;
  const size_t tail = coinTail ? min(total, (size_t)COIN_SAMPLE_RATE * coinTailMs / 1000) : 0;
  for (size_t pos = 0; pos < total; pos += AUDIO_CHUNK) {
    if (soundGen != gen) {
      size_t n = min((size_t)(COIN_SAMPLE_RATE * TAIL_CUT_MS / 1000), min(AUDIO_CHUNK, total - pos));
      for (size_t i = 0; i < n; i++) {
        int32_t v = ((int32_t)pcm[pos + i] * gain256) >> 8;
        v = v * (int32_t)(n - i) / (int32_t)n;
        audioBuf[i * 2] = audioBuf[i * 2 + 1] = (int16_t)v;
      }
      writeBuf(n);
      return false;
    }
    if (tail && pos >= total - tail) soundPlaying = false;   // audible part over: taps count
    size_t n = min(AUDIO_CHUNK, total - pos);
    for (size_t i = 0; i < n; i++) {
      size_t p = pos + i;
      int32_t v = ((int32_t)pcm[p] * gain256) >> 8;
      if (p < rampLen) v = v * (int32_t)p / (int32_t)rampLen;                    // fade in
      else if (total - p < rampLen) v = v * (int32_t)(total - p) / (int32_t)rampLen;  // fade out
      audioBuf[i * 2] = audioBuf[i * 2 + 1] = (int16_t)v;
    }
    writeBuf(n);
  }
  return true;
}

void playRequest(const SoundReq &r) {
  int32_t gain256 = (int32_t)min(volumePct, VOLUME_MAX_PCT) * 256 / 100;
  bool coinTail = (r.n == 1 && r.clips[0] == CLIP_COIN);
  for (uint8_t k = 0; k < r.n; k++) {
    if (r.clips[k] == CLIP_PAUSE) { writeSilence(VOICE_TEST_PAUSE_MS); continue; }
    if (!CLIPS[r.clips[k]].len) continue;
    if (!playOne(r.clips[k], gain256, r.gen, coinTail, r.tight)) return;
    if (k + 1 < r.n) writeSilence(r.gapMs);
  }
}

void audioTask(void *) {
  SoundReq req;
  for (;;) {
    xQueueReceive(soundQueue, &req, portMAX_DELAY);
    audioBusy = true;
    digitalWrite(PIN_AMP_SD, HIGH);
    writeSilence(AMP_WAKE_MS);
    for (;;) {
      soundPlaying = true;
      playRequest(req);
      if (xQueueReceive(soundQueue, &req, 0) == pdTRUE) continue;   // newer request: play it now
      soundPlaying = false;
      // Keep the amp on, feeding silence in small chunks, and watch for the next request.
      bool more = false;
      uint32_t idleStart = millis();
      while (millis() - idleStart < AMP_IDLE_MS) {
        if (xQueueReceive(soundQueue, &req, 0) == pdTRUE) { more = true; break; }
        writeSilence(3);   // blocks while the DMA is full, so this loop is paced by playback
      }
      if (!more) break;
    }
    digitalWrite(PIN_AMP_SD, LOW);
    audioBusy = false;
  }
}

void audioInit() {
  i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  cc.dma_desc_num  = DMA_DESC_NUM;
  cc.dma_frame_num = DMA_FRAME_NUM;
  cc.auto_clear    = true;                    // send silence if the buffer ever runs dry
  if (i2s_new_channel(&cc, &txChan, nullptr) != ESP_OK) return;

  i2s_std_config_t sc = {};
  sc.clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(COIN_SAMPLE_RATE);
  sc.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
  sc.gpio_cfg.mclk = I2S_GPIO_UNUSED;
  sc.gpio_cfg.bclk = (gpio_num_t)PIN_I2S_BCLK;
  sc.gpio_cfg.ws   = (gpio_num_t)PIN_I2S_LRC;
  sc.gpio_cfg.dout = (gpio_num_t)PIN_I2S_DIN;
  sc.gpio_cfg.din  = I2S_GPIO_UNUSED;
  if (i2s_channel_init_std_mode(txChan, &sc) != ESP_OK) return;
  if (i2s_channel_enable(txChan) != ESP_OK) return;
  soundQueue = xQueueCreate(1, sizeof(SoundReq));
  if (!soundQueue) return;
  audioOk = true;
  xTaskCreate(audioTask, "audio", 4096, nullptr, 5, nullptr);
}

// Starts a sequence of clips. Ignored while a sound plays, unless force (then the current
// sound is faded out and this one starts at once).
void requestSound(const uint8_t *clips, uint8_t n, bool force, uint16_t gapMs = WORD_GAP_MS,
                  bool tight = false) {
  if (!audioOk || volumePct == 0 || n == 0) return;
  if (soundPlaying && !force) return;
  SoundReq r;
  r.n = min(n, SEQ_MAX);
  memcpy(r.clips, clips, r.n);
  r.gapMs = gapMs;
  r.tight = tight;
  r.gen = soundGen + 1;
  soundPlaying = true;                        // set before the task runs
  audioBusy = true;
  xQueueOverwrite(soundQueue, &r);
  soundGen = r.gen;                           // after queueing: the task drops older sounds
}

void playSound(Clip c, bool force = false) {
  uint8_t one = c;
  requestSound(&one, 1, force);
}

bool updateBattery(bool rested);
void writeLight(float perceived);

// Speaks a fresh battery reading, e.g. "three point six five volts". (Using the wake reading
// went stale while the box stayed awake: it kept saying 4.08 V after USB was unplugged.)
// If the light is on, it is switched off for BATT_PAUSE_MS first so the reading is mostly
// free of the panel's sag (the slow part of the recovery remains, so it may read a little
// low); the next updateLight() restores it. Any value is spoken, even an invalid one, so an
// odd reading can be heard and diagnosed; invalid readings never change the low/critical flags.
const uint8_t READOUT_DECIMALS = 2;   // 2: "three point six five volts", 1: "three point seven volts"
// gapMs: silence between words; tight: drop each word's quiet tail (~65-80 ms below -35 dB).
void speakVoltage(bool force, uint16_t gapMs = WORD_GAP_MS, bool tight = READOUT_TIGHT) {
  if (state != OFF) {
    writeLight(0.0f);
    delay(BATT_PAUSE_MS);
  }
  updateBattery(false);                       // fresh reading (can clear low, never set it)
  if (battMv > 9999) return;
  uint8_t seq[SEQ_MAX];
  uint8_t n = 0;
  if (READOUT_DECIMALS == 2) {
    uint16_t cv = (battMv + 5) / 10;            // centivolts, rounded
    seq[n++] = CLIP_D0 + cv / 100;
    seq[n++] = CLIP_POINT;
    seq[n++] = CLIP_D0 + (cv / 10) % 10;
    seq[n++] = CLIP_D0 + cv % 10;
  } else {
    uint16_t dv = (battMv + 50) / 100;          // decivolts, rounded
    seq[n++] = CLIP_D0 + dv / 10;
    seq[n++] = CLIP_POINT;
    seq[n++] = CLIP_D0 + dv % 10;
  }
  seq[n++] = CLIP_VOLTS;
  if (TEST_MODE) Serial.printf("SAY battery %u mV (gap %u ms%s)\n", battMv, gapMs, tight ? ", tight" : "");
  requestSound(seq, n, force, gapMs, tight);
}

// 5 taps in under 1.5 s (any time, even while a sound plays) = speak the voltage. Counted
// without the 200 ms tap lockout or the playback lock (owner, 2026-12-12: at 3 s with the
// lockout, ordinary fast tapping set it off and blocked the 20-coin "homesick"). Only the
// ADXL's own duplicates are filtered: one physical tap was logged as extra taps 3-12 ms later.
const uint8_t  READOUT_TAPS        = 5;
const uint32_t READOUT_WINDOW_MS   = 1500;
const uint32_t READOUT_DEBOUNCE_MS = 50;
uint32_t readoutTimes[READOUT_TAPS];
uint8_t  readoutCount = 0, readoutNext = 0;
uint32_t lastReadoutTapMs = 0;
bool readoutTap(uint32_t now) {
  if (readoutCount && now - lastReadoutTapMs < READOUT_DEBOUNCE_MS) return false;   // ADXL ringing
  lastReadoutTapMs = now;
  readoutTimes[readoutNext] = now;
  readoutNext = (readoutNext + 1) % READOUT_TAPS;
  if (readoutCount < READOUT_TAPS) readoutCount++;
  if (readoutCount == READOUT_TAPS && now - readoutTimes[readoutNext] < READOUT_WINDOW_MS) {
    readoutCount = 0;
    readoutNext = 0;
    return true;
  }
  return false;
}

// Wait until the current sound has been written (whole = also until the amp is off).
void waitAudio(bool whole = false, uint32_t maxMs = 2000) {
  uint32_t t0 = millis();
  while ((soundPlaying || (whole && audioBusy)) && millis() - t0 < maxMs) delay(5);
}

// ======================================================
// Battery voltage before calibration: pin mV (factory-calibrated ADC) x divider.
uint32_t readBattUncalMv();
// TEST_MODE logging: battery under load (print only; never changes the low/critical flags)
uint16_t readBattMv();
uint16_t cycleMinMv = 0xFFFF;   // lowest reading while the light was on this cycle
uint32_t lastSagSampleMs = 0;
const uint32_t SAG_SAMPLE_MS = 20;

uint32_t readBattUncalMv() {
  uint32_t sum = 0;
  for (int i = 0; i < 16; i++) sum += analogReadMilliVolts(PIN_BATT);
  return (uint32_t)((sum / 16) * BATT_DIVIDER);
}

uint16_t readBattMv() { return (uint16_t)(readBattUncalMv() * battCal); }

// Read the battery and update the low / critical flags (with hysteresis).
// rested = the battery has recovered from the last light cycle, so a low reading is trusted.
// A reading below BATT_MIN_VALID_MV is treated as "no reading" and changes nothing, so a
// missing or broken divider can't disable the light. Above BATT_MAX_VALID_MV likewise, so a
// bogus high reading can't clear a real low-battery warning.
bool updateBattery(bool rested) {
  battMv = (uint16_t)(readBattUncalMv() * battCal);
  if (battMv < BATT_MIN_VALID_MV || battMv > BATT_MAX_VALID_MV) return false;

  if (rested && battMv < battLowMv) battLow = true;
  else if (battMv > battLowMv + BATT_HYST_MV) battLow = false;

  if (rested && battMv < battCutMv) battCritical = true;
  else if (battMv > battCutMv + BATT_HYST_MV) battCritical = false;
  return true;
}

uint32_t lightOffAtMs = 0;   // TEST_MODE: when the light last went off
bool batteryRested() { return state == OFF && millis() - lightOffAtMs >= BATT_REST_MS; }

void printBattery(bool valid) {
  if (!valid) {
    Serial.printf("BATT %u mV - invalid (outside %u-%u mV): divider on GP1 connected?\n",
                  battMv, BATT_MIN_VALID_MV, BATT_MAX_VALID_MV);
    return;
  }
  Serial.printf("BATT %u mV  %s\n", battMv,
                battCritical ? "CRITICAL (light off, alert only)" : battLow ? "LOW (alert)" : "ok");
}

// ======================================================
void writeLight(float perceived) {
  perceived = constrain(perceived, 0.0f, 1.0f);
  float linear = perceived * perceived;               // rough gamma so fades look even
  uint32_t duty = (uint32_t)(linear * PWM_MAX * maxBrightPct / 100.0f);
  ledcWrite(PIN_LIGHT, duty);
}

// Low-battery alert: "Charge me" with two quick dim flashes during it. Only called while
// the light is OFF. Waits for the voice to finish.
void lowBattAlert() {
  if (TEST_MODE) Serial.println("ALERT low battery");
  waitAudio();
  playSound(CLIP_CHARGE);
  for (int i = 0; i < 2; i++) {
    writeLight(0.35f); delay(120);
    writeLight(0.0f);  delay(180);
  }
  waitAudio();
}

bool tapLocked(uint32_t now) {
  return soundPlaying || (int32_t)(now - ignoreTapsUntil) < 0;   // wrap-safe
}

// withSound = false: light only (the caller plays something else, e.g. the voltage readout).
void onTap(bool withSound = true) {
  uint32_t now = millis();
  ignoreTapsUntil = now + tapLockoutMs;
  if (battLow || battCritical) alertPending = true;
  if (battCritical) {         // below cutoff: no long light and no coin sound
    if (withSound) speakVoltage(false);   // say the voltage; "Charge me" follows (alertPending)
    return;
  }

  if (state == OFF || state == FADE_DOWN) {
    fadeFrom = level;
    state = FADE_UP;
    stateStart = now;
  } else {
    // already lit: restart the hold time and blink so the tap is visible
    if (state == HOLD) stateStart = now;
    pulsing = true;
    pulseStart = now;
  }
  if (!withSound) return;
  if (VOICE_TEST) {           // voice test, see VOICE_TEST
    static const struct { uint16_t gapMs; bool tight; } V[] = {
      {80, false}, {30, false}, {0, false}, {0, true}};
    const uint8_t STEPS = sizeof(V) / sizeof(V[0]) + 2;
    static uint8_t step = 0;    // RAM: starts at 1 again after each deep sleep
    if (step < sizeof(V) / sizeof(V[0])) {
      speakVoltage(false, V[step].gapMs, V[step].tight);
    } else if (step == STEPS - 2) {
      const uint8_t seq[] = {CLIP_D1, CLIP_D5, CLIP_PAUSE, CLIP_FIVE_ALT};
      requestSound(seq, sizeof(seq), false, VOICE_TEST_GAP_MS);
    } else {
      playSound(CLIP_HOMESICK);
    }
    step = (step + 1) % STEPS;
    return;
  }
  if (battLow) {              // low battery: say the voltage instead of the coin
    speakVoltage(false);
    return;
  }
  // more than HOMESICK_SOUNDS coins in the last minute: this tap says "homesick" instead
  if (coinCount == HOMESICK_SOUNDS && now - coinTimes[coinNext] < HOMESICK_WINDOW_MS) {
    if (TEST_MODE) Serial.printf(">%u coins in %lu s: homesick\n", HOMESICK_SOUNDS,
                                 (unsigned long)(HOMESICK_WINDOW_MS / 1000));
    playSound(CLIP_HOMESICK);
    coinCount = 0;                             // start counting again
    coinNext = 0;
  } else {
    coinTimes[coinNext] = now;
    coinNext = (coinNext + 1) % HOMESICK_SOUNDS;
    if (coinCount < HOMESICK_SOUNDS) coinCount++;
    playSound(CLIP_COIN);
  }
}

void updateLight() {
  uint32_t now = millis();
  uint32_t t = now - stateStart;
  switch (state) {
    case FADE_UP:
      level = fadeFrom + (1.0f - fadeFrom) * min(1.0f, t / (float)FADE_UP_MS);
      if (t >= FADE_UP_MS) { state = HOLD; stateStart = now; level = 1.0f; }
      break;
    case HOLD:
      level = 1.0f;
      if (t >= HOLD_MS) { state = FADE_DOWN; stateStart = now; }
      break;
    case FADE_DOWN:
      level = 1.0f - min(1.0f, t / (float)FADE_DOWN_MS);
      if (t >= FADE_DOWN_MS) { state = OFF; level = 0.0f; lightOffAtMs = now; }
      break;
    case OFF:
      level = 0.0f;
      break;
  }
  float out = level;
  if (pulsing) {
    if (now - pulseStart < PULSE_MS) out *= 0.3f;
    else pulsing = false;
  }
  writeLight(out);
}

// ======================================================
void goToSleep(bool adxlOk = true);

// Accelerometer not found: 3 short dim blinks, repeated.
// TEST_MODE: repeats forever (with a serial message) so it can be debugged on the bench.
// Normal use: a few repeats, then deep sleep with a timer retry, so a loose ADXL wire
// can't keep the board awake (~37 mA) and flatten the battery.
const int      ERROR_BLINK_CYCLES = 3;
const uint64_t ADXL_RETRY_S       = 600;   // 10 min between retries while the ADXL is missing

void adxlError() {
  for (int cycle = 0; TEST_MODE || cycle < ERROR_BLINK_CYCLES; cycle++) {
    for (int i = 0; i < 3; i++) {
      writeLight(0.4f); delay(150);
      writeLight(0.0f); delay(150);
    }
    Serial.println("ADXL345 not found at 0x53 - check wiring, CS->3V3, SDO->GND");
    delay(1000);
  }
  goToSleep(false);
}

void goToSleep(bool adxlOk) {
  waitAudio(true);                           // let a sound finish and the amp turn off
  writeLight(0.0f);
  ledcDetach(PIN_LIGHT);
  pinMode(PIN_LIGHT, OUTPUT);
  digitalWrite(PIN_LIGHT, LOW);
  digitalWrite(PIN_AMP_SD, LOW);
  rtc_gpio_hold_en((gpio_num_t)PIN_LIGHT);   // keep both low through deep sleep
  rtc_gpio_hold_en((gpio_num_t)PIN_AMP_SD);

  if (adxlOk) {
    adxlRead(REG_INT_SOURCE);                 // clear latch; a later tap re-raises INT1
    esp_sleep_enable_ext0_wakeup((gpio_num_t)PIN_TAP_INT, 1);  // level-triggered: no missed taps
    rtc_gpio_pullup_dis((gpio_num_t)PIN_TAP_INT);
    rtc_gpio_pulldown_en((gpio_num_t)PIN_TAP_INT);
    // battery check: silent every 6 h, alert every 5 min once low
    uint64_t s = (battLow || battCritical) ? BATT_CHECK_LOW_S : BATT_CHECK_OK_S;
    esp_sleep_enable_timer_wakeup(s * 1000000ULL);
  } else {
    // ADXL missing: INT1 can't be trusted (a half-connected wire could hold it high and
    // wake the board over and over), so wake only on the timer and try again.
    esp_sleep_enable_timer_wakeup(ADXL_RETRY_S * 1000000ULL);
  }
  esp_deep_sleep_start();
}

// ---------------- Serial tuning (TEST_MODE) ----------------
// t<n>  tap threshold, n x 62.5 mg (1-255)
// d<n>  tap duration,  n x 625 us  (1-255)
// m<n>  max brightness percent (1-100)
// l<n>  tap lockout ms (0-2000)
// s<n>  volume percent (0-VOLUME_MAX_PCT); saved
// e<n>  coin tail ms counted as "after the sound" (0-400); saved
// p     play the coin sound (no light)
// a     play the low-battery alert
// r     say the battery voltage
// v     read battery now
// c<n>  calibrate: n = battery mV measured with a meter at B+/B- (c0 = reset to 1.0); saved
// b<n>  low-battery alert threshold, mV (2500-4500)
// x<n>  cutoff threshold (no light), mV (2500-4500)
// ?     show settings
const char *resetReasonText() {
  esp_reset_reason_t rr = esp_reset_reason();
  return rr == ESP_RST_BROWNOUT  ? "BROWNOUT (supply dipped too low)" :
         rr == ESP_RST_POWERON   ? "power-on" :
         rr == ESP_RST_SW        ? "software (e.g. after upload)" :
         rr == ESP_RST_PANIC     ? "PANIC (crash)" :
         (rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT || rr == ESP_RST_WDT) ? "WATCHDOG" :
         rr == ESP_RST_USB       ? "USB" :
         rr == ESP_RST_DEEPSLEEP ? "deep-sleep wake" : "other";
}

void printSettings() {
  Serial.printf("last reset: %s\n", resetReasonText());
  Serial.printf("threshold=%u (%.2f g)  duration=%u (%.1f ms)  lockout=%u ms  maxBright=%u%%\n",
                tapThreshold, tapThreshold * 0.0625f,
                tapDuration, tapDuration * 0.625f, tapLockoutMs, maxBrightPct);
  Serial.printf("volume=%u%% (cap %u%%)  coinTail=%u ms  audio=%s\n", volumePct, VOLUME_MAX_PCT,
                coinTailMs, audioOk ? "ok" : "I2S FAILED");
  Serial.printf("battLow=%u mV  battCut=%u mV  battCal=%.4f\n", battLowMv, battCutMv, battCal);
}

void handleSerial() {
  if (!Serial.available()) return;
  String line = Serial.readStringUntil('\n');
  line.trim();
  if (line.length() == 0) return;
  char cmd = line.charAt(0);
  int n = line.substring(1).toInt();
  switch (cmd) {
    case 't': if (n >= 1 && n <= 255) { tapThreshold = n; adxlWrite(REG_THRESH_TAP, n); } break;
    case 'd': if (n >= 1 && n <= 255) { tapDuration = n;  adxlWrite(REG_DUR, n); } break;
    case 'm': if (n >= 1 && n <= 100) { maxBrightPct = n; } break;
    case 'l': if (n >= 0 && n <= 2000) { tapLockoutMs = n; } break;
    case 's':
      if (n >= 0 && n <= VOLUME_MAX_PCT) {
        volumePct = n;
        prefs.begin("coin", false);
        prefs.putUChar("vol", volumePct);
        prefs.end();
      }
      break;
    case 'e':
      if (n >= 0 && n <= 400) {
        coinTailMs = n;
        prefs.begin("coin", false);
        prefs.putUShort("tail", coinTailMs);
        prefs.end();
      }
      break;
    case 'p': playSound(CLIP_COIN); break;
    case 'r': speakVoltage(false); break;
    case 'a': lowBattAlert(); break;
    case 'b': if (n >= 2500 && n <= 4500) { battLowMv = n; } break;
    case 'x': if (n >= 2500 && n <= 4500) { battCutMv = n; } break;
    case 'c': {
      if (n == 0) {
        battCal = 1.0f;
      } else if (n >= 2500 && n <= 4500) {
        uint32_t raw = readBattUncalMv();
        if (raw > 0) battCal = (float)n / raw;
        Serial.printf("ADC (uncalibrated) %lu mV, meter %d mV\n", (unsigned long)raw, n);
      }
      prefs.begin("coin", false);
      prefs.putFloat("bcal", battCal);
      prefs.end();
      break;
    }
    case 'v': break;   // reading printed below
  }
  printBattery(updateBattery(batteryRested()));
  printSettings();
}

// ======================================================
void setup() {
  // release pins held during deep sleep
  rtc_gpio_hold_dis((gpio_num_t)PIN_LIGHT);
  rtc_gpio_hold_dis((gpio_num_t)PIN_AMP_SD);

  pinMode(PIN_AMP_SD, OUTPUT);
  digitalWrite(PIN_AMP_SD, LOW);

  ledcAttach(PIN_LIGHT, PWM_FREQ, PWM_BITS);
  ledcWrite(PIN_LIGHT, 0);

  esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  bool wokeByTap   = (cause == ESP_SLEEP_WAKEUP_EXT0);
  bool wokeByTimer = (cause == ESP_SLEEP_WAKEUP_TIMER);
  bool powerOn     = (cause == ESP_SLEEP_WAKEUP_UNDEFINED);  // reset / power-up
  rtc_gpio_deinit((gpio_num_t)PIN_TAP_INT);   // back to normal GPIO after ext0 wake
  pinMode(PIN_TAP_INT, INPUT_PULLDOWN);

  // Battery first, while the light and amp are still off (a few ms).
  prefs.begin("coin", true);
  battCal   = prefs.getFloat("bcal", 1.0f);
  volumePct = min(prefs.getUChar("vol", volumePct), VOLUME_MAX_PCT);
  coinTailMs = min(prefs.getUShort("tail", coinTailMs), (uint16_t)400);
  prefs.end();
  analogSetPinAttenuation(PIN_BATT, ADC_11db);
  // Only timer wakes and power-up count as rested; a tap may come right after a light cycle.
  bool battValid = updateBattery(wokeByTimer || powerOn);

  audioInit();
  if (wokeByTap) {                             // start light + sound before anything slow
    readoutTap(millis());                      // the wake tap counts towards the 5 taps
    onTap();
  }

  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);                    // don't stall when USB is unplugged
  Wire.begin(PIN_SDA, PIN_SCL, 400000);
  if (!adxlInit()) adxlError();                // does not return

  if (TEST_MODE) {
    delay(1500);                               // give USB serial time to connect
    Serial.println("Coin Light stage 2 - TEST_MODE (no sleep)");
    Serial.printf("Last reset: %s\n", resetReasonText());
    Serial.println("Commands: t<n> threshold, d<n> duration, l<n> lockout ms, m<n> max brightness %,");
    Serial.println("          s<n> volume %, e<n> coin tail ms, p play coin, a alert, r say voltage,");
    Serial.println("          v battery, c<mV> calibrate to meter, b<mV> low alert, x<mV> cutoff, ? settings");
    printBattery(battValid);
    printSettings();
    lastBattCheckMs = millis();
  } else if (wokeByTimer) {
    // battery-check wake (or ADXL retry that succeeded): alert if low, then straight back to sleep
    if (battLow || battCritical) lowBattAlert();
    goToSleep();
  } else if (powerOn) {
    // cold power-up: one short blink to show it's alive, then sleep
    writeLight(0.5f); delay(200); writeLight(0.0f);
    if (battLow || battCritical) { delay(400); alertPending = true; }
  }
}

void loop() {
  if (digitalRead(PIN_TAP_INT)) {
    uint8_t axes = adxlRead(REG_ACT_TAP_STATUS);
    uint8_t src  = adxlRead(REG_INT_SOURCE);   // clears INT1
    if (src & INT_SINGLE_TAP) {
      uint32_t now = millis();
      bool locked = tapLocked(now);
      if (TEST_MODE) {
        Serial.printf("%s axes:%s%s%s  +%lu ms  batt %u mV%s\n", locked ? "  ignored" : "TAP    ",
                      (axes & 0x04) ? " X" : "", (axes & 0x02) ? " Y" : "", (axes & 0x01) ? " Z" : "",
                      (unsigned long)(now - lastRawTapMs), readBattMv(),
                      soundPlaying ? "  (sound playing)" : "");
      }
      lastRawTapMs = now;
      if (readoutTap(now)) {                   // 5 taps in <1.5 s: say the voltage, cut any sound
        if (!locked) onTap(false);
        speakVoltage(true);
      } else if (!locked) {
        onTap();
      }
    }
  }

  LightState before = state;
  updateLight();

  if (TEST_MODE) {
    // track the battery sag while lit; report the lowest reading when the light goes off
    if (state != OFF && millis() - lastSagSampleMs >= SAG_SAMPLE_MS) {
      lastSagSampleMs = millis();
      cycleMinMv = min(cycleMinMv, readBattMv());
    }
    if (before != OFF && state == OFF) {
      Serial.printf("light off: lowest battery while lit %u mV, now %u mV  |  volume=%u%% coinTail=%u ms "
                    "maxBright=%u%% audio=%s  last reset: %s\n", cycleMinMv, readBattMv(),
                    volumePct, coinTailMs, maxBrightPct, audioOk ? "ok" : "FAILED", resetReasonText());
      cycleMinMv = 0xFFFF;
    }
  }

  if (state == OFF && alertPending) {          // tap while low: alert after the light is off
    lowBattAlert();
    alertPending = false;
  }

  if (TEST_MODE) {
    handleSerial();
    // stand-in for the deep-sleep battery timer: check at rest, alert if low
    if (state == OFF && millis() - lastBattCheckMs >= TEST_BATT_PERIOD_MS) {
      lastBattCheckMs = millis();
      bool valid = updateBattery(batteryRested());
      printBattery(valid);
      if (valid && (battLow || battCritical)) lowBattAlert();
    }
  } else {
    // Stay awake while a USB host (PC) is attached so it can be re-flashed without BOOT:
    // tap once after plugging in. isPlugged() = host sending USB frames (a plain charger
    // sends none, so it still sleeps). It can flap briefly, so require 1 s unplugged.
    static uint32_t usbSeenMs = 0;
    static bool usbAwake = false;
    if (Serial.isPlugged()) {
      usbSeenMs = millis();
      if (!usbAwake) { usbAwake = true; Serial.println("USB host connected: staying awake"); }
    }
    if (state == OFF && !audioBusy && !soundPlaying && (!usbAwake || millis() - usbSeenMs > 1000)) goToSleep();
  }
  delay(2);
}

/* ---------------- Wiring notes ----------------
SuperMini row A (from USB end): 5V, GND, 3V3, GP13, GP12, GP11, GP10, GP9, GP8
SuperMini row B (from USB end): TX, RX, GP1, GP2, GP3, GP4, GP5, GP6, GP7

ADXL345 -> row A, five neighbouring pins:
  GND -> GND, VCC -> 3V3, INT1 -> GP13, SDA -> GP12, SCL -> GP11
  On the GY-291 itself: CS -> VCC, SDO -> GND (short jumpers on the board)

Light:
  Battery+ (after switch) -> panel +
  panel - -> MOSFET drain
  MOSFET source -> battery- (same point as the B- pad lead)
  MOSFET gate -> 100R -> GP2;  100k from gate to source (solder on the MOSFET legs)

Battery sense (GP1, row B 3rd pin from USB end):
  B+ -> 1M -> GP1 -> 1M -> GND, plus 100 nF from GP1 to GND

Amp (MAX98357A):
  BCLK -> GP10, LRC -> GP9, DIN -> GP8, SD -> GP7
  VIN -> battery+ (B+ splice), GND -> battery- (B- side, never the drain side)
  220-470 uF electrolytic across VIN/GND at the amp (stripe to GND)
  GAIN: unconnected = 9 dB (current), 100k to GND = 15 dB (max)
  Speaker (8 ohm 1 W) across the amp's + and - only; neither side to GND
------------------------------------------------ */
