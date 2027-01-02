#include "http_api.h"

#include <ArduinoJson.h>
#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "espos_httpd.h"
#include "espos_cfg_keys.h"
#include "espos_config.h"
#include "espos_sk.h"
#include "espos_wifi.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_jpeg_enc.h"
#include "esp_timer.h"
#include "lvgl.h"
#include <sys/socket.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "cockpit_hal/ui.h"

#include "espos_voice/wyoming_satellite.h"

#include "../icons.h"
#include "../layout/crash_guard.h"
#include "../layout/layout_manager.h"
#include "../widgets/widget_catalog.h"
#include "../theme.h"
#include "../layout/store.h"
#include "../audio/chime.h"
#include "../audio/voice_control.h"
#include "stream_client.h"

static const char* TAG = "jlp.http";

namespace jlp {

namespace {
espos_voice::WyomingSatellite* g_wyoming = nullptr;
}  // namespace

void http_api_set_wyoming(espos_voice::WyomingSatellite* sat) {
  g_wyoming = sat;
}

namespace {

constexpr size_t kMaxBodyBytes = 64 * 1024;

// Seconds a whole request body may take before the handler gives up with
// 408. The worker serves these requests one at a time and the LRU purge
// skips a detached socket, so a client that sends a Content-Length and then
// stops, or trickles a byte every few seconds, blocks the whole layout API,
// the designer's mirror included. The deadline covers the whole body; a
// single receive can still wait the espOS httpd's receive timeout (5 s) past
// it. A 64 KB layout on the LAN arrives in well under a second, and the worst
// case stays below the designer's 30 s proxy timeout.
constexpr int kRecvWaitS = 10;

// What a handler waits on while its lambda runs on the UI task. Shared with
// the lambda: a handler that times out returns, but the lambda is still
// queued and gives the semaphore later, so it must outlive both sides.
// `state` settles which side was last when the handler gave up.
struct UiHop {
  // kRunning: the lambda has claimed the work, so the handler must not
  // report it as not done.
  enum : int { kPending = 0, kDone = 1, kAbandoned = 2, kRunning = 3 };
  SemaphoreHandle_t sem = xSemaphoreCreateBinary();
  std::atomic<int> state{kPending};
  UiHop() = default;
  UiHop(const UiHop&) = delete;
  UiHop& operator=(const UiHop&) = delete;
  ~UiHop() {
    if (sem) vSemaphoreDelete(sem);
  }
};

// Reads exactly content_len bytes of the request body into *body. On failure
// it has already answered the request and returns false.
bool recv_body(httpd_req_t* req, std::string* body) {
  body->resize(req->content_len);
  int total = 0;
  const int64_t deadline = esp_timer_get_time() + int64_t{kRecvWaitS} * 1000000;
  while (total < req->content_len) {
    if (esp_timer_get_time() > deadline) {
      httpd_resp_set_status(req, "408 Request Timeout");
      httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"body not received\"}");
      return false;
    }
    int n = httpd_req_recv(req, &(*body)[total], req->content_len - total);
    if (n == HTTPD_SOCK_ERR_TIMEOUT) {
      httpd_resp_set_status(req, "408 Request Timeout");
      httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"body not received\"}");
      return false;
    }
    if (n <= 0) {
      httpd_resp_set_status(req, "500 Internal Server Error");
      httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"recv failed\"}");
      return false;
    }
    total += n;
  }
  return true;
}

// Discards a body the handler will not read, so its error answer reaches the
// client before the connection closes: closing over unread data sends a RST,
// and the client loses the answer with it. Bounded like espOS's own
// espos_httpd_read_body, in bytes and in time: every receive may succeed
// while a client sends a byte a few seconds apart, and this holds the only
// worker. Past either limit the RST is acceptable. Sets Connection: close,
// since the handler then returns ESP_FAIL.
void drain_body(httpd_req_t* req) {
  char sink[256];
  size_t done = 0;
  const size_t total = req->content_len;
  const int64_t deadline = esp_timer_get_time() + int64_t{kRecvWaitS} * 1000000;
  while (done < total && done < 4 * kMaxBodyBytes &&
         esp_timer_get_time() < deadline) {
    const size_t want = std::min(sizeof(sink), total - done);
    const int n = httpd_req_recv(req, sink, want);
    if (n <= 0) break;
    done += (size_t)n;
  }
  httpd_resp_set_hdr(req, "Connection", "close");
}

// A cross-site form post cannot set this content type without a preflight,
// which is what espOS's state-changing endpoints rely on (espos_httpd.h).
bool require_json_or_close(httpd_req_t* req) {
  if (espos_httpd_require_json(req)) return true;
  drain_body(req);
  return false;
}

esp_err_t layout_post(httpd_req_t* req) {
  if (req->content_len == 0) {
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"empty body\"}");
    return ESP_OK;
  }
  if ((size_t)req->content_len > kMaxBodyBytes) {
    drain_body(req);
    httpd_resp_set_status(req, "413 Payload Too Large");
    httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"body too large\"}");
    return ESP_FAIL;
  }
  if (!require_json_or_close(req)) return ESP_FAIL;

  std::string body;
  if (!recv_body(req, &body)) return ESP_FAIL;

  // Hop onto the UI task to do the swap, then wait for the
  // result. The handler is design-time only — brief blocking is fine.
  auto result = std::make_shared<ApplyResult>();
  auto hop = std::make_shared<UiHop>();
  if (!hop->sem) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"semaphore\"}");
    return ESP_FAIL;
  }

  // A 504 must mean "not applied" (invariant 1: a failed push leaves the
  // previous layout rendering). The lambda claims the work first; if the
  // handler has already given up, it skips the apply.
  cockpit_hal::ui::post([body = std::move(body), result, hop]() mutable {
    int expected = UiHop::kPending;
    if (hop->state.compare_exchange_strong(expected, UiHop::kRunning)) {
      *result = layout_manager().apply(body, ApplySource::PostLayout);
    }
    xSemaphoreGive(hop->sem);
  });

  // The apply waits only; the body has already been read (recv_body).
  // 20 s for the apply to start: a build takes hundreds of ms for a
  // 20-widget layout, but the UI task may be backed up draining incoming
  // SK WS deltas after a server reconnect. If it has started by then, 8 s
  // more for it to finish.
  if (xSemaphoreTake(hop->sem, pdMS_TO_TICKS(20000)) != pdTRUE) {
    int expected = UiHop::kPending;
    if (hop->state.compare_exchange_strong(expected, UiHop::kAbandoned)) {
      httpd_resp_set_status(req, "504 Gateway Timeout");
      httpd_resp_sendstr(
          req, "{\"ok\":false,\"err\":\"apply timed out; not applied\"}");
      return ESP_OK;
    }
    if (xSemaphoreTake(hop->sem, pdMS_TO_TICKS(8000)) != pdTRUE) {
      // Started but not finished: it will still swap in, so say so.
      httpd_resp_set_status(req, "504 Gateway Timeout");
      httpd_resp_sendstr(
          req, "{\"ok\":false,\"err\":\"apply still running; check /hello\"}");
      return ESP_OK;
    }
  }

  httpd_resp_set_type(req, "application/json");
  // Build responses via ArduinoJson so user-controlled strings
  // (layout name, error / warning messages) get escaped instead of
  // being snprintf'd directly into the JSON — otherwise a layout
  // named `my"layout` breaks the response shape.
  JsonDocument resp;
  if (!result->ok) {
    httpd_resp_set_status(req, "400 Bad Request");
    resp["ok"] = false;
    resp["err"] = result->err;
  } else {
    resp["ok"] = true;
    resp["name"] = result->name;
    resp["screens"] = result->screens;
    resp["widgets"] = result->widgets;
    if (!result->warning.empty()) resp["warning"] = result->warning;
  }
  std::string out;
  serializeJson(resp, out);
  httpd_resp_sendstr(req, out.c_str());
  return ESP_OK;
}

esp_err_t healthz_get(httpd_req_t* req) {
  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req, "{\"ok\":true}");
  return ESP_OK;
}

// GET /beep — fire a test chime so audibility can be checked over HTTP
// without waiting for a real alarm. Reports whether the audio sink is
// actually up so a silent result is diagnosable (init failure vs.
// speaker/volume). play_pcm is non-blocking, so this returns at once.
esp_err_t beep_get(httpd_req_t* req) {
  bool ready = chime().audio_ready();
  if (ready) chime().test();
  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req, ready ? "{\"ok\":true,\"audio\":\"ready\"}"
                                : "{\"ok\":false,\"audio\":\"not-ready\"}");
  return ESP_OK;
}

// GET /mic_probe — dump the last ~2 s of captured mic PCM (exactly what the
// wake loop streams to the detector) as a 16 kHz mono WAV. A diagnostic for
// "wake never fires": lets the audio the detector sees be inspected off-panel.
esp_err_t mic_probe_get(httpd_req_t* req) {
  if (!g_wyoming || !g_wyoming->wake_enabled()) {
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_sendstr(req, "wake not enabled");
    return ESP_OK;
  }
  // Privacy: never hand out mic audio while the mic is muted. The mute also
  // purges the retained ring (voice().set_mic_muted -> wake_pcm_clear), so an
  // unmute doesn't leak pre-mute audio either.
  if (voice().mic_muted()) {
    httpd_resp_set_status(req, "403 Forbidden");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, "mic muted");
    return ESP_OK;
  }
  const size_t max_samples = 32000;  // 2 s @ 16 kHz
  auto* pcm = static_cast<int16_t*>(malloc(max_samples * sizeof(int16_t)));
  if (!pcm) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    httpd_resp_sendstr(req, "oom");
    return ESP_OK;
  }
  size_t n = g_wyoming->wake_pcm_snapshot(pcm, max_samples);
  const uint32_t rate = 16000;
  const uint32_t data_bytes = (uint32_t)(n * sizeof(int16_t));
  uint8_t hdr[44];
  const uint32_t riff = 36 + data_bytes;
  memcpy(hdr, "RIFF", 4);
  hdr[4] = riff & 0xff; hdr[5] = (riff >> 8) & 0xff;
  hdr[6] = (riff >> 16) & 0xff; hdr[7] = (riff >> 24) & 0xff;
  memcpy(hdr + 8, "WAVEfmt ", 8);
  hdr[16] = 16; hdr[17] = 0; hdr[18] = 0; hdr[19] = 0;   // fmt size
  hdr[20] = 1; hdr[21] = 0;                              // PCM
  hdr[22] = 1; hdr[23] = 0;                              // mono
  hdr[24] = rate & 0xff; hdr[25] = (rate >> 8) & 0xff;
  hdr[26] = (rate >> 16) & 0xff; hdr[27] = (rate >> 24) & 0xff;
  const uint32_t byte_rate = rate * 2;
  hdr[28] = byte_rate & 0xff; hdr[29] = (byte_rate >> 8) & 0xff;
  hdr[30] = (byte_rate >> 16) & 0xff; hdr[31] = (byte_rate >> 24) & 0xff;
  hdr[32] = 2; hdr[33] = 0;                              // block align
  hdr[34] = 16; hdr[35] = 0;                             // bits
  memcpy(hdr + 36, "data", 4);
  hdr[40] = data_bytes & 0xff; hdr[41] = (data_bytes >> 8) & 0xff;
  hdr[42] = (data_bytes >> 16) & 0xff; hdr[43] = (data_bytes >> 24) & 0xff;
  httpd_resp_set_type(req, "audio/wav");
  // Don't let mic audio linger in caches/proxies.
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  // Age of the newest sample in the ring. MUST be checked by anything doing
  // offline analysis: the ring is only fed while the wake loop streams, so it
  // FREEZES when capture stops and keeps serving the same bytes. Repeated
  // requests then return byte-identical WAVs that look like real recordings.
  // static: httpd_resp_set_hdr stores the POINTER, it does not copy, so the
  // buffer must outlive the response. Single-threaded httpd, so this is safe.
  static char age_buf[16];
  const uint32_t age = g_wyoming->wake_pcm_age_ms();
  snprintf(age_buf, sizeof(age_buf), "%lu", (unsigned long)age);
  httpd_resp_set_hdr(req, "X-Mic-Age-Ms", age_buf);
  httpd_resp_send_chunk(req, (const char*)hdr, sizeof(hdr));
  httpd_resp_send_chunk(req, (const char*)pcm, data_bytes);
  httpd_resp_send_chunk(req, nullptr, 0);
  free(pcm);
  return ESP_OK;
}

// GET /mic_probe4 — measure RMS + peak of all four ES7210 mic inputs to find
// which one(s) carry a live mic. Diagnostic for the undocumented board wiring:
// speak while calling it; whichever channels track speech are the real mics.
// GET /mic_gain            — report the analog mic preamp gain
// GET /mic_gain?db=30      — set it, then reopen the capture so it takes effect
//
// Diagnostic for wake-word audio quality. The PGA was pinned at the driver's
// 37.5 dB ceiling to fight a quiet mic, but that badly distorts speech
// ("like a long metal tube, barely any dynamic") and a wake model then scores
// the audio the same as silence. The right value is empirical, so sweep it.
// get_db() quantises: 3 dB steps to 33, then 34.5 / 36 / 37.5.
esp_err_t mic_gain_get(httpd_req_t* req) {
  if (!g_wyoming || !g_wyoming->audio()) {
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_sendstr(req, "no audio");
    return ESP_OK;
  }
  auto* audio = g_wyoming->audio();
  char q[64];
  if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
    char val[16];
    if (httpd_query_key_value(q, "db", val, sizeof(val)) == ESP_OK) {
      const float db = strtof(val, nullptr);
      if (db < 0.0f || db > 37.5f) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "db must be 0..37.5");
        return ESP_OK;
      }
      audio->set_mic_gain_db(db);
      // The gain is applied at capture open, so cycle the capture to adopt it.
      // The wake loop holds a reference, hence stop-then-start rather than a
      // bare open: the refcount must go to zero for the ADC to actually close.
      audio->stop_capture();
      audio->start_capture();
    }
  }
  char body[96];
  const int n = snprintf(body, sizeof(body),
                         "{\"mic_gain_db\":%.1f,\"note\":\"applied on capture "
                         "reopen; get_db quantises\"}",
                         audio->mic_gain_db());
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_send(req, body, n);
  return ESP_OK;
}

esp_err_t mic_probe4_get(httpd_req_t* req) {
  if (!g_wyoming) {
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_sendstr(req, "no satellite");
    return ESP_OK;
  }
  if (voice().mic_muted()) {
    httpd_resp_set_status(req, "403 Forbidden");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, "mic muted");
    return ESP_OK;
  }
  espos_audio::AudioDriver::MicLevels lv;
  if (!g_wyoming->probe_mic_levels(lv)) {
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_sendstr(req, "no mic probe on this board");
    return ESP_OK;
  }
  char body[256];
  int n = snprintf(
      body, sizeof(body),
      "{\"rms\":[%u,%u,%u,%u],\"peak\":[%u,%u,%u,%u],"
      "\"note\":\"index 0..3 = ES7210 MIC1..MIC4; live mic tracks speech\"}",
      lv.rms[0], lv.rms[1], lv.rms[2], lv.rms[3], lv.peak[0], lv.peak[1],
      lv.peak[2], lv.peak[3]);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_send(req, body, n);
  return ESP_OK;
}

// --- screenshot endpoint -------------------------------------------------
//
// GET /screenshot                — JPEG (default; cheap enough for the
//                                  designer's live-mirror poll).
// GET /screenshot?fmt=bmp        — 16-bit BMP, raw RGB565. Larger and
//                                  slower (~1.2 MB at 1024x600, ~6 s
//                                  over esp_hosted SDIO) but
//                                  bit-perfect and decodes natively in
//                                  any browser; kept for debug diffs.
// GET /screenshot?fmt=jpeg       — explicit JPEG; same as no arg.
//
// JPEG uses the espressif/esp_new_jpeg software encoder (no HW JPEG on
// P4 today). RGB565 → JPEG at quality 70 is ~30-50 KB for our 1024×600
// frame and encodes in well under a second, which is fast enough for
// 1-2 fps polling from the designer.

// Builds a 70-byte BMP header for a width*height image stored as
// 16-bit RGB565 with bit masks. BMP rows are bottom-up.
static void bmp_header_rgb565(uint8_t out[70], uint32_t w, uint32_t h) {
  const uint32_t row_bytes = w * 2;
  const uint32_t pixel_bytes = row_bytes * h;
  const uint32_t file_size = 70 + pixel_bytes;
  const uint32_t pixel_offset = 70;

  auto put32 = [&](size_t at, uint32_t v) {
    out[at] = v & 0xff; out[at+1] = (v>>8)&0xff;
    out[at+2] = (v>>16)&0xff; out[at+3] = (v>>24)&0xff;
  };
  auto put16 = [&](size_t at, uint16_t v) {
    out[at] = v & 0xff; out[at+1] = (v>>8)&0xff;
  };
  std::memset(out, 0, 70);
  out[0]='B'; out[1]='M';
  put32(2, file_size);
  put32(10, pixel_offset);
  put32(14, 56);          // BITMAPV3INFOHEADER
  put32(18, w);
  put32(22, h);           // positive: bottom-up — we'll write rows reversed
  put16(26, 1);           // planes
  put16(28, 16);          // bpp
  put32(30, 3);           // BI_BITFIELDS
  put32(34, pixel_bytes);
  put32(38, 2835);        // x ppm (72dpi)
  put32(42, 2835);        // y ppm
  put32(54, 0xF800);      // R mask (top 5 bits of high byte)
  put32(58, 0x07E0);      // G mask
  put32(62, 0x001F);      // B mask
  put32(66, 0x00000000);  // A mask (unused)
}

struct ScreenshotResult {
  bool ok = false;
  std::string err;
  uint32_t w = 0;
  uint32_t h = 0;
  // Owned pixel buffer (RGB565, top-down as returned by lv_snapshot_take).
  // The endpoint copies rows from this into the HTTP response bottom-up
  // to honour BMP row order.
  std::vector<uint8_t> pixels;
};

// Runs on the UI task. Takes a snapshot of the active screen.
// LVGL's internal allocator can't give us a 1.2MB RGB565 buffer
// (it's not PSRAM-aware in this configuration), so we allocate the
// pixel store ourselves in PSRAM and wrap it via lv_draw_buf_init.
static void take_screenshot(ScreenshotResult* out) {
  lv_obj_t* scr = lv_screen_active();
  if (!scr) { out->err = "no active screen"; return; }
  const int32_t w = LV_HOR_RES;
  const int32_t h = LV_VER_RES;
  const uint32_t stride = w * 2;
  const uint32_t size = stride * h;
  uint8_t* pixels = (uint8_t*)heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
  if (!pixels) {
    out->err = "PSRAM alloc failed";
    return;
  }
  lv_draw_buf_t buf;
  if (lv_draw_buf_init(&buf, w, h, LV_COLOR_FORMAT_RGB565, stride, pixels,
                       size) != LV_RESULT_OK) {
    heap_caps_free(pixels);
    out->err = "lv_draw_buf_init failed";
    return;
  }
  if (lv_snapshot_take_to_draw_buf(scr, LV_COLOR_FORMAT_RGB565, &buf) !=
      LV_RESULT_OK) {
    heap_caps_free(pixels);
    out->err = "lv_snapshot_take_to_draw_buf failed";
    return;
  }
  out->w = w;
  out->h = h;
  // Move out of the lock-held LVGL world before the slow HTTP send.
  out->pixels.assign(pixels, pixels + size);
  heap_caps_free(pixels);
  out->ok = true;
}

// Encode the captured RGB565 frame to JPEG. Returns the encoded bytes in
// `out` on success. The encoder is opened/closed per call: encode is
// >100 ms vs ~1 ms open/close, and statelessness keeps things safe
// across concurrent /screenshot requests.
//
// The precompiled esp_new_jpeg blob shipped for P4 only accepts
// JPEG_PIXEL_FORMAT_RGB888 input (RGB565_LE errors with "src type
// error" at jpeg_enc_open). Convert RGB565 → RGB888 in PSRAM before
// encoding; the conversion is ~1.8 MB for a 1024x600 frame and runs in
// under 10 ms.
static bool encode_rgb565_to_jpeg(const ScreenshotResult& src,
                                  std::vector<uint8_t>* out,
                                  std::string* err) {
  const size_t px_count = (size_t)src.w * src.h;
  const size_t rgb888_size = px_count * 3;
  uint8_t* rgb888 =
      (uint8_t*)heap_caps_malloc(rgb888_size, MALLOC_CAP_SPIRAM);
  if (!rgb888) {
    *err = "rgb888 PSRAM alloc failed";
    return false;
  }
  // RGB565 little-endian → RGB888. LVGL writes pixels low-byte first,
  // and the bits are R[15..11] G[10..5] B[4..0]. We expand 5/6/5 to
  // 8/8/8 with bit replication (the standard way: copy the top bits
  // into the low bits so 0x1F maps to 0xFF rather than 0xF8).
  const uint8_t* p = src.pixels.data();
  uint8_t* q = rgb888;
  for (size_t i = 0; i < px_count; ++i) {
    const uint16_t v = (uint16_t)p[0] | ((uint16_t)p[1] << 8);
    const uint8_t r5 = (v >> 11) & 0x1F;
    const uint8_t g6 = (v >>  5) & 0x3F;
    const uint8_t b5 =  v        & 0x1F;
    q[0] = (uint8_t)((r5 << 3) | (r5 >> 2));
    q[1] = (uint8_t)((g6 << 2) | (g6 >> 4));
    q[2] = (uint8_t)((b5 << 3) | (b5 >> 2));
    p += 2;
    q += 3;
  }

  jpeg_enc_config_t cfg = DEFAULT_JPEG_ENC_CONFIG();
  cfg.width       = (int)src.w;
  cfg.height      = (int)src.h;
  cfg.src_type    = JPEG_PIXEL_FORMAT_RGB888;
  cfg.subsampling = JPEG_SUBSAMPLE_420;
  cfg.quality     = 70;
  jpeg_enc_handle_t enc = nullptr;
  if (jpeg_enc_open(&cfg, &enc) != JPEG_ERR_OK || !enc) {
    heap_caps_free(rgb888);
    *err = "jpeg_enc_open failed";
    return false;
  }
  // JPEG output cannot exceed the raw RGB888 size in practice; size the
  // sink to that as a safe upper bound.
  uint8_t* sink =
      (uint8_t*)heap_caps_malloc(rgb888_size, MALLOC_CAP_SPIRAM);
  if (!sink) {
    jpeg_enc_close(enc);
    heap_caps_free(rgb888);
    *err = "jpeg sink PSRAM alloc failed";
    return false;
  }
  int written = 0;
  jpeg_error_t rc =
      jpeg_enc_process(enc, rgb888, (int)rgb888_size,
                       sink, (int)rgb888_size, &written);
  jpeg_enc_close(enc);
  heap_caps_free(rgb888);
  if (rc != JPEG_ERR_OK || written <= 0) {
    heap_caps_free(sink);
    *err = std::string("jpeg_enc_process rc=") + std::to_string((int)rc);
    return false;
  }
  out->assign(sink, sink + written);
  heap_caps_free(sink);
  return true;
}

// Single-flight guard. Each screenshot takes an lv_snapshot (1.2 MB
// PSRAM alloc) + JPEG encode on the UI task — hundreds of ms
// each. The designer's live-mirror mode polls /screenshot in a tight
// loop; if several requests arrive faster than the UI task can serve
// them they stack up as deferred tasks and starve everything else on
// the UI task (layout apply, the n2k heartbeat, the notifications
// drain). A push during that window times out -> "device proxy 504".
//
// Serve at most one screenshot at a time. A second concurrent request
// gets 429 immediately instead of queuing more UI-task work; the
// mirror loop just retries on its next iteration. A request that gave
// up waiting leaves the flag to its snapshot, which clears it when it
// has run.
static std::atomic<bool> g_screenshot_busy{false};

esp_err_t screenshot_get(httpd_req_t* req) {
  bool expected = false;
  if (!g_screenshot_busy.compare_exchange_strong(expected, true)) {
    httpd_resp_set_status(req, "429 Too Many Requests");
    httpd_resp_set_hdr(req, "Retry-After", "1");
    httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"screenshot in flight\"}");
    return ESP_OK;
  }
  // RAII-style release: any return path below clears the flag, except a
  // timeout that hands it to the still-queued snapshot.
  struct BusyGuard {
    bool release = true;
    ~BusyGuard() {
      if (release) g_screenshot_busy.store(false);
    }
  } busy_guard;

  // Pick format from `?fmt=`. Default jpeg — that's what the designer's
  // live mirror polls. Anything not "bmp" falls through to jpeg.
  bool want_bmp = false;
  size_t qlen = httpd_req_get_url_query_len(req);
  if (qlen > 0 && qlen < 64) {
    char query[64];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
      char fmt[16] = {};
      if (httpd_query_key_value(query, "fmt", fmt, sizeof(fmt)) == ESP_OK) {
        if (strcmp(fmt, "bmp") == 0) want_bmp = true;
      }
    }
  }

  auto result = std::make_shared<ScreenshotResult>();
  auto hop = std::make_shared<UiHop>();
  if (!hop->sem) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    httpd_resp_sendstr(req, "semaphore alloc failed");
    return ESP_FAIL;
  }
  cockpit_hal::ui::post([result, hop]() {
    take_screenshot(result.get());
    int expected = UiHop::kPending;
    if (!hop->state.compare_exchange_strong(expected, UiHop::kDone)) {
      // The handler has given up and left the busy flag to us.
      g_screenshot_busy.store(false);
    }
    xSemaphoreGive(hop->sem);
  });
  if (xSemaphoreTake(hop->sem, pdMS_TO_TICKS(5000)) != pdTRUE) {
    int expected = UiHop::kPending;
    if (hop->state.compare_exchange_strong(expected, UiHop::kAbandoned)) {
      busy_guard.release = false;
    }
    httpd_resp_set_status(req, "504 Gateway Timeout");
    httpd_resp_sendstr(req, "snapshot timeout");
    return ESP_OK;
  }

  if (!result->ok) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    httpd_resp_sendstr(req, result->err.c_str());
    return ESP_OK;
  }

  const uint32_t w = result->w, h = result->h;
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");

  if (want_bmp) {
    const uint32_t row_bytes = w * 2;
    uint8_t header[70];
    bmp_header_rgb565(header, w, h);
    httpd_resp_set_type(req, "image/bmp");
    if (httpd_resp_send_chunk(req, (const char*)header, sizeof(header)) !=
        ESP_OK) {
      return ESP_FAIL;
    }
    // BMP rows are bottom-up; LVGL gives top-down. Send last row first.
    for (int32_t y = (int32_t)h - 1; y >= 0; --y) {
      const char* row =
          reinterpret_cast<const char*>(&result->pixels[y * row_bytes]);
      if (httpd_resp_send_chunk(req, row, row_bytes) != ESP_OK) {
        return ESP_FAIL;
      }
    }
    httpd_resp_send_chunk(req, nullptr, 0);
    ESP_LOGI(TAG, "screenshot[bmp] %ux%u (%u bytes)", (unsigned)w,
             (unsigned)h, (unsigned)(70 + row_bytes * h));
    return ESP_OK;
  }

  // JPEG path.
  std::vector<uint8_t> jpeg_out;
  std::string err;
  const int64_t t0 = esp_timer_get_time();
  if (!encode_rgb565_to_jpeg(*result, &jpeg_out, &err)) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    httpd_resp_sendstr(req, err.c_str());
    return ESP_OK;
  }
  const int64_t t1 = esp_timer_get_time();
  httpd_resp_set_type(req, "image/jpeg");
  if (httpd_resp_send(req, (const char*)jpeg_out.data(),
                      jpeg_out.size()) != ESP_OK) {
    return ESP_FAIL;
  }
  ESP_LOGI(TAG, "screenshot[jpeg] %ux%u (%u bytes, encode %lld ms)",
           (unsigned)w, (unsigned)h, (unsigned)jpeg_out.size(),
           (long long)((t1 - t0) / 1000));
  return ESP_OK;
}

static esp_err_t screen_post(httpd_req_t* req) {
  httpd_resp_set_type(req, "application/json");

  if (req->content_len <= 0 || req->content_len > 256) {
    if (req->content_len > 0) drain_body(req);
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"body must be 1..256 bytes\"}");
    return req->content_len > 0 ? ESP_FAIL : ESP_OK;
  }
  if (!require_json_or_close(req)) return ESP_FAIL;

  std::string body;
  if (!recv_body(req, &body)) return ESP_FAIL;

  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) {
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"invalid json\"}");
    return ESP_OK;
  }
  const char* id = doc["id"];
  if (!id || !*id) {
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"missing id\"}");
    return ESP_OK;
  }

  // select_screen touches LVGL, so it runs on the UI task. Report the
  // resulting active screen from the same hop: reading it afterwards
  // from here could observe a tap that landed in between.
  std::string want(id);
  auto found = std::make_shared<bool>(false);
  auto active = std::make_shared<std::string>();
  auto known = std::make_shared<std::vector<std::string>>();
  auto hop = std::make_shared<UiHop>();
  if (!hop->sem) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"semaphore\"}");
    return ESP_FAIL;
  }
  cockpit_hal::ui::post([want, found, active, known, hop]() {
    *found = layout_manager().select_screen(want);
    *active = layout_manager().active_screen();
    *known = layout_manager().screen_ids();
    xSemaphoreGive(hop->sem);
  });
  if (xSemaphoreTake(hop->sem, pdMS_TO_TICKS(5000)) != pdTRUE) {
    httpd_resp_set_status(req, "504 Gateway Timeout");
    httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"select timed out\"}");
    return ESP_OK;
  }

  if (!*found) {
    JsonDocument out;
    out["ok"] = false;
    // A single-screen layout has no tab strip, so nothing is selectable;
    // say that rather than reporting an unknown id.
    out["err"] = known->empty() ? "layout is single-screen"
                                : "no screen with that id";
    JsonArray arr = out["screens"].to<JsonArray>();
    for (const auto& s : *known) arr.add(s);
    std::string s;
    serializeJson(out, s);
    httpd_resp_set_status(req, "404 Not Found");
    httpd_resp_sendstr(req, s.c_str());
    return ESP_OK;
  }

  JsonDocument out;
  out["ok"] = true;
  out["active"] = *active;
  std::string s;
  serializeJson(out, s);
  httpd_resp_sendstr(req, s.c_str());
  return ESP_OK;
}

esp_err_t hello_get(httpd_req_t* req) {
  httpd_resp_set_type(req, "application/json");
  const std::string& name = layout_manager().active_name();
  ApplySource src = layout_manager().active_source();
  const char* src_str = "boot";
  switch (src) {
    case ApplySource::BootStore:    src_str = "littlefs";    break;
    case ApplySource::BootDefault:  src_str = "default";     break;
    case ApplySource::BootFetched:  src_str = "applicationData"; break;
    case ApplySource::PostLayout:   src_str = "post";        break;
    case ApplySource::Boot: default: src_str = "boot";       break;
  }
  // ArduinoJson handles escaping for user-controlled `name` (used as
  // both the `name` field and `active_layout_name`); the static
  // widget catalog goes in via serialized() so we don't pay the
  // parse + reserialise cost on every call.
  JsonDocument resp;
  resp["schema"] = 1;
  resp["name"] = name;
  {
    // the espOS hostname (wifi.hostname, default espos-<mac>) and the
    // running app version (version.txt) — no compiled-in identity
    char host[33] = "";
    espos_config_get_str(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_HOSTNAME, host, sizeof(host), nullptr);
    if (!host[0]) {
      espos_wifi_status_t w;
      if (espos_wifi_get_status(&w) == ESP_OK) snprintf(host, sizeof(host), "%s", w.hostname);
    }
    resp["hostname"] = host[0] ? host : "cockpit";
    // The designer gates pushes on this string and parses a trailing
    // M.m.p out of it (schema.ts firmwareMeets), so anything after the
    // numbers — a "-dev" suffix, a git-describe hash — reads as "version
    // unknown" and it refuses to push. Keep the numeric version last.
    static char fw[64];
    snprintf(fw, sizeof(fw), "p4-cockpit-jlp-%s", esp_app_get_description()->version);
    resp["firmware"] = fw;
  }
  resp["store"] = jlp::store_boot_report();  // persistence backend status
  // A stored layout kept crashing the panel and is not applied
  // until a layout is pushed (layout/crash_guard.h).
  if (const uint8_t n = jlp::crash_guard().crashes()) {
    resp["layout_set_aside"]["crashes"] = n;
  }

  // Which screen the helm is on, and what else it could be switched to.
  // Read on the UI task: the switcher's vectors are owned there and a
  // tab tap or a layout swap can reallocate them under us. Best-effort —
  // /hello must answer even if the UI task is briefly backed up.
  {
    auto active = std::make_shared<std::string>();
    auto ids = std::make_shared<std::vector<std::string>>();
    auto hop = std::make_shared<UiHop>();
    if (hop->sem) {
      cockpit_hal::ui::post([active, ids, hop]() {
        *active = layout_manager().active_screen();
        *ids = layout_manager().screen_ids();
        xSemaphoreGive(hop->sem);
      });
      if (xSemaphoreTake(hop->sem, pdMS_TO_TICKS(2000)) == pdTRUE) {
        resp["active_screen"] = *active;
        JsonArray arr = resp["screens"].to<JsonArray>();
        for (const auto& s : *ids) arr.add(s);
      }
    }
  }
  // Persisted panel-local audio state, so it is checkable without a serial
  // console. NOT "audio" — that key already carries the codec-ready string
  // below, and reusing it silently replaced this object with that string.
  JsonObject audio_state = resp["audio_state"].to<JsonObject>();
  audio_state["speaker_muted"] = jlp::voice().speaker_muted();
  audio_state["mic_muted"] = jlp::voice().mic_muted();
  audio_state["volume"] = jlp::voice().volume();
  JsonObject display = resp["display"].to<JsonObject>();
  // Report the live panel geometry from the active board HAL so the
  // designer maps its canvas to the real resolution (720x720 on the
  // 4B, 1024x600 on the 7B). Fall back to the 7B size only if the
  // driver isn't wired yet, which can't happen once /hello serves.
  if (auto* d = cockpit_hal::ui::display()) {
    display["w"] = d->width();
    display["h"] = d->height();
  } else {
    // Shouldn't be reachable once /hello serves; log it so a future
    // boot-order regression is visible instead of silently handing the
    // designer the wrong board's resolution.
    ESP_LOGW(TAG, "get_display() null in /hello; falling back to 1024x600");
    display["w"] = 1024;
    display["h"] = 600;
  }
  display["idle_timeout"] = true;
  display["idle_dim_pct"] = true;
  // The layout's `stale_s` is read: a designer offers it only then.
  display["stale_s"] = true;
  // How many paths a screen may bind, so the designer warns at this
  // panel's limit: the panel itself holds notifications.*, environment.mode
  // and, until the clock is set, navigation.datetime.
  constexpr size_t kPanelSubscriptions = 3;
  const size_t subs = espos_sk_max_subs();
  display["subscriptions"] = subs > kPanelSubscriptions ? subs - kPanelSubscriptions : 0;
  JsonArray tab_strip = display["tab_strip"].to<JsonArray>();
  for (const char* mode : kTabStripModes) tab_strip.add(mode);
  // The icon names a screen's `icon` may take, and the tab_strip_labels
  // values, so a client offers only what this firmware draws.
  JsonArray tab_icons = display["tab_icons"].to<JsonArray>();
  for (const auto& e : icons::kTable) tab_icons.add(e.name);
  JsonArray tab_labels = display["tab_strip_labels"].to<JsonArray>();
  for (const char* mode : kTabLabelModes) tab_labels.add(mode);
  // Theme modes `theme.mode` accepts, and the one on screen now.
  JsonArray themes = display["themes"].to<JsonArray>();
  for (const char* t : {"auto", "day", "dark", "night"}) themes.add(t);
  display["theme"] = theme::mode_name(layout_manager().built_mode());
  resp["widgets"] = serialized(kWidgetCatalogJson);
  resp["screenshot"]["formats"] = serialized("[\"jpeg\",\"bmp\"]");
  resp["active_layout_name"] = name;
  resp["layout_source"] = src_str;
  resp["audio"] = chime().audio_ready() ? "ready" : "unavailable";
  // One read of each switch for the status and voice_config alike. Switched
  // off reads as off at once, while the satellite may still be stopping.
  const bool voice_layout = voice().enabled();
  const bool voice_panel = voice().allowed();
  if (g_wyoming && !(voice_layout && voice_panel)) {
    resp["voice"] = "off";
  } else if (g_wyoming && g_wyoming->running()) {
    resp["voice"] = g_wyoming->client_connected() ? "connected" : "listening";
    if (g_wyoming->wake_enabled()) {
      // Wake diagnostics. On-device: `word` names the loaded WakeNet model,
      // `detections` climbs on each wake; `capturing` = the engine owns the
      // mic. `mic_muted` gates it. (Network path adds `chunks`/`peak`.)
      JsonObject w = resp["wake"].to<JsonObject>();
      w["on_device"] = g_wyoming->wake_on_device();
      w["word"] = g_wyoming->wake_word();
      w["connected"] = g_wyoming->wake_connected();
      w["capturing"] = g_wyoming->wake_capturing();
      w["mic_muted"] = voice().mic_muted();
      w["chunks"] = g_wyoming->wake_chunks();
      w["detections"] = g_wyoming->wake_detections();
      w["peak"] = g_wyoming->wake_peak();
    }
  } else {
    resp["voice"] = "unavailable";
  }
  // What the layout's `voice` object came to, defaults included. Its
  // presence tells a designer the panel takes the object.
  JsonObject vc = resp["voice_config"].to<JsonObject>();
  vc["enabled"] = voice_layout;
  vc["wake"] = voice().wake();
  // The panel's switch (cockpit.voice) above the layout's: false, nothing
  // runs whatever `enabled` says.
  vc["panel"] = voice_panel;
  std::string out;
  serializeJson(resp, out);
  httpd_resp_sendstr(req, out.c_str());
  return ESP_OK;
}

// GET /stream_soak?start=1[&host=X][&port=5004] — start the stream link soak
// GET /stream_soak?stop=1                        — stop it
// GET /stream_soak                               — stats only
//
// Link-soak diagnostic: runs the stream widget's real ACK-paced transport
// and hardware JPEG decode with the frames discarded, so the hosted link
// can be qualified under this inbound load (esp-hosted-mcu#184) without a
// layout or a capture pipeline. Host defaults to the SK server. The stats
// path also reports on a widget-owned stream; start/stop only ever touch
// a diagnostic one.
esp_err_t stream_soak_get(httpd_req_t* req) {
  bool ok = true;
  const char* err = nullptr;

  char q[160];
  if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
    char val[80];
    if (httpd_query_key_value(q, "stop", val, sizeof(val)) == ESP_OK) {
      if (strcmp(val, "1") != 0) {
        ok = false;
        err = "stop must be 1";
      } else if (!stream_client_stop_diagnostic()) {
        // Never yank a widget-owned client: the widget's own teardown must
        // drop its pixel references first or LVGL keeps a freed buffer.
        ok = false;
        err = "stream is owned by the layout's widget";
      }
    } else if (httpd_query_key_value(q, "start", val, sizeof(val)) == ESP_OK) {
      espos_sk_server_t srv;
      std::string host = espos_sk_get_server(&srv) == ESP_OK ? srv.host : "";
      long soak_port = 5004;
      bool bad = strcmp(val, "1") != 0;
      if (bad) err = "start must be 1";
      if (httpd_query_key_value(q, "host", val, sizeof(val)) == ESP_OK) host = val;
      if (!bad && httpd_query_key_value(q, "port", val, sizeof(val)) == ESP_OK) {
        char* end = nullptr;
        soak_port = strtol(val, &end, 10);
        if (!end || *end != '\0' || soak_port < 1 || soak_port > 65535) {
          bad = true;
          err = "port must be 1..65535";
        }
      }
      if (bad) {
        ok = false;
      } else if (host.empty()) {
        ok = false;
        err = "no host: pass ?host= or wait for SK discovery";
      } else if (!stream_client_start(host.c_str(), (uint16_t)soak_port,
                                      (uint32_t)LV_HOR_RES, (uint32_t)LV_VER_RES,
                                      nullptr)) {
        ok = false;
        err = "start failed (already running?)";
      }
    }
  }

  const StreamStats s = stream_client_stats();
  const int64_t age_ms =
      s.last_frame_us > 0 ? (esp_timer_get_time() - s.last_frame_us) / 1000 : -1;
  char body[512];
  const int n = snprintf(
      body, sizeof(body),
      "{\"ok\":%s,\"err\":%s%s%s,\"running\":%s,\"connected\":%s,"
      "\"frames_received\":%u,\"frames_decoded\":%u,\"decode_errors\":%u,"
      "\"protocol_errors\":%u,\"reconnects\":%u,\"bytes_received\":%llu,"
      "\"last_frame_age_ms\":%lld,\"interval_ms\":{\"samples\":%u,\"p50\":%u,"
      "\"p99\":%u,\"max\":%u},\"internal_free\":%u,\"internal_largest\":%u}",
      ok ? "true" : "false", err ? "\"" : "", err ? err : "null", err ? "\"" : "",
      s.running ? "true" : "false", s.connected ? "true" : "false",
      (unsigned)s.frames_received, (unsigned)s.frames_decoded,
      (unsigned)s.decode_errors, (unsigned)s.protocol_errors,
      (unsigned)s.reconnects, (unsigned long long)s.bytes_received,
      (long long)age_ms, (unsigned)s.interval_samples, (unsigned)s.interval_p50_ms,
      (unsigned)s.interval_p99_ms, (unsigned)s.interval_max_ms,
      (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL |
                                                 MALLOC_CAP_8BIT));
  if (!ok) httpd_resp_set_status(req, "400 Bad Request");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_send(req, body, n);
  return ESP_OK;
}

// The espOS httpd serves every request of the device on one task. A layout
// apply can wait up to 28 s for the UI task and a screenshot up to 5 s, which
// would stall the web UI, /api/v1 and OTA for as long. These handlers are
// detached from that task (httpd_req_async_handler_begin) and run here, one
// at a time, as they did on the layout API's own httpd before.
struct Job {
  httpd_req_t* req;
  esp_err_t (*handler)(httpd_req_t*);
};

// What a route registers as its user_ctx: the handler it runs.
struct Deferred {
  esp_err_t (*handler)(httpd_req_t*);
};
// A detached socket is out of the server's LRU purge, and the espOS httpd
// has 7 (3 of them event streams). One running and two waiting leaves the
// web UI a socket even with every event stream open; a fourth gets 503.
constexpr UBaseType_t kJobQueueDepth = 2;
QueueHandle_t g_jobs = nullptr;

// The old layout API httpd waited 30 s on a send; the espOS httpd waits 5.
// A BMP screenshot is 1.2 MB, and one send can stall that long on a hosted
// link carrying a video stream. Raised for the detached request only.
constexpr int kSendWaitS = 30;

void worker_task(void*) {
  Job job;
  for (;;) {
    if (xQueueReceive(g_jobs, &job, portMAX_DELAY) != pdTRUE) continue;
    httpd_req_t* req = job.req;
    const int fd = httpd_req_to_sockfd(req);
    timeval was{};
    socklen_t was_len = sizeof(was);
    const bool have_was =
        getsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &was, &was_len) == 0;
    const timeval slow{kSendWaitS, 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &slow, sizeof(slow));

    esp_err_t err;
    if (req->method == HTTP_GET && req->content_len > 0) {
      // A GET handler never reads a body, and a detached request's is not
      // drained for it: the server would read it as the next request.
      drain_body(req);
      err = job.handler(req);
      if (err == ESP_OK) err = ESP_FAIL;
    } else {
      err = job.handler(req);
    }

    if (have_was) setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &was, sizeof(was));
    // ESP_FAIL: the handler gave up on the connection, as a synchronous
    // handler does by returning it. Shutting the socket down while this
    // request still owns the session makes the server see the end of the
    // stream and close it itself, so no close can reach a session that a
    // new connection has taken over in between.
    if (err != ESP_OK) shutdown(fd, SHUT_RDWR);
    httpd_req_async_handler_complete(req);
  }
}

// Answered on the server task. A body left unread would be drained there
// after the return, at the client's pace, and stall the web UI, REST and OTA
// behind a slow sender; such a connection is closed instead. Without a body
// it stays open for the retry.
esp_err_t reject_busy(httpd_req_t* req, const char* json) {
  const bool has_body = req->content_len > 0;
  httpd_resp_set_status(req, "503 Service Unavailable");
  httpd_resp_set_hdr(req, "Retry-After", "1");
  if (has_body) httpd_resp_set_hdr(req, "Connection", "close");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req, json);
  return has_body ? ESP_FAIL : ESP_OK;
}

// The short routes run on the server task. A GET body would be drained
// there after the return, at the client's pace and with no deadline, so a
// request that carries one is refused and its connection closed unread.
esp_err_t run_inline(httpd_req_t* req) {
  if (req->content_len > 0) {
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"unexpected body\"}");
    return ESP_FAIL;
  }
  return static_cast<const Deferred*>(req->user_ctx)->handler(req);
}

esp_err_t defer_to_worker(httpd_req_t* req) {
  const auto* deferred = static_cast<const Deferred*>(req->user_ctx);
  // The server task is the only producer, so a free slot stays free until
  // the send.
  if (uxQueueSpacesAvailable(g_jobs) == 0) {
    return reject_busy(req, "{\"ok\":false,\"err\":\"busy\"}");
  }
  httpd_req_t* copy = nullptr;
  if (httpd_req_async_handler_begin(req, &copy) != ESP_OK) {
    return reject_busy(req, "{\"ok\":false,\"err\":\"out of memory\"}");
  }
  const Job job{copy, deferred->handler};
  xQueueSend(g_jobs, &job, 0);
  return ESP_OK;
}

}  // namespace

void http_api_register() {
  if (!g_jobs) {
    g_jobs = xQueueCreate(kJobQueueDepth, sizeof(Job));
    if (!g_jobs) {
      ESP_LOGE(TAG, "layout api: no memory for the job queue");
      return;
    }
    // Internal RAM: the handlers send from this stack, and the old layout
    // API httpd ran them on 8 KB too.
    if (xTaskCreate(worker_task, "jlp_http", 8192, nullptr, 5, nullptr) !=
        pdPASS) {
      ESP_LOGE(TAG, "layout api: worker task not started");
      vQueueDelete(g_jobs);
      g_jobs = nullptr;
      return;
    }
  }

  // Routes that wait on the UI task, touch the audio driver or send
  // megabytes run on the worker; /healthz and /beep (which only queues a
  // clip) answer inline. /hello and /healthz are public so
  // discovery works on a device with an API key; everything else needs the
  // key once one is set (docs/security.md in espOS).
  struct Route {
    const char* uri;
    httpd_method_t method;
    Deferred handler;
    bool deferred;
    uint32_t flags;
  };
  static const Route kRoutes[] = {
      {"/hello", HTTP_GET, {hello_get}, true, ESPOS_HTTPD_PUBLIC},
      {"/healthz", HTTP_GET, {healthz_get}, false, ESPOS_HTTPD_PUBLIC},
      {"/layout", HTTP_POST, {layout_post}, true, ESPOS_HTTPD_PROTECTED},
      {"/screen", HTTP_POST, {screen_post}, true, ESPOS_HTTPD_PROTECTED},
      {"/screenshot", HTTP_GET, {screenshot_get}, true, ESPOS_HTTPD_PROTECTED},
      {"/beep", HTTP_GET, {beep_get}, false, ESPOS_HTTPD_PROTECTED},
      {"/mic_probe", HTTP_GET, {mic_probe_get}, true, ESPOS_HTTPD_PROTECTED},
      {"/mic_probe4", HTTP_GET, {mic_probe4_get}, true, ESPOS_HTTPD_PROTECTED},
      {"/mic_gain", HTTP_GET, {mic_gain_get}, true, ESPOS_HTTPD_PROTECTED},
      {"/stream_soak", HTTP_GET, {stream_soak_get}, true, ESPOS_HTTPD_PROTECTED},
  };
  for (const Route& r : kRoutes) {
    httpd_uri_t uri = {};
    uri.uri = r.uri;
    uri.method = r.method;
    uri.handler = r.deferred ? defer_to_worker : run_inline;
    // kRoutes is static, so the entry outlives the server that points at it.
    uri.user_ctx = const_cast<Deferred*>(&r.handler);
    const esp_err_t err = espos_httpd_register_ex(&uri, r.flags);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "layout api: %s not registered: %s", r.uri,
               esp_err_to_name(err));
    }
  }
  ESP_LOGI(TAG, "layout api on the espOS httpd (POST /layout, GET /hello, "
                "/healthz, /screenshot)");
}

}  // namespace jlp
