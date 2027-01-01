// SPDX-License-Identifier: Apache-2.0
//
// The panel's chart source: tiles and AIS targets from the
// signalk-espos-charts plugin on the Signal K server.
//
// Tiles arrive as 256 x 256 RGB565 little endian, zlib-deflated (2 to 9 KB
// each), are inflated with the ROM's tinfl into PSRAM and kept in a small
// LRU cache. One worker fetches them newest request first, so a pan or a
// zoom shows the new view before it finishes the old one. A second worker
// polls the targets every two seconds while a widget wants them.
#include "chart_source.h"

#include <ArduinoJson.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "../chart_source.h"
#include "cockpit_hal/ui.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "espos_sk_http.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "miniz.h"
#include "worker_stack.h"

// Public in LVGL main, but behind LV_USE_PRIVATE_API in the 9.x releases
// the registry resolves; the function itself has been there since 9.1.
extern "C" void lv_image_cache_drop(const void* src);

namespace jlp::chart {

namespace {

const char* TAG = "chart";
const char* kPlugin = "/plugins/signalk-espos-charts";

constexpr size_t kTileBytes = kTileSize * kTileSize * 2;
// 40 tiles of 128 KB: two screens of the 7B panel, about 5 MB of PSRAM.
constexpr int kCacheTiles = 40;
constexpr int kQueueLen = 24;
// A compressed tile is under 10 KB; anything near this is not a tile.
constexpr size_t kMaxTileBody = 96 * 1024;
constexpr uint32_t kRetryBusyMs = 5000;
constexpr uint32_t kRetryMissingMs = 60000;
constexpr uint32_t kTargetsEveryMs = 2000;
constexpr int kMaxTargets = 40;
// Targets older than this are no longer where the chart would draw them.
constexpr uint32_t kTargetsStaleMs = 10000;

uint32_t now_ms() { return (uint32_t)(esp_timer_get_time() / 1000); }

bool same(const TileId& a, const TileId& b) {
  return a.theme == b.theme && a.z == b.z && a.x == b.x && a.y == b.y &&
         strcmp(a.chart, b.chart) == 0;
}

const char* theme_name(Theme t) {
  switch (t) {
    case Theme::Night: return "night";
    case Theme::Dark: return "dark";
    default: return "day";
  }
}

struct Slot {
  TileId id{};
  uint16_t* px = nullptr;
  uint32_t used = 0;
  lv_image_dsc_t dsc{};
};

struct Failed {
  TileId id;
  uint32_t until;
};

// UI task state.
Slot g_cache[kCacheTiles];
uint32_t g_use = 0;
std::vector<TileId> g_pending;
TileId g_inflight{};
bool g_has_inflight = false;
std::vector<Failed> g_failed;
std::vector<Target> g_targets;
uint32_t g_targets_at = 0;
std::map<const void*, float> g_target_owners;
void (*g_listener)() = nullptr;
uint32_t g_retry_timer = 0;

// Shared with the workers.
QueueHandle_t g_queue = nullptr;
std::atomic<float> g_target_range{0.f};
// espOS serves two REST requests at a time; the chart takes at most one of
// them, so the layout fetch and the zone seeding are never starved.
std::mutex g_http;

esp_err_t http_get(const char* path, const espos_sk_http_opts_t* o,
                   espos_sk_http_resp_t* r) {
  std::lock_guard<std::mutex> lock(g_http);
  return espos_sk_http_get(path, o, r);
}

void notify() {
  if (g_listener) g_listener();
}

void erase_pending(const TileId& id) {
  g_pending.erase(std::remove_if(g_pending.begin(), g_pending.end(),
                                 [&](const TileId& p) { return same(p, id); }),
                  g_pending.end());
}

void store(const TileId& id, uint16_t* px) {
  erase_pending(id);
  Slot* slot = nullptr;
  for (Slot& s : g_cache) {
    if (s.px && same(s.id, id)) {
      slot = &s;
      break;
    }
  }
  if (!slot) {
    slot = &g_cache[0];
    for (Slot& s : g_cache) {
      if (!s.px) {
        slot = &s;
        break;
      }
      if (s.used < slot->used) slot = &s;
    }
  }
  if (slot->px) {
    lv_image_cache_drop(&slot->dsc);
    heap_caps_free(slot->px);
  }
  slot->id = id;
  slot->px = px;
  slot->used = ++g_use;
  slot->dsc = lv_image_dsc_t{};
  slot->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
  slot->dsc.header.cf = LV_COLOR_FORMAT_RGB565;
  slot->dsc.header.w = kTileSize;
  slot->dsc.header.h = kTileSize;
  slot->dsc.header.stride = kTileSize * 2;
  slot->dsc.data_size = kTileBytes;
  slot->dsc.data = reinterpret_cast<const uint8_t*>(px);
  notify();
}

void fail(const TileId& id, uint32_t retry_ms) {
  erase_pending(id);
  if (g_failed.size() >= 128) g_failed.erase(g_failed.begin());
  g_failed.push_back(Failed{id, now_ms() + retry_ms});
}

// Inflates a zlib stream into exactly one tile, or fails.
bool inflate_tile(tinfl_decompressor* d, const uint8_t* in, size_t len,
                  uint16_t* out) {
  tinfl_init(d);
  size_t in_len = len, out_len = kTileBytes;
  const tinfl_status st = tinfl_decompress(
      d, in, &in_len, reinterpret_cast<mz_uint8*>(out),
      reinterpret_cast<mz_uint8*>(out), &out_len,
      TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
  return st == TINFL_STATUS_DONE && out_len == kTileBytes;
}

void tile_task(void*) {
  // tinfl's state is about 11 KB, too much for a task stack.
  auto* d = static_cast<tinfl_decompressor*>(
      heap_caps_malloc(sizeof(tinfl_decompressor), MALLOC_CAP_SPIRAM));
  if (!d) {
    ESP_LOGE(TAG, "no memory for the inflater");
    vTaskDelete(nullptr);
    return;
  }
  for (;;) {
    TileId id;
    if (xQueueReceive(g_queue, &id, portMAX_DELAY) != pdTRUE) continue;
    cockpit_hal::ui::post([id] {
      g_inflight = id;
      g_has_inflight = true;
    });
    char path[160];
    snprintf(path, sizeof path, "%s/tiles/%s/%s/%u/%lu/%lu", kPlugin,
             id.chart, theme_name(id.theme), (unsigned)id.z,
             (unsigned long)id.x, (unsigned long)id.y);
    espos_sk_http_opts_t o = {};
    o.timeout_ms = 15000;
    o.max_body = kMaxTileBody;
    o.accept = "";
    espos_sk_http_resp_t r = {};
    const esp_err_t err = http_get(path, &o, &r);
    uint16_t* px = nullptr;
    uint32_t retry = kRetryBusyMs;
    if (err == ESP_OK && r.status == 200 && !r.truncated) {
      px = static_cast<uint16_t*>(heap_caps_malloc(kTileBytes, MALLOC_CAP_SPIRAM));
      if (px && !inflate_tile(d, reinterpret_cast<const uint8_t*>(r.body),
                              r.len, px)) {
        ESP_LOGW(TAG, "tile %s did not inflate", path);
        heap_caps_free(px);
        px = nullptr;
        retry = kRetryMissingMs;
      }
    } else if (err == ESP_OK && r.status >= 400 && r.status < 500 &&
               r.status != 429) {
      // 404 (outside the charts), 401 (no access): not worth asking again soon.
      retry = kRetryMissingMs;
      ESP_LOGD(TAG, "tile %s: HTTP %d", path, r.status);
    }
    espos_sk_http_resp_free(&r);
    cockpit_hal::ui::post([id, px, retry] {
      if (g_has_inflight && same(g_inflight, id)) g_has_inflight = false;
      if (px) store(id, px);
      else fail(id, retry);
    });
  }
}

void parse_targets(const char* body, size_t len, std::vector<Target>* out) {
  JsonDocument filter;
  JsonObject f = filter["targets"][0].to<JsonObject>();
  for (const char* k : {"latitude", "longitude", "cog", "sog", "heading",
                        "danger", "lost", "name"}) {
    f[k] = true;
  }
  JsonDocument doc;
  if (deserializeJson(doc, body, len, DeserializationOption::Filter(filter))) {
    return;
  }
  auto num = [](JsonVariantConst v) {
    return v.is<float>() ? v.as<float>() : NAN;
  };
  for (JsonObjectConst t : doc["targets"].as<JsonArrayConst>()) {
    if (!t["latitude"].is<float>() || !t["longitude"].is<float>()) continue;
    Target x{};
    x.latitude = t["latitude"];
    x.longitude = t["longitude"];
    x.cog = num(t["cog"]);
    x.sog = num(t["sog"]);
    x.heading = num(t["heading"]);
    const char* danger = t["danger"] | "none";
    x.danger = !strcmp(danger, "alarm")  ? Danger::Alarm
               : !strcmp(danger, "warn") ? Danger::Warn
                                         : Danger::None;
    x.lost = t["lost"] | false;
    snprintf(x.name, sizeof x.name, "%s", t["name"] | "");
    out->push_back(x);
    if ((int)out->size() >= kMaxTargets) break;
  }
}

void targets_task(void*) {
  bool had = false;
  for (;;) {
    const float range = g_target_range.load();
    if (range <= 0.f) {
      if (had) {
        cockpit_hal::ui::post([] {
          g_targets.clear();
          notify();
        });
        had = false;
      }
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    char path[128];
    snprintf(path, sizeof path, "%s/targets?range=%.0f&limit=%d", kPlugin,
             range, kMaxTargets);
    espos_sk_http_opts_t o = {};
    o.timeout_ms = 6000;
    o.max_body = 32 * 1024;
    espos_sk_http_resp_t r = {};
    if (http_get(path, &o, &r) == ESP_OK && r.status == 200 && !r.truncated) {
      auto list = std::make_shared<std::vector<Target>>();
      parse_targets(r.body, r.len, list.get());
      had = true;
      cockpit_hal::ui::post([list] {
        g_targets.swap(*list);
        g_targets_at = now_ms();
        notify();
      });
    }
    espos_sk_http_resp_free(&r);
    vTaskDelay(pdMS_TO_TICKS(kTargetsEveryMs));
  }
}

void update_range() {
  float range = 0.f;
  for (const auto& [owner, r] : g_target_owners) range = std::max(range, r);
  g_target_range.store(range);
}

}  // namespace

void start() {
  if (g_queue) return;
  g_queue = xQueueCreate(kQueueLen, sizeof(TileId));
  if (!g_queue) {
    ESP_LOGE(TAG, "no memory for the tile queue");
    return;
  }
  if (xTaskCreate(tile_task, "jlp_maptile", kWorkerStack, nullptr, 3, nullptr) != pdPASS) {
    ESP_LOGE(TAG, "failed to spawn the tile worker");
  }
  if (xTaskCreate(targets_task, "jlp_ais", kWorkerStack, nullptr, 3, nullptr) != pdPASS) {
    ESP_LOGE(TAG, "failed to spawn the AIS worker");
  }
}

const lv_image_dsc_t* tile(const TileId& id) {
  for (Slot& s : g_cache) {
    if (s.px && same(s.id, id)) {
      s.used = ++g_use;
      return &s.dsc;
    }
  }
  if (!g_queue) return nullptr;
  for (const TileId& p : g_pending) {
    if (same(p, id)) return nullptr;
  }
  const uint32_t now = now_ms();
  for (const Failed& f : g_failed) {
    if (same(f.id, id) && (int32_t)(f.until - now) > 0) return nullptr;
  }
  g_failed.erase(std::remove_if(g_failed.begin(), g_failed.end(),
                                [&](const Failed& f) { return same(f.id, id); }),
                 g_failed.end());
  // Newest first: what is on screen now matters more than what was. A full
  // queue holds views the user has moved on from, so it is dropped; what
  // is still on screen is asked for again on the next redraw.
  if (xQueueSendToFront(g_queue, &id, 0) != pdTRUE) {
    xQueueReset(g_queue);
    g_pending.clear();
    if (g_has_inflight) g_pending.push_back(g_inflight);
    if (xQueueSendToFront(g_queue, &id, 0) != pdTRUE) return nullptr;
  }
  g_pending.push_back(id);
  return nullptr;
}

const std::vector<Target>& targets() { return g_targets; }

void want_targets(const void* owner, float range_m) {
  if (range_m > 0.f) g_target_owners[owner] = range_m;
  else g_target_owners.erase(owner);
  update_range();
}

void set_change_listener(void (*fn)()) {
  g_listener = fn;
  // A tile that failed is asked for again once its wait is over, which
  // takes a redraw; the widgets redraw on their own only on new data. The
  // same timer drops stale targets, since the worker that would replace
  // them may be stuck behind a slow tile.
  if (!g_retry_timer) {
    g_retry_timer = cockpit_hal::ui::every(kRetryBusyMs, [] {
      const uint32_t now = now_ms();
      const size_t before = g_failed.size();
      g_failed.erase(
          std::remove_if(g_failed.begin(), g_failed.end(),
                         [&](const Failed& f) { return (int32_t)(f.until - now) <= 0; }),
          g_failed.end());
      bool changed = g_failed.size() != before;
      if (!g_targets.empty() && now - g_targets_at > kTargetsStaleMs) {
        g_targets.clear();
        changed = true;
      }
      if (changed) notify();
    });
  }
}

}  // namespace jlp::chart
