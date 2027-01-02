// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

#include "lvgl.h"

namespace jlp {

// The panel's own settings, reachable without the designer or a browser:
// backlight brightness, the color theme, which extras run (BLE gateway, voice,
// NMEA 2000, where the board has them), Wi-Fi setup and screen off. Opened
// from the
// gear in the status strip, or by holding a finger still off any control for
// three seconds, which also works when a layout hides the strip.
//
// Values go through espos_config (cockpit.brightness, cockpit.theme), so
// the config web UI, the designer and this menu always agree; the change
// callbacks in app_main apply them. Process-lifetime singleton on the UI
// task, like the other overlays.
class SettingsOverlay {
 public:
  void init();
  void open();
  void close();
  bool is_open() const { return open_; }
  // Re-color from the active theme; init() and every theme change.
  void restyle();

 private:
  void sync_values();
  void style_theme_buttons();
  void style_extras();

  lv_obj_t* root_ = nullptr;      // dimmed backdrop, tap closes
  lv_obj_t* card_ = nullptr;
  lv_obj_t* title_ = nullptr;
  lv_obj_t* close_ = nullptr;
  lv_obj_t* close_lbl_ = nullptr;
  lv_obj_t* caption_bright_ = nullptr;
  lv_obj_t* slider_ = nullptr;
  lv_obj_t* bright_val_ = nullptr;
  lv_obj_t* caption_theme_ = nullptr;
  lv_obj_t* theme_btns_[4] = {};
  lv_obj_t* theme_lbls_[4] = {};
  // The extras row: one switch per extra the board has, and a restart
  // button while a switch that needs one differs from what is running.
  static constexpr int kExtras = 3;  // BLE gateway, voice, NMEA 2000
  lv_obj_t* caption_extras_ = nullptr;
  lv_obj_t* extra_btns_[kExtras] = {};
  lv_obj_t* extra_lbls_[kExtras] = {};
  lv_obj_t* restart_ = nullptr;
  lv_obj_t* restart_lbl_ = nullptr;
  lv_obj_t* wifi_ = nullptr;
  lv_obj_t* wifi_lbl_ = nullptr;
  lv_obj_t* off_ = nullptr;
  lv_obj_t* off_lbl_ = nullptr;
  lv_obj_t* hint_ = nullptr;
  bool open_ = false;
  bool dragging_ = false;
};

SettingsOverlay& settings_overlay();

}  // namespace jlp
