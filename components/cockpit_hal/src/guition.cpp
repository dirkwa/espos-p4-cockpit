// SPDX-License-Identifier: Apache-2.0
// Guition ESP32-S3-4848S040: 480x480 ST7701S over RGB, GT911 touch.
#include "cockpit_hal/guition_4848s040.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "esp_lcd_panel_io_additions.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_lcd_st7701.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_log.h"

namespace cockpit_hal {
namespace {
const char* TAG = "guition";
esp_lcd_panel_handle_t s_panel = nullptr;
esp_lcd_touch_handle_t s_touch = nullptr;

#define CMD(c, ...) { c, (const uint8_t[]){__VA_ARGS__}, sizeof((uint8_t[]){__VA_ARGS__}), 0 }

// From ESPHome's mipi_rgb/models/st7701s.py (MIT).
static const st7701_lcd_init_cmd_t init_cmds[] = {
    CMD(0xFF, 0x77, 0x01, 0x00, 0x00, 0x10),
    CMD(0xC0, 0x3B, 0x00), CMD(0xC1, 0x0D, 0x02), CMD(0xC2, 0x31, 0x05),
    CMD(0xB0, 0x00, 0x11, 0x18, 0x0E, 0x11, 0x06, 0x07, 0x08, 0x07, 0x22, 0x04, 0x12, 0x0F, 0xAA, 0x31, 0x18),
    CMD(0xB1, 0x00, 0x11, 0x19, 0x0E, 0x12, 0x07, 0x08, 0x08, 0x08, 0x22, 0x04, 0x11, 0x11, 0xA9, 0x32, 0x18),
    CMD(0xFF, 0x77, 0x01, 0x00, 0x00, 0x11),
    CMD(0xB0, 0x60), CMD(0xB1, 0x32), CMD(0xB2, 0x07), CMD(0xB3, 0x80), CMD(0xB5, 0x49),
    CMD(0xB7, 0x85), CMD(0xB8, 0x21), CMD(0xC1, 0x78), CMD(0xC2, 0x78),
    CMD(0xE0, 0x00, 0x1B, 0x02),
    CMD(0xE1, 0x08, 0xA0, 0x00, 0x00, 0x07, 0xA0, 0x00, 0x00, 0x00, 0x44, 0x44),
    CMD(0xE2, 0x11, 0x11, 0x44, 0x44, 0xED, 0xA0, 0x00, 0x00, 0xEC, 0xA0, 0x00, 0x00),
    CMD(0xE3, 0x00, 0x00, 0x11, 0x11),
    CMD(0xE4, 0x44, 0x44),
    CMD(0xE5, 0x0A, 0xE9, 0xD8, 0xA0, 0x0C, 0xEB, 0xD8, 0xA0, 0x0E, 0xED, 0xD8, 0xA0, 0x10, 0xEF, 0xD8, 0xA0),
    CMD(0xE6, 0x00, 0x00, 0x11, 0x11), CMD(0xE7, 0x44, 0x44),
    CMD(0xE8, 0x09, 0xE8, 0xD8, 0xA0, 0x0B, 0xEA, 0xD8, 0xA0, 0x0D, 0xEC, 0xD8, 0xA0, 0x0F, 0xEE, 0xD8, 0xA0),
    CMD(0xEB, 0x02, 0x00, 0xE4, 0xE4, 0x88, 0x00, 0x40), CMD(0xEC, 0x3C, 0x00),
    CMD(0xED, 0xAB, 0x89, 0x76, 0x54, 0x02, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x20, 0x45, 0x67, 0x98, 0xBA),
    CMD(0xFF, 0x77, 0x01, 0x00, 0x00, 0x13),
    CMD(0xE5, 0xE4),
    CMD(0xFF, 0x77, 0x01, 0x00, 0x00, 0x10),
    CMD(0xCD, 0x00),
    CMD(0xC7, 0x04),                 /* mirror X */
    CMD(0x36, 0x10),                 /* mirror Y */
    {0x11, NULL, 0, 120},            /* sleep out */
    {0x29, NULL, 0, 20},             /* display on */
};

}  // namespace

void GuitionDisplay::init() {
  spi_line_config_t lines = {};
  lines.cs_io_type = IO_TYPE_GPIO;
  lines.cs_gpio_num = 39;
  lines.scl_io_type = IO_TYPE_GPIO;
  lines.scl_gpio_num = 48;
  lines.sda_io_type = IO_TYPE_GPIO;
  lines.sda_gpio_num = 47;
  esp_lcd_panel_io_3wire_spi_config_t io_cfg = ST7701_PANEL_IO_3WIRE_SPI_CONFIG(lines, 0);
  esp_lcd_panel_io_handle_t io;
  ESP_ERROR_CHECK(esp_lcd_new_panel_io_3wire_spi(&io_cfg, &io));

  esp_lcd_rgb_panel_config_t rgb = {};
  rgb.clk_src = LCD_CLK_SRC_DEFAULT;
  rgb.data_width = 16;
  rgb.in_color_format = LCD_COLOR_FMT_RGB565;
  rgb.num_fbs = 1;
  rgb.bounce_buffer_size_px = kWidth * 10;
  rgb.de_gpio_num = GPIO_NUM_18;
  rgb.vsync_gpio_num = GPIO_NUM_17;
  rgb.hsync_gpio_num = GPIO_NUM_16;
  rgb.pclk_gpio_num = GPIO_NUM_21;
  rgb.disp_gpio_num = GPIO_NUM_NC;
  const int data[16] = {4, 5, 6, 7, 15, 8, 20, 3, 46, 9, 10, 11, 12, 13, 14, 0};  // B0-4, G0-5, R0-4
  for (int i = 0; i < 16; i++) rgb.data_gpio_nums[i] = (gpio_num_t)data[i];
  rgb.timings.pclk_hz = 12 * 1000 * 1000;
  rgb.timings.h_res = kWidth;
  rgb.timings.v_res = kHeight;
  rgb.timings.hsync_pulse_width = 10;
  rgb.timings.hsync_back_porch = 10;
  rgb.timings.hsync_front_porch = 20;
  rgb.timings.vsync_pulse_width = 10;
  rgb.timings.vsync_back_porch = 10;
  rgb.timings.vsync_front_porch = 10;
  rgb.flags.fb_in_psram = 1;

  st7701_vendor_config_t vendor = {};
  vendor.init_cmds = init_cmds;
  vendor.init_cmds_size = sizeof(init_cmds) / sizeof(init_cmds[0]);
  vendor.rgb_config = &rgb;
  esp_lcd_panel_dev_config_t dev = {};
  dev.reset_gpio_num = GPIO_NUM_NC;
  dev.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
  dev.bits_per_pixel = 18;
  dev.vendor_config = &vendor;
  ESP_ERROR_CHECK(esp_lcd_new_panel_st7701(io, &dev, &s_panel));
  ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
  ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));

  ledc_timer_config_t timer = {};
  timer.speed_mode = LEDC_LOW_SPEED_MODE;
  timer.duty_resolution = LEDC_TIMER_10_BIT;
  timer.timer_num = LEDC_TIMER_0;
  timer.freq_hz = 25000;  // above hearing: the backlight driver whines at 5 kHz
  timer.clk_cfg = LEDC_AUTO_CLK;
  ESP_ERROR_CHECK(ledc_timer_config(&timer));
  ledc_channel_config_t ch = {};
  ch.gpio_num = 38;
  ch.speed_mode = LEDC_LOW_SPEED_MODE;
  ch.channel = LEDC_CHANNEL_0;
  ch.timer_sel = LEDC_TIMER_0;
  ESP_ERROR_CHECK(ledc_channel_config(&ch));
}

void GuitionDisplay::flush(int x, int y, int w, int h, const void* buf) {
  esp_lcd_panel_draw_bitmap(s_panel, x, y, x + w, y + h, buf);
}

void GuitionDisplay::set_brightness(uint8_t pct) {
  if (pct > 100) pct = 100;
  ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 1023u * pct / 100);
  ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

void GuitionTouch::init() {
  i2c_master_bus_config_t bus_cfg = {};
  bus_cfg.i2c_port = -1;
  bus_cfg.sda_io_num = GPIO_NUM_19;
  bus_cfg.scl_io_num = GPIO_NUM_45;
  bus_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
  bus_cfg.flags.enable_internal_pullup = 1;
  i2c_master_bus_handle_t bus;
  ESP_ERROR_CHECK(i2c_new_master_bus(&bus_cfg, &bus));
  esp_lcd_panel_io_i2c_config_t io_cfg = ESP_LCD_TOUCH_IO_I2C_GT911_CONFIG();
  io_cfg.scl_speed_hz = 400000;
  esp_lcd_panel_io_handle_t io;
  ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(bus, &io_cfg, &io));
  esp_lcd_touch_config_t cfg = {};
  cfg.x_max = GuitionDisplay::kWidth;
  cfg.y_max = GuitionDisplay::kHeight;
  cfg.rst_gpio_num = GPIO_NUM_NC;
  cfg.int_gpio_num = GPIO_NUM_NC;
  // The panel init flips the picture; the GT911 has to follow.
  cfg.flags.mirror_x = 1;
  cfg.flags.mirror_y = 1;
  if (esp_lcd_touch_new_i2c_gt911(io, &cfg, &s_touch) != ESP_OK) {
    ESP_LOGW(TAG, "GT911 not found, display only");
    s_touch = nullptr;
  }
}

TouchDriver::TouchPoint GuitionTouch::read() {
  TouchPoint p = {0, 0, false};
  if (!s_touch) return p;
  esp_lcd_touch_point_data_t pt[1];
  uint8_t n = 0;
  esp_lcd_touch_read_data(s_touch);
  if (esp_lcd_touch_get_data(s_touch, pt, &n, 1) == ESP_OK && n > 0) {
    p = {pt[0].x, pt[0].y, true};
  }
  return p;
}

}  // namespace cockpit_hal
