// SPDX-License-Identifier: Apache-2.0
//
// api_request() from sk_put.h: REST calls block (espos_sk_http.h), so they
// leave from their own task, one at a time, which keeps a mode change
// ahead of the engage that follows it. An urgent call (Standby) has a task
// of its own, so it never waits behind a call still on the wire.
#include <cstring>
#include <string>

#include "cockpit_hal/ui.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "espos_sk_http.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sk_put.h"

static const char* TAG = "jlp.api";

namespace jlp {

namespace {

struct Request {
  bool post;
  std::string path;
  std::string json;
  std::function<void(bool)> done;
  int64_t queued_us;
  uint32_t max_age_ms;
};

// A helm control sends a few requests per tap; more than this waiting
// means the server is not answering.
constexpr int kQueueLen = 8;
// Slot wait and wire each: a helm command that takes longer is better
// reported as failed than carried out late.
constexpr uint32_t kTimeoutMs = 3000;
QueueHandle_t g_queue = nullptr;
QueueHandle_t g_urgent = nullptr;

void finish(Request* rq, bool ok) {
  if (rq->done) {
    cockpit_hal::ui::post([done = std::move(rq->done), ok]() { done(ok); });
  }
  delete rq;
}

void api_task(void* arg) {
  auto q = static_cast<QueueHandle_t>(arg);
  for (;;) {
    Request* rq = nullptr;
    if (xQueueReceive(q, &rq, portMAX_DELAY) != pdTRUE || !rq) continue;
    const char* method = rq->post ? "POST" : "PUT";
    const int64_t waited_ms = (esp_timer_get_time() - rq->queued_us) / 1000;
    if (rq->max_age_ms != 0 && waited_ms > rq->max_age_ms) {
      ESP_LOGW(TAG, "%s %s dropped after %lld ms", method, rq->path.c_str(),
               (long long)waited_ms);
      finish(rq, false);
      continue;
    }
    espos_sk_http_opts_t o = {};
    o.timeout_ms = kTimeoutMs;
    espos_sk_http_resp_t r = {};
    const char* body = rq->json.empty() ? nullptr : rq->json.c_str();
    const esp_err_t err =
        rq->post ? espos_sk_http_post(rq->path.c_str(), body, &o, &r)
                 : espos_sk_http_put(rq->path.c_str(), body, &o, &r);
    const bool ok = err == ESP_OK && r.status >= 200 && r.status < 300;
    if (ok) {
      ESP_LOGI(TAG, "%s %s: %d", method, rq->path.c_str(), r.status);
    } else {
      ESP_LOGW(TAG, "%s %s failed: %s %d", method, rq->path.c_str(),
               esp_err_to_name(err), r.status);
    }
    espos_sk_http_resp_free(&r);
    finish(rq, ok);
  }
}

// Called on the UI task only, so the lazy start needs no lock.
bool start_worker(QueueHandle_t* slot, int len, const char* name) {
  if (*slot) return true;
  QueueHandle_t q = xQueueCreate(len, sizeof(Request*));
  if (!q) return false;
  if (xTaskCreate(api_task, name, 6144, q, 4, nullptr) != pdPASS) {
    vQueueDelete(q);
    return false;
  }
  *slot = q;
  return true;
}

}  // namespace

void api_request(const char* method, const std::string& path,
                 const std::string& json, std::function<void(bool ok)> done,
                 ApiOpts opts) {
  const bool post = strcmp(method, "POST") == 0;
  if (!post && strcmp(method, "PUT") != 0) {
    ESP_LOGE(TAG, "unsupported method %s for %s", method, path.c_str());
    if (done) cockpit_hal::ui::post([done]() { done(false); });
    return;
  }
  auto* rq = new Request{post, path, json, std::move(done),
                         esp_timer_get_time(), opts.max_age_ms};
  QueueHandle_t* slot = opts.urgent ? &g_urgent : &g_queue;
  if (!start_worker(slot, opts.urgent ? 2 : kQueueLen,
                    opts.urgent ? "jlp_api_now" : "jlp_api")) {
    ESP_LOGE(TAG, "no worker for %s %s", method, path.c_str());
    finish(rq, false);
    return;
  }
  if (opts.urgent && g_queue) {
    Request* old = nullptr;
    while (xQueueReceive(g_queue, &old, 0) == pdTRUE) delete old;
  }
  if (xQueueSend(*slot, &rq, 0) != pdTRUE) {
    ESP_LOGW(TAG, "queue full, dropped %s %s", method, path.c_str());
    finish(rq, false);
  }
}

}  // namespace jlp
