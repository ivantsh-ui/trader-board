#include "touch349.h"

#include "driver/i2c_master.h"

namespace touch349 {
namespace {

constexpr int kTouchAddr = 0x3b;
constexpr int kSda = 17;
constexpr int kScl = 18;
constexpr int kBusPort = 1;

// The AXS15231B touch read request. Phosphor sends exactly this.
constexpr uint8_t kReadCmd[11] = {0xb5, 0xab, 0xa5, 0x5a, 0x00, 0x00,
                                   0x00, 0x0e, 0x00, 0x00, 0x00};

i2c_master_bus_handle_t s_bus = nullptr;
i2c_master_dev_handle_t s_dev = nullptr;

}  // namespace

bool begin() {
  if (s_dev) {
    return true;
  }

  // IDF 5.x master-bus API (the touch controller lives on its own I2C
  // port, 1; the TCA9554 expander bus is port 0).
  i2c_master_bus_config_t bus_conf = {};
  bus_conf.i2c_port = static_cast<i2c_port_t>(kBusPort);
  bus_conf.sda_io_num = static_cast<gpio_num_t>(kSda);
  bus_conf.scl_io_num = static_cast<gpio_num_t>(kScl);
  bus_conf.clk_source = I2C_CLK_SRC_DEFAULT;
  bus_conf.glitch_ignore_cnt = 7;
  bus_conf.flags.enable_internal_pullup = true;
  if (i2c_new_master_bus(&bus_conf, &s_bus) != ESP_OK) {
    log_e("touch349: i2c_new_master_bus failed");
    s_bus = nullptr;
    return false;
  }

  i2c_device_config_t dev = {};
  dev.dev_addr_length = I2C_ADDR_BIT_LEN_7;
  dev.device_address = kTouchAddr;
  dev.scl_speed_hz = 300000;
  if (i2c_master_bus_add_device(s_bus, &dev, &s_dev) != ESP_OK) {
    log_e("touch349: i2c_master_bus_add_device failed");
    s_dev = nullptr;
    return false;
  }
  Serial.printf("touch349: touch controller up\n");
  return true;
}

bool read(int16_t& x, int16_t& y) {
  if (!s_dev) {
    return false;
  }
  uint8_t buf[32] = {0};
  if (i2c_master_transmit_receive(s_dev, kReadCmd, sizeof(kReadCmd), buf, sizeof(buf),
                                   pdMS_TO_TICKS(50)) != ESP_OK) {
    return false;
  }
  // buf[1] is the number of touch points; 1..4 means a finger is down.
  if (!(buf[1] > 0 && buf[1] < 5)) {
    return false;
  }
  const int along = ((buf[2] & 0x0f) << 8) | buf[3];   // along the long edge, 0..639
  const int across = ((buf[4] & 0x0f) << 8) | buf[5];  // across the short edge, 0..171

  // Straight into native portrait space.
  const int nx = across;
  const int ny = 639 - along;
  if (nx < 0 || nx > 171 || ny < 0 || ny > 639) {
    return false;
  }
  x = static_cast<int16_t>(nx);
  y = static_cast<int16_t>(ny);
  return true;
}

}  // namespace touch349
