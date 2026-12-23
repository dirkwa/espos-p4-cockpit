// SPDX-License-Identifier: Apache-2.0
#include "screen_path.h"

#include <ArduinoJson.h>

#include <algorithm>
#include <cctype>
#include <mutex>
#include <string>
#include <vector>

#include "cockpit_hal/ui.h"
#include "esp_log.h"
#include "espos_net.h"
#include "espos_sk.h"
#include "espos_sk_delta.h"

#include "../layout/layout_manager.h"

static const char* TAG = "jlp.screen";

namespace jlp {

namespace {

std::string s_screen_path;   // displays.<id>.screen
std::string s_screens_path;  // displays.<id>.screens

// The ids of the layout shown, for the PUT handler on the stream task to
// check a request against without touching LVGL, and the paths, which the
// UI task reads to publish. Guarded by s_mu.
std::mutex s_mu;
std::vector<std::string> s_ids;

// A Signal K path segment: what a hostname may hold (letters, digits and
// hyphens) passes, anything else would split or break the path.
std::string path_segment(const char* host) {
  std::string out;
  for (const char* c = host; c && *c; ++c) {
    const unsigned char u = (unsigned char)*c;
    out += (std::isalnum(u) || u == '-' || u == '_') ? (char)u : '_';
  }
  return out.empty() ? "cockpit" : out;
}

// Whether a request names a screen of the layout shown, or "next" or
// "prev", which turn the page from the one shown, as a swipe does, for a
// button or a rule that only pages.
bool acceptable(const std::string& want) {
  std::lock_guard<std::mutex> lock(s_mu);
  if (std::find(s_ids.begin(), s_ids.end(), want) != s_ids.end()) return true;
  return !s_ids.empty() && (want == "next" || want == "prev");
}

// UI task: where a request goes from the page shown now, so two quick
// "next" turn two pages. A screen named "next" or "prev" is taken first.
// An index, not an id, so a screen with an empty id is reached too.
int target(const std::string& want, const std::vector<std::string>& ids,
           const std::string& active) {
  const auto hit = std::find(ids.begin(), ids.end(), want);
  if (hit != ids.end()) return (int)(hit - ids.begin());
  const int n = (int)ids.size();
  if (n == 0 || (want != "next" && want != "prev")) return -1;
  const auto at = std::find(ids.begin(), ids.end(), active);
  const int i = at == ids.end() ? 0 : (int)(at - ids.begin());
  return (i + (want == "next" ? 1 : n - 1)) % n;
}

std::string ids_json(const std::vector<std::string>& ids) {
  JsonDocument doc;
  JsonArray arr = doc.to<JsonArray>();
  for (const std::string& id : ids) arr.add(id);
  std::string json;
  serializeJson(doc, json);
  return json;
}

// Stream task: checks the request against the ids of the layout shown and
// hands the switch to the UI task, whose page change publishes the new
// value back. The answer waits for the switch: a layout swapped in
// between may no longer have the screen.
esp_err_t on_put(const char*, const char* value_json, void*) {
  JsonDocument doc;
  if (deserializeJson(doc, value_json) != DeserializationError::Ok ||
      !doc.is<const char*>()) {
    return ESP_ERR_INVALID_ARG;
  }
  std::string want = doc.as<const char*>();
  if (!acceptable(want)) return ESP_ERR_INVALID_ARG;
  const espos_sk_put_token_t token = espos_sk_put_defer();
  cockpit_hal::ui::post([want = std::move(want), token] {
    const std::vector<std::string> ids = layout_manager().screen_ids();
    const int i = target(want, ids, layout_manager().active_screen());
    const bool shown = i >= 0 && layout_manager().select_screen(ids[i]);
    if (!shown) {
      // The layout changed in between; the panel stays where it was.
      ESP_LOGW(TAG, "screen %s gone before it could be shown", want.c_str());
    }
    if (token != 0) {
      espos_sk_put_complete(token, shown ? 200 : 400,
                            shown ? nullptr : "no such screen any more");
    }
  });
  // Without a token (no room for PENDING) the switch is still on its way
  // and answers as before: accepted.
  return token != 0 ? ESPOS_SK_PUT_PENDING : ESP_OK;
}

}  // namespace

bool screen_list_fits(const std::vector<std::string>& ids) {
  return ids_json(ids).size() < ESPOS_SK_VALUE_MAX;
}

void screen_path_start() {
  espos_net_status_t st{};
  const char* host = espos_net_get_status(&st) == ESP_OK ? st.hostname : "";
  const std::string base = "displays." + path_segment(host);
  {
    // The UI task may already publish: a page shown before the stream.
    std::lock_guard<std::mutex> lock(s_mu);
    s_screen_path = base + ".screen";
    s_screens_path = base + ".screens";
  }
  // Event paths: they change only with the page, so signalk-server's
  // staleness check must not take a quiet helm for a dead one.
  espos_sk_declare_meta(s_screen_path.c_str(),
                        "{\"description\":\"Screen shown on this panel; PUT a "
                        "screen id, next or prev to show it\","
                        "\"updateContract\":\"event\"}",
                        0);
  espos_sk_declare_meta(s_screens_path.c_str(),
                        "{\"description\":\"Screen ids of this panel's layout, "
                        "in tab order\",\"updateContract\":\"event\"}",
                        0);
  const esp_err_t err =
      espos_sk_put_handler_register(s_screen_path.c_str(), on_put, nullptr);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "PUT %s not registered: %s", s_screen_path.c_str(),
             esp_err_to_name(err));
  }
}

void screen_path_publish() {
  const std::string active = layout_manager().active_screen();
  const std::vector<std::string> ids = layout_manager().screen_ids();
  std::string screen_path, screens_path;
  {
    std::lock_guard<std::mutex> lock(s_mu);
    s_ids = ids;
    screen_path = s_screen_path;
    screens_path = s_screens_path;
  }
  if (screen_path.empty()) return;
  std::string json = ids_json(ids);
  if (json.size() >= ESPOS_SK_VALUE_MAX) {
    ESP_LOGE(TAG, "%u screen ids take %u bytes, over one value: %s is null",
             (unsigned)ids.size(), (unsigned)json.size(), screens_path.c_str());
    json = "null";
  }
  JsonDocument one;
  one.set(active);
  std::string quoted;
  serializeJson(one, quoted);
  // Only an id from a list too long to publish can be this long.
  if (quoted.size() >= ESPOS_SK_VALUE_MAX) {
    ESP_LOGE(TAG, "screen id takes %u bytes, over one value: %s is null",
             (unsigned)quoted.size(), screen_path.c_str());
    quoted = "null";
  }
  // Live only: a page turned while offline is old news by the reconnect,
  // which publishes the page shown then.
  const espos_sk_pub_opts_t live = {0, ESPOS_SK_PUB_LIVE};
  espos_sk_publish_json_opts(nullptr, screens_path.c_str(), json.c_str(), &live);
  espos_sk_publish_json_opts(nullptr, screen_path.c_str(), quoted.c_str(), &live);
}

}  // namespace jlp
