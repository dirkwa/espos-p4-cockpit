// SPDX-License-Identifier: Apache-2.0
//
// The widget kinds this player builds and the fields each one reads, as
// /hello reports them. A raw JSON literal, so /hello splices it in with
// ArduinoJson's serialized() instead of building dozens of JsonObjects per
// call. In a header because the WASM build reports the same catalog for a
// browser display. Keep it in step with build_widget() in
// widget_factory.cpp.
#pragma once

// A panel leaves out what it cannot run. The WASM build has no sdkconfig and
// reports every kind.
#if __has_include("sdkconfig.h")
#include "sdkconfig.h"
#include "soc/soc_caps.h"
#define JLP_CATALOG_AUDIO CONFIG_COCKPIT_HAS_AUDIO
#define JLP_CATALOG_STREAM SOC_JPEG_DECODE_SUPPORTED
#else
#define JLP_CATALOG_AUDIO 1
#define JLP_CATALOG_STREAM 1
#endif

namespace jlp {

inline constexpr const char* kWidgetCatalogJson =
    "{"
      "\"label\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"bind\",\"display\",\"show_description\",\"bg_color\",\"fg_color\"]},"
      "\"value\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"bind\",\"display\",\"history_s\",\"bg_color\",\"fg_color\"]},"
      "\"toggle\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"bind\",\"bg_color\",\"fg_color\"]},"
      "\"arc\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"bind\",\"display\",\"min\",\"max\",\"start_angle\",\"end_angle\",\"ticks\",\"tick_labels\",\"bands\",\"history_s\",\"bg_color\",\"fg_color\"]},"
      "\"bar\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"bind\",\"display\",\"min\",\"max\",\"vertical\",\"history_s\",\"bg_color\",\"fg_color\"]},"
      "\"bargroup\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"bars\",\"bg_color\",\"fg_color\"]},"
      "\"button\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"bind\",\"press_value\",\"release_value\",\"hold_ms\",\"bg_color\",\"fg_color\"]},"
      "\"notifications\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"max_rows\",\"row_height\",\"columns\",\"row_color_field\",\"include_cleared\",\"bg_color\",\"fg_color\"]},"
      "\"anchor\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"display\",\"fg_color\"]},"
      "\"anchor_track\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"display\",\"fg_color\"]},"
#if JLP_CATALOG_AUDIO
      "\"voice\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"bg_color\",\"fg_color\"]},"
      // The catalogue is what a designer should OFFER, not everything the
      // device accepts: it feeds the "Add widget" palette directly. Listing
      // the mute_speaker/mute_mic aliases here would put four buttons on it
      // for two controls and invite new layouts to use the deprecated name.
      // Acceptance lives in widget_factory's dispatch; JLP-PROTOCOL documents
      // the aliases for anyone reading an old layout.
      "\"speaker\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"bg_color\",\"fg_color\"]},"
      "\"mic\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"bg_color\",\"fg_color\"]},"
      "\"volume\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"bg_color\",\"fg_color\"]},"
#endif
      "\"slider\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"bind\",\"display\",\"min\",\"max\",\"bg_color\",\"fg_color\"]},"
#if JLP_CATALOG_STREAM
      "\"stream\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"host\",\"port\",\"touch\",\"touch_port\",\"bg_color\",\"fg_color\"]},"
#endif
      "\"tank\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"bind\",\"style\",\"fluid\",\"capacity_bind\",\"capacity\",\"display\",\"bg_color\",\"fg_color\"]},"
      "\"battery\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"bind\",\"voltage_bind\",\"current_bind\",\"time_bind\",\"bg_color\",\"fg_color\"]},"
      "\"lamp\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"bind\",\"active\",\"bg_color\",\"fg_color\"]},"
      "\"trend\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"bind\",\"display\",\"window_s\",\"invert\",\"min\",\"max\",\"limit\",\"bind2\",\"display2\",\"stats\",\"bg_color\",\"fg_color\"]},"
      "\"wind\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"display\",\"range\",\"true_wind\",\"target_angle\",\"bg_color\",\"fg_color\"]},"
      "\"compass\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"heading_ref\",\"markers\",\"bg_color\",\"fg_color\"]},"
      "\"heel\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"warn_heel\",\"bg_color\",\"fg_color\"]},"
      "\"performance\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"display\",\"bg_color\",\"fg_color\"]},"
      "\"rudder\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"max\",\"bg_color\",\"fg_color\"]},"
      "\"chart\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"chart\",\"zoom\",\"ais\",\"ais_range\",\"bg_color\",\"fg_color\"]},"
      "\"autopilot\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"modes\",\"tack\",\"heading_ref\",\"bg_color\",\"fg_color\"]},"
      "\"heading_tape\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"heading_ref\",\"markers\",\"span\",\"bg_color\",\"fg_color\"]},"
      "\"position\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"bind\",\"format\",\"bg_color\",\"fg_color\"]},"
      "\"clock\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"format\",\"utc\",\"bg_color\",\"fg_color\"]},"
      "\"horizon\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"pitch_range\",\"fg_color\"]},"
      "\"select\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"bind\",\"options\",\"bg_color\"]},"
      "\"timer\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"minutes\",\"bg_color\",\"fg_color\"]},"
      "\"alert\":{\"fields\":[\"x\",\"y\",\"w\",\"h\",\"label\",\"bind\",\"bg_color\",\"fg_color\"]}"
    "}";

}  // namespace jlp
