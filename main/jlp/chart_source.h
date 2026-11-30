// SPDX-License-Identifier: Apache-2.0
//
// Where the `chart` widget gets its pictures and its AIS targets: chart
// tiles drawn by the signalk-espos-charts plugin, and the targets it
// reduces from the server's vessels. The panel implements this in
// net/chart_source.cpp (HTTP to the plugin, inflate, a PSRAM cache); a
// build without it (the browser renderer) gets the empty defaults beside
// the widget, so the widget draws its overlays on a plain background.
//
// Every function runs on the UI task.
#pragma once

#include <cstdint>
#include <vector>

#include "lvgl.h"

namespace jlp::chart {

constexpr int kTileSize = 256;

enum class Theme : uint8_t { Day, Dark, Night };

struct TileId {
  // The plugin's chart id, or "auto" for every vector chart.
  char chart[32];
  Theme theme;
  uint8_t z;
  uint32_t x, y;
};

// The tile as a 256 x 256 RGB565 image when it is cached, else nullptr
// after asking for it; the change listener runs when it arrives. The
// descriptor stays valid until the listener next runs.
const lv_image_dsc_t* tile(const TileId& id);

enum class Danger : uint8_t { None, Warn, Alarm };

struct Target {
  float latitude, longitude;
  // Radians true and m/s; NAN when the target does not send them.
  float cog, sog, heading;
  Danger danger;
  bool lost;
  char name[24];
};

// The latest AIS targets around the own vessel, most dangerous first.
const std::vector<Target>& targets();

// Asks for AIS targets within `range_m` on behalf of `owner`, or stops
// asking with 0. Targets are fetched while anyone asks, at the largest
// range asked for.
void want_targets(const void* owner, float range_m);

// Called on the UI task when a tile or new targets arrived.
void set_change_listener(void (*fn)());

}  // namespace jlp::chart
