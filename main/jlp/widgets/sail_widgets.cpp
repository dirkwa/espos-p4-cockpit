// SPDX-License-Identifier: Apache-2.0
#include "sail_widgets.h"

#include <math.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../fonts/jlp_fonts.h"
#include "../scale.h"
#include "../subject_registry.h"
#include "../theme.h"
#include "../zone_registry.h"

namespace jlp {

namespace {

constexpr float kPi = 3.14159265f;
constexpr float kDeg = 180.f / kPi;
constexpr float kMsToKn = 1.943844f;
// The heel dial spreads ±40° of heel over ±60° of arc, so small angles read.
constexpr float kFull = 40.f, kSpan = 60.f;
// The heel mark shows the largest roll of the last minute, kept as twelve
// 5 s slices.
constexpr int kPeakSlices = 12;
constexpr uint32_t kPeakSliceMs = 5000;

enum class Kind : uint8_t { Wind, Compass, Heel, Performance, Rudder };

// Slots of Dial::v, per kind. Raw Signal K units (radians, m/s).
enum WindSlot { kAwa, kAws, kTwa, kTws, kTarget };
enum CompassSlot { kHdg, kCog, kBtw, kTwd };
enum HeelSlot { kRoll, kPitch };
enum PerfSlot { kStw, kPolar, kVmg };
enum RudderSlot { kRudder };
constexpr int kSlots = 5;

struct Dial {
  Kind kind;
  char caption[32];
  float v[kSlots];
  uint32_t bg;
  uint32_t fg;
  bool fg_set;
  // Speeds: knots unless `display` says otherwise.
  float speed_scale = kMsToKn;
  int decimals = 1;
  char unit[8] = "kn";
  bool close_range = false;  // wind: ±60° instead of the full circle
  bool true_wind = true;     // wind: hollow true wind marker
  bool magnetic = true;      // compass: heading_ref
  bool show_cog = true, show_wpt = true, show_twd = false;
  float limit = 25.f;        // heel: warn_heel; rudder: max angle
  // The path and slot of the main readout, for its zones; none for a
  // field of an object value, which carries no zones of its own.
  char zone_path[64] = "";
  int zone_slot = -1;
  // Heel: records the roll and redraws each slice, so a steady roll stays
  // in the minute's peak and an old peak still ages out.
  lv_timer_t* tick = nullptr;
  // Heel: the largest |roll| (signed) per 5 s slice of the last minute,
  // and which slice each one is, so the mark ages out a slice at a time.
  float roll_peak[kPeakSlices] = {};
  uint32_t roll_slice[kPeakSlices] = {};
};

uint32_t slice_now() { return lv_tick_get() / kPeakSliceMs + 1; }

// The largest roll of the last minute, signed; 0 for none.
float heel_peak(const Dial& d) {
  const uint32_t now = slice_now();
  float best = 0.f;
  for (int i = 0; i < kPeakSlices; i++) {
    if (d.roll_slice[i] == 0 || now - d.roll_slice[i] >= kPeakSlices) continue;
    if (fabsf(d.roll_peak[i]) > fabsf(best)) best = d.roll_peak[i];
  }
  return best;
}

bool night() { return theme::palette().mode == theme::Mode::Night; }

// The layout's theme.fg / theme.accent over the palette, as the other
// widgets read them; night ignores both.
uint32_t fg_hex() {
  const ThemeColors t = current_theme();
  return t.fg_set && !night() ? t.fg : theme::palette().fg;
}
uint32_t accent_hex() {
  const ThemeColors t = current_theme();
  return t.accent_set && !night() ? t.accent : theme::palette().accent;
}
// Port and starboard: red and green, which at night become two red shades.
uint32_t port_hex() {
  return night() ? theme::palette().zone[2] : theme::palette().zone[3];
}
uint32_t stbd_hex() { return theme::palette().zone[0]; }

// The main readout: the zone of its path wins over fg_color, as on the
// other widgets. Zones are in raw units, as the slots are.
uint32_t readout_ink(const Dial& d, uint32_t fallback) {
  if (d.zone_slot >= 0 && has_reading(d.v[d.zone_slot])) {
    const Zone* z = zones().match(d.zone_path, d.v[d.zone_slot]);
    if (z) return color_for_state(z->state);
  }
  return d.fg_set ? d.fg : fallback;
}

int32_t layout_size(const lv_font_t* f) {
  if (f == &jlp_font_36) return 36;
  if (f == &jlp_font_28) return 28;
  if (f == &jlp_font_20) return 20;
  if (f == &jlp_font_16) return 16;
  return 14;
}

bool small(float w, float h) { return std::min(w, h) < 130.f; }

const lv_font_t* big_font(float w, float h) {
  const float s = std::min(w, h);
  if (s < 100.f) return &jlp_font_20;
  if (s < 130.f) return &jlp_font_28;
  return &jlp_font_36;
}

// Signed degrees in (-180, 180].
float wrap180(float d) {
  d = fmodf(d, 360.f);
  if (d > 180.f) d -= 360.f;
  if (d <= -180.f) d += 360.f;
  return d;
}
float wrap360(float d) {
  d = fmodf(d, 360.f);
  return d < 0.f ? d + 360.f : d;
}

enum class Align : uint8_t { Left, Center, Right };

// Draws in widget-local pixels; angles are compass degrees (0 up,
// clockwise), which LVGL counts from 3 o'clock.
// Painters work in layout pixels; the pen draws them at the scale factor
// (1 on the panel), so the browser build gets sharp lines and text.
struct Pen {
  lv_layer_t* layer;
  float ox, oy;
  float k = 1.f;

  float X(float x) const { return ox + k * x; }
  float Y(float y) const { return oy + k * y; }
  int32_t W(int width) const { return px(width); }

  void point(float cx, float cy, float r, float deg, float* x, float* y) const {
    *x = cx + r * sinf(deg / kDeg);
    *y = cy - r * cosf(deg / kDeg);
  }

  void line(float x1, float y1, float x2, float y2, int width, uint32_t c,
            bool round = false) const {
    lv_draw_line_dsc_t d;
    lv_draw_line_dsc_init(&d);
    d.p1.x = X(x1);
    d.p1.y = Y(y1);
    d.p2.x = X(x2);
    d.p2.y = Y(y2);
    d.width = W(width);
    d.color = lv_color_hex(c);
    d.round_start = round;
    d.round_end = round;
    lv_draw_line(layer, &d);
  }

  void radial(float cx, float cy, float r0, float r1, float deg, int width,
              uint32_t c) const {
    float x0, y0, x1, y1;
    point(cx, cy, r0, deg, &x0, &y0);
    point(cx, cy, r1, deg, &x1, &y1);
    line(x0, y0, x1, y1, width, c);
  }

  // `r` is the middle of the stroke.
  void arc(float cx, float cy, float r, float a0, float a1, int width,
           uint32_t c, lv_opa_t opa = LV_OPA_COVER, bool round = false) const {
    if (a1 <= a0 || r <= width / 2.f) return;
    lv_draw_arc_dsc_t d;
    lv_draw_arc_dsc_init(&d);
    d.center.x = (int32_t)lroundf(X(cx));
    d.center.y = (int32_t)lroundf(Y(cy));
    d.radius = (uint16_t)lroundf(k * r + W(width) / 2.f);
    d.width = W(width);
    if (a1 - a0 >= 360.f) {
      d.start_angle = 0;
      d.end_angle = 360;
    } else {
      d.start_angle = wrap360(a0 - 90.f);
      d.end_angle = wrap360(a1 - 90.f);
    }
    d.color = lv_color_hex(c);
    d.opa = opa;
    d.rounded = round;
    lv_draw_arc(layer, &d);
  }

  void tri(float x0, float y0, float x1, float y1, float x2, float y2,
           uint32_t c) const {
    lv_draw_triangle_dsc_t d;
    lv_draw_triangle_dsc_init(&d);
    d.p[0].x = X(x0);
    d.p[0].y = Y(y0);
    d.p[1].x = X(x1);
    d.p[1].y = Y(y1);
    d.p[2].x = X(x2);
    d.p[2].y = Y(y2);
    d.color = lv_color_hex(c);
    lv_draw_triangle(layer, &d);
  }

  void disc(float cx, float cy, float r, uint32_t fill) const {
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.radius = LV_RADIUS_CIRCLE;
    d.bg_color = lv_color_hex(fill);
    const float sr = k * r;
    lv_area_t a = {(int32_t)lroundf(X(cx) - sr), (int32_t)lroundf(Y(cy) - sr),
                   (int32_t)lroundf(X(cx) + sr), (int32_t)lroundf(Y(cy) + sr)};
    lv_draw_rect(layer, &d, &a);
  }

  // A pointer on a ring: tip at radius `r`, pointing outward, `len` deep
  // and `half` degrees wide at its base. Hollow draws the outline only.
  void pointer(float cx, float cy, float r, float deg, float len, float half,
               uint32_t c, bool hollow = false) const {
    float x0, y0, x1, y1, x2, y2;
    point(cx, cy, r, deg, &x0, &y0);
    point(cx, cy, r - len, deg - half, &x1, &y1);
    point(cx, cy, r - len, deg + half, &x2, &y2);
    if (hollow) {
      line(x0, y0, x1, y1, 2, c, true);
      line(x1, y1, x2, y2, 2, c, true);
      line(x2, y2, x0, y0, 2, c, true);
    } else {
      tri(x0, y0, x1, y1, x2, y2, c);
    }
  }

  // `y` is the vertical middle of the text.
  // `f` names a compiled size; the pen draws that size at the factor.
  void text(float x, float y, const char* s, const lv_font_t* f, uint32_t c,
            Align al = Align::Center) const {
    f = font(layout_size(f));
    lv_point_t sz;
    lv_text_get_size(&sz, s, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    float left = X(x);
    if (al == Align::Center) left -= sz.x / 2.f;
    if (al == Align::Right) left -= sz.x;
    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    d.text = s;
    d.text_local = 1;  // `s` is a stack buffer; the draw task runs later
    d.font = f;
    d.color = lv_color_hex(c);
    lv_area_t a;
    a.x1 = (int32_t)lroundf(left);
    a.y1 = (int32_t)lroundf(Y(y) - sz.y / 2.f);
    a.x2 = a.x1 + sz.x;
    a.y2 = a.y1 + sz.y;
    lv_draw_label(layer, &d, &a);
  }
};

void caption(const Pen& p, const Dial& d, float w, float h) {
  if (d.caption[0] && !small(w, h)) {
    p.text(12, 18, d.caption, &jlp_font_14, theme::palette().muted, Align::Left);
  }
}

// "38°" or a dash; `deg` already in degrees.
void fmt_deg(char* out, size_t n, float deg, bool ok) {
  if (!ok) snprintf(out, n, "\xE2\x80\x94");
  else snprintf(out, n, "%d\xC2\xB0", (int)lroundf(deg) % 360);
}

void fmt_speed(char* out, size_t n, const Dial& d, float ms) {
  if (!has_reading(ms)) snprintf(out, n, "\xE2\x80\x94");
  else snprintf(out, n, "%.*f", d.decimals, ms * d.speed_scale);
}

// ---- wind ----

void paint_wind(const Pen& p, const Dial& d, float w, float h) {
  const theme::Palette& P = theme::palette();
  const bool s = small(w, h);
  const float cx = w / 2, cy = s ? h / 2 : h / 2 + 8;
  const float r = std::min(w, h - (s ? 0 : 16)) / 2 - (s ? 6 : 12);
  const int bw = s ? 6 : 10;
  const bool close = d.close_range;
  auto at = [close](float a) {
    return close ? std::clamp(a, -60.f, 60.f) * 2.5f : a;
  };

  p.arc(cx, cy, r, 0, 360, bw, P.track);
  p.arc(cx, cy, r, at(20), at(60), bw, stbd_hex());
  p.arc(cx, cy, r, at(-60), at(-20), bw, port_hex());
  if (!close) {
    p.arc(cx, cy, r, 100, 160, bw, stbd_hex(), LV_OPA_50);
    p.arc(cx, cy, r, -160, -100, bw, port_hex(), LV_OPA_50);
  }

  const float t0 = r - bw / 2.f - 2;
  const int step = close ? 5 : 10;
  const int lo = close ? -60 : 0, hi = close ? 60 : 350;
  for (int a = lo; a <= hi; a += step) {
    const bool major = close ? a % 10 == 0 : a % 30 == 0;
    if (s && !major) continue;
    p.radial(cx, cy, t0, t0 - (major ? (s ? 8 : 12) : 6), at((float)a),
             major ? 2 : 1, major ? fg_hex() : P.muted);
    const bool label = close ? (a != 0 && a % 20 == 0) : (major && a % 180 != 0);
    if (!s && label) {
      char buf[12];
      snprintf(buf, sizeof buf, "%d", close ? abs(a) : (a > 180 ? 360 - a : a));
      float x, y;
      p.point(cx, cy, t0 - 24, at((float)a), &x, &y);
      p.text(x, y, buf, &jlp_font_14, P.muted);
    }
  }

  // The boat, faint, under the numbers.
  const float L = r * 0.62f;
  const uint32_t hull = P.edge;
  auto bez = [](float t, float a, float b, float c, float e) {
    const float u = 1 - t;
    return u * u * u * a + 3 * u * u * t * b + 3 * u * t * t * c + t * t * t * e;
  };
  for (int side = -1; side <= 1; side += 2) {
    float px = cx, py = cy - L;
    for (int i = 1; i <= 10; i++) {
      const float t = i / 10.f;
      const float x = cx + side * bez(t, 0, L * .38f, L * .34f, L * .22f);
      const float y = cy + bez(t, -L, -L * .35f, L * .5f, L * .82f);
      p.line(px, py, x, y, 2, hull, true);
      px = x;
      py = y;
    }
  }
  p.line(cx - L * .22f, cy + L * .82f, cx + L * .22f, cy + L * .82f, 2, hull);

  const float tip = r - bw / 2.f - 3;
  const bool twa_ok = has_reading(d.v[kTwa]);
  const float twa = twa_ok ? wrap180(d.v[kTwa] * kDeg) : 0;
  if (twa_ok && has_reading(d.v[kTarget])) {
    // Target angle on the tack the boat is on.
    const float tgt = fabsf(d.v[kTarget] * kDeg) * (twa < 0 ? -1.f : 1.f);
    if (!close || fabsf(tgt) <= 60.f) {
      float x, y;
      p.point(cx, cy, r, at(tgt), &x, &y);
      p.disc(x, y, s ? 4 : 6, fg_hex());
      p.disc(x, y, s ? 2 : 3, P.zone[0]);
    }
  }
  if (d.true_wind && twa_ok) {
    p.pointer(cx, cy, tip, at(twa), s ? 12 : 20, s ? 7 : 6, fg_hex(), true);
  }
  const bool awa_ok = has_reading(d.v[kAwa]);
  const float awa = awa_ok ? wrap180(d.v[kAwa] * kDeg) : 0;
  if (awa_ok) p.pointer(cx, cy, tip, at(awa), s ? 16 : 30, s ? 9 : 7, accent_hex());

  char buf[24];
  fmt_speed(buf, sizeof buf, d, d.v[kAws]);
  const uint32_t ink = readout_ink(d, fg_hex());
  p.text(cx, cy - (s ? 2 : 6), buf, big_font(w, h), ink);
  if (s) {
    p.text(cx, cy + 20, d.unit, &jlp_font_14, P.muted);
  } else {
    char cap[24];
    snprintf(cap, sizeof cap, "%s AWS", d.unit);
    p.text(cx, cy + 26, cap, &jlp_font_14, P.muted);
    if (awa_ok) {
      snprintf(buf, sizeof buf, "%d\xC2\xB0 %s", (int)lroundf(fabsf(awa)),
               awa >= 0 ? "stbd" : "port");
      p.text(cx, cy + 46, buf, &jlp_font_16, awa >= 0 ? stbd_hex() : port_hex());
    }
    if (d.true_wind && has_reading(d.v[kTws])) {
      char tws[16];
      fmt_speed(tws, sizeof tws, d, d.v[kTws]);
      snprintf(buf, sizeof buf, "TWS %s", tws);
      p.text(w - 12, 18, buf, &jlp_font_14, P.muted, Align::Right);
    }
  }
  caption(p, d, w, h);
}

// ---- compass ----

void paint_compass(const Pen& p, const Dial& d, float w, float h) {
  const theme::Palette& P = theme::palette();
  const bool s = small(w, h);
  const float cx = w / 2, cy = s ? h / 2 + 2 : h / 2 + 8;
  const float r = std::min(w, h - (s ? 0 : 16)) / 2 - (s ? 8 : 14);
  p.arc(cx, cy, r, 0, 360, 2, P.track);

  const bool ok = has_reading(d.v[kHdg]);
  const float hdg = ok ? wrap360(d.v[kHdg] * kDeg) : 0;
  if (ok) {
    for (int b = 0; b < 360; b += 5) {
      const bool lab = b % 30 == 0, major = b % 10 == 0;
      if (s && !lab) continue;
      const float a = b - hdg;
      p.radial(cx, cy, r - 2, r - (lab ? (s ? 10 : 14) : major ? 9 : 5), a,
               lab ? 2 : 1, lab ? fg_hex() : P.muted);
      if (!lab) continue;
      const char* card = b == 0 ? "N" : b == 90 ? "E" : b == 180 ? "S"
                                        : b == 270 ? "W" : nullptr;
      if (s && b != 0) continue;
      char buf[12];
      if (!card) snprintf(buf, sizeof buf, "%d", b / 10);
      float x, y;
      p.point(cx, cy, r - (s ? 22 : 32), a, &x, &y);
      const uint32_t c = b == 0 && !night() ? P.zone[3] : card ? fg_hex() : P.muted;
      p.text(x, y, card ? card : buf, card ? (s ? &jlp_font_14 : &jlp_font_20)
                                           : &jlp_font_14, c);
    }
    auto marker = [&](int slot) {
      return has_reading(d.v[slot]) ? d.v[slot] * kDeg - hdg : NAN;
    };
    const float twd = d.show_twd ? marker(kTwd) : NAN;
    if (!std::isnan(twd)) p.pointer(cx, cy, r - 3, twd, s ? 10 : 14, 6, P.muted);
    const float btw = d.show_wpt ? marker(kBtw) : NAN;
    if (!std::isnan(btw)) {
      float x, y;
      p.point(cx, cy, r - 4, btw, &x, &y);
      p.disc(x, y, s ? 4 : 6, P.zone[0]);
    }
    const float cog = d.show_cog ? marker(kCog) : NAN;
    if (!std::isnan(cog)) {
      float x, y;
      p.point(cx, cy, r - 4, cog, &x, &y);
      const float k = s ? 4.5f : 6.5f;
      const uint32_t c = fg_hex();
      p.line(x, y - k, x + k, y, 2, c, true);
      p.line(x + k, y, x, y + k, 2, c, true);
      p.line(x, y + k, x - k, y, 2, c, true);
      p.line(x - k, y, x, y - k, 2, c, true);
    }
  }
  // Lubber mark, fixed at the top.
  const float ly = cy - r - 3;
  const float lk = s ? 6 : 8;
  p.tri(cx - lk, ly - lk, cx + lk, ly - lk, cx, ly + lk * 0.75f, accent_hex());

  char buf[24];
  fmt_deg(buf, sizeof buf, hdg, ok);
  const uint32_t ink = readout_ink(d, fg_hex());
  p.text(cx, cy - (s ? 0 : 4), buf, big_font(w, h), ink);
  if (!s) {
    p.text(cx, cy + 26, d.magnetic ? "HDG M" : "HDG T", &jlp_font_14, P.muted);
    if (d.show_cog && has_reading(d.v[kCog])) {
      char cog[16];
      fmt_deg(cog, sizeof cog, wrap360(d.v[kCog] * kDeg), true);
      snprintf(buf, sizeof buf, "COG %s", cog);
      p.text(cx, cy + 46, buf, &jlp_font_16, fg_hex());
    }
  }
  caption(p, d, w, h);
}

// ---- heel ----

void paint_heel(const Pen& p, const Dial& d, float w, float h) {
  const theme::Palette& P = theme::palette();
  const bool s = small(w, h);
  const float cx = w / 2, py = s ? h - 34 : h - 62;
  const float R = s ? std::min(w * .4f, py - 14) : std::min(w * .42f, py - 40);
  const int bw = s ? 5 : 8;
  auto at = [](float deg) {
    return std::clamp(deg, -kFull, kFull) * kSpan / kFull;
  };
  const float warn = std::clamp(d.limit, 1.f, kFull);
  p.arc(cx, py, R, -kSpan, kSpan, bw, P.track, LV_OPA_COVER, true);
  p.arc(cx, py, R, at(warn), kSpan, bw, P.zone[2]);
  p.arc(cx, py, R, -kSpan, at(-warn), bw, P.zone[2]);
  if (!s) {
    for (int a = -40; a <= 40; a += 10) {
      const bool major = a % 20 == 0;
      p.radial(cx, py, R + bw / 2.f + 3, R + bw / 2.f + (major ? 11 : 7),
               at((float)a), major ? 2 : 1, P.muted);
      if (major && a != 0) {
        char buf[12];
        snprintf(buf, sizeof buf, "%d", abs(a));
        float x, y;
        p.point(cx, py, R - 22, at((float)a), &x, &y);
        p.text(x, y, buf, &jlp_font_14, P.muted);
      }
    }
  }

  const bool ok = has_reading(d.v[kRoll]);
  const float roll = ok ? wrap180(d.v[kRoll] * kDeg) : 0;
  const float peak = heel_peak(d);
  if (ok && peak != 0.f) {
    p.radial(cx, py, R + bw / 2.f, R - bw / 2.f - 4, at(peak), 3, P.zone[1]);
  }

  // The hull seen from astern, leaning with the pointer.
  const float k = R * .62f;
  const float tilt = at(roll) / kDeg;
  const float cs = cosf(tilt), sn = sinf(tilt);
  auto rot = [&](float x, float y, float* ox, float* oy) {
    *ox = cx + x * cs - y * sn;
    *oy = py + x * sn + y * cs;
  };
  // Deck corners, then the bilge curve down to the keel root.
  float hx[12], hy[12];
  int n = 0;
  hx[n] = -.36f * k; hy[n++] = -.06f * k;
  hx[n] = .36f * k;  hy[n++] = -.06f * k;
  for (int i = 1; i <= 4; i++) {
    const float t = i / 4.f, u = 1 - t;
    const float bx = u * u * u * .36f + 3 * u * u * t * .34f + 3 * u * t * t * .16f;
    const float by = u * u * u * -.06f + 3 * u * u * t * .16f +
                     3 * u * t * t * .26f + t * t * t * .27f;
    hx[n] = bx * k;
    hy[n++] = by * k;
  }
  for (int i = 4; i >= 2; i--) {  // mirror, keel root already in
    hx[n] = -hx[i];
    hy[n++] = hy[i];
  }
  const uint32_t ink = fg_hex();
  const uint32_t fill = night() ? P.track : P.edge;
  float ccx, ccy;
  rot(0, .08f * k, &ccx, &ccy);
  for (int i = 0; i < n; i++) {
    float ax, ay, bx2, by2;
    rot(hx[i], hy[i], &ax, &ay);
    rot(hx[(i + 1) % n], hy[(i + 1) % n], &bx2, &by2);
    p.tri(ccx, ccy, ax, ay, bx2, by2, fill);
  }
  for (int i = 0; i < n; i++) {
    float ax, ay, bx2, by2;
    rot(hx[i], hy[i], &ax, &ay);
    rot(hx[(i + 1) % n], hy[(i + 1) % n], &bx2, &by2);
    p.line(ax, ay, bx2, by2, 2, ink, true);
  }
  float x0, y0, x1, y1;
  rot(0, -.06f * k, &x0, &y0);
  rot(0, -.9f * k, &x1, &y1);
  p.line(x0, y0, x1, y1, s ? 2 : 3, ink, true);
  rot(0, .27f * k, &x0, &y0);
  rot(0, .5f * k, &x1, &y1);
  p.line(x0, y0, x1, y1, s ? 3 : 5, ink, true);

  if (ok) {
    p.pointer(cx, py, R - bw / 2.f - 2, at(roll), s ? 10 : 16, s ? 6 : 5,
              accent_hex());
  }

  char buf[24];
  if (ok) {
    snprintf(buf, sizeof buf, "%d\xC2\xB0 %s", (int)lroundf(fabsf(roll)),
             roll >= 0 ? "stbd" : "port");
  } else {
    snprintf(buf, sizeof buf, "\xE2\x80\x94");
  }
  const uint32_t val = d.fg_set ? d.fg : ink;
  if (s) {
    p.text(cx, h - 12, buf, &jlp_font_16, val);
  } else {
    p.text(14, h - 22, buf, &jlp_font_28, val, Align::Left);
    if (has_reading(d.v[kPitch])) {
      const int pitch = (int)lroundf(wrap180(d.v[kPitch] * kDeg));
      snprintf(buf, sizeof buf, "Trim %+d\xC2\xB0", pitch);
      p.text(w - 14, h - 22, buf, &jlp_font_16, P.muted, Align::Right);
    }
  }
  caption(p, d, w, h);
}

// ---- performance ----

void paint_performance(const Pen& p, const Dial& d, float w, float h) {
  const theme::Palette& P = theme::palette();
  const bool s = small(w, h);
  const float cx = w / 2, cy = s ? h / 2 + 4 : h / 2 + 12;
  const float r = std::min(w, h - (s ? 0 : 24)) / 2 - (s ? 8 : 16);
  const int bw = s ? 7 : 12;
  auto at = [](float pct) { return -120.f + std::clamp(pct, 0.f, 120.f) * 2.f; };
  p.arc(cx, cy, r, -120, 120, bw, P.track, LV_OPA_COVER, true);
  p.arc(cx, cy, r + bw / 2.f + 5, at(95), at(105), 4, P.zone[0]);

  const bool ok = has_reading(d.v[kStw]) && has_reading(d.v[kPolar]) &&
                  d.v[kPolar] > 0.05f;
  const float pct = ok ? d.v[kStw] / d.v[kPolar] * 100.f : 0;
  if (ok && pct > 0.5f) {
    p.arc(cx, cy, r, -120, at(pct), bw, accent_hex(), LV_OPA_COVER, true);
    float x, y;
    p.point(cx, cy, r, at(pct), &x, &y);
    p.disc(x, y, bw / 2.f + 4, accent_hex());
    p.disc(x, y, bw / 2.f + 1, d.bg);
  }
  if (!s) {
    for (int v = 0; v <= 100; v += 50) {
      char buf[12];
      snprintf(buf, sizeof buf, "%d", v);
      float x, y;
      p.point(cx, cy, r - bw - 14, at((float)v), &x, &y);
      p.text(x, y, buf, &jlp_font_14, P.muted);
    }
  }

  char buf[48];
  fmt_speed(buf, sizeof buf, d, d.v[kStw]);
  p.text(cx, cy - (s ? 4 : 10), buf, big_font(w, h), readout_ink(d, fg_hex()));
  if (s) {
    p.text(cx, cy + 18, d.unit, &jlp_font_14, P.muted);
  } else {
    if (ok) snprintf(buf, sizeof buf, "%s \xC2\xB7 %d %%", d.unit, (int)lroundf(pct));
    else snprintf(buf, sizeof buf, "%s \xC2\xB7 \xE2\x80\x94 %%", d.unit);
    p.text(cx, cy + 24, buf, &jlp_font_16,
           ok && pct >= 95.f ? P.zone[0] : P.muted);
    char v[16];
    if (has_reading(d.v[kPolar])) {
      fmt_speed(v, sizeof v, d, d.v[kPolar]);
      snprintf(buf, sizeof buf, "Target %s %s", v, d.unit);
      p.text(14, h - 18, buf, &jlp_font_14, P.muted, Align::Left);
    }
    if (has_reading(d.v[kVmg])) {
      fmt_speed(v, sizeof v, d, d.v[kVmg]);
      snprintf(buf, sizeof buf, "VMG %s %s", v, d.unit);
      p.text(w - 14, h - 18, buf, &jlp_font_16, fg_hex(), Align::Right);
    }
  }
  caption(p, d, w, h);
}

// ---- rudder ----

void paint_rudder(const Pen& p, const Dial& d, float w, float h) {
  const theme::Palette& P = theme::palette();
  const bool s = small(w, h);
  const float cx = w / 2, cy = s ? 16 : 34;
  const float R = std::max(10.f, std::min(w / 2 - (s ? 14 : 22),
                                          h - cy - (s ? 34 : 48)));
  const int bw = s ? 6 : 10;
  const float max = std::clamp(d.limit, 5.f, 90.f);
  // Down is amidships; starboard swings to the right.
  auto at = [max](float deg) {
    return 180.f - std::clamp(deg, -max, max) * 45.f / max;
  };
  p.arc(cx, cy, R, 135, 180, bw, stbd_hex());
  p.arc(cx, cy, R, 180, 225, bw, port_hex());
  if (!s) {
    const int step = max > 45 ? 20 : 10;
    for (int a = -(int)max; a <= (int)max; a++) {
      if (a % step) continue;
      p.radial(cx, cy, R + bw / 2.f + 3, R + bw / 2.f + (a ? 8 : 11), at((float)a),
               2, P.muted);
    }
  }
  const bool ok = has_reading(d.v[kRudder]);
  const float ang = ok ? wrap180(d.v[kRudder] * kDeg) : 0;
  const uint32_t acc = accent_hex();
  if (ok) {
    float x, y;
    p.point(cx, cy, R - bw / 2.f - 2, at(ang), &x, &y);
    p.line(cx, cy, x, y, s ? 3 : 5, acc, true);
  }
  p.disc(cx, cy, s ? 5 : 8, acc);

  char buf[24];
  if (ok) {
    snprintf(buf, sizeof buf, "%d\xC2\xB0 %s", (int)lroundf(fabsf(ang)),
             ang >= 0 ? "stbd" : "port");
  } else {
    snprintf(buf, sizeof buf, "\xE2\x80\x94");
  }
  const uint32_t ink = readout_ink(d, fg_hex());
  if (s) p.text(cx, h - 14, buf, &jlp_font_16, ink);
  else p.text(14, h - 22, buf, &jlp_font_28, ink, Align::Left);
  caption(p, d, w, h);
}

void on_draw(lv_event_t* e) {
  lv_obj_t* obj = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
  const auto* d = static_cast<const Dial*>(lv_obj_get_user_data(obj));
  if (!d) return;
  lv_area_t a;
  lv_obj_get_coords(obj, &a);
  const float k = scale::g_factor;
  const Pen p{lv_event_get_layer(e), (float)a.x1, (float)a.y1, k};
  const float w = lv_area_get_width(&a) / k, h = lv_area_get_height(&a) / k;
  switch (d->kind) {
    case Kind::Wind: paint_wind(p, *d, w, h); break;
    case Kind::Compass: paint_compass(p, *d, w, h); break;
    case Kind::Heel: paint_heel(p, *d, w, h); break;
    case Kind::Performance: paint_performance(p, *d, w, h); break;
    case Kind::Rudder: paint_rudder(p, *d, w, h); break;
  }
}

void note_roll(Dial& d) {
  if (!has_reading(d.v[kRoll])) return;
  const float deg = wrap180(d.v[kRoll] * kDeg);
  const uint32_t now = slice_now();
  const int i = (int)(now % kPeakSlices);
  if (d.roll_slice[i] != now) {
    d.roll_slice[i] = now;
    d.roll_peak[i] = deg;
  } else if (fabsf(deg) > fabsf(d.roll_peak[i])) {
    d.roll_peak[i] = deg;
  }
}

void on_value(lv_observer_t* obs, lv_subject_t* s) {
  lv_obj_t* obj = lv_observer_get_target_obj(obs);
  auto* d = static_cast<Dial*>(lv_obj_get_user_data(obj));
  const int slot = (int)(intptr_t)lv_observer_get_user_data(obs);
  if (!d || slot < 0 || slot >= kSlots) return;
  const float v = lv_subject_get_float(s);
  d->v[slot] = v;
  if (d->kind == Kind::Heel && slot == kRoll) note_roll(*d);
  lv_obj_invalidate(obj);
}

// One path a dial reads, into one of its slots. `field` names a member of
// an object-valued path.
struct Source {
  const char* path;
  const char* field;
  int slot;
};

Kind kind_of(const char* type, bool* ok) {
  *ok = true;
  if (!strcmp(type, "wind")) return Kind::Wind;
  if (!strcmp(type, "compass")) return Kind::Compass;
  if (!strcmp(type, "heel")) return Kind::Heel;
  if (!strcmp(type, "performance")) return Kind::Performance;
  if (!strcmp(type, "rudder")) return Kind::Rudder;
  *ok = false;
  return Kind::Wind;
}

// What a widget reads, from its kind and options. Validation and the
// build share it, so a layout's kind conflicts are found before building.
int sources(Kind kind, JsonObjectConst spec, Source* out) {
  int n = 0;
  auto add = [&](const char* path, int slot, const char* field = nullptr) {
    out[n++] = Source{path, field, slot};
  };
  switch (kind) {
    case Kind::Wind: {
      const bool true_wind = spec["true_wind"] | true;
      const bool target = spec["target_angle"] | false;
      add("environment.wind.angleApparent", kAwa);
      add("environment.wind.speedApparent", kAws);
      // The target dot sits on the tack the true wind shows.
      if (true_wind || target) add("environment.wind.angleTrueWater", kTwa);
      if (true_wind) add("environment.wind.speedTrue", kTws);
      if (target) add("performance.targetAngle", kTarget);
      break;
    }
    case Kind::Compass: {
      const bool mag = strcmp(spec["heading_ref"] | "magnetic", "true") != 0;
      bool cog = true, wpt = true, twd = false;
      JsonArrayConst markers = spec["markers"];
      if (!markers.isNull()) {
        cog = wpt = false;
        for (JsonVariantConst m : markers) {
          const char* name = m | "";
          if (!strcmp(name, "cog")) cog = true;
          if (!strcmp(name, "waypoint")) wpt = true;
          if (!strcmp(name, "wind")) twd = true;
        }
      }
      add(mag ? "navigation.headingMagnetic" : "navigation.headingTrue", kHdg);
      if (cog) {
        add(mag ? "navigation.courseOverGroundMagnetic"
                : "navigation.courseOverGroundTrue", kCog);
      }
      if (wpt) {
        add(mag ? "navigation.course.calcValues.bearingMagnetic"
                : "navigation.course.calcValues.bearingTrue", kBtw);
      }
      if (twd) {
        add(mag ? "environment.wind.directionMagnetic"
                : "environment.wind.directionTrue", kTwd);
      }
      break;
    }
    case Kind::Heel:
      // navigation.attitude is one object {roll, pitch, yaw}.
      add("navigation.attitude", kRoll, "roll");
      add("navigation.attitude", kPitch, "pitch");
      break;
    case Kind::Performance:
      add("navigation.speedThroughWater", kStw);
      add("performance.polarSpeed", kPolar);
      add("performance.velocityMadeGood", kVmg);
      break;
    case Kind::Rudder:
      add("steering.rudderAngle", kRudder);
      break;
  }
  return n;
}

}  // namespace

bool sail_widget_paths(const char* type, JsonObjectConst spec,
                       std::vector<std::string>* out) {
  bool ok = false;
  const Kind kind = type ? kind_of(type, &ok) : Kind::Wind;
  if (!ok) return false;
  Source src[kSlots];
  const int n = sources(kind, spec, src);
  for (int i = 0; i < n; i++) {
    out->push_back(src[i].field ? field_key(src[i].path, src[i].field)
                                : std::string(src[i].path));
  }
  return true;
}

lv_obj_t* build_sail_widget(BuildCtx& ctx, JsonObjectConst spec,
                            std::string* err) {
  const char* type = spec["type"] | "";
  bool known = false;
  const Kind kind = kind_of(type, &known);
  if (!known) {
    *err = std::string("not a sailing widget: ") + type;
    return nullptr;
  }

  // Subjects first: a kind conflict then fails before anything is built.
  Source src[kSlots];
  const int n = sources(kind, spec, src);
  lv_subject_t* subs[kSlots] = {};
  for (int i = 0; i < n; i++) {
    const std::string key = src[i].field ? field_key(src[i].path, src[i].field)
                                         : std::string(src[i].path);
    subs[i] = src[i].field ? ctx.reg.get_or_create_field(src[i].path, src[i].field)
                           : ctx.reg.get_or_create(key, SubjectKind::Float);
    if (!subs[i]) {
      *err = "kind conflict on " + key;
      return nullptr;
    }
    ctx.live_paths.insert(key);
  }

  lv_obj_t* root = lv_obj_create(ctx.parent);
  if (!root) {
    *err = std::string(type) + ": out of memory";
    return nullptr;
  }
  auto* d = new Dial{};
  d->kind = kind;
  for (float& v : d->v) v = kNoReading;
  snprintf(d->caption, sizeof d->caption, "%s", spec["label"] | "");
  d->bg = theme::palette().tile;
  parse_hex_color(spec["bg_color"] | (const char*)nullptr, &d->bg);
  d->fg_set = parse_hex_color(spec["fg_color"] | (const char*)nullptr, &d->fg);
  JsonObjectConst disp = spec["display"];
  if (!disp.isNull()) {
    d->speed_scale = disp["scale"] | kMsToKn;
    d->decimals = std::clamp(disp["decimals"] | 1, 0, 3);
    snprintf(d->unit, sizeof d->unit, "%s", disp["unit"] | "kn");
  }
  d->close_range = strcmp(spec["range"] | "full", "close") == 0;
  d->true_wind = spec["true_wind"] | true;
  d->magnetic = strcmp(spec["heading_ref"] | "magnetic", "true") != 0;
  d->limit = kind == Kind::Rudder ? (spec["max"] | 40.f) : (spec["warn_heel"] | 25.f);
  const int readout = kind == Kind::Wind          ? kAws
                      : kind == Kind::Performance ? kStw
                      : kind == Kind::Heel        ? -1
                                                  : 0;  // heading, rudder
  for (int i = 0; i < n; i++) {
    if (src[i].slot != readout || src[i].field) continue;
    snprintf(d->zone_path, sizeof d->zone_path, "%s", src[i].path);
    d->zone_slot = readout;
  }
  if (kind == Kind::Compass) {
    d->show_cog = d->show_wpt = d->show_twd = false;
    for (int i = 0; i < n; i++) {
      d->show_cog |= src[i].slot == kCog;
      d->show_wpt |= src[i].slot == kBtw;
      d->show_twd |= src[i].slot == kTwd;
    }
  }

  lv_obj_set_pos(root, px(spec["x"] | 0), px(spec["y"] | 0));
  lv_obj_set_size(root, px(spec["w"] | 240), px(spec["h"] | 240));
  lv_obj_set_style_bg_color(root, lv_color_hex(d->bg), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(root, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_border_color(root, lv_color_hex(theme::palette().edge),
                                LV_PART_MAIN);
  lv_obj_set_style_border_width(root, px(1), LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(root, px(6), LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, 0, LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);
  lv_obj_set_user_data(root, d);
  lv_obj_add_event_cb(root, on_draw, LV_EVENT_DRAW_MAIN_END, nullptr);
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) {
        lv_obj_t* o = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
        auto* dial = static_cast<Dial*>(lv_obj_get_user_data(o));
        if (dial && dial->tick) lv_timer_delete(dial->tick);
        delete dial;
        lv_obj_set_user_data(o, nullptr);
      },
      LV_EVENT_DELETE, nullptr);
  if (kind == Kind::Heel) {
    d->tick = lv_timer_create(
        [](lv_timer_t* t) {
          // A steady roll never notifies, so the slice is filled from here.
          auto* o = static_cast<lv_obj_t*>(lv_timer_get_user_data(t));
          auto* dial = static_cast<Dial*>(lv_obj_get_user_data(o));
          if (dial) note_roll(*dial);
          lv_obj_invalidate(o);
        },
        kPeakSliceMs, root);
  }
  for (int i = 0; i < n; i++) {
    lv_subject_add_observer_obj(subs[i], on_value, root,
                                (void*)(intptr_t)src[i].slot);
  }
  return root;
}

}  // namespace jlp
