#pragma once

#include "esp_timer.h"
#include "lvgl.h"
#include <atomic>
#include <cfloat>
#include <cstdint>
#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace jlp {

enum class SubjectKind { Float, Int, Bool, String };

// A float subject's value until its first reading, so a widget can show a
// dash instead of a made-up 0 (or -273 °C under a Kelvin offset). LVGL
// clamps a float subject to its range, which would turn NaN into the
// maximum, so the maximum itself is the mark.
inline constexpr float kNoReading = FLT_MAX;
inline bool has_reading(float v) { return v < kNoReading && !std::isnan(v); }
// The same for an Int subject (a switch state, a flag): 0 would read as
// "off", which a toggle or a lamp must not claim for a device that does not
// answer. A delta or seed that would land on it is clamped one above.
inline constexpr int32_t kNoReadingInt = INT32_MIN;
inline bool has_reading_int(int32_t v) { return v != kNoReadingInt; }
// A number read for an Int subject, cut toward zero and kept off the mark.
inline int32_t int_reading(double n) {
  if (!(n > (double)INT32_MIN)) return INT32_MIN + 1;
  if (n >= (double)INT32_MAX) return INT32_MAX;
  return static_cast<int32_t>(n);
}
// Whether a subject holds a reading, whatever its kind; a text always does.
inline bool subject_has_reading(lv_subject_t* s) {
  if (s == nullptr) return false;
  if (s->type == LV_SUBJECT_TYPE_FLOAT) return has_reading(lv_subject_get_float(s));
  if (s->type == LV_SUBJECT_TYPE_INT) return has_reading_int(lv_subject_get_int(s));
  return true;
}
// Back to no reading: a dash for a number, grey for a switch. A text is
// left alone. True when it held one.
inline bool clear_reading(lv_subject_t* s) {
  if (!subject_has_reading(s)) return false;
  if (s->type == LV_SUBJECT_TYPE_FLOAT) {
    lv_subject_set_float(s, kNoReading);
    return true;
  }
  if (s->type == LV_SUBJECT_TYPE_INT) {
    lv_subject_set_int(s, kNoReadingInt);
    return true;
  }
  return false;
}

// The clock of stream_rx_us(), for whoever compares against it (the
// layout player's stale check). The browser build answers it too.
inline int64_t stream_clock_us() { return esp_timer_get_time(); }

struct SubjectEntry {
  std::string path;
  SubjectKind kind;
  // What the subscription asks the server for. The bind itself, except for
  // a field subject (get_or_create_field), which reads one member of an
  // object value: "navigation.attitude#roll" subscribes
  // "navigation.attitude" and reads `field` ("roll") from each delta.
  std::string sk_path;
  std::string field;
  // Owned by LVGL, not by this struct: lv_subject_create() allocates into an
  // LVGL-internal list and returns a pointer. Never deleted, which is correct
  // here rather than a leak -- every subject is kept for the device lifetime,
  // subscribed or not (widgets of the previous layout may still be observing
  // one while the swap animates), and the registry itself is a function-local
  // static. Nothing in this file destroys a SubjectEntry.
  lv_subject_t* subject = nullptr;
  // String storage (only used when kind == String). Stays here and is handed
  // to LVGL with lv_subject_set_string_buffer_static(), because a subject
  // created for LV_SUBJECT_TYPE_STRING has no buffer of its own.
  char str_buf[64];
  char str_prev[64];
  // esp_timer time (us) at which the stream task received the last delta
  // (null included) for this path, 0 for none since it was (re)subscribed.
  // zone_fetch skips its REST seed when this is later than the moment its
  // GET started. Written on the stream task when the delta arrives, before
  // it hops to the UI task, so a seed applied in between already sees it.
  std::atomic<int64_t> stream_rx_us{0};
  // When set_local() last wrote a value the server did not send (UI task).
  // Kept apart from stream_rx_us, which stays the server's alone.
  int64_t local_rx_us = 0;
  // The same for the last stream meta that carried zones: an older REST
  // meta must not replace them. A meta without zones does not count.
  std::atomic<int64_t> zones_rx_us{0};
  // When the GET of the REST zones last applied started, 0 for none. UI
  // task only.
  int64_t zones_req_us = 0;
  // The same two for each staleness field, [0] updateContract and [1]
  // timeout: the server sends meta in parts, so one may be newer than the
  // other.
  std::atomic<int64_t> policy_rx_us[2] = {0, 0};
  int64_t policy_req_us[2] = {0, 0};
  // When the GET of the last applied REST seed started, 0 for none. Two
  // fetches can overlap (boot layout and stream up); the older answer must
  // not replace the newer one. UI task only.
  int64_t seed_req_us = 0;
  // Counts the subscriptions ended for this path. espos_sk_unsubscribe()
  // does not wait for a callback the stream task has already picked, so a
  // callback of an ended subscription can still run, even after a later
  // layout subscribed the path again; it carries the count of its own
  // subscription and is ignored when that is no longer this one. Written
  // on the UI task.
  std::atomic<uint32_t> sub_gen{0};
};

// The registry key of a field subject: "<path>#<field>". '#' never
// appears in a Signal K path, so no layout bind names one by accident.
inline std::string field_key(const std::string& path, const std::string& field) {
  return path + "#" + field;
}
// Splits a field key into its path and field; false for a plain path.
inline bool split_field_key(const std::string& key, std::string* path,
                            std::string* field) {
  const size_t at = key.find('#');
  if (at == std::string::npos) return false;
  *path = key.substr(0, at);
  *field = key.substr(at + 1);
  return true;
}

// What an espOS subscription's callback gets: the entry, and the entry's
// sub_gen when the subscription was made.
struct SubCtx {
  SubjectEntry* entry = nullptr;
  std::atomic<uint32_t> gen{0};
  // When its subscription ended, 0 while it runs. UI task only.
  int64_t ended_us = 0;
};

// Maps a widget bind -> lv_subject_t. Subjects are created lazily by
// widget builders during a layout build. A SignalK path has an espOS
// subscription, which streams its values (and meta) in, while
// subscribe_only() names it; a panel-local sentinel (a bind starting with
// '@', such as "@brightness") gets a subject the panel feeds itself and no
// subscription.
//
// Threading: all calls happen on the UI thread. No mutex.
class SubjectRegistry {
 public:
  // Returns the subject for `path`, creating it on first call. nullptr if
  // `path` exists with a different kind. A path starting with '@' is a
  // panel-local sentinel: it gets a subject the panel feeds itself and no
  // SignalK subscription.
  lv_subject_t* get_or_create(const std::string& path, SubjectKind kind);
  // A float subject for one member of an object-valued path, such as the
  // roll in navigation.attitude ({roll, pitch, yaw}). Registered under
  // field_key(path, field), which is also what live_paths takes, and
  // subscribes <path>. Widgets that own a fixed path family use it; a
  // layout bind is always a leaf.
  lv_subject_t* get_or_create_field(const std::string& path,
                                    const std::string& field);

  lv_subject_t* lookup(const std::string& path) const;
  /** Kind of the subject registered for `path`, or nullopt if the
   *  path isn't registered. Used by the zone-fetch path to drive
   *  the right typed setter when seeding a freshly-bound subject
   *  with SK's REST-fetched initial value. */
  std::optional<SubjectKind> kind_of(const std::string& path) const;
  /** When `path` last got a value (esp_timer us): a stream delta, or a
   *  set_local() one, so the layout's stale check keeps a value the bus
   *  refreshes. 0 if none since it was (re)subscribed or the path is
   *  unknown. */
  int64_t stream_rx_us(const std::string& path) const;
  /** The same for stream deltas alone: whether the server has sent the
   *  path since a moment. */
  int64_t server_rx_us(const std::string& path) const;
  /** Whether a REST seed whose GET started at `requested_us` may be
   *  applied: not when a stream delta or an applied seed for the path is
   *  newer, nor while the stream is lost (set_stream_lost), nor for a
   *  float or int path on screen without a subscription (subscribe_only).
   *  Records it as the applied seed when it may. False for an unknown
   *  path. UI task only. */
  bool accept_seed(const std::string& path, int64_t requested_us);
  /** While the stream is lost, the numbers stay dashes: a REST answer
   *  that comes in meanwhile is no current reading either. UI task only. */
  void set_stream_lost(bool lost) { stream_lost_ = lost; }
  /** A number for `path` that did not come from the server: the NMEA 2000
   *  bus while the server is away (n2k_failback). Float, Int and Bool
   *  subjects take it; false for a path not registered, a field key or
   *  another kind. UI task only. */
  bool set_local(const std::string& path, double value);
  /** Whether the zones of a REST meta whose GET started at `requested_us`
   *  may be applied: not when stream meta with zones arrived after that, or
   *  zones from a REST GET that started later were applied. Records them
   *  as applied when they may. True for a path not in the registry. UI
   *  task only. */
  bool accept_zones(const std::string& path, int64_t requested_us);
  /** accept_zones() for a REST meta's updateContract (`field` 0) or
   *  timeout (1). */
  bool accept_policy(const std::string& path, int field, int64_t requested_us);
  std::vector<std::string> paths() const;

  // Keeps an espOS subscription for exactly the registered paths in `keys`
  // (subjects are kept). The layout passes the binds on screen after every
  // swap and page change: espOS holds far fewer subscriptions than a large
  // layout has binds. A path on screen that gets none has no reading until
  // it does, so its widget shows a dash instead of an old value.
  void subscribe_only(const std::set<std::string>& keys);
  // Tries again the paths on screen that subscribe_only() found no
  // subscription for: other subscribers may have let theirs go since.
  void retry_unsubscribed();

 private:
  struct Slot {
    std::unique_ptr<SubjectEntry> entry;
    int sub_handle = 0;   // espos_sk subscription (0 = none)
    // The contexts of this path's subscriptions. One whose subscription
    // ended is not freed, as a late callback may still read it; it is
    // used again once none can (kCtxReuseUs), so these stay few.
    std::vector<std::unique_ptr<SubCtx>> ctxs;
    SubCtx* live_ctx = nullptr;  // the running subscription's
    // On screen but espOS had no subscription left for it. No REST seed
    // is taken meanwhile: nothing would keep it current.
    bool sub_failed = false;
  };
  lv_subject_t* create(const std::string& key, const std::string& sk_path,
                       const std::string& field, SubjectKind kind);
  static int subscribe(Slot& slot);
  static bool try_subscribe(Slot& slot);
  static void end_subscription(Slot& slot);
  std::unordered_map<std::string, Slot> map_;
  bool stream_lost_ = false;
};

SubjectRegistry& registry();

}  // namespace jlp
