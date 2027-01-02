// SPDX-License-Identifier: Apache-2.0
//
// tank, battery, lamp and trend. Built from plain objects, labels and draw
// events only: the WASM preview has neither lv_led nor lv_canvas, and the
// panel and the browser must draw the same pixels.

#include "level_widgets.h"

#include <math.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <unordered_map>
#include <vector>

#include "../fonts/jlp_fonts.h"
#include "../notifications_registry.h"
#include "../subject_registry.h"
#include "../theme.h"
#include "../zone_registry.h"
#include "cockpit_hal/ui.h"

namespace jlp {

namespace {

namespace ui = cockpit_hal::ui;

// A small cell (a Freeboard strip is 84 to 124 px) drops captions, scales
// and side values and keeps the main reading. Each kind says how much it
// needs: a tank is tall and narrow, a trend wide.
bool is_small(int w, int h, int min_w, int min_h) {
  return w < min_w || h < min_h;
}

const theme::Palette& pal() { return theme::palette(); }
bool night() { return pal().mode == theme::Mode::Night; }

// The layout's theme.fg / theme.accent, which night ignores, as in
// widget_factory.cpp.
uint32_t fg_hex() {
  const ThemeColors t = current_theme();
  return t.fg_set && !night() ? t.fg : pal().fg;
}
uint32_t accent_hex() {
  const ThemeColors t = current_theme();
  return t.accent_set && !night() ? t.accent : pal().accent;
}

uint32_t mix(uint32_t a, uint32_t b, float t) {
  auto ch = [&](int s) {
    const float x = ((a >> s) & 0xff) * (1.f - t) + ((b >> s) & 0xff) * t;
    return (uint32_t)(x + 0.5f) << s;
  };
  return ch(16) | ch(8) | ch(0);
}

lv_color_t hex(uint32_t c) { return lv_color_hex(c); }

struct Colors {
  uint32_t bg;
  uint32_t fg;
  bool fg_explicit;
};

Colors parse_colors(JsonObjectConst spec) {
  Colors c{pal().tile, fg_hex(), false};
  parse_hex_color(spec["bg_color"] | (const char*)nullptr, &c.bg);
  c.fg_explicit = parse_hex_color(spec["fg_color"] | (const char*)nullptr, &c.fg);
  return c;
}

struct Scale {
  float scale = 1.f;
  float offset = 0.f;
  int decimals = 1;
  char unit[24] = "";
  float apply(float raw) const { return raw * scale + offset; }
};

Scale parse_scale(JsonObjectConst display, float def_scale, int def_decimals,
                  const char* def_unit) {
  Scale s;
  s.scale = def_scale;
  s.decimals = def_decimals;
  snprintf(s.unit, sizeof(s.unit), "%s", def_unit);
  if (display.isNull()) return s;
  s.scale = display["scale"] | def_scale;
  s.offset = display["offset"] | 0.f;
  s.decimals = display["decimals"] | def_decimals;
  snprintf(s.unit, sizeof(s.unit), "%s", display["unit"] | def_unit);
  return s;
}

// A non-normal zone of `path` at `raw`, or null: the widgets below tint a
// reading only when its zone asks for attention.
const Zone* alert_zone(const std::string& path, float raw) {
  if (path.empty() || !has_reading(raw)) return nullptr;
  const Zone* z = zones().match(path, raw);
  if (!z || z->state == ZoneState::Nominal || z->state == ZoneState::Normal) {
    return nullptr;
  }
  return z;
}

// An object with no theme styles: no padding, border, background or
// scrolling, so the children land exactly where the geometry says.
lv_obj_t* plain(lv_obj_t* parent, int x, int y, int w, int h) {
  lv_obj_t* o = lv_obj_create(parent);
  lv_obj_remove_style_all(o);
  lv_obj_set_clickable(o, false);
  lv_obj_set_scrollable(o, false);
  lv_obj_set_pos(o, x, y);
  lv_obj_set_size(o, w, h);
  return o;
}

void fill_color(lv_obj_t* o, uint32_t c, lv_opa_t opa = LV_OPA_COVER) {
  lv_obj_set_style_bg_color(o, hex(c), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(o, opa, LV_PART_MAIN);
}

// The widget's tile, sized by the spec. Padding 0: every child is placed
// in tile pixels, inside the 1 px border.
lv_obj_t* make_tile(lv_obj_t* parent, JsonObjectConst spec, const Colors& c,
                    int def_w, int def_h, int* w, int* h) {
  *w = spec["w"] | def_w;
  *h = spec["h"] | def_h;
  lv_obj_t* root = lv_obj_create(parent);
  if (root == nullptr) return nullptr;
  lv_obj_set_pos(root, spec["x"] | 0, spec["y"] | 0);
  lv_obj_set_size(root, *w, *h);
  lv_obj_set_style_bg_color(root, hex(c.bg), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(root, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_border_color(root, hex(pal().edge), LV_PART_MAIN);
  lv_obj_set_style_border_width(root, 1, LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_pad(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(root, 6, LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, 0, LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);
  return root;
}

lv_obj_t* text(lv_obj_t* parent, const lv_font_t* font, uint32_t color,
               const char* s) {
  lv_obj_t* l = lv_label_create(parent);
  lv_obj_set_style_text_font(l, font, LV_PART_MAIN);
  lv_obj_set_style_text_color(l, hex(color), LV_PART_MAIN);
  lv_label_set_text(l, s);
  return l;
}

// Caption in the top-left corner, cut with dots when it does not fit.
lv_obj_t* caption(lv_obj_t* root, const char* s, int w) {
  lv_obj_t* l = text(root, &jlp_font_14, pal().muted, s);
  lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
  lv_obj_set_width(l, w - 22);
  lv_obj_set_pos(l, 10, 8);
  return l;
}

// Keep a label centred on (cx, cy) of the tile whatever its text: a
// fixed-width box with centred text, so a new reading never needs a
// relayout.
lv_obj_t* centred(lv_obj_t* root, const lv_font_t* font, uint32_t color,
                  int cx, int cy, int box_w) {
  lv_obj_t* l = text(root, font, color, "");
  lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
  lv_obj_set_width(l, box_w);
  lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
  lv_obj_set_pos(l, cx - box_w / 2, cy - lv_font_get_line_height(font) / 2);
  return l;
}

template <typename T>
void delete_ctx_on_delete(lv_obj_t* root, T* ctx) {
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) { delete static_cast<T*>(lv_event_get_user_data(e)); },
      LV_EVENT_DELETE, ctx);
}

lv_subject_t* bind_float(BuildCtx& ctx, const char* path, std::string* err) {
  lv_subject_t* sub = ctx.reg.get_or_create(path, SubjectKind::Float);
  if (!sub) {
    *err = std::string("kind conflict on ") + path;
    return nullptr;
  }
  ctx.live_paths.insert(path);
  return sub;
}

// ---- tank ----------------------------------------------------------------

enum class TankStyle { Tube, Flat, Segments };

// Signal K tank types (tanks.<type>.<id>). The fluid gives the colour, so
// fuel, water and waste read apart at a glance; at night every fluid is the
// same red.
uint32_t fluid_color(const char* type) {
  struct Fluid {
    const char* name;
    uint32_t color;
  };
  static constexpr Fluid kFluids[] = {
      {"fuel", 0xd29922},        {"freshWater", 0x2f81f7},
      {"blackWater", 0x8b5a2b},  {"wasteWater", 0x7d8590},
      {"lubrication", 0xa0662a}, {"liveWell", 0x1f9e89},
      {"baitWell", 0x1f9e89},    {"gas", 0x9e6bd6},
      {"ballast", 0x4c6ef5},
  };
  if (night()) return pal().zone[2];
  if (type) {
    for (const Fluid& f : kFluids) {
      if (!strcmp(type, f.name)) return f.color;
    }
  }
  return accent_hex();
}

// "tanks.freshWater.0.currentLevel" -> "freshWater".
std::string fluid_from_path(const char* path) {
  static constexpr const char kPrefix[] = "tanks.";
  if (!path || strncmp(path, kPrefix, sizeof(kPrefix) - 1) != 0) return "";
  const char* type = path + sizeof(kPrefix) - 1;
  const char* dot = strchr(type, '.');
  return dot ? std::string(type, dot - type) : std::string(type);
}

// A cylinder lit from the left: dark edge, a highlight at 38 %, a darker
// far edge. LVGL gradients have two stops, so it is two halves.
void cylinder(lv_obj_t* parent, int w, int h, uint32_t base, float light) {
  const uint32_t edge_l = mix(base, 0x000000, 0.45f);
  const uint32_t lit = mix(base, 0xffffff, light);
  const uint32_t edge_r = mix(base, 0x000000, 0.55f);
  const int lw = (int)(w * 0.38f + 0.5f);
  lv_obj_t* left = plain(parent, 0, 0, lw, h);
  fill_color(left, edge_l);
  lv_obj_set_style_bg_grad_color(left, hex(lit), LV_PART_MAIN);
  lv_obj_set_style_bg_grad_dir(left, LV_GRAD_DIR_HOR, LV_PART_MAIN);
  lv_obj_t* right = plain(parent, lw, 0, w - lw, h);
  fill_color(right, lit);
  lv_obj_set_style_bg_grad_color(right, hex(edge_r), LV_PART_MAIN);
  lv_obj_set_style_bg_grad_dir(right, LV_GRAD_DIR_HOR, LV_PART_MAIN);
}

struct TankCtx {
  std::string path;
  TankStyle style;
  uint32_t fluid;
  int track_h;
  lv_obj_t* fill = nullptr;  // tube and flat
  std::vector<lv_obj_t*> segments;
  lv_obj_t* pct;
  lv_obj_t* volume = nullptr;
  Scale vol;            // m3 -> display volume
  float capacity_fixed; // display units, from `capacity`
  float capacity_raw = kNoReading;
  float raw = kNoReading;
  Colors colors;
};

void tank_render(TankCtx* t) {
  const bool have = has_reading(t->raw);
  const float lvl = have ? std::clamp(t->raw, 0.f, 1.f) : 0.f;
  if (t->fill) {
    const int fh = (int)(t->track_h * lvl + 0.5f);
    lv_obj_set_y(t->fill, t->track_h - fh);
    lv_obj_set_height(t->fill, fh);
  }
  // Segment k from the bottom lights from half of it, and the bottom one
  // as soon as there is anything: a tank at 4 % is not dry.
  const int n = (int)t->segments.size();
  for (int i = 0; i < n; i++) {
    const int k = n - 1 - i;
    const bool on = have && (lvl >= (k + 0.5f) / n || (k == 0 && lvl >= 0.005f));
    fill_color(t->segments[i], on ? t->fluid : pal().track);
  }
  const Zone* z = alert_zone(t->path, t->raw);
  lv_obj_set_style_text_color(t->pct,
                              hex(z ? color_for_state(z->state) : t->colors.fg),
                              LV_PART_MAIN);
  if (have) {
    lv_label_set_text_fmt(t->pct, "%d %%", (int)(lvl * 100.f + 0.5f));
  } else {
    lv_label_set_text(t->pct, "—");
  }
  if (!t->volume) return;
  float cap = t->capacity_fixed;
  if (has_reading(t->capacity_raw)) cap = t->vol.apply(t->capacity_raw);
  if (!(cap > 0.f)) {
    lv_label_set_text(t->volume, "");
    return;
  }
  const int d = t->vol.decimals;
  if (have) {
    lv_label_set_text_fmt(t->volume, "%.*f / %.*f %s", d, lvl * cap, d, cap,
                          t->vol.unit);
  } else {
    lv_label_set_text_fmt(t->volume, "— / %.*f %s", d, cap, t->vol.unit);
  }
}

}  // namespace

// ---- tank ----
//
// A tank's level (ratio 0..1, Signal K's currentLevel) as a lit tube, a
// flat bar or a column of segments, the percentage under it and, with a
// capacity, the volume. The fluid colour comes from `fluid` or the tank
// type in the path.
lv_obj_t* build_tank(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  const char* path = spec["bind"] | (const char*)nullptr;
  if (!path) { *err = "tank: bind required"; return nullptr; }
  const char* style_s = spec["style"] | "tube";
  TankStyle style;
  if (!strcmp(style_s, "tube")) style = TankStyle::Tube;
  else if (!strcmp(style_s, "flat")) style = TankStyle::Flat;
  else if (!strcmp(style_s, "segments")) style = TankStyle::Segments;
  else { *err = std::string("tank: unknown style ") + style_s; return nullptr; }

  lv_subject_t* sub = bind_float(ctx, path, err);
  if (!sub) return nullptr;
  const char* cap_path = spec["capacity_bind"] | (const char*)nullptr;
  lv_subject_t* cap_sub = nullptr;
  if (cap_path && *cap_path) {
    cap_sub = bind_float(ctx, cap_path, err);
    if (!cap_sub) return nullptr;
  }

  const Colors colors = parse_colors(spec);
  int w, h;
  lv_obj_t* root = make_tile(ctx.parent, spec, colors, 110, 220, &w, &h);
  if (root == nullptr) { *err = "out of memory"; return nullptr; }
  const bool small = is_small(w, h, 80, 150);

  auto* t = new TankCtx();
  t->path = path;
  t->style = style;
  t->colors = colors;
  const std::string from_path = fluid_from_path(path);
  const char* fluid = spec["fluid"] | (from_path.empty() ? nullptr : from_path.c_str());
  t->fluid = fluid_color(fluid);
  if (colors.fg_explicit && !night()) t->fluid = colors.fg;
  t->colors.fg = fg_hex();
  // Volumes in litres by default: Signal K's capacity is m3.
  t->vol = parse_scale(spec["display"], 1000.f, 0, "l");
  t->capacity_fixed = spec["capacity"] | 0.f;

  const char* cap = spec["label"] | (const char*)nullptr;
  const bool show_cap = cap && *cap && !small;
  if (show_cap) caption(root, cap, w);
  const bool show_vol = !small && (cap_sub || t->capacity_fixed > 0.f);

  const int ty = show_cap ? 32 : 10;
  const int bottom = small ? 28 : (show_vol ? 48 : 34);
  const int th = std::max(20, h - ty - bottom);
  int tw = (int)std::min(w * 0.42f, small ? 34.f : 54.f);
  if (style == TankStyle::Tube) tw = std::min(tw, th);
  const int tx = (w - tw) / 2;
  t->track_h = th;

  if (style == TankStyle::Segments) {
    const int gap = 3;
    const int n = std::clamp((th + gap) / 14, 4, 10);
    const int sh = (th - gap * (n - 1)) / n;
    for (int i = 0; i < n; i++) {
      lv_obj_t* s = plain(root, tx, ty + i * (sh + gap), tw, sh);
      lv_obj_set_style_radius(s, 3, LV_PART_MAIN);
      t->segments.push_back(s);
    }
  } else {
    const bool tube = style == TankStyle::Tube;
    lv_obj_t* track = plain(root, tx, ty, tw, th);
    lv_obj_set_style_radius(track, tube ? LV_RADIUS_CIRCLE : 6, LV_PART_MAIN);
    lv_obj_set_style_clip_corner(track, true, LV_PART_MAIN);
    if (tube) {
      cylinder(track, tw, th, pal().track, night() ? 0.06f : 0.12f);
    } else {
      fill_color(track, pal().track);
    }
    t->fill = plain(track, 0, th, tw, 0);
    if (tube) {
      cylinder(t->fill, tw, LV_PCT(100), t->fluid, night() ? 0.08f : 0.3f);
      // The liquid's surface, a lighter line across the top of the fill.
      lv_obj_t* surface = plain(t->fill, 0, 0, tw, 3);
      fill_color(surface, mix(t->fluid, 0xffffff, night() ? 0.15f : 0.5f));
      // Glass highlight over the whole tube.
      const int gw = std::max(3, tw / 10);
      lv_obj_t* gloss = plain(track, tw / 5, tw * 3 / 10, gw, th - tw * 6 / 10);
      fill_color(gloss, 0xffffff, night() ? (lv_opa_t)LV_OPA_10 : (lv_opa_t)46);
      lv_obj_set_style_radius(gloss, 2, LV_PART_MAIN);
      lv_obj_t* rim = plain(root, tx, ty, tw, th);
      lv_obj_set_style_radius(rim, LV_RADIUS_CIRCLE, LV_PART_MAIN);
      lv_obj_set_style_border_color(rim, hex(pal().edge), LV_PART_MAIN);
      lv_obj_set_style_border_width(rim, 1, LV_PART_MAIN);
    } else {
      fill_color(t->fill, t->fluid);
      for (float q : {0.25f, 0.5f, 0.75f}) {
        lv_obj_t* tick = plain(root, tx + tw + 3, ty + (int)(th * q) - 1, 6, 2);
        fill_color(tick, pal().muted);
      }
    }
  }

  const lv_font_t* pct_font = small ? &jlp_font_16 : &jlp_font_20;
  const int pct_y = small ? h - 15 : (show_vol ? h - 32 : h - 19);
  t->pct = centred(root, pct_font, t->colors.fg, w / 2, pct_y, w - 4);
  if (show_vol) {
    t->volume = centred(root, &jlp_font_14, pal().muted, w / 2, h - 13, w - 4);
  }

  delete_ctx_on_delete(root, t);
  lv_subject_add_observer_obj(
      sub,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* t = static_cast<TankCtx*>(lv_observer_get_user_data(obs));
        t->raw = lv_subject_get_float(s);
        tank_render(t);
      },
      root, t);
  if (cap_sub) {
    lv_subject_add_observer_obj(
        cap_sub,
        [](lv_observer_t* obs, lv_subject_t* s) {
          auto* t = static_cast<TankCtx*>(lv_observer_get_user_data(obs));
          t->capacity_raw = lv_subject_get_float(s);
          tank_render(t);
        },
        root, t);
  }
  return root;
}

// ---- battery ---------------------------------------------------------------

namespace {

struct BatteryCtx {
  std::string soc_path;
  float soc = kNoReading;    // ratio
  float volts = kNoReading;  // V
  float amps = kNoReading;   // A, positive while charging
  float secs = kNoReading;   // s
  bool small;
  int fill_max;              // fill width at 100 %
  int bolt_x;                // bolt position from the fill's left edge
  Colors colors;
  lv_obj_t* fill;
  lv_obj_t* pct;
  lv_obj_t* bolt;
  lv_obj_t* volts_l = nullptr;
  lv_obj_t* amps_l = nullptr;
  lv_obj_t* time_l = nullptr;
};

uint32_t battery_color(const BatteryCtx* b, float soc) {
  if (!b->soc_path.empty() && has_reading(b->soc)) {
    const Zone* z = zones().match(b->soc_path, b->soc);
    if (z) return color_for_state(z->state);
  }
  if (b->colors.fg_explicit && !night()) return b->colors.fg;
  if (soc > 0.5f) return theme::state_color(0);
  if (soc > 0.25f) return theme::state_color(1);
  return theme::state_color(3);
}

void battery_render(BatteryCtx* b) {
  const bool have = has_reading(b->soc);
  const float soc = have ? std::clamp(b->soc, 0.f, 1.f) : 0.f;
  const int fw = (int)(b->fill_max * soc + 0.5f);
  const uint32_t col = battery_color(b, soc);
  if (fw > 0) {
    lv_obj_set_hidden(b->fill, false);
    lv_obj_set_width(b->fill, fw);
    fill_color(b->fill, col);
  } else {
    lv_obj_set_hidden(b->fill, true);
  }
  // The percentage sits in the middle of the body: on the fill once the
  // fill passes it.
  const uint32_t fg = fg_hex();
  lv_obj_set_style_text_color(b->pct, hex(fw > b->fill_max / 2 ? theme::ink_on(col) : fg),
                              LV_PART_MAIN);
  if (have) {
    lv_label_set_text_fmt(b->pct, "%d %%", (int)(soc * 100.f + 0.5f));
  } else {
    lv_label_set_text(b->pct, "—");
  }
  const bool charging = has_reading(b->amps) && b->amps > 0.05f;
  if (charging) {
    lv_obj_set_hidden(b->bolt, false);
    lv_obj_set_style_text_color(b->bolt, hex(fw > b->bolt_x ? theme::ink_on(col) : fg),
                                LV_PART_MAIN);
  } else {
    lv_obj_set_hidden(b->bolt, true);
  }
  if (b->volts_l) {
    if (has_reading(b->volts)) {
      lv_label_set_text_fmt(b->volts_l, "%.*f V", b->small ? 1 : 2, b->volts);
    } else {
      lv_label_set_text(b->volts_l, "— V");
    }
  }
  if (b->amps_l) {
    if (has_reading(b->amps)) {
      lv_label_set_text_fmt(b->amps_l, "%+.1f A", b->amps);
    } else {
      lv_label_set_text(b->amps_l, "— A");
    }
    lv_obj_set_style_text_color(b->amps_l,
                                hex(charging ? theme::state_color(0) : fg),
                                LV_PART_MAIN);
  }
  if (b->time_l) {
    if (has_reading(b->secs) && b->secs >= 0.f) {
      // Clamped before the cast: an idle bank can report years.
      const long s = (long)std::min(b->secs, 100.f * 3600.f);
      const long hrs = s / 3600, mins = (s % 3600) / 60;
      if (hrs >= 100) {
        lv_label_set_text(b->time_l, ">99h");
      } else if (hrs > 0) {
        lv_label_set_text_fmt(b->time_l, "%ldh %02ldm", hrs, mins);
      } else {
        lv_label_set_text_fmt(b->time_l, "%ld min", mins);
      }
    } else {
      lv_label_set_text(b->time_l, "—");
    }
  }
}

}  // namespace

// ---- battery ----
//
// A battery body filled to the state of charge, a bolt while it charges,
// and under it voltage, current and time remaining when those paths are
// bound. The fill takes the SoC path's zones, else green, yellow, red.
lv_obj_t* build_battery(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  const char* path = spec["bind"] | (const char*)nullptr;
  if (!path) { *err = "battery: bind required"; return nullptr; }
  lv_subject_t* soc_sub = bind_float(ctx, path, err);
  if (!soc_sub) return nullptr;
  struct Side {
    const char* field;
    lv_subject_t* sub;
  };
  Side sides[] = {{"voltage_bind", nullptr}, {"current_bind", nullptr},
                  {"time_bind", nullptr}};
  for (Side& s : sides) {
    const char* p = spec[s.field] | (const char*)nullptr;
    if (!p || !*p) continue;
    s.sub = bind_float(ctx, p, err);
    if (!s.sub) return nullptr;
  }

  const Colors colors = parse_colors(spec);
  int w, h;
  lv_obj_t* root = make_tile(ctx.parent, spec, colors, 260, 180, &w, &h);
  if (root == nullptr) { *err = "out of memory"; return nullptr; }
  auto* b = new BatteryCtx();
  b->soc_path = path;
  b->colors = colors;
  b->small = is_small(w, h, 150, 110);

  const char* cap = spec["label"] | (const char*)nullptr;
  if (cap && *cap && !b->small) caption(root, cap, w);

  const int bx = b->small ? 10 : 14;
  const int by = b->small ? 12 : 34;
  const int nub = b->small ? 5 : 8;
  const int bw = w - 2 * bx - nub - 1;
  const int bh = b->small ? std::min(46, (int)(h * 0.42f))
                          : std::min(70, (int)(h * 0.38f));
  lv_obj_t* body = plain(root, bx, by, bw, bh);
  fill_color(body, pal().track);
  lv_obj_set_style_radius(body, 8, LV_PART_MAIN);
  lv_obj_set_style_border_color(body, hex(pal().edge), LV_PART_MAIN);
  lv_obj_set_style_border_width(body, 2, LV_PART_MAIN);
  lv_obj_t* tip = plain(root, bx + bw + 1, by + bh * 3 / 10, nub, bh * 2 / 5);
  fill_color(tip, pal().edge);
  lv_obj_set_style_radius(tip, 2, LV_PART_MAIN);

  b->fill_max = bw - 8;
  b->fill = plain(root, bx + 4, by + 4, 0, bh - 8);
  lv_obj_set_style_radius(b->fill, 5, LV_PART_MAIN);
  const int bolt_w = b->small ? 12 : 16;
  // A small body has no room beside a centred percentage: it moves left
  // of the bolt.
  const int pct_w = b->small ? bw - 8 - bolt_w - 6 : bw - 8;
  b->pct = centred(root, b->small ? &jlp_font_20 : &jlp_font_28, fg_hex(),
                   bx + 4 + pct_w / 2, by + bh / 2, pct_w);
  const lv_font_t* bolt_font = b->small ? &jlp_font_16 : &jlp_font_20;
  b->bolt = text(root, bolt_font, fg_hex(), LV_SYMBOL_CHARGE);
  b->bolt_x = bw - 8 - bolt_w - (b->small ? 4 : 8);
  lv_obj_set_pos(b->bolt, bx + 4 + b->bolt_x,
                 by + bh / 2 - lv_font_get_line_height(bolt_font) / 2);

  if (b->small) {
    if (sides[0].sub) {
      b->volts_l = centred(root, &jlp_font_16, fg_hex(), w / 2, h - 18, w - 8);
    }
  } else {
    // Bound side values only, spread over the width.
    lv_obj_t** slots[] = {&b->volts_l, &b->amps_l, &b->time_l};
    static const char* const kCaps[] = {"Voltage", "Current", "Remaining"};
    int n = 0;
    for (const Side& s : sides) n += s.sub ? 1 : 0;
    const lv_font_t* vf = w >= 260 ? &jlp_font_20 : &jlp_font_16;
    const int vy = by + bh + 12;
    const int line = lv_font_get_line_height(vf);
    const bool caps = h >= vy + line + 4 + 18 + 6;
    const int col_w = n > 0 ? (w - 16) / n : 0;
    int i = 0;
    for (int k = 0; k < 3; k++) {
      if (!sides[k].sub) continue;
      const int cx = 8 + col_w * i + col_w / 2;
      *slots[k] = centred(root, vf, fg_hex(), cx, vy + line / 2, col_w);
      if (caps) {
        lv_obj_t* c = centred(root, &jlp_font_14, pal().muted, cx,
                              vy + line + 4 + 8, col_w);
        lv_label_set_text(c, kCaps[k]);
      }
      i++;
    }
  }

  delete_ctx_on_delete(root, b);
  battery_render(b);
  lv_subject_add_observer_obj(
      soc_sub,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* b = static_cast<BatteryCtx*>(lv_observer_get_user_data(obs));
        b->soc = lv_subject_get_float(s);
        battery_render(b);
      },
      root, b);
  if (sides[0].sub) {
    lv_subject_add_observer_obj(
        sides[0].sub,
        [](lv_observer_t* obs, lv_subject_t* s) {
          auto* b = static_cast<BatteryCtx*>(lv_observer_get_user_data(obs));
          b->volts = lv_subject_get_float(s);
          battery_render(b);
        },
        root, b);
  }
  if (sides[1].sub) {
    lv_subject_add_observer_obj(
        sides[1].sub,
        [](lv_observer_t* obs, lv_subject_t* s) {
          auto* b = static_cast<BatteryCtx*>(lv_observer_get_user_data(obs));
          b->amps = lv_subject_get_float(s);
          battery_render(b);
        },
        root, b);
  }
  if (sides[2].sub) {
    lv_subject_add_observer_obj(
        sides[2].sub,
        [](lv_observer_t* obs, lv_subject_t* s) {
          auto* b = static_cast<BatteryCtx*>(lv_observer_get_user_data(obs));
          b->secs = lv_subject_get_float(s);
          battery_render(b);
        },
        root, b);
  }
  return root;
}

// ---- lamp ------------------------------------------------------------------

namespace {

constexpr const char kNotePrefix[] = "notifications.";

struct LampCtx {
  std::string note;   // path after "notifications.", or empty for a value
  int active = 0;     // zone index a lit value lamp shows (0 normal .. 4)
  bool color_set = false;
  uint32_t color = 0;
  int r = 8;
  bool blinking = false;
  lv_obj_t* dot;
  lv_obj_t* label = nullptr;
  NotificationsRegistry::ObserverToken token = 0;
  bool has_token = false;
};

// Alarm and emergency lamps blink together off one timer, so a wall of
// them pulses in step instead of flickering at random.
struct Blinker {
  std::vector<LampCtx*> lamps;
  uint32_t timer = 0;
  bool lit = true;
};
Blinker& blinker() {
  static Blinker b;
  return b;
}

void blink_tick() {
  Blinker& b = blinker();
  b.lit = !b.lit;
  for (LampCtx* l : b.lamps) {
    lv_obj_set_style_opa(l->dot, b.lit ? LV_OPA_COVER : LV_OPA_30, LV_PART_MAIN);
  }
}

void set_blinking(LampCtx* l, bool on) {
  if (on == l->blinking) return;
  l->blinking = on;
  Blinker& b = blinker();
  if (on) {
    b.lamps.push_back(l);
    lv_obj_set_style_opa(l->dot, b.lit ? LV_OPA_COVER : LV_OPA_30, LV_PART_MAIN);
    if (b.timer == 0) b.timer = ui::every(500, blink_tick);
  } else {
    b.lamps.erase(std::remove(b.lamps.begin(), b.lamps.end(), l), b.lamps.end());
    lv_obj_set_style_opa(l->dot, LV_OPA_COVER, LV_PART_MAIN);
    if (b.lamps.empty() && b.timer != 0) {
      ui::cancel(b.timer);
      b.timer = 0;
      b.lit = true;
    }
  }
}

// state: -1 off, else the zone index 0..4 (normal .. emergency).
void lamp_show(LampCtx* l, int state) {
  lv_obj_t* d = l->dot;
  if (state < 0) {
    fill_color(d, pal().track);
    lv_obj_set_style_border_color(d, hex(pal().edge), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(d, 0, LV_PART_MAIN);
    if (l->label) {
      lv_obj_set_style_text_color(l->label, hex(pal().muted), LV_PART_MAIN);
    }
    set_blinking(l, false);
    return;
  }
  const uint32_t col = l->color_set && !night() ? l->color : theme::state_color(state);
  fill_color(d, col);
  lv_obj_set_style_border_color(
      d, hex(mix(col, night() ? 0x000000 : 0xffffff, 0.35f)), LV_PART_MAIN);
  // The glow: a soft shadow in the lamp's own colour, dimmer at night.
  lv_obj_set_style_shadow_color(d, hex(col), LV_PART_MAIN);
  lv_obj_set_style_shadow_width(d, l->r * 2, LV_PART_MAIN);
  lv_obj_set_style_shadow_spread(d, l->r / 3, LV_PART_MAIN);
  lv_obj_set_style_shadow_opa(d, night() ? LV_OPA_30 : LV_OPA_60, LV_PART_MAIN);
  if (l->label) {
    lv_obj_set_style_text_color(l->label, hex(fg_hex()), LV_PART_MAIN);
  }
  set_blinking(l, state >= 3);
}

int note_state_index(NotState s) {
  switch (s) {
    case NotState::Alert: return 1;
    case NotState::Warn: return 2;
    case NotState::Alarm: return 3;
    case NotState::Emergency: return 4;
    case NotState::Nominal:
    case NotState::Normal: break;
  }
  return -1;
}

void lamp_from_notification(LampCtx* l) {
  // The pending ones only: a cleared notification is an unlit lamp.
  int state = -1;
  for (const Notification& n : notifications().snapshot()) {
    if (n.path == l->note) {
      state = note_state_index(n.state);
      break;
    }
  }
  lamp_show(l, state);
}

}  // namespace

// ---- lamp ----
//
// A status light. Bound to a value (a switch state, a flag) it lights when
// the value is non-zero, in the colour of `active`, and is dimmed while
// there is no value. There is no inverted lamp.
// Bound to notifications.<path> it follows that notification: off while
// normal, then alert, warn, alarm and emergency colours. Alarm and
// emergency blink.
lv_obj_t* build_lamp(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  const char* path = spec["bind"] | (const char*)nullptr;
  if (!path) { *err = "lamp: bind required"; return nullptr; }
  const bool is_note = !strncmp(path, kNotePrefix, sizeof(kNotePrefix) - 1);
  lv_subject_t* sub = nullptr;
  if (!is_note) {
    // Int, like a toggle, so a lamp and a switch can share a path.
    sub = ctx.reg.get_or_create(path, SubjectKind::Int);
    if (!sub) { *err = std::string("kind conflict on ") + path; return nullptr; }
    ctx.live_paths.insert(path);
  }

  const Colors colors = parse_colors(spec);
  int w, h;
  lv_obj_t* root = make_tile(ctx.parent, spec, colors, 110, 110, &w, &h);
  if (root == nullptr) { *err = "out of memory"; return nullptr; }
  auto* l = new LampCtx();
  if (is_note) l->note = path + sizeof(kNotePrefix) - 1;
  const int active = note_state_index(parse_not_state(spec["active"] | "normal"));
  l->active = active < 0 ? 0 : active;
  l->color_set = colors.fg_explicit;
  l->color = colors.fg;

  const char* cap = spec["label"] | (const char*)nullptr;
  const bool has_cap = cap && *cap;
  int cx, cy;
  if (has_cap && w >= h * 8 / 5) {
    // A row: the light on the left, its name beside it.
    l->r = std::clamp(h * 22 / 100, 6, 16);
    cx = 10 + l->r * 3 / 2;
    cy = h / 2;
    const lv_font_t* f = h >= 44 ? &jlp_font_16 : &jlp_font_14;
    l->label = text(root, f, pal().muted, cap);
    lv_label_set_long_mode(l->label, LV_LABEL_LONG_DOT);
    const int lx = cx + l->r * 3 / 2 + 6;
    lv_obj_set_width(l->label, std::max(10, w - lx - 8));
    lv_obj_set_pos(l->label, lx, h / 2 - lv_font_get_line_height(f) / 2);
  } else {
    const int text_h = has_cap ? 30 : 0;
    const int area = h - text_h;
    l->r = std::clamp(std::min(w, area) * 17 / 100, 6, 40);
    cx = w / 2;
    cy = has_cap ? area / 2 + 4 : h / 2;
    if (has_cap) {
      const lv_font_t* f = is_small(w, h, 130, 130) ? &jlp_font_14 : &jlp_font_16;
      l->label = centred(root, f, pal().muted, w / 2, h - 16, w - 8);
      lv_label_set_long_mode(l->label, LV_LABEL_LONG_DOT);
      lv_label_set_text(l->label, cap);
    }
  }
  l->dot = plain(root, cx - l->r, cy - l->r, 2 * l->r, 2 * l->r);
  lv_obj_set_style_radius(l->dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
  lv_obj_set_style_border_width(l->dot, 2, LV_PART_MAIN);

  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) {
        auto* l = static_cast<LampCtx*>(lv_event_get_user_data(e));
        if (l->has_token) notifications().off_change(l->token);
        set_blinking(l, false);
        delete l;
      },
      LV_EVENT_DELETE, l);

  if (is_note) {
    lamp_from_notification(l);
    l->token = notifications().on_change([l]() { lamp_from_notification(l); });
    l->has_token = true;
  } else {
    lv_subject_add_observer_obj(
        sub,
        [](lv_observer_t* obs, lv_subject_t* s) {
          auto* l = static_cast<LampCtx*>(lv_observer_get_user_data(obs));
          const int32_t v = lv_subject_get_int(s);
          // Unlit and dimmed without a reading: "off" would be a claim.
          show_no_response(lv_observer_get_target_obj(obs), nullptr,
                           !has_reading_int(v));
          lamp_show(l, has_reading_int(v) && v != 0 ? l->active : -1);
        },
        root, l);
  }
  return root;
}

// ---- trend -----------------------------------------------------------------

namespace {

constexpr int kTrendSamples = 120;
// A reading older than this is not carried forward: the line breaks where
// the sensor or the server went quiet instead of inventing a flat stretch.
constexpr uint32_t kTrendStaleMs = 120000;

// Raw Signal K values; each widget formats them with its own `display`.
struct TrendSeries {
  float buf[kTrendSamples];
  int count = 0;  // samples held
  int head = 0;   // next write
  double acc = 0;
  int acc_n = 0;
  float last = kNoReading;
  uint32_t last_ms = 0;  // lv_tick of `last`
  std::string path;
  lv_subject_t* sub = nullptr;
  int64_t seen_rx_us = 0;  // the registry's receipt time already counted

  // k = 0 is the oldest sample held.
  float at(int k) const {
    return buf[(head - count + k + kTrendSamples) % kTrendSamples];
  }
  void push(float v) {
    buf[head] = v;
    head = (head + 1) % kTrendSamples;
    if (count < kTrendSamples) count++;
  }
  // One sample per period: the mean of the readings in it, else the last
  // reading while it is recent, else a gap.
  void sample(uint32_t stale_ms) {
    if (acc_n > 0) {
      push((float)(acc / acc_n));
    } else if (count > 0) {
      const bool recent =
          has_reading(last) && lv_tick_elaps(last_ms) <= stale_ms;
      push(recent ? last : NAN);
    }
    acc = 0;
    acc_n = 0;
  }
};

struct TrendCtx;

// The samples outlive the widget: a theme change at dusk or a new layout
// rebuilds every widget, and a depth trend should not start over. Widgets
// with the same paths and window share one history, which lives as long
// as one of them does. The new tree is built while the old one is alive,
// so a rebuild always finds it. The history observes the subjects itself,
// so each reading is counted once however many widgets show it. Its paths
// are kept subscribed while their page is hidden (BoundPaths::keep), or
// the line would break whenever another page is shown.
struct TrendHistory {
  std::string key;
  TrendSeries a, b;
  bool has_b = false;
  uint32_t stale_ms = kTrendStaleMs;
  uint32_t timer = 0;
  lv_observer_t* obs_a = nullptr;
  lv_observer_t* obs_b = nullptr;
  std::vector<TrendCtx*> viewers;
  ~TrendHistory();
};

std::unordered_map<std::string, std::weak_ptr<TrendHistory>>& histories() {
  static std::unordered_map<std::string, std::weak_ptr<TrendHistory>> m;
  return m;
}

TrendHistory::~TrendHistory() {
  if (timer != 0) ui::cancel(timer);
  if (obs_a) lv_observer_remove(obs_a);
  if (obs_b) lv_observer_remove(obs_b);
  auto it = histories().find(key);
  if (it != histories().end() && it->second.expired()) histories().erase(it);
}

struct TrendCtx {
  std::shared_ptr<TrendHistory> hist;
  Scale sa, sb;
  bool small;
  bool invert;
  bool has_min, has_max, has_limit;
  float vmin, vmax, limit;  // display units
  int x0, y0, x1, y1;       // plot, tile pixels
  Colors colors;
  std::string path;
  lv_obj_t* root;
  lv_obj_t* value;
  lv_obj_t* value2 = nullptr;
  lv_obj_t* stats = nullptr;
  lv_obj_t* limit_l = nullptr;
};

// The range of a series' samples, in display units.
bool series_range(const TrendSeries& s, const Scale& sc, float* lo, float* hi) {
  bool any = false;
  for (int k = 0; k < s.count; k++) {
    const float raw = s.at(k);
    if (isnan(raw)) continue;
    const float v = sc.apply(raw);
    if (!any) { *lo = *hi = v; any = true; }
    *lo = std::min(*lo, v);
    *hi = std::max(*hi, v);
  }
  return any;
}

// The value range the plot spans, in display units.
void plot_range(const TrendCtx* t, const TrendSeries& s, const Scale& sc,
                bool primary, float* lo, float* hi) {
  float dlo = 0, dhi = 1;
  const bool any = series_range(s, sc, &dlo, &dhi);
  if (primary && t->has_limit) {
    dlo = any ? std::min(dlo, t->limit) : t->limit;
    dhi = any ? std::max(dhi, t->limit) : t->limit;
  }
  const float span = std::max(dhi - dlo, std::max(fabsf(dhi) * 0.1f, 1e-3f));
  *lo = dlo - span * 0.08f;
  *hi = dhi + span * 0.08f;
  // A depth trend measures from the surface.
  if (primary && t->invert && dlo >= 0.f) *lo = 0.f;
  if (primary && t->has_min) *lo = t->vmin;
  if (primary && t->has_max) *hi = t->vmax;
  if (*hi <= *lo) *hi = *lo + 1.f;
}

float plot_y(const TrendCtx* t, float v, float lo, float hi) {
  float f = std::clamp((v - lo) / (hi - lo), 0.f, 1.f);
  if (t->invert) f = 1.f - f;
  return t->y1 - f * (t->y1 - t->y0);
}

float plot_x(const TrendCtx* t, const TrendSeries& s, int k) {
  // Newest at the right edge; the line grows leftwards as samples come.
  const int from_end = s.count - 1 - k;
  return t->x1 - (float)from_end * (t->x1 - t->x0) / (kTrendSamples - 1);
}

void draw_series(lv_layer_t* layer, const lv_area_t& c, const TrendCtx* t,
                 const TrendSeries& s, const Scale& sc, bool primary,
                 uint32_t line_col) {
  float lo, hi;
  plot_range(t, s, sc, primary, &lo, &hi);
  const float ox = c.x1, oy = c.y1;
  const float base = oy + t->y1;
  auto pt = [&](int k) {
    return lv_point_precise_t{
        (lv_value_precise_t)(ox + plot_x(t, s, k)),
        (lv_value_precise_t)(oy + plot_y(t, sc.apply(s.at(k)), lo, hi))};
  };
  if (primary) {
    // The area under the line, as a rectangle and a triangle per segment.
    lv_draw_triangle_dsc_t tri;
    lv_draw_triangle_dsc_init(&tri);
    tri.color = hex(mix(t->colors.bg, pal().muted, 0.28f));
    tri.opa = LV_OPA_COVER;
    lv_draw_rect_dsc_t rect;
    lv_draw_rect_dsc_init(&rect);
    rect.bg_color = tri.color;
    rect.radius = 0;
    for (int k = 0; k + 1 < s.count; k++) {
      if (isnan(s.at(k)) || isnan(s.at(k + 1))) continue;
      const lv_point_precise_t a = pt(k), b = pt(k + 1);
      const float ylow = std::max((float)a.y, (float)b.y);
      lv_area_t r{(int32_t)lroundf(a.x), (int32_t)lroundf(ylow),
                  (int32_t)lroundf(b.x), (int32_t)lroundf(base)};
      if (r.y2 >= r.y1) lv_draw_rect(layer, &rect, &r);
      if (fabsf((float)(a.y - b.y)) >= 0.5f) {
        tri.p[0] = a;
        tri.p[1] = b;
        tri.p[2] = a.y > b.y ? lv_point_precise_t{b.x, a.y}
                             : lv_point_precise_t{a.x, b.y};
        lv_draw_triangle(layer, &tri);
      }
    }
    if (t->has_limit) {
      lv_draw_line_dsc_t dl;
      lv_draw_line_dsc_init(&dl);
      dl.color = hex(pal().zone[2]);
      dl.width = 2;
      dl.dash_width = 6;
      dl.dash_gap = 5;
      const float y = oy + plot_y(t, t->limit, lo, hi);
      dl.p1 = {(lv_value_precise_t)(ox + t->x0), (lv_value_precise_t)y};
      dl.p2 = {(lv_value_precise_t)(ox + t->x1), (lv_value_precise_t)y};
      lv_draw_line(layer, &dl);
    }
  }
  lv_draw_line_dsc_t ln;
  lv_draw_line_dsc_init(&ln);
  ln.color = hex(line_col);
  ln.width = 2;
  ln.round_start = 1;
  ln.round_end = 1;
  for (int k = 0; k + 1 < s.count; k++) {
    if (isnan(s.at(k)) || isnan(s.at(k + 1))) continue;
    ln.p1 = pt(k);
    ln.p2 = pt(k + 1);
    lv_draw_line(layer, &ln);
  }
}

void trend_draw(lv_event_t* e) {
  auto* t = static_cast<TrendCtx*>(lv_event_get_user_data(e));
  lv_layer_t* layer = lv_event_get_layer(e);
  lv_area_t c;
  lv_obj_get_coords(t->root, &c);
  const TrendHistory& h = *t->hist;
  // The primary area is opaque: the second line goes on top of it.
  draw_series(layer, c, t, h.a, t->sa, true, fg_hex());
  if (h.has_b) draw_series(layer, c, t, h.b, t->sb, false, accent_hex());
}

void trend_refresh(TrendCtx* t) {
  const TrendSeries& s = t->hist->a;
  if (t->stats) {
    float lo = 0, hi = 0;
    double sum = 0;
    int n = 0;
    for (int k = 0; k < s.count; k++) {
      if (isnan(s.at(k))) continue;
      const float v = t->sa.apply(s.at(k));
      lo = n ? std::min(lo, v) : v;
      hi = n ? std::max(hi, v) : v;
      sum += v;
      n++;
    }
    const int d = t->sa.decimals;
    if (n > 0) {
      lv_label_set_text_fmt(t->stats, "min %.*f · Ø %.*f · max %.*f", d, lo,
                            d, (float)(sum / n), d, hi);
    } else {
      lv_label_set_text(t->stats, "");
    }
  }
  if (t->limit_l) {
    float lo, hi;
    plot_range(t, s, t->sa, true, &lo, &hi);
    const int y = (int)plot_y(t, t->limit, lo, hi);
    // Above the line, or under it where the line runs along the top.
    const int lh = lv_font_get_line_height(&jlp_font_14);
    lv_obj_set_y(t->limit_l, y - lh - 2 >= t->y0 ? y - lh - 2 : y + 3);
  }
  lv_obj_invalidate(t->root);
}

// LVGL notifies observers only when a value changes, so a sensor that
// keeps sending the same depth would look quiet and break the line. The
// registry's receipt time tells the two apart.
void count_repeat(TrendSeries& s) {
  const int64_t rx = registry().stream_rx_us(s.path);
  if (rx == 0 || rx == s.seen_rx_us) return;
  s.seen_rx_us = rx;
  if (s.acc_n > 0) return;
  const float v = lv_subject_get_float(s.sub);
  if (!has_reading(v)) return;
  s.last = v;
  s.last_ms = lv_tick_get();
  s.acc += v;
  s.acc_n++;
}

void trend_tick(TrendHistory* h) {
  count_repeat(h->a);
  h->a.sample(h->stale_ms);
  if (h->has_b) {
    count_repeat(h->b);
    h->b.sample(h->stale_ms);
  }
  for (TrendCtx* t : h->viewers) trend_refresh(t);
}

void trend_feed(TrendHistory* h, TrendSeries& s, float raw) {
  if (!has_reading(raw)) return;
  s.last = raw;
  s.last_ms = lv_tick_get();
  s.acc += raw;
  s.acc_n++;
  // The first reading draws at once instead of a period later.
  if (s.count == 0) {
    s.push(raw);
    s.acc = 0;
    s.acc_n = 0;
    for (TrendCtx* t : h->viewers) trend_refresh(t);
  }
}

void trend_value(TrendCtx* t, float raw) {
  const Zone* z = alert_zone(t->path, raw);
  lv_obj_set_style_text_color(t->value,
                              hex(z ? color_for_state(z->state) : t->colors.fg),
                              LV_PART_MAIN);
  if (has_reading(raw)) {
    lv_label_set_text_fmt(t->value, "%.*f", t->sa.decimals, t->sa.apply(raw));
  } else {
    lv_label_set_text(t->value, "—");
  }
}

void format_window(char* out, size_t n, int secs) {
  if (secs < 120) snprintf(out, n, "%d s", secs);
  else if (secs < 7200) snprintf(out, n, "%d min", secs / 60);
  else snprintf(out, n, "%d h", secs / 3600);
}

// Widgets with the same paths and window share one history.
std::string history_key(const char* path, const char* path2, int window_s) {
  return std::string(path) + '|' + path2 + '|' + std::to_string(window_s);
}

std::shared_ptr<TrendHistory> trend_history(const char* path,
                                            lv_subject_t* sub,
                                            const char* path2,
                                            lv_subject_t* sub2,
                                            const std::string& key,
                                            int window_s) {
  std::shared_ptr<TrendHistory> h = histories()[key].lock();
  if (h) return h;
  h = std::make_shared<TrendHistory>();
  h->key = key;
  h->has_b = sub2 != nullptr;
  h->a.path = path;
  h->a.sub = sub;
  if (sub2) {
    h->b.path = path2;
    h->b.sub = sub2;
  }
  const uint32_t period_ms = (uint32_t)window_s * 1000u / kTrendSamples;
  h->stale_ms = std::max(kTrendStaleMs, 3 * period_ms);
  TrendHistory* raw_h = h.get();
  h->timer = ui::every(period_ms, [raw_h]() { trend_tick(raw_h); });
  h->obs_a = lv_subject_add_observer(
      sub,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* h = static_cast<TrendHistory*>(lv_observer_get_user_data(obs));
        trend_feed(h, h->a, lv_subject_get_float(s));
      },
      raw_h);
  if (sub2) {
    h->obs_b = lv_subject_add_observer(
        sub2,
        [](lv_observer_t* obs, lv_subject_t* s) {
          auto* h = static_cast<TrendHistory*>(lv_observer_get_user_data(obs));
          trend_feed(h, h->b, lv_subject_get_float(s));
        },
        raw_h);
  }
  histories()[key] = h;
  return h;
}

}  // namespace

// ---- trend ----
//
// The reading large, and the last `window_s` seconds of it as a line with
// the area under it filled. `invert` draws larger values lower, so a depth
// trend shows the bottom rising. `limit` is a dashed line; `bind2` adds a
// second line in the accent colour on its own scale (TWS over TWD).
lv_obj_t* build_trend(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  const char* path = spec["bind"] | (const char*)nullptr;
  if (!path) { *err = "trend: bind required"; return nullptr; }
  lv_subject_t* sub = bind_float(ctx, path, err);
  if (!sub) return nullptr;
  const char* path2 = spec["bind2"] | (const char*)nullptr;
  lv_subject_t* sub2 = nullptr;
  if (path2 && *path2) {
    sub2 = bind_float(ctx, path2, err);
    if (!sub2) return nullptr;
  }
  const int window_s = std::clamp(spec["window_s"] | 600, 60, 86400);

  const Colors colors = parse_colors(spec);
  int w, h;
  lv_obj_t* root = make_tile(ctx.parent, spec, colors, 300, 200, &w, &h);
  if (root == nullptr) { *err = "out of memory"; return nullptr; }
  auto* t = new TrendCtx();
  t->root = root;
  t->colors = colors;
  t->path = path;
  t->small = is_small(w, h, 180, 130);
  t->invert = spec["invert"] | false;
  t->has_min = spec["min"].is<float>();
  t->has_max = spec["max"].is<float>();
  t->has_limit = spec["limit"].is<float>();
  t->vmin = spec["min"] | 0.f;
  t->vmax = spec["max"] | 0.f;
  t->limit = spec["limit"] | 0.f;
  t->sa = parse_scale(spec["display"], 1.f, 1, "");
  t->sb = parse_scale(spec["display2"], 1.f, 1, "");

  const std::string key = history_key(path, sub2 ? path2 : "", window_s);
  t->hist = trend_history(path, sub, path2, sub2, key, window_s);
  ctx.live_paths.keep(path);
  if (sub2) ctx.live_paths.keep(path2);
  t->hist->viewers.push_back(t);

  const char* cap = spec["label"] | (const char*)nullptr;
  if (t->small) {
    t->value = text(root, &jlp_font_28, colors.fg, "—");
    lv_obj_set_pos(t->value, 10, 6);
    t->x0 = 8;
    t->x1 = w - 9;
    t->y0 = 44;
    t->y1 = h - 9;
  } else {
    if (cap && *cap) caption(root, cap, w / 2);
    char win[24];
    format_window(win, sizeof(win), window_s);
    lv_obj_t* wl = text(root, &jlp_font_14, pal().muted, win);
    lv_obj_set_pos(wl, 10, 28);
    if (sub2) {
      t->value2 = text(root, &jlp_font_14, accent_hex(), "");
      lv_obj_align_to(t->value2, wl, LV_ALIGN_OUT_RIGHT_MID, 8, 0);
    }
    t->value = text(root, &jlp_font_36, colors.fg, "—");
    lv_obj_align(t->value, LV_ALIGN_TOP_RIGHT, -12, 4);
    if (t->sa.unit[0]) {
      lv_obj_t* u = text(root, &jlp_font_14, pal().muted, t->sa.unit);
      lv_obj_align(u, LV_ALIGN_TOP_RIGHT, -12, 46);
    }
    t->x0 = 12;
    t->x1 = w - 13;
    t->y0 = 68;
    const bool show_stats = (spec["stats"] | true) && h >= 160;
    t->y1 = h - (show_stats ? 30 : 12);
    if (show_stats) {
      t->stats = text(root, &jlp_font_14, pal().muted, "");
      lv_obj_set_pos(t->stats, 10, h - 24);
    }
    if (t->has_limit) {
      t->limit_l = text(root, &jlp_font_14, pal().zone[2], "");
      lv_label_set_text_fmt(t->limit_l, "%.*f %s", t->sa.decimals, t->limit,
                            t->sa.unit);
      lv_obj_set_x(t->limit_l, t->x0 + 4);
    }
  }
  t->y1 = std::max(t->y1, t->y0 + 10);

  lv_obj_add_event_cb(root, trend_draw, LV_EVENT_DRAW_MAIN_END, t);
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) {
        auto* t = static_cast<TrendCtx*>(lv_event_get_user_data(e));
        auto& v = t->hist->viewers;
        v.erase(std::remove(v.begin(), v.end(), t), v.end());
        delete t;
      },
      LV_EVENT_DELETE, t);

  trend_refresh(t);
  lv_subject_add_observer_obj(
      sub,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* t = static_cast<TrendCtx*>(lv_observer_get_user_data(obs));
        trend_value(t, lv_subject_get_float(s));
      },
      root, t);
  if (t->value2) {
    lv_subject_add_observer_obj(
        sub2,
        [](lv_observer_t* obs, lv_subject_t* s) {
          auto* t = static_cast<TrendCtx*>(lv_observer_get_user_data(obs));
          const float raw = lv_subject_get_float(s);
          if (has_reading(raw)) {
            lv_label_set_text_fmt(t->value2, "%.*f %s", t->sb.decimals,
                                  t->sb.apply(raw), t->sb.unit);
          } else {
            lv_label_set_text(t->value2, "");
          }
        },
        root, t);
  }
  return root;
}

// ---- history on tap ----
//
// A value tile with `history_s` keeps a trend history of its reading, the
// same one a trend widget with that path and window would show, and opens
// it as a trend in a window over the page when tapped. One window at a
// time; a tap anywhere closes it, and so does a new layout.

namespace {

constexpr uint32_t kHistoryOpenMs = 60000;

struct HistorySource {
  std::shared_ptr<TrendHistory> hist;
  std::string path;
  std::string label;
  std::string display;  // the spec's `display`, as JSON
  int window_s;
};

lv_obj_t* g_history_popup = nullptr;
const HistorySource* g_history_owner = nullptr;

void close_history() {
  if (g_history_popup) lv_obj_delete(g_history_popup);
}

// From an event of another object: the window may go in the same
// teardown (a deleted screen takes it along), and its own DELETE clears
// the pointer before this runs.
void close_history_later() {
  lv_async_call([](void*) { close_history(); }, nullptr);
}

void open_history(lv_obj_t* tile, const HistorySource* src) {
  close_history();
  lv_obj_t* scr = lv_obj_get_screen(tile);
  const int sw = lv_obj_get_width(scr), sh = lv_obj_get_height(scr);
  lv_obj_t* back = lv_obj_create(scr);
  lv_obj_remove_style_all(back);
  lv_obj_set_size(back, sw, sh);
  lv_obj_set_style_bg_color(back, lv_color_black(), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(back, LV_OPA_60, LV_PART_MAIN);
  lv_obj_set_clickable(back, true);
  lv_obj_set_scrollable(back, false);
  mark_touch_control(back);

  // The window takes most of the screen; the trend widget draws it.
  const int w = std::min(sw - 40, 760), h = std::min(sh - 40, 420);
  JsonDocument spec;
  spec["type"] = "trend";
  spec["bind"] = src->path;
  spec["window_s"] = src->window_s;
  spec["x"] = (sw - w) / 2;
  spec["y"] = (sh - h) / 2;
  spec["w"] = w;
  spec["h"] = h;
  if (!src->label.empty()) spec["label"] = src->label;
  if (!src->display.empty()) {
    JsonDocument disp;
    if (!deserializeJson(disp, src->display)) spec["display"] = disp;
  }
  std::set<std::string> live;
  BuildCtx ctx{back, registry(), live};
  std::string err;
  lv_obj_t* card = build_trend(ctx, spec.as<JsonObjectConst>(), &err);
  if (card == nullptr) {
    lv_obj_delete(back);
    return;
  }
  // Taps on the window close it too: they reach the backdrop.
  lv_obj_set_clickable(card, false);
  theme::dress_card(card);

  lv_timer_t* timer = lv_timer_create(
      [](lv_timer_t* t) {
        lv_obj_t* b = static_cast<lv_obj_t*>(lv_timer_get_user_data(t));
        lv_timer_delete(t);
        lv_obj_set_user_data(b, nullptr);
        lv_obj_delete(b);
      },
      kHistoryOpenMs, back);
  lv_obj_set_user_data(back, timer);
  lv_obj_add_event_cb(
      back, [](lv_event_t*) { close_history_later(); }, LV_EVENT_CLICKED,
      nullptr);
  lv_obj_add_event_cb(
      back,
      [](lv_event_t* e) {
        lv_obj_t* b = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
        auto* t = static_cast<lv_timer_t*>(lv_obj_get_user_data(b));
        if (t) lv_timer_delete(t);
        if (g_history_popup == b) {
          g_history_popup = nullptr;
          g_history_owner = nullptr;
        }
      },
      LV_EVENT_DELETE, nullptr);
  g_history_popup = back;
  g_history_owner = src;
}

// Taps on the tile's parts reach the tile.
void pass_taps_up(lv_obj_t* obj) {
  const uint32_t n = lv_obj_get_child_count(obj);
  for (uint32_t i = 0; i < n; i++) {
    lv_obj_t* c = lv_obj_get_child(obj, (int32_t)i);
    lv_obj_set_clickable(c, false);
    pass_taps_up(c);
  }
}

}  // namespace

void attach_history(BuildCtx& ctx, lv_obj_t* root, JsonObjectConst spec,
                    const char* path, lv_subject_t* sub) {
  const int window_s = spec["history_s"] | 0;
  if (root == nullptr || path == nullptr || window_s <= 0) return;
  ctx.live_paths.keep(path);
  const int win = std::clamp(window_s, 60, 86400);
  auto* src = new HistorySource{};
  src->hist = trend_history(path, sub, nullptr, nullptr,
                            history_key(path, "", win), win);
  src->path = path;
  src->label = spec["label"] | "";
  if (!spec["display"].isNull()) serializeJson(spec["display"], src->display);
  src->window_s = win;

  lv_obj_set_clickable(root, true);
  mark_touch_control(root);
  pass_taps_up(root);
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) {
        open_history(static_cast<lv_obj_t*>(lv_event_get_current_target(e)),
                     static_cast<const HistorySource*>(lv_event_get_user_data(e)));
      },
      LV_EVENT_CLICKED, src);
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) {
        auto* src = static_cast<HistorySource*>(lv_event_get_user_data(e));
        if (g_history_owner == src) {
          g_history_owner = nullptr;
          close_history_later();
        }
        delete src;
      },
      LV_EVENT_DELETE, src);
}

}  // namespace jlp
