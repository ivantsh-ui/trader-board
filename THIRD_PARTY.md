# Third-party components

This firmware is built on the open-source components below. PlatformIO fetches
the first three at build time; they are **not** vendored in this repository.

| Component | Version / commit | Used for | License |
|---|---|---|---|
| [M5GFX](https://github.com/m5stack/M5GFX) | pinned `7cb26b4` | lgfx graphics layer, fonts, touch/display primitives on the AXS15231B panel | see upstream (M5Stack) |
| [ArduinoJson](https://github.com/bblanchon/ArduinoJson) | 7.4.3 | parsing the `/api/state` JSON served by the rig | MIT |
| [platform-espressif32](https://github.com/pioarduino/platform-espressif32) | 55.03.311 | ESP32-S3 Arduino core: WiFi, HTTPClient, Update (OTA), Preferences | LGPL-2.1 |
| esp_lcd / AXS15231B driver | vendored in `src/display349/` | the 3.49" panel + capacitive touch drivers | Apache-2.0 (Espressif esp_lcd) |

The rig-side server (documented in the README, **not** part of this firmware)
would source market data from Yahoo Finance via
[`yfinance`](https://github.com/ranaroussi/yfinance). Yahoo's data is for
personal/reference use -- check its terms before redistributing anything
derived from it.