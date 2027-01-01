// SPDX-License-Identifier: Apache-2.0
//
// The pen the drawn instruments paint with: lines, arcs, triangles, discs
// and text in layout pixels, drawn at the scale factor. Shared by the
// sailing and helm widgets, which draw themselves in one DRAW_MAIN_END
// callback because the WASM build has no lv_scale or lv_canvas.
#pragma once

#include <math.h>

#include <cstdint>

#include "../fonts/jlp_fonts.h"
#include "../scale.h"
#include "lvgl.h"

namespace jlp::draw {

constexpr float kPi = 3.14159265f;
constexpr float kDeg = 180.f / kPi;

inline int32_t layout_size(const lv_font_t* f) {
  if (f == &jlp_font_36) return 36;
  if (f == &jlp_font_28) return 28;
  if (f == &jlp_font_20) return 20;
  if (f == &jlp_font_16) return 16;
  return 14;
}

// Signed degrees in (-180, 180].
inline float wrap180(float d) {
  d = fmodf(d, 360.f);
  if (d > 180.f) d -= 360.f;
  if (d <= -180.f) d += 360.f;
  return d;
}
inline float wrap360(float d) {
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

  // A boat from above, bow up; `L` is from its middle to the bow.
  void hull(float cx, float cy, float L, uint32_t c) const {
    auto bez = [](float t, float a, float b, float c, float e) {
      const float u = 1 - t;
      return u * u * u * a + 3 * u * u * t * b + 3 * u * t * t * c +
             t * t * t * e;
    };
    for (int side = -1; side <= 1; side += 2) {
      float px = cx, py = cy - L;
      for (int i = 1; i <= 10; i++) {
        const float t = i / 10.f;
        const float x = cx + side * bez(t, 0, L * .38f, L * .34f, L * .22f);
        const float y = cy + bez(t, -L, -L * .35f, L * .5f, L * kStern);
        line(px, py, x, y, 2, c, true);
        px = x;
        py = y;
      }
    }
    line(cx - L * .22f, cy + L * kStern, cx + L * .22f, cy + L * kStern, 2, c);
  }
  static constexpr float kStern = .82f;  // of `L`, below the middle

  // The width of `s` in layout pixels, in the size `f` names.
  float width(const char* s, const lv_font_t* f) const {
    lv_point_t sz;
    lv_text_get_size(&sz, s, font(layout_size(f)), 0, 0, LV_COORD_MAX,
                     LV_TEXT_FLAG_NONE);
    return sz.x / k;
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

}  // namespace jlp::draw
