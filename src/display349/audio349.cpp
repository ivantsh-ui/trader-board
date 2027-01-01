#include "audio349.h"

#include "display349.h"

#include "driver/i2s_std.h"
#include "driver/i2s_tdm.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

#include <math.h>

// WHY THE LEGACY I2S DRIVER
// -------------------------
// The new driver/i2s_std.h API asserts and then hangs on this board's
// full-duplex pair: the ESP32-S3 has a single I2S block, and initialising
// the two channels the way the new API wants leaves the transmit side
// without a clock, so i2s_channel_write() never returns. The legacy
// driver (driver/deprecated/driver/i2s.h, still shipped) is the path
// Phosphor v2.0.3 uses to play radio on this exact board, so it is the
// path that is known to drive the ES8311 correctly.
//
// WHY A SEPARATE TASK
// -------------------
// Audio must never be able to take the face down. Everything I2S happens
// on its own task; the face only ever reads a published level. If the
// codec wedges, the pet keeps blinking.
//
// WHAT IS ON THE BOARD
// -------------------
//   ES8311  -- codec. DAC to the speaker (amplifier enabled by the
//              TCA9554 expander, EXIO7) and the source of the 12.288 MHz
//              MCLK everything else runs on.
//   ES7210  -- a separate microphone ADC, on I2C 0x40 (found by probing;
//              Waveshare's default of 0x80 is wrong for this board).
//              The microphones do NOT go through the ES8311.
//
// I2S wiring (Waveshare's own board config for "S3_LCD_3_49"):
//   MCLK 7, BCLK 15, WS 46, DIN 6 (mic), DOUT 45 (speaker)
// Both chips are on the main I2C bus (SDA 47 / SCL 48).
// Everything is 48 kHz / 16 bit with MCLK = 256 fs = 12.288 MHz.

namespace audio349 {
namespace {

constexpr int kSampleRate = 48000;
constexpr int kEs8311Addr = 0x18;
constexpr int kEs7210Addr = 0x40;  // confirmed by probing on the real board
constexpr int kTcaExioAmp = 7;     // speaker amplifier enable

// ES7210 registers (from the vendor driver).
constexpr uint8_t kReg00 = 0x00;  // reset
constexpr uint8_t kReg01 = 0x01;  // clock off
constexpr uint8_t kReg02 = 0x02;  // adc clock division
constexpr uint8_t kReg03 = 0x03;  // master clock source
constexpr uint8_t kReg07 = 0x07;  // OSR
constexpr uint8_t kReg08 = 0x08;  // mode config
constexpr uint8_t kReg09 = 0x09;  // time control 0
constexpr uint8_t kReg0A = 0x0A;  // time control 1
constexpr uint8_t kReg06 = 0x06;  // power down
constexpr uint8_t kReg11 = 0x11;  // SDP interface 1 (sample format)
constexpr uint8_t kReg12 = 0x12;  // SDP interface 2 (pins / TDM)
constexpr uint8_t kReg20 = 0x20;  // ADC34 HPF2
constexpr uint8_t kReg21 = 0x21;  // ADC34 HPF1
constexpr uint8_t kReg22 = 0x22;  // ADC12 HPF1
constexpr uint8_t kReg23 = 0x23;  // ADC12 HPF2
constexpr uint8_t kReg40 = 0x40;  // analog power
constexpr uint8_t kReg41 = 0x41;  // MIC12 bias
constexpr uint8_t kReg42 = 0x42;  // MIC34 bias
constexpr uint8_t kReg43 = 0x43;  // MIC1 gain
constexpr uint8_t kReg44 = 0x44;  // MIC2 gain
constexpr uint8_t kReg45 = 0x45;  // MIC3 gain
constexpr uint8_t kReg46 = 0x46;  // MIC4 gain
constexpr uint8_t kReg4B = 0x4B;  // MIC12 power
constexpr uint8_t kReg4C = 0x4C;  // MIC34 power
constexpr uint8_t kGainCode = 4;  // the vendor driver's code for 30 dB

// A self-test that proves the speaker works: play a loud tone and
// listen to the microphone at the same time. If the peak jumps well
// above the noise floor, sound is coming out.
volatile bool s_testRequested = false;
volatile int s_testPeak = 0;
// The peak alone cannot tell "the test finished and heard nothing" from
// "the test has not finished yet" -- a genuine 0 peak is exactly the case we
// need to read. This flag says the measurement is done.
volatile bool s_testDone = false;

// A PCM buffer waiting to be played. The speech task fills it in and
// the audio task plays it, because the I2S link has a single owner.
const uint8_t* s_pcm = nullptr;
size_t s_pcmBytes = 0;
volatile bool s_pcmBusy = false;

i2c_master_dev_handle_t s_es8311 = nullptr;
i2c_master_dev_handle_t s_es7210 = nullptr;
volatile int s_level = 0;
volatile int s_speechLevel = 0;   // how loud the playback is right now
volatile int s_speechPeakMax = 0;  // the loudest sample so far this phrase
volatile bool s_micReady = false;
volatile uint8_t s_volume = 80;
i2s_chan_handle_t s_tx = nullptr;
i2s_chan_handle_t s_rx = nullptr;
volatile uint32_t s_rxBytes = 0;   // bytes the last i2s_read actually returned
volatile int s_peak = 0;           // largest absolute sample in that read

// Tone requests from the face thread. A queue, not a lone slot: the
// signal-flip notification fires two tones back-to-back, and a single slot let
// the second overwrite the first before the audio task read it -- collapsing
// the intended glide to one tone. The queue plays them in order.
struct ToneReq { uint16_t hz; uint16_t ms; };
QueueHandle_t s_toneQueue = nullptr;

bool writeReg(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t value) {
  const uint8_t payload[2] = {reg, value};
  return i2c_master_transmit(dev, payload, sizeof(payload), pdMS_TO_TICKS(50)) == ESP_OK;
}

uint8_t readReg(i2c_master_dev_handle_t dev, uint8_t reg) {
  uint8_t value = 0;
  i2c_master_transmit_receive(dev, &reg, 1, &value, 1, pdMS_TO_TICKS(50));
  return value;
}

// The ES8311 register sequence, as Phosphor v2.0.3 runs it on this board:
// 12.288 MHz MCLK, 48 kHz, 16 bit, LRCK 256, BCLK div 4, OSR 0x10.
// The ES8311 bring-up, following Waveshare's own driver
// (esp_codec_dev/device/es8311/es8311.c) rather than a hand-written
// sequence. The differences that matter: the vendor also writes 0x14
// (the analog PGA / DMIC select), 0x45 (GP control) and 0x17, and it
// reads back 0x31 to clear the DAC MUTE bits -- skipping that one
// leaves the DAC muted and the pet is completely silent.
bool es8311Begin() {
  bool ok = true;

  // Register 0x44 = 0x08 enhances the ES8311's I2C noise immunity; the
  // vendor's driver writes it when the codec is opened.
  ok &= writeReg(s_es8311, 0x44, 0x08);

  // (0x0E, the system power-up, and 0x0A, the ADC's serial port, are
  // set below in Waveshare's own start() sequence.)

  // ---- Waveshare's es8311_open() ----
  // I2C noise immunity (twice -- the first write is unreliable), the
  // clock manager's reset values, then the chip reset itself.
  ok &= writeReg(s_es8311, 0x44, 0x08);
  ok &= writeReg(s_es8311, 0x44, 0x08);
  ok &= writeReg(s_es8311, 0x01, 0x30);
  ok &= writeReg(s_es8311, 0x01, 0x00);
  ok &= writeReg(s_es8311, 0x00, 0x00);  // reset
  ok &= writeReg(s_es8311, 0x00, 0x1F);
  ok &= writeReg(s_es8311, 0x45, 0x00);
  ok &= writeReg(s_es8311, 0x0D, 0xFC);
  ok &= writeReg(s_es8311, 0x02, 0x00);
  delay(20);

  // ---- Waveshare's es8311_config_sample(): the 12.288 MHz MCLK, 48 kHz
  //      row of their coefficient table ----
  ok &= writeReg(s_es8311, 0x02, readReg(s_es8311, 0x02) & 0x07);  // pre_div = 1
  ok &= writeReg(s_es8311, 0x05, 0x00);   // adc_div = 1, dac_div = 1
  ok &= writeReg(s_es8311, 0x03, 0x10);   // adc_osr
  ok &= writeReg(s_es8311, 0x04, 0x10);   // dac_osr
  ok &= writeReg(s_es8311, 0x07, readReg(s_es8311, 0x07) & 0xC0);
  ok &= writeReg(s_es8311, 0x08, 0xFF);   // the LRCK divider: 256
  ok &= writeReg(s_es8311, 0x06, (readReg(s_es8311, 0x06) & 0xE0) | 3);  // bclk_div = 4

  // ---- Waveshare's es8311_start() ----
  // Register 0x01 is the clock manager and it MUST be 0x3F here: that is
  // what tells the codec to run from the MCLK pin. Left at zero -- as a
  // reset leaves it -- the codec has no clock and the speaker is silent
  // no matter how the rest of the registers look.
  ok &= writeReg(s_es8311, 0x00, 0x80);   // reset, slave mode
  ok &= writeReg(s_es8311, 0x01, 0x3F);   // <- use the external MCLK
  ok &= writeReg(s_es8311, 0x09, 0x0C);   // the DAC's serial port: I2S, 16 bit
  ok &= writeReg(s_es8311, 0x0A, 0x4C);   // the ADC's serial port
  ok &= writeReg(s_es8311, 0x17, 0xBF);   // the microphone's volume
  ok &= writeReg(s_es8311, 0x0E, 0x02);   // the system power-up
  ok &= writeReg(s_es8311, 0x12, 0x00);
  ok &= writeReg(s_es8311, 0x14, 0x1A);
  ok &= writeReg(s_es8311, 0x0D, 0x01);   // power up
  ok &= writeReg(s_es8311, 0x15, 0x40);
  ok &= writeReg(s_es8311, 0x37, 0x08);   // the DAC's ramp rate
  ok &= writeReg(s_es8311, 0x45, 0x00);

  // --- UNMUTE the DAC (0x31: bits 5 and 6 are the mute) ---
  ok &= writeReg(s_es8311, 0x31, readReg(s_es8311, 0x31) & 0x9F);
  ok &= writeReg(s_es8311, 0x32, (uint8_t)(s_volume * 256 / 100 - 1));

  // The clock manager (0x01) is the one that matters: 0x3F means "run
  // from the MCLK pin". Print it, plus the ports, so a regression shows
  // up in the log instead of as a silent speaker.
  Serial.printf("audio349: es8311 reg01=%02X reg02=%02X reg06=%02X reg08=%02X "
                "reg09=%02X reg0A=%02X reg0E=%02X reg0D=%02X reg37=%02X",
                readReg(s_es8311, 0x01), readReg(s_es8311, 0x02),
                readReg(s_es8311, 0x06), readReg(s_es8311, 0x08),
                readReg(s_es8311, 0x09), readReg(s_es8311, 0x0A),
                readReg(s_es8311, 0x0E), readReg(s_es8311, 0x0D),
                readReg(s_es8311, 0x37));

  Serial.printf("audio349: es8311 reg06=%02X reg07=%02X reg08=%02X reg09=%02X "
                "reg0D=%02X reg12=%02X reg14=%02X reg31=%02X reg32=%02X reg45=%02X\n",
                readReg(s_es8311, 0x06), readReg(s_es8311, 0x07),
                readReg(s_es8311, 0x08), readReg(s_es8311, 0x09),
                readReg(s_es8311, 0x0D), readReg(s_es8311, 0x12),
                readReg(s_es8311, 0x14), readReg(s_es8311, 0x31),
                readReg(s_es8311, 0x32), readReg(s_es8311, 0x45));
  return ok;
}

// The ES7210 microphone ADC, following the vendor driver's open()
// sequence. Microphones 1 and 3 are selected, which is what Waveshare's
// board configuration uses for this board in non-TDM mode.
bool es7210Begin() {
  bool ok = true;
  ok &= writeReg(s_es7210, kReg00, 0xFF);  // reset
  ok &= writeReg(s_es7210, kReg00, 0x41);
  ok &= writeReg(s_es7210, kReg01, 0x3F);  // clocks off
  ok &= writeReg(s_es7210, kReg09, 0x30);  // chip state cycle
  ok &= writeReg(s_es7210, kReg0A, 0x30);  // power-on state cycle
  ok &= writeReg(s_es7210, kReg23, 0x2A);  // HPF, quick setup
  ok &= writeReg(s_es7210, kReg22, 0x0A);
  ok &= writeReg(s_es7210, kReg20, 0x0A);
  ok &= writeReg(s_es7210, kReg21, 0x2A);
  // Slave mode: the ESP32 is the I2S master, so the ES7210 takes the
  // clock from the pad.
  ok &= writeReg(s_es7210, kReg08, readReg(s_es7210, kReg08) & ~0x01);
  ok &= writeReg(s_es7210, kReg03, readReg(s_es7210, kReg03) & 0x7F);
  ok &= writeReg(s_es7210, kReg40, 0x43);  // analog power, 3.3 V
  ok &= writeReg(s_es7210, kReg41, 0x70);  // MIC12 bias 2.87 V
  ok &= writeReg(s_es7210, kReg42, 0x70);  // MIC34 bias 2.87 V
  ok &= writeReg(s_es7210, kReg07, 0x20);  // OSR
  ok &= writeReg(s_es7210, kReg02, 0xC1);  // adc_div 1, dll, doubler
  // ALL FOUR microphones are enabled, and the chip is put in TDM mode.
  //
  // Waveshare's configuration for THIS board (08_Audio_Test) asks for
  // in_mode = CODEC_I2S_MODE_TDM, and the vendor driver then selects
  // MIC1|MIC3 plus MIC2|MIC4 and switches the chip to TDM. Selecting only
  // MIC1 and MIC3 leaves whichever pair this board actually populates
  // unpowered, and the ADC then outputs digital silence -- the I2S
  // stream still arrives, but every sample is 0.
  //
  // TDM frames are wider than the legacy driver's 32-bit stereo frame,
  // so the samples land misaligned; that does not matter for a level
  // meter, and it does mean all four channels get sampled.
  ok &= writeReg(s_es7210, kReg4B, 0xFF);
  ok &= writeReg(s_es7210, kReg4C, 0xFF);
  ok &= writeReg(s_es7210, kReg43, readReg(s_es7210, kReg43) & ~0x10);
  ok &= writeReg(s_es7210, kReg44, readReg(s_es7210, kReg44) & ~0x10);
  ok &= writeReg(s_es7210, kReg45, readReg(s_es7210, kReg45) & ~0x10);
  ok &= writeReg(s_es7210, kReg46, readReg(s_es7210, kReg46) & ~0x10);
  ok &= writeReg(s_es7210, kReg01, readReg(s_es7210, kReg01) & ~0x0B);
  ok &= writeReg(s_es7210, kReg01, readReg(s_es7210, kReg01) & ~0x15);
  ok &= writeReg(s_es7210, kReg4B, 0x00);
  ok &= writeReg(s_es7210, kReg4C, 0x00);
  ok &= writeReg(s_es7210, kReg43, (readReg(s_es7210, kReg43) & ~0x1F) | 0x10 | kGainCode);
  ok &= writeReg(s_es7210, kReg44, (readReg(s_es7210, kReg44) & ~0x1F) | 0x10 | kGainCode);
  ok &= writeReg(s_es7210, kReg45, (readReg(s_es7210, kReg45) & ~0x1F) | 0x10 | kGainCode);
  ok &= writeReg(s_es7210, kReg46, (readReg(s_es7210, kReg46) & ~0x1F) | 0x10 | kGainCode);
  // I2S (not LJ, not DSP), TDM.
  ok &= writeReg(s_es7210, kReg11, readReg(s_es7210, kReg11) & 0xFC);
  ok &= writeReg(s_es7210, kReg12, 0x02);
  return ok;
}

// The vendor driver's es7210_start() -- the ENABLE step, which is a
// separate call from open(). Skipping it leaves the chip in power-down
// and the ADC output is digital silence: the I2S stream arrives with a
// peak of 1 LSB instead of audio.
//
// It does four things open() does not:
//   REG06 = 0x00        power UP (open() never touches it)
//   REG47..4A = 0x08    the per-microphone power registers
//   mic_select()        re-applied after the power registers
//   REG00 = 0x71, 0x41  the closing soft reset
bool es7210Start() {
  bool ok = true;
  const uint8_t clockReg = readReg(s_es7210, kReg01);
  ok &= writeReg(s_es7210, kReg01, clockReg);
  ok &= writeReg(s_es7210, kReg06, 0x00);  // POWER UP
  ok &= writeReg(s_es7210, kReg40, 0x43);
  ok &= writeReg(s_es7210, 0x47, 0x08);  // MIC1 power
  ok &= writeReg(s_es7210, 0x48, 0x08);  // MIC2 power
  ok &= writeReg(s_es7210, 0x49, 0x08);  // MIC3 power
  ok &= writeReg(s_es7210, 0x4A, 0x08);  // MIC4 power
  // Re-apply the microphone selection (all four, as the vendor does for
  // this board).
  ok &= writeReg(s_es7210, kReg4B, 0x00);
  ok &= writeReg(s_es7210, kReg4C, 0x00);
  ok &= writeReg(s_es7210, kReg01, readReg(s_es7210, kReg01) & ~0x0B);
  ok &= writeReg(s_es7210, kReg01, readReg(s_es7210, kReg01) & ~0x15);
  ok &= writeReg(s_es7210, kReg43, (readReg(s_es7210, kReg43) & ~0x1F) | 0x10 | kGainCode);
  ok &= writeReg(s_es7210, kReg44, (readReg(s_es7210, kReg44) & ~0x1F) | 0x10 | kGainCode);
  ok &= writeReg(s_es7210, kReg45, (readReg(s_es7210, kReg45) & ~0x1F) | 0x10 | kGainCode);
  ok &= writeReg(s_es7210, kReg46, (readReg(s_es7210, kReg46) & ~0x1F) | 0x10 | kGainCode);
  ok &= writeReg(s_es7210, kReg40, 0x43);
  ok &= writeReg(s_es7210, kReg00, 0x71);
  ok &= writeReg(s_es7210, kReg00, 0x41);
  return ok;
}

// The audio task: plays queued tones and samples the microphone.
// The I2S driver cannot DMA out of PSRAM, so anything played has to be
// staged through internal RAM first. The tone test plays from PSRAM on
// purpose: that is the path the speech takes, and it is the path that
// was silent.
constexpr size_t kStageBytes = 16384;

uint8_t* stageForPlayback() {
  static uint8_t* stage = nullptr;
  if (!stage) {
    stage = static_cast<uint8_t*>(heap_caps_malloc(kStageBytes, MALLOC_CAP_DMA));
  }
  return stage;
}

// Write ONE staging chunk of 16-bit PCM to the codec, and report its
// peak so the face can move the mouth with the words.
//
// One chunk at a time (16 kB, about 85 ms) is deliberate: the audio
// task comes back round between chunks, which is what lets the mouth
// follow the speech instead of freezing for the length of a phrase.
// The caller loops until the whole buffer has gone out -- writing only
// the first chunk is what made the pet say everything as a click.
size_t writePcm(const uint8_t* data, size_t bytes, int* peakOut = nullptr) {
  uint8_t* stage = stageForPlayback();
  if (!stage) {
    return 0;
  }
  const size_t chunk = bytes > kStageBytes ? kStageBytes : bytes;
  memcpy(stage, data, chunk);
  int peak = 0;
  const int16_t* s = reinterpret_cast<const int16_t*>(stage);
  const size_t samples = chunk / sizeof(int16_t);
  for (size_t i = 0; i < samples; ++i) {
    const int v = s[i] < 0 ? -s[i] : s[i];
    if (v > peak) {
      peak = v;
    }
  }
  if (peakOut) {
    *peakOut = peak;
  }
  size_t put = 0;
  if (i2s_channel_write(s_tx, stage, chunk, &put, pdMS_TO_TICKS(500)) != ESP_OK) {
    return 0;
  }
  return put;
}

void audioTask(void*) {
  int16_t samples[256];
  for (;;) {
    // The speaker self-test: a 1 kHz tone for a second and a half,
    // with the microphone reading the room while it plays. The tone is
    // built in PSRAM and staged exactly like the speech is, so this
    // proves the whole playback path and not just the codec.
    if (s_testRequested) {
      s_testRequested = false;
      int peak = 0;
      const int blocks = 75;  // 20 ms each -> 1.5 s
      uint8_t* tone = static_cast<uint8_t*>(
          heap_caps_malloc(960 * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM));
      if (tone) {
        for (int i = 0; i < 960; ++i) {
          const int16_t v = (int16_t)(sin((float)i * 2.0f * 3.14159265f * 1000.0f /
                                           kSampleRate) * 12000.0f);
          int16_t* p = reinterpret_cast<int16_t*>(tone) + i * 2;
          p[0] = v;
          p[1] = v;
        }
        for (int b = 0; b < blocks; ++b) {
          writePcm(tone, 960 * 2 * sizeof(int16_t));
          size_t got = 0;
          if (i2s_channel_read(s_rx, samples, sizeof(samples), &got, pdMS_TO_TICKS(50)) ==
              ESP_OK) {
            const int count = (int)(got / sizeof(int16_t));
            for (int i = 0; i < count; ++i) {
              const int16_t raw = samples[i];
              const int a = raw < 0 ? -raw : raw;
              if (a > peak) {
                peak = a;
              }
            }
          }
        }
        heap_caps_free(tone);
      }
      s_testPeak = peak;
      s_testDone = true;
      Serial.printf("audio349: speaker test peak=%d (psram -> internal -> i2s)\n",
                    peak);
      // (0x44 stays as the vendor leaves it: I2C noise immunity.)
    }

    // Speak first: the pet's voice takes the link while it plays.
    if (s_pcmBusy && s_pcm) {
      int peak = 0;
      const size_t n = writePcm(s_pcm, s_pcmBytes, &peak);
      if (n == 0 || n >= s_pcmBytes) {
        s_pcm = nullptr;
        s_pcmBytes = 0;
        s_pcmBusy = false;
        s_speechLevel = 0;   // silent again: the mouth goes back to rest
        s_speechPeakMax = 0;
      } else {
        s_pcm += n;
        s_pcmBytes -= n;
        // Scale against the loudest sample of this phrase, so the mouth
        // opens fully on the loudest syllable whatever the absolute
        // level of the recording happens to be. A fixed scale left the
        // mouth barely moving on a quiet voice.
        if (peak > s_speechPeakMax) {
          s_speechPeakMax = peak;
        }
        const int reference = s_speechPeakMax > 2000 ? s_speechPeakMax : 2000;
        s_speechLevel = (peak * 100) / reference;
      }
    }

    // Drain the legacy driver's event queue; a full queue stalls it.

    // --- play queued tones, in order ---
    // A queue, not a single slot: the signal-flip notification fires two tones
    // back-to-back and a lone slot let the second overwrite the first.
    ToneReq req;
    while (xQueueReceive(s_toneQueue, &req, 0) == pdTRUE) {
      // uint32_t, not uint16_t: 48000 Hz x ms overflows 16 bits past 65535,
      // so a tone longer than 1365 ms asked for more samples than the
      // counter could hold and played a truncated fragment instead.
      const uint32_t total = ((uint32_t)kSampleRate * req.ms) / 1000;
      const uint32_t phaseStep = ((uint32_t)req.hz << 16) / kSampleRate;
      uint32_t phase = 0;
      uint32_t done = 0;
      // A zero-frequency request is a SILENT GAP, written out explicitly.
      // It is what makes a "double beep" two pulses rather than one long
      // tone: two same-pitch tones queued back-to-back merge into a single
      // continuous sound, because the queue renders each tone to completion
      // before reading the next.
      const bool silent = (req.hz == 0);
      while (done < total) {
        const uint32_t n = (total - done) < 128 ? (total - done) : 128;
        int16_t frame[128 * 2];
        for (uint32_t i = 0; i < n; ++i) {
          const int16_t v = silent
              ? 0
              : (int16_t)(sin((float)phase * (2.0f * 3.14159265f) / 65536.0f) * 12000.0f);
          frame[i * 2] = v;
          frame[i * 2 + 1] = v;
          phase = (phase + phaseStep) & 0xFFFFu;
        }
        size_t written = 0;
        if (i2s_channel_write(s_tx, frame, n * 2 * sizeof(int16_t), &written, pdMS_TO_TICKS(200)) == ESP_OK) {
          done += n;
        } else {
          break;  // the codec is not accepting data; give up on this tone
        }
      }
    }

    // --- sample the microphone ---
    // Skipped while the pet is speaking, so the face does not react to
    // its own voice coming out of the speaker.
    if (s_micReady && !s_pcmBusy) {
      size_t bytesRead = 0;
      const esp_err_t err = i2s_channel_read(s_rx, samples, sizeof(samples), &bytesRead, pdMS_TO_TICKS(30));
      s_rxBytes = (err == ESP_OK) ? (uint32_t)bytesRead : 0xFFFFFFFFu;
      if (err == ESP_OK && bytesRead > 0) {
        const int count = (int)(bytesRead / sizeof(int16_t));
        double sum = 0;
        int peak = 0;
        for (int i = 0; i < count; ++i) {
          const int16_t raw = samples[i];
          const double v = raw;
          sum += v * v;
          const int a = (raw < 0 ? -raw : raw);
          if (a > peak) {
            peak = a;
          }
        }
        s_peak = peak;
        const double rms = sqrt(sum / count);
        int level = (int)(rms * 0.35);
        if (level > 100) {
          level = 100;
        }
        s_level = (s_level * 3 + level) / 4;
      }
    } else {
      delay(20);
    }
  }
}

}  // namespace

bool begin() {
  i2c_master_bus_handle_t bus = display349::mainBus();
  if (!bus) {
    Serial.printf("audio349: no main I2C bus\n");
    return false;
  }

  i2c_device_config_t cfg = {};
  cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
  cfg.scl_speed_hz = 300000;

  cfg.device_address = kEs8311Addr;
  if (i2c_master_bus_add_device(bus, &cfg, &s_es8311) != ESP_OK) {
    Serial.printf("audio349: ES8311 not found on I2C\n");
    return false;
  }
  cfg.device_address = kEs7210Addr;
  if (i2c_master_bus_add_device(bus, &cfg, &s_es7210) != ESP_OK) {
    Serial.printf("audio349: ES7210 (microphone) not found on I2C\n");
    s_es7210 = nullptr;
  }

  // READ THE REGISTERS BEFORE WE RESET THE CHIP. The ES8311 keeps its
  // registers across an ESP32 reset, so right after Waveshare's own
  // firmware has run, these are the PROVEN values -- the MCLK divider
  // included, which is the one thing a hand-written sequence always gets
  // wrong.
  {
    const uint8_t regs[] = {0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09,
                             0x0A, 0x0D, 0x0E, 0x12, 0x14, 0x31, 0x32, 0x44};
    Serial.printf("audio349: es8311 BEFORE reset:");
    for (uint8_t r : regs) {
      Serial.printf(" %02X=%02X", r, readReg(s_es8311, r));
    }
    Serial.println();
  }

  if (!es8311Begin()) {
    Serial.printf("audio349: ES8311 init failed\n");
    return false;
  }

  // I2S: the legacy driver, full duplex, 48 kHz / 16 bit, APLL for a
  // clean 256 fs MCLK.
  // ---- the I2S link, the way Waveshare sets it up ----
  // Their factory firmware logs "TDM Mode 1 bits:16/16 channel:2 mask:3":
  // the new I2S API in TDM mode, two slots of 16 bits (a 32-bit frame),
  // and an MCLK of 256 times the sample rate -- 12.288 MHz at 48 kHz,
  // which is the MCLK the ES8311's clock registers are set for. The
  // legacy driver cannot produce a TDM frame at all, and with it the
  // codec never sees the frame it expects.
  i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  chan_cfg.dma_desc_num = 8;
  chan_cfg.dma_frame_num = 320;
  chan_cfg.auto_clear = true;

  i2s_tdm_config_t rx_tdm = {};
  rx_tdm.clk_cfg = I2S_TDM_CLK_DEFAULT_CONFIG(kSampleRate);
  rx_tdm.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
  {
    // The macro expands to a braced initialiser, which C++ will not
    // assign directly, so copy it out of a const first.
    const i2s_tdm_slot_config_t rx_slot = I2S_TDM_PHILIPS_SLOT_DEFAULT_CONFIG(
        I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO,
        (i2s_tdm_slot_mask_t)(I2S_TDM_SLOT0 | I2S_TDM_SLOT1 | I2S_TDM_SLOT2 |
                              I2S_TDM_SLOT3));
    rx_tdm.slot_cfg = rx_slot;
    // Four slots, for the four microphones -- and, more importantly, the
    // transmit and receive channels of one TDM port share its clock, so
    // changing this changes the frame the speaker gets too. Two slots
    // here made the speaker go silent even though its own configuration
    // was untouched.
    rx_tdm.slot_cfg.total_slot = 4;
  }
  rx_tdm.gpio_cfg.mclk = (gpio_num_t)7;
  rx_tdm.gpio_cfg.bclk = (gpio_num_t)15;
  rx_tdm.gpio_cfg.ws = (gpio_num_t)46;
  rx_tdm.gpio_cfg.dout = (gpio_num_t)45;
  rx_tdm.gpio_cfg.din = (gpio_num_t)6;
  rx_tdm.gpio_cfg.invert_flags.mclk_inv = false;
  rx_tdm.gpio_cfg.invert_flags.bclk_inv = false;
  rx_tdm.gpio_cfg.invert_flags.ws_inv = false;

  if (i2s_new_channel(&chan_cfg, nullptr, &s_rx) != ESP_OK) {
    Serial.printf("audio349: i2s_new_channel(rx) failed\n");
    return false;
  }
  if (i2s_channel_init_tdm_mode(s_rx, &rx_tdm) != ESP_OK) {
    Serial.printf("audio349: i2s_channel_init_tdm_mode(rx) failed\n");
    return false;
  }

  i2s_tdm_config_t tx_tdm = rx_tdm;
  {
    const i2s_tdm_slot_config_t tx_slot = I2S_TDM_PHILIPS_SLOT_DEFAULT_CONFIG(
        I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO,
        (i2s_tdm_slot_mask_t)(I2S_TDM_SLOT0 | I2S_TDM_SLOT1));
    tx_tdm.slot_cfg = tx_slot;
    tx_tdm.slot_cfg.total_slot = 2;   // a stereo pair for the speaker
  }

  if (i2s_new_channel(&chan_cfg, &s_tx, nullptr) != ESP_OK) {
    Serial.printf("audio349: i2s_new_channel(tx) failed\n");
    return false;
  }
  if (i2s_channel_init_tdm_mode(s_tx, &tx_tdm) != ESP_OK) {
    Serial.printf("audio349: i2s_channel_init_tdm_mode(tx) failed\n");
    return false;
  }

  // The new API needs the channels enabled explicitly before any read or
  // write; without it every call fails with "the channel is not enabled".
  if (i2s_channel_enable(s_rx) != ESP_OK) {
    Serial.printf("audio349: i2s_channel_enable(rx) failed\n");
    return false;
  }
  if (i2s_channel_enable(s_tx) != ESP_OK) {
    Serial.printf("audio349: i2s_channel_enable(tx) failed\n");
    return false;
  }

  // The speaker amplifier.
  display349::setExpanderBit(kTcaExioAmp, true);
    {
    uint8_t regs[4] = {0, 0, 0, 0};
    for (int r = 0; r < 4; ++r) {
      display349::expanderRegister(r, regs[r]);
    }
    Serial.printf("audio349: expander in=0x%02X out=0x%02X pol=0x%02X cfg=0x%02X\n",
                  regs[0], regs[1], regs[2], regs[3]);
  }
Serial.printf("audio349: amplifier enabled (EXIO7), expander out=0x%02X\\n",
                display349::expanderOutput());

  if (s_es7210) {
    s_micReady = es7210Begin() && es7210Start();
    Serial.printf("audio349: ES7210 mic %s\n", s_micReady ? "up" : "init failed");
    // Read the registers back so the wiring can be checked against the
    // vendor driver's expected values.
    Serial.printf("audio349: es7210 reg00=%02X reg01=%02X reg08=%02X reg11=%02X reg12=%02X\n",
                  readReg(s_es7210, kReg00), readReg(s_es7210, kReg01),
                  readReg(s_es7210, kReg08), readReg(s_es7210, kReg11),
                  readReg(s_es7210, kReg12));
    Serial.printf("audio349: es7210 reg40=%02X reg41=%02X reg43=%02X reg45=%02X reg4B=%02X reg4C=%02X\n",
                  readReg(s_es7210, kReg40), readReg(s_es7210, kReg41),
                  readReg(s_es7210, kReg43), readReg(s_es7210, kReg45),
                  readReg(s_es7210, kReg4B), readReg(s_es7210, kReg4C));
    Serial.printf("audio349: es7210 reg06=%02X reg47=%02X reg49=%02X\n",
                  readReg(s_es7210, kReg06), readReg(s_es7210, 0x47),
                  readReg(s_es7210, 0x49));
  }

  // The tone queue: beep() enqueues, the audio task drains it in order.
  s_toneQueue = xQueueCreate(8, sizeof(ToneReq));
  if (!s_toneQueue) {
    Serial.printf("audio349: tone queue alloc failed\n");
    return false;
  }

  // The audio task owns every I2S call from here on.
  if (xTaskCreate(audioTask, "audio", 4096, nullptr, 2, nullptr) != pdPASS) {
    Serial.printf("audio349: audio task failed to start\n");
    return false;
  }

  Serial.printf("audio349: ES8311 up, I2S 48 kHz 16 bit TDM, mic %s\n",
                s_micReady ? "up" : "absent");
  return true;
}

bool micReady() { return s_micReady; }

int micLevel() { return s_level; }

bool beep(uint16_t hz, uint16_t ms) {
  if (!hz || !ms || !s_toneQueue) {
    return false;
  }
  const ToneReq req = {hz, ms};
  // CHECK the send. A full queue (depth 8) means the tone was DROPPED, and
  // reporting "played" for a tone nobody heard is worse than reporting the
  // miss: the caller logs a notification that never happened.
  if (xQueueSend(s_toneQueue, &req, 0) != pdTRUE) {
    Serial.printf("audio349: beep(%u,%u) DROPPED -- tone queue full\n",
                  (unsigned)hz, (unsigned)ms);
    return false;
  }
  return true;
}

bool beepSilence(uint16_t ms) {
  if (!ms || !s_toneQueue) {
    return false;
  }
  // hz == 0 marks the request as a silent gap; the audio task writes zeros
  // for it. Same queue, same overflow check, same drop reporting as beep().
  const ToneReq req = {0, ms};
  if (xQueueSend(s_toneQueue, &req, 0) != pdTRUE) {
    Serial.printf("audio349: beepSilence(%u) DROPPED -- tone queue full\n",
                  (unsigned)ms);
    return false;
  }
  return true;
}

uint32_t rxBytes() { return s_rxBytes; }

int rxPeak() { return s_peak; }

void requestSpeakerTest() {
  s_testPeak = 0;
  s_testDone = false;
  s_testRequested = true;
}

int speakerTestResult() { return s_testPeak; }

bool speakerTestDone() { return s_testDone; }

bool playPcm(const uint8_t* data, size_t bytes) {
  if (!data || bytes == 0 || s_pcmBusy) {
    return false;
  }
  s_pcm = data;
  s_pcmBytes = bytes;
  s_pcmBusy = true;
  // Wait for the audio task to finish with it. The caller owns the
  // buffer and frees it once this returns.
  // The PCM is 48 kHz STEREO 16-bit: 192000 bytes a second, not 192.
  // The old divisor gave a long phrase a deadline a thousand times too
  // short, so the buffer was freed while the audio was still playing.
  const uint32_t deadline = millis() + (uint32_t)(bytes / 192000) + 15000;
  while (s_pcmBusy && millis() < deadline) {
    delay(10);
  }
  return !s_pcmBusy;
}

bool speaking() { return s_pcmBusy; }

int speechLevel() { return s_speechLevel; }

void setVolume(uint8_t pct) {
  s_volume = pct > 100 ? 100 : pct;
  if (s_es8311) {
    writeReg(s_es8311, 0x32, (uint8_t)(s_volume * 256 / 100 - 1));
  }
}

}  // namespace audio349