// SPDX-License-Identifier: Apache-2.0
//
// Layout pixels to screen pixels. The panel draws a layout one for one
// (factor 1, where px() and font() change nothing); the browser build
// raises the factor on a dense screen so text and lines stay sharp.
#pragma once

#include <cmath>
#include <cstdint>

#include "fonts/jlp_fonts.h"
#include "lvgl.h"

namespace jlp::scale {

inline float g_factor = 1.0f;

// Returns the font for a size in screen pixels, or null for the compiled
// one. The browser build hands TrueType fonts at any size here; the panel
// has only its compiled sizes and leaves it null.
using FontSource = const lv_font_t* (*)(int32_t screen_px);
inline FontSource g_font_source = nullptr;
// The same for the icon font, which main/jlp/icons/jlp_icons.ttf holds.
inline FontSource g_icon_source = nullptr;

inline bool active() { return g_factor != 1.0f; }

}  // namespace jlp::scale

namespace jlp {

/** A length in layout pixels, in screen pixels. A visible line stays visible. */
inline int32_t px(int32_t v) {
  if (!scale::active()) return v;
  const auto r = static_cast<int32_t>(std::lround(v * scale::g_factor));
  if (v > 0 && r < 1) return 1;
  if (v < 0 && r > -1) return -1;
  return r;
}

inline float pxf(float v) { return v * scale::g_factor; }

/**
 * The compiled font for a size in screen pixels: the largest one that fits,
 * so text never outgrows the tile it was sized for.
 */
inline const lv_font_t* compiled_font(int32_t screen_px) {
  if (screen_px >= 36) return &jlp_font_36;
  if (screen_px >= 28) return &jlp_font_28;
  if (screen_px >= 20) return &jlp_font_20;
  if (screen_px >= 16) return &jlp_font_16;
  return &jlp_font_14;
}

/** The font for a size in layout pixels, drawn at the current factor. */
inline const lv_font_t* font(int32_t layout_px) {
  const int32_t want = px(layout_px);
  if (scale::active() && scale::g_font_source) {
    if (const lv_font_t* f = scale::g_font_source(want)) return f;
  }
  return compiled_font(want);
}

}  // namespace jlp
