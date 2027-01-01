#pragma once

#include <Arduino.h>

// Audio for the Waveshare ESP32-S3-Touch-LCD-3.49.
//
// WHAT IS ON THE BOARD
// -------------------
//   ES8311  -- the audio codec. DAC to the speaker (through an amplifier
//              enabled by the TCA9554 expander, EXIO7), and it also
//              supplies the 12.288 MHz MCLK everything else runs on.
//   ES7210  -- a separate four-channel microphone ADC. The microphones
//              do NOT go through the ES8311 on this board; the ES7210
//              drives the I2S data-in line.
//
// I2S wiring (from Waveshare's own board configuration for "S3_LCD_3_49"):
//   MCLK 7, BCLK 15, WS 46, DIN 6 (mic), DOUT 45 (speaker)
//
// Both chips hang off the MAIN I2C bus (SDA 47 / SCL 48) together with
// the TCA9554 expander:
//   ES8311  0x18
//   ES7210  0x80
//
// Everything is 48 kHz / 16 bit, MCLK = 256 fs = 12.288 MHz, which is what
// Phosphor v2.0.3 uses on this exact board for its radio.

namespace audio349 {

// Bring up the I2S port, the ES8311 and the ES7210, and enable the
// speaker amplifier. Returns false if the codec did not answer.
bool begin();

// True when the microphone came up (the ES7210 answered on I2C).
bool micReady();

// Current microphone level, 0..100, as a smoothed RMS of the last
// capture block. 0 means silence.
int micLevel();

// Play a sine tone. Used for the boot chime and for the "pet" beep.
bool beep(uint16_t hz, uint16_t ms);

// Enqueue a SILENT gap of `ms` milliseconds into the tone queue.
//
// WHY THIS EXISTS: two tones queued back-to-back play as ONE continuous
// sound -- the audio task drains the queue and renders each tone to
// completion before reading the next, so two same-pitch tones of 80 ms merge
// into a single 160 ms tone. A "double beep" therefore needs a real gap
// between the two pulses, not just two queue entries.
//
// This is additive: a zero-frequency tone request renders as digital silence
// (the sine generator holds phase at 0), and it is written out explicitly so
// the silence does not depend on that coincidence.
bool beepSilence(uint16_t ms);

// Codec output volume, 0..100.
void setVolume(uint8_t pct);

// Diagnostics: bytes the last microphone read returned (0xFFFFFFFF on a
// timeout) and the largest absolute sample in it.
uint32_t rxBytes();
int rxPeak();

// Play raw 16-bit stereo PCM at the I2S rate (48 kHz). Blocks until the
// audio has been written out. The buffer stays owned by the caller.
bool playPcm(const uint8_t* data, size_t bytes);

// True while a phrase is going out of the speaker.
bool speaking();

// How loud the audio being played is right now, 0..100, taken from the
// peak of the chunk on its way out. The face uses it to move the mouth
// with the words. Zero when the pet is silent.
int speechLevel();

// Play a tone and listen to the microphone while it plays, so the
// speaker can be proved to work without a human ear. The result is the
// peak sample the microphone saw; call speakerTestResult() after.
void requestSpeakerTest();
int speakerTestResult();
bool speakerTestDone();

}  // namespace audio349