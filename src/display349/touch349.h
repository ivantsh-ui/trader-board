#pragma once

#include <Arduino.h>

// Capacitive touch reader for the Waveshare ESP32-S3-Touch-LCD-3.49.
//
// The touch half lives on the SAME AXS15231B die as the display, reached
// over I2C at 0x3b (SDA=17, SCL=18). It is a second I2C bus, separate from
// the TCA9554 expander bus on 47/48.
//
// The controller reports positions along the LONG edge first (0..639) and
// then the short one (0..171), both mirrored against the landscape strip.
// Phosphor (running on this exact board) maps them to landscape as
// x = 639 - along, y = 171 - across. This reader converts straight into
// the PANEL's native portrait space instead:
//
//   native_x = across       (0..171)
//   native_y = 639 - along  (0..639)
//
// which is the inverse of the rotation the panel image goes through, so a
// tap lands where the finger is.

namespace touch349 {

bool begin();

// True while a finger is on the glass. Coordinates are native portrait
// pixels: x in [0,171], y in [0,639].
bool read(int16_t& x, int16_t& y);

}  // namespace touch349
