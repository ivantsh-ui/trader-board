# Trader board — Waveshare ESP32-S3-Touch-LCD-3.49

<img src="docs/images/trader-board.jpg" alt="The trader board on the desk, mid-session" width="700">

Firmware for the Waveshare ESP32-S3-Touch-LCD-3.49 running it as a landscape
ticker display: Heikin-Ashi candles, a session VWAP line, and a signal strip for
one symbol, refreshed over Wi-Fi from a server on your LAN.

**This repo is the firmware only.** The rig-side server that fetches the prices
and serves them to the board is *not* included — but
[Running the server](#running-the-server-the-wi-fi-price-feed) documents the
whole contract, so you can build a compatible one.

## How it works

The board is a thin client. It joins Wi-Fi, then every 60 s polls:

```
GET http://<rig>:8766/api/state?symbol=<SYMBOL>
```

The server fetches recent 5-minute candles, transforms them (Heikin-Ashi + VWAP),
derives a signal, and returns JSON. The board renders what comes back and beeps on
two triggers: when the **signal label** flips between `CLEAR UP` and `CLEAR DOWN`,
and when the **latest candle's colour** flips (added in 0.1.41 — green→red plays
one low tone, red→green plays a double high tone with a real silent gap between
the pulses, so it is heard as two beeps, not one long tone). The same host:port also
serves firmware over-the-air. **All the math stays server-side** — the board only
draws.

## Hardware

- Waveshare ESP32-S3-Touch-LCD-3.49 — AXS15231B 172x640 bar panel (rendered
  landscape), capacitive touch, ES8311 speaker + ES7210 mic.
- 16 MB flash, OPI PSRAM, DIO flash mode.
- Built as the `trader-349` PlatformIO env (ESP32-S3, Arduino, C++17).

## What's new in 0.1.41 (since 0.1.35)

- **Candle-colour flip beeps (0.1.41).** The latest bar's colour is tracked
  with the SAME `hc >= ho` test the renderer draws candles with, so the beep
  and the pixels can never disagree. Green→red plays one low tone;
  red→green plays a double high tone separated by a real silent gap
  (`audio349::beepSilence()`), because two same-pitch tones queued
  back-to-back otherwise merge into one continuous sound. Edge-triggered:
  the first fetch after boot only records, so powering on never beeps; a
  dimmed grey outlier bar never beeps; a failed fetch never moves the state.
- **On-glass OTA status (0.1.40).** A status line beside the battery reports
  the firmware-update state: `OTA UPD` (downloading), `OTA OK` (last check
  succeeded and the rig offers what is running), `OTA ERR` (rig unreachable,
  or a newer image exists that could not be applied), `OTA --` (no check
  completed yet). It names the failure that used to be invisible: a board
  orphaned when the rig leaves the network.
- **Mic-based speaker self-test (0.1.37/0.1.38).** At boot the board plays a
  1 kHz tone and measures what the microphone hears — a non-zero peak proves
  the tone, codec, amplifier and speaker all work with no ear in the loop
  (a longer 880 Hz / 900 ms tone plays alongside it so the sound is audible
  to a human too). The verdict is stored in NVS and shown on the glass
  (`SPK OK <n>` / `SPK SILENT <n>`) and printed on every boot log. It
  re-arms on each firmware version bump, so it fires exactly once per build.
- **Speaker-test completion flag (0.1.37).** `audio349::speakerTestDone()`
  separates "the test finished and heard nothing" (a genuine 0 peak) from
  "the test has not finished yet" — the two were indistinguishable before.

## Build

```sh
pio run -e trader-349
```

or, for the merged factory image + the Windows hand-off:

```sh
scripts/build-touch349.sh          # build + merge
scripts/build-touch349.sh --flash  # ... + flash via Windows
```

## Configure (Wi-Fi + the rig address)

The board needs your Wi-Fi and the address of the server it polls. Copy the
template and fill it in:

```sh
cp src/display349/speech_config.h.example src/display349/speech_config.h
# edit WIFI_SSID / WIFI_PASS / TTS_HOST
```

or generate it:

```sh
tools/make_speech_config.sh <ssid> <password> <rig-host>
```

`speech_config.h` is gitignored — credentials never get committed. The firmware
builds fine without it (it falls back to placeholders and simply never connects),
so a clean checkout compiles.

## Flash

From Windows (the board sits on the Windows host):

```powershell
scripts\flash-touch349.ps1 -Image <path>\firmware.factory.bin
```

or directly with esptool:

```sh
esptool.py --chip esp32s3 write_flash 0x0 firmware.factory.bin
```

---

## Running the server (the Wi-Fi price feed)

The board never talks to a market directly. It is a **pull client**: every minute
it asks a server on your LAN for the current chart and renders whatever comes
back. That server is the part that "gets the prices" — it fetches recent candles,
transforms them, and serves JSON over Wi-Fi. This repo ships the firmware only;
the reference server is **not** included, but everything needed to build a
compatible one is below.

### The endpoint the board calls

```
GET http://<RIG>:8766/api/state?symbol=<SYMBOL>
```

- `<RIG>` is the `TTS_HOST` you set in `speech_config.h` — a static LAN IP or a
  hostname the board can reach. Port **8766** is fixed in the firmware.
- The board waits up to 8 s to connect and 12 s overall; it retries ~30 s after a
  failure and re-polls every 60 s.
- Answer with **HTTP 200** and a JSON body. Any other status (or a body with no
  bars) makes the board keep its last good chart.

### What the firmware requires

The board renders only if the response has:

| Field | Requirement |
|---|---|
| `bars` | a **non-empty** array of candle objects (below) |
| `signal.state` | one of `CLEAR`, `ARMED`, `REVERSED` |
| `signal.direction` | `UP` or `DOWN` |
| `session` | `"regular"` or `"overnight"` |

Each element of `bars`:

| Key | Meaning |
|---|---|
| `t` | bar timestamp (ISO-8601) |
| `o` `h` `l` `c` | raw open / high / low / close |
| `v` | volume |
| `ho` `hh` `hl` `hc` | Heikin-Ashi open / high / low / close |
| `vwap` | session VWAP, or `null` |
| `sig` | bool — this bar is flagged by the signal |
| `no_vol` | bool — bar carried no volume |
| `wide` | bool — abnormally wide bar (drawn grey) |

The reference server also sends `symbol`, `panel`, `updated_utc`, `trading_day`,
`session_start` / `session_end`, `last_bar`, `stale_minutes`, `vwap_basis`,
`quality`, extra `signal` fields (`body_max`, `min_down_run`, `last_signal_bar`,
`swing_low`) and a `stats` block. The board ignores anything it doesn't draw, so
these are optional — serve at least the required fields above.

### Getting the prices

Any source of recent 5-minute candles works. The reference rig uses Yahoo Finance
via [`yfinance`](https://github.com/ranaroussi/yfinance):

```python
import yfinance as yf
df = yf.Ticker(symbol).history(period="60d", interval="5m",
                               prepost=True, auto_adjust=False).dropna()
```

- `interval="5m"` matches the board's candle width.
- `prepost=True` includes pre/after-market bars — the board shows an `overnight`
  session for them and `regular` for the 09:30–16:00 cash session.
- Cache the result for ~60 s. The board polls once a minute; you don't want to hit
  the data source on every poll.

### The two transforms the chart needs

**Heikin-Ashi candles** — standard and purely causal (bar *i* uses bars 0..*i*):

```python
hc[i] = (o[i] + h[i] + l[i] + c[i]) / 4
ho[0] = (o[0] + c[0]) / 2
ho[i] = (ho[i-1] + hc[i-1]) / 2
hh[i] = max(h[i], ho[i], hc[i])
hl[i] = min(l[i], ho[i], hc[i])
```

**VWAP** over the current session, using the typical price `tp = (h + l + c) / 3`:

```python
vwap = cumsum(tp * volume) / cumsum(volume)
```

Overnight bars from some feeds carry no volume; in that case fall back to a
running mean of the typical price and set `vwap_basis` to
`"typical_price_no_volume"` so the chart is honest about it.

### The signal (server-side)

`signal.state` / `signal.direction` are computed on the server from the candles —
the board only renders them and beeps when the label flips between `CLEAR UP` and
`CLEAR DOWN` (and, since 0.1.41, when the latest candle's colour flips). The reference rig derives an exhaustion signal from the Heikin-Ashi
bodies and tracks a measured hit rate; **that tuning and backtest are research and
are intentionally not part of this firmware-only repo.** Compute your own signal,
or serve a constant `{"state": "CLEAR", "direction": "UP"}` to light up the chart
without one.

### Firmware OTA (same host, same port)

The board also checks for firmware updates over the same connection:

- `GET /firmware/manifest` → `{"version": "...", "size": ..., "sha256": "<hex>"}`
- `GET /firmware/app.bin` → the **app image** (`firmware.bin`, *not* the merged
  factory image).

The board verifies the download's SHA-256 against the manifest before writing it
to the inactive OTA slot; a mismatch aborts and leaves the running firmware
untouched. It polls the manifest every 5 minutes and only flashes when the
manifest version differs from the running one. The last check's outcome is
shown on the glass beside the battery (`OTA OK` / `OTA ERR` / `OTA UPD`), so
an unreachable rig is visible without a serial console.

### Serving it

```python
import json, time
from http.server import BaseHTTPRequestHandler, HTTPServer
from urllib.parse import urlparse, parse_qs

CACHE = {}  # symbol -> (epoch, payload)

def handle(symbol):
    hit = CACHE.get(symbol)
    if hit and time.time() - hit[0] < 60:
        return hit[1]
    # ... fetch df, build ho/hh/hl/hc + vwap + bars (see above) ...
    payload = {"symbol": symbol, "session": "regular",   # or "overnight"
               "bars": bars,
               "signal": {"state": "CLEAR", "direction": "UP"}}
    CACHE[symbol] = (time.time(), payload)
    return payload

class H(BaseHTTPRequestHandler):
    def do_GET(self):
        u = urlparse(self.path)
        if u.path != "/api/state":
            self.send_response(404); self.end_headers(); return
        sym = parse_qs(u.query).get("symbol", ["QQQ"])[0]
        body = json.dumps(handle(sym)).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers(); self.wfile.write(body)

HTTPServer(("0.0.0.0", 8766), H).serve_forever()
```

Run it on a machine on the same LAN as the board, put that machine's address in
`speech_config.h` (`TTS_HOST`), and the board starts pulling within a minute.

---

## Repository layout

```
src/trader349_bringup/   the board app: main.cpp (fetch + render), ota349
src/display349/          AXS15231B panel, touch, audio drivers + config template
scripts/                 build / flash / public-tree audit
tools/                   speech_config.h generator
platformio.ini           the trader-349 env
partitions.csv           16 MB OTA partition table
```

## Third party

See [THIRD_PARTY.md](THIRD_PARTY.md) — M5GFX, ArduinoJson, platform-espressif32,
and the vendored panel/touch drivers.