// SPDX-License-Identifier: Apache-2.0
#include "info_widgets.h"

#include <math.h>
#include <time.h>

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

#include "../fonts/jlp_fonts.h"
#include "../net/sk_put.h"
#include "../notifications_registry.h"
#include "../scale.h"
#include "../subject_registry.h"
#include "../theme.h"
#include "pen.h"

namespace jlp {

namespace {

using namespace draw;

constexpr const char* kDash = "\xE2\x80\x94";
constexpr const char* kNotePrefix = "notifications.";

const theme::Palette& pal() { return theme::palette(); }
bool night() { return pal().mode == theme::Mode::Night; }

// The tile every kind here sits on, in layout pixels.
lv_obj_t* make_tile(BuildCtx& ctx, JsonObjectConst spec, uint32_t bg, int w,
                    int h) {
  lv_obj_t* root = lv_obj_create(ctx.parent);
  if (!root) return nullptr;
  lv_obj_set_pos(root, px(spec["x"] | 0), px(spec["y"] | 0));
  lv_obj_set_size(root, px(w), px(h));
  lv_obj_set_style_bg_color(root, lv_color_hex(bg), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(root, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_border_color(root, lv_color_hex(pal().edge), LV_PART_MAIN);
  lv_obj_set_style_border_width(root, px(1), LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(root, px(6), LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, 0, LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);
  return root;
}

// A label of fixed width at (x, y), in layout pixels.
lv_obj_t* make_label(lv_obj_t* parent, int size, uint32_t color, int x, int y,
                     int w, lv_text_align_t align = LV_TEXT_ALIGN_LEFT) {
  lv_obj_t* l = lv_label_create(parent);
  if (!l) return nullptr;
  lv_obj_set_style_text_font(l, font(size), LV_PART_MAIN);
  lv_obj_set_style_text_color(l, lv_color_hex(color), LV_PART_MAIN);
  lv_obj_set_style_text_align(l, align, LV_PART_MAIN);
  lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
  lv_obj_set_width(l, px(std::max(w, 1)));
  lv_obj_set_pos(l, px(x), px(y));
  lv_label_set_text(l, "");
  return l;
}

// A font's line height in layout pixels.
int line_h(int size) {
  return (int)lroundf(lv_font_get_line_height(font(size)) / scale::g_factor);
}

// The largest font whose `lines` lines of `sample` fit in w x h.
int fit_size(const char* sample, int lines, int w, int h) {
  for (int s : {36, 28, 20, 16}) {
    lv_point_t sz;
    lv_text_get_size(&sz, sample, font(s), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    if (sz.x <= px(w) && lines * lv_font_get_line_height(font(s)) <= px(h)) {
      return s;
    }
  }
  return 14;
}

// Caption in the top-left corner; returns the height it takes.
int add_caption(lv_obj_t* root, JsonObjectConst spec, int w) {
  const char* cap = spec["label"] | "";
  if (!*cap) return 0;
  lv_obj_t* l = make_label(root, 14, pal().muted, 10, 6, w - 20);
  if (l) lv_label_set_text(l, cap);
  return 24;
}

// Sets the text only when it changes: a label invalidates on every set.
void set_text(lv_obj_t* l, const char* s) {
  if (l && strcmp(lv_label_get_text(l), s) != 0) lv_label_set_text(l, s);
}

lv_obj_t* make_btn(lv_obj_t* root, int x, int y, int w, int h, int size) {
  lv_obj_t* o = lv_obj_create(root);
  if (!o) return nullptr;
  lv_obj_remove_style_all(o);
  lv_obj_set_pos(o, px(x), px(y));
  lv_obj_set_size(o, px(w), px(h));
  lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_bg_color(o, lv_color_hex(pal().tab), LV_PART_MAIN);
  lv_obj_set_style_border_color(o, lv_color_hex(pal().edge), LV_PART_MAIN);
  lv_obj_set_style_border_width(o, px(1), LV_PART_MAIN);
  lv_obj_set_style_radius(o, px(6), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(o, LV_OPA_70, LV_STATE_PRESSED);
  lv_obj_set_scrollable(o, false);
  lv_obj_set_clickable(o, true);
  mark_touch_control(o);
  lv_obj_t* l = lv_label_create(o);
  if (!l) return nullptr;
  lv_obj_set_style_text_font(l, font(size), LV_PART_MAIN);
  lv_obj_set_style_text_color(l, lv_color_hex(pal().tab_fg), LV_PART_MAIN);
  lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
  lv_obj_set_style_max_width(l, px(std::max(w - 8, 1)), LV_PART_MAIN);
  lv_label_set_text(l, "");
  lv_obj_center(l);
  return o;
}

lv_obj_t* btn_label(lv_obj_t* b) { return lv_obj_get_child(b, 0); }

void paint_btn(lv_obj_t* b, bool lit) {
  lv_obj_set_style_bg_color(b, lv_color_hex(lit ? pal().accent : pal().tab),
                            LV_PART_MAIN);
  lv_obj_set_style_text_color(btn_label(b),
                              lv_color_hex(lit ? pal().on_accent : pal().tab_fg),
                              LV_PART_MAIN);
}

// ---- position --------------------------------------------------------------

enum class PosFmt : uint8_t { DM, DMS, DD };

PosFmt pos_fmt(JsonObjectConst spec) {
  const char* f = spec["format"] | "dm";
  if (!strcmp(f, "dms")) return PosFmt::DMS;
  if (!strcmp(f, "dd")) return PosFmt::DD;
  return PosFmt::DM;
}

// 54°19.123'N, 54°19'07.4"N or 54.31872°N; longitudes take three degree
// digits so the two lines line up.
void fmt_coord(char* out, size_t n, float v, bool lat, PosFmt f) {
  if (!has_reading(v) || fabsf(v) > (lat ? 90.f : 180.f)) {
    snprintf(out, n, "%s", kDash);
    return;
  }
  const char hemi = lat ? (v >= 0 ? 'N' : 'S') : (v >= 0 ? 'E' : 'W');
  const double a = fabs((double)v);
  const int dw = lat ? 2 : 3;
  if (f == PosFmt::DD) {
    snprintf(out, n, "%0*.5f\xC2\xB0%c", dw + 6, a, hemi);
    return;
  }
  int deg = (int)a;
  double min = (a - deg) * 60.0;
  if (f == PosFmt::DM) {
    // Rounded here, so 59.9996' never prints as 60.000'.
    long thou = lround(min * 1000.0);
    if (thou >= 60000) { deg++; thou = 0; }
    snprintf(out, n, "%0*d\xC2\xB0%02ld.%03ld'%c", dw, deg, thou / 1000,
             thou % 1000, hemi);
    return;
  }
  long tenths = lround(min * 600.0);  // tenths of a second
  if (tenths >= 36000) { deg++; tenths = 0; }
  snprintf(out, n, "%0*d\xC2\xB0%02ld'%02ld.%ld\"%c", dw, deg, tenths / 600,
           (tenths / 10) % 60, tenths % 10, hemi);
}

const char* pos_bind(JsonObjectConst spec) {
  const char* b = spec["bind"] | "";
  return *b ? b : "navigation.position";
}

struct Position {
  lv_obj_t* lat_l = nullptr;
  lv_obj_t* lon_l = nullptr;
  float lat = kNoReading;
  float lon = kNoReading;
  PosFmt fmt = PosFmt::DM;
};

void pos_show(Position* p) {
  char buf[32];
  fmt_coord(buf, sizeof buf, p->lat, true, p->fmt);
  set_text(p->lat_l, buf);
  fmt_coord(buf, sizeof buf, p->lon, false, p->fmt);
  set_text(p->lon_l, buf);
}

lv_obj_t* build_position(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  const std::string path = pos_bind(spec);
  lv_subject_t* sub_lat = ctx.reg.get_or_create_field(path, "latitude");
  lv_subject_t* sub_lon = ctx.reg.get_or_create_field(path, "longitude");
  if (!sub_lat || !sub_lon) {
    *err = std::string("kind conflict on ") + path;
    return nullptr;
  }
  ctx.live_paths.insert(field_key(path, "latitude"));
  ctx.live_paths.insert(field_key(path, "longitude"));

  const TileColors c = parse_tile_colors(spec);
  const int w = std::max(spec["w"] | 220, 120);
  const int h = std::max(spec["h"] | 110, 60);
  lv_obj_t* root = make_tile(ctx, spec, c.bg, w, h);
  if (!root) { *err = "position: out of memory"; return nullptr; }
  auto* p = new Position{};
  p->fmt = pos_fmt(spec);
  const int top = add_caption(root, spec, w);
  const char* sample = p->fmt == PosFmt::DMS ? "000\xC2\xB0" "00'00.0\"W"
                       : p->fmt == PosFmt::DD ? "000.00000\xC2\xB0W"
                                              : "000\xC2\xB0" "00.000'W";
  const int avail = h - top - 8;
  const int size = fit_size(sample, 2, w - 16, avail);
  const int lh = line_h(size);
  const int y0 = top + std::max(0, (avail - 2 * lh) / 2) + 4;
  p->lat_l = make_label(root, size, c.fg, 8, y0, w - 16, LV_TEXT_ALIGN_CENTER);
  p->lon_l = make_label(root, size, c.fg, 8, y0 + lh, w - 16, LV_TEXT_ALIGN_CENTER);
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) { delete static_cast<Position*>(lv_event_get_user_data(e)); },
      LV_EVENT_DELETE, p);
  if (!p->lat_l || !p->lon_l) {
    lv_obj_delete(root);
    *err = "position: out of memory";
    return nullptr;
  }
  lv_subject_add_observer_obj(
      sub_lat,
      [](lv_observer_t* o, lv_subject_t* s) {
        auto* p = static_cast<Position*>(lv_observer_get_user_data(o));
        p->lat = lv_subject_get_float(s);
        pos_show(p);
      },
      root, p);
  lv_subject_add_observer_obj(
      sub_lon,
      [](lv_observer_t* o, lv_subject_t* s) {
        auto* p = static_cast<Position*>(lv_observer_get_user_data(o));
        p->lon = lv_subject_get_float(s);
        pos_show(p);
      },
      root, p);
  return root;
}

// ---- clock -----------------------------------------------------------------

enum class ClockFmt : uint8_t { HM, HMS, Date, DateTime };

ClockFmt clock_fmt(JsonObjectConst spec) {
  const char* f = spec["format"] | "hm";
  if (!strcmp(f, "hms")) return ClockFmt::HMS;
  if (!strcmp(f, "date")) return ClockFmt::Date;
  if (!strcmp(f, "datetime")) return ClockFmt::DateTime;
  return ClockFmt::HM;
}

struct Clock {
  lv_obj_t* line1 = nullptr;
  lv_obj_t* line2 = nullptr;
  lv_timer_t* timer = nullptr;
  ClockFmt fmt = ClockFmt::HM;
  bool utc = false;
};

void clock_show(Clock* c) {
  const time_t now = time(nullptr);
  struct tm t;
  if (c->utc) gmtime_r(&now, &t);
  else localtime_r(&now, &t);
  // Before the first time sync the device counts from 1970; a made-up
  // time is worse than none.
  const bool known = t.tm_year + 1900 >= 2024;
  char a[48], b[48];
  b[0] = 0;
  if (!known) {
    snprintf(a, sizeof a, "%s", kDash);
  } else {
    char hm[40], date[40];
    snprintf(hm, sizeof hm, c->fmt == ClockFmt::HMS ? "%02d:%02d:%02d" : "%02d:%02d",
             t.tm_hour, t.tm_min, t.tm_sec);
    snprintf(date, sizeof date, "%04d-%02d-%02d", t.tm_year + 1900, t.tm_mon + 1,
             t.tm_mday);
    switch (c->fmt) {
      case ClockFmt::HM:
      case ClockFmt::HMS: snprintf(a, sizeof a, "%s", hm); break;
      case ClockFmt::Date: snprintf(a, sizeof a, "%s", date); break;
      case ClockFmt::DateTime:
        snprintf(a, sizeof a, "%s", hm);
        snprintf(b, sizeof b, "%s", date);
        break;
    }
  }
  set_text(c->line1, a);
  if (c->line2) set_text(c->line2, b);
}

lv_obj_t* build_clock(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  const TileColors col = parse_tile_colors(spec);
  const int w = std::max(spec["w"] | 160, 80);
  const int h = std::max(spec["h"] | 90, 44);
  lv_obj_t* root = make_tile(ctx, spec, col.bg, w, h);
  if (!root) { *err = "clock: out of memory"; return nullptr; }
  auto* c = new Clock{};
  c->fmt = clock_fmt(spec);
  c->utc = spec["utc"] | false;
  const int top = add_caption(root, spec, w);
  const int avail = h - top - 8;
  const char* sample = c->fmt == ClockFmt::HMS    ? "00:00:00"
                       : c->fmt == ClockFmt::Date ? "0000-00-00"
                                                  : "00:00";
  const bool two = c->fmt == ClockFmt::DateTime;
  const int size = fit_size(sample, 1, w - 16, two ? avail * 2 / 3 : avail);
  const int lh = line_h(size);
  const int small = two ? std::max(14, std::min(20, size - 8)) : 0;
  const int block = lh + (two ? line_h(small) : 0);
  const int y0 = top + std::max(0, (avail - block) / 2) + 4;
  c->line1 = make_label(root, size, col.fg, 8, y0, w - 16, LV_TEXT_ALIGN_CENTER);
  if (two) {
    c->line2 = make_label(root, small, pal().muted, 8, y0 + lh, w - 16,
                          LV_TEXT_ALIGN_CENTER);
  }
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) {
        auto* c = static_cast<Clock*>(lv_event_get_user_data(e));
        if (c->timer) lv_timer_delete(c->timer);
        delete c;
      },
      LV_EVENT_DELETE, c);
  if (!c->line1 || (two && !c->line2)) {
    lv_obj_delete(root);
    *err = "clock: out of memory";
    return nullptr;
  }
  // Four times a second, so the seconds turn within a quarter of one.
  c->timer = lv_timer_create(
      [](lv_timer_t* t) { clock_show(static_cast<Clock*>(lv_timer_get_user_data(t))); },
      250, c);
  clock_show(c);
  return root;
}

// ---- horizon ---------------------------------------------------------------

struct Horizon {
  float roll = kNoReading;
  float pitch = kNoReading;
  float range = 20.f;  // degrees from the middle to the top edge
  char caption[32] = {};
  uint32_t fg = 0;
};

struct Pt { float x, y; };

void paint_horizon(const Pen& p, const Horizon& hz, float w, float h) {
  const bool nt = night();
  const bool dark = pal().mode == theme::Mode::Dark;
  const uint32_t sky = nt ? pal().tile : dark ? 0x1f4e79 : 0x4a90c8;
  const uint32_t ground = nt ? pal().track : dark ? 0x5a4430 : 0x8a6a45;
  const uint32_t ink = nt ? pal().fg : hz.fg;
  const uint32_t mark = nt ? pal().fg : 0xffc400;
  const float cx = w / 2, cy = h / 2;
  const float m = std::min(w, h);

  // One rectangle and one triangle: a fan of triangles would show its
  // anti-aliased seams.
  lv_draw_rect_dsc_t bg;
  lv_draw_rect_dsc_init(&bg);
  bg.bg_color = lv_color_hex(sky);
  const lv_area_t all = {(int32_t)p.X(0), (int32_t)p.Y(0),
                         (int32_t)lroundf(p.X(w)) - 1, (int32_t)lroundf(p.Y(h)) - 1};
  lv_draw_rect(p.layer, &bg, &all);
  if (!has_reading(hz.roll) || !has_reading(hz.pitch)) {
    p.text(cx, cy, kDash, &jlp_font_28, ink);
    if (hz.caption[0]) p.text(10, 14, hz.caption, &jlp_font_14, ink, Align::Left);
    return;
  }
  const float roll = hz.roll * kDeg, pitch = hz.pitch * kDeg;
  // Roll to starboard turns the horizon the other way on screen.
  const float r = roll / kDeg;
  const Pt d = {cosf(r), -sinf(r)};
  const Pt nv = {sinf(r), cosf(r)};  // towards the ground
  const float ppd = (h / 2) / hz.range;
  const float off = std::clamp(pitch, -hz.range * 1.2f, hz.range * 1.2f) * ppd;
  const Pt o = {cx + nv.x * off, cy + nv.y * off};
  // The ground: a triangle on the horizon, wide and deep enough to cover
  // the view whatever the attitude; the view clips it.
  const float diag = w + h;
  const float far = 4 * diag;
  p.tri(o.x - d.x * far, o.y - d.y * far, o.x + d.x * far, o.y + d.y * far,
        o.x + nv.x * far, o.y + nv.y * far, ground);
  p.line(o.x - d.x * diag, o.y - d.y * diag, o.x + d.x * diag, o.y + d.y * diag, 2, ink);

  // Pitch ladder every 5°, labelled every 10°.
  for (int k = -30; k <= 30; k += 5) {
    if (k == 0 || fabsf((float)k) > hz.range) continue;
    const Pt q = {o.x - nv.x * k * ppd, o.y - nv.y * k * ppd};
    if (q.x < 0 || q.x > w || q.y < 6 || q.y > h - 6) continue;
    const float half = (k % 10 == 0 ? 0.16f : 0.08f) * m;
    p.line(q.x - d.x * half, q.y - d.y * half, q.x + d.x * half, q.y + d.y * half, 1, ink);
    if (k % 10 == 0) {
      char t[8];
      snprintf(t, sizeof t, "%d", abs(k));
      p.text(q.x + d.x * (half + 12), q.y + d.y * (half + 12), t, &jlp_font_14, ink);
    }
  }

  // Roll scale along the top, and the pointer that turns with the horizon.
  const float rr = m / 2 - 8;
  for (int a : {-60, -45, -30, -20, -10, 0, 10, 20, 30, 45, 60}) {
    const bool major = a % 30 == 0;
    p.radial(cx, cy, rr - (major ? 10 : 6), rr, (float)a, major ? 2 : 1, ink);
  }
  p.pointer(cx, cy, rr - 11, -roll, 10, 6, mark);

  // The boat, fixed in the middle.
  const float wing = 0.2f * m, gap = 0.07f * m;
  p.line(cx - wing, cy, cx - gap, cy, 4, mark, true);
  p.line(cx + gap, cy, cx + wing, cy, 4, mark, true);
  p.disc(cx, cy, 3, mark);

  char t[24];
  snprintf(t, sizeof t, "%d\xC2\xB0 %s", (int)lroundf(fabsf(roll)),
           roll >= 0.5f ? "stbd" : roll <= -0.5f ? "port" : "");
  p.text(10, h - 14, t, &jlp_font_14, ink, Align::Left);
  snprintf(t, sizeof t, "%+d\xC2\xB0", (int)lroundf(pitch));
  p.text(w - 10, h - 14, t, &jlp_font_14, ink, Align::Right);
  if (hz.caption[0]) p.text(10, 14, hz.caption, &jlp_font_14, ink, Align::Left);
}

void horizon_draw(lv_event_t* e) {
  lv_obj_t* obj = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
  const auto* hz = static_cast<const Horizon*>(lv_event_get_user_data(e));
  lv_area_t a;
  lv_obj_get_coords(obj, &a);
  const float k = scale::g_factor;
  const Pen p{lv_event_get_layer(e), (float)a.x1, (float)a.y1, k};
  paint_horizon(p, *hz, lv_area_get_width(&a) / k, lv_area_get_height(&a) / k);
}

constexpr const char* kAttitude = "navigation.attitude";

lv_obj_t* build_horizon(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  lv_subject_t* sr = ctx.reg.get_or_create_field(kAttitude, "roll");
  lv_subject_t* sp = ctx.reg.get_or_create_field(kAttitude, "pitch");
  if (!sr || !sp) {
    *err = std::string("kind conflict on ") + kAttitude;
    return nullptr;
  }
  ctx.live_paths.insert(field_key(kAttitude, "roll"));
  ctx.live_paths.insert(field_key(kAttitude, "pitch"));
  const TileColors c = parse_tile_colors(spec);
  const int w = std::max(spec["w"] | 220, 100);
  const int h = std::max(spec["h"] | 220, 100);
  lv_obj_t* root = make_tile(ctx, spec, c.bg, w, h);
  if (!root) { *err = "horizon: out of memory"; return nullptr; }
  // Drawn on a view inside the border, so the card's clip_corner rounds
  // the picture and the border stays on top, as on the chart.
  lv_obj_set_style_clip_corner(root, true, LV_PART_MAIN);
  lv_obj_t* view = lv_obj_create(root);
  if (!view) {
    lv_obj_delete(root);
    *err = "horizon: out of memory";
    return nullptr;
  }
  lv_obj_remove_style_all(view);
  lv_obj_set_pos(view, px(1), px(1));
  lv_obj_set_size(view, px(w - 2), px(h - 2));
  lv_obj_set_clickable(view, false);
  lv_obj_set_scrollable(view, false);
  auto* hz = new Horizon{};
  hz->range = std::clamp(spec["pitch_range"] | 20.f, 5.f, 45.f);
  hz->fg = c.fg_explicit ? c.fg : 0xffffff;
  snprintf(hz->caption, sizeof hz->caption, "%s", spec["label"] | "");
  lv_obj_add_event_cb(view, horizon_draw, LV_EVENT_DRAW_MAIN_END, hz);
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) { delete static_cast<Horizon*>(lv_event_get_user_data(e)); },
      LV_EVENT_DELETE, hz);
  lv_subject_add_observer_obj(
      sr,
      [](lv_observer_t* o, lv_subject_t* s) {
        auto* hz = static_cast<Horizon*>(lv_observer_get_user_data(o));
        hz->roll = lv_subject_get_float(s);
        lv_obj_invalidate(lv_observer_get_target_obj(o));
      },
      root, hz);
  lv_subject_add_observer_obj(
      sp,
      [](lv_observer_t* o, lv_subject_t* s) {
        auto* hz = static_cast<Horizon*>(lv_observer_get_user_data(o));
        hz->pitch = lv_subject_get_float(s);
        lv_obj_invalidate(lv_observer_get_target_obj(o));
      },
      root, hz);
  return root;
}

// ---- select ----------------------------------------------------------------

constexpr int kMaxOptions = 6;

enum class VType : uint8_t { Str, Bool, Int, Float };

struct Select;

struct Option {
  Select* owner = nullptr;
  lv_obj_t* btn = nullptr;
  VType type = VType::Str;
  std::string s;
  double num = 0;
  bool b = false;
};

struct Select {
  std::string path;
  Option opt[kMaxOptions];
  int n = 0;
  int lit = -2;  // what is painted; -2 forces the first paint
};

// A float option as a PUT sends it: put_float() writes a float with six
// significant digits. The echo is compared in the same form, so "0.3" and
// a float's "0.300000012" both match an option of 0.3.
void float_text(double v, char* t, size_t n) {
  if (v == 0) v = 0;  // -0 reads "-0", its echo "0"
  snprintf(t, n, "%.6g", (double)(float)v);
}

// Whether `v` is what ArduinoJson reads from a number written with at most
// six significant digits. Its parser keeps a short decimal as a float and
// may land a step off the nearest one (0.9 as 0.900000036), so each
// six-digit candidate goes through the same parser and must come out as
// exactly `v`; trailing zeros as written ("0.30") are tried too, as the
// parser reads those differently. A seventh digit no float can tell apart
// (8.000001) still differs from every candidate.
bool six_digits(double v) {
  if (v == 0) return true;
  const char* sign = v < 0 ? "-" : "";
  const double a = fabs(v);
  for (int p = 1; p <= 6; p++) {
    char t[40];
    snprintf(t, sizeof t, "%.*e", p - 1, a);
    // "d.ddddde±xx": the digits, then the decimal exponent.
    char* e = strchr(t, 'e');
    if (!e) continue;
    const int exp10 = atoi(e + 1) - (p - 1);
    unsigned long long m = 0;
    for (const char* c = t; c < e; c++) {
      if (*c >= '0' && *c <= '9') m = m * 10 + (unsigned long long)(*c - '0');
    }
    for (int z = 0; z <= 12; z++) {
      char cand[48];
      snprintf(cand, sizeof cand, "%s%llue%d", sign, m, exp10 - z);
      JsonDocument d;
      if (deserializeJson(d, cand) == DeserializationError::Ok &&
          d.as<double>() == v) {
        return true;
      }
      m *= 10;
    }
  }
  return false;
}

// Refuses a value the panel could not send as written, or could not tell
// from a cleared path, so a tap never sends something else than the
// layout says and every option can light.
bool read_option(JsonVariantConst v, Option* o, std::string* label,
                 std::string* err) {
  JsonVariantConst value = v;
  if (v.is<JsonObjectConst>()) {
    value = v["value"];
    *label = v["label"] | "";
  }
  if (value.is<bool>()) {
    o->type = VType::Bool;
    o->b = value.as<bool>();
    if (label->empty()) *label = o->b ? "On" : "Off";
  } else if (value.is<long long>()) {
    const long long n = value.as<long long>();
    if (n < INT32_MIN || n > INT32_MAX) {
      *err = "select: whole-number options fit 32 bits";
      return false;
    }
    o->type = VType::Int;
    o->num = (double)n;
    if (label->empty()) *label = std::to_string(value.as<long long>());
  } else if (value.is<double>()) {
    o->type = VType::Float;
    o->num = value.as<double>();
    // The PUT sends a float as %.6g: a double past its range would go as
    // inf, one too small as 0, and a subnormal may lose digits on the way.
    const float sent = (float)o->num;
    char as_sent[24], as_written[24];
    snprintf(as_sent, sizeof as_sent, "%.6g", (double)sent);
    snprintf(as_written, sizeof as_written, "%.6g", o->num);
    if (!std::isfinite(sent) ||
        strtod(as_sent, nullptr) != strtod(as_written, nullptr)) {
      *err = "select: a number option is out of float range";
      return false;
    }
    // The PUT sends six significant digits; a seventh would be dropped.
    if (!six_digits(o->num)) {
      *err = "select: number options have at most 6 significant digits";
      return false;
    }
    if (label->empty()) {
      char t[24];
      snprintf(t, sizeof t, "%g", o->num);
      *label = t;
    }
  } else if (value.is<const char*>()) {
    o->type = VType::Str;
    o->s = value.as<const char*>();
    // The path's text reads "" before a value and "null" for a null, and
    // keeps less than its buffer, so a longer text could never light.
    if (o->s.empty() || o->s == "null") {
      *err = "select: a text option is neither empty nor \"null\"";
      return false;
    }
    if (o->s.size() >= sizeof(SubjectEntry::str_buf)) {
      *err = "select: a text option is at most 63 bytes";
      return false;
    }
    if (label->empty()) *label = o->s;
  } else {
    *err = "select: option values are strings, numbers or booleans";
    return false;
  }
  return true;
}

// The string subject carries a non-string value as its JSON text ("2",
// "true"); a cleared path reads "" or "null".
bool matches(const Option& o, const char* t) {
  if (!t || !*t || !strcmp(t, "null")) return false;
  switch (o.type) {
    case VType::Str: return o.s == t;
    case VType::Bool:
      if (!strcmp(t, "true") || !strcmp(t, "1")) return o.b;
      if (!strcmp(t, "false") || !strcmp(t, "0")) return !o.b;
      return false;
    case VType::Int:
    case VType::Float: {
      char* end = nullptr;
      const double x = strtod(t, &end);
      if (end == t || *end) return false;
      if (o.type == VType::Int) return x == o.num;
      char a[32], b[32];
      float_text(x, a, sizeof a);
      float_text(o.num, b, sizeof b);
      return strcmp(a, b) == 0;
    }
  }
  return false;
}

// The text the path holds once the server echoes an option.
std::string echo_of(const Option& o) {
  switch (o.type) {
    case VType::Str: return o.s;
    case VType::Bool: return o.b ? "true" : "false";
    case VType::Int: return std::to_string((long long)o.num);
    case VType::Float: {
      char t[32];
      float_text(o.num, t, sizeof t);
      return t;
    }
  }
  return "";
}

void select_show(Select* s, const char* t) {
  int lit = -1;
  for (int i = 0; i < s->n; i++) {
    if (matches(s->opt[i], t)) { lit = i; break; }
  }
  if (lit == s->lit) return;
  s->lit = lit;
  for (int i = 0; i < s->n; i++) paint_btn(s->opt[i].btn, i == lit);
}

void select_send(const Option& o) {
  const std::string& path = o.owner->path;
  switch (o.type) {
    case VType::Str: put_string(path, o.s); break;
    case VType::Bool: put_bool(path, o.b); break;
    case VType::Int: put_int(path, (int)o.num); break;
    case VType::Float: put_float(path, (float)o.num); break;
  }
}

lv_obj_t* build_select(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  const char* path = spec["bind"] | "";
  if (!*path) { *err = "select: bind required"; return nullptr; }
  JsonArrayConst opts = spec["options"];
  if (opts.size() < 2 || opts.size() > kMaxOptions) {
    *err = "select: 2 to 6 options";
    return nullptr;
  }
  auto* s = new Select{};
  s->path = path;
  std::string labels[kMaxOptions];
  for (JsonVariantConst v : opts) {
    Option& o = s->opt[s->n];
    if (!read_option(v, &o, &labels[s->n], err)) {
      delete s;
      return nullptr;
    }
    o.owner = s;
    s->n++;
  }
  // Two options the same echo would light (1 and true, "2" and 2) leave
  // the second one never lit.
  for (int i = 0; i < s->n; i++) {
    const std::string e = echo_of(s->opt[i]);
    for (int j = 0; j < s->n; j++) {
      if (j != i && matches(s->opt[j], e.c_str())) {
        *err = "select: options " + std::to_string(std::min(i, j) + 1) +
               " and " + std::to_string(std::max(i, j) + 1) +
               " read the same value";
        delete s;
        return nullptr;
      }
    }
  }
  lv_subject_t* sub = ctx.reg.get_or_create(path, SubjectKind::String);
  if (!sub) {
    delete s;
    *err = std::string("kind conflict on ") + path;
    return nullptr;
  }
  ctx.live_paths.insert(path);

  const TileColors c = parse_tile_colors(spec);
  const int w = std::max(spec["w"] | 320, 60 * s->n);
  const int pad = 6, gap = 6;
  // 44 px is the smallest target a wet thumb hits, under the caption.
  const int cap_h = *(spec["label"] | "") ? 24 : 0;
  const int h = std::max(spec["h"] | 80, cap_h + 2 * pad + 44);
  lv_obj_t* root = make_tile(ctx, spec, c.bg, w, h);
  if (!root) {
    delete s;
    *err = "select: out of memory";
    return nullptr;
  }
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) { delete static_cast<Select*>(lv_event_get_user_data(e)); },
      LV_EVENT_DELETE, s);
  const int top = add_caption(root, spec, w);
  const int bh = std::max(44, h - top - 2 * pad);
  const int bw = (w - 2 * pad - (s->n - 1) * gap) / s->n;
  const int size = bh >= 56 && bw >= 90 ? 20 : 16;
  for (int i = 0; i < s->n; i++) {
    lv_obj_t* b = make_btn(root, pad + i * (bw + gap), top + pad, bw, bh, size);
    if (!b) {
      lv_obj_delete(root);
      *err = "select: out of memory";
      return nullptr;
    }
    lv_label_set_text(btn_label(b), labels[i].c_str());
    lv_obj_center(btn_label(b));
    s->opt[i].btn = b;
    // No optimistic latch: the button lights when the server echoes it.
    lv_obj_add_event_cb(
        b,
        [](lv_event_t* e) {
          select_send(*static_cast<const Option*>(lv_event_get_user_data(e)));
        },
        LV_EVENT_CLICKED, &s->opt[i]);
  }
  lv_subject_add_observer_obj(
      sub,
      [](lv_observer_t* o, lv_subject_t* sj) {
        select_show(static_cast<Select*>(lv_observer_get_user_data(o)),
                    lv_subject_get_string(sj));
      },
      root, s);
  return root;
}

// ---- timer -----------------------------------------------------------------

// Kept apart from the widget, so a layout push, a theme change or a rescale
// during a start sequence does not stop the count.
struct TimerState {
  bool running = false;
  uint32_t zero_tick = 0;  // lv_tick at zero, while running
  int32_t remain = 0;      // ms to zero while stopped; negative after it
};

std::unordered_map<std::string, TimerState>& timer_states() {
  static std::unordered_map<std::string, TimerState> m;
  return m;
}

struct Timer {
  TimerState* st = nullptr;
  int32_t full = 0;
  lv_obj_t* digits = nullptr;
  lv_obj_t* start = nullptr;
  lv_timer_t* tick = nullptr;
  uint32_t fg = 0;
};

int32_t timer_remain(const TimerState& st) {
  return st.running ? (int32_t)(st.zero_tick - lv_tick_get()) : st.remain;
}

void timer_show(Timer* t) {
  const int32_t rem = timer_remain(*t->st);
  char buf[16];
  // Up to zero the display rounds up, so it reads 0:00 only at the gun.
  const long secs = rem > 0 ? (rem + 999) / 1000 : (long)(-(int64_t)rem / 1000);
  const char* sign = rem > 0 ? "" : "+";
  if (secs >= 3600) {
    snprintf(buf, sizeof buf, "%s%ld:%02ld:%02ld", sign, secs / 3600, secs / 60 % 60,
             secs % 60);
  } else {
    snprintf(buf, sizeof buf, "%s%ld:%02ld", sign, secs / 60, secs % 60);
  }
  set_text(t->digits, buf);
  const uint32_t col = rem <= 0 && t->st->running ? pal().zone[0]
                       : rem > 0 && rem <= 10000  ? pal().zone[3]
                       : rem > 0 && rem <= 60000  ? pal().zone[2]
                                                  : t->fg;
  lv_obj_set_style_text_color(t->digits, lv_color_hex(col), LV_PART_MAIN);
  set_text(btn_label(t->start), t->st->running ? "Pause" : "Start");
  paint_btn(t->start, t->st->running);
}

enum class TAct : uint8_t { StartPause, Sync, Reset };

void timer_act(Timer* t, TAct a) {
  TimerState& st = *t->st;
  const uint32_t now = lv_tick_get();
  switch (a) {
    case TAct::StartPause:
      if (st.running) {
        st.remain = (int32_t)(st.zero_tick - now);
        st.running = false;
      } else {
        st.zero_tick = now + (uint32_t)st.remain;
        st.running = true;
      }
      break;
    case TAct::Sync: {
      // To the nearest whole minute, as on a race watch at the minute gun.
      const int32_t rem = timer_remain(st);
      const int32_t to = (int32_t)lround(rem / 60000.0) * 60000;
      if (st.running) st.zero_tick = now + (uint32_t)to;
      else st.remain = to;
      break;
    }
    case TAct::Reset:
      st.running = false;
      st.remain = t->full;
      break;
  }
  timer_show(t);
}

struct TimerBtn {
  Timer* t;
  TAct a;
};

lv_obj_t* build_timer(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  const int minutes = std::clamp(spec["minutes"] | 5, 1, 60);
  const std::string key = std::string(spec["id"] | "") + "|" + std::to_string(minutes);
  const TileColors c = parse_tile_colors(spec);
  const int w = std::max(spec["w"] | 260, 180);
  const int h = std::max(spec["h"] | 160, 120);
  lv_obj_t* root = make_tile(ctx, spec, c.bg, w, h);
  if (!root) { *err = "timer: out of memory"; return nullptr; }
  auto& states = timer_states();
  auto it = states.find(key);
  if (it == states.end()) {
    it = states.emplace(key, TimerState{false, 0, minutes * 60000}).first;
  }
  auto* t = new Timer{};
  t->st = &it->second;
  t->full = minutes * 60000;
  t->fg = c.fg;
  auto* btns = new TimerBtn[3]{{t, TAct::StartPause}, {t, TAct::Sync}, {t, TAct::Reset}};
  struct Owned {
    Timer* t;
    TimerBtn* b;
  };
  auto* own = new Owned{t, btns};
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) {
        auto* o = static_cast<Owned*>(lv_event_get_user_data(e));
        if (o->t->tick) lv_timer_delete(o->t->tick);
        delete[] o->b;
        delete o->t;
        delete o;
      },
      LV_EVENT_DELETE, own);

  const int top = add_caption(root, spec, w);
  const int pad = 8, gap = 6;
  const int bh = h >= 180 ? 52 : 44;
  const int rows_top = h - pad - bh;
  const int avail = rows_top - top - 4;
  const int size = fit_size("+00:00", 1, w - 16, avail);
  t->digits = make_label(root, size, c.fg, 8, top + std::max(0, (avail - line_h(size)) / 2),
                         w - 16, LV_TEXT_ALIGN_CENTER);
  const int bw = (w - 2 * pad - 2 * gap) / 3;
  static const char* names[3] = {"Start", "Sync", "Reset"};
  bool built = t->digits != nullptr;
  for (int i = 0; i < 3 && built; i++) {
    lv_obj_t* b = make_btn(root, pad + i * (bw + gap), rows_top, bw, bh, bw >= 90 ? 20 : 16);
    if (!b) { built = false; break; }
    lv_label_set_text(btn_label(b), names[i]);
    lv_obj_center(btn_label(b));
    if (i == 0) t->start = b;
    lv_obj_add_event_cb(
        b,
        [](lv_event_t* e) {
          auto* tb = static_cast<TimerBtn*>(lv_event_get_user_data(e));
          timer_act(tb->t, tb->a);
        },
        LV_EVENT_CLICKED, &btns[i]);
  }
  if (!built) {
    lv_obj_delete(root);
    *err = "timer: out of memory";
    return nullptr;
  }
  t->tick = lv_timer_create(
      [](lv_timer_t* tm) { timer_show(static_cast<Timer*>(lv_timer_get_user_data(tm))); },
      200, t);
  timer_show(t);
  return root;
}

// ---- alert -----------------------------------------------------------------

struct Alert {
  std::string note;  // the path after "notifications."
  lv_obj_t* root = nullptr;
  lv_obj_t* cap = nullptr;
  lv_obj_t* state = nullptr;
  lv_obj_t* msg = nullptr;
  uint32_t bg = 0, fg = 0;
  NotificationsRegistry::ObserverToken token = 0;
  bool has_token = false;
};

int note_level(NotState s) {
  switch (s) {
    case NotState::Alert: return 1;
    case NotState::Warn: return 2;
    case NotState::Alarm: return 3;
    case NotState::Emergency: return 4;
    case NotState::Nominal:
    case NotState::Normal: break;
  }
  return 0;
}

void alert_show(Alert* a) {
  // snapshot(), not find(): the browser build's registry offers only that.
  // Cleared ones included, so a known normal reads OK, an unknown path a dash.
  std::string message;
  int lvl = -1;
  for (const Notification& n : notifications().snapshot(true)) {
    if (n.path == a->note) {
      lvl = note_level(n.state);
      message = n.message;
      break;
    }
  }
  static const char* const names[5] = {"OK", "ALERT", "WARN", "ALARM", "EMERGENCY"};
  const uint32_t fill = lvl >= 1 ? theme::state_color(lvl) : a->bg;
  const uint32_t ink = lvl >= 1 ? theme::ink_on(fill) : a->fg;
  lv_obj_set_style_bg_color(a->root, lv_color_hex(fill), LV_PART_MAIN);
  set_text(a->state, lvl < 0 ? kDash : names[lvl]);
  lv_obj_set_style_text_color(
      a->state, lv_color_hex(lvl == 0 && !night() ? pal().zone[0] : ink), LV_PART_MAIN);
  if (a->msg) {
    set_text(a->msg, lvl >= 1 ? message.c_str() : "");
    lv_obj_set_style_text_color(a->msg, lv_color_hex(ink), LV_PART_MAIN);
  }
  if (a->cap) {
    lv_obj_set_style_text_color(a->cap, lv_color_hex(lvl >= 1 ? ink : pal().muted),
                                LV_PART_MAIN);
  }
}

lv_obj_t* build_alert(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  const char* path = spec["bind"] | "";
  const size_t plen = strlen(kNotePrefix);
  if (strncmp(path, kNotePrefix, plen) != 0 || !path[plen]) {
    *err = "alert: bind a notifications.* path";
    return nullptr;
  }
  const TileColors c = parse_tile_colors(spec);
  const int w = std::max(spec["w"] | 220, 100);
  const int h = std::max(spec["h"] | 110, 56);
  lv_obj_t* root = make_tile(ctx, spec, c.bg, w, h);
  if (!root) { *err = "alert: out of memory"; return nullptr; }
  auto* a = new Alert{};
  a->root = root;
  a->note = path + plen;
  a->bg = c.bg;
  a->fg = c.fg;
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) {
        auto* a = static_cast<Alert*>(lv_event_get_user_data(e));
        if (a->has_token) notifications().off_change(a->token);
        delete a;
      },
      LV_EVENT_DELETE, a);
  const char* cap = spec["label"] | "";
  a->cap = make_label(root, 14, pal().muted, 10, 6, w - 20);
  if (a->cap) lv_label_set_text(a->cap, *cap ? cap : a->note.c_str());
  const int top = 24;
  const bool roomy = h >= 90;
  const int msg_h = roomy ? line_h(14) + 6 : 0;
  const int avail = h - top - msg_h - 4;
  const int size = fit_size("EMERGENCY", 1, w - 16, avail);
  const int lh = line_h(size);
  const int sy = top + std::max(0, (avail - lh) / 2);
  a->state = make_label(root, size, c.fg, 8, sy, w - 16, LV_TEXT_ALIGN_CENTER);
  if (roomy) a->msg = make_label(root, 14, c.fg, 8, h - msg_h, w - 16, LV_TEXT_ALIGN_CENTER);
  if (!a->cap || !a->state || (roomy && !a->msg)) {
    lv_obj_delete(root);
    *err = "alert: out of memory";
    return nullptr;
  }
  alert_show(a);
  a->token = notifications().on_change([a]() { alert_show(a); });
  a->has_token = true;
  return root;
}

// ---- shared ----------------------------------------------------------------

enum class Kind : uint8_t { Position, Clock, Horizon, Select, Timer, Alert };

bool kind_of(const char* type, Kind* k) {
  if (!type) return false;
  static const struct {
    const char* name;
    Kind k;
  } kinds[] = {{"position", Kind::Position}, {"clock", Kind::Clock},
               {"horizon", Kind::Horizon},   {"select", Kind::Select},
               {"timer", Kind::Timer},       {"alert", Kind::Alert}};
  for (const auto& e : kinds) {
    if (!strcmp(type, e.name)) {
      *k = e.k;
      return true;
    }
  }
  return false;
}

}  // namespace

lv_obj_t* build_info_widget(BuildCtx& ctx, JsonObjectConst spec,
                            std::string* err) {
  const char* type = spec["type"] | "";
  Kind k;
  if (!kind_of(type, &k)) {
    *err = std::string("not an info widget: ") + type;
    return nullptr;
  }
  switch (k) {
    case Kind::Position: return build_position(ctx, spec, err);
    case Kind::Clock: return build_clock(ctx, spec, err);
    case Kind::Horizon: return build_horizon(ctx, spec, err);
    case Kind::Select: return build_select(ctx, spec, err);
    case Kind::Timer: return build_timer(ctx, spec, err);
    case Kind::Alert: return build_alert(ctx, spec, err);
  }
  return nullptr;
}

bool info_widget_paths(const char* type, JsonObjectConst spec,
                       std::vector<std::pair<std::string, SubjectKind>>* out) {
  Kind k;
  if (!kind_of(type, &k)) return false;
  switch (k) {
    case Kind::Position: {
      const std::string p = pos_bind(spec);
      out->emplace_back(field_key(p, "latitude"), SubjectKind::Float);
      out->emplace_back(field_key(p, "longitude"), SubjectKind::Float);
      break;
    }
    case Kind::Horizon:
      out->emplace_back(field_key(kAttitude, "roll"), SubjectKind::Float);
      out->emplace_back(field_key(kAttitude, "pitch"), SubjectKind::Float);
      break;
    case Kind::Select: {
      const char* b = spec["bind"] | "";
      if (*b) out->emplace_back(b, SubjectKind::String);
      break;
    }
    case Kind::Clock:
    case Kind::Timer:
    case Kind::Alert: break;
  }
  return true;
}

}  // namespace jlp
