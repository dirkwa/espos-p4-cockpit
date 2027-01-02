#include "widget_factory.h"
#include "level_widgets.h"
#include "chart_widget.h"
#include "helm_widgets.h"
#include "info_widgets.h"
#include "sail_widgets.h"
#include "../fonts/jlp_fonts.h"
#include "../scale.h"

#include <math.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include "cockpit_hal/ui.h"
#include "esp_timer.h"
#include "espos_cfg_keys.h"
#include "espos_config.h"
#include "espos_sk.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

namespace ui = cockpit_hal::ui;

#include "../audio/chime.h"
#include "../audio/voice_control.h"
#include "../net/drop_here.h"
#include "../net/sk_put.h"
#include "../net/stream_client.h"
#include "../notifications_registry.h"
#include "../subject_registry.h"
#include "../theme.h"
#include "../zone_registry.h"

namespace jlp {

// Dimmed far enough to read as out of service next to live tiles, yet
// with its caption still legible, so the crew sees what is missing.
constexpr lv_opa_t kNoResponseOpa = LV_OPA_40;

void show_no_response(lv_obj_t* tile, lv_obj_t* control, bool gone) {
  // Called on every value; a style set, even to the same value, redraws.
  const lv_opa_t opa = gone ? kNoResponseOpa : LV_OPA_COVER;
  if (lv_obj_get_style_opa(tile, LV_PART_MAIN) != opa) {
    lv_obj_set_style_opa(tile, opa, LV_PART_MAIN);
  }
  if (control == nullptr) return;
  if (lv_obj_has_state(control, LV_STATE_DISABLED) == gone) return;
  if (gone) {
    lv_obj_add_state(control, LV_STATE_DISABLED);
    lv_obj_remove_flag(control, LV_OBJ_FLAG_CLICKABLE);
  } else {
    lv_obj_remove_state(control, LV_STATE_DISABLED);
    lv_obj_add_flag(control, LV_OBJ_FLAG_CLICKABLE);
  }
}

namespace {

// The layout's `theme.fg` / `theme.accent`, laid over the palette. Night
// ignores them: a custom color there would undo the red.
ThemeColors g_theme{};

bool overrides_apply() { return theme::palette().mode != theme::Mode::Night; }
uint32_t fg_hex() {
  return g_theme.fg_set && overrides_apply() ? g_theme.fg : theme::palette().fg;
}
uint32_t accent_hex() {
  return g_theme.accent_set && overrides_apply() ? g_theme.accent
                                                 : theme::palette().accent;
}
uint32_t muted_hex() { return theme::palette().muted; }
uint32_t tile_hex() { return theme::palette().tile; }
uint32_t edge_hex() { return theme::palette().edge; }
uint32_t track_hex() { return theme::palette().track; }

constexpr int32_t kBarSteps = 1000;  // LVGL bar/arc integer range

using Colors = TileColors;
Colors parse_colors(JsonObjectConst spec) { return parse_tile_colors(spec); }

struct Disp {
  float scale;
  float offset;
  int decimals;
  char unit[12];
  char path[80];  // bind path, for zone lookups in observers
};

Disp parse_display(JsonObjectConst spec) {
  Disp d{1.f, 0.f, 1, "", ""};
  JsonObjectConst display = spec["display"];
  if (!display.isNull()) {
    d.scale = display["scale"] | 1.f;
    d.offset = display["offset"] | 0.f;
    d.decimals = display["decimals"] | 1;
    snprintf(d.unit, sizeof(d.unit), "%s", display["unit"] | "");
  }
  snprintf(d.path, sizeof(d.path), "%s", spec["bind"] | "");
  return d;
}

void apply_geometry(lv_obj_t* obj, JsonObjectConst spec) {
  lv_obj_set_pos(obj, px(spec["x"] | 0), px(spec["y"] | 0));
  lv_obj_set_size(obj, px(spec["w"] | 120), px(spec["h"] | 60));
}

// A layout's font size, in layout pixels, as a font. The panel has only
// its compiled sizes (fonts/jlp_fonts.h: 14, 16, 20, 28 and 36 px) and
// takes the closest one below `desired`, so tiles don't overflow when the
// operator picks a larger-than-fits value; `fallback` is the font used
// when the spec doesn't specify (preserves existing per-widget defaults).
const lv_font_t* resolve_font(int desired_px, const lv_font_t* fallback) {
  if (desired_px <= 0) return fallback;
  return font(desired_px);
}

// Read `display.font_size` if present; otherwise return fallback.
const lv_font_t* font_from_spec(JsonObjectConst spec,
                                const lv_font_t* fallback) {
  JsonObjectConst display = spec["display"];
  if (display.isNull()) return fallback;
  int sz = display["font_size"] | 0;
  return resolve_font(sz, fallback);
}

// Returns the zone-coded color for `display_value` on `path`, or
// `fallback` if the path has no zones or value is outside all zones.
uint32_t zone_color(const char* path, float display_value, uint32_t fallback) {
  if (!path || !*path) return fallback;
  const Zone* z = zones().match(path, display_value);
  return z ? color_for_state(z->state) : fallback;
}

// Zone tint for a whole tile (label, value). Night keeps the tile dark
// below alarm and draws alert and warn as a red border instead, so a
// warning doesn't light up the cockpit; alarm and emergency still fill.
// `text` is the value label; the tile's other labels are caption and unit.
void paint_tile_zone(lv_obj_t* tile, lv_obj_t* text, const char* path,
                     float raw, const Colors& c, int idle_border_w) {
  const Zone* z = (path && *path) ? zones().match(path, raw) : nullptr;
  uint32_t bg = c.bg, ink = c.fg, edge = edge_hex();
  int border_w = idle_border_w;
  if (z) {
    const uint32_t fill = color_for_state(z->state);
    const bool night = theme::palette().mode == theme::Mode::Night;
    if (night && (z->state == ZoneState::Alert || z->state == ZoneState::Warn)) {
      edge = z->state == ZoneState::Warn ? theme::palette().fg : muted_hex();
      border_w = 3;
    } else if (!night || z->state == ZoneState::Alarm ||
               z->state == ZoneState::Emergency) {
      bg = fill;
      ink = theme::ink_on(fill);
    }
  }
  lv_obj_set_style_bg_color(tile, lv_color_hex(bg), LV_PART_MAIN);
  lv_obj_set_style_border_color(tile, lv_color_hex(edge), LV_PART_MAIN);
  lv_obj_set_style_border_width(tile, px(border_w), LV_PART_MAIN);
  lv_obj_set_style_border_opa(tile, LV_OPA_COVER, LV_PART_MAIN);
  // A night warning's border is the warning; anything else keeps the rim.
  if (border_w == idle_border_w) theme::glass_rim(tile);
  // Caption and unit are muted on the plain tile, but muted grey on an
  // orange or red fill can't be read: they take the fill's ink too.
  const bool filled = bg != c.bg;
  for (uint32_t i = 0; i < lv_obj_get_child_count(tile); i++) {
    lv_obj_t* child = lv_obj_get_child(tile, i);
    if (!lv_obj_check_type(child, &lv_label_class)) continue;
    const uint32_t col = child == text ? ink : (filled ? ink : muted_hex());
    lv_obj_set_style_text_color(child, lv_color_hex(col), LV_PART_MAIN);
  }
}

// LVGL's default theme draws the switch track grey and the knob white,
// which glares at night. Take both from the palette.
void style_switch(lv_obj_t* sw) {
  const theme::Palette& p = theme::palette();
  const bool night = p.mode == theme::Mode::Night;
  lv_obj_set_style_bg_color(sw, lv_color_hex(p.track), LV_PART_MAIN);
  lv_obj_set_style_bg_color(sw, lv_color_hex(night ? p.muted : 0xffffff),
                            LV_PART_KNOB);
}

// Map a display-space value into [0, kBarSteps] for LVGL.
int32_t scale_to_steps(float display_value, float min, float max) {
  if (max <= min) return 0;
  float n = (display_value - min) / (max - min);
  if (n < 0) n = 0;
  if (n > 1) n = 1;
  return (int32_t)(n * kBarSteps + 0.5f);
}

// ---- label ----
//
// Render modes:
//   - caption only (no `bind`)     -> one large-font line of static text
//   - bind only   (no `label`)     -> body text large-font, centered
//   - both                         -> small-font caption on top, body
//                                     below (typical HMI tile layout)
//
// Body text is the formatted value. `show_description` opts into the SK
// meta `description` instead, for a path where the published name is what
// operators read off the physical relay -- `electrical.switches.bank.213.1
// .state` as "BMS DnC" rather than "1.0". Opt-in because the reverse
// default silently hid the value on every path that publishes a name.
// The tile background is zone-tinted from the current value, same as
// toggle / arc / bar.
lv_obj_t* build_label(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  const char* path = spec["bind"] | (const char*)nullptr;
  const char* caption = spec["label"] | (const char*)nullptr;
  const Colors colors = parse_colors(spec);
  const bool show_description = spec["show_description"] | false;

  // No bind: single static text label, return that directly.
  if (!path) {
    lv_obj_t* lbl = lv_label_create(ctx.parent);
    apply_geometry(lbl, spec);
    lv_obj_set_style_text_color(lbl, lv_color_hex(colors.fg), LV_PART_MAIN);
    lv_obj_set_style_text_font(
        lbl, font_from_spec(spec, font(28)), LV_PART_MAIN);
    lv_label_set_text(lbl, caption ? caption : "");
    return lbl;
  }

  lv_subject_t* sub = ctx.reg.get_or_create(path, SubjectKind::Float);
  if (!sub) { *err = std::string("kind conflict on ") + path; return nullptr; }
  ctx.live_paths.insert(path);

  lv_obj_t* root = lv_obj_create(ctx.parent);
  apply_geometry(root, spec);
  lv_obj_set_style_bg_color(root, lv_color_hex(colors.bg), LV_PART_MAIN);
  lv_obj_set_style_border_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_pad(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(root, px(6), LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, px(4), LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);

  if (caption && *caption) {
    lv_obj_t* cap = lv_label_create(root);
    lv_obj_set_style_text_color(cap, lv_color_hex(muted_hex()), LV_PART_MAIN);
    lv_obj_set_style_text_font(cap, font(14), LV_PART_MAIN);
    lv_label_set_text(cap, caption);
    lv_obj_align(cap, LV_ALIGN_TOP_LEFT, 0, 0);
  }

  lv_obj_t* val = lv_label_create(root);
  lv_obj_set_style_text_color(val, lv_color_hex(colors.fg), LV_PART_MAIN);
  lv_obj_set_style_text_font(
      val, font_from_spec(spec, font(28)), LV_PART_MAIN);
  // If a description is already in the registry (loaded via REST
  // fetch on layout apply), show it immediately so the widget is
  // legible before — or even without — the first value delta. Slow-
  // updating SK paths (switch states, SOC) might not see a delta
  // for a long time; without this the label sits at "—" until the
  // value changes, which can be never.
  if (show_description) {
    const std::string& desc = zones().description(std::string(path));
    lv_label_set_text(val, desc.empty() ? "—" : desc.c_str());
  } else {
    lv_label_set_text(val, "—");
  }
  if (caption && *caption) {
    lv_obj_align(val, LV_ALIGN_TOP_LEFT, 0, px(20));
  } else {
    lv_obj_center(val);
  }

  // The observer needs both the value-label and the tile root so it
  // can update the text and the bg color on each delta. Stash both on
  // the value label.
  struct LabelCtx {
    Disp d;
    lv_obj_t* tile;
    Colors colors;
    bool show_description;
  };
  auto* lctx = new LabelCtx{parse_display(spec), root, colors, show_description};
  lv_obj_set_user_data(val, lctx);
  lv_obj_add_event_cb(
      val,
      [](lv_event_t* e) {
        delete static_cast<LabelCtx*>(lv_obj_get_user_data(
            static_cast<lv_obj_t*>(lv_event_get_target(e))));
      },
      LV_EVENT_DELETE, nullptr);

  lv_subject_add_observer_obj(
      sub,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* w = lv_observer_get_target_obj(obs);
        auto* lc = static_cast<LabelCtx*>(lv_obj_get_user_data(w));
        float raw = lv_subject_get_float(s);
        bool wrote_desc = false;
        if (lc->show_description) {
          const std::string& desc = zones().description(lc->d.path);
          if (!desc.empty()) {
            lv_label_set_text(w, desc.c_str());
            wrote_desc = true;
          }
        }
        if (!has_reading(raw)) {
          if (!wrote_desc) lv_label_set_text(w, "—");
          // A value that went stale must not leave its zone's tint
          // behind: the tile goes back to its plain colours.
          if (lv_obj_is_valid(lc->tile)) {
            paint_tile_zone(lc->tile, w, nullptr, raw, lc->colors, 0);
          }
          return;
        }
        float v = raw * lc->d.scale + lc->d.offset;
        if (!wrote_desc) {
          lv_label_set_text_fmt(w, "%.*f %s", lc->d.decimals, v, lc->d.unit);
        }
        // Zones are in raw SK units (e.g. ratio 0..1 for SOC); match
        // against raw. Fall back to the spec'd bg_color when no zone
        // matches — zone always wins to keep alarms visible.
        //
        // tile is a SIBLING object (the root), not the observer's own
        // target. LVGL deletes a parent's children in list order, so
        // during a layout swap the tile can be freed before this
        // observer's target label — and lv_subject_add_observer_obj
        // delivers a synchronous notify on registration. A value
        // delta in flight during the swap then fires this callback
        // against a freed tile → Load access fault in get_local_style.
        // Guard the sibling deref; the observer auto-unsubscribes on
        // its own target's delete, so `w` above is always valid here.
        if (!lv_obj_is_valid(lc->tile)) return;
        paint_tile_zone(lc->tile, w, lc->d.path, raw, lc->colors, 0);
      },
      val, nullptr);

  return root;
}

// ---- value ----
//
// Big-number readout tile. Exists alongside `label` because the two answer
// different questions: `value` is for a number read at a glance from across
// the cockpit, so it is always number-first and has no `show_description`;
// `label` is caption-first and can show a published name instead.
//
// Zone state tints the WHOLE tile background, matching the helm convention
// "if it's red, look at it now".
//
// Schema fields: x, y, w, h, label?, bind (required), display? (with
// scale/offset/decimals/unit auto-prefilled by the designer from SK
// displayUnits + unitsPreferences), bg_color?, fg_color?.
lv_obj_t* build_value(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  const char* path = spec["bind"] | (const char*)nullptr;
  if (!path) { *err = "value: bind required"; return nullptr; }
  const char* caption = spec["label"] | (const char*)nullptr;
  const Colors colors = parse_colors(spec);

  lv_subject_t* sub = ctx.reg.get_or_create(path, SubjectKind::Float);
  if (!sub) { *err = std::string("kind conflict on ") + path; return nullptr; }
  ctx.live_paths.insert(path);

  lv_obj_t* root = lv_obj_create(ctx.parent);
  apply_geometry(root, spec);
  lv_obj_set_style_bg_color(root, lv_color_hex(colors.bg), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(root, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_border_color(root, lv_color_hex(edge_hex()), LV_PART_MAIN);
  lv_obj_set_style_border_width(root, px(1), LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_pad(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(root, px(6), LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, px(6), LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);

  if (caption && *caption) {
    lv_obj_t* cap = lv_label_create(root);
    lv_obj_set_style_text_color(cap, lv_color_hex(muted_hex()), LV_PART_MAIN);
    lv_obj_set_style_text_font(cap, font(14), LV_PART_MAIN);
    lv_label_set_text(cap, caption);
    lv_obj_align(cap, LV_ALIGN_TOP_LEFT, 0, 0);
  }

  // Big centered value. Font size: explicit `display.font_size`
  // wins; otherwise auto-scale with tile height so a tall tile
  // reads from across the cockpit.
  int box_h = spec["h"] | 60;
  const lv_font_t* default_big = font(28);
  if (box_h < 60) default_big = font(20);
  if (box_h < 40) default_big = font(16);
  const lv_font_t* big_font = font_from_spec(spec, default_big);
  lv_obj_t* val = lv_label_create(root);
  lv_obj_set_style_text_color(val, lv_color_hex(colors.fg), LV_PART_MAIN);
  lv_obj_set_style_text_font(val, big_font, LV_PART_MAIN);
  lv_label_set_text(val, "—");
  lv_obj_center(val);

  // Unit label flush bottom-right. The big number stays the focal
  // point; unit is informational only.
  lv_obj_t* unit_lbl = lv_label_create(root);
  lv_obj_set_style_text_color(unit_lbl, lv_color_hex(muted_hex()),
                              LV_PART_MAIN);
  lv_obj_set_style_text_font(unit_lbl, font(14),
                             LV_PART_MAIN);
  lv_label_set_text(unit_lbl, "");
  lv_obj_align(unit_lbl, LV_ALIGN_BOTTOM_RIGHT, 0, 0);

  struct ValueCtx {
    Disp d;
    lv_obj_t* tile;
    lv_obj_t* unit_lbl;
    Colors colors;
  };
  auto* vctx = new ValueCtx{parse_display(spec), root, unit_lbl, colors};
  lv_obj_set_user_data(val, vctx);
  lv_obj_add_event_cb(
      val,
      [](lv_event_t* e) {
        delete static_cast<ValueCtx*>(lv_obj_get_user_data(
            static_cast<lv_obj_t*>(lv_event_get_target(e))));
      },
      LV_EVENT_DELETE, nullptr);
  lv_subject_add_observer_obj(
      sub,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* w = lv_observer_get_target_obj(obs);
        auto* vc = static_cast<ValueCtx*>(lv_obj_get_user_data(w));
        float raw = lv_subject_get_float(s);
        if (!has_reading(raw)) {
          lv_label_set_text(w, "—");
          if (lv_obj_is_valid(vc->tile)) {
            paint_tile_zone(vc->tile, w, nullptr, raw, vc->colors, 1);
          }
          return;
        }
        float v = raw * vc->d.scale + vc->d.offset;
        // Big number: just the formatted value, no unit (unit sits
        // in its own bottom-right label so it doesn't grow / shrink
        // the centered text when the value width changes).
        lv_label_set_text_fmt(w, "%.*f", vc->d.decimals, v);
        // unit_lbl and tile are SIBLING objects, not the observer's
        // own target. During a layout swap LVGL can free them before
        // this observer's target label, and the synchronous notify
        // from lv_subject_add_observer_obj (or a value delta arriving
        // mid-swap) then derefs freed memory → Load access fault in
        // get_local_style. Guard each sibling; `w` is always valid
        // (the observer auto-unsubscribes on its target's delete).
        if (lv_obj_is_valid(vc->unit_lbl)) {
          // Unit label: kept separate; set once is enough but cheap.
          lv_label_set_text(vc->unit_lbl, vc->d.unit);
        }
        if (!lv_obj_is_valid(vc->tile)) return;
        // Zone tint paints the whole tile bg. Raw value matched
        // against raw-unit zones (firmware convention). Falls back
        // to spec'd bg_color when no zone matches.
        paint_tile_zone(vc->tile, w, vc->d.path, raw, vc->colors, 1);
      },
      val, nullptr);

  attach_history(ctx, root, spec, path, sub);
  return root;
}

// ---- toggle ----
//
// Requires `bind` (Int subject). No optimistic latch — visual state
// follows the subscription only. PUT path (tap → server PUT → echo
// back) lands in step 7.
namespace {
// Switch-tile chrome, shared by @audio_mute and the mute_speaker/mute_mic
// tiles so their captions get the same treatment.
constexpr int kSwitchW = 60;
constexpr int kSwitchH = 30;
constexpr int kTilePad = 8;

// Space left for the caption once the switch and padding are taken. Layouts
// may omit w (JLP default 120), which leaves only ~44 px — less than
// "SPEAKER" needs — so the caller clips instead of drawing under the switch.
int label_width_for(JsonObjectConst spec) {
  const int w = spec["w"] | 120;
  const int avail = w - (kTilePad * 2) - kSwitchW - 4;  // 4 = breathing room
  return avail > 16 ? avail : 16;
}
}  // namespace
}  // namespace (anonymous, outer)

bool parse_hex_color(const char* s, uint32_t* out) {
  if (!s || *s != '#') return false;
  const char* h = s + 1;
  size_t n = strlen(h);
  if (n != 3 && n != 6) return false;
  uint32_t v = 0;
  for (size_t i = 0; i < n; i++) {
    char c = h[i];
    uint32_t d;
    if      (c >= '0' && c <= '9') d = c - '0';
    else if (c >= 'a' && c <= 'f') d = 10 + c - 'a';
    else if (c >= 'A' && c <= 'F') d = 10 + c - 'A';
    else return false;
    v = (v << 4) | d;
  }
  if (n == 3) {
    // expand 0xRGB to 0xRRGGBB
    uint32_t r = (v >> 8) & 0xF, g = (v >> 4) & 0xF, b = v & 0xF;
    v = (r << 20) | (r << 16) | (g << 12) | (g << 8) | (b << 4) | b;
  }
  *out = v;
  return true;
}

ThemeColors current_theme() { return g_theme; }

void restore_theme(const ThemeColors& t) {
  g_theme = t;
  theme::g_layout_mode = t.mode;
  theme::g_day_base = t.day_base;
  theme::g_layout_style = t.style;
  theme::sync_lvgl_theme();
}

void apply_theme(JsonObjectConst spec) {
  // Start from the defaults so a layout that omits `theme` (or a field of
  // it) doesn't inherit the previous layout's choice.
  ThemeColors t{};
  if (!spec.isNull()) {
    t.fg_set = parse_hex_color(spec["fg"] | (const char*)nullptr, &t.fg);
    t.accent_set =
        parse_hex_color(spec["accent"] | (const char*)nullptr, &t.accent);
    theme::parse_mode(spec["mode"] | (const char*)nullptr, &t.mode);
    theme::parse_style(spec["style"] | (const char*)nullptr, &t.style);
    theme::Mode base = theme::Mode::Day;
    if (theme::parse_mode(spec["day_base"] | (const char*)nullptr, &base)) {
      t.day_base = base == theme::Mode::Dark ? theme::Mode::Dark
                                             : theme::Mode::Day;
    } else if (!spec["bg"].isNull() || !spec["fg"].isNull() ||
               !spec["accent"].isNull()) {
      // Colors from before the themes were picked against the dark
      // panel; a light fg on the white day tiles would vanish.
      t.day_base = theme::Mode::Dark;
    }
  }
  restore_theme(t);
}

namespace {

// Panel-local audio-mute toggle (bind "@audio_mute"). Same look as a
// normal toggle, but ON = muted (chime suppressed on this panel, current
// and future) with no SK path behind it — it reads and writes
// chime().muted() directly. Authoritative local state, so no
// subscription and no reconcile timer.
//
// Unlike the mute_speaker/mute_mic tiles, this one stays ON = muted: its
// caption says what the switch DOES ("MUTE CHIME"), not what the hardware
// is, so ON reading as "muting" is the consistent reading. Those two are
// captioned SPEAKER/MIC and had to invert to match.
lv_obj_t* build_audio_mute_toggle(BuildCtx& ctx, JsonObjectConst spec,
                                  std::string* err) {
  // Only one mute control per layout: each switch snapshots
  // chime().muted() at build time, so two would drift out of sync (tap
  // one, the other's visual is stale and inverts on its next tap).
  // live_paths is layout-scoped, so this resets on each apply.
  if (!ctx.live_paths.insert("@audio_mute").second) {
    *err = "toggle: only one @audio_mute per layout";
    return nullptr;
  }
  const Colors colors = parse_colors(spec);
  lv_obj_t* root = lv_obj_create(ctx.parent);
  apply_geometry(root, spec);
  lv_obj_set_style_bg_color(root, lv_color_hex(colors.bg), LV_PART_MAIN);
  lv_obj_set_style_border_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_pad(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(root, px(6), LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, px(8), LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);

  const char* caption = spec["label"] | "MUTE CHIME";
  lv_obj_t* l = lv_label_create(root);
  lv_obj_set_style_text_color(l, lv_color_hex(colors.fg), LV_PART_MAIN);
  lv_obj_set_style_text_font(l, font_from_spec(spec, font(20)),
                             LV_PART_MAIN);
  lv_label_set_text(l, caption);
  // "MUTE CHIME" is wider than the default tile leaves room for; clip rather
  // than run under the switch.
  lv_obj_set_width(l, px(label_width_for(spec)));
  lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
  lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);

  lv_obj_t* sw = lv_switch_create(root);
  style_switch(sw);
  lv_obj_set_size(sw, px(kSwitchW), px(kSwitchH));
  lv_obj_align(sw, LV_ALIGN_RIGHT_MID, 0, 0);
  if (chime().muted()) lv_obj_add_state(sw, LV_STATE_CHECKED);

  lv_obj_add_event_cb(
      sw,
      [](lv_event_t* e) {
        auto* w = static_cast<lv_obj_t*>(lv_event_get_target(e));
        bool on = lv_obj_has_state(w, LV_STATE_CHECKED);  // post-flip state
        chime().set_muted(on);
      },
      LV_EVENT_VALUE_CHANGED, nullptr);
  return root;
}

namespace {
// Shared chrome for a panel-local toggle tile (caption left, switch right,
// no SK path). Returns the switch so the caller wires its VALUE_CHANGED.
lv_obj_t* make_local_toggle(BuildCtx& ctx, JsonObjectConst spec,
                            const char* default_caption, bool initial_on) {
  const Colors colors = parse_colors(spec);
  lv_obj_t* root = lv_obj_create(ctx.parent);
  apply_geometry(root, spec);
  lv_obj_set_style_bg_color(root, lv_color_hex(colors.bg), LV_PART_MAIN);
  lv_obj_set_style_border_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(root, px(6), LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, px(8), LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);

  const char* caption = spec["label"] | default_caption;
  lv_obj_t* l = lv_label_create(root);
  lv_obj_set_style_text_color(l, lv_color_hex(colors.fg), LV_PART_MAIN);
  lv_obj_set_style_text_font(l, font_from_spec(spec, font(20)),
                             LV_PART_MAIN);
  lv_label_set_text(l, caption);
  // Bound the caption to what is left after the switch and padding, and dot
  // it rather than let it run under the switch: at the documented default
  // width (120) only ~44 px remain, which "SPEAKER" already exceeds.
  lv_obj_set_width(l, px(label_width_for(spec)));
  lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
  lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);

  lv_obj_t* sw = lv_switch_create(root);
  style_switch(sw);
  lv_obj_set_size(sw, px(kSwitchW), px(kSwitchH));
  lv_obj_align(sw, LV_ALIGN_RIGHT_MID, 0, 0);
  if (initial_on) lv_obj_add_state(sw, LV_STATE_CHECKED);
  lv_obj_set_user_data(root, sw);  // let callers return root but reach sw
  return root;
}
}  // namespace

// `speaker` — panel-local speaker switch. ON = speaker works, OFF = silent.
// Accepts the older `mute_speaker` kind as an alias; the tile behaved this way
// under that name too, which is exactly why it was renamed.
lv_obj_t* build_speaker(BuildCtx& ctx, JsonObjectConst spec,
                        std::string* err) {
  // One per layout: each switch snapshots voice().speaker_muted() at build
  // time, so a second would drift out of sync (like @audio_mute). The
  // sentinel keeps its old name deliberately -- it never appears on the wire,
  // and sharing it with the mute_speaker alias is what stops a layout using
  // both spellings from getting two switches.
  if (!ctx.live_paths.insert("@mute_speaker").second) {
    *err = "speaker: only one per layout";
    return nullptr;
  }
  lv_obj_t* root =
      make_local_toggle(ctx, spec, "SPEAKER", !voice().speaker_muted());
  lv_obj_t* sw = static_cast<lv_obj_t*>(lv_obj_get_user_data(root));
  lv_obj_add_event_cb(
      sw,
      [](lv_event_t* e) {
        auto* w = static_cast<lv_obj_t*>(lv_event_get_target(e));
        voice().set_speaker_muted(!lv_obj_has_state(w, LV_STATE_CHECKED));
      },
      LV_EVENT_VALUE_CHANGED, nullptr);
  return root;
}

// `mic` — panel-local mic switch / privacy control. ON = mic live, OFF = the
// mic never streams (push-to-talk and wake-word both suppressed). Accepts the
// older `mute_mic` kind as an alias.
lv_obj_t* build_mic(BuildCtx& ctx, JsonObjectConst spec,
                    std::string* err) {
  // One per layout; shared with the mute_mic alias. See build_speaker.
  if (!ctx.live_paths.insert("@mute_mic").second) {
    *err = "mic: only one per layout";
    return nullptr;
  }
  lv_obj_t* root = make_local_toggle(ctx, spec, "MIC", !voice().mic_muted());
  lv_obj_t* sw = static_cast<lv_obj_t*>(lv_obj_get_user_data(root));
  lv_obj_add_event_cb(
      sw,
      [](lv_event_t* e) {
        auto* w = static_cast<lv_obj_t*>(lv_event_get_target(e));
        voice().set_mic_muted(!lv_obj_has_state(w, LV_STATE_CHECKED));
      },
      LV_EVENT_VALUE_CHANGED, nullptr);
  return root;
}

// `volume` — draggable speaker-volume slider (0-100), applied at the codec via
// voice().set_volume. Panel-local; caption above the bar.
lv_obj_t* build_volume(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  (void)err;
  const Colors colors = parse_colors(spec);
  lv_obj_t* root = lv_obj_create(ctx.parent);
  apply_geometry(root, spec);
  lv_obj_set_style_bg_color(root, lv_color_hex(colors.bg), LV_PART_MAIN);
  lv_obj_set_style_border_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(root, px(6), LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, px(8), LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);

  const char* caption = spec["label"] | "VOLUME";
  lv_obj_t* l = lv_label_create(root);
  lv_obj_set_style_text_color(l, lv_color_hex(colors.fg), LV_PART_MAIN);
  lv_obj_set_style_text_font(l, font_from_spec(spec, font(20)),
                             LV_PART_MAIN);
  lv_label_set_text(l, caption);
  lv_obj_align(l, LV_ALIGN_TOP_LEFT, 0, 0);

  lv_obj_t* sld = lv_slider_create(root);
  lv_slider_set_range(sld, 0, 100);
  lv_slider_set_value(sld, voice().volume(), LV_ANIM_OFF);
  lv_obj_set_width(sld, LV_PCT(100));
  lv_obj_align(sld, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_obj_set_style_bg_color(sld, lv_color_hex(colors.fg), LV_PART_INDICATOR);
  lv_obj_set_style_bg_color(sld, lv_color_hex(colors.fg), LV_PART_KNOB);

  // Track the drag live so the level follows the knob, but only write it to
  // NVS on release: VALUE_CHANGED fires per pixel, and persisting each step
  // would put a whole sweep's worth of writes through the flash.
  lv_obj_add_event_cb(
      sld,
      [](lv_event_t* e) {
        auto* w = static_cast<lv_obj_t*>(lv_event_get_target(e));
        voice().set_volume((uint8_t)lv_slider_get_value(w), /*persist=*/false);
      },
      LV_EVENT_VALUE_CHANGED, nullptr);
  auto commit_cb = [](lv_event_t* e) {
    auto* w = static_cast<lv_obj_t*>(lv_event_get_target(e));
    voice().set_volume((uint8_t)lv_slider_get_value(w), /*persist=*/true);
  };
  lv_obj_add_event_cb(sld, commit_cb, LV_EVENT_RELEASED, nullptr);
  // A drag that leaves the widget never emits RELEASED; without this the
  // last level would apply but never persist.
  lv_obj_add_event_cb(sld, commit_cb, LV_EVENT_PRESS_LOST, nullptr);
  return root;
}

// ---- slider ----
//
// volume's look and feel (caption + full-width draggable slider) bound to
// an arbitrary SK path instead of the panel's own audio codec. Combines
// arc/bar's read side (subject-driven knob position, display scale/offset,
// zone tint) with a PUT-on-release write side.
//
// While the user is actively dragging, subject updates are ignored so an
// in-flight SK echo can't fight the gesture (`dragging` gate below); on
// release the raw value is PUT (inverse of the display transform:
// raw = (v - offset) / scale) and the subject resumes driving the knob —
// which self-corrects if the PUT is ever rejected, with no separate
// reconcile timer needed (unlike toggle, whose binary LVGL self-flip quirk
// that timer exists for doesn't apply to a continuously dragged control).
struct SliderCtx {
  Disp display;
  float min;  // display-space
  float max;
  Colors colors;
  std::string path;
  lv_subject_t* sub;
  bool dragging;
};

// The chrome shared by the SK-bound slider and the panel-local
// @brightness one: the tile, its caption, and an lv_slider across the
// bottom in the widget's fg colour. The caller sets the range and wires
// the value.
lv_obj_t* build_slider_shell(BuildCtx& ctx, JsonObjectConst spec,
                             const Colors& colors, lv_obj_t** out_slider) {
  lv_obj_t* root = lv_obj_create(ctx.parent);
  apply_geometry(root, spec);
  lv_obj_set_style_bg_color(root, lv_color_hex(colors.bg), LV_PART_MAIN);
  lv_obj_set_style_border_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_pad(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(root, px(6), LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, px(8), LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);

  const char* caption = spec["label"] | (const char*)nullptr;
  if (caption) {
    lv_obj_t* l = lv_label_create(root);
    lv_obj_set_style_text_color(l, lv_color_hex(colors.fg), LV_PART_MAIN);
    lv_obj_set_style_text_font(l, font_from_spec(spec, font(20)),
                               LV_PART_MAIN);
    lv_label_set_text(l, caption);
    lv_obj_align(l, LV_ALIGN_TOP_LEFT, 0, 0);
  }

  lv_obj_t* sld = lv_slider_create(root);
  lv_obj_set_width(sld, LV_PCT(100));
  lv_obj_align(sld, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_obj_set_style_bg_color(sld, lv_color_hex(colors.fg), LV_PART_INDICATOR);
  lv_obj_set_style_bg_color(sld, lv_color_hex(colors.fg), LV_PART_KNOB);
  *out_slider = sld;
  return root;
}

// Panel-local backlight slider (bind "@brightness"). Same look as a
// normal slider, but its value is this panel's own backlight, 5..100 %:
// the `cockpit.brightness` setting the config API exposes and the
// designer's top-bar control writes. Dragging previews on the backlight
// at once; releasing persists through espos_config, whose change
// callback in app_main hands the value to the idle dimmer, so the next
// wake restores it exactly as after a config-API write. No SK path, no
// SignalK PUT or subscription. min/max/display are ignored: the range is
// the setting's.
//
// The knob follows a "@brightness" subject rather than the setting
// directly, so the designer's preview can feed it the connected panel's
// value the same way it feeds SK paths.
constexpr char kBrightnessBind[] = "@brightness";
constexpr int32_t kBrightnessMin = 5;
constexpr int32_t kBrightnessMax = 100;

struct BrightnessCtx {
  bool dragging;
};

int32_t brightness_setting() {
  int32_t pct = 95;
  espos_config_get_i32(ESPOS_CFG_NS_COCKPIT, ESPOS_CFG_COCKPIT_BRIGHTNESS, &pct);
  return std::max(kBrightnessMin, std::min(kBrightnessMax, pct));
}

// Follows cockpit.brightness written elsewhere (the designer, the config
// API) so an on-panel slider never shows a stale level. One subscription
// per process; it feeds whichever "@brightness" subject the current
// layout has, and nothing when the layout has none. Config callbacks run
// on the writer's task, so the LVGL side is posted to the ui thread.
void on_brightness_setting_changed(const char* ns, const char* key, void*) {
  if (strcmp(ns, ESPOS_CFG_NS_COCKPIT) != 0) return;
  if (strcmp(key, ESPOS_CFG_COCKPIT_BRIGHTNESS) != 0) return;
  const int32_t pct = brightness_setting();
  ui::post([pct] {
    if (lv_subject_t* s = registry().lookup(kBrightnessBind)) {
      lv_subject_set_float(s, (float)pct);
    }
  });
}

lv_obj_t* build_brightness_slider(BuildCtx& ctx, JsonObjectConst spec,
                                  std::string* err) {
  // One per layout: two would both write the setting and only the one
  // being dragged could be right. live_paths is layout-scoped.
  if (!ctx.live_paths.insert(kBrightnessBind).second) {
    *err = "slider: only one @brightness per layout";
    return nullptr;
  }
  lv_subject_t* sub = ctx.reg.get_or_create(kBrightnessBind, SubjectKind::Float);
  if (!sub) { *err = std::string("kind conflict on ") + kBrightnessBind; return nullptr; }

  const Colors colors = parse_colors(spec);
  lv_obj_t* sld = nullptr;
  lv_obj_t* root = build_slider_shell(ctx, spec, colors, &sld);
  lv_slider_set_range(sld, kBrightnessMin, kBrightnessMax);

  auto* bc = new BrightnessCtx{false};
  lv_obj_set_user_data(sld, bc);
  lv_obj_add_event_cb(
      sld,
      [](lv_event_t* e) {
        delete static_cast<BrightnessCtx*>(lv_obj_get_user_data(
            static_cast<lv_obj_t*>(lv_event_get_target(e))));
      },
      LV_EVENT_DELETE, nullptr);

  lv_subject_add_observer_obj(
      sub,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* w = lv_observer_get_target_obj(obs);
        auto* bc = static_cast<BrightnessCtx*>(lv_obj_get_user_data(w));
        if (bc->dragging) return;
        const float level = lv_subject_get_float(s);
        if (!has_reading(level)) return;
        const int32_t pct = (int32_t)lroundf(level);
        lv_slider_set_value(w, std::max(kBrightnessMin, std::min(kBrightnessMax, pct)),
                            LV_ANIM_OFF);
      },
      sld, nullptr);
  // Subscribe before the snapshot: the callback reports later commits
  // only, so a write landing between the two would otherwise go unseen
  // until the next one.
  static bool subscribed = false;
  if (!subscribed) {
    subscribed = true;
    espos_config_subscribe(on_brightness_setting_changed, nullptr);
  }
  lv_subject_set_float(sub, (float)brightness_setting());

  // Preview while dragging: the operator sees the level they are choosing
  // on the panel itself, which is the whole point of the control.
  lv_obj_add_event_cb(
      sld,
      [](lv_event_t* e) {
        auto* w = static_cast<lv_obj_t*>(lv_event_get_target(e));
        static_cast<BrightnessCtx*>(lv_obj_get_user_data(w))->dragging = true;
        if (auto* d = ui::display()) d->set_brightness((uint8_t)lv_slider_get_value(w));
      },
      LV_EVENT_VALUE_CHANGED, nullptr);
  lv_obj_add_event_cb(
      sld,
      [](lv_event_t* e) {
        auto* w = static_cast<lv_obj_t*>(lv_event_get_target(e));
        static_cast<BrightnessCtx*>(lv_obj_get_user_data(w))->dragging = true;
      },
      LV_EVENT_PRESSING, nullptr);
  // Persist on release. Unchanged values fire no callback, and the
  // backlight is already where the preview left it.
  auto commit_brightness_cb = [](lv_event_t* e) {
    auto* w = static_cast<lv_obj_t*>(lv_event_get_target(e));
    static_cast<BrightnessCtx*>(lv_obj_get_user_data(w))->dragging = false;
    espos_config_set_i32(ESPOS_CFG_NS_COCKPIT, ESPOS_CFG_COCKPIT_BRIGHTNESS,
                         lv_slider_get_value(w));
  };
  lv_obj_add_event_cb(sld, commit_brightness_cb, LV_EVENT_RELEASED, nullptr);
  lv_obj_add_event_cb(sld, commit_brightness_cb, LV_EVENT_PRESS_LOST, nullptr);
  return root;
}

lv_obj_t* build_slider(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  const char* path = spec["bind"] | (const char*)nullptr;
  if (!path) { *err = "slider: bind required"; return nullptr; }
  // Local action sentinel: bind "@brightness" makes the slider this
  // panel's backlight control. Handled entirely in
  // build_brightness_slider to keep the SK-backed path below clean.
  if (std::string(path) == kBrightnessBind) {
    return build_brightness_slider(ctx, spec, err);
  }
  const Colors colors = parse_colors(spec);
  lv_subject_t* sub = ctx.reg.get_or_create(path, SubjectKind::Float);
  if (!sub) { *err = std::string("kind conflict on ") + path; return nullptr; }
  ctx.live_paths.insert(path);

  lv_obj_t* sld = nullptr;
  lv_obj_t* root = build_slider_shell(ctx, spec, colors, &sld);
  lv_slider_set_range(sld, 0, kBarSteps);

  auto* sc = new SliderCtx{parse_display(spec), spec["min"] | 0.f,
                           spec["max"] | 100.f, colors, path, sub, false};
  lv_obj_set_user_data(sld, sc);
  lv_obj_add_event_cb(
      sld,
      [](lv_event_t* e) {
        delete static_cast<SliderCtx*>(lv_obj_get_user_data(
            static_cast<lv_obj_t*>(lv_event_get_target(e))));
      },
      LV_EVENT_DELETE, nullptr);

  lv_subject_add_observer_obj(
      sub,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* w = lv_observer_get_target_obj(obs);
        auto* sc = static_cast<SliderCtx*>(lv_obj_get_user_data(w));
        float raw = lv_subject_get_float(s);
        // Before the drag check: a value that goes during a drag greys the
        // slider at once, and its release sends nothing.
        show_no_response(lv_obj_get_parent(w), w, !has_reading(raw));
        if (sc->dragging || !has_reading(raw)) return;
        float v = raw * sc->display.scale + sc->display.offset;
        lv_slider_set_value(w, scale_to_steps(v, sc->min, sc->max),
                            LV_ANIM_OFF);
        uint32_t fallback = sc->colors.fg_explicit ? sc->colors.fg
                                                    : accent_hex();
        uint32_t c = zone_color(sc->display.path, raw, fallback);
        lv_obj_set_style_bg_color(w, lv_color_hex(c), LV_PART_INDICATOR);
      },
      sld, nullptr);

  lv_obj_add_event_cb(
      sld,
      [](lv_event_t* e) {
        auto* w = static_cast<lv_obj_t*>(lv_event_get_target(e));
        static_cast<SliderCtx*>(lv_obj_get_user_data(w))->dragging = true;
      },
      LV_EVENT_PRESSING, nullptr);
  auto commit_slider_cb = [](lv_event_t* e) {
    auto* w = static_cast<lv_obj_t*>(lv_event_get_target(e));
    auto* sc = static_cast<SliderCtx*>(lv_obj_get_user_data(w));
    sc->dragging = false;
    // The value went away during the drag: send nothing.
    if (!has_reading(lv_subject_get_float(sc->sub))) return;
    int32_t steps = lv_slider_get_value(w);
    float span = sc->max - sc->min;
    float v = sc->min + (span > 0 ? (steps / (float)kBarSteps) * span : 0.f);
    float scale = sc->display.scale != 0.f ? sc->display.scale : 1.f;
    put_float(sc->path, (v - sc->display.offset) / scale);
  };
  // A drag that leaves the widget never emits RELEASED; without PRESS_LOST
  // the last position would apply visually but never PUT.
  lv_obj_add_event_cb(sld, commit_slider_cb, LV_EVENT_RELEASED, nullptr);
  lv_obj_add_event_cb(sld, commit_slider_cb, LV_EVENT_PRESS_LOST, nullptr);

  return root;
}

lv_obj_t* build_toggle(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  const char* path = spec["bind"] | (const char*)nullptr;
  if (!path) { *err = "toggle: bind required"; return nullptr; }
  const Colors colors = parse_colors(spec);

  // Local action sentinel: bind "@audio_mute" makes the toggle a
  // panel-local audio mute — it reflects/flips chime().muted() instead
  // of a SK path, with no PUT and no subscription. Handled entirely in
  // build_audio_mute_toggle to keep the SK-backed path below clean.
  if (std::string(path) == "@audio_mute") {
    return build_audio_mute_toggle(ctx, spec, err);
  }

  lv_subject_t* sub = ctx.reg.get_or_create(path, SubjectKind::Int);
  if (!sub) { *err = std::string("kind conflict on ") + path; return nullptr; }
  ctx.live_paths.insert(path);

  lv_obj_t* root = lv_obj_create(ctx.parent);
  apply_geometry(root, spec);
  lv_obj_set_style_bg_color(root, lv_color_hex(colors.bg), LV_PART_MAIN);
  lv_obj_set_style_border_width(root, 0, LV_PART_MAIN);
  // LVGL default theme adds a 1-2 px outline + a soft shadow around
  // every lv_obj. Both extend past the geometric bounding box and
  // make tightly-spaced tiles look loose on the device (designer
  // doesn't replicate them). Zero both so the visible tile matches
  // the JSON (x,y,w,h) 1:1.
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_pad(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(root, px(6), LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, px(8), LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);

  // Inline layout: caption flushed left and vertically centered,
  // switch flushed right and vertically centered. Switch takes a
  // fixed comfortable touch size; caption fills the rest.
  const char* caption = spec["label"] | (const char*)nullptr;
  if (caption) {
    lv_obj_t* l = lv_label_create(root);
    lv_obj_set_style_text_color(l, lv_color_hex(colors.fg), LV_PART_MAIN);
    lv_obj_set_style_text_font(
        l, font_from_spec(spec, font(20)), LV_PART_MAIN);
    lv_label_set_text(l, caption);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
  }

  lv_obj_t* sw = lv_switch_create(root);
  style_switch(sw);
  lv_obj_set_size(sw, px(60), px(30));
  lv_obj_align(sw, LV_ALIGN_RIGHT_MID, 0, 0);

  lv_subject_add_observer_obj(
      sub,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* w = lv_observer_get_target_obj(obs);
        const int32_t v = lv_subject_get_int(s);
        // Without a reading the switch is neither on nor off, and takes no
        // tap: a device that does not answer cannot confirm one.
        show_no_response(lv_obj_get_parent(w), w, !has_reading_int(v));
        if (has_reading_int(v) && v != 0) lv_obj_add_state(w, LV_STATE_CHECKED);
        else                              lv_obj_remove_state(w, LV_STATE_CHECKED);
      },
      sw, nullptr);

  // Tile background takes the zone color of the current int value, if
  // the bound path has zones. No-op for typical bool switches.
  struct ToggleObsCtx {
    Disp d;
    Colors colors;
  };
  auto* d_root = new ToggleObsCtx{parse_display(spec), colors};
  lv_obj_set_user_data(root, d_root);
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) {
        delete static_cast<ToggleObsCtx*>(lv_obj_get_user_data(
            static_cast<lv_obj_t*>(lv_event_get_target(e))));
      },
      LV_EVENT_DELETE, nullptr);
  lv_subject_add_observer_obj(
      sub,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* w = lv_observer_get_target_obj(obs);
        auto* tc = static_cast<ToggleObsCtx*>(lv_obj_get_user_data(w));
        int32_t raw = lv_subject_get_int(s);
        // Zones live in raw SK units; match against raw, not display.
        // Fall back to the spec'd bg_color when no zone matches, or when
        // there is no value to match.
        uint32_t c = has_reading_int(raw)
                         ? zone_color(tc->d.path, (float)raw, tc->colors.bg)
                         : tc->colors.bg;
        lv_obj_set_style_bg_color(w, lv_color_hex(c), LV_PART_MAIN);
      },
      root, nullptr);

  // Click → send PUT for the opposite of what the SUBSCRIPTION says
  // (not what LVGL just latched, since lv_switch flips itself on click
  // before our handler fires). Let LVGL's optimistic visual flip stand
  // briefly so the tap feels responsive, then 500ms later reconcile
  // against the subject — if no echo arrived, snap back to truth.
  // 500ms is comfortably above the ~300ms Maretron 126208 ACK round
  // trip so a successful command doesn't trigger a visible re-flip.
  struct TogglePressCtx {
    std::string path;
    lv_subject_t* sub;
    lv_obj_t* sw;
    lv_timer_t* reconcile;
  };
  auto* ctx_owned = new TogglePressCtx{path, sub, sw, nullptr};
  lv_obj_add_event_cb(
      sw,
      [](lv_event_t* e) {
        auto* c = static_cast<TogglePressCtx*>(lv_event_get_user_data(e));
        const int32_t v = lv_subject_get_int(c->sub);
        // A tap that landed as the value went: nothing to invert.
        if (!has_reading_int(v)) {
          lv_obj_remove_state(c->sw, LV_STATE_CHECKED);
          return;
        }
        put_bool(c->path, v == 0);
        // Cancel any prior pending reconcile — user can tap again
        // before the previous one fires.
        if (c->reconcile) {
          lv_timer_delete(c->reconcile);
          c->reconcile = nullptr;
        }
        c->reconcile = lv_timer_create(
            [](lv_timer_t* t) {
              auto* c = static_cast<TogglePressCtx*>(lv_timer_get_user_data(t));
              const int32_t v = lv_subject_get_int(c->sub);
              const bool sub_on = has_reading_int(v) && v != 0;
              if (sub_on) lv_obj_add_state(c->sw, LV_STATE_CHECKED);
              else        lv_obj_remove_state(c->sw, LV_STATE_CHECKED);
              lv_timer_delete(t);
              c->reconcile = nullptr;
            },
            500, c);
        lv_timer_set_repeat_count(c->reconcile, 1);
      },
      LV_EVENT_CLICKED, ctx_owned);
  lv_obj_add_event_cb(
      sw,
      [](lv_event_t* e) {
        auto* c = static_cast<TogglePressCtx*>(lv_event_get_user_data(e));
        if (c->reconcile) lv_timer_delete(c->reconcile);
        delete c;
      },
      LV_EVENT_DELETE, ctx_owned);

  return root;
}

// ---- shared user_data struct for arc and bar ----
struct RangeBinding {
  Disp display;
  float min;  // display-space
  float max;
  Colors colors;  // bg/fg overrides; zone match still wins
};

// Distance from a circle's center at which a box of half size (hw, hh),
// centered in direction `rad`, just fits inside radius `r`: its farthest
// corner touches the circle. 0 when the box is too big to fit.
float label_radius(float r, float hw, float hh, float rad) {
  const float b = hw * fabsf(cosf(rad)) + hh * fabsf(sinf(rad));
  const float d = r * r - hw * hw - hh * hh;
  return d > 0 ? sqrtf(b * b + d) - b : 0;
}

// The widest text a reading with as many digits as `v` can have: digits
// differ in width, and Montserrat's widest is the 4.
std::string widest_reading(const Disp& d, float v) {
  char buf[64];
  snprintf(buf, sizeof(buf), "%.*f", d.decimals, v);
  for (char* c = buf; *c; c++) {
    if (*c >= '0' && *c <= '9') *c = '4';
  }
  return std::string(buf) + " " + d.unit;
}

// ---- arc ----
//
// Layout: a transparent container of the user's geometry holds the
// arc widget (sized to fill, ignoring clicks) plus two child labels
// for caption and value. The labels are siblings of the arc, not
// children — `lv_arc` clips children to its arc shape which hides
// any centered text.
lv_obj_t* build_arc(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  const char* path = spec["bind"] | (const char*)nullptr;
  if (!path) { *err = "arc: bind required"; return nullptr; }
  const Colors colors = parse_colors(spec);
  lv_subject_t* sub = ctx.reg.get_or_create(path, SubjectKind::Float);
  if (!sub) { *err = std::string("kind conflict on ") + path; return nullptr; }
  ctx.live_paths.insert(path);

  lv_obj_t* root = lv_obj_create(ctx.parent);
  apply_geometry(root, spec);
  lv_obj_set_style_bg_opa(root, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_style_border_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_pad(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, 0, LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);

  // Arcs are circular: take min(w,h) so they stay round regardless of
  // the user's bounding box. Extra width/height becomes empty space
  // around the arc (caption + value still center on root, which lines
  // them up inside the squared arc since the arc is centered too).
  int box_w = px(spec["w"] | 120);
  int box_h = px(spec["h"] | 60);
  int side = box_w < box_h ? box_w : box_h;
  int sa = spec["start_angle"] | 135;
  int ea = spec["end_angle"] | 45;
  float v_min = spec["min"] | 0.f;
  float v_max = spec["max"] | 100.f;
  Disp tmp_disp = parse_display(spec);

  // Total sweep, normalised to 0..360. Bands map their (from, to)
  // values into the same sweep.
  int total_sweep = ea - sa;
  if (total_sweep <= 0) total_sweep += 360;

  // Track/indicator stroke, ~8% of the arc's diameter (see the full
  // rationale below where it's applied). Computed early so the tick
  // geometry below can stay clear of the ring it paints.
  const int arc_stroke = side / 12;

  // ---- Bands: advisory colored ring just inside the track, under the
  // tick marks like the scale of a gauge. A band the size of the arc would
  // sit under the opaque track and never show. Each band is its own lv_arc
  // with no indicator and a thin track in the band's color.
  // As deep as the tick marks, so tick labels stay clear of it.
  const int band_w = px(6);
  const int band_side = side - 2 * (arc_stroke + px(2));
  auto norm_deg = [](int a) { return ((a % 360) + 360) % 360; };
  JsonArrayConst bands = spec["bands"];
  if (!bands.isNull()) {
    for (JsonObjectConst b : bands) {
      float from = b["from"] | 0.f;
      float to = b["to"] | 0.f;
      const char* hex = b["color"] | "#3fb950";
      if (to < from) { float t = to; to = from; from = t; }
      // from/to are display-space, like min/max.
      float span = v_max - v_min;
      if (span <= 0 || band_side <= 2 * band_w) continue;
      float t0 = (from - v_min) / span;
      float t1 = (to - v_min) / span;
      if (t0 < 0) t0 = 0;
      if (t1 > 1) t1 = 1;
      if (t1 <= t0) continue;
      int ang0 = sa + (int)(total_sweep * t0);
      int ang1 = sa + (int)(total_sweep * t1);
      // A band over a full circle would otherwise end where it starts.
      if (ang1 - ang0 >= 360) ang1 = ang0 + 359;
      uint32_t color = theme::state_color(0);
      parse_hex_color(hex, &color);

      lv_obj_t* band = lv_arc_create(root);
      lv_obj_set_size(band, band_side, band_side);
      lv_obj_align(band, LV_ALIGN_CENTER, 0, 0);
      lv_arc_set_bg_angles(band, norm_deg(ang0), norm_deg(ang1));
      // Zero the indicator — we only want the bg ring visible.
      lv_arc_set_angles(band, norm_deg(ang0), norm_deg(ang0));
      lv_obj_remove_style(band, NULL, LV_PART_KNOB);
      lv_obj_set_clickable(band, false);
      lv_obj_set_style_arc_color(band, lv_color_hex(color), LV_PART_MAIN);
      lv_obj_set_style_arc_width(band, band_w, LV_PART_MAIN);
      lv_obj_set_style_arc_rounded(band, false, LV_PART_MAIN);
      lv_obj_set_style_arc_width(band, 0, LV_PART_INDICATOR);
    }
  }

  lv_obj_t* arc = lv_arc_create(root);
  lv_obj_set_size(arc, side, side);
  lv_obj_align(arc, LV_ALIGN_CENTER, 0, 0);
  lv_arc_set_range(arc, 0, kBarSteps);
  lv_arc_set_bg_angles(arc, sa, ea);
  lv_arc_set_angles(arc, sa, sa);
  lv_obj_remove_style(arc, NULL, LV_PART_KNOB);
  lv_obj_set_clickable(arc, false);
  lv_obj_set_style_arc_color(arc, lv_color_hex(track_hex()), LV_PART_MAIN);
  lv_obj_set_style_arc_color(arc, lv_color_hex(accent_hex()), LV_PART_INDICATOR);
  // Pin the arc track + indicator width to ~8% of the arc side so the
  // device matches the designer's SVG (stroke=8 in a 100-unit
  // viewBox). LVGL 9's default theme uses a fixed ~25 px which
  // overshadows small arcs and makes adjacent arcs visually collide
  // even when the layout coords don't overlap.
  lv_obj_set_style_arc_width(arc, arc_stroke, LV_PART_MAIN);
  lv_obj_set_style_arc_width(arc, arc_stroke, LV_PART_INDICATOR);
  lv_obj_move_foreground(arc);
  (void)v_min; (void)v_max;  // captured by RangeBinding below

  // ---- Tick marks (drawn via small line segments), created AFTER
  // the arc and its ring so they always paint on top of it. The ring
  // itself occupies radius [side/2 - arc_stroke, side/2] (stroke
  // extends inward from the widget's outer edge); ticks used to sit
  // in that same outer band (r_outer = side/2, only 6px deep) so for
  // any arc where arc_stroke >= 6px — i.e. side >= 72px, true of every
  // arc in practice — the opaque ring painted after them covered the
  // tick marks completely. Ticks now sit just inside the ring's inner
  // edge (with a couple of px of clearance) so there's no shared
  // territory left to fight over, regardless of stroke width.
  int tick_count = spec["ticks"] | 0;
  bool tick_labels = spec["tick_labels"] | false;
  struct Number { lv_obj_t* lbl; float x, y, hw, hh; };  // center from the arc's, half size
  std::vector<Number> numbers;
  if (tick_count > 1) {
    float r_outer = side / 2.0f - arc_stroke - pxf(2.0f);
    float r_inner = r_outer - pxf(6.0f);
    if (r_outer < 0) r_outer = 0;
    if (r_inner < 0) r_inner = 0;
    float cx = side / 2.0f;
    float cy = side / 2.0f;
    for (int i = 0; i < tick_count; i++) {
      float t = (float)i / (float)(tick_count - 1);
      float a = sa + total_sweep * t;
      float rad = a * 3.14159265f / 180.0f;
      // lv_line stores the points pointer rather than copying — each
      // tick needs its own backing buffer that lives as long as the
      // line object. Heap-allocate and free in LV_EVENT_DELETE.
      lv_obj_t* tick = lv_line_create(root);
      auto* tick_pts = new lv_point_precise_t[2];
      tick_pts[0].x = (lv_value_precise_t)(cx + r_inner * cosf(rad)
                                           + (box_w - side) / 2);
      tick_pts[0].y = (lv_value_precise_t)(cy + r_inner * sinf(rad)
                                           + (box_h - side) / 2);
      tick_pts[1].x = (lv_value_precise_t)(cx + r_outer * cosf(rad)
                                           + (box_w - side) / 2);
      tick_pts[1].y = (lv_value_precise_t)(cy + r_outer * sinf(rad)
                                           + (box_h - side) / 2);
      lv_line_set_points(tick, tick_pts, 2);
      lv_obj_add_event_cb(
          tick,
          [](lv_event_t* e) {
            delete[] static_cast<lv_point_precise_t*>(
                lv_event_get_user_data(e));
          },
          LV_EVENT_DELETE, tick_pts);
      lv_obj_set_style_line_color(tick, lv_color_hex(muted_hex()), LV_PART_MAIN);
      // Was 1px, per the report that even without the overlap above
      // ticks this thin read as near-invisible on the panel.
      lv_obj_set_style_line_width(tick, px(2), LV_PART_MAIN);

      if (tick_labels) {
        // v_min/v_max are already DISPLAY-space bounds, like the bands,
        // and the live arc feeds scale_to_steps(display_value, min, max). So the
        // interpolated value is the label; applying scale/offset again would
        // transform it twice (a 0..100 arc with scale=100 would read 10000).
        float disp_val = v_min + (v_max - v_min) * t;
        lv_obj_t* lbl = lv_label_create(root);
        lv_obj_set_style_text_color(lbl, lv_color_hex(muted_hex()),
                                     LV_PART_MAIN);
        lv_obj_set_style_text_font(lbl, font(14), LV_PART_MAIN);
        lv_label_set_text_fmt(lbl, "%.*f", tmp_disp.decimals, disp_val);
        // A numeral is wider than it is tall, so a fixed distance from the
        // tick that clears it at the top runs it into the band and the ring
        // at the sides. Move each one inward along its tick until its whole
        // box fits the circle inside the ticks. The size isn't known until
        // the text is set, so measure it.
        lv_obj_update_layout(lbl);
        const float hw = lv_obj_get_width(lbl) / 2.0f;
        const float hh = lv_obj_get_height(lbl) / 2.0f;
        const float lr = label_radius(r_inner - pxf(2.0f), hw, hh, rad);
        const float lx = cx + lr * cosf(rad) + (box_w - side) / 2;
        const float ly = cy + lr * sinf(rad) + (box_h - side) / 2;
        numbers.push_back({lbl, lr * cosf(rad), lr * sinf(rad), hw, hh});
        lv_obj_set_pos(lbl,
                        (lv_coord_t)(lx - lv_obj_get_width(lbl) / 2),
                        (lv_coord_t)(ly - lv_obj_get_height(lbl) / 2));
      }
    }
  }

  auto* rb_arc = new RangeBinding{parse_display(spec),
                                  spec["min"] | 0.f, spec["max"] | 100.f,
                                  colors};
  lv_obj_set_user_data(arc, rb_arc);
  auto free_rb = [](lv_event_t* e) {
    delete static_cast<RangeBinding*>(lv_obj_get_user_data(
        static_cast<lv_obj_t*>(lv_event_get_target(e))));
  };
  lv_obj_add_event_cb(arc, free_rb, LV_EVENT_DELETE, nullptr);
  lv_subject_add_observer_obj(
      sub,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* w = lv_observer_get_target_obj(obs);
        auto* rb = static_cast<RangeBinding*>(lv_obj_get_user_data(w));
        float raw = lv_subject_get_float(s);
        // Back to empty, as before the first reading: a needle left
        // where the value was would still be read.
        if (!has_reading(raw)) {
          lv_arc_set_value(w, 0);
          return;
        }
        float v = raw * rb->display.scale + rb->display.offset;
        lv_arc_set_value(w, scale_to_steps(v, rb->min, rb->max));
        // Zones live in raw SK units; match against raw, not display.
        // Fall back to fg_color (which doubles as the indicator color)
        // when no zone matches, else default accent.
        uint32_t fallback =
            rb->colors.fg_explicit ? rb->colors.fg : accent_hex();
        uint32_t c = zone_color(rb->display.path, raw, fallback);
        lv_obj_set_style_arc_color(w, lv_color_hex(c), LV_PART_INDICATOR);
      },
      arc, nullptr);

  // Caption + value as siblings of the arc, both centered on root.
  // Caption sits above the value when present.
  const char* caption = spec["label"] | (const char*)nullptr;
  lv_obj_t* val = lv_label_create(root);
  lv_obj_set_style_text_color(val, lv_color_hex(colors.fg), LV_PART_MAIN);
  // On a small dial the tick numbers can leave too little room for a long
  // reading: step its size down until every reading in the range, unit
  // included, fits between them. A number that has no room even then would
  // cover the reading, so it goes.
  float val_hw = 0, val_hh = 0;
  auto meets_reading = [&](const Number& n) {
    return fabsf(n.x) < n.hw + val_hw && fabsf(n.y) < n.hh + val_hh;
  };
  for (int size : {28, 20, 16}) {
    lv_obj_set_style_text_font(val, font(size), LV_PART_MAIN);
    val_hw = 0;
    for (float v : {v_min, v_max}) {
      lv_label_set_text(val, widest_reading(tmp_disp, v).c_str());
      lv_obj_update_layout(val);
      val_hw = std::max(val_hw, lv_obj_get_width(val) / 2.0f);
      val_hh = lv_obj_get_height(val) / 2.0f;
    }
    if (std::none_of(numbers.begin(), numbers.end(), meets_reading)) break;
  }
  for (const Number& n : numbers) {
    if (meets_reading(n)) lv_obj_delete(n.lbl);
  }
  lv_label_set_text(val, "—");
  lv_obj_center(val);
  if (caption) {
    lv_obj_t* cap = lv_label_create(root);
    lv_obj_set_style_text_color(cap, lv_color_hex(muted_hex()), LV_PART_MAIN);
    lv_obj_set_style_text_font(cap, font(14), LV_PART_MAIN);
    lv_label_set_text(cap, caption);
    lv_obj_align_to(cap, val, LV_ALIGN_OUT_TOP_MID, 0, px(-2));
  }

  auto* rb_val = new RangeBinding(*rb_arc);
  lv_obj_set_user_data(val, rb_val);
  lv_obj_add_event_cb(val, free_rb, LV_EVENT_DELETE, nullptr);
  lv_subject_add_observer_obj(
      sub,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* w = lv_observer_get_target_obj(obs);
        auto* rb = static_cast<RangeBinding*>(lv_obj_get_user_data(w));
        float raw = lv_subject_get_float(s);
        if (!has_reading(raw)) {
          lv_label_set_text(w, "—");
          return;
        }
        float v = raw * rb->display.scale + rb->display.offset;
        lv_label_set_text_fmt(w, "%.*f %s", rb->display.decimals, v,
                              rb->display.unit);
      },
      val, nullptr);

  attach_history(ctx, root, spec, path, sub);
  return root;
}

// ---- bar ----
lv_obj_t* build_bar(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  const char* path = spec["bind"] | (const char*)nullptr;
  if (!path) { *err = "bar: bind required"; return nullptr; }
  const Colors colors = parse_colors(spec);
  lv_subject_t* sub = ctx.reg.get_or_create(path, SubjectKind::Float);
  if (!sub) { *err = std::string("kind conflict on ") + path; return nullptr; }
  ctx.live_paths.insert(path);

  // Tile-style frame so the bar is identifiable as a widget even with
  // no live value (when value is 0 the indicator doesn't draw; only
  // the track shows). Caption + value text always visible.
  lv_obj_t* root = lv_obj_create(ctx.parent);
  apply_geometry(root, spec);
  lv_obj_set_style_bg_color(root, lv_color_hex(colors.bg), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(root, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_border_color(root, lv_color_hex(edge_hex()), LV_PART_MAIN);
  lv_obj_set_style_border_width(root, px(1), LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_pad(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(root, px(6), LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, px(8), LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);

  bool vertical = spec["vertical"] | false;

  const char* caption = spec["label"] | (const char*)nullptr;
  if (caption) {
    lv_obj_t* cap = lv_label_create(root);
    lv_obj_set_style_text_color(cap, lv_color_hex(muted_hex()), LV_PART_MAIN);
    lv_obj_set_style_text_font(cap, font(14), LV_PART_MAIN);
    lv_label_set_text(cap, caption);
    lv_obj_align(cap, LV_ALIGN_TOP_LEFT, 0, 0);
  }

  lv_obj_t* val = lv_label_create(root);
  lv_obj_set_style_text_color(val, lv_color_hex(colors.fg), LV_PART_MAIN);
  lv_obj_set_style_text_font(val, font(20), LV_PART_MAIN);
  lv_label_set_text(val, "—");
  lv_obj_align(val, LV_ALIGN_TOP_RIGHT, 0, 0);

  // Bar takes the rest of the box.
  lv_obj_t* bar = lv_bar_create(root);
  lv_bar_set_range(bar, 0, kBarSteps);
  // Track: medium grey, clearly visible against tile bg.
  lv_obj_set_style_bg_color(bar, lv_color_hex(track_hex()), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_bg_color(bar, lv_color_hex(accent_hex()), LV_PART_INDICATOR);
  lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_INDICATOR);
  if (vertical) {
    lv_obj_set_size(bar, px(24), lv_pct(75));
    lv_obj_align(bar, LV_ALIGN_BOTTOM_MID, 0, 0);
  } else {
    lv_obj_set_size(bar, lv_pct(100), px(24));
    lv_obj_align(bar, LV_ALIGN_BOTTOM_MID, 0, 0);
  }

  // Two heap copies: bar's observer reads bar's user_data, val's
  // observer reads val's user_data. Each widget owns its copy.
  auto* rb_bar = new RangeBinding{parse_display(spec),
                                  spec["min"] | 0.f, spec["max"] | 100.f,
                                  colors};
  auto* rb_val = new RangeBinding(*rb_bar);
  lv_obj_set_user_data(bar, rb_bar);
  lv_obj_set_user_data(val, rb_val);
  auto free_rb = [](lv_event_t* e) {
    delete static_cast<RangeBinding*>(lv_obj_get_user_data(
        static_cast<lv_obj_t*>(lv_event_get_target(e))));
  };
  lv_obj_add_event_cb(bar, free_rb, LV_EVENT_DELETE, nullptr);
  lv_obj_add_event_cb(val, free_rb, LV_EVENT_DELETE, nullptr);

  lv_subject_add_observer_obj(
      sub,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* w = lv_observer_get_target_obj(obs);
        auto* rb = static_cast<RangeBinding*>(lv_obj_get_user_data(w));
        float raw = lv_subject_get_float(s);
        if (!has_reading(raw)) {
          lv_bar_set_value(w, 0, LV_ANIM_OFF);
          return;
        }
        float v = raw * rb->display.scale + rb->display.offset;
        lv_bar_set_value(w, scale_to_steps(v, rb->min, rb->max), LV_ANIM_OFF);
        // Zones live in raw SK units; match against raw, not display.
        // Fall back to fg_color override (indicator color) when no
        // zone matches, else default accent.
        uint32_t fallback =
            rb->colors.fg_explicit ? rb->colors.fg : accent_hex();
        uint32_t c = zone_color(rb->display.path, raw, fallback);
        lv_obj_set_style_bg_color(w, lv_color_hex(c), LV_PART_INDICATOR);
      },
      bar, nullptr);
  lv_subject_add_observer_obj(
      sub,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* w = lv_observer_get_target_obj(obs);
        auto* rb = static_cast<RangeBinding*>(lv_obj_get_user_data(w));
        float raw = lv_subject_get_float(s);
        if (!has_reading(raw)) {
          lv_label_set_text(w, "—");
          return;
        }
        float v = raw * rb->display.scale + rb->display.offset;
        lv_label_set_text_fmt(w, "%.*f %s", rb->display.decimals, v,
                              rb->display.unit);
      },
      val, nullptr);

  attach_history(ctx, root, spec, path, sub);
  return root;
}

// ---- bargroup ----
//
// N vertical bars under a single caption. Each sub-bar binds
// independently (its own SK path, min/max, display) and gets its
// own SK-zone tinting from the live registry. The container handles
// caption + horizontal layout; each sub-bar reuses the RangeBinding
// observer pattern from build_bar.
//
// Per-cell layout (top→bottom):
//   - max-value tick (small, top-right of the bar track)
//   - bar track (rectangle, fills bottom-up, zone-tinted)
//     * live value text centered on the bar (white-on-tint)
//   - min-value tick (small, bottom-right of the bar track)
//   - per-bar caption (centered under the cell)
struct BarCellBinding {
  RangeBinding range;       // existing range/zone wiring reused
  lv_obj_t* value_label;    // live formatted value drawn on the bar
};

lv_obj_t* build_bargroup(BuildCtx& ctx, JsonObjectConst spec,
                         std::string* err) {
  const Colors colors = parse_colors(spec);
  JsonArrayConst bars = spec["bars"];
  if (bars.isNull() || bars.size() == 0) {
    *err = "bargroup: bars[] required";
    return nullptr;
  }

  lv_obj_t* root = lv_obj_create(ctx.parent);
  apply_geometry(root, spec);
  lv_obj_set_style_bg_color(root, lv_color_hex(colors.bg), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(root, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_border_color(root, lv_color_hex(edge_hex()), LV_PART_MAIN);
  lv_obj_set_style_border_width(root, px(1), LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_pad(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(root, px(6), LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, px(8), LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);

  // Group caption flushed top-left.
  const char* caption = spec["label"] | (const char*)nullptr;
  int caption_h = 0;
  if (caption) {
    lv_obj_t* cap = lv_label_create(root);
    lv_obj_set_style_text_color(cap, lv_color_hex(muted_hex()), LV_PART_MAIN);
    lv_obj_set_style_text_font(cap, font(14), LV_PART_MAIN);
    lv_label_set_text(cap, caption);
    lv_obj_align(cap, LV_ALIGN_TOP_LEFT, 0, 0);
    caption_h = 20;
  }

  // Per-bar geometry: equal slots across the inner width, beneath
  // the caption. Each cell has a vertical bar that fills its track
  // from the bottom plus a label below. Side ticks for min/max go
  // alongside the bar on the right (when there's room).
  int inner_w = (spec["w"] | 120) - 16;        // pad_all=8
  int inner_h = (spec["h"] | 60) - 16 - caption_h;
  int n = (int)bars.size();
  if (n <= 0) n = 1;
  int slot_w = inner_w / n;
  int bar_h = inner_h - 24;  // label below
  if (bar_h < 20) bar_h = 20;

  int idx = 0;
  for (JsonObjectConst bspec : bars) {
    const char* b_path = bspec["bind"] | (const char*)nullptr;
    if (!b_path) { idx++; continue; }
    lv_subject_t* sub = ctx.reg.get_or_create(b_path, SubjectKind::Float);
    if (!sub) {
      *err = std::string("kind conflict on ") + b_path;
      return nullptr;
    }
    ctx.live_paths.insert(b_path);

    // Bar sits on the LEFT of the cell; ticks fill the right gap.
    int cell_x = slot_w * idx + 2;
    int cell_y = caption_h;

    // Pull the per-bar display + range now so we can compute the
    // tick width before laying out the bar itself.
    Disp d{1.f, 0.f, 0, "", ""};
    JsonObjectConst display = bspec["display"];
    if (!display.isNull()) {
      d.scale = display["scale"] | 1.f;
      d.offset = display["offset"] | 0.f;
      d.decimals = display["decimals"] | 0;
      snprintf(d.unit, sizeof(d.unit), "%s", display["unit"] | "");
    }
    snprintf(d.path, sizeof(d.path), "%s", b_path);
    float v_min = bspec["min"] | 0.f;
    float v_max = bspec["max"] | 100.f;
    auto fmt_tick = [&](float v) {
      char buf[24];
      // The range fields are in display-space already (matches the
      // standalone bar widget convention) — don't re-apply scale.
      snprintf(buf, sizeof(buf), "%.*f", d.decimals, v);
      return std::string(buf);
    };
    std::string min_text = fmt_tick(v_min);
    std::string max_text = fmt_tick(v_max);
    // Resize bar dynamically per-cell: longer tick text (negatives,
    // 4+ digit values) needs more reserve. ~7 px per char in
    // Montserrat 14.
    // Tick column has to fit the widest of: min text, max text, and
    // the unit text (rendered on a separate row below the max tick).
    // ~7 px per char in Montserrat 14 is a safe upper bound.
    size_t unit_len = d.unit[0] ? std::strlen(d.unit) : 0;
    size_t widest = std::max({min_text.size(), max_text.size(), unit_len});
    int tick_reserve = std::max(30, (int)widest * 7 + 4);
    int bar_w = slot_w - tick_reserve - 6;
    if (bar_w < 14) bar_w = 14;
    if (bar_w > slot_w - 12) bar_w = slot_w - 12;

    lv_obj_t* bar = lv_bar_create(root);
    lv_obj_set_size(bar, px(bar_w), px(bar_h));
    lv_obj_set_pos(bar, px(cell_x), px(cell_y));
    lv_bar_set_range(bar, 0, kBarSteps);
    // When the range straddles zero we render the fill as a signed
    // delta from the zero baseline (LV_BAR_MODE_RANGE), so a value
    // of -5 on a [-10..10] bar shows a fill from the midline going
    // down rather than a fill from the bottom going up to 40%.
    bool signed_range = v_min < 0.f && v_max > 0.f;
    if (signed_range) {
      lv_bar_set_mode(bar, LV_BAR_MODE_RANGE);
    }
    lv_obj_set_style_bg_color(bar, lv_color_hex(track_hex()), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
    // LVGL's default theme uses LV_RADIUS_CIRCLE on bars, which turns
    // small near-square bars into pills/circles. Force a small fixed
    // radius so the bar reads as a rectangle at every aspect.
    lv_obj_set_style_radius(bar, px(3), LV_PART_MAIN);
    lv_obj_set_style_radius(bar, px(3), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(bar, lv_color_hex(accent_hex()), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_INDICATOR);
    // Vertical: lv_bar's default mode is horizontal; size+orientation
    // is determined by the widget aspect, so a tall narrow bar fills
    // from the top by default — we want bottom-up.
    lv_bar_set_orientation(bar, LV_BAR_ORIENTATION_VERTICAL);

    // Zero baseline marker for signed ranges. Just a "0" text label
    // at the y-coord that corresponds to v=0 on the right side of
    // the bar — same column as the min/max ticks. The bar's RANGE
    // fill (below) naturally produces the visual "above / below
    // zero" cue; an extra horizontal line on the track would be
    // covered by the indicator anyway.
    if (signed_range) {
      // y = top_of_bar + bar_h * (1 - (0 - v_min) / (v_max - v_min))
      float frac = (0.f - v_min) / (v_max - v_min);
      int baseline_y = cell_y + bar_h - (int)(bar_h * frac);
      lv_obj_t* zero_lbl = lv_label_create(root);
      lv_obj_set_style_text_color(zero_lbl, lv_color_hex(muted_hex()),
                                  LV_PART_MAIN);
      lv_obj_set_style_text_font(zero_lbl, font(14),
                                 LV_PART_MAIN);
      lv_label_set_text(zero_lbl, "0");
      lv_obj_set_pos(zero_lbl, px(cell_x + bar_w + 4), px(baseline_y - 8));
    }

    // Live value text drawn ON the bar (centered).
    lv_obj_t* val_label = lv_label_create(root);
    lv_obj_set_style_text_color(val_label, lv_color_hex(fg_hex()), LV_PART_MAIN);
    lv_obj_set_style_text_font(val_label, font(14), LV_PART_MAIN);
    lv_label_set_text(val_label, "—");
    lv_obj_set_width(val_label, px(bar_w));
    lv_obj_set_style_text_align(val_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_pos(val_label, px(cell_x), px(cell_y + bar_h / 2 - 8));

    // Min/max tick labels on the right of the bar. Auto-size them so
    // negative / many-digit values don't wrap; we reserved room
    // above. Place them flush-right of the reserved area so the
    // numbers visually align with the top / bottom of the bar.
    int tick_x = cell_x + bar_w + 4;
    int tick_w = slot_w - bar_w - 6;
    lv_obj_t* max_tick = lv_label_create(root);
    lv_obj_set_style_text_color(max_tick, lv_color_hex(muted_hex()),
                                LV_PART_MAIN);
    lv_obj_set_style_text_font(max_tick, font(14),
                               LV_PART_MAIN);
    lv_label_set_text(max_tick, max_text.c_str());
    lv_obj_set_pos(max_tick, px(tick_x), px(cell_y - 2));
    // Don't constrain width — let LVGL size to text content so long
    // negative values don't wrap. Cap height to one line.
    lv_obj_set_height(max_tick, px(16));
    lv_obj_t* min_tick = lv_label_create(root);
    lv_obj_set_style_text_color(min_tick, lv_color_hex(muted_hex()),
                                LV_PART_MAIN);
    lv_obj_set_style_text_font(min_tick, font(14),
                               LV_PART_MAIN);
    lv_label_set_text(min_tick, min_text.c_str());
    lv_obj_set_pos(min_tick, px(tick_x), px(cell_y + bar_h - 16));
    lv_obj_set_height(min_tick, px(16));
    // Unit on its own line below the max tick so it stays inside
    // the cell even for wide units ("hour", "kWh") that would
    // otherwise overflow into the next slot or get clipped at the
    // tile edge. Same muted color as the ticks.
    if (d.unit[0]) {
      lv_obj_t* unit_lbl = lv_label_create(root);
      lv_obj_set_style_text_color(unit_lbl, lv_color_hex(muted_hex()),
                                  LV_PART_MAIN);
      lv_obj_set_style_text_font(unit_lbl, font(14),
                                 LV_PART_MAIN);
      lv_label_set_text(unit_lbl, d.unit);
      lv_obj_set_pos(unit_lbl, px(tick_x), px(cell_y + 14));
      // A full line, so descenders in units such as "kg" are not cut.
      lv_obj_set_height(unit_lbl, lv_font_get_line_height(font(14)));
    }
    (void)tick_w;

    auto* bcb = new BarCellBinding{
        RangeBinding{d, v_min, v_max, colors}, val_label};
    lv_obj_set_user_data(bar, bcb);
    if (signed_range) {
      // Pre-init the start to the zero-steps position; the observer
      // sets only the end on each update. RANGE mode draws the fill
      // BETWEEN start and end, so anchoring start at zero produces
      // the "band from zero" behavior. End first: LVGL clamps the start
      // to the current end, so the bar stays empty until a reading.
      int32_t zero_steps = scale_to_steps(0.f, v_min, v_max);
      lv_bar_set_value(bar, zero_steps, LV_ANIM_OFF);
      lv_bar_set_start_value(bar, zero_steps, LV_ANIM_OFF);
    }
    lv_obj_add_event_cb(
        bar,
        [](lv_event_t* e) {
          delete static_cast<BarCellBinding*>(lv_obj_get_user_data(
              static_cast<lv_obj_t*>(lv_event_get_target(e))));
        },
        LV_EVENT_DELETE, nullptr);
    lv_subject_add_observer_obj(
        sub,
        [](lv_observer_t* obs, lv_subject_t* s) {
          auto* w = lv_observer_get_target_obj(obs);
          auto* bcb = static_cast<BarCellBinding*>(lv_obj_get_user_data(w));
          auto& rb = bcb->range;
          float raw = lv_subject_get_float(s);
          if (!has_reading(raw)) {
            // An empty bar, as before the first reading: a fill left
            // where the value was would still be read beside the dash.
            // A signed bar empties onto its zero baseline, where the
            // next fill starts; the end goes first, as LVGL clamps the
            // start to it.
            const int32_t empty = rb.min < 0.f && rb.max > 0.f
                                      ? scale_to_steps(0.f, rb.min, rb.max)
                                      : 0;
            lv_bar_set_value(w, empty, LV_ANIM_OFF);
            lv_bar_set_start_value(w, empty, LV_ANIM_OFF);
            if (lv_obj_is_valid(bcb->value_label)) {
              lv_obj_set_style_text_color(bcb->value_label,
                                          lv_color_hex(fg_hex()),
                                          LV_PART_MAIN);
              lv_label_set_text(bcb->value_label, "—");
            }
            return;
          }
          float v = raw * rb.display.scale + rb.display.offset;
          int32_t v_steps = scale_to_steps(v, rb.min, rb.max);
          if (rb.min < 0.f && rb.max > 0.f) {
            // Signed range: draw the fill from the zero baseline to
            // v, regardless of sign. start = min(zero, v); end =
            // max(zero, v).
            int32_t zero_steps = scale_to_steps(0.f, rb.min, rb.max);
            int32_t start = v_steps < zero_steps ? v_steps : zero_steps;
            int32_t end   = v_steps > zero_steps ? v_steps : zero_steps;
            lv_bar_set_start_value(w, start, LV_ANIM_OFF);
            lv_bar_set_value(w, end, LV_ANIM_OFF);
          } else {
            lv_bar_set_value(w, v_steps, LV_ANIM_OFF);
          }
          uint32_t fallback = rb.colors.fg_explicit ? rb.colors.fg
                                                     : accent_hex();
          uint32_t c = zone_color(rb.display.path, raw, fallback);
          lv_obj_set_style_bg_color(w, lv_color_hex(c), LV_PART_INDICATOR);
          // The value text sits mid-bar: once the fill reaches it, it
          // needs the color that reads on the fill, not on the track.
          const bool covered = !(rb.min < 0.f && rb.max > 0.f) &&
                               v_steps >= kBarSteps / 2;
          if (lv_obj_is_valid(bcb->value_label)) {
            lv_obj_set_style_text_color(
                bcb->value_label,
                lv_color_hex(covered ? theme::ink_on(c) : fg_hex()),
                LV_PART_MAIN);
          }
          // Live value text. We deliberately omit the unit here — the
          // unit appears once next to the ticks; repeating it on every
          // bar would crowd the small cell.
          char buf[24];
          snprintf(buf, sizeof(buf), "%.*f", rb.display.decimals, v);
          lv_label_set_text(bcb->value_label, buf);
        },
        bar, nullptr);

    // Per-bar caption below the bar. Width = bar_w so the text
    // centers under the bar itself, NOT the whole slot (which
    // includes the tick column on the right). Otherwise the
    // caption visually shifts right of where the operator expects
    // it.
    const char* b_label = bspec["label"] | "";
    if (*b_label) {
      lv_obj_t* lbl = lv_label_create(root);
      lv_obj_set_style_text_color(lbl, lv_color_hex(muted_hex()), LV_PART_MAIN);
      lv_obj_set_style_text_font(lbl, font(14), LV_PART_MAIN);
      lv_label_set_text(lbl, b_label);
      lv_obj_set_pos(lbl, px(cell_x), px(cell_y + bar_h + 4));
      lv_obj_set_width(lbl, px(bar_w));
      lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    }

    idx++;
  }

  return root;
}

// ---- button ----
//
// Momentary + hold-to-act semantics:
//   - PRESSED fires put(press_value) if hold_ms == 0; else starts a
//     timer that fires the PUT after hold_ms. A visual fill animates
//     during the hold so the operator sees the latch loading.
//   - RELEASED or PRESS_LOST fires put(release_value) if release_value
//     is set AND the press already fired. Either event during a pending
//     hold cancels the press timer with no PUT (intended).
//
// Value typing: press_value / release_value can be a bool, integer,
// float, or string in the JSON spec. We route to the matching put_*
// helper. If `bind` is omitted, the button is a no-op (action-only
// PUTs would require an `action.put.path` — that landed in v0.1
// designer but firmware never honoured it; reintroduce later if
// asked).

void put_json_value(const std::string& path, JsonVariantConst v) {
  if (v.isNull())   { put_null(path);              return; }
  if (v.is<bool>()) { put_bool(path, v.as<bool>()); return; }
  if (v.is<int>())  { put_int(path,  v.as<int>());  return; }
  if (v.is<float>()){ put_float(path,v.as<float>());return; }
  if (v.is<const char*>()) {
    const char* s = v.as<const char*>();
    if (s) put_string(path, s);
    return;
  }
  // Unknown non-null type — silently skip rather than crash.
}

struct ButtonCtx {
  std::string path;
  // Stored as the literal JSON tokens; re-parsed via a small
  // JsonDocument when fired. Simple, and avoids carrying a 4-way
  // variant union.
  std::string press_json;    // empty -> no press PUT
  std::string release_json;  // empty -> no release PUT
  uint32_t hold_ms;
  lv_timer_t* hold_timer;    // pending press; nullptr otherwise
  lv_obj_t* root;            // for redraw on press/release state
  bool press_fired;
};

void button_fire(const std::string& path, const std::string& json,
                 bool is_press) {
  // Local action sentinel: a button bound to "@drop_here" drops the
  // anchor at the boat's current fix (the panel can't compose a lat/lon
  // from a fixed press_value, so it fetches the position and PUTs it).
  // Fire on PRESS only — the release call would otherwise start a
  // second drop task. press_value is ignored; hold_ms latches as a
  // safety guard.
  if (path == "@drop_here") {
    if (is_press) drop_anchor_here();
    return;
  }
  if (json.empty()) return;
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, json);
  if (err) return;
  put_json_value(path, doc.as<JsonVariantConst>());
}

lv_obj_t* build_button(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  Colors colors = parse_colors(spec);
  // A button has no SK zone feedback loop, so unlike a value/bar/arc
  // tile, an uncolored button has no zone fallback to lean on. Read it
  // as an active, tappable tile by default rather than a flat
  // background tile — same accent used as the bar/arc indicator
  // fallback (see parse_colors' tile_hex() default above).
  if (!colors.bg_explicit) {
    colors.bg = accent_hex();
    // The palette's accent has a matching text color; a layout accent
    // gets whichever of dark or light reads on it.
    if (!colors.fg_explicit) {
      colors.fg = g_theme.accent_set && overrides_apply()
                      ? theme::ink_on(colors.bg)
                      : theme::palette().on_accent;
    }
  }
  const char* path = spec["bind"] | (const char*)nullptr;
  if (!path) { *err = "button: bind required"; return nullptr; }
  const char* caption = spec["label"] | "button";

  // Snapshot press/release values as JSON tokens so we can re-emit
  // them via the typed put_* helpers later. ArduinoJson's
  // serializeJson handles primitives + strings without quoting needs.
  //
  // A present-but-null value (e.g. RAISE = PUT null to raise the anchor)
  // must be captured as the literal token "null" — NOT skipped. isNull()
  // is true for both a missing key and an explicit JSON null, so we key
  // off whether the field is present: absent -> no PUT; null -> PUT null;
  // otherwise serialize the value. (button_fire treats an empty string
  // as "no PUT", so serialising null to "null" is what routes it through
  // put_json_value -> put_null.)
  std::string press_json;
  std::string release_json;
  if (spec["press_value"].is<JsonVariantConst>()) {
    serializeJson(spec["press_value"], press_json);  // null -> "null"
  }
  if (spec["release_value"].is<JsonVariantConst>()) {
    serializeJson(spec["release_value"], release_json);
  }
  uint32_t hold_ms = spec["hold_ms"] | 0;

  lv_obj_t* root = lv_obj_create(ctx.parent);
  mark_touch_control(root);
  apply_geometry(root, spec);
  lv_obj_set_style_bg_color(root, lv_color_hex(colors.bg), LV_PART_MAIN);
  lv_obj_set_style_border_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_pad(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(root, px(6), LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, px(8), LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);

  lv_obj_t* lbl = lv_label_create(root);
  lv_obj_set_style_text_color(lbl, lv_color_hex(colors.fg), LV_PART_MAIN);
  lv_obj_set_style_text_font(lbl, font(20), LV_PART_MAIN);
  lv_label_set_text(lbl, caption);
  lv_obj_center(lbl);

  // Sent on touch-down, a press must not also turn the page.
  if (hold_ms == 0) mark_press_keeper(root);

  auto* bctx = new ButtonCtx{path, press_json, release_json, hold_ms,
                             nullptr, root, false};
  lv_obj_set_user_data(root, bctx);
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) {
        auto* c = static_cast<ButtonCtx*>(lv_obj_get_user_data(
            static_cast<lv_obj_t*>(lv_event_get_target(e))));
        if (c->hold_timer) lv_timer_delete(c->hold_timer);
        delete c;
      },
      LV_EVENT_DELETE, nullptr);

  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) {
        auto* c = static_cast<ButtonCtx*>(lv_event_get_user_data(e));
        c->press_fired = false;
        // Visual press feedback: dim the tile slightly.
        lv_obj_set_style_bg_opa(c->root, theme::pressed_opa(), LV_PART_MAIN);
        if (c->hold_ms == 0) {
          button_fire(c->path, c->press_json, true);
          c->press_fired = true;
          return;
        }
        // Hold-to-act: wait, then PUT.
        if (c->hold_timer) lv_timer_delete(c->hold_timer);
        c->hold_timer = lv_timer_create(
            [](lv_timer_t* t) {
              auto* c = static_cast<ButtonCtx*>(lv_timer_get_user_data(t));
              button_fire(c->path, c->press_json, true);
              c->press_fired = true;
              lv_timer_delete(t);
              c->hold_timer = nullptr;
            },
            c->hold_ms, c);
        lv_timer_set_repeat_count(c->hold_timer, 1);
      },
      LV_EVENT_PRESSED, bctx);

  // PRESS_LOST ends the press like RELEASED. A finger that slides off
  // keeps the press (LVGL's press lock), so it comes only when the panel
  // takes the press away with lv_indev_wait_release: a page swipe, a
  // page change, the settings menu, a layout swap. RELEASED never follows
  // then, so a press already sent gets its release here, or the value
  // would stay pressed.
  auto release_cb = [](lv_event_t* e) {
    auto* c = static_cast<ButtonCtx*>(lv_event_get_user_data(e));
    lv_obj_set_style_bg_opa(c->root, theme::card_opa(), LV_PART_MAIN);
    if (c->hold_timer) {
      // Released before hold expired: cancel, no PUT.
      lv_timer_delete(c->hold_timer);
      c->hold_timer = nullptr;
      return;
    }
    if (c->press_fired) {
      c->press_fired = false;
      button_fire(c->path, c->release_json, false);
    }
  };
  lv_obj_add_event_cb(root, release_cb, LV_EVENT_RELEASED, bctx);
  lv_obj_add_event_cb(root, release_cb, LV_EVENT_PRESS_LOST, bctx);

  return root;
}

// ---- list ----
//
// Bound to the synthetic "notifications" virtual path: pulls rows
// from notifications_registry, re-renders on every registry change.
// Plain SK array paths are not supported in v1 — we don't have a
// generic array subject yet (every other widget kind subscribes
// scalar floats / ints / strings). Adding one is v2 work.
//
// Each row is a small label per column; columns are positioned by
// their `width` (defaults to 100px each). row_color_field is
// resolved per row to one of {alert, warn, alarm, emergency} and
// tints the row strip.

struct ListColumn {
  std::string label;
  std::string field;
  int width;
  std::string format;
};

struct ListCtx {
  std::vector<ListColumn> columns;
  std::string row_color_field;
  int max_rows;
  int row_height;
  Colors colors;
  lv_obj_t* tile;          // parent container, holds rows below header
  lv_obj_t* rows_box;      // child container we recycle on each rebuild
  int header_h;
  bool include_cleared;    // show normal/nominal rows too (audit view)
  NotificationsRegistry::ObserverToken obs_token;
};

// Resolve a dotted field against a row record. Notifications rows
// are flat ({path, state, message}) so this is overkill today, but
// keeps the door open for nested arrays in v2.
std::string read_field_str(const Notification& n, const std::string& f) {
  if (f == "path")    return n.path;
  if (f == "state")   return not_state_name(n.state);
  if (f == "message") return n.message;
  return "";
}

uint32_t row_color_for(const std::string& state_token) {
  NotState s = parse_not_state(state_token.c_str());
  switch (s) {
    case NotState::Nominal:
    case NotState::Normal:    return theme::state_color(0);
    case NotState::Alert:     return theme::state_color(1);
    case NotState::Warn:      return theme::state_color(2);
    case NotState::Alarm:     return theme::state_color(3);
    case NotState::Emergency: return theme::state_color(4);
  }
  return tile_hex();
}

// Plain rows keep the configured fg; state-coded rows take whatever
// reads on their fill.
uint32_t row_text_color_for(uint32_t row_bg, uint32_t plain_bg,
                            uint32_t default_fg) {
  return row_bg == plain_bg ? default_fg : theme::ink_on(row_bg);
}

void list_rebuild_rows(ListCtx* lc) {
  // Clear existing children of rows_box.
  lv_obj_clean(lc->rows_box);
  auto rows = notifications().snapshot(lc->include_cleared);
  int max_rows = lc->max_rows > 0 ? lc->max_rows : 8;
  int count = (int)rows.size();
  if (count > max_rows) count = max_rows;
  for (int r = 0; r < count; r++) {
    const Notification& n = rows[r];
    lv_obj_t* row = lv_obj_create(lc->rows_box);
    lv_obj_set_size(row, lv_pct(100), lc->row_height);
    lv_obj_set_pos(row, 0, r * lc->row_height);
    lv_obj_set_style_border_width(row, 0, LV_PART_MAIN);
    lv_obj_set_style_outline_width(row, 0, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(row, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(row, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(row, px(4), LV_PART_MAIN);
    lv_obj_set_scrollable(row, false);

    uint32_t bg = lc->colors.bg;
    if (!lc->row_color_field.empty()) {
      std::string token = read_field_str(n, lc->row_color_field);
      if (!token.empty()) bg = row_color_for(token);
    }
    lv_obj_set_style_bg_color(row, lv_color_hex(bg), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_PART_MAIN);
    uint32_t fg = row_text_color_for(bg, lc->colors.bg, lc->colors.fg);

    int x = 0;
    for (const ListColumn& col : lc->columns) {
      lv_obj_t* cell = lv_label_create(row);
      lv_obj_set_style_text_color(cell, lv_color_hex(fg), LV_PART_MAIN);
      lv_obj_set_style_text_font(cell, font(14), LV_PART_MAIN);
      lv_obj_set_pos(cell, x, px(4));
      lv_obj_set_width(cell, col.width);
      lv_label_set_long_mode(cell, LV_LABEL_LONG_DOT);
      // format strings are designer-only luxury; the firmware just
      // shows the raw field text.
      lv_label_set_text(cell, read_field_str(n, col.field).c_str());
      x += col.width;
    }
  }
  if (count == 0) {
    lv_obj_t* empty = lv_label_create(lc->rows_box);
    lv_obj_set_style_text_color(empty, lv_color_hex(muted_hex()), LV_PART_MAIN);
    lv_obj_set_style_text_font(empty, font(14), LV_PART_MAIN);
    lv_label_set_text(empty, "(no pending notifications)");
    lv_obj_center(empty);
  }
}

lv_obj_t* build_notifications(BuildCtx& ctx, JsonObjectConst spec,
                              std::string* err) {
  const Colors colors = parse_colors(spec);
  JsonArrayConst columns = spec["columns"];
  if (columns.isNull() || columns.size() == 0) {
    *err = "notifications: columns[] required";
    return nullptr;
  }

  lv_obj_t* root = lv_obj_create(ctx.parent);
  apply_geometry(root, spec);
  lv_obj_set_style_bg_color(root, lv_color_hex(colors.bg), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(root, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_border_color(root, lv_color_hex(edge_hex()), LV_PART_MAIN);
  lv_obj_set_style_border_width(root, px(1), LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_pad(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(root, px(6), LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, px(8), LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);

  // Caption.
  const char* caption = spec["label"] | (const char*)nullptr;
  int header_h = 0;
  if (caption) {
    lv_obj_t* cap = lv_label_create(root);
    lv_obj_set_style_text_color(cap, lv_color_hex(muted_hex()), LV_PART_MAIN);
    lv_obj_set_style_text_font(cap, font(14), LV_PART_MAIN);
    lv_label_set_text(cap, caption);
    lv_obj_align(cap, LV_ALIGN_TOP_LEFT, 0, 0);
    header_h = 20;
  }

  // Column header row.
  lv_obj_t* hdr = lv_obj_create(root);
  lv_obj_set_size(hdr, lv_pct(100), px(20));
  lv_obj_set_pos(hdr, 0, px(header_h));
  lv_obj_set_style_bg_opa(hdr, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_style_border_side(hdr, LV_BORDER_SIDE_BOTTOM, LV_PART_MAIN);
  lv_obj_set_style_border_color(hdr, lv_color_hex(edge_hex()), LV_PART_MAIN);
  lv_obj_set_style_border_width(hdr, px(1), LV_PART_MAIN);
  lv_obj_set_style_outline_width(hdr, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(hdr, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(hdr, 0, LV_PART_MAIN);
  lv_obj_set_style_pad_all(hdr, 0, LV_PART_MAIN);
  lv_obj_set_scrollable(hdr, false);

  auto* lc = new ListCtx{};
  lc->tile = root;
  lc->max_rows = spec["max_rows"] | 8;
  lc->row_height = px(spec["row_height"] | 28);
  lc->row_color_field = spec["row_color_field"] | "";
  lc->colors = colors;
  lc->header_h = header_h + 20;
  lc->include_cleared = spec["include_cleared"] | false;

  int x = 0;
  for (JsonObjectConst c : columns) {
    ListColumn col;
    col.label = c["label"] | "";
    col.field = c["field"] | "";
    col.width = px(c["width"] | 100);
    col.format = c["format"] | "";
    lc->columns.push_back(col);

    lv_obj_t* h = lv_label_create(hdr);
    lv_obj_set_style_text_color(h, lv_color_hex(muted_hex()), LV_PART_MAIN);
    lv_obj_set_style_text_font(h, font(14), LV_PART_MAIN);
    lv_obj_set_pos(h, x, 0);
    lv_obj_set_width(h, col.width);
    lv_label_set_text(h, col.label.c_str());
    x += col.width;
  }

  // Rows container — replaced wholesale on each registry change.
  // Vertical-only scroll so the operator can touch-drag through more
  // notifications than fit in the visible area. max_rows still caps
  // the number actually rendered (memory bound); when geometry is
  // smaller than max_rows × row_height the remainder scrolls.
  lv_obj_t* rows_box = lv_obj_create(root);
  lv_obj_set_size(rows_box, lv_pct(100),
                  px((spec["h"] | 60) - lc->header_h - 16));
  lv_obj_set_pos(rows_box, 0, px(lc->header_h));
  lv_obj_set_style_bg_opa(rows_box, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_style_border_width(rows_box, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_width(rows_box, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(rows_box, 0, LV_PART_MAIN);
  lv_obj_set_style_pad_all(rows_box, 0, LV_PART_MAIN);
  lv_obj_set_scroll_dir(rows_box, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(rows_box, LV_SCROLLBAR_MODE_AUTO);
  lc->rows_box = rows_box;

  // Stash ctx; deregister the observer + free on delete (the
  // registry-observer capture would otherwise dangle after teardown
  // and segfault on the next notification delta).
  lv_obj_set_user_data(root, lc);
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) {
        auto* lc = static_cast<ListCtx*>(lv_obj_get_user_data(
            static_cast<lv_obj_t*>(lv_event_get_target(e))));
        notifications().off_change(lc->obs_token);
        delete lc;
      },
      LV_EVENT_DELETE, nullptr);

  // Initial render + observe future registry changes.
  list_rebuild_rows(lc);
  lc->obs_token = notifications().on_change([lc]() { list_rebuild_rows(lc); });

  return root;
}

// ---- anchor watch -------------------------------------------------------
//
// A compass rose with a needle pointing to the dropped anchor plus a
// radius ring showing how close the boat is to the alarm limit. Binds
// four navigation.anchor.* paths (all published by an anchor-alarm SK
// plugin): apparentBearing (needle, boat-relative — up = anchor ahead),
// currentRadius + maxRadius (ring fill + centre distance), and state
// ("on"/"off"). The drag alarm itself rides notifications.navigation.
// anchor, handled by the notifications registry + alert overlay, so it's
// deliberately NOT part of this widget.
//
// Unlike the single-bind value widgets, this observes all four subjects;
// each observer updates its slice of one shared AnchorCtx and re-renders
// the composite from the last-known values.
struct AnchorCtx {
  lv_obj_t* needle;      // lv_line, recomputed from apparentBearing
  lv_obj_t* ring;        // lv_arc, value = currentRadius / maxRadius
  lv_obj_t* dist;        // centre distance label
  lv_obj_t* caption;     // "of NN m" range / "ANCHOR UP"
  lv_point_precise_t needle_pts[2];
  float cx, cy, needle_len;
  Disp dist_disp;        // display scaling for the centre distance text
  // Last-known values; any observer redraws from these.
  bool state_on = false;    // navigation.anchor.state == "on"
  bool state_off = false;   // navigation.anchor.state == "off"
  bool have_bearing = false;
  float bearing_rad = 0.f;  // apparentBearing (0 = ahead), radians
  bool have_cur = false;    // a currentRadius reading arrived, 0 included
  float cur_m = 0.f;
  float max_m = 0.f;
};

// Anchored if the plugin says state="on", OR we have a positive maxRadius.
// The state string only arrives over the WS (on drop + a slow periodic
// re-broadcast) and is skipped by the REST value seed, whereas maxRadius
// is a float the seed delivers — so keying off it too lets the dial come
// alive from the cold-start fetch instead of waiting for the next state
// delta. A state "off" overrides it.
static bool anchor_is_watching(const AnchorCtx* a) {
  return !a->state_off && (a->state_on || a->max_m > 0.f);
}

// Warn margin (m): yellow once the boat is within this of the limit.
static constexpr float kAnchorWarnMarginM = 3.0f;

// Ring colour by absolute margin to the alarm limit, not a ratio — a
// fixed safety margin is what matters at anchor (3 m of slack means the
// same whether the rode is 20 m or 60 m):
//   red    — past the limit (currentRadius > maxRadius): dragging.
//   yellow — within kAnchorWarnMarginM of the limit but still inside.
//   green  — comfortably inside.
static uint32_t anchor_ring_color(float cur_m, float max_m) {
  if (cur_m > max_m) return theme::state_color(3);
  if (max_m - cur_m <= kAnchorWarnMarginM) return theme::state_color(1);
  return theme::state_color(0);
}

static void anchor_render(AnchorCtx* a) {
  if (!anchor_is_watching(a)) {
    // Anchor up / no watch: dim everything, hide the needle, show a
    // placeholder instead of a stale bearing + distance.
    lv_obj_set_hidden(a->needle, true);
    lv_arc_set_value(a->ring, 0);
    lv_obj_set_style_arc_color(a->ring, lv_color_hex(muted_hex()),
                               LV_PART_INDICATOR);
    lv_label_set_text(a->dist, "—");
    lv_label_set_text(a->caption, "ANCHOR UP");
    return;
  }

  // Ring FILL is still the fraction of the limit (0..1, clamped) — a
  // visual "how far out of my scope am I". COLOUR is by absolute margin
  // (see anchor_ring_color). max=0 guards a divide-by-zero.
  float frac = (a->have_cur && a->max_m > 0.f) ? (a->cur_m / a->max_m) : 0.f;
  if (frac < 0.f) frac = 0.f;
  if (frac > 1.f) frac = 1.f;
  lv_arc_set_value(a->ring, (int32_t)(frac * kBarSteps));
  // Until a positive maxRadius arrives the margin is undefined — keep the
  // ring muted rather than flashing red/yellow off a 0 limit. This can
  // happen when state="on" lands before the maxRadius delta.
  uint32_t ring_color = a->have_cur && a->max_m > 0.f
                            ? anchor_ring_color(a->cur_m, a->max_m)
                            : muted_hex();
  lv_obj_set_style_arc_color(a->ring, lv_color_hex(ring_color),
                             LV_PART_INDICATOR);

  // Centre distance (currentRadius) in display units.
  if (a->have_cur) {
    float dv = a->cur_m * a->dist_disp.scale + a->dist_disp.offset;
    lv_label_set_text_fmt(a->dist, "%.*f", a->dist_disp.decimals, dv);
  } else {
    lv_label_set_text(a->dist, "—");
  }
  if (a->max_m > 0.f) {
    float mv = a->max_m * a->dist_disp.scale + a->dist_disp.offset;
    lv_label_set_text_fmt(a->caption, "of %.*f %s", a->dist_disp.decimals, mv,
                          a->dist_disp.unit);
  } else {
    lv_label_set_text(a->caption, a->dist_disp.unit);
  }

  // Needle: apparentBearing is boat-relative with 0 = dead ahead, so up
  // on the rose. Screen angle 0 points +x (right); rotate by -90° so 0
  // rad points up, then add the bearing (clockwise = starboard).
  if (a->have_bearing) {
    float scr = a->bearing_rad - (float)M_PI / 2.f;
    a->needle_pts[0].x = (lv_value_precise_t)a->cx;
    a->needle_pts[0].y = (lv_value_precise_t)a->cy;
    a->needle_pts[1].x =
        (lv_value_precise_t)(a->cx + a->needle_len * cosf(scr));
    a->needle_pts[1].y =
        (lv_value_precise_t)(a->cy + a->needle_len * sinf(scr));
    lv_line_set_points(a->needle, a->needle_pts, 2);
    lv_obj_set_hidden(a->needle, false);
  } else {
    // Anchored but no heading to reference apparentBearing against.
    lv_obj_set_hidden(a->needle, true);
  }
}

lv_obj_t* build_anchor(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  // Fixed path family — the widget owns its bindings rather than taking a
  // single `bind`, since it needs the whole navigation.anchor.* set.
  const char* kStatePath = "navigation.anchor.state";
  const char* kBearingPath = "navigation.anchor.apparentBearing";
  const char* kCurPath = "navigation.anchor.currentRadius";
  const char* kMaxPath = "navigation.anchor.maxRadius";

  lv_subject_t* s_state = ctx.reg.get_or_create(kStatePath, SubjectKind::String);
  lv_subject_t* s_brg = ctx.reg.get_or_create(kBearingPath, SubjectKind::Float);
  lv_subject_t* s_cur = ctx.reg.get_or_create(kCurPath, SubjectKind::Float);
  lv_subject_t* s_max = ctx.reg.get_or_create(kMaxPath, SubjectKind::Float);
  if (!s_state || !s_brg || !s_cur || !s_max) {
    *err = "anchor: subject kind conflict on navigation.anchor.*";
    return nullptr;
  }
  ctx.live_paths.insert(kStatePath);
  ctx.live_paths.insert(kBearingPath);
  ctx.live_paths.insert(kCurPath);
  ctx.live_paths.insert(kMaxPath);

  const Colors colors = parse_colors(spec);
  lv_obj_t* root = lv_obj_create(ctx.parent);
  apply_geometry(root, spec);
  lv_obj_set_style_bg_opa(root, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_style_border_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, 0, LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);

  int box_w = px(spec["w"] | 140);
  int box_h = px(spec["h"] | 140);
  int side = box_w < box_h ? box_w : box_h;
  float cx = box_w / 2.0f;
  float cy = box_h / 2.0f;

  // Full-circle rose backdrop (thin muted ring) — a plain bg arc.
  lv_obj_t* rose = lv_arc_create(root);
  lv_obj_set_size(rose, side, side);
  lv_obj_align(rose, LV_ALIGN_CENTER, 0, 0);
  lv_arc_set_bg_angles(rose, 0, 360);
  lv_arc_set_angles(rose, 0, 0);
  lv_obj_remove_style(rose, NULL, LV_PART_KNOB);
  lv_obj_set_clickable(rose, false);
  lv_obj_set_style_arc_color(rose, lv_color_hex(track_hex()), LV_PART_MAIN);
  lv_obj_set_style_arc_width(rose, px(2), LV_PART_MAIN);

  // Radius ring: a 270° arc (gap at the bottom) whose indicator fills
  // with the current/max fraction. Sits just inside the rose.
  lv_obj_t* ring = lv_arc_create(root);
  int ring_side = side - side / 8;
  lv_obj_set_size(ring, ring_side, ring_side);
  lv_obj_align(ring, LV_ALIGN_CENTER, 0, 0);
  lv_arc_set_range(ring, 0, kBarSteps);
  lv_arc_set_bg_angles(ring, 135, 45);
  lv_arc_set_angles(ring, 135, 135);
  lv_obj_remove_style(ring, NULL, LV_PART_KNOB);
  lv_obj_set_clickable(ring, false);
  lv_obj_set_style_arc_color(ring, lv_color_hex(track_hex()), LV_PART_MAIN);
  lv_obj_set_style_arc_width(ring, side / 14, LV_PART_MAIN);
  lv_obj_set_style_arc_width(ring, side / 14, LV_PART_INDICATOR);

  // Needle — an lv_line from centre outward. lv_line stores the points
  // pointer (doesn't copy), so the backing buffer lives in AnchorCtx.
  lv_obj_t* needle = lv_line_create(root);
  lv_obj_set_style_line_color(needle, lv_color_hex(colors.fg), LV_PART_MAIN);
  lv_obj_set_style_line_width(needle, px(3), LV_PART_MAIN);
  lv_obj_set_style_line_rounded(needle, true, LV_PART_MAIN);

  // Centre distance + caption.
  lv_obj_t* dist = lv_label_create(root);
  lv_obj_set_style_text_color(dist, lv_color_hex(colors.fg), LV_PART_MAIN);
  lv_obj_set_style_text_font(dist, font(28), LV_PART_MAIN);
  lv_label_set_text(dist, "—");
  lv_obj_align(dist, LV_ALIGN_CENTER, 0, px(-4));

  lv_obj_t* caption = lv_label_create(root);
  lv_obj_set_style_text_color(caption, lv_color_hex(muted_hex()), LV_PART_MAIN);
  lv_obj_set_style_text_font(caption, font(14), LV_PART_MAIN);
  lv_label_set_text(caption, "ANCHOR UP");
  lv_obj_align_to(caption, dist, LV_ALIGN_OUT_BOTTOM_MID, 0, px(2));

  auto* a = new AnchorCtx{};
  a->needle = needle;
  a->ring = ring;
  a->dist = dist;
  a->caption = caption;
  a->cx = cx;
  a->cy = cy;
  a->needle_len = ring_side / 2.0f - side / 14.0f - pxf(4.0f);
  a->dist_disp = parse_display(spec);
  // The centre text is currentRadius; if the layout gave no display
  // unit, default to metres (the SK unit for the radius paths).
  if (a->dist_disp.unit[0] == '\0') {
    snprintf(a->dist_disp.unit, sizeof(a->dist_disp.unit), "m");
  }

  // Ownership: root frees the AnchorCtx on delete; the four observers
  // are auto-removed by LVGL when their target object (root) is deleted.
  lv_obj_set_user_data(root, a);
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) {
        delete static_cast<AnchorCtx*>(lv_obj_get_user_data(
            static_cast<lv_obj_t*>(lv_event_get_target(e))));
      },
      LV_EVENT_DELETE, nullptr);

  // state: "on"/"off" → anchored flag.
  lv_subject_add_observer_obj(
      s_state,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* w = lv_observer_get_target_obj(obs);
        auto* a = static_cast<AnchorCtx*>(lv_obj_get_user_data(w));
        const char* v = static_cast<const char*>(lv_subject_get_pointer(s));
        a->state_on = v && strcasecmp(v, "on") == 0;
        // A raise ends the watch and its radius; one the seed brings later
        // must not start it again, and the next drop waits for its own.
        a->state_off = v && strcasecmp(v, "off") == 0;
        if (a->state_off) a->max_m = 0.f;
        anchor_render(a);
      },
      root, nullptr);

  // apparentBearing (rad). The plugin sends null when there's no heading
  // to reference it against, which reaches the subject as no reading.
  lv_subject_add_observer_obj(
      s_brg,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* w = lv_observer_get_target_obj(obs);
        auto* a = static_cast<AnchorCtx*>(lv_obj_get_user_data(w));
        const float brg = lv_subject_get_float(s);
        // No reading (a null, or stale): the needle goes, not stays.
        a->have_bearing = has_reading(brg);
        if (a->have_bearing) a->bearing_rad = brg;
        anchor_render(a);
      },
      root, nullptr);

  lv_subject_add_observer_obj(
      s_cur,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* w = lv_observer_get_target_obj(obs);
        auto* a = static_cast<AnchorCtx*>(lv_obj_get_user_data(w));
        const float cur = lv_subject_get_float(s);
        a->have_cur = has_reading(cur);
        if (a->have_cur) a->cur_m = cur;
        anchor_render(a);
      },
      root, nullptr);

  lv_subject_add_observer_obj(
      s_max,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* w = lv_observer_get_target_obj(obs);
        auto* a = static_cast<AnchorCtx*>(lv_obj_get_user_data(w));
        const float max = lv_subject_get_float(s);
        // No reading is not a raise: a stream lost or a quiet radius past
        // stale_s leaves the watch, and its track, as they were. The raise
        // is the state "off".
        if (has_reading(max)) a->max_m = max;
        anchor_render(a);
      },
      root, nullptr);

  anchor_render(a);  // initial (idle) paint
  return root;
}

// ---- anchor track -------------------------------------------------------
//
// NORTH-UP swing plot: anchor at centre, watch-zone ring, and the boat's
// recent track around it — the "cycle" the anchor-alarm webapp shows.
// North is up and the frame is geographically fixed (unlike the `anchor`
// dial's boat-relative needle), so the swing pattern reflects real
// wind/current shifts on the ground, not the boat's heading. Live tail:
// every new currentRadius / bearingTrue sample appends a point at its
// polar position (radius = fraction of maxRadius, angle = bearingTrue,
// 0 = North). The track fades with age — newest bright, oldest dim — via
// a few opacity-banded polylines.
//
// Live-only by design: shows the swing since the widget loaded, not the
// whole session (that would need the SK History API). Binds
// navigation.anchor.{state,bearingTrue,currentRadius,maxRadius}.

// Fixed cap; a swing is slow, so a few hundred points cover a long tail.
static constexpr int kTrackMax = 256;
// Age bands: contiguous slices of the ordered buffer, each drawn as one
// lv_line at a decreasing opacity so the track fades oldest -> newest.
static constexpr int kTrackBands = 5;

struct AnchorTrackCtx {
  lv_obj_t* zone;                        // watch-zone boundary circle
  lv_obj_t* boat;                        // current-position dot
  lv_obj_t* chain;                       // chain-out (maxRadius) label on ring
  lv_obj_t* caption;                     // small "NN / MM m" readout / UP
  lv_obj_t* bands[kTrackBands];          // one lv_line per age band
  // lv_line keeps the points POINTER (no copy), so both buffers must be
  // PER-INSTANCE and outlive the widget: band_pts holds the samples in
  // ring order; `ordered` is the temporal-order layout each band's line
  // points into. A shared static buffer would let one widget's redraw
  // corrupt another's live line data.
  lv_point_precise_t band_pts[kTrackMax];
  lv_point_precise_t ordered[kTrackMax];
  int head = 0;                          // ring write index
  int count = 0;                         // valid points (<= kTrackMax)
  float cx, cy, plot_r, boat_r;          // centre, max plot radius, dot size
  uint32_t track_hex;
  Disp dist_disp;
  bool state_on = false;
  bool state_off = false;
  bool have_bearing = false;
  float bearing_rad = 0.f;
  bool have_cur = false;
  float cur_m = 0.f;
  float max_m = 0.f;
  std::string id;                        // widget id, keys the kept tail
};

// The swing tail survives a rebuild: a theme change at sunset rebuilds
// the layout, and a boat at anchor should not lose the track it has drawn
// so far. The new tree is built while the old one is still alive, so the
// tail is copied from the live widget with the same id, and only while
// the geometry is unchanged.
// A list per id, because a failed build's widgets come and go while the
// shown ones stay.
static std::unordered_map<std::string, std::vector<AnchorTrackCtx*>>&
live_tracks() {
  static std::unordered_map<std::string, std::vector<AnchorTrackCtx*>> m;
  return m;
}

static bool anchor_track_watching(const AnchorTrackCtx* a) {
  return !a->state_off && (a->state_on || a->max_m > 0.f);
}

// Boat-relative polar -> screen point, north up. bearingTrue 0 = North =
// up, 90° = East = right, on a screen whose +y points down.
static lv_point_precise_t anchor_track_xy(const AnchorTrackCtx* a, float frac) {
  if (frac > 1.f) frac = 1.f;
  float r = frac * a->plot_r;
  lv_point_precise_t p;
  p.x = (lv_value_precise_t)(a->cx + r * sinf(a->bearing_rad));
  p.y = (lv_value_precise_t)(a->cy - r * cosf(a->bearing_rad));
  return p;
}

// Rebuild the banded polylines from the ring buffer. Oldest points dim,
// newest bright, so the track fades with age.
static void anchor_track_redraw(AnchorTrackCtx* a) {
  if (!anchor_track_watching(a) || a->count < 2) {
    for (int b = 0; b < kTrackBands; ++b)
      lv_obj_set_hidden(a->bands[b], true);
    return;
  }
  int n = a->count;
  int start = (a->head - n + kTrackMax) % kTrackMax;
  for (int i = 0; i < n; ++i)
    a->ordered[i] = a->band_pts[(start + i) % kTrackMax];

  for (int b = 0; b < kTrackBands; ++b) {
    int lo = (int)((long)b * n / kTrackBands);
    int hi = (int)((long)(b + 1) * n / kTrackBands);
    if (lo > 0) lo -= 1;                  // overlap for continuity (never < 0)
    int len = hi - lo;
    if (len < 2) { lv_obj_set_hidden(a->bands[b], true); continue; }
    lv_line_set_points(a->bands[b], &a->ordered[lo], len);
    lv_opa_t opa = (lv_opa_t)(LV_OPA_20 +
                              (LV_OPA_COVER - LV_OPA_20) * b / (kTrackBands - 1));
    lv_obj_set_style_line_opa(a->bands[b], opa, LV_PART_MAIN);
    lv_obj_set_hidden(a->bands[b], false);
  }
}

static void anchor_track_render(AnchorTrackCtx* a) {
  if (!anchor_track_watching(a)) {
    lv_obj_set_hidden(a->boat, true);
    lv_label_set_text(a->caption, "ANCHOR UP");
    lv_label_set_text(a->chain, "");
    lv_obj_set_style_border_color(a->zone, lv_color_hex(track_hex()), LV_PART_MAIN);
    a->count = 0;  // reset the tail when the anchor comes up
    anchor_track_redraw(a);
    return;
  }

  // Boundary ring colour = drag margin (same palette as the boat dot and
  // the anchor dial's ring): green comfortably inside, yellow within the
  // warn margin, red once currentRadius exceeds maxRadius.
  uint32_t margin_color = a->have_cur && a->max_m > 0.f
                              ? anchor_ring_color(a->cur_m, a->max_m)
                              : track_hex();
  lv_obj_set_style_border_color(a->zone, lv_color_hex(margin_color),
                                LV_PART_MAIN);

  // Chain-out label on the ring = maxRadius.
  if (a->max_m > 0.f) {
    float mv = a->max_m * a->dist_disp.scale + a->dist_disp.offset;
    lv_label_set_text_fmt(a->chain, "%.*f %s", a->dist_disp.decimals, mv,
                          a->dist_disp.unit);
  } else {
    lv_label_set_text(a->chain, "");
  }

  // Small readout at the bottom edge: current distance.
  if (a->have_cur && a->max_m > 0.f) {
    float dv = a->cur_m * a->dist_disp.scale + a->dist_disp.offset;
    lv_label_set_text_fmt(a->caption, "%.*f %s", a->dist_disp.decimals, dv,
                          a->dist_disp.unit);
  } else {
    lv_label_set_text(a->caption, "");
  }

  // Current-position dot: placed at the boat's polar position, coloured
  // by drag margin (same palette as the boundary ring).
  if (a->have_bearing && a->have_cur && a->max_m > 0.f) {
    lv_point_precise_t p = anchor_track_xy(a, a->cur_m / a->max_m);
    lv_obj_set_pos(a->boat, (int)(p.x - a->boat_r), (int)(p.y - a->boat_r));
    lv_obj_set_style_bg_color(a->boat,
                              lv_color_hex(anchor_ring_color(a->cur_m, a->max_m)),
                              LV_PART_MAIN);
    lv_obj_set_hidden(a->boat, false);
  } else {
    lv_obj_set_hidden(a->boat, true);
  }
  anchor_track_redraw(a);
}

// Append the boat's current position as a track point (on a fresh
// bearingTrue or currentRadius). Skips near-duplicate points so a boat
// sitting still doesn't fill the buffer with one spot.
static void anchor_track_push(AnchorTrackCtx* a) {
  if (!anchor_track_watching(a) || !a->have_bearing || !a->have_cur ||
      a->max_m <= 0.f)
    return;
  lv_point_precise_t p = anchor_track_xy(a, a->cur_m / a->max_m);
  if (a->count > 0) {
    int last = (a->head - 1 + kTrackMax) % kTrackMax;
    float dx = (float)(p.x - a->band_pts[last].x);
    float dy = (float)(p.y - a->band_pts[last].y);
    if (dx * dx + dy * dy < 4.0f) return;  // < 2 px moved: skip
  }
  a->band_pts[a->head] = p;
  a->head = (a->head + 1) % kTrackMax;
  if (a->count < kTrackMax) a->count++;
}

lv_obj_t* build_anchor_track(BuildCtx& ctx, JsonObjectConst spec,
                             std::string* err) {
  const char* kStatePath = "navigation.anchor.state";
  const char* kBearingPath = "navigation.anchor.bearingTrue";
  const char* kCurPath = "navigation.anchor.currentRadius";
  const char* kMaxPath = "navigation.anchor.maxRadius";

  lv_subject_t* s_state = ctx.reg.get_or_create(kStatePath, SubjectKind::String);
  lv_subject_t* s_brg = ctx.reg.get_or_create(kBearingPath, SubjectKind::Float);
  lv_subject_t* s_cur = ctx.reg.get_or_create(kCurPath, SubjectKind::Float);
  lv_subject_t* s_max = ctx.reg.get_or_create(kMaxPath, SubjectKind::Float);
  if (!s_state || !s_brg || !s_cur || !s_max) {
    *err = "anchor_track: subject kind conflict on navigation.anchor.*";
    return nullptr;
  }
  ctx.live_paths.insert(kStatePath);
  ctx.live_paths.insert(kBearingPath);
  ctx.live_paths.insert(kCurPath);
  ctx.live_paths.insert(kMaxPath);

  const Colors colors = parse_colors(spec);
  lv_obj_t* root = lv_obj_create(ctx.parent);
  apply_geometry(root, spec);
  lv_obj_set_style_bg_opa(root, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_style_border_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, 0, LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);

  int box_w = px(spec["w"] | 140);
  int box_h = px(spec["h"] | 140);
  int side = box_w < box_h ? box_w : box_h;
  float cx = box_w / 2.0f;
  float cy = box_h / 2.0f;

  // Watch-zone boundary: a plain hollow circle (north up). frac 1.0 =
  // maxRadius lands on this circle. A radar/map look, not a gauge dial.
  int zone_side = side - side / 12;
  lv_obj_t* zone = lv_obj_create(root);
  lv_obj_set_size(zone, zone_side, zone_side);
  lv_obj_align(zone, LV_ALIGN_CENTER, 0, 0);
  lv_obj_set_style_radius(zone, LV_RADIUS_CIRCLE, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(zone, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_style_border_color(zone, lv_color_hex(track_hex()), LV_PART_MAIN);
  lv_obj_set_style_border_width(zone, px(2), LV_PART_MAIN);
  lv_obj_set_style_outline_width(zone, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(zone, 0, LV_PART_MAIN);
  lv_obj_set_clickable(zone, false);
  lv_obj_set_scrollable(zone, false);

  // Anchor mark at centre (small filled dot).
  int anchor_d = side / 16; if (anchor_d < px(4)) anchor_d = px(4);
  lv_obj_t* mark = lv_obj_create(root);
  lv_obj_set_size(mark, anchor_d, anchor_d);
  lv_obj_align(mark, LV_ALIGN_CENTER, 0, 0);
  lv_obj_set_style_radius(mark, LV_RADIUS_CIRCLE, LV_PART_MAIN);
  lv_obj_set_style_bg_color(mark, lv_color_hex(muted_hex()), LV_PART_MAIN);
  lv_obj_set_style_border_width(mark, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_width(mark, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(mark, 0, LV_PART_MAIN);
  lv_obj_set_clickable(mark, false);
  lv_obj_set_scrollable(mark, false);

  auto* a = new AnchorTrackCtx{};
  a->zone = zone;
  a->cx = cx;
  a->cy = cy;
  // frac 1.0 (currentRadius == maxRadius) maps to the boundary circle.
  a->plot_r = zone_side / 2.0f;
  a->boat_r = (side / 22.0f); if (a->boat_r < pxf(3.f)) a->boat_r = pxf(3.f);
  a->track_hex = colors.fg;
  a->id = spec["id"] | "";
  // Held aside until the subjects' first callbacks have run: with the
  // anchor state not known yet they would clear it.
  const AnchorTrackCtx* prev = nullptr;
  if (!a->id.empty()) {
    auto it = live_tracks().find(a->id);
    // Ids are unique per screen only, so several may share one.
    if (it != live_tracks().end()) {
      for (const AnchorTrackCtx* other : it->second) {
        if (other->cx == a->cx && other->cy == a->cy &&
            other->plot_r == a->plot_r) {
          prev = other;
          break;
        }
      }
    }
  }
  lv_point_precise_t kept_pts[kTrackMax];
  int kept_head = 0, kept_count = 0;
  if (prev && prev->count > 0) {
    memcpy(kept_pts, prev->band_pts, sizeof(kept_pts));
    kept_head = prev->head;
    kept_count = prev->count;
  }
  if (!a->id.empty()) live_tracks()[a->id].push_back(a);
  a->dist_disp = parse_display(spec);
  if (a->dist_disp.unit[0] == '\0') {
    snprintf(a->dist_disp.unit, sizeof(a->dist_disp.unit), "m");
  }

  // Track band polylines (drawn above the zone circle, below the boat dot).
  for (int b = 0; b < kTrackBands; ++b) {
    lv_obj_t* ln = lv_line_create(root);
    lv_obj_set_style_line_color(ln, lv_color_hex(a->track_hex), LV_PART_MAIN);
    lv_obj_set_style_line_width(ln, px(2), LV_PART_MAIN);
    lv_obj_set_style_line_rounded(ln, true, LV_PART_MAIN);
    lv_obj_set_hidden(ln, true);
    a->bands[b] = ln;
  }

  // Current-position dot (drawn last = on top).
  lv_obj_t* boat = lv_obj_create(root);
  lv_obj_set_size(boat, (int)(a->boat_r * 2), (int)(a->boat_r * 2));
  lv_obj_set_style_radius(boat, LV_RADIUS_CIRCLE, LV_PART_MAIN);
  lv_obj_set_style_border_width(boat, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_width(boat, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(boat, 0, LV_PART_MAIN);
  lv_obj_set_hidden(boat, true);
  lv_obj_set_clickable(boat, false);
  lv_obj_set_scrollable(boat, false);
  a->boat = boat;

  // Chain-out (maxRadius) label sitting on the top of the boundary ring.
  lv_obj_t* chain = lv_label_create(root);
  lv_obj_set_style_text_color(chain, lv_color_hex(muted_hex()), LV_PART_MAIN);
  lv_obj_set_style_text_font(chain, font(14), LV_PART_MAIN);
  lv_obj_set_style_bg_color(chain, lv_color_hex(tile_hex()), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(chain, LV_OPA_COVER, LV_PART_MAIN);  // punch through the ring
  lv_obj_set_style_pad_hor(chain, px(3), LV_PART_MAIN);
  lv_label_set_text(chain, "");
  // Centre it on the top edge of the boundary circle.
  lv_obj_align(chain, LV_ALIGN_CENTER, 0, -(int)(a->plot_r));
  a->chain = chain;

  // Small current-radius readout at the bottom edge.
  lv_obj_t* caption = lv_label_create(root);
  lv_obj_set_style_text_color(caption, lv_color_hex(muted_hex()), LV_PART_MAIN);
  lv_obj_set_style_text_font(caption, font(14), LV_PART_MAIN);
  lv_label_set_text(caption, "ANCHOR UP");
  lv_obj_align(caption, LV_ALIGN_BOTTOM_MID, 0, 0);
  a->caption = caption;

  lv_obj_set_user_data(root, a);
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) {
        auto* a = static_cast<AnchorTrackCtx*>(lv_obj_get_user_data(
            static_cast<lv_obj_t*>(lv_event_get_target(e))));
        if (a && !a->id.empty()) {
          auto it = live_tracks().find(a->id);
          if (it != live_tracks().end()) {
            auto& v = it->second;
            v.erase(std::remove(v.begin(), v.end(), a), v.end());
            if (v.empty()) live_tracks().erase(it);
          }
        }
        delete a;
      },
      LV_EVENT_DELETE, nullptr);

  lv_subject_add_observer_obj(
      s_state,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* w = lv_observer_get_target_obj(obs);
        auto* a = static_cast<AnchorTrackCtx*>(lv_obj_get_user_data(w));
        const char* v = static_cast<const char*>(lv_subject_get_pointer(s));
        a->state_on = v && strcasecmp(v, "on") == 0;
        a->state_off = v && strcasecmp(v, "off") == 0;
        if (a->state_off) a->max_m = 0.f;
        anchor_track_render(a);
      },
      root, nullptr);

  lv_subject_add_observer_obj(
      s_brg,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* w = lv_observer_get_target_obj(obs);
        auto* a = static_cast<AnchorTrackCtx*>(lv_obj_get_user_data(w));
        const float brg = lv_subject_get_float(s);
        a->have_bearing = has_reading(brg);
        if (!a->have_bearing) {
          anchor_track_render(a);
          return;
        }
        a->bearing_rad = brg;
        anchor_track_push(a);
        anchor_track_render(a);
      },
      root, nullptr);

  lv_subject_add_observer_obj(
      s_cur,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* w = lv_observer_get_target_obj(obs);
        auto* a = static_cast<AnchorTrackCtx*>(lv_obj_get_user_data(w));
        const float cur = lv_subject_get_float(s);
        a->have_cur = has_reading(cur);
        if (!a->have_cur) {
          anchor_track_render(a);
          return;
        }
        a->cur_m = cur;
        anchor_track_push(a);
        anchor_track_render(a);
      },
      root, nullptr);

  lv_subject_add_observer_obj(
      s_max,
      [](lv_observer_t* obs, lv_subject_t* s) {
        auto* w = lv_observer_get_target_obj(obs);
        auto* a = static_cast<AnchorTrackCtx*>(lv_obj_get_user_data(w));
        const float max = lv_subject_get_float(s);
        if (has_reading(max)) a->max_m = max;
        anchor_track_render(a);
      },
      root, nullptr);

  if (kept_count > 0) {
    memcpy(a->band_pts, kept_pts, sizeof(a->band_pts));
    a->head = kept_head;
    a->count = kept_count;
  }
  anchor_track_render(a);
  return root;
}

}  // namespace

namespace {
// Per-widget context for the voice mic button: a poll timer that reflects the
// satellite state (0 disc / 1 idle / 2 listening / 3 speaking). idle_text /
// idle_fg are the widget's configured label + colour, restored on the idle
// state so a custom label/fg_color isn't stomped by the state indicator.
struct VoiceCtx {
  lv_obj_t* root;
  lv_obj_t* label;
  lv_timer_t* timer;
  std::string idle_text;
  uint32_t idle_fg;
  int last = -1;
};
}  // namespace

// `voice` — a push-to-talk mic button. Tap to start a voice command; the
// tile reflects the satellite state. No SK bind — it drives the local
// Wyoming satellite's PTT directly (like @audio_mute is panel-local).
lv_obj_t* build_voice(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  (void)err;
  const Colors colors = parse_colors(spec);
  const char* caption = spec["label"] | "TALK";

  lv_obj_t* root = lv_obj_create(ctx.parent);
  mark_touch_control(root);
  apply_geometry(root, spec);
  lv_obj_set_style_bg_color(root, lv_color_hex(colors.bg), LV_PART_MAIN);
  lv_obj_set_style_border_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(root, px(6), LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, px(8), LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);

  lv_obj_t* lbl = lv_label_create(root);
  lv_obj_set_style_text_color(lbl, lv_color_hex(colors.fg), LV_PART_MAIN);
  lv_obj_set_style_text_font(lbl, font(20), LV_PART_MAIN);
  lv_label_set_text(lbl, caption);
  lv_obj_center(lbl);

  auto* vc = new VoiceCtx{root, lbl, nullptr, caption, colors.fg, -1};
  lv_obj_set_user_data(root, vc);

  // Press-and-hold: hold the button to stream the mic, release to send. The
  // held state is level-triggered (set true on press, false on release), so
  // the exact ordering of LVGL press/release/press-lost events doesn't race —
  // whatever the last event says wins. Snappier than tap-then-wait-for-silence.
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) {
        lv_obj_set_style_bg_opa(
            static_cast<lv_obj_t*>(lv_event_get_target(e)),
            theme::pressed_opa(), LV_PART_MAIN);
        voice().set_ptt_held(true);
      },
      LV_EVENT_PRESSED, nullptr);
  // RELEASED (lift over the button) and PRESS_LOST (finger dragged off) both
  // end the hold.
  auto release_cb = [](lv_event_t* e) {
    lv_obj_set_style_bg_opa(
        static_cast<lv_obj_t*>(lv_event_get_target(e)), theme::card_opa(),
        LV_PART_MAIN);
    voice().set_ptt_held(false);
  };
  lv_obj_add_event_cb(root, release_cb, LV_EVENT_RELEASED, nullptr);
  lv_obj_add_event_cb(root, release_cb, LV_EVENT_PRESS_LOST, nullptr);

  // Poll the satellite state ~4 Hz on the UI task and update
  // the caption/colour: LISTENING (green) while streaming mic, "…" when the
  // orchestrator is disconnected, else the caption.
  vc->timer = lv_timer_create(
      [](lv_timer_t* t) {
        auto* c = static_cast<VoiceCtx*>(lv_timer_get_user_data(t));
        int s = voice().state_code();
        if (s == c->last) return;
        c->last = s;
        switch (s) {
          case 2:  // listening
            lv_label_set_text(c->label, "LISTENING");
            lv_obj_set_style_text_color(c->label, lv_color_hex(theme::state_color(0)),
                                        LV_PART_MAIN);
            break;
          case 0:  // disconnected
            lv_label_set_text(c->label, "\xE2\x80\xA6");  // …
            lv_obj_set_style_text_color(c->label, lv_color_hex(muted_hex()),
                                        LV_PART_MAIN);
            break;
          default:  // idle / speaking — restore the widget's own label + fg
            lv_label_set_text(c->label, c->idle_text.c_str());
            lv_obj_set_style_text_color(c->label, lv_color_hex(c->idle_fg),
                                        LV_PART_MAIN);
            break;
        }
      },
      250, vc);

  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) {
        auto* c = static_cast<VoiceCtx*>(lv_obj_get_user_data(
            static_cast<lv_obj_t*>(lv_event_get_target(e))));
        // If the widget is torn down mid-hold (a layout swap during a press),
        // no RELEASED/PRESS_LOST fires — clear PTT so it doesn't stay stuck.
        voice().set_ptt_held(false);
        if (c->timer) lv_timer_delete(c->timer);
        delete c;
      },
      LV_EVENT_DELETE, nullptr);

  return root;
}

// ---------------------------------------------------------------------------
// "stream" — remote view: ACK-paced MJPEG from the SignalK box, decoded by
// the P4 hardware JPEG engine and shown through a plain lv_image so the
// alert/status overlays and the 180° flush rotation keep working. The
// network task runs ONLY while the widget's screen is visible; the layout
// manager drives that through stream_widgets_notify_visibility().

namespace {

// Shared with posted lambdas and the network callback via shared_ptr, so a
// widget teardown can never leave them dangling. `alive` is written on the
// UI thread only; the network callback reads it.
struct StreamShared {
  std::atomic<bool> alive{true};
  // Bumped on every stop/reset (UI thread). A frame posted under an older
  // epoch must not touch the image: its pixels live in the PREVIOUS client
  // session's buffers, which the stream task frees on exit — rendering them
  // is a use-after-free read of recycled PSRAM.
  std::atomic<uint32_t> epoch{0};
  SemaphoreHandle_t render_sem = nullptr;
  lv_obj_t* img = nullptr;         // UI thread only
  lv_obj_t* placeholder = nullptr; // UI thread only
  lv_image_dsc_t dsc[2] = {};
  const uint8_t* buf[2] = {nullptr, nullptr};
  ~StreamShared() {
    if (render_sem) vSemaphoreDelete(render_sem);
  }
};

struct StreamCtx {
  lv_obj_t* root = nullptr;
  std::string host;  // empty = follow the SK server
  uint16_t port = 5004;
  bool touch = true;
  uint16_t touch_port = 5005;
  bool started = false;
  bool visible = false;
  uint32_t watch_timer = 0;
  int64_t voice_busy_until = 0;  // esp_timer us; stream paused until then
  int udp_sock = -1;
  lv_point_t last_sent = {-32768, -32768};
  std::shared_ptr<StreamShared> sh;
};

// Live stream widgets (UI thread only). An explicit registry rather than a
// magic tag in lv user_data: other widget kinds keep unrelated payloads in
// that slot (the tab buttons even store bare ints), so probing it would be
// a type-punned read of foreign objects.
std::vector<StreamCtx*> g_stream_widgets;

// All stream_* helpers below run on the UI thread.

void stream_try_start(StreamCtx* c) {
  if (c->started) return;
  std::string host = c->host;
  if (host.empty()) {  // follow the SK server
    espos_sk_server_t srv;
    if (espos_sk_get_server(&srv) == ESP_OK) host = srv.host;
  }
  if (host.empty()) return;  // SK not discovered yet; the watch timer retries

  auto sh = c->sh;
  // Capture must match the PANEL resolution (not the widget size) for the
  // 1:1 touch mapping; the client rejects frames of any other geometry.
  bool ok = stream_client_start(
      host.c_str(), c->port, (uint32_t)LV_HOR_RES, (uint32_t)LV_VER_RES,
      [sh](const StreamFrame& f) {
        // Network task. The posted swap must run before this frame's buffer
        // is reused two frames from now; the semaphore paces us to the UI
        // task's queue drain, which also paces the ACK to real render speed.
        if (!sh->alive.load()) return;
        const uint32_t ep = sh->epoch.load();
        ui::post([sh, f, ep]() {
          if (sh->alive.load() && ep == sh->epoch.load()) {
            int idx = (f.px == sh->buf[0]) ? 0 : (f.px == sh->buf[1] ? 1 : -1);
            if (idx < 0) {  // first sighting of this decode buffer
              idx = sh->buf[0] ? 1 : 0;
              sh->buf[idx] = f.px;
              lv_image_dsc_t* d = &sh->dsc[idx];
              d->header.magic = LV_IMAGE_HEADER_MAGIC;
              d->header.cf = LV_COLOR_FORMAT_RGB565;
              d->header.flags = LV_IMAGE_FLAGS_MODIFIABLE;
              d->header.w = f.w;
              d->header.h = f.h;
              d->header.stride = f.w * 2;
              d->data_size = f.w * 2 * f.h;
              d->data = f.px;
            }
            lv_image_set_src(sh->img, &sh->dsc[idx]);
            lv_obj_invalidate(sh->img);
            if (sh->placeholder) lv_obj_set_hidden(sh->placeholder, true);
          }
          xSemaphoreGive(sh->render_sem);
        });
        // Bounded so a stalled UI can't wedge the network task (the frame is
        // simply not render-paced then).
        xSemaphoreTake(sh->render_sem, pdMS_TO_TICKS(2000));
      });
  if (ok) c->started = true;  // else: soak/another widget holds the client — retry
}

void stream_do_stop(StreamCtx* c) {
  // Only stop what we started: the client is a singleton also used by the
  // /stream_soak harness.
  if (!c->started) return;
  stream_client_stop();
  c->started = false;
  // The stopped client frees its decode buffers on exit, and the next
  // session allocates fresh ones — drop every reference to the old pixels
  // NOW (src, dsc mapping) and invalidate frames already in the post queue
  // via the epoch, or LVGL re-renders freed PSRAM on the next show.
  c->sh->epoch.fetch_add(1);
  c->sh->buf[0] = c->sh->buf[1] = nullptr;
  lv_image_set_src(c->sh->img, nullptr);
  if (c->sh->placeholder) {
    lv_label_set_text(c->sh->placeholder, "connecting…");
    lv_obj_set_hidden(c->sh->placeholder, false);
  }
}

void stream_watch_tick(StreamCtx* c) {
  if (!c->visible) return;
  // Self-heal ownership: if anything stopped the singleton out from under
  // us (a teardown-ordering surprise, a future caller), re-derive `started`
  // from the client's real state so the retry below can run instead of the
  // widget staying dark while believing it still owns a session.
  if (c->started && !stream_client_stats().running) c->started = false;
  if (!c->started) stream_try_start(c);
  // Yield the radio to the voice mic uplink while the satellite is active:
  // a full-rate stream downlink otherwise starves the uplink and the
  // question reaches the orchestrator as silence. The picture freezes on
  // its last frame, then resumes. Latch a short tail past the last active
  // sample so the brief Listening->Idle->Speaking gap (Idle returns at the
  // transcript, before the reply plays) does not un-pause mid-exchange and
  // let the reply contend for the radio.
  const int vstate = voice().state_code();  // 2 listening, 3 speaking
  if (vstate == 2 || vstate == 3) {
    c->voice_busy_until = esp_timer_get_time() + 2000000;  // +2 s tail
  }
  const bool voice_busy = esp_timer_get_time() < c->voice_busy_until;
  stream_client_set_paused(voice_busy);
  const StreamStats s = stream_client_stats();
  lv_obj_t* ph = c->sh->placeholder;
  if (!ph) return;
  const int64_t age_ms =
      s.last_frame_us > 0 ? (esp_timer_get_time() - s.last_frame_us) / 1000 : -1;
  const bool have_frame = c->started && s.connected && s.last_frame_us > 0;
  // A deliberate pause freezes frames — don't misreport it as "no signal"
  // — but only suppress the placeholder once a frame has actually been
  // shown, or a pause during startup/reconnect would blank the tile.
  if ((voice_busy && have_frame) ||
      (have_frame && age_ms >= 0 && age_ms < 3000)) {
    lv_obj_set_hidden(ph, true);
  } else {
    lv_label_set_text(ph, (c->started && s.connected) ? "no signal" : "connecting…");
    lv_obj_set_hidden(ph, false);
  }
}

void stream_set_visible(StreamCtx* c, bool vis) {
  if (vis == c->visible) return;
  c->visible = vis;
  if (vis) {
    stream_try_start(c);
    if (!c->watch_timer) {
      // 250 ms, not 1 s: the tick also drives the voice pause, and a
      // full second of latency at an utterance boundary is enough radio
      // contention to gap the mic capture. Cheap — the body is a couple
      // of atomic reads plus one placeholder visibility check.
      c->watch_timer = cockpit_hal::ui::every(250, [c]() { stream_watch_tick(c); });
    }
  } else {
    if (c->watch_timer) {
      cockpit_hal::ui::cancel(c->watch_timer);
      c->watch_timer = 0;
    }
    stream_do_stop(c);
  }
}

void stream_touch_send(StreamCtx* c, uint16_t x, uint16_t y, uint8_t type) {
  // Reuse the stream task's resolved server address — never resolve a
  // hostname on the UI thread (a slow DNS lookup here stalls LVGL until
  // the watchdog fires). No connected stream also means there is nothing
  // on the other end to click.
  uint32_t peer_be = 0;
  if (!stream_client_peer(&peer_be)) return;
  if (c->udp_sock < 0) {
    c->udp_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (c->udp_sock < 0) return;
  }
  struct sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(c->touch_port);
  addr.sin_addr.s_addr = peer_be;
  // Old wire format kept: LE u16 x, LE u16 y, u8 type (0 down/1 move/2 up),
  // 3 pad bytes. The server's XTEST injector already speaks it.
  uint8_t pkt[8] = {};
  pkt[0] = x & 0xff;
  pkt[1] = x >> 8;
  pkt[2] = y & 0xff;
  pkt[3] = y >> 8;
  pkt[4] = type;
  sendto(c->udp_sock, pkt, sizeof(pkt), 0, (struct sockaddr*)&addr, sizeof(addr));
}

void stream_touch_event(lv_event_t* e) {
  auto* c = static_cast<StreamCtx*>(lv_event_get_user_data(e));
  if (!c || !c->visible) return;
  const lv_event_code_t code = lv_event_get_code(e);
  uint8_t type;
  if (code == LV_EVENT_PRESSED) type = 0;
  else if (code == LV_EVENT_PRESSING) type = 1;
  else type = 2;  // RELEASED / PRESS_LOST

  lv_indev_t* indev = lv_indev_active();
  if (!indev) return;
  lv_point_t p;
  lv_indev_get_point(indev, &p);
  if (type == 1 && p.x == c->last_sent.x && p.y == c->last_sent.y) return;
  c->last_sent = p;

  // Logical (rotated) screen coords match the captured frame 1:1 as long as
  // capture resolution == panel resolution; only the widget offset differs.
  lv_area_t a;
  lv_obj_get_coords(static_cast<lv_obj_t*>(lv_event_get_target(e)), &a);
  int32_t x = p.x - a.x1;
  int32_t y = p.y - a.y1;
  if (x < 0) x = 0;
  if (y < 0) y = 0;
  stream_touch_send(c, (uint16_t)x, (uint16_t)y, type);
}

}  // namespace

lv_obj_t* build_stream(BuildCtx& ctx, JsonObjectConst spec, std::string* err) {
  const Colors colors = parse_colors(spec);

  lv_obj_t* root = lv_obj_create(ctx.parent);
  apply_geometry(root, spec);
  lv_obj_set_style_bg_color(root, lv_color_hex(colors.bg), LV_PART_MAIN);
  lv_obj_set_style_border_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_outline_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(root, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(root, 0, LV_PART_MAIN);
  lv_obj_set_style_pad_all(root, 0, LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);

  auto* c = new StreamCtx();
  c->root = root;
  c->host = spec["host"] | "";
  c->port = (uint16_t)(spec["port"] | 5004);
  c->touch = spec["touch"] | true;
  c->touch_port = (uint16_t)(spec["touch_port"] | 5005);
  c->sh = std::make_shared<StreamShared>();
  c->sh->render_sem = xSemaphoreCreateBinary();
  if (!c->sh->render_sem) {
    delete c;
    *err = "stream: semaphore alloc failed";
    lv_obj_delete(root);
    return nullptr;
  }

  // Frame surface first, placeholder second: the "connecting…/no signal"
  // badge must draw ON TOP of the last frame, not vanish behind it.
  lv_obj_t* img = lv_image_create(root);
  lv_obj_align(img, LV_ALIGN_TOP_LEFT, 0, 0);
  c->sh->img = img;

  lv_obj_t* ph = lv_label_create(root);
  lv_obj_set_style_text_color(ph, lv_color_hex(colors.fg), LV_PART_MAIN);
  lv_obj_set_style_text_font(ph, font(20), LV_PART_MAIN);
  lv_label_set_text(ph, "connecting…");
  lv_obj_center(ph);
  c->sh->placeholder = ph;

  if (c->touch) {
    lv_obj_set_clickable(img, true);
    lv_obj_add_event_cb(img, stream_touch_event, LV_EVENT_PRESSED, c);
    lv_obj_add_event_cb(img, stream_touch_event, LV_EVENT_PRESSING, c);
    lv_obj_add_event_cb(img, stream_touch_event, LV_EVENT_RELEASED, c);
    lv_obj_add_event_cb(img, stream_touch_event, LV_EVENT_PRESS_LOST, c);
  }

  g_stream_widgets.push_back(c);
  lv_obj_set_user_data(root, c);
  lv_obj_add_event_cb(
      root,
      [](lv_event_t* e) {
        auto* c = static_cast<StreamCtx*>(lv_obj_get_user_data(
            static_cast<lv_obj_t*>(lv_event_get_target(e))));
        g_stream_widgets.erase(
            std::remove(g_stream_widgets.begin(), g_stream_widgets.end(), c),
            g_stream_widgets.end());
        if (c->watch_timer) cockpit_hal::ui::cancel(c->watch_timer);
        // After this, posted frame lambdas and the network callback see a
        // dead widget and only give the semaphore / return.
        c->sh->alive.store(false);
        if (c->started) stream_client_stop();
        if (c->udp_sock >= 0) close(c->udp_sock);
        delete c;
      },
      LV_EVENT_DELETE, nullptr);

  return root;
}

void stream_widgets_notify_visibility(lv_obj_t* container, bool visible) {
  if (!container) return;
  for (auto* c : g_stream_widgets) {
    if (lv_obj_get_parent(c->root) == container) stream_set_visible(c, visible);
  }
}

static lv_obj_t* build_kind(BuildCtx& ctx, JsonObjectConst spec,
                            std::string* err) {
  const char* type = spec["type"] | (const char*)nullptr;
  if (!type) { *err = "widget missing type"; return nullptr; }
  std::string t(type);
  if (t == "label")  return build_label(ctx, spec, err);
  if (t == "value")  return build_value(ctx, spec, err);
  if (t == "toggle") return build_toggle(ctx, spec, err);
  if (t == "arc")    return build_arc(ctx, spec, err);
  if (t == "bar")      return build_bar(ctx, spec, err);
  if (t == "bargroup") return build_bargroup(ctx, spec, err);
  if (t == "button")   return build_button(ctx, spec, err);
  if (t == "notifications") return build_notifications(ctx, spec, err);
  if (t == "anchor")   return build_anchor(ctx, spec, err);
  if (t == "anchor_track") return build_anchor_track(ctx, spec, err);
  if (t == "voice")    return build_voice(ctx, spec, err);
  // mute_speaker/mute_mic are the original names, kept as aliases: the
  // switches always read ON = working, so the mute_ prefix said the opposite
  // of what the tile does. Layouts saved with the old kinds keep rendering.
  if (t == "speaker" || t == "mute_speaker")
    return build_speaker(ctx, spec, err);
  if (t == "mic" || t == "mute_mic") return build_mic(ctx, spec, err);
  if (t == "volume")       return build_volume(ctx, spec, err);
  if (t == "slider")       return build_slider(ctx, spec, err);
  if (t == "stream")       return build_stream(ctx, spec, err);
  if (t == "tank")         return build_tank(ctx, spec, err);
  if (t == "battery")      return build_battery(ctx, spec, err);
  if (t == "lamp")         return build_lamp(ctx, spec, err);
  if (t == "trend")        return build_trend(ctx, spec, err);
  if (t == "wind" || t == "compass" || t == "heel" || t == "performance" ||
      t == "rudder") {
    return build_sail_widget(ctx, spec, err);
  }
  if (t == "chart") return build_chart_widget(ctx, spec, err);
  if (t == "autopilot" || t == "heading_tape") {
    return build_helm_widget(ctx, spec, err);
  }
  if (t == "position" || t == "clock" || t == "horizon" || t == "select" ||
      t == "timer" || t == "alert") {
    return build_info_widget(ctx, spec, err);
  }
  *err = std::string("unknown widget kind: ") + t;
  return nullptr;
}

lv_obj_t* build_widget(BuildCtx& ctx, JsonObjectConst spec,
                       std::string* err) {
  lv_obj_t* root = build_kind(ctx, spec, err);
  theme::dress_card(root);
  return root;
}

TileColors parse_tile_colors(JsonObjectConst spec) {
  TileColors c{tile_hex(), fg_hex(), false, false};
  c.bg_explicit =
      parse_hex_color(spec["bg_color"] | (const char*)nullptr, &c.bg);
  c.fg_explicit =
      parse_hex_color(spec["fg_color"] | (const char*)nullptr, &c.fg);
  return c;
}

}  // namespace jlp
