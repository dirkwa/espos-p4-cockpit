// SPDX-License-Identifier: Apache-2.0
#include "n2k_failback.h"

#include "sdkconfig.h"

#if CONFIG_COCKPIT_HAS_N2K && CONFIG_ESPOS_N2K_NODE

#include <atomic>
#include <cmath>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include "cockpit_hal/ui.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "espos_n2k/candump_tcp_server.h"
#include "espos_n2k/node.h"
#include "espos_n2k/signalk_values.h"
#include "espos_n2k/switch_banks.h"
#include "jlp/status_overlay.h"
#include "jlp/subject_registry.h"

static const char* TAG = "jlp.n2kfb";

namespace jlp::n2k_failback {

namespace {

// Short enough that a switch's own status report, the only echo a toggle
// takes, lands well inside its 500 ms reconcile; each flush is one pass over
// what changed.
constexpr uint32_t kFlushMs = 100;
// The bound paths the node task looks for, read again this often so a layout
// pushed or a page shown during the outage is fed as well.
constexpr uint32_t kWantedEvery = 10;  // flushes
// A value the bus stopped sending (a device switched off) goes back to a
// dash rather than reading as current. Well above the slowest periodic PGN
// here (127501 every 15 s at most on the devices known).
constexpr uint32_t kBusStaleMs = 30000;
// How often the node task may ask an unknown bank device who it is.
constexpr uint32_t kClaimCheckMs = 1000;
// Bounds what waits for the next flush if the bus carries many instances.
constexpr size_t kMaxPending = 256;

// For the PGN lists the node answers with (126464).
const unsigned long kTxPgns[] = {59904, 126208, 127502, 0};
const unsigned long kRxPgns[] = {60928, 127488, 127489, 127501, 127505, 127506, 127508, 0};

espos_n2k::Node* s_node = nullptr;  // set before the node task runs
std::atomic<bool> s_started{false};
espos_n2k::SwitchBanks s_banks;
std::atomic<bool> s_active{false};
uint32_t s_last_claim_ms = 0;  // node task

// Between the node task, which fills them, and the UI task.
std::mutex s_mu;
std::unordered_set<std::string> s_wanted;
std::unordered_map<std::string, double> s_pending;

// UI task.
uint32_t s_flush_timer = 0;
uint32_t s_flushes = 0;
int64_t s_active_since_us = 0;
// Path -> when the bus last set it, as stream_rx_us() then read: a later
// mark there is the server's.
std::unordered_map<std::string, int64_t> s_fed;

uint32_t now_ms() { return (uint32_t)(esp_timer_get_time() / 1000); }

void on_message(const tN2kMsg& msg) {
  const uint32_t now = now_ms();
  // Always, not only during an outage: which device holds a bank and who made
  // it must be known before the first switch is tapped without a server.
  s_banks.observe(msg, now);
  if (now - s_last_claim_ms >= kClaimCheckMs) {
    s_last_claim_ms = now;
    tN2kMsg req;
    if (s_banks.take_claim_request(now, &req)) s_node->send(req);
  }
  if (!s_active.load(std::memory_order_relaxed)) return;
  std::lock_guard<std::mutex> lock(s_mu);
  if (s_wanted.empty()) return;
  espos_n2k::to_signalk(msg, [](const char* path, double v) {
    std::string p(path);
    if (!s_wanted.count(p)) return;
    if (s_pending.size() >= kMaxPending && !s_pending.count(p)) return;
    s_pending[std::move(p)] = v;
  });
}

void refresh_wanted() {
  std::unordered_set<std::string> wanted;
  for (const std::string& key : registry().paths()) {
    if (!key.empty() && key[0] != '@') wanted.insert(key);
  }
  std::lock_guard<std::mutex> lock(s_mu);
  s_wanted.swap(wanted);
}

void flush() {
  if (!s_active.load()) return;
  if (++s_flushes % kWantedEvery == 0) refresh_wanted();
  std::unordered_map<std::string, double> got;
  {
    std::lock_guard<std::mutex> lock(s_mu);
    got.swap(s_pending);
  }
  SubjectRegistry& reg = registry();
  for (const auto& [path, v] : got) {
    // The server is back for this path, ahead of the connect event that
    // ends the failback: its value is the one to keep.
    auto fed = s_fed.find(path);
    const int64_t ours = fed != s_fed.end() ? fed->second : s_active_since_us;
    if (reg.stream_rx_us(path) > ours) continue;
    if (reg.set_local(path, v)) s_fed[path] = reg.stream_rx_us(path);
  }
  const int64_t now_us = esp_timer_get_time();
  for (auto it = s_fed.begin(); it != s_fed.end();) {
    if (now_us - it->second >= (int64_t)kBusStaleMs * 1000) {
      clear_reading(reg.lookup(it->first));
      it = s_fed.erase(it);
    } else {
      ++it;
    }
  }
}

}  // namespace

void start(espos_n2k::TwaiReceiver* rx, espos_n2k::TwaiTransmitter* tx,
           espos_n2k::CandumpTcpServer* candump) {
  if (s_node) return;
  espos_n2k::NodeConfig cfg;
  // Display / Display (class 120, function 130): what an MFD lists it as.
  cfg.device_class = 120;
  cfg.device_function = 130;
  cfg.model_id = "espOS P4 Cockpit";
  cfg.transmit_pgns = kTxPgns;
  cfg.receive_pgns = kRxPgns;
  static espos_n2k::Node node(rx, tx, cfg);
  s_node = &node;
  node.add_listener(on_message);
  esp_err_t err = node.start();
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "node not started: %s", esp_err_to_name(err));
    return;
  }
  s_started.store(true);
  if (candump) candump->set_tx_filter(node.tx_filter());
  ESP_LOGI(TAG, "on the bus for the failback");
}

void set_active(bool on) {
  if (!s_started.load() || on == s_active.load()) return;
  if (on) {
    s_active_since_us = esp_timer_get_time();
    s_flushes = 0;
    refresh_wanted();
    s_active.store(true);
    s_flush_timer = cockpit_hal::ui::every(kFlushMs, flush);
    overlay().set_sk_failback(true);
    ESP_LOGW(TAG, "Signal K lost: values and switching from the bus");
    return;
  }
  s_active.store(false);
  if (s_flush_timer) cockpit_hal::ui::cancel(s_flush_timer);
  s_flush_timer = 0;
  {
    std::lock_guard<std::mutex> lock(s_mu);
    s_wanted.clear();
    s_pending.clear();
  }
  // What the bus put on screen goes, unless the server has sent the path
  // since: it resends every subscribed path's last value on a connect, and
  // a path it does not have must not keep a bus value nobody refreshes.
  SubjectRegistry& reg = registry();
  for (const auto& [path, ours] : s_fed) {
    if (reg.stream_rx_us(path) <= ours) clear_reading(reg.lookup(path));
  }
  s_fed.clear();
  overlay().set_sk_failback(false);
  ESP_LOGI(TAG, "Signal K back: bus values dropped");
}

bool active() { return s_active.load(); }

bool put(const std::string& path, double value) {
  if (!s_active.load()) return false;
  uint8_t bank = 0, channel = 0;
  if (!espos_n2k::parse_switch_path(path.c_str(), &bank, &channel)) return false;
  const bool on = std::isfinite(value) && value != 0;
  const size_t n = s_banks.commands(bank, channel, on, now_ms(), [](const tN2kMsg& m) {
    if (!s_node->send(m)) ESP_LOGW(TAG, "PGN %lu not queued", (unsigned long)m.PGN);
  });
  if (n == 0) {
    ESP_LOGW(TAG, "bank %u: no device on the bus reports it, %s not sent", (unsigned)bank,
             path.c_str());
  } else {
    ESP_LOGI(TAG, "bank %u channel %u %s: %u message(s)", (unsigned)bank, (unsigned)channel,
             on ? "on" : "off", (unsigned)n);
  }
  return true;
}

}  // namespace jlp::n2k_failback

#else

namespace jlp::n2k_failback {

void start(espos_n2k::TwaiReceiver*, espos_n2k::TwaiTransmitter*, espos_n2k::CandumpTcpServer*) {}
void set_active(bool) {}
bool active() { return false; }
bool put(const std::string&, double) { return false; }

}  // namespace jlp::n2k_failback

#endif
