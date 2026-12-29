// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "cockpit_hal/display_driver.h"

namespace cockpit_hal {

class GuitionDisplay : public DisplayDriver {
 public:
  static constexpr uint16_t kWidth = 480;
  static constexpr uint16_t kHeight = 480;
  void init() override;
  uint16_t width() const override { return kWidth; }
  uint16_t height() const override { return kHeight; }
  // ui.cpp allocates its own draw buffers.
  void* get_draw_buffer(int) override { return nullptr; }
  size_t get_draw_buffer_size() override { return 0; }
  void flush(int x, int y, int w, int h, const void* buf) override;
  void set_brightness(uint8_t pct) override;
  void set_display_on(bool on) override { set_brightness(on ? 100 : 0); }
};

class GuitionTouch : public TouchDriver {
 public:
  void init() override;
  TouchPoint read() override;
};

}  // namespace cockpit_hal
