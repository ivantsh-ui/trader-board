#pragma once

#include <Arduino.h>
#include "driver/i2c_master.h"

// Physical display driver for the Waveshare ESP32-S3-Touch-LCD-3.49.
//
// WHY THIS EXISTS
// ---------------
// This board's 3.49" AXS15231B panel is driven over QSPI, which no M5GFX
// panel class supports (M5GFX ships no AXS15231B and no QSPI panel at all).
// So this driver owns the physical panel directly through ESP-IDF's esp_lcd,
// and the UI is rendered into a standalone LovyanGFX sprite whose buffer is
// pushed to the panel.
//
// The AXS15231B driver itself is Waveshare's (src/display349/axs15231b/),
// patched for the IDF 4.4 that arduino-esp32 2.0.17 ships.
//
// REVISION NOTES (this is the board's nastiest trap)
// --------------------------------------------------
// V1 and V2 swap two pairs of pins. On V2 (PCB silkscreen "Rev1.1", case
// label "V2"; every unit shipped from 8 June 2026) GPIO21 is the panel's
// TE output instead of its RESET, and the backlight moved off GPIO8. The
// panel reset on V2 lives on the TCA9554 I/O expander and is not needed.
// Using the V1 pins on a V2 board gives a panel that never lights up.
// The revision is detected at runtime the way Phosphor does it: count the
// edges the panel pulses on GPIO21 -- on V2 that pin carries the TE signal
// and pulses once per frame; on V1 the pull-up holds it still.
//
// Pins (confirmed against Phosphor v2.0.3 running on this exact board):
//   LCD  QSPI  CS=9  SCLK=10  D0=11  D1=12  D2=13  D3=14
//   BL   V1: GPIO8      V2: GPIO42   (PWM, ACTIVE LOW)
//   TE / V1 reset: GPIO21
//   I/O expander TCA9554 0x20 on I2C SDA=47 SCL=48
//   Touch (same AXS15231B die) 0x3b on I2C SDA=17 SCL=18
//   Native panel geometry: 172 x 640 portrait.

namespace display349 {

static constexpr int WIDTH = 172;
static constexpr int HEIGHT = 640;

static constexpr int PIN_LCD_CS = 9;
static constexpr int PIN_LCD_SCLK = 10;
static constexpr int PIN_LCD_DATA0 = 11;
static constexpr int PIN_LCD_DATA1 = 12;
static constexpr int PIN_LCD_DATA2 = 13;
static constexpr int PIN_LCD_DATA3 = 14;
static constexpr int PIN_TE_OR_RST = 21;
static constexpr int PIN_BL_V1 = 8;
static constexpr int PIN_BL_V2 = 42;
static constexpr int PIN_EXP_SDA = 47;
static constexpr int PIN_EXP_SCL = 48;

// Bring up the QSPI bus, the AXS15231B panel, the backlight and (on V2)
// the expander's backlight enable. Returns false if a step fails.
bool begin();

// Push a full RGB565 frame to the panel. `rgb565` is width*height*2 bytes
// as a 16-bit LovyanGFX sprite holds them -- native little-endian uint16,
// which the AXS15231B needs swapped (it wants the high byte first).
// The copy goes through a DMA-capable buffer because the sprite lives in
// PSRAM and PSRAM is not DMA-capable on the ESP32-S3.
void flush(const void* rgb565, int width, int height);

// Push a LANDSCAPE frame: `rgb565` is a 640-wide x 172-tall RGB565 sprite --
// the ticker reads across the wide axis because the panel is mounted
// horizontally. This transposes it into the 172-column x 640-row controller
// frame (controller(x, y) = content(y, x)) so it lands upright on the glass.
void flushLandscape(const void* rgb565);

// Landscape orientation, runtime-adjustable. index 0..3: bit0 mirrors the
// content left-right, bit1 mirrors it top-bottom. The four combinations
// exhaust every way the transposed frame can land on the glass, so exactly
// one reads upright no matter how the panel is physically mounted. The
// trader firmware lets Johnny pick it with a tap and persists it to NVS.
void setLandscapeFlip(int index);
int landscapeFlip();

// "v1" or "v2" once begin() has run.
const char* boardRevision();

// How many frames have been pushed to the panel, and how many of those
// pushes failed. Both are printed, so a blank screen can be told apart
// from a screen that is being written to but never shown.
uint32_t flushCount();
uint32_t flushErrors();

// The TCA9554's output register, so the amplifier enable and the
// backlight enable can be read back from the log.
uint8_t expanderOutput();

// Read any TCA9554 register: 0 = input, 1 = output, 2 = polarity,
// 3 = configuration (a bit set means the pin is an input).
bool expanderRegister(uint8_t reg, uint8_t& value);

// The main I2C bus (SDA 47 / SCL 48). The ES8311 audio codec and the
// ES7210 microphone ADC both sit on it, next to the TCA9554 expander,
// so the audio module adds its devices to THIS bus rather than making a
// second one on the same pins.
i2c_master_bus_handle_t mainBus();

// Set one TCA9554 expander output. The speaker amplifier enable is
// EXIO7; the V2 backlight enable is EXIO1.
void setExpanderBit(int bit, bool on);

}  // namespace display349