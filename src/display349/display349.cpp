#include "display349.h"

#include "axs15231b/esp_lcd_axs15231b.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_interface.h"
#include "esp_lcd_panel_dev.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include <cstring>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace display349 {
namespace {

constexpr spi_host_device_t kSpiHost = SPI3_HOST;
constexpr int kLcdCmdBits = 32;
constexpr int kLcdParamBits = 8;
constexpr int kPclkHz = 40 * 1000 * 1000;
constexpr int kChunkRows = 32;  // native rows per DMA transfer
// The panel's row is exactly WIDTH (172) pixels. Waveshare's own demo sends
// EXAMPLE_LCD_H_RES (172) per row -- not a padded width -- and it works. The
// old code padded every row to 176 ("172 is not a multiple of 8, memory is
// 176 wide"); that was wrong. The GRAM row is 172, so the 4 extra pixels per
// row wrapped into the start of the next row, shifting every row 4px and
// shearing the whole image -- text came out misaligned / interlaced. No
// padding: each row is exactly 172 wide, like Waveshare sends it.
constexpr int kDrawWidth = WIDTH;
constexpr int kPadPixels = kDrawWidth - WIDTH;  // 0 -- rows are exactly full
// Byte order. Waveshare's LVGL demo calls lv_draw_sw_rgb565_swap() before
// esp_lcd_panel_draw_bitmap, but that swap is for LVGL's buffer layout -- M5GFX
// does NOT need it: the sprite is already in the panel's expected byte order.
// Glass-confirmed 25 Dec (Johnny): with the swap ON, bearish red rendered blue
// and bullish green rendered red -- the byte-order signature. So the flush does
// NOT swap. Both flush paths honour this flag; keep it false.
constexpr bool kSwapBytes = false;

// TCA9554 I/O expander on the V2 board: the backlight enable and the
// battery power latch live here.
constexpr int kExpanderAddr = 0x20;
constexpr int kTcaRegOutput = 0x01;
constexpr int kTcaRegConfig = 0x03;
constexpr int kTcaExioV2BacklightEnable = 1;
constexpr int kTcaExioAmpBit = 7;
// On V2 the panel's RESET line is not on a GPIO at all -- it is EXIO5 of
// the TCA9554. Waveshare's own V2 example drives it (high, 30 ms, low
// 250 ms, high, 30 ms) before esp_lcd_panel_init(). Skipping it leaves
// the AXS15231B in its power-on state and the screen fills with garbage.
constexpr int kTcaExioLcdReset = 5;
constexpr int kTcaExioBatteryLatch = 6;

esp_lcd_panel_handle_t g_panel = nullptr;
esp_lcd_panel_io_handle_t g_io = nullptr;
// Counts completed transfers. esp_lcd_panel_draw_bitmap() only QUEUES
// the transfer on the SPI bus and returns immediately, so without this
// the next chunk would overwrite the DMA buffer while the previous one
// was still on the wire. The panel then displays a torn composite of
// several frames -- old shapes mixed with new ones, plus speckles along
// the edges. Phosphor uses exactly this callback for the same reason.
SemaphoreHandle_t g_flushDone = nullptr;
bool g_flushPending = false;
i2c_master_bus_handle_t s_exp_bus = nullptr;
i2c_master_dev_handle_t s_exp_dev = nullptr;
uint16_t* g_dma = nullptr;

// Landscape orientation index, runtime-tunable: bit0 mirrors the content
// left-right, bit1 mirrors it top-bottom. Johnny dials it in with a tap
// (see setLandscapeFlip); the trader firmware persists it to NVS.
static int s_flipIndex = 0;
bool g_v2 = false;
uint32_t g_flushErrors = 0;
uint32_t g_flushCount = 0;
char g_revision[8] = "?";

// The AXS15231B power-on commands. Waveshare's example and Phosphor both
// pass exactly this pair: sleep out, then display on. The data pointer
// has to stay alive for as long as the driver holds it, so these are
// file-scope statics rather than a C compound literal (which is not
// valid C++).
const uint8_t kInitCmdData[] = {0x00};
const axs15231b_lcd_init_cmd_t kInitCmds[] = {
    {0x11, kInitCmdData, sizeof(kInitCmdData), 100},  // sleep out
    {0x29, kInitCmdData, sizeof(kInitCmdData), 100},  // display on
    {0x22, kInitCmdData, sizeof(kInitCmdData), 200},  // all pixels off: wipes
                                                        // the panel's memory
                                                        // so nothing stale
                                                        // survives
    {0x35, kInitCmdData, sizeof(kInitCmdData), 0},    // TE on, so the V2
                                                        // revision can be
                                                        // detected from the
                                                        // TE pulses
};

bool fail(const char* stage, esp_err_t err) {
  // NOTE: ESP_LOG* goes to UART0, not the USB CDC this board is on, so
  // these go through Serial where they can actually be read.
  Serial.printf("display349: %s failed: %s\n", stage, esp_err_to_name(err));
  return false;
}

bool expanderWrite(uint8_t reg, uint8_t value) {
  if (!s_exp_dev) {
    return false;
  }
  const uint8_t payload[2] = {reg, value};
  return i2c_master_transmit(s_exp_dev, payload, sizeof(payload),
                             pdMS_TO_TICKS(200)) == ESP_OK;
}

bool expanderRead(uint8_t reg, uint8_t& value) {
  if (!s_exp_dev) {
    return false;
  }
  return i2c_master_transmit_receive(s_exp_dev, &reg, 1, &value, 1,
                                       pdMS_TO_TICKS(200)) == ESP_OK;
}

// Count the edges the panel pulses on the TE pin. On V2 that pin carries
// the tearing-effect signal (roughly 9 frames of 18 edges per 150 ms);
// on V1 it is the reset line, held high by the pull-up and therefore
// still. Phosphor uses the same test.
bool detectRevision() {
  pinMode(PIN_TE_OR_RST, INPUT_PULLUP);
  int edges = 0;
  int last = digitalRead(PIN_TE_OR_RST);
  const uint32_t t0 = micros();
  while (micros() - t0 < 150000) {
    const int v = digitalRead(PIN_TE_OR_RST);
    if (v != last) {
      ++edges;
    }
    last = v;
  }
  return edges >= 6 && edges <= 80;
}

// Called from the SPI task when a colour transfer has finished.
bool IRAM_ATTR onColorTransDone(esp_lcd_panel_io_handle_t io,
                                esp_lcd_panel_io_event_data_t* edata, void* user_ctx) {
  SemaphoreHandle_t sem = static_cast<SemaphoreHandle_t>(user_ctx);
  if (sem) {
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(sem, &woken);
    if (woken == pdTRUE) {
      portYIELD_FROM_ISR();
    }
  }
  return false;
}

void initExpander() {
  i2c_master_bus_config_t bus_conf = {};
  bus_conf.i2c_port = I2C_NUM_0;
  bus_conf.sda_io_num = static_cast<gpio_num_t>(PIN_EXP_SDA);
  bus_conf.scl_io_num = static_cast<gpio_num_t>(PIN_EXP_SCL);
  bus_conf.clk_source = I2C_CLK_SRC_DEFAULT;
  bus_conf.glitch_ignore_cnt = 7;
  bus_conf.flags.enable_internal_pullup = true;
  if (i2c_new_master_bus(&bus_conf, &s_exp_bus) != ESP_OK) {
    log_e("display349: i2c_new_master_bus failed");
    s_exp_bus = nullptr;
    return;
  }
  // Hold the battery power latch closed so a battery-powered board does
  // not switch itself off, and enable the backlight on V2.
  i2c_device_config_t dev = {};
  dev.dev_addr_length = I2C_ADDR_BIT_LEN_7;
  dev.device_address = kExpanderAddr;
  dev.scl_speed_hz = 300000;
  if (i2c_master_bus_add_device(s_exp_bus, &dev, &s_exp_dev) != ESP_OK) {
    log_e("display349: TCA9554 not found");
    s_exp_dev = nullptr;
    return;
  }

  // Level first, then direction -- the way Phosphor does it, so the
  // amplifier is not glitched when its pin becomes an output.
  uint8_t output = 0xff;
  if (expanderRead(kTcaRegOutput, output)) {
    // EXIO6 is the BATTERY POWER LATCH: hold it HIGH and the lithium cell
    // keeps the board alive when USB is pulled; drive it LOW and the board
    // powers off the instant USB is removed -- which is exactly the 25 Dec
    // failure Johnny reported. Waveshare's V2 demo, the Techpad
    // unified-firmware build log and the LCD Wizard pinout all agree:
    // "pin 6 set high at boot -- battery power hold". The old comment here
    // calling EXIO6 an audio "SYS_EN" was a misread; the speaker amplifier
    // is EXIO7 (kTcaExioAmpBit), enabled separately by audio349, so this
    // pin has nothing to do with sound.
    output |= (1 << kTcaExioBatteryLatch);
    output |= (1 << kTcaExioV2BacklightEnable);
    output |= (1 << kTcaExioLcdReset);  // reset released; the line is active low
    output &= ~(1 << kTcaExioAmpBit);   // amplifier off until the audio is up
    expanderWrite(kTcaRegOutput, output);
  }
  uint8_t config = 0xff;
  if (expanderRead(kTcaRegConfig, config)) {
    config &= ~(1 << kTcaExioBatteryLatch);
    config &= ~(1 << kTcaExioV2BacklightEnable);
    config &= ~(1 << kTcaExioLcdReset);
    // EXIO7 IS THE SPEAKER AMPLIFIER. It has to be an OUTPUT: as an
    // input the pin keeps its high-impedance state, the amplifier never
    // gets enabled, and the pet is completely silent. Waveshare's own
    // V2 audio example drives it the same way (it calls it NS_MODE
    // there); Phosphor calls it the amplifier enable.
    config &= ~(1 << kTcaExioAmpBit);
    expanderWrite(kTcaRegConfig, config);
  }
}

// Reset the panel through the expander, exactly as Waveshare's V2 demo
// does: the line is active low, so it idles high and the pulse is low.
void resetPanel() {
  uint8_t value = 0xff;
  if (!expanderRead(kTcaRegOutput, value)) {
    return;
  }
  const auto drive = [&](bool resetAsserted) {
    uint8_t v = 0xff;
    if (!expanderRead(kTcaRegOutput, v)) {
      return;
    }
    if (resetAsserted) {
      v &= ~(1 << kTcaExioLcdReset);
    } else {
      v |= (1 << kTcaExioLcdReset);
    }
    expanderWrite(kTcaRegOutput, v);
  };
  drive(false);
  delay(30);
  drive(true);
  delay(250);
  drive(false);
  delay(30);
}

// The backlight is an ACTIVE LOW PWM input: duty 0 is full brightness.
void initBacklight(int pin) {
  ledc_timer_config_t timer = {};
  timer.speed_mode = LEDC_LOW_SPEED_MODE;
  timer.duty_resolution = LEDC_TIMER_8_BIT;
  timer.timer_num = LEDC_TIMER_3;
  timer.freq_hz = 50 * 1000;
  timer.clk_cfg = LEDC_USE_RC_FAST_CLK;
  ledc_timer_config(&timer);

  ledc_channel_config_t channel = {};
  channel.gpio_num = pin;
  channel.speed_mode = LEDC_LOW_SPEED_MODE;
  channel.channel = LEDC_CHANNEL_1;
  channel.intr_type = LEDC_INTR_DISABLE;
  channel.timer_sel = LEDC_TIMER_3;
  channel.duty = 0;  // active low -> 0 is full brightness
  channel.hpoint = 0;
  ledc_channel_config(&channel);
}

}  // namespace

bool begin() {
  if (g_panel) {
    return true;
  }

  initExpander();

  spi_bus_config_t bus = {};
  bus.sclk_io_num = PIN_LCD_SCLK;
  bus.data0_io_num = PIN_LCD_DATA0;
  bus.data1_io_num = PIN_LCD_DATA1;
  bus.data2_io_num = PIN_LCD_DATA2;
  bus.data3_io_num = PIN_LCD_DATA3;
  bus.max_transfer_sz = kDrawWidth * kChunkRows * sizeof(uint16_t);
  if (spi_bus_initialize(kSpiHost, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
    return fail("spi_bus_initialize", ESP_FAIL);
  }

  esp_lcd_panel_io_spi_config_t io_conf = {};
  io_conf.cs_gpio_num = PIN_LCD_CS;
  io_conf.dc_gpio_num = -1;
  io_conf.spi_mode = 3;
  io_conf.pclk_hz = kPclkHz;
  io_conf.trans_queue_depth = 10;
  io_conf.lcd_cmd_bits = kLcdCmdBits;
  io_conf.lcd_param_bits = kLcdParamBits;
  io_conf.flags.quad_mode = true;
  // The transfer-done callback: without it the DMA buffer is reused
  // while the previous chunk is still being transmitted.
  g_flushDone = xSemaphoreCreateCounting(2, 0);
  io_conf.on_color_trans_done = onColorTransDone;
  io_conf.user_ctx = g_flushDone;
  esp_err_t err = esp_lcd_new_panel_io_spi(kSpiHost, &io_conf, &g_io);
  if (err != ESP_OK) {
    return fail("esp_lcd_new_panel_io_spi", err);
  }

  // The vendor config is the one Phosphor v2.0.3 uses on this exact
  // board: QSPI mode, plus the sleep-out / display-on command pair.
  axs15231b_vendor_config_t vendor = {};
  vendor.flags.use_qspi_interface = 1;
  vendor.init_cmds = kInitCmds;
  vendor.init_cmds_size = sizeof(kInitCmds) / sizeof(kInitCmds[0]);

  esp_lcd_panel_dev_config_t panel_conf = {};
  panel_conf.reset_gpio_num = -1;  // no panel reset on V2; on V1 it is driven below
  panel_conf.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
  panel_conf.bits_per_pixel = 16;
  panel_conf.vendor_config = &vendor;

  err = esp_lcd_new_panel_axs15231b(g_io, &panel_conf, &g_panel);
  if (err != ESP_OK) {
    return fail("esp_lcd_new_panel_axs15231b", err);
  }

  // The panel has to be reset before it is initialised. On V2 that reset
  // is EXIO5 of the expander, not a GPIO.
  resetPanel();

  err = esp_lcd_panel_init(g_panel);
  if (err != ESP_OK) {
    return fail("esp_lcd_panel_init", err);
  }

  g_v2 = detectRevision();
  strlcpy(g_revision, g_v2 ? "v2" : "v1", sizeof(g_revision));

  if (!g_v2) {
    // V1: the panel reset really is on GPIO21, and it needs the full
    // 1 -> 0 -> 1 sequence with a 250 ms low pulse.
    const gpio_num_t rst = static_cast<gpio_num_t>(PIN_TE_OR_RST);
    pinMode(rst, OUTPUT);
    gpio_set_level(rst, 1);
    vTaskDelay(pdMS_TO_TICKS(30));
    gpio_set_level(rst, 0);
    vTaskDelay(pdMS_TO_TICKS(250));
    gpio_set_level(rst, 1);
    vTaskDelay(pdMS_TO_TICKS(30));
    pinMode(rst, INPUT_PULLUP);
    esp_lcd_panel_init(g_panel);
  }

  initBacklight(g_v2 ? PIN_BL_V2 : PIN_BL_V1);

  g_dma = static_cast<uint16_t*>(
      heap_caps_malloc(kDrawWidth * kChunkRows * sizeof(uint16_t), MALLOC_CAP_DMA));
  if (!g_dma) {
    log_e("display349: DMA buffer allocation failed");
  }

  // Read the expander back, so the backlight enable and the amplifier
  // enable can be checked from the log instead of guessed at.
  uint8_t cfgReg = 0, outReg = 0;
  expanderRead(kTcaRegConfig, cfgReg);
  expanderRead(kTcaRegOutput, outReg);
  Serial.printf("display349: AXS15231B %dx%d QSPI up, board %s\n", WIDTH, HEIGHT, g_revision);
  Serial.printf("display349: expander config=0x%02X output=0x%02X (BL_EN bit1=%d AMP bit7=%d)\n",
                cfgReg, outReg, (outReg >> kTcaExioV2BacklightEnable) & 1,
                (outReg >> kTcaExioAmpBit) & 1);
  return true;
}

void flush(const void* rgb565, int width, int height) {
  if (!g_panel || !rgb565 || !g_dma) {
    return;
  }
  const uint16_t* src = static_cast<const uint16_t*>(rgb565);
  if (!g_flushDone) {
    return;
  }
  for (int y = 0; y < height; y += kChunkRows) {
    // The previous chunk must be off the wire before the DMA buffer is
    // refilled, or the panel receives a mix of two chunks.
    if (g_flushPending) {
      if (xSemaphoreTake(g_flushDone, pdMS_TO_TICKS(500)) != pdTRUE) {
        // A transfer never finished: drop the frame rather than tear it.
        g_flushPending = false;
        return;
      }
      g_flushPending = false;
    }
    const int rows = (height - y < kChunkRows) ? (height - y) : kChunkRows;
    // Copy the rows out one at a time, padding each to kDrawWidth.
    // BYTE ORDER: a LovyanGFX 16-bit sprite stores pixels as native
    // uint16 -- little-endian on the ESP32-S3. The AXS15231B wants the
    // high byte first: Waveshare's V2 demo runs lv_draw_sw_rgb565_swap()
    // on every pixel before draw_bitmap, and Phosphor swaps too. So with
    // kSwapBytes set we bswap16 each pixel. If red and blue ever come out
    // exchanged, flip the constant.
    for (int r = 0; r < rows; ++r) {
      const uint16_t* row = src + static_cast<size_t>(y + r) * width;
      uint16_t* dst = g_dma + static_cast<size_t>(r) * kDrawWidth;
      if (kSwapBytes) {
        for (int i = 0; i < width; ++i) {
          dst[i] = __builtin_bswap16(row[i]);
        }
      } else {
        memcpy(dst, row, static_cast<size_t>(width) * sizeof(uint16_t));
      }
      // The padding pixels are black, so the panel's extra columns are
      // cleared rather than left holding stale content.
      memset(dst + width, 0, static_cast<size_t>(kPadPixels) * sizeof(uint16_t));
    }
    // The AXS15231B driver takes an EXCLUSIVE end coordinate: it sets the
    // address window to (x_start .. x_end - 1) and sends
    // (x_end - x_start) * (y_end - y_start) pixels. Passing width - 1
    // here would make every row one pixel short, which shears the whole
    // image into garbage.
    const esp_err_t err =
        esp_lcd_panel_draw_bitmap(g_panel, 0, y, kDrawWidth, y + rows, g_dma);
    if (err == ESP_OK) {
      g_flushPending = true;
    }
    if (err != ESP_OK) {
      ++g_flushErrors;
      if (g_flushErrors == 1) {
        Serial.printf("display349: draw_bitmap failed: %s\n", esp_err_to_name(err));
      }
    }
  }
  // Wait for the last chunk too, so the next frame cannot start while
  // this one is still going out.
  if (g_flushPending) {
    xSemaphoreTake(g_flushDone, pdMS_TO_TICKS(500));
    g_flushPending = false;
  }
  ++g_flushCount;
}

// Landscape flush: the trader panel is mounted HORIZONTALLY, so the UI is
// rendered as a 640-wide x 172-tall frame and has to be transposed into the
// 172-column x 640-row controller frame to read upright. Content pixel
// (lx, ly) lands at controller (x = ly, y = lx), i.e. controller(x, y) =
// content(y, x), read from the row-major sprite as src[ly * 640 + lx]. Each
// controller row is gathered across the sprite with a stride of 640, byte-ordered
// per kSwapBytes (OFF -- an M5GFX sprite is already panel-ready), and sent 172
// wide -- same DMA chunking as flush().
//
// Orientation tuning: which transpose reads upright depends on which way the
// panel was turned. kFlipLX / kFlipLY below mirror that axis; false/false is
// the base transpose. If the image comes out mirrored or upside down, flip
// the matching bit.
void flushLandscape(const void* rgb565) {
  if (!g_panel || !rgb565 || !g_dma) {
    return;
  }
  const uint16_t* src = static_cast<const uint16_t*>(rgb565);
  if (!g_flushDone) {
    return;
  }
  // Orientation is runtime-tunable: Johnny taps to cycle it and it is saved
  // to NVS, so it survives reboots. bit0 mirrors the content left-right,
  // bit1 mirrors it top-bottom. The four combinations exhaust every way the
  // transposed frame can land on the glass, so exactly one reads upright no
  // matter how the panel is physically mounted.
  const bool kFlipLX = (s_flipIndex & 1) != 0;
  const bool kFlipLY = ((s_flipIndex >> 1) & 1) != 0;
  constexpr int lw = HEIGHT;       // 640 -- landscape width (= sprite stride)
  constexpr int lh = WIDTH;        // 172 -- landscape height
  for (int y = 0; y < HEIGHT; y += kChunkRows) {
    if (g_flushPending) {
      if (xSemaphoreTake(g_flushDone, pdMS_TO_TICKS(500)) != pdTRUE) {
        g_flushPending = false;
        return;
      }
      g_flushPending = false;
    }
    const int rows = (HEIGHT - y < kChunkRows) ? (HEIGHT - y) : kChunkRows;
    for (int r = 0; r < rows; ++r) {
      const int cy = y + r;  // controller row (0..639) == content x
      uint16_t* dst = g_dma + static_cast<size_t>(r) * kDrawWidth;
      for (int x = 0; x < WIDTH; ++x) {  // controller column == content y
        const int lx = kFlipLX ? (lw - 1 - cy) : cy;
        const int ly = kFlipLY ? (lh - 1 - x) : x;
        dst[x] = kSwapBytes ? __builtin_bswap16(src[ly * lw + lx])
                            : src[ly * lw + lx];
      }
    }
    const esp_err_t err =
        esp_lcd_panel_draw_bitmap(g_panel, 0, y, kDrawWidth, y + rows, g_dma);
    if (err == ESP_OK) {
      g_flushPending = true;
    }
    if (err != ESP_OK) {
      ++g_flushErrors;
      if (g_flushErrors == 1) {
        Serial.printf("display349: landscape draw_bitmap failed: %s\n",
                      esp_err_to_name(err));
      }
    }
  }
  if (g_flushPending) {
    xSemaphoreTake(g_flushDone, pdMS_TO_TICKS(500));
    g_flushPending = false;
  }
  ++g_flushCount;
}

void setLandscapeFlip(int index) { s_flipIndex = index & 3; }

int landscapeFlip() { return s_flipIndex; }

const char* boardRevision() { return g_revision; }

uint32_t flushCount() { return g_flushCount; }

bool expanderRegister(uint8_t reg, uint8_t& value) {
  return expanderRead(reg, value);
}

uint8_t expanderOutput() {
  uint8_t value = 0;
  expanderRead(kTcaRegOutput, value);
  return value;
}

uint32_t flushErrors() { return g_flushErrors; }

i2c_master_bus_handle_t mainBus() { return s_exp_bus; }

void setExpanderBit(int bit, bool on) {
  if (!s_exp_dev) {
    return;
  }
  uint8_t value = 0xff;
  if (!expanderRead(kTcaRegOutput, value)) {
    return;
  }
  if (on) {
    value |= (1 << bit);
  } else {
    value &= ~(1 << bit);
  }
  expanderWrite(kTcaRegOutput, value);
}

}  // namespace display349