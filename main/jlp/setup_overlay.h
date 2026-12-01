// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <string>

#include "lvgl.h"

namespace jlp {

// Wi-Fi setup by QR code. Shows the code a phone camera offers to join for
// the espOS setup network (espos_wifi_portal_qr()), the network's name and
// the setup page's address, so nobody has to read espOS-xxxx off a label.
// Once joined, the phone's sign-in page opens the setup page by itself.
//
// It opens by itself while the panel has no network configured and the
// setup network is up, and from "Wi-Fi setup" in the settings menu, which
// holds the setup network up for as long as the card is open. It closes when
// the panel connects after it opened. Process-lifetime singleton on the UI task.
class SetupOverlay {
 public:
  void init();
  // From the settings menu: hold the setup network up while open.
  void open_manual();
  void close();
  bool is_open() const { return open_; }
  void restyle();

 private:
  void open(bool manual);
  void hide();   // close without counting as dismissed
  void poll();
  void refresh();

  lv_obj_t* root_ = nullptr;
  lv_obj_t* card_ = nullptr;
  lv_obj_t* title_ = nullptr;
  lv_obj_t* close_ = nullptr;
  lv_obj_t* close_lbl_ = nullptr;
  lv_obj_t* qr_box_ = nullptr;   // white quiet zone around the code
  lv_obj_t* qr_ = nullptr;
  lv_obj_t* steps_ = nullptr;
  lv_obj_t* status_ = nullptr;
  std::string payload_;          // what qr_ shows now
  bool open_ = false;
  bool manual_ = false;
  bool dismissed_ = false;       // closed by hand: no automatic reopening
  uint32_t connects_at_open_ = 0;  // wifi connect_count when the card opened
};

SetupOverlay& setup_overlay();

}  // namespace jlp
