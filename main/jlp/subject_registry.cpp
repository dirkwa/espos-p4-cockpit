#include "subject_registry.h"

#include <ArduinoJson.h>
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "cockpit_hal/ui.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "espos_sk.h"

#include "zone_registry.h"

static const char* TAG = "jlp.reg";

namespace jlp {

namespace {

constexpr int kListenPeriodMs = 1000;

// How long after its subscription ended a context may be used again. A
// callback runs for milliseconds (ui::post only queues), so none of an
// ended subscription still holds its context by then.
constexpr int64_t kCtxReuseUs = 10 * 1000 * 1000;

// A delta read once, on the stream task: the freshness mark and the UI
// task's setter take the same reading. null counts as a reading (there is
// none now); a non-finite float, or text that is no number on a numeric
// path, does not, so a REST seed may still be the better one.
struct Reading {
  bool is_null = false;
  bool ok = true;
  float f = 0.0f;
  double n = 0.0;
};

Reading read_delta(SubjectKind kind, const std::string& v) {
  Reading r;
  if (v == "null") {
    r.is_null = true;
    return r;
  }
  char* end = nullptr;
  switch (kind) {
    case SubjectKind::Float:
      // strtof takes "inf", "nan" and 1e999 (+Inf); no observer (bar, arc,
      // zone match, label) is ready for a non-finite value. A JSON string or
      // other text converts to 0 with no characters consumed; that is no
      // reading either.
      r.f = strtof(v.c_str(), &end);
      r.ok = end != v.c_str() && std::isfinite(r.f) && has_reading(r.f);
      break;
    case SubjectKind::Int:
      // A toggle is Int-backed and Signal K sends a switch state as true or
      // false; those are 1 and 0, not text that is no number.
      if (v == "true" || v == "false") {
        r.n = v == "true" ? 1.0 : 0.0;
        break;
      }
      // Read as a JSON number, not just its leading integer digits: 1e3 is
      // 1000. A fraction is cut toward zero.
      r.n = strtod(v.c_str(), &end);
      r.ok = end != v.c_str() && std::isfinite(r.n);
      break;
    case SubjectKind::Bool:
    case SubjectKind::String:
      break;
  }
  return r;
}

// The JSON text of `field` in the object `v`, "null" when either is absent.
std::string member_of(const std::string& v, const std::string& field) {
  JsonDocument doc;
  if (deserializeJson(doc, v) != DeserializationError::Ok) return "null";
  JsonVariantConst m = doc[field];
  if (m.isNull()) return "null";
  std::string out;
  serializeJson(m, out);
  return out;
}

// One espOS subscription per path. The callback runs on the SignalK stream
// task with strings that die when it returns, so it copies what it needs
// and hops onto the UI thread, where lv_subject_* is legal. Values arrive
// as JSON text (numbers, "strings", true/false, null); meta items carry
// the meta object.
void on_update(const espos_sk_update_t* u, void* arg) {
  // Taken first: a REST GET that starts while this callback runs must not
  // count as older than this delta.
  const int64_t rx_us = esp_timer_get_time();
  const auto* ctx = static_cast<const SubCtx*>(arg);
  SubjectEntry* entry = ctx->entry;
  const uint32_t gen = ctx->gen;
  // A callback of an ended subscription. The test is repeated on the UI
  // task: the subscription may end between here and there. A mark written
  // after it ended is older than any GET of a later subscription, so it
  // cannot refuse that GET's answer.
  if (entry->sub_gen != gen) return;
  if (u->value_json) {
    std::string v = entry->field.empty() ? std::string(u->value_json)
                                         : member_of(u->value_json, entry->field);
    const Reading r = read_delta(entry->kind, v);
    // Recorded here, on the stream task, before the hop: a REST seed
    // applied on the UI task while this delta waits in the queue must
    // already see it as newer.
    if (r.ok) entry->stream_rx_us = rx_us;
    cockpit_hal::ui::post([entry, gen, v = std::move(v), r, rx_us]() {
      if (entry->sub_gen != gen) return;
      // A REST seed whose GET started after this delta arrived was applied
      // while it waited in the queue; it is the newer reading.
      if (entry->seed_req_us > rx_us) return;
      lv_subject_t* s = entry->subject;
      switch (entry->kind) {
        case SubjectKind::Float:
          // null is the server saying there is no value now: a sensor
          // gone quiet (signalk-server's staleness check) or one with
          // nothing to report (a sounder without a bottom). The last
          // number would read as current.
          if (r.is_null) {
            lv_subject_set_float(s, kNoReading);
          } else if (r.ok) {
            lv_subject_set_float(s, r.f);
          }
          break;
        case SubjectKind::Int:
          // null as for a number: the device behind a switch is gone (a
          // timed-out path, a Zigbee device that went unavailable), and
          // its last state would read as current.
          if (r.is_null) {
            lv_subject_set_int(s, kNoReadingInt);
          } else if (r.ok) {
            lv_subject_set_int(s, int_reading(r.n));
          }
          break;
        case SubjectKind::Bool:
          lv_subject_set_int(s, (v == "true" || v == "1") ? 1 : 0);
          break;
        case SubjectKind::String: {
          // null is no text, as in the browser build; other non-string
          // values (numbers) are shown verbatim so a badly-typed binding
          // is at least visible. The quotes of a string are stripped.
          if (r.is_null) {
            lv_subject_copy_string(s, "");
            break;
          }
          std::string txt = v;
          if (txt.size() >= 2 && txt.front() == '"' && txt.back() == '"') {
            txt = txt.substr(1, txt.size() - 2);
            // minimal unescape (\" \\)
            std::string out;
            out.reserve(txt.size());
            for (size_t i = 0; i < txt.size(); i++) {
              if (txt[i] == '\\' && i + 1 < txt.size()) {
                out += txt[++i];
              } else {
                out += txt[i];
              }
            }
            txt = out;
          }
          lv_subject_copy_string(s, txt.c_str());
          break;
        }
      }
    });
  } else if (u->meta_json) {
    // The meta object {units, description, zones, ...}, parsed here so the
    // freshness mark sees its real fields, then handed to ZoneRegistry.
    auto doc = std::make_shared<JsonDocument>();
    if (deserializeJson(*doc, u->meta_json) != DeserializationError::Ok) return;
    if (doc->as<JsonObjectConst>().isNull()) return;
    // Zones from the stream, an empty array (a clear) included, are newer
    // than a REST meta whose GET started earlier. Meta without them leaves
    // the mark alone.
    if ((*doc)["zones"].is<JsonArrayConst>()) entry->zones_rx_us = rx_us;
    if (!(*doc)["updateContract"].isNull()) entry->policy_rx_us[0] = rx_us;
    if (!(*doc)["timeout"].isNull()) entry->policy_rx_us[1] = rx_us;
    std::string p(u->path);
    cockpit_hal::ui::post([entry, gen, p, doc, rx_us]() {
      if (entry->sub_gen != gen) return;
      // Zones from a REST GET that started after this arrived were applied
      // while it waited in the queue; only its description still counts.
      if (entry->zones_req_us > rx_us) doc->remove("zones");
      if (entry->policy_req_us[0] > rx_us) doc->remove("updateContract");
      if (entry->policy_req_us[1] > rx_us) doc->remove("timeout");
      zones().apply_meta(p, doc->as<JsonObjectConst>());
    });
  }
}

// Widget binds that start with '@' are local action sentinels
// ("@brightness"): the panel feeds the subject itself, so there is
// nothing to subscribe to on the server.
bool is_local_sentinel(const std::string& path) {
  return !path.empty() && path[0] == '@';
}

}  // namespace

lv_subject_t* SubjectRegistry::get_or_create(const std::string& path,
                                             SubjectKind kind) {
  return create(path, path, "", kind);
}

lv_subject_t* SubjectRegistry::get_or_create_field(const std::string& path,
                                                   const std::string& field) {
  return create(field_key(path, field), path, field, SubjectKind::Float);
}

lv_subject_t* SubjectRegistry::create(const std::string& path,
                                      const std::string& sk_path,
                                      const std::string& field,
                                      SubjectKind kind) {
  auto it = map_.find(path);
  if (it != map_.end()) {
    if (it->second.entry->kind != kind) {
      ESP_LOGW(TAG, "kind conflict on %s: existing=%d wanted=%d",
               path.c_str(), (int)it->second.entry->kind, (int)kind);
      return nullptr;
    }
    return it->second.entry->subject;
  }

  auto entry = std::make_unique<SubjectEntry>();
  entry->path = path;
  entry->kind = kind;
  entry->sk_path = sk_path;
  entry->field = field;
  entry->str_buf[0] = '\0';
  entry->str_prev[0] = '\0';

  // lv_subject_create() allocates the subject inside LVGL and returns it;
  // the deprecated lv_subject_init_* family initialised one the caller owned.
  // Safe to adopt here precisely because nothing destroys a subject: the
  // registry keeps them all for the device lifetime and subscribe_only() only
  // ends their subscriptions, so there is no free path that could leak an
  // LVGL list entry.
  //
  // A string subject is created WITHOUT storage (LVGL's init_string is called
  // with a null buffer), so its buffers are attached separately. They stay in
  // SubjectEntry: the value must outlive any single update, and
  // lv_subject_set_string_buffer_static() takes memory the caller keeps.
  switch (kind) {
    case SubjectKind::Float:
      entry->subject = lv_subject_create(LV_SUBJECT_TYPE_FLOAT);
      break;
    case SubjectKind::Int:
    case SubjectKind::Bool:
      entry->subject = lv_subject_create(LV_SUBJECT_TYPE_INT);
      break;
    case SubjectKind::String:
      entry->subject = lv_subject_create(LV_SUBJECT_TYPE_STRING);
      if (entry->subject != nullptr) {
        lv_subject_set_string_buffer_static(entry->subject, entry->str_buf,
                                            entry->str_prev,
                                            sizeof(entry->str_buf));
      }
      break;
  }
  if (entry->subject == nullptr) {
    // Out of LVGL memory, or a type this build disabled (LV_USE_FLOAT). A null
    // subject would be dereferenced by every observer that binds to it, so
    // refuse the path instead of registering a landmine.
    ESP_LOGE(TAG, "lv_subject_create failed for %s (kind=%d)", path.c_str(),
             (int)kind);
    return nullptr;
  }
  if (kind == SubjectKind::Float) lv_subject_set_float(entry->subject, kNoReading);
  if (kind == SubjectKind::Int) lv_subject_set_int(entry->subject, kNoReadingInt);

  // Subscribed by subscribe_only() once the layout is on screen, not here:
  // a build creates the subjects of every page.
  Slot slot;
  slot.entry = std::move(entry);

  lv_subject_t* sub = slot.entry->subject;
  map_.emplace(path, std::move(slot));
  ESP_LOGI(TAG, "created subject for %s (kind=%d)", path.c_str(), (int)kind);

  return sub;
}

lv_subject_t* SubjectRegistry::lookup(const std::string& path) const {
  auto it = map_.find(path);
  if (it == map_.end()) return nullptr;
  return it->second.entry->subject;
}

bool SubjectRegistry::set_local(const std::string& path, double value) {
  auto it = map_.find(path);
  if (it == map_.end() || !std::isfinite(value)) return false;
  SubjectEntry* e = it->second.entry.get();
  if (!e->field.empty() || e->kind == SubjectKind::String) return false;
  e->local_rx_us = stream_clock_us();
  if (e->kind == SubjectKind::Float) {
    lv_subject_set_float(e->subject, (float)value);
  } else if (e->kind == SubjectKind::Int) {
    lv_subject_set_int(e->subject, int_reading(value));
  } else {
    lv_subject_set_int(e->subject, value != 0 ? 1 : 0);
  }
  return true;
}

std::optional<SubjectKind> SubjectRegistry::kind_of(
    const std::string& path) const {
  auto it = map_.find(path);
  if (it == map_.end()) return std::nullopt;
  return it->second.entry->kind;
}

bool SubjectRegistry::accept_seed(const std::string& path, int64_t requested_us) {
  auto it = map_.find(path);
  if (it == map_.end() || stream_lost_) return false;
  SubjectEntry& e = *it->second.entry;
  // A number and a switch state can show that they have none; a bool
  // without the seed would show off, which is no truer than the seed.
  if (it->second.sub_failed &&
      (e.kind == SubjectKind::Float || e.kind == SubjectKind::Int)) {
    return false;
  }
  // A bus value (set_local) after the GET started is newer as well.
  if (e.stream_rx_us > requested_us || e.local_rx_us > requested_us ||
      e.seed_req_us > requested_us) {
    return false;
  }
  e.seed_req_us = requested_us;
  return true;
}

bool SubjectRegistry::accept_zones(const std::string& path,
                                   int64_t requested_us) {
  auto it = map_.find(path);
  if (it == map_.end()) return true;
  SubjectEntry& e = *it->second.entry;
  if (e.zones_rx_us > requested_us || e.zones_req_us > requested_us) return false;
  e.zones_req_us = requested_us;
  return true;
}

bool SubjectRegistry::accept_policy(const std::string& path, int field,
                                    int64_t requested_us) {
  auto it = map_.find(path);
  if (it == map_.end() || field < 0 || field > 1) return true;
  SubjectEntry& e = *it->second.entry;
  if (e.policy_rx_us[field] > requested_us ||
      e.policy_req_us[field] > requested_us) {
    return false;
  }
  e.policy_req_us[field] = requested_us;
  return true;
}

int64_t SubjectRegistry::stream_rx_us(const std::string& path) const {
  auto it = map_.find(path);
  if (it == map_.end()) return 0;
  const SubjectEntry& e = *it->second.entry;
  return std::max(e.stream_rx_us.load(), e.local_rx_us);
}

int64_t SubjectRegistry::server_rx_us(const std::string& path) const {
  auto it = map_.find(path);
  return it == map_.end() ? 0 : it->second.entry->stream_rx_us.load();
}

std::vector<std::string> SubjectRegistry::paths() const {
  std::vector<std::string> out;
  out.reserve(map_.size());
  for (auto& kv : map_) out.push_back(kv.first);
  return out;
}

void SubjectRegistry::subscribe_only(const std::set<std::string>& keys) {
  // Ended first: espOS holds a fixed number of subscriptions, and the page
  // shown next may need the ones the last page held.
  for (auto& kv : map_) {
    if (keys.count(kv.first) != 0) continue;
    if (kv.second.sub_handle > 0) end_subscription(kv.second);
    // Off screen, a seed may fill it again for the next time it is shown.
    kv.second.sub_failed = false;
  }
  unsigned wanted = 0, failed = 0;
  int first_err = 0;
  const std::string* first_failed = nullptr;
  for (const std::string& key : keys) {
    // A panel-local sentinel ("@brightness") is fed by the panel itself:
    // the server has no such path.
    auto it = map_.find(key);
    if (it == map_.end() || is_local_sentinel(key)) continue;
    Slot& slot = it->second;
    ++wanted;
    if (slot.sub_handle > 0) continue;
    if (!try_subscribe(slot) && failed++ == 0) {
      first_err = slot.sub_handle;
      first_failed = &key;
    }
  }
  if (failed > 0) {
    ESP_LOGW(TAG, "%u of %u paths on screen not subscribed (%d), first %s",
             failed, wanted, first_err, first_failed->c_str());
  }
}

bool SubjectRegistry::try_subscribe(Slot& slot) {
  slot.sub_handle = subscribe(slot);
  slot.sub_failed = slot.sub_handle <= 0;
  if (!slot.sub_failed) return true;
  // Whatever it holds is from an earlier visit or a REST seed, and nothing
  // updates it now; shown as a reading it would pass for current. A number
  // or a switch state has a value for none, as when the stream is lost, and
  // a text is empty, as for a null; a bool has neither.
  lv_subject_t* s = slot.entry->subject;
  if (slot.entry->kind == SubjectKind::Float || slot.entry->kind == SubjectKind::Int) {
    clear_reading(s);
  } else if (slot.entry->kind == SubjectKind::String) {
    const char* txt = lv_subject_get_string(s);
    if (txt && *txt) lv_subject_copy_string(s, "");
  }
  return false;
}

void SubjectRegistry::retry_unsubscribed() {
  unsigned left = 0;
  for (auto& kv : map_) {
    if (kv.second.sub_failed && !try_subscribe(kv.second)) ++left;
  }
  if (left > 0) ESP_LOGW(TAG, "%u paths on screen still not subscribed", left);
}

void SubjectRegistry::end_subscription(Slot& slot) {
  espos_sk_unsubscribe(slot.sub_handle);
  slot.sub_handle = 0;
  ++slot.entry->sub_gen;
  if (slot.live_ctx) {
    slot.live_ctx->ended_us = esp_timer_get_time();
    slot.live_ctx = nullptr;
  }
  // Its value goes stale from here; a later REST seed may replace it again,
  // but only one whose GET starts after this: an answer still on its way
  // belongs to the old subscription. The zones keep their marks, as the
  // zones themselves stay. Subscribed again, the path gets the server's
  // last value at once.
  slot.entry->stream_rx_us = 0;
  slot.entry->local_rx_us = 0;
  slot.entry->seed_req_us = esp_timer_get_time();
}

int SubjectRegistry::subscribe(Slot& slot) {
  const int64_t now = esp_timer_get_time();
  SubCtx* ctx = nullptr;
  for (auto& c : slot.ctxs) {
    if (c->ended_us != 0 && now - c->ended_us >= kCtxReuseUs) {
      ctx = c.get();
      break;
    }
  }
  if (!ctx) {
    slot.ctxs.push_back(std::make_unique<SubCtx>());
    ctx = slot.ctxs.back().get();
  }
  ctx->entry = slot.entry.get();
  ctx->gen = slot.entry->sub_gen.load();
  ctx->ended_us = 0;
  const int handle =
      espos_sk_subscribe(slot.entry->sk_path.c_str(), kListenPeriodMs,
                         on_update, ctx);
  if (handle > 0) {
    slot.live_ctx = ctx;
  } else {
    // No callback can hold it: free to use at once.
    ctx->ended_us = now - kCtxReuseUs;
  }
  return handle;
}

SubjectRegistry& registry() {
  static SubjectRegistry r;
  return r;
}

}  // namespace jlp
