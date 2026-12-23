// SPDX-License-Identifier: Apache-2.0
//
// How long a number may go without an update before the panel shows a dash
// instead of it: what each path's Signal K meta says, else the layout's
// `stale_s`. Header-only, so the browser build shares it without a source
// of its own: whoever feeds meta (zone_registry.cpp on the panel, the WASM
// bridge in the browser) calls note_meta(), and the layout player asks
// timeout_ms().
#pragma once

#include <ArduinoJson.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>

namespace jlp::stale {

// What the meta of a path said: 0 never stale, else milliseconds. A path
// without an entry takes the layout's default.
inline std::unordered_map<std::string, uint32_t>& table() {
  static std::unordered_map<std::string, uint32_t> t;
  return t;
}

// signalk-server's staleness rules (docs/setup/staleness.md): an `event`
// path only changes on change, so silence is no failure; `timeout: 0` means
// never stale and a positive `timeout` is the path's own limit. "auto" is
// the server's to work out from the update rate and leaves the default. A
// meta item that names neither keeps what an earlier one said, as the
// server sends meta in parts.
inline void note_meta(const std::string& path, JsonObjectConst meta) {
  if (path.empty() || meta.isNull()) return;
  const char* contract = meta["updateContract"] | (const char*)nullptr;
  JsonVariantConst timeout = meta["timeout"];
  if (contract != nullptr && std::strcmp(contract, "event") == 0) {
    table()[path] = 0;
  } else if (timeout.is<double>()) {
    const double s = timeout.as<double>();
    // Past a day the layout's limit is the better guess; a negative one is
    // no limit at all.
    if (s > 0 && s <= 86400) {
      table()[path] = static_cast<uint32_t>(s * 1000);
    } else if (s == 0) {
      table()[path] = 0;
    }
  } else if (contract != nullptr && std::strcmp(contract, "periodic") == 0) {
    table().erase(path);
  }
}

// Milliseconds without an update after which the value at `path` counts as
// gone; 0 is never. `layout_ms` is the layout's `stale_s` in ms, 0 when the
// layout leaves it to the server.
inline uint32_t timeout_ms(const std::string& path, uint32_t layout_ms) {
  if (layout_ms == 0) return 0;
  auto it = table().find(path);
  return it == table().end() ? layout_ms : it->second;
}

}  // namespace jlp::stale
