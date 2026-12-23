#include "zone_fetch.h"

#include <ArduinoJson.h>
#include <algorithm>
#include <cfloat>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <memory>

#include "cockpit_hal/ui.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "espos_sk_http.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "../subject_registry.h"
#include "../zone_registry.h"

static const char* TAG = "jlp.zonefetch";

namespace jlp {

namespace {

struct FetchArgs {
  std::vector<std::string> paths;
};

// A parsed meta blob waiting to be applied on the UI task. The
// JsonDocument keeps the deserialized tree alive across the task → UI
// hand-off; apply_meta reads it on the UI side.
struct MetaResult {
  std::string path;
  int64_t requested_us = 0;  // esp_timer time the GET started
  JsonDocument doc;
};

// A parsed value seed waiting to be applied on the UI task. The value is
// extracted into a plain variant (number-or-bool) on the fetch side so the
// UI side doesn't have to keep the source document around. String paths
// are seeded from description() at build time, so they're never carried
// here.
struct ValueResult {
  std::string path;
  int64_t requested_us = 0;  // esp_timer time the GET started
  bool is_float = false;
  // As the stream reads it (strtod), so an Int path truncates the same
  // value from either source.
  double d = 0.0;
  int i = 0;
};

// Fetch + parse one path's meta. Appends a MetaResult to `out` if the
// blob carries zones or a description. Does NOT touch the UI task — the
// whole batch is drained in a single post by the caller.
void fetch_meta(const std::string& path, std::vector<MetaResult>* out) {
  const int64_t requested_us = esp_timer_get_time();
  char* json = nullptr;
  esp_err_t err = espos_sk_get_meta(path.c_str(), &json);
  if (err != ESP_OK) {
    // NOT_FOUND is routine: paths the server exposes without meta (seen on
    // navigation.anchor.* while the anchor is up). A refusal means the
    // token is missing or stale, which silently strips zones from quiet
    // paths — worth a line even though espOS re-verifies the token itself.
    if (err == ESP_ERR_NOT_ALLOWED) {
      ESP_LOGW(TAG, "%s: meta refused — SK token missing or rejected", path.c_str());
    } else {
      ESP_LOGD(TAG, "%s: no meta (%s)", path.c_str(), esp_err_to_name(err));
    }
    return;
  }
  MetaResult r;
  DeserializationError de = deserializeJson(r.doc, json);
  free(json);
  if (de) return;
  // Only keep it if it says something the panel uses: zones, a
  // description, or how stale the path may get. Saves map churn on paths
  // with no useful metadata.
  JsonObjectConst obj = r.doc.as<JsonObjectConst>();
  if (obj["zones"].isNull() && obj["description"].isNull() &&
      obj["updateContract"].isNull() && obj["timeout"].isNull()) {
    return;
  }
  r.path = path;
  r.requested_us = requested_us;
  out->push_back(std::move(r));
}

// Fetch the path's current value and stage it for seeding. Without this,
// paths whose value rarely changes (solar current at idle, steady SOC,
// idle switch state) sit at the subject's initial 0 forever because SK
// only sends deltas on change — the firmware never sees a value after
// subscribing, even though the REST node has the current reading ready to
// go. Like fetch_meta, this stays off the UI task; the value is extracted
// here and the result applied in the batch drain.
// `key` is the registry's: the path itself, or a field key, whose value is
// one member of the object at its path.
void fetch_value(const std::string& key, std::vector<ValueResult>* out) {
  const int64_t requested_us = esp_timer_get_time();
  std::string path = key, field;
  const bool member = split_field_key(key, &path, &field);
  char* json = nullptr;
  if (espos_sk_get_value(path.c_str(), &json) != ESP_OK) return;

  // espos_sk_get_value hands back the node's "value" member alone — a bare
  // number, bool, string or object.
  JsonDocument doc;
  DeserializationError de = deserializeJson(doc, json);
  free(json);
  if (de) return;
  JsonVariantConst v = doc.as<JsonVariantConst>();
  if (member) v = v[field];
  if (v.isNull()) return;

  ValueResult r;
  r.path = key;
  r.requested_us = requested_us;
  // Check bool and int before float: ArduinoJson reports is<float>() true
  // for integers too, so testing float first would route an integer
  // reading through as<float>() and lose precision on large values.
  if (v.is<bool>()) {
    r.i = v.as<bool>() ? 1 : 0;
  } else if (v.is<int>()) {
    r.i = v.as<int>();
  } else if (v.is<float>() || v.is<double>()) {
    // 1e999 parses to +Inf; a non-finite seed would reach every observer.
    const double d = v.as<double>();
    if (!std::isfinite(d)) return;
    r.is_float = true;
    r.d = d;
  } else {
    // String / object values aren't seeded — string subjects read
    // description() at build time and the str_buf is owned by the stream
    // listener (writing it here would race).
    return;
  }
  out->push_back(std::move(r));
}

void fetch_task(void* arg) {
  auto* a = static_cast<FetchArgs*>(arg);

  // Accumulate every parsed result on the fetch task, then apply the
  // whole batch in ONE UI callback. The old form marshaled one
  // cockpit_hal::ui::after(0) per fetch — two per path — so a 31-widget
  // layout flooded the UI task with 62 callbacks, each firing
  // lv_subject_notify. Under the concurrent layout apply + littlefs
  // reformat, that storm pushed the UI task past the 15 s liveness
  // threshold and rebooted the panel.
  auto metas = std::make_shared<std::vector<MetaResult>>();
  auto values = std::make_shared<std::vector<ValueResult>>();

  for (const auto& path : a->paths) {
    // A field subject's meta belongs to its object path, not the member.
    std::string obj, field;
    if (!split_field_key(path, &obj, &field)) fetch_meta(path, metas.get());
    fetch_value(path, values.get());
  }
  ESP_LOGI(TAG, "fetched meta + value for %u paths (%u meta, %u val)",
           (unsigned)a->paths.size(), (unsigned)metas->size(),
           (unsigned)values->size());

  // Single hop onto the UI task to apply the whole batch.
  cockpit_hal::ui::post([metas, values]() {
    for (auto& m : *metas) {
      // Zones the stream sent after this GET started, or a later GET's that
      // were applied, are newer; an older answer, an empty array above all,
      // must not replace them. Its description still applies.
      if (m.doc["zones"].is<JsonArrayConst>() &&
          !registry().accept_zones(m.path, m.requested_us)) {
        m.doc.remove("zones");
      }
      // The same for how stale the path may get: a newer contract from the
      // stream must not fall back to the older one.
      if (!m.doc["updateContract"].isNull() &&
          !registry().accept_policy(m.path, 0, m.requested_us)) {
        m.doc.remove("updateContract");
      }
      if (!m.doc["timeout"].isNull() &&
          !registry().accept_policy(m.path, 1, m.requested_us)) {
        m.doc.remove("timeout");
      }
      zones().apply_meta(m.path, m.doc.as<JsonObjectConst>());
    }
    for (auto& vr : *values) {
      auto kind = registry().kind_of(vr.path);
      if (!kind) continue;  // path not bound by any widget
      // A stream delta received after this GET started may be newer than
      // its answer, and Signal K only sends on change; keep it. One from
      // before the GET is older than the server's current value. Likewise
      // an overlapping fetch whose GET started later and already applied.
      // Beyond float's range is no reading for a Float path, as strtof in
      // the stream; it must not count as the applied seed either, or an
      // older valid answer would be refused. Checked before the cast, which
      // is undefined out of range. NaN fails the test too.
      if (*kind == SubjectKind::Float && vr.is_float &&
          !(std::fabs(vr.d) <= FLT_MAX)) {
        continue;
      }
      if (!registry().accept_seed(vr.path, vr.requested_us)) continue;
      lv_subject_t* sub = registry().lookup(vr.path);
      if (!sub) continue;
      switch (*kind) {
        case SubjectKind::Float:
          if (vr.is_float) {
            lv_subject_set_float(sub, static_cast<float>(vr.d));
          } else {
            lv_subject_set_float(sub, (float)vr.i);
          }
          break;
        case SubjectKind::Bool:
          // On only for true or 1, as the stream reads a Bool path.
          lv_subject_set_int(sub, (vr.is_float ? vr.d == 1.0 : vr.i == 1) ? 1 : 0);
          break;
        case SubjectKind::Int:
          // Coerce a float reading (SK may report an int path's value
          // as 5.0) so the seed isn't silently dropped — mirrors the
          // int→float coercion the Float case does.
          // Clamp first: casting a value beyond int's range is undefined.
          // In double and cut toward zero, as the stream does.
          if (vr.is_float) {
            lv_subject_set_int(
                sub, (int)std::clamp(vr.d, (double)INT_MIN, (double)INT_MAX));
          } else {
            lv_subject_set_int(sub, vr.i);
          }
          break;
        case SubjectKind::String:
          break;  // seeded from description() at build time
      }
    }
  });

  delete a;
  vTaskDelete(NULL);
}

}  // namespace

void zone_fetch_for_paths(const std::vector<std::string>& paths) {
  if (paths.empty()) return;
  auto* a = new FetchArgs{paths};
  if (xTaskCreate(fetch_task, "jlp_zonefetch", 8192, a, 4, NULL) != pdPASS) {
    ESP_LOGE(TAG, "failed to spawn zone fetch task");
    delete a;
  }
}

}  // namespace jlp
