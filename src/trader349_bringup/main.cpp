// Trader board firmware -- Waveshare ESP32-S3-Touch-LCD-3.49 (172x640).
//
// Puts the ticker board (the 172x640 panel designed in the ticker-board
// skill) onto real glass. The panel's native resolution IS 172x640, so the
// web preview transfers pixel-for-pixel: same layout constants, same
// palette, same blocks.
//
// WHERE THE MATH LIVES
// --------------------
// The math lives on the rig: tools/ota_service.py serves /api/state with
// Heiken-Ashi candles, VWAP, the measured signal and per-session hit rates.
// The board is a display client -- it polls every 5 minutes (one full 5m
// bar, matching the web panel's REFRESH_MS) and draws what it is given.
// Nothing is recomputed here; do not add arithmetic to this file.
//
// DATA FLOW
//   GET http://<rig>:8766/api/state?symbol=QQQ
//     -> ArduinoJson parse -> draw into the PSRAM sprite -> flush to panel.
// The rig host comes from speech_config.h (TTS_HOST -- the same machine
// that runs the TTS service; the ticker service listens on 8766 there).
//
// SERIAL COMMANDS (USB CDC, same console as the boot log)
//   dump     stream the framebuffer RGB565 for pixel proof
//   refresh  force a fetch now
//   sym XXX  switch symbol (e.g. sym SPY), then refetch
//   status   print what the board currently shows

#include <Arduino.h>
#include <M5GFX.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <freertos/FreeRTOS.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <cstdarg>
#include <cstring>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"

#include "../display349/display349.h"
#include "../display349/touch349.h"
#include "../display349/audio349.h"
// Wi-Fi credentials + the rig address live in a local, gitignored header:
// copy speech_config.h.example to speech_config.h and fill it in (or run
// tools/make_speech_config.sh). The __has_include guard lets the firmware
// build with no config at all -- it compiles with placeholders and simply
// never connects, so a clean checkout builds.
#if __has_include("../display349/speech_config.h")
#include "../display349/speech_config.h"
#endif
#ifndef WIFI_SSID
#define WIFI_SSID "CHANGE-ME"
#endif
#ifndef WIFI_PASS
#define WIFI_PASS "CHANGE-ME"
#endif
#ifndef TTS_HOST
#define TTS_HOST "192.0.2.1"
#endif
#include "ota349.h"

// The ticker service runs on the same rig as the TTS service: same host
// (speech_config.h's TTS_HOST), different port.
#define TICKER_PORT 8766

#define REFRESH_MS 60000UL   // 1 minute -- Johnny wants the chart fresh every minute
#define RETRY_MS    30000UL   // on fetch failure, try again sooner

// ---------------------------------------------------------------- fonts
// DejaVu proportional fonts ship with M5GFX as ready-made lgfx objects
// (lgfx::fonts::DejaVu9/12/18 -- declared in lgfx_fonts.hpp, defined in
// lgfx_fonts.cpp). Sizes match the web renderer: 9px small text, 12px
// signal state, 18px header (the web uses 15px; 18 is the nearest DejaVu
// step that fits). Do NOT include the raw Adafruit-format font headers
// (lgfx/Fonts/Custom/DejaVu*.h) on top of these: they declare the same
// fonts a second time at global scope and every reference goes ambiguous.

// ---------------------------------------------------------------- layout
// The panel is mounted HORIZONTALLY, so the ticker reads across a 640x172
// landscape frame instead of the native 172x640 portrait. The controller
// frame is still 172 columns x 640 rows; display349::flushLandscape()
// transposes this buffer into it. Sections sit side by side:
//   zone A (quote) | zone B (chart) | zone C (signal + stats)
static constexpr int W = 640, H = 172;
static constexpr int ZA_W = 150;               // zone A: quote   x 0..149
static constexpr int ZB_X = 150, ZB_W = 320;   // zone B: chart   x 150..469
static constexpr int ZC_X = 470, ZC_W = 170;   // zone C: signal  x 470..639
static constexpr int CHART_X = ZB_X + 2;       // candle box inside zone B
static constexpr int CHART_W = ZB_W - 4;       // 316 px of candles
static constexpr int CHART_TOP = 16;
static constexpr int CHART_H = 130;   // 16..146, leaves a band below for the time axis

// ---------------------------------------------------------------- palette
static constexpr uint16_t c565(uint8_t r, uint8_t g, uint8_t b) {
  // RGB565 = 5 red / 6 green / 5 blue. Green keeps 6 bits (>>2), NOT >>5 --
  // >>5 crushed the green channel to 3 bits, turning every green into a dark
  // muddy blue-teal (the "weird colour" on the panel). Red/blue are >>3.
  return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}
namespace pal {
constexpr uint16_t bg        = c565(0x00, 0x00, 0x00);
constexpr uint16_t headerBg  = c565(0x00, 0x00, 0x00);
constexpr uint16_t grid      = c565(0x1a, 0x1f, 0x2e);
constexpr uint16_t line      = c565(0x37, 0x41, 0x51);
constexpr uint16_t text      = c565(0xe5, 0xe7, 0xeb);
constexpr uint16_t muted     = c565(0x9c, 0xa3, 0xaf);
constexpr uint16_t green     = c565(0x4a, 0xde, 0x80);
constexpr uint16_t greenFill = c565(0x15, 0x80, 0x3d);
constexpr uint16_t red       = c565(0xf8, 0x71, 0x71);
constexpr uint16_t redFill   = c565(0xb9, 0x1c, 0x1c);
constexpr uint16_t amber     = c565(0xfb, 0xbf, 0x24);
constexpr uint16_t blue      = c565(0x60, 0xa5, 0xfa);
constexpr uint16_t wideFill  = c565(0x4b, 0x55, 0x63);
}  // namespace pal

// ---------------------------------------------------------------- state
M5Canvas canvas;
JsonDocument g_doc;
bool g_haveData = false;
char g_symbol[12] = "AMD";
bool g_touchOk = false;
Preferences g_prefs;          // NVS: persists the landscape orientation
int g_flipIndex = 0;          // 0..3, cycled by a tap (see loop())
uint32_t g_lastFetchMs = 0;
bool g_forceFetch = true;
uint32_t g_lastTouchMs = 0;
uint32_t g_frames = 0;
bool g_hbOn = false;          // 1 Hz heartbeat '$' on/off (Johnny 24 Dec)
bool g_audioOk = false;       // speaker up -- signal-flip beeps (Johnny 24 Dec)
// The speaker self-test's verdict (Johnny 29 Dec). g_spkPeak is the peak
// the MICROPHONE measured while the board played a 1 kHz tone through the
// speaker: a non-zero number proves the tone reached the air, with no human
// ear in the loop. -1 means the test has never run.
int g_spkPeak = -1;
bool g_spkMicOk = false;      // the mic was up during that test
char g_prevSigLabel[24] = ""; // previous "STATE DIRECTION" label, for flip beeps
// Candle-colour flip beeps (Johnny 1 Jan 2027): the LATEST bar's colour,
// tracked across polls. -1 = no reading yet (the first fetch only records),
// 0 = the bar is RED, 1 = the bar is GREEN. A flip RED<->GREEN beeps:
// green->red is ONE low tone, red->green is a DOUBLE high tone.
int g_prevCandleColor = -1;
// A fetch that fails must NOT move the colour state: the bar did not change,
// the board simply could not see it. Otherwise a network blip would be
// indistinguishable from a real colour flip.
// Battery monitor (Johnny 25 Dec): the 18650 is sensed through a 3:1
// divider on GPIO4 = ADC1 channel 3 (Waveshare 01_ADC_Test recipe).
adc_oneshot_unit_handle_t g_adcUnit = nullptr;
adc_cali_handle_t g_adcCali = nullptr;   // curve-fitting (eFuse) calibration
float g_battPct = -1.0f;                 // last capacity %, -1 = not read yet
uint32_t g_battLastMs = 0;               // ADC read throttle

enum class DumpState { Idle, Header, Payload };
DumpState g_dumpState = DumpState::Idle;
size_t g_dumpOffset = 0;
char g_line[64];
size_t g_lineLen = 0;

// ---------------------------------------------------------------- helpers
void px(int x, int y, int w, int h, uint16_t col) {
  if (w <= 0 || h <= 0) return;
  canvas.fillRect(x, y, w, h, col);
}

void drawLine(int x1, int y1, int x2, int y2, uint16_t col) {
  canvas.drawLine(x1, y1, x2, y2, col);
}

// Mirrors the web renderer's txt(): origin is the TOP-LEFT of the text
// box, optional right-align, and ellipsization when the string cannot fit
// maxW -- the panel edge would otherwise clip it and read as a bug.
void txt(const char* s, int x, int y, uint16_t col, const lgfx::IFont* font,
         bool rightAlign = false, int maxW = 0) {
  char buf[128];
  snprintf(buf, sizeof(buf), "%s", s ? s : "");
  if (maxW > 0 && canvas.textWidth(buf, font) > maxW) {
    char probe[160];
    while (strlen(buf) > 1) {
      snprintf(probe, sizeof(probe), "%s...", buf);
      if (canvas.textWidth(probe, font) <= maxW) break;
      buf[strlen(buf) - 1] = '\0';
    }
    strncat(buf, "...", sizeof(buf) - strlen(buf) - 1);
  }
  canvas.setTextColor(col);
  canvas.setFont(font);
  const int tw = canvas.textWidth(buf, font);
  canvas.setCursor(rightAlign ? x - tw : x, y);
  canvas.print(buf);
}

void drawBootScreen(const char* status) {
  canvas.fillSprite(pal::bg);
  px(0, 0, W, 34, pal::headerBg);
  px(0, 33, W, 1, pal::line);
  txt("TICKER BOARD", 6, 7, pal::text, &lgfx::fonts::DejaVu12, false, W - 12);
  txt(status, 6, 22, pal::muted, &lgfx::fonts::DejaVu9, false, W - 12);
  display349::flushLandscape(canvas.getBuffer());
}

// ---------------------------------------------------------------- battery
// Johnny 25 Dec: remaining capacity at the bottom-left corner. The board
// senses the 18650 through a 3:1 divider on GPIO4 (ADC1 channel 3) -- the
// same recipe as Waveshare's 01_ADC_Test demo. Curve-fitting calibration
// (from the eFuse) gives an accurate pin voltage; x3 recovers the cell
// voltage, which maps to a percentage on the standard Li-ion curve.

static float liionPercent(float v) {
  // No-load Li-ion discharge curve: cell voltage -> capacity %.
  static const float kv[] = {4.20f, 4.11f, 4.02f, 3.98f, 3.92f, 3.87f,
                             3.82f, 3.79f, 3.74f, 3.68f, 3.50f, 3.30f};
  static const float pk[] = {100, 90, 80, 70, 60, 50, 40, 30, 20, 10, 5, 0};
  const int n = sizeof(kv) / sizeof(kv[0]);
  if (v >= kv[0]) return 100.0f;
  if (v <= kv[n - 1]) return 0.0f;
  for (int i = 0; i + 1 < n; ++i) {
    if (v <= kv[i] && v > kv[i + 1]) {
      const float f = (v - kv[i + 1]) / (kv[i] - kv[i + 1]);
      return pk[i + 1] + f * (pk[i] - pk[i + 1]);
    }
  }
  return 0.0f;
}

static void initBatteryAdc() {
  adc_oneshot_unit_init_cfg_t uc = { .unit_id = ADC_UNIT_1 };
  if (adc_oneshot_new_unit(&uc, &g_adcUnit) != ESP_OK) {
    g_adcUnit = nullptr;
    Serial.println("trader349: battery ADC unit init FAILED");
    return;
  }
  adc_oneshot_chan_cfg_t cc = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12 };
  adc_oneshot_config_channel(g_adcUnit, ADC_CHANNEL_3, &cc);
  // Curve-fitting calibration is optional: if the scheme cannot be created
  // we fall back to a rough linear scale so the indicator still works.
  adc_cali_curve_fitting_config_t kc = {
    .unit_id = ADC_UNIT_1, .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12,
  };
  g_adcCali = nullptr;
  if (adc_cali_create_scheme_curve_fitting(&kc, &g_adcCali) != ESP_OK) {
    g_adcCali = nullptr;
    Serial.println("trader349: battery ADC calibration unavailable -- linear fallback");
  }
}

static float readBatteryPercent() {
  if (!g_adcUnit) return -1.0f;
  int raw = 0;
  if (adc_oneshot_read(g_adcUnit, ADC_CHANNEL_3, &raw) != ESP_OK) return -1.0f;
  int mv = 0;
  if (g_adcCali) {
    adc_cali_raw_to_voltage(g_adcCali, raw, &mv);
  } else {
    mv = (int)((float)raw * 3300.0f / 4095.0f);  // rough linear fallback
  }
  const float cellV = (mv / 1000.0f) * 3.0f;  // 3:1 divider -> cell voltage
  return liionPercent(cellV);
}

static void drawBattery() {
  // Refresh the cell reading at most every 5 s: the ADC is cheap but the
  // percentage only drifts slowly, and this keeps the digits from flicker.
  const uint32_t now = millis();
  if (g_battPct < 0.0f || now - g_battLastMs >= 5000) {
    g_battLastMs = now;
    g_battPct = readBatteryPercent();
  }
  // Bottom-left corner of zone A: battery shell + fill + percent.
  const int bx = 6, by = H - 22, bw = 34, bh = 15;
  px(bx, by, bw, bh, pal::line);                    // shell outline
  px(bx + 1, by + 1, bw - 2, bh - 2, pal::bg);      // hollow interior
  px(bx + bw, by + (bh / 2) - 2, 2, 4, pal::line);  // positive terminal nub
  const float pct = g_battPct;
  if (pct >= 0.0f) {
    const int fillW = (int)((bw - 4) * pct / 100.0f + 0.5f);
    // Johnny 25 Dec: the status colour is the AMD text colour at every
    // charge level -- no green/amber/red thresholds.
    const uint16_t col = pal::text;
    if (fillW > 0) px(bx + 2, by + 2, fillW, bh - 4, col);
    char p[8];
    snprintf(p, sizeof(p), "%d%%", (int)(pct + 0.5f));
    txt(p, bx + bw + 5, by + 1, col, &lgfx::fonts::DejaVu9);
  } else {
    txt("--", bx + bw + 5, by + 1, pal::muted, &lgfx::fonts::DejaVu9);
  }
}

// ---------------------------------------------------------------- OTA status
// Johnny 31 Dec: the OTA state beside the battery, so the glass says whether
// the board is current without needing the rig's journal.
//
// The rig's manifest check runs every 5 min, so this line is the BOARD's own
// view of its firmware -- and, just as usefully, the failure that cost us an
// 8-hour outage on 30 Dec: when the laptop left the 'tts' network the board
// could not reach the rig at all, and that is exactly what "OTA ERR" means.
// The DATA line already goes stale in that case; this line names the reason.
//
//   OTA UPD  an image is downloading right now (amber)
//   OTA OK   the last check succeeded and the rig offers what is running (green)
//   OTA ERR  the rig was unreachable, or a newer image exists that could not
//            be applied (red)
//   OTA --   no check has completed yet -- the first one waits 60 s after
//            boot so it never competes with the boot for the network (muted)
static void drawOtaStatus() {
  const char* label;
  uint16_t col;
  const char* avail = ota349::availableVersion();
  if (ota349::busy()) {
    label = "OTA UPD";
    col = pal::amber;
  } else if (ota349::checks() == 0 || avail[0] == '\0') {
    label = "OTA --";
    col = pal::muted;
  } else if (!ota349::lastCheckOk()) {
    label = "OTA ERR";
    col = pal::red;
  } else if (strcmp(avail, ota349::version()) != 0) {
    // A newer image exists but is not being applied: the pull failed and the
    // board stayed on the running image. The next check will try again.
    label = "OTA ERR";
    col = pal::red;
  } else {
    label = "OTA OK";
    col = pal::green;
  }
  // Sits to the RIGHT of the battery's percent text, on the same baseline.
  // x=76 clears a full "100%" (which ends around x=72) and still lands well
  // inside zone A (ZA_W=150).
  txt(label, 76, H - 21, col, &lgfx::fonts::DejaVu9);
}

// ---------------------------------------------------------------- fetch
bool fetchState();

// ---------------------------------------------------------------- draw
// Landscape layout (panel mounted horizontally): zone A quote on the left,
// HA candle strip with VWAP across the middle, signal + hit rate + caveats
// on the right. Same data, same colours, same content rules as the web
// renderer -- rearranged side by side for the wide axis.
void draw() {
  canvas.fillSprite(pal::bg);

  const char* sess = g_doc["session"] | "regular";
  JsonArray bars = g_doc["bars"].as<JsonArray>();
  const int n = bars.size();

  // ---- zone A: the quote (left) ----
  px(0, 0, ZA_W, H, pal::headerBg);
  px(ZA_W - 1, 0, 1, H, pal::line);
  const char* sym = g_doc["symbol"] | g_symbol;
  // Johnny 25 Dec: symbol back to green. (It only LOOKED green before the
  // byte-order fix -- the scramble turned #e5e7eb green; this is the real #4ade80.)
  txt(sym, 6, 6, pal::green, &lgfx::fonts::DejaVu18, false, 70);
  float lastC = 0.0f, prevC = 0.0f;
  if (n >= 1 && bars[n - 1]["c"].is<float>()) lastC = bars[n - 1]["c"].as<float>();
  if (n >= 2 && bars[n - 2]["c"].is<float>()) prevC = bars[n - 2]["c"].as<float>();
  const float chg = prevC != 0.0f ? (lastC - prevC) / prevC * 100.0f : 0.0f;
  const uint16_t priceCol = chg >= 0.0f ? pal::green : pal::red;
  char price[16];
  if (n >= 1 && bars[n - 1]["c"].is<float>()) snprintf(price, sizeof(price), "%.2f", lastC);
  else snprintf(price, sizeof(price), "--");
  // Johnny 25 Dec: the price sits BELOW the symbol, not beside it.
  txt(price, 6, 32, priceCol, &lgfx::fonts::DejaVu18, false, ZA_W - 12);
  const bool overnight = (strcmp(sess, "overnight") == 0);
  txt(overnight ? "OVERNIGHT 5m" : "REGULAR 5m", 6, 58,
      overnight ? pal::amber : pal::blue, &lgfx::fonts::DejaVu9, false, ZA_W - 12);
  if (g_doc["stale_minutes"].is<float>()) {
    char age[16];
    snprintf(age, sizeof(age), "%dm old", (int)(g_doc["stale_minutes"].as<float>() + 0.5f));
    txt(age, 6, 72, pal::muted, &lgfx::fonts::DejaVu9, false, ZA_W - 12);
  }
  if (n >= 1 && bars[n - 1]["vwap"].is<float>()) {
    char lbl[24];
    snprintf(lbl, sizeof(lbl), "VWAP %.2f", bars[n - 1]["vwap"].as<float>());
    txt(lbl, 6, 86, pal::amber, &lgfx::fonts::DejaVu9, false, ZA_W - 12);
  }
  // Johnny 25 Dec: firmware version stamp below the VWAP line, so the build
  // running on the glass is visible after every OTA. y=100 sits clear of the
  // battery (y=150). Muted -- it is metadata, not quote info.
  txt(TRADER_FIRMWARE_VERSION, 6, 100, pal::muted, &lgfx::fonts::DejaVu9, false, ZA_W - 12);
  // Diagnostic (Johnny 25 Dec): the speaker test came up silent and the audio
  // init result only goes to the serial console. Mirror it on the glass so we
  // can see whether the ES8311 came up without the USB cable. y=114 sits clear
  // between the version (y=100) and the battery (y=150).
  txt(g_audioOk ? "AUDIO OK" : "AUDIO FAIL", 6, 114,
      g_audioOk ? pal::green : pal::red, &lgfx::fonts::DejaVu9, false, ZA_W - 12);
  // The speaker self-test's verdict (Johnny 29 Dec): the peak the microphone
  // measured while the board played a 1 kHz tone through the speaker. A
  // healthy chain shows a real number; a silent one shows a tiny one. y=128
  // sits clear between this and the battery (y=150).
  if (g_spkPeak >= 0) {
    const bool spkOk = g_spkPeak > 2000;
    char spk[28];
    snprintf(spk, sizeof(spk), "SPK %s %d", spkOk ? "OK" : "SILENT", g_spkPeak);
    txt(spk, 6, 128, spkOk ? pal::green : pal::red,
        &lgfx::fonts::DejaVu9, false, ZA_W - 12);
  } else {
    txt("SPK --", 6, 128, pal::muted, &lgfx::fonts::DejaVu9, false, ZA_W - 12);
  }

  if (n <= 0) {
    txt("no bars", CHART_X, CHART_TOP + 10, pal::muted, &lgfx::fonts::DejaVu9);
    display349::flushLandscape(canvas.getBuffer());
    return;
  }

  // ---- price scale on CLOSES, not highs/lows: the overnight feed carries
  // stale carry-forward wicks; scaling on those would squash every real
  // candle flat. The wicks clip instead. ----
  float lo = 1e30f, hi = -1e30f;
  for (int i = 0; i < n; ++i) {
    const float c = bars[i]["c"].as<float>();
    if (c < lo) lo = c;
    if (c > hi) hi = c;
  }
  float pad = (hi - lo) * 0.08f;
  if (pad <= 0.0f) pad = 1.0f;
  lo -= pad;
  hi += pad;
  const float span = (hi - lo) != 0.0f ? hi - lo : 1.0f;
  auto Y = [&](float p) { return (float)(CHART_TOP + (hi - p) / span * CHART_H); };
  auto CLIP = [&](float y) {
    if (y < (float)CHART_TOP) return (float)CHART_TOP;
    if (y > (float)(CHART_TOP + CHART_H)) return (float)(CHART_TOP + CHART_H);
    return y;
  };

  // ---- grid ----
  for (int i = 0; i <= 4; ++i)
    px(CHART_X, CHART_TOP + i * CHART_H / 4, CHART_W, 1, pal::grid);

  // ---- candles: HA candlesticks -- a thin wick through a wide body ----
  const float slot = (float)CHART_W / n;
  int bodyW = (int)(slot - 1.0f);
  if (bodyW < 1) bodyW = 1;
  // A candlestick reads as a NARROW wick running through a WIDE body. The old
  // draw made the wick as wide as the body, so every candle was a solid slab
  // with a darker middle -- not a candle.
  const int wickW = bodyW >= 4 ? 2 : 1;
  for (int i = 0; i < n; ++i) {
    JsonObject b = bars[i];
    const float ho = b["ho"].as<float>(), hc = b["hc"].as<float>();
    const float hh = b["hh"].as<float>(), hl = b["hl"].as<float>();
    const bool up = hc >= ho;
    const bool wide = b["wide"] | false;
    const bool noVol = b["no_vol"] | false;
    const bool sig = b["sig"] | false;
    // One coherent candle colour -- green up, red down -- for wick AND body.
    // Wide outlier bars stay DIMMED GREY (Johnny's confirmed preference; the
    // web renderer is the reference and uses C.muted for them too). They are
    // the deliberate outlier indicator (trap 6) -- never the quote green.
    // 0.1.18 wrongly dropped the grey after a timed-out clarify; restored here.
    // Johnny 25 Dec: bullish bars are green (#4ade80); bearish stays red;
    // wide outliers stay dimmed grey.
    const uint16_t col = wide ? pal::muted : (up ? pal::green : pal::red);
    const int x = CHART_X + (int)(i * slot + (slot - bodyW) / 2.0f);
    const int cx = x + bodyW / 2;
    // wick: a thin centred line, high -> low, clipped to the chart box
    const int wy0 = (int)CLIP(Y(hh));
    const int wy1 = (int)CLIP(Y(hl));
    px(cx - wickW / 2, wy0, wickW, wy1 - wy0 > 1 ? wy1 - wy0 : 1, col);
    // body: the wide rectangle, open -> close. CLIP to the chart box so the body
    // never spills outside the panel (Johnny 24 Dec: "fit the bars inside the
    // chart panel") -- the same treatment the wicks already get.
    const float y0 = CLIP(Y(hc)), y1 = CLIP(Y(ho));
    const int by = (int)(y0 < y1 ? y0 : y1);
    const int bh = (int)(y1 > y0 ? y1 - y0 : y0 - y1);
    px(x, by, bodyW, bh > 1 ? bh : 1, col);
    if (sig) {
      px(x - 1, by - 1, bodyW + 2, 1, pal::amber);
      px(x - 1, by, 1, bh > 1 ? bh : 1, pal::amber);
      px(x + bodyW, by, 1, bh > 1 ? bh : 1, pal::amber);
    }
    if (noVol) px(x, CHART_TOP + CHART_H - 3, bodyW, 1, pal::line);
  }

  // ---- VWAP ----
  float prevX = -1.0f, prevY = -1.0f;
  for (int i = 0; i < n; ++i) {
    JsonObject b = bars[i];
    if (!b["vwap"].is<float>()) continue;
    const float x = CHART_X + i * slot + bodyW / 2.0f;
    const float y = Y(b["vwap"].as<float>());
    if (prevX >= 0.0f) drawLine((int)prevX, (int)prevY, (int)x, (int)y, pal::amber);
    prevX = x;
    prevY = y;
  }

  // ---- time axis below the chart (Johnny 24 Dec) ----
  // Four evenly spaced HH:MM labels under their bar plus a tick each. The bar
  // 't' is an ISO stamp; chars 11..15 are the local ET HH:MM.
  const int axisY = CHART_TOP + CHART_H;
  px(CHART_X, axisY, CHART_W, 1, pal::line);
  int lastLabelI = -1;
  for (int k = 0; k < 4; ++k) {
    const int i = (n - 1) * k / 3;
    if (i == lastLabelI || i < 0 || i >= n) continue;
    lastLabelI = i;
    const char* t = bars[i]["t"] | "";
    if (strlen(t) < 16) continue;
    char hm[6] = { t[11], t[12], t[13], t[14], t[15], '\0' };
    const float bcx = CHART_X + i * slot + bodyW / 2.0f;
    const int tw = canvas.textWidth(hm, &lgfx::fonts::DejaVu9);
    int tx = (int)bcx - tw / 2;
    if (tx < CHART_X) tx = CHART_X;
    if (tx + tw > CHART_X + CHART_W) tx = CHART_X + CHART_W - tw;
    px((int)bcx, axisY + 1, 1, 3, pal::line);
    txt(hm, tx, axisY + 5, pal::muted, &lgfx::fonts::DejaVu9);
  }

  // ---- zone C: signal + stats (right) ----
  px(ZC_X, 0, ZC_W, H, pal::headerBg);
  px(ZC_X - 1, 0, 1, H, pal::line);
  const char* state = g_doc["signal"]["state"] | "CLEAR";
  const char* dir = g_doc["signal"]["direction"] | "UP";
  const bool upDir = (strcmp(dir, "UP") == 0);
  const uint16_t big = upDir ? pal::green : pal::red;
  const int ax = ZC_X + 16, ay = 16;
  if (upDir) canvas.fillTriangle(ax, ay, ax - 9, ay + 16, ax + 9, ay + 16, big);
  else       canvas.fillTriangle(ax, ay + 16, ax - 9, ay, ax + 9, ay, big);
  char stateTxt[24];
  snprintf(stateTxt, sizeof(stateTxt), "%s %s", state, dir);
  txt(stateTxt, ZC_X + 32, 9, strcmp(state, "CLEAR") == 0 ? pal::muted : big,
      &lgfx::fonts::DejaVu12, false, ZC_W - 38);

  int zy = 34;
  JsonObject sessStats = g_doc["stats"]["signal"][sess];
  JsonObject base = g_doc["stats"]["base"][sess];
  if (sessStats["p_up"].is<float>()) {
    const float hr = sessStats["p_up"].as<float>();
    char l1[32];
    snprintf(l1, sizeof(l1), "%.1f%% up", hr * 100.0f);
    txt(l1, ZC_X + 6, zy, pal::text, &lgfx::fonts::DejaVu9, false, ZC_W - 12);
    zy += 14;
    if (base["p_up"].is<float>()) {
      const float b = base["p_up"].as<float>();
      const float ed = (hr - b) * 100.0f;
      char l2[40];
      snprintf(l2, sizeof(l2), "base %.1f%% %+.1fpp", b * 100.0f, ed);
      txt(l2, ZC_X + 6, zy, ed >= 0.0f ? pal::green : pal::red,
          &lgfx::fonts::DejaVu9, false, ZC_W - 12);
      zy += 14;
    }
  } else {
    txt("measuring...", ZC_X + 6, zy, pal::muted, &lgfx::fonts::DejaVu9, false, ZC_W - 12);
    zy += 14;
  }

  // ---- caveats, compact ----
  const int noVolBars = g_doc["quality"]["no_vol_bars"] | 0;
  const int totalBars = g_doc["quality"]["total_bars"] | 0;
  if (noVolBars > 0) {
    char q[32];
    snprintf(q, sizeof(q), "%d/%d NO volume", noVolBars, totalBars);
    txt(q, ZC_X + 6, zy, pal::amber, &lgfx::fonts::DejaVu9, false, ZC_W - 12);
    zy += 14;
  }
  const char* vwapBasis = g_doc["vwap_basis"] | "";
  txt(strcmp(vwapBasis, "volume") != 0 ? "VWAP: typical px" : "VWAP: volume-wtd",
      ZC_X + 6, zy, pal::muted, &lgfx::fonts::DejaVu9, false, ZC_W - 12);
  zy += 16;

  // ---- session split, compact ----
  txt("SAME RULE, OPPOSITE SIGN", ZC_X + 6, zy, pal::muted, &lgfx::fonts::DejaVu9,
      false, ZC_W - 12);
  zy += 15;
  const char* keys[2] = { "overnight", "regular" };
  for (int i = 0; i < 2; ++i) {
    JsonObject s2 = g_doc["stats"]["signal"][keys[i]];
    const bool hasP = s2["p_up"].is<float>();
    const float p = hasP ? s2["p_up"].as<float>() : 0.0f;
    const bool good = hasP && p >= 0.5f;
    char key[9];
    snprintf(key, sizeof(key), "%.8s", keys[i]);
    char line[40];
    if (hasP) snprintf(line, sizeof(line), "%s %.1f%%", key, p * 100.0f);
    else snprintf(line, sizeof(line), "%s -", key);
    txt(line, ZC_X + 6, zy, good ? pal::green : pal::red,
        &lgfx::fonts::DejaVu9, false, ZC_W - 12);
    zy += 14;
  }

  // ---- price move: arrow + session % (Johnny 24 Dec, third panel) ----
  // Session change = first bar's open -> latest close. Same green/red as the
  // candles. Sits in the free band below the stats so nothing is crowded out.
  float firstO = 0.0f;
  if (bars[0]["o"].is<float>()) firstO = bars[0]["o"].as<float>();
  const float sessChg = firstO != 0.0f ? (lastC - firstO) / firstO * 100.0f : 0.0f;
  const bool upMove = sessChg >= 0.0f;
  const uint16_t moveCol = upMove ? pal::green : pal::red;
  const int my = zy + 4;
  if (my + 14 < H) {
    if (upMove) canvas.fillTriangle(ZC_X + 13, my + 3, ZC_X + 6, my + 13, ZC_X + 20, my + 13, moveCol);
    else        canvas.fillTriangle(ZC_X + 13, my + 13, ZC_X + 6, my + 3, ZC_X + 20, my + 13, moveCol);
    char mv[16];
    snprintf(mv, sizeof(mv), "%+.2f%%", sessChg);
    txt(mv, ZC_X + 27, my + 2, moveCol, &lgfx::fonts::DejaVu9, false, ZC_W - 33);
  }

  // ---- battery capacity, bottom-left corner (Johnny 25 Dec) ----
  drawBattery();

  // ---- OTA state, beside the battery (Johnny 31 Dec) ----
  drawOtaStatus();

  // ---- heartbeat '$' (top-right corner): blinks 1 Hz so Johnny can see the
  // board is alive and not frozen. Toggled in loop(); redrawn from cache.
  if (g_hbOn) txt("$", W - 13, 1, pal::green, &lgfx::fonts::DejaVu12);

  ++g_frames;
  display349::flushLandscape(canvas.getBuffer());
}

// ---------------------------------------------------------------- fetch
bool fetchState() {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("trader: wifi not connected, skipping fetch");
    return false;
  }
  HTTPClient http;
  String url;
  url.reserve(96);
  url = "http://";
  url += TTS_HOST;
  url += ":";
  url += TICKER_PORT;
  url += "/api/state?symbol=";
  url += g_symbol;
  http.setConnectTimeout(8000);
  http.setTimeout(12000);
  if (!http.begin(url)) {
    Serial.printf("trader: http begin failed for %s\n", url.c_str());
    return false;
  }
  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    Serial.printf("trader: GET %s -> %d\n", url.c_str(), code);
    http.end();
    return false;
  }
  const String payload = http.getString();
  http.end();
  const DeserializationError err = deserializeJson(g_doc, payload);
  if (err) {
    Serial.printf("trader: json parse failed: %s\n", err.c_str());
    return false;
  }
  if (!g_doc["bars"].is<JsonArray>() || g_doc["bars"].size() == 0) {
    Serial.println("trader: response had no bars");
    return false;
  }
  // Signal-flip beeps (Johnny 24 Dec): CLEAR DOWN -> CLEAR UP plays a
  // rising two-tone, CLEAR UP -> CLEAR DOWN a falling two-tone. Only
  // those two CLEAR labels count; ARMED/REVERSED transitions stay
  // silent. The first fetch after boot only records the label.
  if (g_audioOk) {
    const char* st = g_doc["signal"]["state"] | "CLEAR";
    const char* dr = g_doc["signal"]["direction"] | "UP";
    char label[24];
    snprintf(label, sizeof(label), "%s %s", st, dr);
    if (g_prevSigLabel[0] != '\0') {
      if (strcmp(g_prevSigLabel, "CLEAR DOWN") == 0 &&
          strcmp(label, "CLEAR UP") == 0) {
        audio349::beep(659, 90);
        audio349::beep(988, 130);
        Serial.println("trader: CLEAR DOWN -> CLEAR UP (rising beep)");
      } else if (strcmp(g_prevSigLabel, "CLEAR UP") == 0 &&
                 strcmp(label, "CLEAR DOWN") == 0) {
        audio349::beep(440, 90);
        audio349::beep(330, 130);
        Serial.println("trader: CLEAR UP -> CLEAR DOWN (falling beep)");
      }
    }
    strcpy(g_prevSigLabel, label);
  }

  // Candle-colour flip beeps (Johnny 1 Jan 2027): when the LATEST bar's
  // colour flips RED->GREEN play a DOUBLE high tone; GREEN->RED plays ONE
  // low tone. This is what Johnny asked for: the bar turning red beeps, the
  // bar turning green beeps twice.
  //
  // The colour is the HA body's own colour -- the SAME `hc >= ho` test the
  // renderer uses for the drawn candle -- so the beep and the pixels on the
  // glass can never disagree about what colour the bar is.
  //
  // Edge-triggered: only a CHANGE beeps. The first fetch after boot only
  // records the colour, so powering the board on never beeps.
  if (g_audioOk) {
    JsonArray bars = g_doc["bars"].as<JsonArray>();
    const int n = bars.size();
    if (n >= 1) {
      JsonObject lastBar = bars[n - 1];
      const float ho = lastBar["ho"].as<float>();
      const float hc = lastBar["hc"].as<float>();
      // A wide outlier bar is drawn dimmed GREY, not red or green. It is the
      // deliberate outlier marker (trap 6), so it has no colour to flip and
      // must NOT fire a beep -- it would read as a red/green change that the
      // glass does not show.
      const bool wide = lastBar["wide"] | false;
      if (!wide) {
        const int color = (hc >= ho) ? 1 : 0;   // 1 = green, 0 = red
        if (g_prevCandleColor != -1 && color != g_prevCandleColor) {
          if (color == 0) {
            // GREEN -> RED: one low tone.
            audio349::beep(440, 120);
            Serial.println("trader: candle GREEN -> RED (single beep)");
          } else {
            // RED -> GREEN: a DOUBLE high tone. Two pulses with a SILENT
            // GAP between them -- without the gap the queue renders them as
            // one continuous 160 ms tone, which is not a double beep at all.
            audio349::beep(988, 80);
            audio349::beepSilence(140);
            audio349::beep(988, 80);
            Serial.println("trader: candle RED -> GREEN (double beep)");
          }
        }
        g_prevCandleColor = color;
      }
    }
  }
  g_haveData = true;
  draw();
  Serial.printf("trader: drew %s %s | %d bars | frame %lu | heap %lu\n",
                g_symbol, (const char*)(g_doc["session"] | "?"),
                (int)g_doc["bars"].size(), (unsigned long)g_frames,
                (unsigned long)ESP.getFreeHeap());
  return true;
}

// ---------------------------------------------------------------- serial
void handleCommand(const char* cmd) {
  if (strcmp(cmd, "dump") == 0) {
    g_dumpState = DumpState::Header;
    g_dumpOffset = 0;
  } else if (strcmp(cmd, "refresh") == 0) {
    g_forceFetch = true;
  } else if (strncmp(cmd, "sym ", 4) == 0) {
    const char* s = cmd + 4;
    while (*s == ' ') ++s;
    size_t len = strlen(s);
    while (len > 0 && s[len - 1] == ' ') --len;
    if (len > 0 && len < sizeof(g_symbol)) {
      memcpy(g_symbol, s, len);
      g_symbol[len] = '\0';
      g_forceFetch = true;
      Serial.printf("trader: symbol -> %s\n", g_symbol);
    }
  } else if (strcmp(cmd, "status") == 0) {
    Serial.printf("trader: sym=%s have_data=%d frames=%lu flush=%lu ferr=%lu heap=%lu\n",
                  g_symbol, g_haveData ? 1 : 0, (unsigned long)g_frames,
                  (unsigned long)display349::flushCount(),
                  (unsigned long)display349::flushErrors(),
                  (unsigned long)ESP.getFreeHeap());
  } else {
    Serial.printf("cmd? (use dump|refresh|sym <SYM>|status)\n");
  }
}

// Console input on this board lives on /dev/secondary, NOT fd 0.
//
// The primary console is UART0 (CONFIG_ESP_CONSOLE_UART_DEFAULT=y) and
// nothing is plugged into it, so read(0) returns nothing, ever -- the
// host's USB bytes sit in the USB-Serial-JTAG, the SECONDARY console,
// registered as the VFS node "/dev/secondary". Open that once and read
// it; keep fd 0 as a fallback. Do NOT use usb_serial_jtag_read_bytes():
// the IDF console does not install that driver's RX path and calling it
// faults (LoadProhibited at 0x4, usb_serial_jtag.c:252) -- reset loop.
// Do NOT use Serial.available()/Serial.read() either: HWCDC's rx_queue
// was never created (the console driver took the RX callback first), so
// available() returns -1 and input silently never arrives.
void serviceSerial() {
  uint8_t rx[64];
  int received = 0;

  // The secondary console as a VFS node, opened once and kept: the VFS
  // holds any buffered bytes across calls.
  static int s_secondaryFd = -1;
  if (s_secondaryFd < 0) {
    s_secondaryFd = open("/dev/secondary", O_RDONLY | O_NONBLOCK);
    if (s_secondaryFd >= 0) {
      Serial.printf("trader: console input on /dev/secondary (fd %d)\n",
                    s_secondaryFd);
    } else {
      static bool s_told = false;
      if (!s_told) {
        s_told = true;
        Serial.printf("trader: no /dev/secondary (errno %d) -- commands "
                      "will not arrive\n", errno);
      }
    }
  }
  if (s_secondaryFd >= 0) {
    const int n = read(s_secondaryFd, rx, sizeof(rx));
    if (n > 0) received = n;
  }
  if (received <= 0) {
    const int n = read(STDIN_FILENO, rx, sizeof(rx));
    if (n > 0) received = n;
  }
  if (received < 0) received = 0;

  for (int i = 0; i < received; ++i) {
    const char c = (char)rx[i];
    if (c == '\n' || c == '\r') {
      g_line[g_lineLen] = '\0';
      if (g_lineLen > 0) {
        Serial.printf("cmd: '%s'\n", g_line);
        Serial.flush();
        handleCommand(g_line);
      }
      g_lineLen = 0;
    } else if (g_lineLen < sizeof(g_line) - 1) {
      g_line[g_lineLen++] = c;
    }
  }
}

void setup() {
  Serial.begin(115200);
  delay(300);

  // The command channel must never block the render loop: fd 0 non-blocking.
  fcntl(STDIN_FILENO, F_SETFL, O_NONBLOCK);

  // Route ESP-IDF logs to the USB CDC so asserts are visible on the console.
  esp_log_set_vprintf([](const char* fmt, va_list args) -> int {
    char buf[256];
    const int n = vsnprintf(buf, sizeof(buf), fmt, args);
    if (n > 0 && !xPortInIsrContext()) {
      Serial.write(reinterpret_cast<const uint8_t*>(buf), n);
    }
    return n;
  });
  delay(200);

  Serial.printf("trader349: firmware %s booting (target %dx%d)\n",
                TRADER_FIRMWARE_VERSION, W, H);

  if (!display349::begin()) {
    Serial.println("FATAL: panel bring-up failed");
    return;
  }

  canvas.setPsram(true);
  canvas.setColorDepth(16);
  if (canvas.createSprite(W, H) == nullptr) {
    Serial.println("FATAL: canvas allocation failed");
    return;
  }
  // The web renderer's txt() puts the origin at the TOP of the text box
  // (textBaseline='top'); pin LGFX to the same datum so every y in the
  // layout means the same thing here as it does in index.html.
  canvas.setTextDatum(lgfx::textdatum_t::top_left);

  // Touchscreen DISABLED per Johnny (24 Dec): the touch controller is
  // never initialised, so no tap can affect anything. Orientation is
  // locked to the upright default below regardless.
  g_touchOk = false;
  Serial.printf("trader349: board %s, touch disabled\n",
                display349::boardRevision());

  // Landscape orientation LOCKED to the upright default for this horizontal
  // mount (flip index 2 -- Johnny confirmed; index 3 reads mirrored). Johnny
  // 24 Dec: the touch screen must not affect the orientation, so we no longer
  // restore a saved flip from NVS and the touch handler no longer cycles it.
  // Must happen before the first draw.
  g_flipIndex = 2;
  display349::setLandscapeFlip(g_flipIndex);
  Serial.printf("trader349: landscape orientation %d\n", g_flipIndex);

  // Speaker for the signal-flip beeps (Johnny 24 Dec): ES8311 codec +
  // amplifier on the TCA9554 expander. Failure here is NOT fatal -- the
  // board simply stays silent. Moderate volume: audible across the room,
  // not startling.
  g_audioOk = audio349::begin();
  if (g_audioOk) audio349::setVolume(60);
  Serial.printf("trader349: audio %s\n", g_audioOk ? "up" : "FAILED");

  // Speaker self-test (Johnny 29 Dec): the flip beeps stayed silent, and the
  // audio-init result only reaches the serial console, which is dead on this
  // board. So the VERDICT rides the glass. The mic-based self-test plays a
  // 1 kHz tone and measures what the microphone hears: a real peak proves the
  // whole chain -- tone generator, codec, amplifier, speaker -- produced
  // actual acoustic output, with no human ear in the loop. The peak is stored
  // in NVS and shown on the glass from then on.
  //
  // The gate is the FIRMWARE VERSION: the test re-arms on every version bump
  // and fires exactly once per build. A bare test tone on every boot was
  // debug residue Johnny flagged as noise.
  g_prefs.begin("trader349", false);
  const String testedVer = g_prefs.getString("spk_ver", "");
  const bool spkArmed = (testedVer != TRADER_FIRMWARE_VERSION);
  if (!spkArmed) {
    g_spkPeak = g_prefs.getInt("spk_peak", -1);
    g_spkMicOk = g_prefs.getBool("spk_mic", false);
  }
  g_prefs.end();

  // Always report the stored verdict on the boot log. The mic peak is the
  // only proof that the speaker actually produced sound, and the serial
  // console is the only place it can be read without reading the glass.
  Serial.printf("trader349: speaker verdict peak=%d mic=%s\n",
                g_spkPeak, g_spkMicOk ? "up" : "down");

  if (g_audioOk && spkArmed) {
    audio349::requestSpeakerTest();
    const uint32_t ts = millis();
    while (!audio349::speakerTestDone() && millis() - ts < 4000) {
      delay(50);
    }
    g_spkPeak = audio349::speakerTestResult();
    g_spkMicOk = audio349::micReady();
    // A long, unmistakable tone for Johnny's ears as well -- 900 ms, not the
    // 90 ms tick that is easy to miss.
    audio349::beep(880, 900);
    // Tone-queue glide test (Johnny 26 Dec): the signal-flip notification fires
    // two tones back-to-back; confirm the queue plays them as a glide instead
    // of the second overwriting the first. Rising pattern: 659 Hz then 988 Hz.
    audio349::beep(659, 90);
    audio349::beep(988, 130);
    Serial.printf("trader349: speaker self-test peak=%d mic=%s\n",
                  g_spkPeak, g_spkMicOk ? "up" : "down");
    g_prefs.begin("trader349", false);
    g_prefs.putInt("spk_peak", g_spkPeak);
    g_prefs.putBool("spk_mic", g_spkMicOk);
    g_prefs.putString("spk_ver", TRADER_FIRMWARE_VERSION);
    g_prefs.end();
  }

  // Battery monitor (Johnny 25 Dec): ADC on GPIO4 (ADC1 ch3, 3:1 divider).
  initBatteryAdc();
  g_battPct = readBatteryPercent();   // prime the first reading
  Serial.printf("trader349: battery %.0f%%\n", g_battPct);

  drawBootScreen("joining wifi...");

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  const uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) {
    delay(250);
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("trader349: wifi up, ip %s\n", WiFi.localIP().toString().c_str());
    drawBootScreen("wifi up, fetching...");
  } else {
    Serial.println("trader349: wifi FAILED -- loop will retry");
    drawBootScreen("wifi failed, retrying...");
  }

  g_forceFetch = true;
  ota349::begin();
  Serial.println("trader349: ready");
}

void loop() {
  const uint32_t now = millis();
  serviceSerial();

#ifdef TRADER_VERIFY_DUMP
  // Verification builds only: stream the framebuffer once the first frame
  // is up, then every 30s. Pixel proof must not depend on serial RX --
  // this board's console owns the USB-Serial-JTAG without an RX path
  // (HWCDC::available() == -1, usb_serial_jtag_read_bytes() faults, and
  // /dev/secondary opens but never delivers), so the dump rides the TX
  // path that demonstrably works. Production builds omit this entirely.
  static uint32_t s_lastAutoDumpMs = 0;
  static bool s_firstDumpDone = false;
  const bool dumpDue = !s_firstDumpDone || (now - s_lastAutoDumpMs >= 30000);
  if (g_haveData && dumpDue && g_dumpState == DumpState::Idle) {
    s_firstDumpDone = true;
    s_lastAutoDumpMs = now;
    g_dumpState = DumpState::Header;
    g_dumpOffset = 0;
    Serial.println("trader: auto-dump (verify build)");
  }
#endif

  // The dump owns the serial link while it runs; nothing else may touch it.
  if (g_dumpState != DumpState::Idle) {
    const size_t total = (size_t)W * H * 2;
    if (g_dumpState == DumpState::Header) {
      Serial.printf("DUMPSTART %d %d %u\n", W, H, (unsigned)total);
      g_dumpState = DumpState::Payload;
    } else {
      const size_t remain = total - g_dumpOffset;
      const size_t chunk = remain > 4096 ? 4096 : remain;
      Serial.write(static_cast<const uint8_t*>(canvas.getBuffer()) + g_dumpOffset, chunk);
      g_dumpOffset += chunk;
      if (g_dumpOffset >= total) {
        g_dumpState = DumpState::Idle;
        Serial.print("\nDUMPEND\n");
      }
    }
    delay(1);
    return;
  }

  // Touch is intentionally INERT (Johnny 24 Dec): the touch screen must not
  // affect the locked orientation. The tap-to-cycle-orientation handler is
  // disabled -- the panel stays at the upright default (flip index 2) set in
  // setup(). Guarded off; the block below never runs.
  if (false) {
    int16_t tx = 0, ty = 0;
    if (touch349::read(tx, ty) && now - g_lastTouchMs > 1500) {
      g_lastTouchMs = now;
      g_flipIndex = (g_flipIndex + 1) & 3;
      display349::setLandscapeFlip(g_flipIndex);
      g_prefs.begin("trader349", false);
      g_prefs.putInt("flip", g_flipIndex);
      g_prefs.end();
      Serial.printf("trader: touch -> orientation %d\n", g_flipIndex);
      if (g_haveData) {
        draw();
      } else {
        g_forceFetch = true;
      }
    }
  }

  // 1 Hz heartbeat: toggle the tiny '$' every 500 ms and redraw from the
  // cached doc -- no fetch needed. Johnny can see at a glance the board is
  // alive (not frozen). Paused during an OTA download (radio/flash busy).
  static uint32_t s_lastBeatMs = 0;
  if (g_haveData && !ota349::busy() && now - s_lastBeatMs >= 500) {
    s_lastBeatMs = now;
    g_hbOn = !g_hbOn;
    draw();
  }

  const uint32_t dueMs = g_haveData ? REFRESH_MS : RETRY_MS;
  // Skip the data fetch while an OTA download is running -- both want the
  // radio, and the ~1 MB download is the heavier job.
  if (!ota349::busy() && (g_forceFetch || now - g_lastFetchMs >= dueMs)) {
    g_lastFetchMs = now;
    g_forceFetch = false;
    fetchState();
  }
  delay(5);
}