// SPDX-License-Identifier: Apache-2.0
#include "chart_widget.h"

#include <math.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>

#include "../chart_source.h"
#include "../scale.h"
#include "../subject_registry.h"
#include "../theme.h"

// Defaults for a build without the panel's tile source (the browser
// renderer): no tiles and no targets, so the widget draws its overlays on a
// plain background. The panel's net/chart_source.cpp overrides them.
namespace jlp::chart {
__attribute__((weak)) const lv_image_dsc_t* tile(const TileId&) {
  return nullptr;
}
__attribute__((weak)) const std::vector<Target>& targets() {
  static const std::vector<Target> none;
  return none;
}
__attribute__((weak)) void want_targets(const void*, float) {}
__attribute__((weak)) void set_change_listener(void (*)()) {}
}  // namespace jlp::chart

namespace jlp {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kMinZoom = 3, kMaxZoom = 18;
// Course vectors show where a vessel will be in six minutes.
constexpr float kVectorS = 360.f;
constexpr double kEquator = 40075016.686;
constexpr float kNm = 1852.f;

enum Slot { kLat, kLon, kCog, kSog, kHdg, kSlots };

struct Source {
  const char* path;
  const char* field;
  int slot;
};

constexpr Source kSources[] = {
    {"navigation.position", "latitude", kLat},
    {"navigation.position", "longitude", kLon},
    {"navigation.courseOverGroundTrue", nullptr, kCog},
    {"navigation.speedOverGround", nullptr, kSog},
    {"navigation.headingTrue", nullptr, kHdg},
};

struct Chart {
  float v[kSlots];
  char chart[32] = "auto";
  int zoom = 14;
  bool ais = true;
  float range_m = 6 * kNm;
  uint32_t bg = 0;
  uint32_t fg = 0;
  bool fg_explicit = false;
  char caption[32] = "";
  std::string id;
};

struct Colors {
  uint32_t bg;
  uint32_t fg;
  bool fg_explicit;
};

Colors parse_colors(JsonObjectConst spec) {
  Colors c{theme::palette().screen, theme::palette().accent, false};
  parse_hex_color(spec["bg_color"] | (const char*)nullptr, &c.bg);
  c.fg_explicit = parse_hex_color(spec["fg_color"] | (const char*)nullptr, &c.fg);
  return c;
}

// The zoom the helm picked, per screen and widget id, so a theme change at dusk or a
// layout refresh does not throw it back to the layout's zoom.
std::map<std::string, int>& zoom_memory() {
  static std::map<std::string, int> zooms;
  return zooms;
}

std::set<lv_obj_t*>& live() {
  static std::set<lv_obj_t*> objs;
  return objs;
}

void redraw_all() {
  for (lv_obj_t* o : live()) lv_obj_invalidate(o);
}

chart::Theme theme_now() {
  switch (theme::palette().mode) {
    case theme::Mode::Night: return chart::Theme::Night;
    case theme::Mode::Dark: return chart::Theme::Dark;
    default: return chart::Theme::Day;
  }
}

double world_size(int z) { return (double)chart::kTileSize * (double)(1u << z); }

// Web Mercator, in pixels of the whole world at zoom z.
double world_x(double lon, int z) { return (lon + 180.0) / 360.0 * world_size(z); }

double world_y(double lat, int z) {
  lat = std::clamp(lat, -85.05112878, 85.05112878);
  const double r = lat * kPi / 180.0;
  return (1.0 - log(tan(r) + 1.0 / cos(r)) / kPi) / 2.0 * world_size(z);
}

double metres_per_px(double lat, int z) {
  return kEquator * cos(lat * kPi / 180.0) / world_size(z);
}

bool valid(const Chart& c) {
  return has_reading(c.v[kLat]) && has_reading(c.v[kLon]) &&
         fabsf(c.v[kLat]) <= 90.f && fabsf(c.v[kLon]) <= 180.f;
}

// Course in radians true for a vessel: heading when known, else COG.
float bearing_of(float heading, float cog) {
  if (!std::isnan(heading) && has_reading(heading)) return heading;
  if (!std::isnan(cog) && has_reading(cog)) return cog;
  return NAN;
}

void line(lv_layer_t* layer, float x1, float y1, float x2, float y2, int w,
          uint32_t c, bool dashed = false) {
  lv_draw_line_dsc_t d;
  lv_draw_line_dsc_init(&d);
  d.p1.x = x1;
  d.p1.y = y1;
  d.p2.x = x2;
  d.p2.y = y2;
  d.width = w;
  d.color = lv_color_hex(c);
  d.round_start = d.round_end = 1;
  if (dashed) {
    d.dash_width = px(6);
    d.dash_gap = px(4);
  }
  lv_draw_line(layer, &d);
}

void tri(lv_layer_t* layer, const float (&p)[6], uint32_t c) {
  lv_draw_triangle_dsc_t d;
  lv_draw_triangle_dsc_init(&d);
  for (int i = 0; i < 3; i++) {
    d.p[i].x = p[2 * i];
    d.p[i].y = p[2 * i + 1];
  }
  d.color = lv_color_hex(c);
  lv_draw_triangle(layer, &d);
}

// A vessel mark: a slim triangle pointing along `rad`, `len` long. Hollow
// marks (lost targets) are drawn as an outline.
void vessel(lv_layer_t* layer, float x, float y, float rad, float len,
            uint32_t fill, uint32_t rim, bool hollow) {
  const float s = sinf(rad), c = cosf(rad);
  // Tip ahead, two corners behind; local (along, across) to screen.
  auto at = [&](float along, float across, float* ox, float* oy) {
    *ox = x + along * s + across * c;
    *oy = y - along * c + across * s;
  };
  float p[6];
  at(len * 0.6f, 0.f, &p[0], &p[1]);
  at(-len * 0.4f, -len * 0.32f, &p[2], &p[3]);
  at(-len * 0.4f, len * 0.32f, &p[4], &p[5]);
  if (!hollow) tri(layer, p, fill);
  const int w = px(hollow ? 2 : 1);
  line(layer, p[0], p[1], p[2], p[3], w, rim);
  line(layer, p[2], p[3], p[4], p[5], w, rim);
  line(layer, p[4], p[5], p[0], p[1], w, rim);
}

void disc(lv_layer_t* layer, float x, float y, float r, uint32_t fill,
          uint32_t rim) {
  lv_draw_rect_dsc_t d;
  lv_draw_rect_dsc_init(&d);
  d.radius = LV_RADIUS_CIRCLE;
  d.bg_color = lv_color_hex(fill);
  d.border_color = lv_color_hex(rim);
  d.border_width = px(1);
  lv_area_t a = {(int32_t)lroundf(x - r), (int32_t)lroundf(y - r),
                 (int32_t)lroundf(x + r), (int32_t)lroundf(y + r)};
  lv_draw_rect(layer, &d, &a);
}

void text(lv_layer_t* layer, float cx, float cy, const char* s,
          const lv_font_t* f, uint32_t c) {
  lv_point_t sz;
  lv_text_get_size(&sz, s, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
  lv_draw_label_dsc_t d;
  lv_draw_label_dsc_init(&d);
  d.text = s;
  d.text_local = 1;  // `s` is a stack buffer; the draw task runs later
  d.font = f;
  d.color = lv_color_hex(c);
  lv_area_t a;
  a.x1 = (int32_t)lroundf(cx - sz.x / 2.f);
  a.y1 = (int32_t)lroundf(cy - sz.y / 2.f);
  a.x2 = a.x1 + sz.x;
  a.y2 = a.y1 + sz.y;
  lv_draw_label(layer, &d, &a);
}

// The zoom buttons: two discs in the bottom right corner, in widget-local
// pixels. Both draw and touch use them.
struct Buttons {
  float r, plus_x, plus_y, minus_x, minus_y;
};

Buttons buttons(int32_t w, int32_t h) {
  const float r = (float)px(22);
  const float m = (float)px(10);
  return Buttons{r, w - m - r, h - m - 3 * r - px(8), w - m - r, h - m - r};
}

uint32_t target_color(const chart::Target& t) {
  const theme::Palette& p = theme::palette();
  if (t.lost) return p.muted;
  if (t.danger == chart::Danger::Alarm) return p.zone[3];
  if (t.danger == chart::Danger::Warn) return p.zone[2];
  return p.fg;
}

void paint(lv_layer_t* layer, const lv_area_t& a, const Chart& c) {
  const theme::Palette& pal = theme::palette();
  const int32_t w = lv_area_get_width(&a), h = lv_area_get_height(&a);
  const Buttons b = buttons(w, h);

  if (!valid(c)) {
    text(layer, a.x1 + w / 2.f, a.y1 + h / 2.f, "No position",
         font(20), pal.muted);
  } else {
    const int z = c.zoom;
    const double lat = c.v[kLat], lon = c.v[kLon];
    const double cx = world_x(lon, z), cy = world_y(lat, z);
    const double left = cx - w / 2.0, top = cy - h / 2.0;
    const uint32_t n = 1u << z;
    const int64_t tx0 = (int64_t)floor(left / chart::kTileSize);
    const int64_t ty0 = (int64_t)floor(top / chart::kTileSize);
    const int64_t tx1 = (int64_t)floor((left + w - 1) / chart::kTileSize);
    const int64_t ty1 = (int64_t)floor((top + h - 1) / chart::kTileSize);
    chart::TileId id = {};
    snprintf(id.chart, sizeof id.chart, "%s", c.chart);
    id.theme = theme_now();
    id.z = (uint8_t)z;
    for (int64_t ty = ty0; ty <= ty1; ty++) {
      if (ty < 0 || ty >= (int64_t)n) continue;
      for (int64_t tx = tx0; tx <= tx1; tx++) {
        id.x = (uint32_t)(((tx % n) + n) % n);
        id.y = (uint32_t)ty;
        const lv_image_dsc_t* img = chart::tile(id);
        if (!img) continue;
        lv_draw_image_dsc_t d;
        lv_draw_image_dsc_init(&d);
        d.src = img;
        lv_area_t ta;
        ta.x1 = a.x1 + (int32_t)lround(tx * (double)chart::kTileSize - left);
        ta.y1 = a.y1 + (int32_t)lround(ty * (double)chart::kTileSize - top);
        ta.x2 = ta.x1 + chart::kTileSize - 1;
        ta.y2 = ta.y1 + chart::kTileSize - 1;
        lv_draw_image(layer, &d, &ta);
      }
    }

    const double mpp = metres_per_px(lat, z);
    auto screen = [&](double tlat, double tlon, float* x, float* y) {
      double dx = world_x(tlon, z) - cx;
      const double ws = world_size(z);
      if (dx > ws / 2) dx -= ws;  // across the antimeridian
      if (dx < -ws / 2) dx += ws;
      *x = a.x1 + w / 2.f + (float)dx;
      *y = a.y1 + h / 2.f + (float)(world_y(tlat, z) - cy);
    };

    if (c.ais) {
      // Least dangerous first, so an alarm is drawn on top.
      const std::vector<chart::Target>& ts = chart::targets();
      for (auto it = ts.rbegin(); it != ts.rend(); ++it) {
        const chart::Target& t = *it;
        float x, y;
        screen(t.latitude, t.longitude, &x, &y);
        const float margin = (float)px(40);
        if (x < a.x1 - margin || x > a.x2 + margin || y < a.y1 - margin ||
            y > a.y2 + margin) {
          continue;
        }
        const uint32_t col = target_color(t);
        const float rad = bearing_of(t.heading, t.cog);
        if (!t.lost && !std::isnan(t.cog) && !std::isnan(t.sog) && t.sog > 0.2f) {
          const float len = std::min((float)(t.sog * kVectorS / mpp), (float)(w + h));
          line(layer, x, y, x + len * sinf(t.cog), y - len * cosf(t.cog),
               px(2), col, true);
        }
        if (std::isnan(rad)) {
          disc(layer, x, y, px(5), t.lost ? pal.tile : col, col);
        } else {
          vessel(layer, x, y, rad, px(20), col, col, t.lost);
        }
      }
    }

    // Drawn after the targets, so a target never hides the own vessel.
    const float bx = a.x1 + w / 2.f, by = a.y1 + h / 2.f;
    const uint32_t own = c.fg_explicit ? c.fg : pal.accent;
    const float cog = c.v[kCog], sog = c.v[kSog];
    if (has_reading(cog) && has_reading(sog) && sog > 0.2f) {
      const float len = std::min((float)(sog * kVectorS / mpp), (float)(w + h));
      line(layer, bx, by, bx + len * sinf(cog), by - len * cosf(cog), px(3),
           own);
    }
    const float rad = bearing_of(c.v[kHdg], c.v[kCog]);
    if (std::isnan(rad)) {
      disc(layer, bx, by, px(7), own, pal.fg);
    } else {
      vessel(layer, bx, by, rad, px(28), own, pal.fg, false);
    }
  }

  for (int i = 0; i < 2; i++) {
    const float x = a.x1 + (i ? b.minus_x : b.plus_x);
    const float y = a.y1 + (i ? b.minus_y : b.plus_y);
    disc(layer, x, y, b.r, pal.tile, pal.edge);
    const float arm = b.r * 0.45f;
    line(layer, x - arm, y, x + arm, y, px(3), pal.fg);
    if (!i) line(layer, x, y - arm, x, y + arm, px(3), pal.fg);
  }
  char buf[48];
  if (c.caption[0]) {
    snprintf(buf, sizeof buf, "%s  z%d", c.caption, c.zoom);
  } else {
    snprintf(buf, sizeof buf, "z%d", c.zoom);
  }
  const lv_font_t* f = font(14);
  lv_point_t sz;
  lv_text_get_size(&sz, buf, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
  const float tx = a.x1 + px(10) + sz.x / 2.f, ty = a.y1 + px(10) + sz.y / 2.f;
  lv_draw_rect_dsc_t bgd;
  lv_draw_rect_dsc_init(&bgd);
  bgd.bg_color = lv_color_hex(pal.tile);
  bgd.bg_opa = LV_OPA_80;
  bgd.radius = px(4);
  lv_area_t ba = {a.x1 + px(4), a.y1 + px(4), a.x1 + px(16) + sz.x,
                  a.y1 + px(16) + sz.y};
  lv_draw_rect(layer, &bgd, &ba);
  text(layer, tx, ty, buf, f, pal.fg);
}

// Draws on the inner view, a child inside the card's border: the card's
// clip_corner then rounds the tiles' corners and the border stays on top.
void on_draw(lv_event_t* e) {
  lv_obj_t* view = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
  lv_obj_t* card = lv_obj_get_parent(view);
  const auto* c = card ? static_cast<const Chart*>(lv_obj_get_user_data(card))
                       : nullptr;
  if (!c) return;
  lv_area_t a;
  lv_obj_get_coords(view, &a);
  paint(lv_event_get_layer(e), a, *c);
}

void on_click(lv_event_t* e) {
  lv_obj_t* obj = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
  auto* c = static_cast<Chart*>(lv_obj_get_user_data(obj));
  lv_indev_t* indev = lv_indev_active();
  if (!c || !indev) return;
  lv_point_t pt;
  lv_indev_get_point(indev, &pt);
  lv_area_t a;
  lv_obj_get_content_coords(obj, &a);
  const Buttons b = buttons(lv_area_get_width(&a), lv_area_get_height(&a));
  const float x = pt.x - a.x1, y = pt.y - a.y1;
  // A generous hit area, as the buttons are small for a wet finger; where
  // the two overlap, the nearer button wins.
  const float hit = b.r * 1.4f;
  auto dist2 = [&](float bx, float by) {
    return (x - bx) * (x - bx) + (y - by) * (y - by);
  };
  const float dp = dist2(b.plus_x, b.plus_y), dm = dist2(b.minus_x, b.minus_y);
  int zoom = c->zoom;
  if (std::min(dp, dm) <= hit * hit) zoom += dp <= dm ? 1 : -1;
  zoom = std::clamp(zoom, kMinZoom, kMaxZoom);
  if (zoom != c->zoom) {
    c->zoom = zoom;
    if (!c->id.empty()) zoom_memory()[c->id] = zoom;
    lv_obj_invalidate(obj);
  }
}

void on_value(lv_observer_t* obs, lv_subject_t* s) {
  lv_obj_t* obj = lv_observer_get_target_obj(obs);
  auto* c = static_cast<Chart*>(lv_obj_get_user_data(obj));
  const int slot = (int)(intptr_t)lv_observer_get_user_data(obs);
  if (!c || slot < 0 || slot >= kSlots) return;
  c->v[slot] = lv_subject_get_float(s);
  lv_obj_invalidate(obj);
}

std::string key_of(const Source& s) {
  return s.field ? field_key(s.path, s.field) : std::string(s.path);
}

// Chart ids go into a URL path: letters, digits, '-', '_' and '.' only.
bool safe_id(const char* s) {
  if (!*s || strlen(s) >= sizeof(Chart::chart)) return false;
  for (; *s; s++) {
    const char ch = *s;
    if (!(isalnum((unsigned char)ch) || ch == '-' || ch == '_' || ch == '.')) {
      return false;
    }
  }
  return true;
}

}  // namespace

bool chart_widget_paths(const char* type, JsonObjectConst,
                        std::vector<std::string>* out) {
  if (!type || strcmp(type, "chart") != 0) return false;
  for (const Source& s : kSources) out->push_back(key_of(s));
  return true;
}

lv_obj_t* build_chart_widget(BuildCtx& ctx, JsonObjectConst spec,
                             std::string* err) {
  const char* chart_id = spec["chart"] | "auto";
  if (!safe_id(chart_id)) {
    *err = std::string("chart: bad chart id ") + chart_id;
    return nullptr;
  }
  lv_subject_t* subs[kSlots] = {};
  for (const Source& s : kSources) {
    const std::string key = key_of(s);
    subs[s.slot] = s.field ? ctx.reg.get_or_create_field(s.path, s.field)
                           : ctx.reg.get_or_create(key, SubjectKind::Float);
    if (!subs[s.slot]) {
      *err = "kind conflict on " + key;
      return nullptr;
    }
    ctx.live_paths.insert(key);
  }

  lv_obj_t* root = lv_obj_create(ctx.parent);
  if (!root) {
    *err = "chart: out of memory";
    return nullptr;
  }
  auto* c = new Chart{};
  for (float& v : c->v) v = kNoReading;
  snprintf(c->chart, sizeof c->chart, "%s", chart_id);
  snprintf(c->caption, sizeof c->caption, "%s", spec["label"] | "");
  c->zoom = std::clamp(spec["zoom"] | 14, kMinZoom, kMaxZoom);
  // Ids are unique only within a screen; the page's place among its
  // siblings tells the screens apart across rebuilds.
  if (const char* id = spec["id"] | (const char*)nullptr; id && *id) {
    c->id = std::to_string(lv_obj_get_index(ctx.parent)) + "/" + id;
  }
  if (!c->id.empty()) {
    auto it = zoom_memory().find(c->id);
    if (it != zoom_memory().end()) c->zoom = it->second;
  }
  c->ais = spec["ais"] | true;
  c->range_m = std::clamp(spec["ais_range"] | 6.f, 0.5f, 50.f) * kNm;
  const Colors colors = parse_colors(spec);
  c->bg = colors.bg;
  c->fg = colors.fg;
  c->fg_explicit = colors.fg_explicit;

  lv_obj_set_pos(root, px(spec["x"] | 0), px(spec["y"] | 0));
  lv_obj_set_size(root, px(spec["w"] | 480), px(spec["h"] | 360));
  lv_obj_set_style_bg_color(root, lv_color_hex(c->bg), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(root, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_border_color(root, lv_color_hex(theme::palette().edge),
                                LV_PART_MAIN);
  lv_obj_set_style_border_width(root, px(1), LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(root, px(6), LV_PART_MAIN);
  lv_obj_set_style_clip_corner(root, true, LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, 0, LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);
  lv_obj_set_clickable(root, true);
  lv_obj_set_user_data(root, c);
  lv_obj_t* view = lv_obj_create(root);
  if (!view) {
    lv_obj_delete(root);
    delete c;
    *err = "chart: out of memory";
    return nullptr;
  }
  lv_obj_remove_style_all(view);
  lv_obj_set_size(view, lv_pct(100), lv_pct(100));
  lv_obj_set_clickable(view, false);
  lv_obj_set_scrollable(view, false);
  lv_obj_add_event_cb(view, on_draw, LV_EVENT_DRAW_MAIN_END, nullptr);
  lv_obj_add_event_cb(root, on_click, LV_EVENT_CLICKED, nullptr);
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) {
        lv_obj_t* o = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
        live().erase(o);
        chart::want_targets(o, 0.f);
        delete static_cast<Chart*>(lv_obj_get_user_data(o));
        lv_obj_set_user_data(o, nullptr);
      },
      LV_EVENT_DELETE, nullptr);

  live().insert(root);
  chart::set_change_listener(redraw_all);
  if (c->ais) chart::want_targets(root, c->range_m);
  for (const Source& s : kSources) {
    lv_subject_add_observer_obj(subs[s.slot], on_value, root,
                                (void*)(intptr_t)s.slot);
  }
  return root;
}

}  // namespace jlp
