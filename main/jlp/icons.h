// SPDX-License-Identifier: Apache-2.0
//
// Icons by name, drawn with the icon font scripts/gen-icons.sh builds from
// main/jlp/icons/icons.json. Header only, so the browser build gets them
// without a source list of its own.
#pragma once

#include <cstdint>
#include <cstring>

#include "fonts/jlp_icons.h"
#include "scale.h"

namespace jlp {

/** The text that draws icon `name` in an icon font, or null if there is no such icon. */
inline const char* icon_glyph(const char* name) {
  if (name == nullptr) return nullptr;
  for (const auto& e : icons::kTable) {
    if (strcmp(e.name, name) == 0) return e.glyph;
  }
  return nullptr;
}

/**
 * The icon font for a size in layout pixels, drawn at the current factor:
 * the largest compiled size that fits, as compiled_font() picks text.
 */
inline const lv_font_t* icon_font(int32_t layout_px) {
  const int32_t want = px(layout_px);
  if (scale::active() && scale::g_icon_source) {
    if (const lv_font_t* f = scale::g_icon_source(want)) return f;
  }
  const lv_font_t* best = icons::kFonts[0].font;
  for (const auto& f : icons::kFonts) {
    if (f.px <= want) best = f.font;
  }
  return best;
}

}  // namespace jlp
