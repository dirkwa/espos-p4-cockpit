// SPDX-License-Identifier: Apache-2.0
#include "setup_overlay.h"
#include "fonts/jlp_fonts.h"

#include <cstring>

#include "alert_overlay.h"
#include "cockpit_hal/ui.h"
#include "esp_log.h"
#include "espos_wifi.h"
#include "theme.h"

static const char* TAG = "jlp.setup";

namespace jlp {

namespace {

// Panels narrower than the card's full width get a smaller code and type.
constexpr int32_t kWideCardPx = 880;
// A card opened from the menu holds the setup network up; nobody walking
// away from it should leave that open for the rest of the day.
constexpr uint32_t kManualIdleMs = 10 * 60 * 1000;

lv_obj_t* plain(lv_obj_t* parent) {
  lv_obj_t* o = lv_obj_create(parent);
  lv_obj_set_style_border_width(o, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_width(o, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(o, 0, LV_PART_MAIN);
  lv_obj_set_style_pad_all(o, 0, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_scrollable(o, false);
  return o;
}

lv_obj_t* text(lv_obj_t* parent, const lv_font_t* font) {
  lv_obj_t* l = lv_label_create(parent);
  lv_obj_set_width(l, LV_PCT(100));
  lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_font(l, font, LV_PART_MAIN);
  return l;
}

}  // namespace

void SetupOverlay::init() {
  lv_obj_t* scr = lv_screen_active();
  root_ = plain(scr);
  lv_obj_set_size(root_, LV_HOR_RES, LV_VER_RES);
  lv_obj_align(root_, LV_ALIGN_TOP_LEFT, 0, 0);
  lv_obj_set_style_radius(root_, 0, LV_PART_MAIN);
  lv_obj_set_style_bg_color(root_, lv_color_hex(0x000000), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(root_, LV_OPA_60, LV_PART_MAIN);
  // Eat taps: nothing underneath should fire while the card is up.
  lv_obj_set_clickable(root_, true);

  card_ = plain(root_);
  const bool narrow = LV_HOR_RES < kWideCardPx + 16;
  const int32_t qr_px = narrow ? 200 : 300;
  const int32_t quiet_px = narrow ? 12 : 16;   // the white margin scanners need
  lv_obj_set_size(card_, narrow ? LV_HOR_RES - 16 : kWideCardPx, LV_SIZE_CONTENT);
  lv_obj_center(card_);
  lv_obj_set_style_bg_opa(card_, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_radius(card_, 14, LV_PART_MAIN);
  lv_obj_set_style_border_width(card_, 1, LV_PART_MAIN);
  lv_obj_set_style_pad_all(card_, narrow ? 16 : 24, LV_PART_MAIN);
  lv_obj_set_style_pad_row(card_, 16, LV_PART_MAIN);
  lv_obj_set_flex_flow(card_, LV_FLEX_FLOW_COLUMN);

  lv_obj_t* head = plain(card_);
  lv_obj_set_size(head, LV_PCT(100), LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(head, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(head, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                        LV_FLEX_ALIGN_CENTER);
  title_ = lv_label_create(head);
  lv_obj_set_style_text_font(title_, &jlp_font_28, LV_PART_MAIN);
  lv_label_set_text(title_, "Wi-Fi setup");
  close_ = lv_button_create(head);
  lv_obj_set_size(close_, 64, 64);
  lv_obj_set_style_radius(close_, 10, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(close_, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_width(close_, 0, LV_PART_MAIN);
  lv_obj_set_style_border_width(close_, 0, LV_PART_MAIN);
  close_lbl_ = lv_label_create(close_);
  lv_obj_set_style_text_font(close_lbl_, &jlp_font_20, LV_PART_MAIN);
  lv_label_set_text(close_lbl_, LV_SYMBOL_CLOSE);
  lv_obj_center(close_lbl_);
  lv_obj_add_event_cb(
      close_, [](lv_event_t*) { setup_overlay().close(); }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t* body = plain(card_);
  lv_obj_set_size(body, LV_PCT(100), LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(body, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(body, narrow ? 16 : 28, LV_PART_MAIN);

  // Dark modules on white in every theme: a scanner needs the contrast,
  // and a red night code is one most phones will not read.
  qr_box_ = plain(body);
  lv_obj_set_size(qr_box_, qr_px + 2 * quiet_px, qr_px + 2 * quiet_px);
  lv_obj_set_style_bg_color(qr_box_, lv_color_hex(0xffffff), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(qr_box_, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_radius(qr_box_, 8, LV_PART_MAIN);
  qr_ = lv_qrcode_create(qr_box_);
  lv_qrcode_set_size(qr_, qr_px);
  lv_qrcode_set_dark_color(qr_, lv_color_hex(0x000000));
  lv_qrcode_set_light_color(qr_, lv_color_hex(0xffffff));
  lv_obj_center(qr_);

  lv_obj_t* col = plain(body);
  lv_obj_set_flex_grow(col, 1);
  lv_obj_set_height(col, LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(col, 14, LV_PART_MAIN);
  steps_ = text(col, narrow ? &jlp_font_16 : &jlp_font_20);
  status_ = text(col, &jlp_font_16);

  lv_obj_set_hidden(root_, true);
  cockpit_hal::ui::every(1000, [] { setup_overlay().poll(); });
  restyle();
}

void SetupOverlay::restyle() {
  if (!root_) return;
  const theme::Palette& p = theme::palette();
  lv_obj_set_style_bg_color(card_, lv_color_hex(p.tile), LV_PART_MAIN);
  lv_obj_set_style_border_color(card_, lv_color_hex(p.edge), LV_PART_MAIN);
  lv_obj_set_style_text_color(title_, lv_color_hex(p.fg), LV_PART_MAIN);
  lv_obj_set_style_text_color(steps_, lv_color_hex(p.fg), LV_PART_MAIN);
  lv_obj_set_style_text_color(status_, lv_color_hex(p.muted), LV_PART_MAIN);
  lv_obj_set_style_bg_color(close_, lv_color_hex(p.tab), LV_PART_MAIN);
  lv_obj_set_style_text_color(close_lbl_, lv_color_hex(p.tab_fg), LV_PART_MAIN);
}

void SetupOverlay::open_manual() { open(true); }

void SetupOverlay::open(bool manual) {
  if (!root_) return;
  // An alarm owns the screen until it is acknowledged.
  if (alert_overlay().is_visible()) return;
  if (manual && !manual_) {
    // Returns at once; the setup network comes up when the connection
    // attempt in progress ends (espos/docs/wifi.md).
    if (espos_wifi_portal_open(true) != ESP_OK) {
      ESP_LOGW(TAG, "setup network could not be requested");
    }
    manual_ = true;
  }
  if (open_) return;
  open_ = true;
  espos_wifi_status_t w;
  connects_at_open_ = espos_wifi_get_status(&w) == ESP_OK ? w.sm.connect_count : 0;
  refresh();
  lv_obj_set_hidden(root_, false);
  lv_obj_move_foreground(root_);
  ESP_LOGI(TAG, "opened (%s)", manual ? "menu" : "no network configured");
}

void SetupOverlay::close() {
  hide();
  dismissed_ = true;
}

void SetupOverlay::hide() {
  if (!root_ || !open_) return;
  lv_obj_set_hidden(root_, true);
  open_ = false;
  if (manual_) {
    manual_ = false;
    // The policy decides again: down once connected, up while unconfigured.
    espos_wifi_portal_auto();
  }
}

void SetupOverlay::poll() {
  espos_wifi_status_t w;
  if (espos_wifi_get_status(&w) != ESP_OK) return;
  if (w.sm.state == ESPOS_WIFI_ST_CONNECTED) {
    // Done once the panel connects after the card opened. Opened from the
    // menu on a connected panel, it stays: changing networks is what it is
    // for there.
    if (w.sm.connect_count != connects_at_open_) {
      if (open_) {
        ESP_LOGI(TAG, "connected to '%s'; closing", w.sm.link.ssid);
        close();
      }
      dismissed_ = false;   // if every network is erased later, ask again
      return;
    }
    // A card opened from the menu still follows the setup network and the
    // idle timeout below.
    if (!open_) return;
  }
  if (!open_ && !dismissed_ && w.sm.state == ESPOS_WIFI_ST_UNCONFIGURED && w.sm.portal_active) {
    open(false);
    return;
  }
  if (!open_) return;
  if (!manual_ && !w.sm.portal_active) {
    // The setup network went away (turned off, or another link has the
    // network): nothing to scan, and the card must not sit over the helm.
    // Not dismissed, so it returns with the network.
    hide();
    return;
  }
  refresh();
  // Idle on the panel is not idle on the phone: someone may be typing a
  // password there.
  if (manual_ && w.sm.portal_clients == 0 && lv_display_get_inactive_time(nullptr) > kManualIdleMs) {
    close();
  }
}

void SetupOverlay::refresh() {
  espos_wifi_status_t w;
  const bool have = espos_wifi_get_status(&w) == ESP_OK;
  const bool up = have && w.sm.portal_active;

  char qr[ESPOS_WIFI_QR_MAX];
  if (up && espos_wifi_portal_qr(qr, sizeof(qr)) == ESP_OK) {
    if (payload_ != qr) {
      payload_ = qr;
      if (lv_qrcode_update(qr_, qr, (uint32_t)strlen(qr)) != LV_RESULT_OK) {
        ESP_LOGW(TAG, "QR code did not fit");
      }
    }
    lv_obj_set_hidden(qr_box_, false);
    const char* ip = w.portal_ip[0] ? w.portal_ip : "192.168.4.1";
    lv_label_set_text_fmt(steps_,
                          "1.  Scan the code with a phone camera to join\n"
                          "     %s\n"
                          "2.  The setup page opens by itself. If it does not,\n"
                          "     open  http://%s\n"
                          "3.  Pick the boat's network and save.",
                          w.portal_ssid, ip);
    if (w.sm.portal_clients > 0) {
      lv_label_set_text_fmt(status_, "%d device(s) joined the setup network.",
                            w.sm.portal_clients);
    } else {
      lv_label_set_text(status_, "The panel connects as soon as the network is saved.");
    }
  } else {
    // Not up yet (a requested one waits for the attempt in progress), or
    // turned off in the settings: a code for a network that is not there
    // would only fail on the phone.
    lv_obj_set_hidden(qr_box_, true);
    lv_label_set_text(steps_, "Starting the setup network...");
    lv_label_set_text(status_,
                      manual_ ? "If it does not appear, the setup network is turned off "
                                "(wifi.portal_enabled)."
                              : "");
  }
}

SetupOverlay& setup_overlay() {
  static SetupOverlay s;
  return s;
}

}  // namespace jlp
