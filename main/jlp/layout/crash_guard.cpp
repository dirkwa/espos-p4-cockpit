// SPDX-License-Identifier: Apache-2.0
#include "crash_guard.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "espos_health.h"
#include "sdkconfig.h"

#include "../fonts/jlp_fonts.h"
#include "../theme.h"
#include "store.h"

static const char* TAG = "jlp.guard";

namespace jlp {

namespace {

constexpr const char* kAsideKey = "aside";        // u8: the streak that set it aside
constexpr const char* kAsideFwKey = "aside_fw";   // the firmware that crashed on it
constexpr const char* kHealthKey = "layoutSetAside";

// What one boot tells the next, in memory that survives a crash but not a
// power-on -- the same lifetime as espOS's crash streak it is read beside.
struct Carry {
  uint32_t magic;
  uint32_t live;   // a stored, fetched or pushed layout was up or being built
  uint32_t base;   // the streak when a layout was last pushed
};
constexpr uint32_t kCarryMagic = 0x6c677264;  // "lgrd"

#if CONFIG_SOC_RTC_FAST_MEM_SUPPORTED || CONFIG_SOC_RTC_SLOW_MEM_SUPPORTED
RTC_NOINIT_ATTR Carry s_carry;
#else
__NOINIT_ATTR Carry s_carry;
#endif

}  // namespace

bool CrashGuard::check_at_boot() {
  const bool carried = s_carry.magic == kCarryMagic;
  const bool was_live = carried && s_carry.live;
  uint32_t base = carried ? s_carry.base : 0;
  const uint32_t streak = espos_health_crash_streak();
  // The streak grows by one per crashing boot and otherwise starts over, so
  // a streak at or below the base means it started over since the push.
  uint32_t counted = streak;
  if (streak > base) {
    counted = streak - base;
  } else {
    base = 0;
  }
  if (!was_live && streak > 0) {
    // The last crash came with no stored or fetched layout up, so it was
    // not the layout's: only the crashes after it count.
    base = streak;
    counted = 0;
  }
  s_carry = {kCarryMagic, 0, base};

  uint8_t aside = store_u8_get(kAsideKey, 0);
  const char* fw_now = esp_app_get_description()->version;
  if (aside) {
    char fw[32];
    // An unreadable version is not an update: retrying on it would undo
    // the guard on every boot.
    if (store_str_get(kAsideFwKey, fw, sizeof(fw)) && fw[0] && strcmp(fw, fw_now) != 0) {
      // The update may be the fix. If it is not, the streak sets the
      // layout aside again after the same number of crashes.
      ESP_LOGW(TAG, "layout was set aside on firmware %s, this is %s: trying it again", fw, fw_now);
      store_u8_set(kAsideKey, 0);
      aside = 0;
    }
  }
  if (!aside && counted >= kCrashGuardStreak) {
    if (was_live) {
      aside = (uint8_t)std::min<uint32_t>(counted, 255);
      if (!store_str_set(kAsideFwKey, fw_now)) {
        // A version left from an earlier set-aside would read as an update
        // on this same firmware and retry the layout at once.
        if (!store_erase(kAsideFwKey)) {
          ESP_LOGE(TAG, "could not replace or erase the stored firmware version");
        }
        ESP_LOGW(TAG, "could not store the firmware version; no retry after an update");
      }
      if (!store_u8_set(kAsideKey, aside)) {
        // Still skipped this boot; the next crash-free boot would retry it,
        // and the streak brings it back here.
        ESP_LOGE(TAG, "could not persist the set-aside flag");
      }
      ESP_LOGW(TAG, "%u crashes in a row: setting the stored layout aside",
               (unsigned)counted);
    } else {
      // The default was on screen, or nothing yet: the layout is not the
      // suspect, and setting it aside would only hide it.
      ESP_LOGW(TAG, "%u crashes in a row, none with a stored layout up",
               (unsigned)counted);
    }
  }
  crashes_.store(aside);
  if (aside) {
    char msg[ESPOS_HEALTH_MSG_MAX];
    snprintf(msg, sizeof(msg),
             "stored layout set aside after %u crashes in a row; push a layout to restore",
             (unsigned)aside);
    espos_health_report(kHealthKey, ESPOS_HEALTH_WARN, msg);
  }
  return aside != 0;
}

bool CrashGuard::mark_layout_live(bool live) {
  const bool prev = s_carry.live != 0;
  s_carry.live = live ? 1 : 0;
  return prev;
}

bool CrashGuard::layout_pushed() {
  // The crashes so far were someone else's layout's.
  s_carry.base = espos_health_crash_streak();
  if (!active()) return true;
  if (!store_u8_set(kAsideKey, 0)) {
    // The next boot would still skip the new layout, so the guard stays.
    ESP_LOGE(TAG, "pushed layout stored, but the set-aside flag could not be cleared");
    return false;
  }
  crashes_.store(0);
  espos_health_report(kHealthKey, ESPOS_HEALTH_NORMAL, "");
  hide_notice();
  ESP_LOGI(TAG, "pushed layout applied; the guard is clear");
  return true;
}

void CrashGuard::show_notice() {
  if (!active() || notice_) return;
  notice_ = lv_obj_create(lv_screen_active());
  lv_obj_set_size(notice_, LV_PCT(70), LV_SIZE_CONTENT);
  lv_obj_align(notice_, LV_ALIGN_BOTTOM_MID, 0, -24);
  lv_obj_set_style_radius(notice_, 14, LV_PART_MAIN);
  lv_obj_set_style_outline_width(notice_, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(notice_, 0, LV_PART_MAIN);
  lv_obj_set_style_border_width(notice_, 2, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(notice_, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_pad_all(notice_, 20, LV_PART_MAIN);
  lv_obj_set_style_pad_row(notice_, 8, LV_PART_MAIN);
  lv_obj_set_flex_flow(notice_, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scrollable(notice_, false);
  lv_obj_set_clickable(notice_, true);

  notice_title_ = lv_label_create(notice_);
  lv_obj_set_style_text_font(notice_title_, &jlp_font_20, LV_PART_MAIN);
  lv_label_set_text(notice_title_, LV_SYMBOL_WARNING "  Stored layout set aside");

  notice_body_ = lv_label_create(notice_);
  lv_obj_set_width(notice_body_, LV_PCT(100));
  lv_label_set_long_mode(notice_body_, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_font(notice_body_, &jlp_font_16, LV_PART_MAIN);
  lv_label_set_text_fmt(notice_body_,
                        "It crashed the panel %u times in a row. "
                        "The panel shows its default layout until a layout is "
                        "pushed from the designer. Tap to close.",
                        (unsigned)crashes());

  lv_obj_add_event_cb(
      notice_, [](lv_event_t*) { crash_guard().hide_notice(); }, LV_EVENT_CLICKED, nullptr);
  restyle();
  lv_obj_move_foreground(notice_);
}

void CrashGuard::restyle() {
  if (!notice_) return;
  const theme::Palette& p = theme::palette();
  lv_obj_set_style_border_color(notice_, lv_color_hex(p.zone[2]), LV_PART_MAIN);
  lv_obj_set_style_bg_color(notice_, lv_color_hex(p.tile), LV_PART_MAIN);
  lv_obj_set_style_text_color(notice_title_, lv_color_hex(p.fg), LV_PART_MAIN);
  lv_obj_set_style_text_color(notice_body_, lv_color_hex(p.muted), LV_PART_MAIN);
}

void CrashGuard::hide_notice() {
  if (!notice_) return;
  // From the notice's own click handler: delete after the event returns.
  lv_obj_delete_async(notice_);
  notice_ = nullptr;
  notice_title_ = nullptr;
  notice_body_ = nullptr;
}

CrashGuard& crash_guard() {
  static CrashGuard g;
  return g;
}

}  // namespace jlp
