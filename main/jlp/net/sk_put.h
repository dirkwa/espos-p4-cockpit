#pragma once

#include <functional>
#include <string>
#include <vector>

namespace jlp {

// Typed helpers over espos_sk_put(): each serialises the value to JSON
// and logs the server's answer. espos_sk_put is thread-safe, so they
// are callable from any task.
void put_bool(const std::string& path, bool value);
void put_int(const std::string& path, int value);
void put_float(const std::string& path, float value);
void put_string(const std::string& path, const std::string& value);

// PUT an explicit JSON null to `path`. Used by button widgets whose
// value is null — e.g. raising an anchor by clearing
// navigation.anchor.position.
void put_null(const std::string& path);

// PUT a position object {latitude, longitude} to `path` — used to drop
// the anchor at the boat's current fix (navigation.anchor.position).
void put_position(const std::string& path, double latitude,
                  double longitude);

/** PUT a notification ACK to `notifications.<path_after_prefix>`.
 *  Sends the SK convention `{value: {state: "normal", method: [],
 *  message: ""}}`. Called by the alert overlay when the operator
 *  taps ACK on a pending notification. Returns false when the delta
 *  could not be sent (stream down, send refused): no echo will come. */
bool put_notification_ack(const std::string& path_after_prefix);

struct ApiOpts {
  // Leaves from a worker of its own and cancels everything waiting or
  // still between its steps, unanswered: taking the helm back must not
  // wait behind course changes, not even one still on the wire. A request
  // made while it is out waits for its answer, so it cannot overtake it,
  // and one already waiting for an espOS HTTP slot is withdrawn unsent.
  // Takes espOS's urgent slot when the shared ones are busy.
  bool urgent = false;
  // Dropped unsent when it waited longer than this; 0 never. A course
  // change that arrives a minute after the tap turns the boat unasked.
  uint32_t max_age_ms = 0;
};

/** One call of a sequence: `method` "PUT" or "POST", `path` absolute
 *  ("/signalk/v2/api/..."), `json` the body or empty for none. */
struct ApiStep {
  const char* method;
  std::string path;
  std::string json;
};

/** Requests to a Signal K REST API that has no PUT-to-path form, such as
 *  the v2 autopilot API. The steps leave in order from one worker task,
 *  never from the caller's, and stop at the first that fails. In a
 *  sequence of more than one, `/autopilots/_default/` is resolved to the
 *  pilot's id once, so every step reaches the same pilot. `done`, when
 *  given, runs on the UI task with whether every step answered 2xx; a
 *  request dropped for its age answers false, one an urgent request
 *  cancelled never answers. */
void api_request(std::vector<ApiStep> steps,
                 std::function<void(bool ok)> done = nullptr,
                 ApiOpts opts = {});

inline void api_request(const char* method, const std::string& path,
                        const std::string& json,
                        std::function<void(bool ok)> done = nullptr,
                        ApiOpts opts = {}) {
  api_request(std::vector<ApiStep>{{method, path, json}}, std::move(done),
              opts);
}

}  // namespace jlp
