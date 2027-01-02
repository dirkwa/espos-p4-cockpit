#pragma once

#include "lvgl.h"
#include <ArduinoJson.h>
#include <cstdint>
#include <set>
#include <string>

#include "../theme.h"

namespace jlp {

class SubjectRegistry;

// The binds a build collects. Each one goes into the layout's set, which
// the REST seed and the one-per-layout checks of the panel-local controls
// read, and into the set of the page being built: the panel subscribes
// only the page on screen, as espOS has far fewer subscriptions than a
// large layout has binds. keep() also marks a bind whose values must keep
// arriving while its page is hidden.
class BoundPaths {
 public:
  BoundPaths(std::set<std::string>& layout,
             std::set<std::string>* page = nullptr,
             std::set<std::string>* kept = nullptr)
      : layout_(layout), page_(page), kept_(kept) {}

  std::pair<std::set<std::string>::iterator, bool> insert(
      const std::string& path) {
    if (page_ != nullptr) page_->insert(path);
    return layout_.insert(path);
  }
  void keep(const std::string& path) {
    insert(path);
    if (kept_ != nullptr) kept_->insert(path);
  }

 private:
  std::set<std::string>& layout_;
  std::set<std::string>* page_;
  std::set<std::string>* kept_;
};

struct BuildCtx {
  lv_obj_t* parent;
  SubjectRegistry& reg;
  BoundPaths live_paths;
};

// Construct a single widget from `spec` under `ctx.parent`. Returns the
// new widget root, or nullptr on validation failure (with the cause in
// `*err`). Caller owns failure recovery (tear down the build, keep the
// previous screen).
lv_obj_t* build_widget(BuildCtx& ctx, JsonObjectConst spec, std::string* err);

// A widget that acts the moment it is touched (a button without hold_ms)
// keeps the press: a page or edge swipe that starts on it does not turn
// the page, or the press it has already sent would end in a page change.
// Marked with LV_STATE_USER_2, which no style targets.
inline void mark_press_keeper(lv_obj_t* obj) {
  lv_obj_set_state_user_2(obj, true);
}
inline bool is_press_keeper(const lv_obj_t* obj) {
  return lv_obj_is_state_user_2(obj);
}

// Widget roots that are plain objects but act on touch (button, voice)
// carry LV_STATE_USER_1, so panel-wide gestures such as the settings hold
// leave them alone. No style targets that state. Controls built from LVGL's
// own classes (switch, slider) are recognised by their class.
inline void mark_touch_control(lv_obj_t* obj) {
  lv_obj_set_state_user_1(obj, true);
}
inline bool is_touch_control(const lv_obj_t* obj) {
  return lv_obj_is_state_user_1(obj);
}

// Parse "#rrggbb" or "#rgb" into a 24-bit hex color. Returns true on
// success; on failure (missing field, malformed) leaves *out untouched.
// Exported so layout_manager can reuse it for the screen background,
// which lives outside a widget spec.
bool parse_hex_color(const char* s, uint32_t* out);

// A widget whose value is gone (no reading: never one, the server's null,
// the stream lost, no subscription, stale) is dimmed, and its `control`, if
// any, takes no touch: whatever it would command, nothing confirms. `gone`
// false undoes both.
void show_no_response(lv_obj_t* tile, lv_obj_t* control, bool gone);

// Per-widget color overrides. Hex strings in spec ("#rrggbb" or "#rgb").
// bg_color tints the tile background; fg_color tints the value text.
// SK zones still take precedence — these are only fallbacks when no
// zone matches (or when no bind/no zones are configured).
struct TileColors {
  uint32_t bg;
  uint32_t fg;
  // Whether the spec actually carried the field, rather than inferred from
  // the value: a spec asking for exactly the default colour is a deliberate
  // choice and must not be treated as absent.
  bool bg_explicit;
  bool fg_explicit;
};
TileColors parse_tile_colors(JsonObjectConst spec);

// The theme colors currently in effect, for save/restore around a layout
// build that may fail. apply_theme() has to run BEFORE widgets are built so
// they pick up the new colors, but a build that fails leaves the previous
// layout on screen -- its still-live widgets would then read the rejected
// layout's theme on their next update.
struct ThemeColors {
  bool fg_set = false;
  uint32_t fg = 0;
  bool accent_set = false;
  uint32_t accent = 0;
  theme::Mode mode = theme::Mode::Auto;
  theme::Mode day_base = theme::Mode::Day;
  theme::Style style = theme::Style::Solid;
};
ThemeColors current_theme();
void restore_theme(const ThemeColors& t);

// Take the layout's top-level `theme`: `mode` (auto/day/dark/night),
// `day_base` (what auto shows by day) and the fg/accent overrides. A null
// object (or one missing a field) resets that field to the default rather
// than carrying over the previous layout's. Re-initialises LVGL's default
// theme, so call it before building widgets.
void apply_theme(JsonObjectConst theme);

// Tell any "stream" widgets that are direct children of `container` whether
// their screen is visible. Streaming runs ONLY while visible; the layout
// manager calls this from the screen switcher and after a layout swap.
// UI thread only.
void stream_widgets_notify_visibility(lv_obj_t* container, bool visible);

}  // namespace jlp
