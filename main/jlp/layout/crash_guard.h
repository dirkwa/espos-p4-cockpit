// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>
#include <cstdint>

#include "lvgl.h"

namespace jlp {

// Keeps a layout that crashes the panel from locking it in a boot loop.
//
// A stored layout is applied before anyone can reach the panel, so one that
// takes it down -- in the build, or on its first values from SignalK -- does
// so on every boot, and the image is fine, so no OTA rollback helps. After
// kCrashGuardStreak crashes in a row (espOS's crash streak), the stored
// layout is set aside: the panel boots its built-in default and
// fetches nothing from applicationData, says so on screen, in /hello and as
// a health warning, and stays that way across power cycles until a layout
// is pushed. The stored blob is left where it is, not deleted, so it costs
// no flash and nothing is lost; a firmware update tries it again, since the
// update may be the fix.
class CrashGuard {
 public:
  // Boot, UI task, after store_init() and before the stored layout is read.
  // True when the stored layout must not be applied this boot.
  bool check_at_boot();

  // A layout is set aside. Safe from any task.
  bool active() const { return crashes_.load() != 0; }
  // The streak that set it aside; 0 when none is. Safe from any task.
  uint8_t crashes() const { return crashes_.load(); }

  // Before a layout is built: whether it is one that could be at fault
  // (stored, fetched or pushed) rather than the built-in default. A crash
  // counts against a layout only when one was on screen or being built.
  // Returns the previous value, for the caller to restore when the apply
  // fails and the previous layout stays up. UI task.
  bool mark_layout_live(bool live);

  // A pushed layout applied and persisted: back to normal, and crashes from
  // here on count against the new layout only. False when the set-aside
  // flag could not be cleared, and the guard stays as it was. UI task.
  bool layout_pushed();

  // The on-screen notice, when a layout is set aside. UI task, after the
  // boot layout is up so the notice sits above it.
  void show_notice();
  // Re-color the notice from the active theme. UI task.
  void restyle();

 private:
  void hide_notice();

  std::atomic<uint8_t> crashes_{0};
  lv_obj_t* notice_ = nullptr;
  lv_obj_t* notice_title_ = nullptr;
  lv_obj_t* notice_body_ = nullptr;
};

inline constexpr uint32_t kCrashGuardStreak = 3;

CrashGuard& crash_guard();

}  // namespace jlp
