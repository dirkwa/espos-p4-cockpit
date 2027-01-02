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

// What the meta of a path said. The contract and the timeout come in
// separate meta parts, so each is kept on its own.
struct Policy {
  bool event = false;        // updateContract "event": never stale
  bool has_timeout = false;  // a numeric timeout was given
  uint32_t timeout_ms = 0;   // 0: never stale
};

// Seconds to ms, kept apart from 0 (never stale): a positive duration is at
// least 1 ms, and one past what 32 bits hold is the longest they do.
inline uint32_t ms_of(double s) {
  if (!(s > 0)) return 0;
  const double ms = s * 1000;
  if (ms >= 4294967295.0) return 4294967295u;
  return ms < 1 ? 1 : static_cast<uint32_t>(ms);
}

inline std::unordered_map<std::string, Policy>& table() {
  static std::unordered_map<std::string, Policy> t;
  return t;
}

// signalk-server's staleness rules (docs/setup/staleness.md): an `event`
// path only changes on change, so silence is no failure, whatever timeout
// it also carries; `timeout: 0` means never stale and a positive `timeout`
// is the path's own limit. "auto" is the server's to work out from the
// update rate and leaves the default. A meta part that names neither
// keeps what an earlier one said, as the server sends meta in parts.
inline void note_meta(const std::string& path, JsonObjectConst meta) {
  if (path.empty() || meta.isNull()) return;
  const char* contract = meta["updateContract"] | (const char*)nullptr;
  JsonVariantConst timeout = meta["timeout"];
  if (contract == nullptr && timeout.isNull()) return;
  Policy& p = table()[path];
  if (contract != nullptr) p.event = std::strcmp(contract, "event") == 0;
  if (timeout.is<double>()) {
    const double s = timeout.as<double>();
    // A negative timeout is none: the layout's limit applies, as it does
    // when the meta names no timeout.
    p.has_timeout = s >= 0;
    p.timeout_ms = p.has_timeout ? ms_of(s) : 0;
  } else if (!timeout.isNull()) {
    p.has_timeout = false;  // "auto"
  }
  if (!p.event && !p.has_timeout) table().erase(path);
}

// Milliseconds without an update after which the value at `path` counts as
// gone; 0 is never. `layout_ms` is the layout's `stale_s` in ms, 0 when the
// layout leaves it to the server.
inline uint32_t timeout_ms(const std::string& path, uint32_t layout_ms) {
  if (layout_ms == 0) return 0;
  auto it = table().find(path);
  if (it == table().end()) return layout_ms;
  if (it->second.event) return 0;
  return it->second.has_timeout ? it->second.timeout_ms : layout_ms;
}

// The same for a switch state, which a press acts on: only a positive
// `timeout` in the path's own meta, as the layout's `stale_s` is sized for
// instruments that update every second, and a switch that reports twice a
// minute would be locked most of the time. 0 when the layout leaves
// staleness to the server.
inline uint32_t switch_timeout_ms(const std::string& path, uint32_t layout_ms) {
  if (layout_ms == 0) return 0;
  auto it = table().find(path);
  if (it == table().end() || it->second.event || !it->second.has_timeout) return 0;
  return it->second.timeout_ms;
}

}  // namespace jlp::stale
