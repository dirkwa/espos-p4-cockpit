// SPDX-License-Identifier: Apache-2.0
#include "helm_widgets.h"

#include <math.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <strings.h>

#include "../fonts/jlp_fonts.h"
#include "../net/sk_put.h"
#include "../scale.h"
#include "../theme.h"
#include "../zone_registry.h"
#include "pen.h"

namespace jlp {

namespace {

using namespace draw;

// The autopilot paths of the Signal K v2 autopilot API. The server
// publishes the default pilot's values under these, `target` in radians.
constexpr const char* kApState = "steering.autopilot.state";
constexpr const char* kApMode = "steering.autopilot.mode";
constexpr const char* kApTarget = "steering.autopilot.target";
constexpr const char* kApEngaged = "steering.autopilot.engaged";
// The ids of the actions the pilot takes right now: ["tack","gybe"].
constexpr const char* kApActions = "steering.autopilot.availableActions";

// A mode or tack button arms on the first tap and acts on a second within
// this time, so a brushed button never takes the helm.
constexpr uint32_t kArmMs = 4000;
constexpr uint32_t kMsgMs = 4000;
// A turn still waiting after this is dropped, not applied late.
constexpr uint32_t kTurnMaxAgeMs = 2000;
// The server publishes only the default pilot under steering.autopilot.*,
// so the widget drives that one.
constexpr const char* kApi = "/signalk/v2/api/vessels/self/autopilots/_default";

bool night() { return theme::palette().mode == theme::Mode::Night; }
uint32_t fg_hex() {
  const ThemeColors t = current_theme();
  return t.fg_set && !night() ? t.fg : theme::palette().fg;
}
uint32_t accent_hex() {
  const ThemeColors t = current_theme();
  return t.accent_set && !night() ? t.accent : theme::palette().accent;
}

const char* heading_path(bool magnetic) {
  return magnetic ? "navigation.headingMagnetic" : "navigation.headingTrue";
}

bool is_magnetic(JsonObjectConst spec) {
  return strcmp(spec["heading_ref"] | "magnetic", "true") != 0;
}

bool contains(const char* s, const char* word) {
  const size_t n = strlen(word);
  for (; *s; s++) {
    if (strncasecmp(s, word, n) == 0) return true;
  }
  return false;
}

// Providers name their modes differently (pypilot "compass", "gps",
// "wind", "true wind"; others "auto", "route"); the buttons know three.
enum class Steer : uint8_t { None, Auto, Wind, Track, Other };

Steer steer_of(const char* mode) {
  if (!mode || !*mode) return Steer::None;
  if (contains(mode, "wind")) return Steer::Wind;
  if (contains(mode, "route") || contains(mode, "gps") ||
      contains(mode, "track") || contains(mode, "nav")) {
    return Steer::Track;
  }
  if (contains(mode, "compass") || contains(mode, "auto") ||
      contains(mode, "heading")) {
    return Steer::Auto;
  }
  return Steer::Other;
}

// Whether the pilot steers. `engaged` is the API's own word; a provider
// that sends only a state says it there ("enabled" on pypilot, "auto").
// `engaged` is an Int subject, which keeps its last value when the path is
// cleared, so a state that says otherwise wins, and a pilot that publishes
// neither state nor mode steers nothing.
bool steering(bool engaged_flag, const char* state, const char* mode) {
  const bool has_state = state && *state;
  if (has_state && (contains(state, "standby") ||
                    contains(state, "disabled") || contains(state, "off"))) {
    return false;
  }
  if (!has_state && !(mode && *mode)) return false;
  if (engaged_flag) return true;
  if (!has_state) return false;
  return contains(state, "enabled") || contains(state, "engaged") ||
         contains(state, "auto") || contains(state, "wind") ||
         contains(state, "route") || contains(state, "track");
}

bool offline(const char* state) {
  return state && (contains(state, "off-line") || contains(state, "offline"));
}

void fmt_heading(char* out, size_t n, float rad) {
  if (!has_reading(rad)) snprintf(out, n, "\xE2\x80\x94");
  else snprintf(out, n, "%03d\xC2\xB0", (int)lroundf(wrap360(rad * kDeg)) % 360);
}

// A wind angle as "38° stbd".
void fmt_side(char* out, size_t n, float rad) {
  if (!has_reading(rad)) {
    snprintf(out, n, "\xE2\x80\x94");
    return;
  }
  const float d = wrap180(rad * kDeg);
  snprintf(out, n, "%d\xC2\xB0 %s", (int)lroundf(fabsf(d)),
           d >= 0 ? "stbd" : "port");
}

void upper(char* out, size_t n, const char* s) {
  size_t i = 0;
  for (; s[i] && i + 1 < n; i++) out[i] = (char)toupper((unsigned char)s[i]);
  out[i] = 0;
}

void style_tile(lv_obj_t* root, JsonObjectConst spec, uint32_t bg, int w,
                int h) {
  lv_obj_set_pos(root, px(spec["x"] | 0), px(spec["y"] | 0));
  lv_obj_set_size(root, px(w), px(h));
  lv_obj_set_style_bg_color(root, lv_color_hex(bg), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(root, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_border_color(root, lv_color_hex(theme::palette().edge),
                                LV_PART_MAIN);
  lv_obj_set_style_border_width(root, px(1), LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(root, px(6), LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, 0, LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);
}

struct Bind {
  const char* path;
  SubjectKind kind;
  int slot;
};

// ---- autopilot -------------------------------------------------------------

enum PilotSlot {
  kPState, kPMode, kPTarget, kPEngaged, kPHdg, kPActions, kPilotSlots
};

enum class Act : uint8_t { Adjust, Standby, Auto, Wind, Track, Tack };

struct Pilot;

// What an observer gets: the widget and which of its values the subject is.
template <typename T>
struct Watch {
  T* w;
  int slot;
};

struct Btn {
  Pilot* p;
  Act act;
  int arg;  // Adjust: degrees, Tack: side; starboard positive
  const char* text;
  lv_obj_t* obj = nullptr;
  lv_obj_t* label = nullptr;
};

struct Pilot {
  lv_obj_t* root = nullptr;
  char caption[32] = "";
  char state[24] = "";
  char mode[24] = "";
  char actions[64] = "";  // the JSON text; empty when never published
  float target = kNoReading;
  float hdg = kNoReading;
  bool engaged_flag = false;
  bool magnetic = true;
  uint32_t bg = 0, fg = 0;
  bool fg_set = false;
  Btn btn[10];
  int nbtn = 0;
  Watch<Pilot> watch[kPilotSlots];
  int armed = -1;
  lv_timer_t* arm_timer = nullptr;
  lv_timer_t* msg_timer = nullptr;
  char msg[40] = "";
  float head_h = 30, read_h = 0;  // layout pixels
  float tack_h = 0;               // of read_h, while the tack buttons show
  bool tack_shown = false;
  // Answers arrive after the tap; a widget torn down in between is gone.
  std::shared_ptr<bool> alive = std::make_shared<bool>(true);

  bool engaged() const { return steering(engaged_flag, state, mode); }
  Steer steer() const { return steer_of(mode); }
  // A pilot that never published its actions is taken to tack in wind mode;
  // an empty list says it takes none now.
  bool can_tack() const {
    if (!engaged()) return false;
    if (actions[0]) return strstr(actions, "\"tack\"") != nullptr;
    return steer() == Steer::Wind;
  }
};

void pilot_refresh(Pilot* p);

void show_msg(Pilot* p, const char* text) {
  snprintf(p->msg, sizeof p->msg, "%s", text);
  if (p->msg_timer) lv_timer_delete(p->msg_timer);
  p->msg_timer = lv_timer_create(
      [](lv_timer_t* t) {
        auto* p = static_cast<Pilot*>(lv_timer_get_user_data(t));
        p->msg[0] = 0;
        p->msg_timer = nullptr;
        lv_timer_delete(t);
        lv_obj_invalidate(p->root);
      },
      kMsgMs, p);
  lv_obj_invalidate(p->root);
}

void disarm(Pilot* p) {
  p->armed = -1;
  if (p->arm_timer) {
    lv_timer_delete(p->arm_timer);
    p->arm_timer = nullptr;
  }
}

void send(Pilot* p, std::vector<ApiStep> steps, ApiOpts opts = {}) {
  std::weak_ptr<bool> alive = p->alive;
  api_request(std::move(steps),
              [alive, p](bool ok) {
                if (alive.expired()) return;
                if (!ok) show_msg(p, "No answer from the autopilot");
              },
              opts);
}

void send(Pilot* p, const char* method, const char* rel, const char* json,
          ApiOpts opts = {}) {
  send(p, {{method, std::string(kApi) + rel, json ? json : ""}}, opts);
}

// One request of two steps: the engage goes only after the mode change
// succeeded, to the same pilot, and Standby in between cancels it.
void set_mode(Pilot* p, const char* mode) {
  char json[48];
  snprintf(json, sizeof json, "{\"value\":\"%s\"}", mode);
  send(p, {{"PUT", std::string(kApi) + "/mode", json},
           {"POST", std::string(kApi) + "/engage", ""}});
}

void act(Pilot* p, int i) {
  Btn& b = p->btn[i];
  switch (b.act) {
    case Act::Standby:
      // Taking the helm back never waits for a second tap.
      disarm(p);
      send(p, "POST", "/disengage", nullptr, ApiOpts{true, 0});
      return;
    case Act::Adjust: {
      if (!p->engaged()) {
        show_msg(p, "Autopilot in standby");
        return;
      }
      char json[48];
      snprintf(json, sizeof json, "{\"value\":%d,\"units\":\"deg\"}", b.arg);
      send(p, "PUT", "/target/adjust", json, ApiOpts{false, kTurnMaxAgeMs});
      return;
    }
    case Act::Auto:
    case Act::Wind:
    case Act::Track:
    case Act::Tack:
      break;
  }
  const Steer st = p->steer();
  const bool current = p->engaged() &&
                       ((b.act == Act::Auto && st == Steer::Auto) ||
                        (b.act == Act::Wind && st == Steer::Wind) ||
                        (b.act == Act::Track && st == Steer::Track));
  if (current) return;
  if (p->armed != i) {
    disarm(p);
    p->armed = i;
    p->arm_timer = lv_timer_create(
        [](lv_timer_t* t) {
          auto* p = static_cast<Pilot*>(lv_timer_get_user_data(t));
          p->arm_timer = nullptr;
          p->armed = -1;
          lv_timer_delete(t);
          pilot_refresh(p);
        },
        kArmMs, p);
    // Without the timer the arm would never lapse.
    if (!p->arm_timer) p->armed = -1;
    pilot_refresh(p);
    return;
  }
  disarm(p);
  // Engaging after a refused mode change would steer the old mode.
  switch (b.act) {
    case Act::Auto:
      set_mode(p, "compass");
      break;
    case Act::Wind:
      set_mode(p, "wind");
      break;
    case Act::Track:
      send(p, "POST", "/courseCurrentPoint", nullptr);
      break;
    case Act::Tack:
      send(p, "POST", b.arg > 0 ? "/tack/starboard" : "/tack/port", nullptr,
           ApiOpts{false, kTurnMaxAgeMs});
      break;
    default:
      break;
  }
  pilot_refresh(p);
}

void style_btn(const Btn& b, uint32_t fill, uint32_t ink) {
  lv_obj_set_style_bg_color(b.obj, lv_color_hex(fill), LV_PART_MAIN);
  lv_obj_set_style_text_color(b.label, lv_color_hex(ink), LV_PART_MAIN);
}

// Button colours follow the subscription only: a tap shows nothing until
// the server says the pilot changed.
void pilot_refresh(Pilot* p) {
  const theme::Palette& P = theme::palette();
  const bool on = p->engaged();
  const Steer st = p->steer();
  p->tack_shown = p->tack_h > 0 && p->can_tack();
  // A hidden button must not stay armed for when it comes back.
  if (!p->tack_shown && p->armed >= 0 && p->btn[p->armed].act == Act::Tack) {
    disarm(p);
  }
  for (int i = 0; i < p->nbtn; i++) {
    Btn& b = p->btn[i];
    if (b.act == Act::Tack) lv_obj_set_hidden(b.obj, !p->tack_shown);
    lv_label_set_text(b.label, b.text);
    if (p->armed == i) {
      lv_label_set_text(b.label, "Confirm");
      style_btn(b, P.zone[1], P.on_accent);
      continue;
    }
    switch (b.act) {
      case Act::Adjust:
      case Act::Tack:
        style_btn(b, P.track, on ? fg_hex() : P.muted);
        break;
      case Act::Standby:
        style_btn(b, on ? P.track : P.edge, on ? fg_hex() : P.muted);
        break;
      case Act::Auto:
      case Act::Wind:
      case Act::Track: {
        const bool cur = on && ((b.act == Act::Auto && st == Steer::Auto) ||
                                (b.act == Act::Wind && st == Steer::Wind) ||
                                (b.act == Act::Track && st == Steer::Track));
        style_btn(b, cur ? accent_hex() : P.track, cur ? P.on_accent : fg_hex());
        break;
      }
    }
  }
  lv_obj_invalidate(p->root);
}

void paint_pilot(const Pen& pen, const Pilot& p, float w) {
  const theme::Palette& P = theme::palette();
  const bool on = p.engaged();
  const Steer st = p.steer();

  const float top = p.head_h;
  const float rh = p.read_h - (p.tack_shown ? p.tack_h : 0);
  // Beside the tack buttons a smaller second line keeps the heading in view.
  const bool tight = p.tack_shown && rh >= 46 && rh < 64;
  const bool two = rh >= 64 || tight;
  // The message takes the second reading line; without one it takes the
  // caption's place, or the buttons would cover it.
  const bool msg_in_head = p.msg[0] && !two;
  if (msg_in_head) {
    pen.text(12, 16, p.msg, &jlp_font_14, P.zone[2], Align::Left);
  } else if (p.caption[0]) {
    pen.text(12, 16, p.caption, &jlp_font_14, P.muted, Align::Left);
  }
  // The pilot's state, right of the caption.
  char chip[24];
  uint32_t chip_ink = P.muted;
  if (offline(p.state)) {
    snprintf(chip, sizeof chip, "OFF-LINE");
    chip_ink = P.zone[2];
  } else if (!p.state[0] && !p.mode[0]) {
    snprintf(chip, sizeof chip, "NO PILOT");
  } else if (!on) {
    snprintf(chip, sizeof chip, "STANDBY");
  } else {
    chip_ink = accent_hex();
    switch (st) {
      case Steer::Auto: snprintf(chip, sizeof chip, "AUTO"); break;
      case Steer::Wind: snprintf(chip, sizeof chip, "WIND"); break;
      case Steer::Track: snprintf(chip, sizeof chip, "TRACK"); break;
      default: upper(chip, sizeof chip, p.mode[0] ? p.mode : p.state); break;
    }
  }
  pen.text(w - 12, 16, chip, &jlp_font_16, chip_ink, Align::Right);

  if (rh >= 28) {
    char big[24], small[40];
    const uint32_t ink = p.fg_set ? p.fg : fg_hex();
    const bool wind = on && st == Steer::Wind;
    if (on && has_reading(p.target)) {
      if (wind) fmt_side(big, sizeof big, p.target);
      else fmt_heading(big, sizeof big, p.target);
    } else {
      fmt_heading(big, sizeof big, p.hdg);
    }
    const lv_font_t* f = rh >= 56 && !tight ? &jlp_font_36 : &jlp_font_28;
    if (rh < 40) f = &jlp_font_20;
    pen.text(w / 2, top + (two ? rh / 2 - 10 : rh / 2), big, f, ink);
    const float line2 = top + rh / 2 + (tight ? 15 : 22);
    if (two) {
      char hdg[16];
      fmt_heading(hdg, sizeof hdg, p.hdg);
      if (on) {
        snprintf(small, sizeof small, "%s \xC2\xB7 HDG %s",
                 wind ? "Wind angle" : "Course", hdg);
      } else {
        snprintf(small, sizeof small, "HDG %s", p.magnetic ? "M" : "T");
      }
      if (p.msg[0]) {
        pen.text(w / 2, line2, p.msg, &jlp_font_14, P.zone[2]);
      } else {
        pen.text(w / 2, line2, small, &jlp_font_14, P.muted);
      }
    }
  }
}

void pilot_draw(lv_event_t* e) {
  lv_obj_t* obj = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
  const auto* p = static_cast<const Pilot*>(lv_event_get_user_data(e));
  lv_area_t a;
  lv_obj_get_coords(obj, &a);
  const float k = scale::g_factor;
  const Pen pen{lv_event_get_layer(e), (float)a.x1, (float)a.y1, k};
  paint_pilot(pen, *p, lv_area_get_width(&a) / k);
}

int pilot_binds(JsonObjectConst spec, Bind* out) {
  int n = 0;
  out[n++] = {kApState, SubjectKind::String, kPState};
  out[n++] = {kApMode, SubjectKind::String, kPMode};
  out[n++] = {kApTarget, SubjectKind::Float, kPTarget};
  out[n++] = {kApEngaged, SubjectKind::Int, kPEngaged};
  out[n++] = {heading_path(is_magnetic(spec)), SubjectKind::Float, kPHdg};
  if (spec["tack"] | true) out[n++] = {kApActions, SubjectKind::String, kPActions};
  return n;
}

// ---- heading tape ----------------------------------------------------------

enum TapeSlot {
  kTHdg, kTCog, kTBtw, kTTwd, kTApTarget, kTApMode, kTApEngaged, kTApState,
  kTapeSlots
};

struct Tape {
  char caption[32] = "";
  float v[5];  // heading, COG, BTW, TWD, autopilot target; radians
  char ap_mode[24] = "";
  char ap_state[24] = "";
  bool ap_engaged = false;
  bool magnetic = true;
  bool show_cog = true, show_wpt = true, show_ap = true, show_twd = false;
  float span = 90.f;  // degrees across the tape
  uint32_t bg = 0, fg = 0;
  bool fg_set = false;
  char zone_path[48] = "";
  lv_obj_t* root = nullptr;
  Watch<Tape> watch[kTapeSlots];
};

void tape_markers(JsonObjectConst spec, bool* cog, bool* wpt, bool* ap,
                  bool* twd) {
  *cog = *wpt = *ap = true;
  *twd = false;
  JsonArrayConst m = spec["markers"];
  if (m.isNull()) return;
  *cog = *wpt = *ap = false;
  for (JsonVariantConst v : m) {
    const char* name = v | "";
    if (!strcmp(name, "cog")) *cog = true;
    if (!strcmp(name, "waypoint")) *wpt = true;
    if (!strcmp(name, "autopilot")) *ap = true;
    if (!strcmp(name, "wind")) *twd = true;
  }
}

int tape_binds(JsonObjectConst spec, Bind* out) {
  const bool mag = is_magnetic(spec);
  bool cog, wpt, ap, twd;
  tape_markers(spec, &cog, &wpt, &ap, &twd);
  int n = 0;
  out[n++] = {heading_path(mag), SubjectKind::Float, kTHdg};
  if (cog) {
    out[n++] = {mag ? "navigation.courseOverGroundMagnetic"
                    : "navigation.courseOverGroundTrue",
                SubjectKind::Float, kTCog};
  }
  if (wpt) {
    out[n++] = {mag ? "navigation.course.calcValues.bearingMagnetic"
                    : "navigation.course.calcValues.bearingTrue",
                SubjectKind::Float, kTBtw};
  }
  if (twd) {
    out[n++] = {mag ? "environment.wind.directionMagnetic"
                    : "environment.wind.directionTrue",
                SubjectKind::Float, kTTwd};
  }
  if (ap) {
    out[n++] = {kApTarget, SubjectKind::Float, kTApTarget};
    out[n++] = {kApMode, SubjectKind::String, kTApMode};
    out[n++] = {kApEngaged, SubjectKind::Int, kTApEngaged};
    out[n++] = {kApState, SubjectKind::String, kTApState};
  }
  return n;
}

const char* cardinal(int b) {
  switch (b) {
    case 0: return "N";
    case 45: return "NE";
    case 90: return "E";
    case 135: return "SE";
    case 180: return "S";
    case 225: return "SW";
    case 270: return "W";
    case 315: return "NW";
    default: return nullptr;
  }
}

// The autopilot's heading target, NAN when it steers to a wind angle or
// does not steer: a wind angle is no point on a compass tape.
float ap_heading(const Tape& t) {
  if (!steering(t.ap_engaged, t.ap_state, t.ap_mode)) return NAN;
  // No mode yet may still be a wind angle.
  const Steer st = steer_of(t.ap_mode);
  if (st != Steer::Auto && st != Steer::Track) return NAN;
  return has_reading(t.v[4]) ? t.v[4] : NAN;
}

void paint_tape(const Pen& p, const Tape& t, float w, float h) {
  const theme::Palette& P = theme::palette();
  const bool s = h < 90.f;
  const float cx = w / 2;
  const bool ok = has_reading(t.v[0]);
  const float hdg = ok ? wrap360(t.v[0] * kDeg) : 0.f;
  const float head = s ? 0.f : std::min(46.f, h * 0.4f);
  const float y0 = head + 2, y1 = h - 4;
  const float pad = 10;
  const float ppd = (w - 2 * pad) / std::clamp(t.span, 20.f, 180.f);
  auto xat = [&](float deg) { return cx + wrap180(deg - hdg) * ppd; };

  // Ticks every 5°, and a label where there is room for one.
  const int lab_step = ppd * 10 >= 44 ? 10 : ppd * 30 >= 44 ? 30 : 90;
  const float half = t.span / 2 + 5;
  if (ok) {
    for (int k = (int)floorf((hdg - half) / 5.f); k * 5 <= hdg + half; k++) {
      const int b = ((k * 5) % 360 + 360) % 360;
      const float x = xat((float)b);
      if (x < pad - 2 || x > w - pad + 2) continue;
      const bool lab = b % lab_step == 0;
      const bool major = b % 10 == 0;
      const float len = lab ? 14 : major ? 9 : 5;
      p.line(x, y0, x, y0 + len, lab ? 2 : 1, lab ? fg_hex() : P.muted);
      if (!lab || x < pad + 10 || x > w - pad - 10) continue;
      // The lubber box covers the middle; no label under it.
      if (s && fabsf(x - cx) < 34) continue;
      char buf[8];
      const char* c = cardinal(b);
      if (!c) snprintf(buf, sizeof buf, "%d", b);
      const uint32_t ink = b == 0 && !night() ? P.zone[3]
                           : c                ? fg_hex()
                                              : P.muted;
      p.text(x, y0 + 26, c ? c : buf, c ? &jlp_font_16 : &jlp_font_14, ink);
    }
  }

  // Markers along the foot of the tape. One beyond the edge sits on the
  // edge, so the way to turn still shows.
  const float my = std::min(y1 - 8, y0 + 46);
  auto at_edge = [&](float rad, float* x) {
    if (!ok || std::isnan(rad) || !has_reading(rad)) return false;
    const float lo = pad + 6;
    *x = std::clamp(xat(rad * kDeg), lo, std::max(lo, w - pad - 6));
    return true;
  };
  float x;
  if (t.show_twd && at_edge(t.v[3], &x)) {
    p.tri(x, my - 8, x - 6, my + 4, x + 6, my + 4, P.muted);
  }
  if (t.show_wpt && at_edge(t.v[2], &x)) p.disc(x, my, s ? 4 : 6, P.zone[0]);
  if (t.show_cog && at_edge(t.v[1], &x)) {
    const float k = s ? 4.5f : 6.5f;
    const uint32_t c = fg_hex();
    p.line(x, my - k, x + k, my, 2, c, true);
    p.line(x + k, my, x, my + k, 2, c, true);
    p.line(x, my + k, x - k, my, 2, c, true);
    p.line(x - k, my, x, my - k, 2, c, true);
  }
  const float ap = t.show_ap ? ap_heading(t) : NAN;
  if (!std::isnan(ap) && at_edge(ap, &x)) {
    // A heading bug: a notched block on the tape's foot.
    const uint32_t c = accent_hex();
    const float bw = s ? 7 : 9, bt = my + (s ? 6 : 8), bb = my - (s ? 4 : 6);
    p.line(x - bw, bt, x - bw, bb, 3, c);
    p.line(x + bw, bt, x + bw, bb, 3, c);
    p.line(x - bw, bt, x + bw, bt, 3, c);
    p.line(x - bw, bb, x - 3, bb, 3, c);
    p.line(x + 3, bb, x + bw, bb, 3, c);
  }

  const uint32_t acc = accent_hex();
  p.tri(cx - 7, y0, cx + 7, y0, cx, y0 + 10, acc);
  p.line(cx, y0, cx, y1, 2, acc);

  char buf[24];
  fmt_heading(buf, sizeof buf, ok ? t.v[0] : kNoReading);
  uint32_t ink = t.fg_set ? t.fg : fg_hex();
  if (ok && t.zone_path[0]) {
    const Zone* z = zones().match(t.zone_path, t.v[0]);
    if (z) ink = color_for_state(z->state);
  }
  if (s) {
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_color = lv_color_hex(t.bg);
    d.border_color = lv_color_hex(acc);
    d.border_width = px(2);
    d.radius = px(4);
    const float bh = 26, bw = 64, by = std::min(y0 + 30, h - bh / 2 - 3);
    lv_area_t a = {(int32_t)lroundf(p.X(cx - bw / 2)),
                   (int32_t)lroundf(p.Y(by - bh / 2)),
                   (int32_t)lroundf(p.X(cx + bw / 2)),
                   (int32_t)lroundf(p.Y(by + bh / 2))};
    lv_draw_rect(p.layer, &d, &a);
    p.text(cx, by, buf, &jlp_font_20, ink);
    return;
  }
  p.text(cx, head / 2, buf, head >= 40 ? &jlp_font_36 : &jlp_font_28, ink);
  if (t.caption[0] && w >= 200) {
    p.text(12, 14, t.caption, &jlp_font_14, P.muted, Align::Left);
  }
  // Side readouts where the tile is wide enough to keep them clear of
  // the heading.
  if (w < 300) return;
  char v[16];
  if (t.show_cog && has_reading(t.v[1])) {
    fmt_heading(v, sizeof v, t.v[1]);
    snprintf(buf, sizeof buf, "COG %s", v);
    p.text(12, head - 12, buf, &jlp_font_16, fg_hex(), Align::Left);
  }
  if (!std::isnan(ap)) {
    fmt_heading(v, sizeof v, ap);
    snprintf(buf, sizeof buf, "AP %s", v);
    p.text(w - 12, head - 12, buf, &jlp_font_16, acc, Align::Right);
  } else if (t.show_wpt && has_reading(t.v[2])) {
    fmt_heading(v, sizeof v, t.v[2]);
    snprintf(buf, sizeof buf, "BTW %s", v);
    p.text(w - 12, head - 12, buf, &jlp_font_16, P.zone[0], Align::Right);
  }
  if (!t.caption[0] || w < 200) {
    p.text(12, 14, t.magnetic ? "HDG M" : "HDG T", &jlp_font_14, P.muted,
           Align::Left);
  }
}

void tape_draw(lv_event_t* e) {
  lv_obj_t* obj = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
  const auto* t = static_cast<const Tape*>(lv_event_get_user_data(e));
  lv_area_t a;
  lv_obj_get_coords(obj, &a);
  const float k = scale::g_factor;
  const Pen p{lv_event_get_layer(e), (float)a.x1, (float)a.y1, k};
  paint_tape(p, *t, lv_area_get_width(&a) / k, lv_area_get_height(&a) / k);
}

// ---- shared ----------------------------------------------------------------

enum class Kind : uint8_t { Pilot, Tape };

bool kind_of(const char* type, Kind* k) {
  if (!type) return false;
  if (!strcmp(type, "autopilot")) { *k = Kind::Pilot; return true; }
  if (!strcmp(type, "heading_tape")) { *k = Kind::Tape; return true; }
  return false;
}

constexpr int kMaxBinds = 8;

int binds_of(Kind k, JsonObjectConst spec, Bind* out) {
  return k == Kind::Pilot ? pilot_binds(spec, out) : tape_binds(spec, out);
}

// Subjects first, so a kind conflict fails before anything is built.
bool subscribe_all(BuildCtx& ctx, const Bind* b, int n, lv_subject_t** subs,
                   std::string* err) {
  for (int i = 0; i < n; i++) {
    subs[i] = ctx.reg.get_or_create(b[i].path, b[i].kind);
    if (!subs[i]) {
      *err = std::string("kind conflict on ") + b[i].path;
      return false;
    }
    ctx.live_paths.insert(b[i].path);
  }
  return true;
}

// A cleared path reaches the panel as the text "null"; it means no value.
void copy_string(char* out, size_t n, lv_subject_t* s) {
  const char* v = lv_subject_get_string(s);
  if (!v || !strcmp(v, "null")) v = "";
  snprintf(out, n, "%s", v);
}

// Null when LVGL is out of memory; the caller drops the whole tile.
lv_obj_t* make_btn(lv_obj_t* root, Btn* b, float x, float y, float w, float h) {
  lv_obj_t* o = lv_obj_create(root);
  if (!o) return nullptr;
  lv_obj_remove_style_all(o);
  lv_obj_set_pos(o, px((int32_t)lroundf(x)), px((int32_t)lroundf(y)));
  lv_obj_set_size(o, px((int32_t)lroundf(w)), px((int32_t)lroundf(h)));
  lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_radius(o, px(6), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(o, LV_OPA_70, LV_STATE_PRESSED);
  lv_obj_set_scrollable(o, false);
  lv_obj_set_clickable(o, true);
  mark_touch_control(o);
  b->obj = o;
  b->label = lv_label_create(o);
  if (!b->label) return nullptr;
  if (w < 70 && b->act == Act::Standby) b->text = "STBY";
  lv_obj_set_style_text_font(b->label, font(w < 90 ? 16 : 20), LV_PART_MAIN);
  lv_label_set_text(b->label, b->text);
  lv_obj_center(b->label);
  lv_obj_add_event_cb(
      o,
      [](lv_event_t* e) {
        auto* b = static_cast<Btn*>(lv_event_get_user_data(e));
        act(b->p, (int)(b - b->p->btn));
      },
      LV_EVENT_CLICKED, b);
  return o;
}

void pilot_value(lv_observer_t* obs, lv_subject_t* s) {
  auto* wt = static_cast<Watch<Pilot>*>(lv_observer_get_user_data(obs));
  Pilot* p = wt->w;
  switch (wt->slot) {
    case kPState: copy_string(p->state, sizeof p->state, s); break;
    case kPMode: copy_string(p->mode, sizeof p->mode, s); break;
    case kPTarget:
    case kPHdg:
      // Headings come several times a second; the buttons do not change.
      (wt->slot == kPHdg ? p->hdg : p->target) = lv_subject_get_float(s);
      lv_obj_invalidate(p->root);
      return;
    case kPEngaged: p->engaged_flag = lv_subject_get_int(s) != 0; break;
    case kPActions: copy_string(p->actions, sizeof p->actions, s); break;
  }
  pilot_refresh(p);
}

lv_obj_t* build_pilot(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  Bind b[kMaxBinds];
  const int n = pilot_binds(spec, b);
  lv_subject_t* subs[kMaxBinds] = {};
  if (!subscribe_all(ctx, b, n, subs, err)) return nullptr;

  lv_obj_t* root = lv_obj_create(ctx.parent);
  if (!root) {
    *err = "autopilot: out of memory";
    return nullptr;
  }
  auto* p = new Pilot{};
  p->root = root;
  snprintf(p->caption, sizeof p->caption, "%s", spec["label"] | "Autopilot");
  p->magnetic = is_magnetic(spec);
  const TileColors c = parse_tile_colors(spec);
  p->bg = c.bg;
  p->fg = c.fg;
  p->fg_set = c.fg_explicit;
  // Two rows of 44 px buttons and the header need this much.
  const int w = std::max(spec["w"] | 320, 200);
  const int h = std::max(spec["h"] | 260, 140);
  style_tile(root, spec, p->bg, w, h);

  static const Btn adjust[] = {{nullptr, Act::Adjust, -10, "-10"},
                               {nullptr, Act::Adjust, -1, "-1"},
                               {nullptr, Act::Adjust, 1, "+1"},
                               {nullptr, Act::Adjust, 10, "+10"}};
  for (const Btn& a : adjust) p->btn[p->nbtn++] = a;
  p->btn[p->nbtn++] = {nullptr, Act::Standby, 0, "Standby"};
  bool want_auto = true, want_wind = true, want_track = true;
  JsonArrayConst modes = spec["modes"];
  if (!modes.isNull()) {
    want_auto = want_wind = want_track = false;
    for (JsonVariantConst m : modes) {
      const char* name = m | "";
      want_auto |= !strcmp(name, "auto");
      want_wind |= !strcmp(name, "wind");
      want_track |= !strcmp(name, "track");
    }
  }
  if (want_auto) p->btn[p->nbtn++] = {nullptr, Act::Auto, 0, "Auto"};
  if (want_wind) p->btn[p->nbtn++] = {nullptr, Act::Wind, 0, "Wind"};
  if (want_track) p->btn[p->nbtn++] = {nullptr, Act::Track, 0, "Track"};
  const int nm = p->nbtn - 4;

  // 44 px is the smallest target a wet thumb hits.
  const float gap = 6, pad = 8;
  const float bh = h >= 260 ? 52.f : 44.f;
  const float rows_top = h - pad - 2 * bh - gap;
  p->head_h = 30;
  p->read_h = std::max(0.f, rows_top - gap - p->head_h);
  const float row_w = w - 2 * pad;
  const float aw = (row_w - 3 * gap) / 4;
  // The tack buttons take the foot of the reading while the pilot can tack;
  // a tile too low to keep the reading above them goes without.
  const float tw = (row_w - gap) / 2;
  if ((spec["tack"] | true) && p->read_h - bh - gap >= 28) {
    p->tack_h = bh + gap;
    p->btn[p->nbtn++] = {nullptr, Act::Tack, -1, "Tack port"};
    p->btn[p->nbtn++] = {nullptr, Act::Tack, 1, "Tack stbd"};
  }
  for (int i = 0; i < p->nbtn; i++) p->btn[i].p = p;
  bool built = true;
  for (int i = 0; i < 4; i++) {
    built &= make_btn(root, &p->btn[i], pad + i * (aw + gap), rows_top, aw,
                      bh) != nullptr;
  }
  const float mw = (row_w - (nm - 1) * gap) / nm;
  for (int i = 0; i < nm; i++) {
    built &= make_btn(root, &p->btn[4 + i], pad + i * (mw + gap),
                      rows_top + bh + gap, mw, bh) != nullptr;
  }
  for (int i = 4 + nm; i < p->nbtn; i++) {
    built &= make_btn(root, &p->btn[i], pad + (i - 4 - nm) * (tw + gap),
                      rows_top - gap - bh, tw, bh) != nullptr;
  }
  if (!built) {
    // No delete handler yet: the buttons go with the root, then the context.
    lv_obj_delete(root);
    delete p;
    *err = "autopilot: out of memory";
    return nullptr;
  }

  lv_obj_add_event_cb(root, pilot_draw, LV_EVENT_DRAW_MAIN_END, p);
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) {
        auto* p = static_cast<Pilot*>(lv_event_get_user_data(e));
        disarm(p);
        if (p->msg_timer) lv_timer_delete(p->msg_timer);
        delete p;
      },
      LV_EVENT_DELETE, p);

  for (int i = 0; i < n; i++) {
    p->watch[i] = {p, b[i].slot};
    lv_subject_add_observer_obj(subs[i], pilot_value, root, &p->watch[i]);
  }
  pilot_refresh(p);
  return root;
}

void tape_value(lv_observer_t* obs, lv_subject_t* s) {
  auto* wt = static_cast<Watch<Tape>*>(lv_observer_get_user_data(obs));
  Tape* t = wt->w;
  switch (wt->slot) {
    case kTApMode: copy_string(t->ap_mode, sizeof t->ap_mode, s); break;
    case kTApState: copy_string(t->ap_state, sizeof t->ap_state, s); break;
    case kTApEngaged: t->ap_engaged = lv_subject_get_int(s) != 0; break;
    default:
      if (wt->slot >= 0 && wt->slot < 5) t->v[wt->slot] = lv_subject_get_float(s);
      break;
  }
  lv_obj_invalidate(t->root);
}

lv_obj_t* build_tape(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  Bind b[kMaxBinds];
  const int n = tape_binds(spec, b);
  lv_subject_t* subs[kMaxBinds] = {};
  if (!subscribe_all(ctx, b, n, subs, err)) return nullptr;

  lv_obj_t* root = lv_obj_create(ctx.parent);
  if (!root) {
    *err = "heading_tape: out of memory";
    return nullptr;
  }
  auto* t = new Tape{};
  t->root = root;
  for (float& v : t->v) v = kNoReading;
  snprintf(t->caption, sizeof t->caption, "%s", spec["label"] | "");
  t->magnetic = is_magnetic(spec);
  tape_markers(spec, &t->show_cog, &t->show_wpt, &t->show_ap, &t->show_twd);
  t->span = std::clamp(spec["span"] | 90.f, 20.f, 180.f);
  const TileColors c = parse_tile_colors(spec);
  t->bg = c.bg;
  t->fg = c.fg;
  t->fg_set = c.fg_explicit;
  snprintf(t->zone_path, sizeof t->zone_path, "%s", heading_path(t->magnetic));
  style_tile(root, spec, t->bg, spec["w"] | 480, spec["h"] | 110);

  lv_obj_add_event_cb(root, tape_draw, LV_EVENT_DRAW_MAIN_END, t);
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) { delete static_cast<Tape*>(lv_event_get_user_data(e)); },
      LV_EVENT_DELETE, t);
  for (int i = 0; i < n; i++) {
    t->watch[i] = {t, b[i].slot};
    lv_subject_add_observer_obj(subs[i], tape_value, root, &t->watch[i]);
  }
  return root;
}

}  // namespace

lv_obj_t* build_helm_widget(BuildCtx& ctx, JsonObjectConst spec,
                            std::string* err) {
  const char* type = spec["type"] | "";
  Kind k;
  if (!kind_of(type, &k)) {
    *err = std::string("not a helm widget: ") + type;
    return nullptr;
  }
  return k == Kind::Pilot ? build_pilot(ctx, spec, err)
                          : build_tape(ctx, spec, err);
}

bool helm_widget_paths(const char* type, JsonObjectConst spec,
                       std::vector<std::pair<std::string, SubjectKind>>* out) {
  Kind k;
  if (!kind_of(type, &k)) return false;
  Bind b[kMaxBinds];
  const int n = binds_of(k, spec, b);
  for (int i = 0; i < n; i++) out->emplace_back(b[i].path, b[i].kind);
  return true;
}

}  // namespace jlp
