// SPDX-License-Identifier: Apache-2.0
//
// api_request() from sk_put.h: REST calls block (espos_sk_http.h), so they
// leave from their own task, one at a time, which keeps a mode change
// ahead of the engage that follows it. An urgent call (Standby) has a task
// of its own, so it never waits behind a call still on the wire, and a call
// made while one is out waits for it, so it cannot overtake Standby. One
// already waiting inside espOS for a slot is withdrawn there unsent.
#include <ArduinoJson.h>

#include <atomic>
#include <cstring>
#include <string>
#include <vector>

#include "cockpit_hal/ui.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "espos_sk_http.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sk_put.h"
#include "worker_stack.h"

static const char* TAG = "jlp.api";

namespace jlp {

namespace {

struct Step {
  bool post;
  std::string path;
  std::string json;
};

struct Request {
  std::vector<Step> steps;
  std::function<void(bool)> done;
  int64_t queued_us;
  uint32_t max_age_ms;
  uint32_t gen;  // g_cancel_gen when queued
  bool urgent;   // never cancelled: a later Standby repeats it, not undoes it
};

// A helm control sends a few requests per tap; more than this waiting
// means the server is not answering.
constexpr int kQueueLen = 8;
// Slot wait and wire each: a helm command that takes longer is better
// reported as failed than carried out late.
constexpr uint32_t kTimeoutMs = 3000;
constexpr const char* kDefault = "/autopilots/_default/";
constexpr const char* kDefaultId =
    "/signalk/v2/api/vessels/self/autopilots/_providers/_default";
QueueHandle_t g_queue = nullptr;
QueueHandle_t g_urgent = nullptr;
// An urgent request bumps it; a request queued before stops between steps.
std::atomic<uint32_t> g_cancel_gen{0};
// Urgent requests queued or on the wire; other requests wait for none.
std::atomic<int> g_urgent_out{0};
constexpr TickType_t kUrgentPoll = pdMS_TO_TICKS(10);

void finish(Request* rq, bool ok) {
  if (rq->done) {
    cockpit_hal::ui::post([done = std::move(rq->done), ok]() { done(ok); });
  }
  delete rq;
}

bool id_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
}

// The default pilot's id, so a default changed between two steps cannot
// split them across pilots. Empty when the server does not say: the steps
// then keep `_default`.
std::string default_pilot() {
  espos_sk_http_opts_t o = {};
  o.timeout_ms = kTimeoutMs;
  espos_sk_http_resp_t r = {};
  std::string id;
  if (espos_sk_http_get(kDefaultId, &o, &r) == ESP_OK && r.status == 200 &&
      r.body) {
    JsonDocument doc;
    if (deserializeJson(doc, r.body, r.len) == DeserializationError::Ok) {
      id = doc["id"] | "";
    }
  }
  espos_sk_http_resp_free(&r);
  for (char c : id) {
    if (!id_char(c)) return "";
  }
  return id;
}

// Asked by espOS once the slots are held: a Standby made since, or one
// still out, makes the step stale.
bool still_wanted(void* arg) {
  const auto* rq = static_cast<const Request*>(arg);
  return g_urgent_out.load() == 0 && rq->gen == g_cancel_gen.load();
}

enum class Sent { Ok, Failed, Withdrawn };

Sent send_step(Request& rq, const Step& st) {
  const char* method = st.post ? "POST" : "PUT";
  espos_sk_http_opts_t o = {};
  o.timeout_ms = kTimeoutMs;
  o.urgent = rq.urgent;
  if (!rq.urgent) {
    o.still_wanted = still_wanted;
    o.still_wanted_arg = &rq;
  }
  espos_sk_http_resp_t r = {};
  const char* body = st.json.empty() ? nullptr : st.json.c_str();
  const esp_err_t err = st.post
                            ? espos_sk_http_post(st.path.c_str(), body, &o, &r)
                            : espos_sk_http_put(st.path.c_str(), body, &o, &r);
  if (err == ESP_ERR_NOT_FINISHED) {
    espos_sk_http_resp_free(&r);
    return Sent::Withdrawn;
  }
  const bool ok = err == ESP_OK && r.status >= 200 && r.status < 300;
  if (ok) {
    ESP_LOGI(TAG, "%s %s: %d", method, st.path.c_str(), r.status);
  } else {
    ESP_LOGW(TAG, "%s %s failed: %s %d", method, st.path.c_str(),
             esp_err_to_name(err), r.status);
  }
  espos_sk_http_resp_free(&r);
  return ok ? Sent::Ok : Sent::Failed;
}

void pin_default(std::vector<Step>& steps) {
  bool any = false;
  for (const Step& st : steps) any |= st.path.find(kDefault) != std::string::npos;
  if (!any) return;
  const std::string id = default_pilot();
  if (id.empty()) return;
  const std::string with = "/autopilots/" + id + "/";
  for (Step& st : steps) {
    const size_t at = st.path.find(kDefault);
    if (at != std::string::npos) st.path.replace(at, strlen(kDefault), with);
  }
}

void api_task(void* arg) {
  auto q = static_cast<QueueHandle_t>(arg);
  for (;;) {
    Request* rq = nullptr;
    if (xQueueReceive(q, &rq, portMAX_DELAY) != pdTRUE || !rq) continue;
    if (!rq->urgent) {
      while (g_urgent_out.load() > 0) vTaskDelay(kUrgentPoll);
    }
    const int64_t waited_ms = (esp_timer_get_time() - rq->queued_us) / 1000;
    if (rq->max_age_ms != 0 && waited_ms > rq->max_age_ms) {
      ESP_LOGW(TAG, "%s dropped after %lld ms", rq->steps[0].path.c_str(),
               (long long)waited_ms);
      const bool urgent = rq->urgent;
      finish(rq, false);
      if (urgent) g_urgent_out.fetch_sub(1);
      continue;
    }
    if (rq->steps.size() > 1) pin_default(rq->steps);
    bool ok = true;
    bool cancelled = false;
    for (const Step& st : rq->steps) {
      if (!rq->urgent && rq->gen != g_cancel_gen.load()) {
        cancelled = true;
        break;
      }
      const Sent sent = send_step(*rq, st);
      if (sent == Sent::Withdrawn) {
        cancelled = true;
        break;
      }
      if (sent == Sent::Failed) {
        ok = false;
        break;
      }
    }
    if (cancelled) {
      ESP_LOGI(TAG, "%s cancelled", rq->steps[0].path.c_str());
      if (rq->urgent) g_urgent_out.fetch_sub(1);  // never so today
      delete rq;
      continue;
    }
    const bool urgent = rq->urgent;
    finish(rq, ok);
    if (urgent) g_urgent_out.fetch_sub(1);
  }
}

bool start_worker(QueueHandle_t* slot, int len, const char* name) {
  if (*slot) return true;
  QueueHandle_t q = xQueueCreate(len, sizeof(Request*));
  if (!q) return false;
  if (xTaskCreate(api_task, name, kWorkerStack, q, 4, nullptr) != pdPASS) {
    vQueueDelete(q);
    return false;
  }
  *slot = q;
  return true;
}

}  // namespace

// Called on the UI task only, so the lazy starts need no lock.
void api_request(std::vector<ApiStep> steps, std::function<void(bool ok)> done,
                 ApiOpts opts) {
  auto* rq = new Request{{}, std::move(done), esp_timer_get_time(),
                         opts.max_age_ms, 0, opts.urgent};
  for (ApiStep& s : steps) {
    const bool post = s.method && strcmp(s.method, "POST") == 0;
    if (!post && !(s.method && strcmp(s.method, "PUT") == 0)) {
      ESP_LOGE(TAG, "unsupported method %s for %s",
               s.method ? s.method : "(null)", s.path.c_str());
      finish(rq, false);
      return;
    }
    rq->steps.push_back(Step{post, std::move(s.path), std::move(s.json)});
  }
  if (rq->steps.empty()) {
    finish(rq, false);
    return;
  }
  // Standby cancels what waits before its own worker may fail to start: a
  // failed Standby must not leave a queued engage to go out after it.
  if (opts.urgent) {
    g_cancel_gen.fetch_add(1);
    if (g_queue) {
      Request* old = nullptr;
      while (xQueueReceive(g_queue, &old, 0) == pdTRUE) delete old;
    }
  }
  QueueHandle_t* slot = opts.urgent ? &g_urgent : &g_queue;
  if (!start_worker(slot, opts.urgent ? 2 : kQueueLen,
                    opts.urgent ? "jlp_api_now" : "jlp_api")) {
    ESP_LOGE(TAG, "no worker for %s", rq->steps[0].path.c_str());
    finish(rq, false);
    return;
  }
  if (opts.urgent) {
    // Standby taps queued behind a slow one say the same; the newest stays.
    Request* older = nullptr;
    if (uxQueueSpacesAvailable(*slot) == 0 &&
        xQueueReceive(*slot, &older, 0) == pdTRUE) {
      delete older;
      g_urgent_out.fetch_sub(1);
    }
    g_urgent_out.fetch_add(1);
  }
  rq->gen = g_cancel_gen.load();
  if (xQueueSend(*slot, &rq, 0) != pdTRUE) {
    ESP_LOGW(TAG, "queue full, dropped %s", rq->steps[0].path.c_str());
    if (opts.urgent) g_urgent_out.fetch_sub(1);
    finish(rq, false);
  }
}

}  // namespace jlp
