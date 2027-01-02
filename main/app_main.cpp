/* SPDX-License-Identifier: Apache-2.0
 *
 * espos-p4-cockpit — application entry.
 *
 * espOS provides WiFi, config store + web UI, SignalK discovery/token/
 * stream (in and out) and REST client, mDNS, logs, core dump, signed OTA
 * and the device watchdog policy (lowMemory, taskStalled, netDown,
 * skLinkStalled). This file wires the panel on top: display + LVGL
 * (cockpit_hal), the speaker/mics and the voice satellite, the JSON Layout
 * Player (jlp/) with its layout push API on the espOS httpd, the NMEA 2000
 * gateway and the status/alert overlays.
 */
#include <cstring>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "cockpit_hal/ui.h"
#include "cockpit_hal/board.h"
#include "soc/soc_caps.h"
#if CONFIG_COCKPIT_HAS_AUDIO
#include "cockpit_hal/waveshare_audio.h"
#endif
#include "espos.h"
#include "espos_cfg_keys.h"
#include "espos_config.h"
#include "espos_event.h"
#include "espos_health.h"
#include "espos_mdns.h"
#if CONFIG_COCKPIT_HAS_N2K
#include "espos_n2k/candump_tcp_server.h"
#include "espos_n2k/twai_receiver.h"
#include "espos_n2k_api.h"
#include "espos_n2k/twai_transmitter.h"
#endif
#include "espos_sk.h"
#include "espos_voice/wyoming_satellite.h"
#include "espos_wifi.h"

#include "jlp/alert_overlay.h"
#include "jlp/audio/chime.h"
#include "jlp/audio/voice_control.h"
#include "jlp/features.h"
#ifdef CONFIG_BT_BLUEDROID_ENABLED
#include "espos_ble.h"
#endif
#include "jlp/default_layout.h"
#include "jlp/layout/crash_guard.h"
#include "jlp/idle_dimmer.h"
#include "jlp/layout/layout_manager.h"
#include "jlp/layout/store.h"
#include "jlp/mic_overlay.h"
#include "jlp/net/chart_source.h"
#include "jlp/net/http_api.h"
#include "jlp/net/layout_fetch.h"
#include "jlp/net/n2k_failback.h"
#include "jlp/net/screen_path.h"
#include "jlp/net/sk_put.h"
#include "jlp/net/wake_discover.h"
#include "jlp/net/zone_fetch.h"
#include "jlp/notifications_registry.h"
#include "jlp/settings_overlay.h"
#include "jlp/setup_overlay.h"
#include "jlp/status_overlay.h"
#include "jlp/subject_registry.h"
#include "jlp/sun_state.h"
#include "jlp/theme.h"
#include "jlp/wake_overlay.h"
#include "jlp/zone_registry.h"

static const char* TAG = "cockpit";

namespace {

// ---- SignalK stream state → overlay ------------------------------------
// Driven by espOS events. The handler below runs on the default event-loop
// task and only posts to the UI task; everything here is UI-task state.
// The boot-time layout fetch and zone seed fire once, on the first connect.
bool s_boot_fetch_done = false;
bool s_sk_connected = false;
// Set by forget_readings() until the stream is back: the boot check must not
// forget them a second time, over what the failback has fed in since.
bool s_readings_forgotten = false;
#if CONFIG_COCKPIT_HAS_N2K
espos_n2k::TwaiReceiver* s_n2k_rx = nullptr;
espos_n2k::CandumpTcpServer* s_n2k_server = nullptr;
#endif
// Set once the satellite exists, so the first SignalK connect can hand it
// to wake discovery.
espos_voice::WyomingSatellite* s_wyoming_sat = nullptr;
// True when cockpit.wake_host names a wake server explicitly; discovery then
// stays out of the way.
bool s_wake_configured = false;

// Discovery asks the SignalK server, so it waits for the stream, and it is
// only worth asking while the layout wants the wake word. Called on a
// connect and when a layout turns the wake word on.
void discover_wake() {
  if (s_sk_connected && !s_wake_configured && jlp::voice().wake_wanted()) {
    jlp::wake_discover_start(s_wyoming_sat);
  }
}

void sk_stream_up() {
  s_sk_connected = true;
  s_readings_forgotten = false;
  jlp::n2k_failback::set_active(false);
  jlp::registry().set_stream_lost(false);
  // A page that was too full gets another try at the paths it lacked.
  jlp::registry().retry_unsubscribed();
  jlp::overlay().set_sk("ok");
  jlp::overlay().hide_sk_lost();
  // The server routes a PUT only to a connection it has seen publish the
  // path.
  jlp::screen_path_publish();
  espos_sk_server_t srv;
  if (espos_sk_get_server(&srv) == ESP_OK) jlp::overlay().set_sk_server(srv.host, srv.port);
  if (!s_boot_fetch_done) {
    s_boot_fetch_done = true;
    // Seed quiet paths (SK only sends deltas on change) and pull the boot
    // layout from applicationData, both against the server espOS selected.
    const auto& boot_paths = jlp::layout_manager().known_paths();
    if (!boot_paths.empty()) {
      jlp::zone_fetch_for_paths(std::vector<std::string>(boot_paths.begin(), boot_paths.end()));
    }
    jlp::layout_fetch_async_apply();
  }
  // An explicit cockpit.wake_host wins over whatever the server advertises.
  discover_wake();
}

// How long the stream may be down before the numbers on screen are taken
// as gone. A reconnect within it (a WiFi roam, a server restart) keeps
// them; the server sends every subscribed path's last value on the next
// connect either way.
constexpr uint32_t kStreamLostMs = 10000;
bool s_stream_lost_pending = false;
int64_t s_stream_down_us = 0;

// Every number and switch state back to no reading, which widgets show as
// a dash or grey: without the stream none of them is current any more, and
// a switch tapped now would command a state nobody can confirm.
void forget_readings() {
  s_readings_forgotten = true;
  jlp::SubjectRegistry& reg = jlp::registry();
  reg.set_stream_lost(true);
  for (const std::string& key : reg.paths()) {
    // A panel-local value ("@brightness") does not come from the server.
    if (key.empty() || key[0] == '@') continue;
    const auto kind = reg.kind_of(key);
    if (kind != jlp::SubjectKind::Float && kind != jlp::SubjectKind::Int) continue;
    jlp::clear_reading(reg.lookup(key));
  }
  // With the gateway on, the bus takes over until the server is back.
  jlp::n2k_failback::set_active(true);
}

// Waits out kStreamLostMs from the latest drop: a stream that came back
// and dropped again starts the wait over.
void check_stream_lost() {
  s_stream_lost_pending = false;
  if (s_sk_connected) return;
  const int64_t down_ms = (esp_timer_get_time() - s_stream_down_us) / 1000;
  if (down_ms >= kStreamLostMs) {
    forget_readings();
    return;
  }
  s_stream_lost_pending = true;
  cockpit_hal::ui::after(kStreamLostMs - (uint32_t)down_ms, check_stream_lost);
}

void sk_stream_down() {
  s_sk_connected = false;
  jlp::overlay().set_sk("down");
  jlp::overlay().show_sk_lost();
  s_stream_down_us = esp_timer_get_time();
  if (s_stream_lost_pending) return;
  s_stream_lost_pending = true;
  cockpit_hal::ui::after(kStreamLostMs, check_stream_lost);
}

// espOS reports a drop only of a stream that was up, so a panel that boots
// while the server is down would never leave the dashes. Long enough for a
// normal boot's discovery and connect not to flash the banner.
constexpr uint32_t kBootStreamWaitMs = 30000;

void check_boot_stream() {
  if (s_sk_connected || s_stream_lost_pending || s_readings_forgotten) return;
  jlp::overlay().show_sk_lost();
  forget_readings();
}

// Default event-loop task: copy nothing (these events carry no data the
// overlay needs), post, return. No LVGL here.
void on_espos_event(void*, esp_event_base_t, int32_t id, void*) {
  switch (id) {
    case ESPOS_EVENT_SK_STREAM_CONNECTED:
      cockpit_hal::ui::post(sk_stream_up);
      break;
    case ESPOS_EVENT_SK_STREAM_DISCONNECTED:
      cockpit_hal::ui::post(sk_stream_down);
      break;
    case ESPOS_EVENT_SK_TOKEN_APPROVED:
      // Approval precedes the first connect; once streaming, "ok" stands.
      cockpit_hal::ui::post([] {
        if (!s_sk_connected) jlp::overlay().set_sk("approved");
      });
      break;
    case ESPOS_EVENT_NETWORK_UP:
      cockpit_hal::ui::post([] {
        if (!s_sk_connected) jlp::overlay().set_sk("connecting");
      });
      break;
    case ESPOS_EVENT_NETWORK_DOWN:
      // The stream drops with the link and says "down" itself; this only
      // covers a panel that never got that far.
      cockpit_hal::ui::post([] {
        if (!s_sk_connected) jlp::overlay().set_sk("no network");
      });
      break;
    default:
      break;
  }
}

// 1 Hz on the UI task: the live figures on the status strip, and the one
// health condition that is the panel's to raise.
void poll_status_line() {
  espos_wifi_status_t w;
  if (espos_wifi_get_status(&w) == ESP_OK && w.sm.state == ESPOS_WIFI_ST_CONNECTED) {
    char buf[48];
    snprintf(buf, sizeof(buf), "%s %ddBm", w.sm.link.ssid, (int)w.rssi);
    jlp::overlay().set_wifi(buf);
  } else {
    jlp::overlay().set_wifi("down");
  }
  jlp::overlay().set_uptime_heap((uint32_t)(esp_timer_get_time() / 1000000), esp_get_free_heap_size());

#if CONFIG_COCKPIT_HAS_N2K
  const bool n2k_seen = s_n2k_rx && s_n2k_rx->ever_received();
  const int64_t rx_idle = n2k_seen ? s_n2k_rx->seconds_since_last_rx() : -1;
  jlp::overlay().set_n2k(rx_idle, s_n2k_server ? s_n2k_server->connected_clients() : 0);
  // A bus that talked and then fell silent is a wedged TWAI node, and a
  // restart is what recovers it — so the condition is fatal, and espOS's
  // policy counts the strikes (espos/docs/health.md). A bus that never spoke
  // is not a fault: the panel may run without N2K at all. Level-triggered
  // and idempotent, so re-reporting every second is the intended shape.
  const bool stalled = n2k_seen && rx_idle > 30;
  espos_health_report_ex("n2kBus", stalled ? ESPOS_HEALTH_ALARM : ESPOS_HEALTH_NORMAL,
                         stalled ? "no frames for 30 s" : "", ESPOS_HEALTH_F_REBOOT_ON_ALARM);
#endif
}

// cockpit.theme, the panel's own choice; it wins over the layout's.
jlp::theme::Mode configured_theme() {
  char v[8] = "auto";
  espos_config_get_str(ESPOS_CFG_NS_COCKPIT, ESPOS_CFG_COCKPIT_THEME, v, sizeof(v), nullptr);
  jlp::theme::Mode m = jlp::theme::Mode::Auto;
  jlp::theme::parse_mode(v, &m);
  return m;
}

// cockpit 1 -> 2 added the voice and n2k switches, which a new panel ships
// off. A panel that ran the earlier firmware has stamped version 1, and had
// both: it keeps them, so an update does not take its bus or its talk button
// away. A new panel has nothing stored and starts at 2 with both off.
esp_err_t cockpit_migrate_1_to_2(espos_config_migrate_ctx_t* ctx, void*) {
  const uint8_t on = 1;
  esp_err_t err = espos_config_migrate_set(ctx, ESPOS_CFG_COCKPIT_VOICE, ESPOS_CFG_TYPE_BOOL, &on, 1);
  if (err == ESP_OK) {
    err = espos_config_migrate_set(ctx, ESPOS_CFG_COCKPIT_N2K, ESPOS_CFG_TYPE_BOOL, &on, 1);
  }
  return err;
}

bool cockpit_flag(const char* key) {
  bool on = false;
  espos_config_get_bool(ESPOS_CFG_NS_COCKPIT, key, &on);
  return on;
}

// espos_start()'s before_network hook: everything the user should see and
// hear before the radio comes up. Runs on the main task after log + config.
esp_err_t panel_up(void*) {
  // ---- display + LVGL first: the panel shows something within a second
  static cockpit_hal::BoardDisplay display;
  static cockpit_hal::BoardTouch touch;
  cockpit_hal::ui::start(&display, &touch);
  // Chart tiles and AIS targets for `chart` widgets; idle until one asks.
  jlp::chart::start();
  {
    int32_t pct = 95;
    espos_config_get_i32(ESPOS_CFG_NS_COCKPIT, ESPOS_CFG_COCKPIT_BRIGHTNESS, &pct);
    display.set_brightness((uint8_t)pct);
    // The dimmer restores this value on every wake, so it has to know it;
    // otherwise its own default would undo the setting on the next touch.
    jlp::idle_dimmer().set_on_brightness((uint8_t)pct);
  }

  // Apply cockpit.brightness the moment it is written, rather than only at
  // the next boot: the setting is what a user reaches for when the panel is
  // too dim to read, and needing a reboot to see it makes it feel broken.
  espos_config_subscribe(
      [](const char* ns, const char* key, void*) {
#ifdef ESPOS_CFG_NS_BLE
        // The menu's BLE switch, set from the web UI; it takes a restart.
        if (strcmp(ns, ESPOS_CFG_NS_BLE) == 0 && strcmp(key, ESPOS_CFG_BLE_ENABLED) == 0) {
          cockpit_hal::ui::post([] { jlp::settings_overlay().restyle(); });
          return;
        }
#endif
        if (strcmp(ns, ESPOS_CFG_NS_COCKPIT) != 0) return;
        if (strcmp(key, ESPOS_CFG_COCKPIT_THEME) == 0) {
          const jlp::theme::Mode m = configured_theme();
          cockpit_hal::ui::post([m] {
            jlp::theme::g_panel_choice = m;
            jlp::layout_manager().refresh_theme();
            // refresh_theme() does nothing when the shown palette stays the
            // same (Auto on a day layout -> Day); the menu still has to
            // mark the new choice.
            jlp::settings_overlay().restyle();
          });
          return;
        }
        if (strcmp(key, ESPOS_CFG_COCKPIT_VOICE) == 0) {
          // Read when it runs: a menu write lands at once on the UI task and
          // must not be undone by an older remote write still queued.
          cockpit_hal::ui::post([] {
            jlp::voice().set_allowed(cockpit_flag(ESPOS_CFG_COCKPIT_VOICE));
            jlp::settings_overlay().restyle();
          });
          return;
        }
        if (strcmp(key, ESPOS_CFG_COCKPIT_N2K) == 0) {
          cockpit_hal::ui::post([] { jlp::settings_overlay().restyle(); });
          return;
        }
        if (strcmp(key, ESPOS_CFG_COCKPIT_BRIGHTNESS) != 0) return;
        int32_t pct = 95;
        espos_config_get_i32(ESPOS_CFG_NS_COCKPIT, ESPOS_CFG_COCKPIT_BRIGHTNESS, &pct);
        // Runs on the writer's task (the httpd handler), while the dimmer's
        // own 1 Hz poll runs on the ui task -- so hop over there rather than
        // touching its state from two tasks at once.
        const auto brightness = (uint8_t)pct;
        cockpit_hal::ui::post([brightness] { jlp::idle_dimmer().set_on_brightness(brightness); });
      },
      nullptr);

#if CONFIG_COCKPIT_HAS_AUDIO
  // Panel speaker + mics (ES8311 + NS4150B, ES7210). Same hardware on 7B
  // and 4B. Drives the alert chime and the voice satellite. Must come
  // after the touch HAL: the codecs share its I2C bus.
  static cockpit_hal::WaveshareAudio audio;
  audio.init();

  // Wyoming voice satellite (:10700): the boat's signalk-wyoming
  // orchestrator dials in, plays TTS through the speaker and captures the
  // mic (push-to-talk via the voice widget or the wake word). Wake runs
  // on-device (esp-sr WakeNet "Hi ESP" from the model partition) unless
  // cockpit.wake_host names a signalk-openwakeword server, in which case
  // the mic streams there and any custom-trained word works. It runs only
  // when the layout asks for it (`voice`, see jlp::VoiceControl).
  espos_voice::WyomingSatelliteConfig wy_cfg;
  // Set explicitly: espos_voice defaults to a generic "espos", and this is
  // the name the orchestrator and Home Assistant show for the device.
  wy_cfg.name = "cockpit";
  {
    char wake_host[64] = "";
    espos_config_get_str(ESPOS_CFG_NS_COCKPIT, ESPOS_CFG_COCKPIT_WAKE_HOST, wake_host, sizeof(wake_host), nullptr);
    char wake_word[32] = "";
    espos_config_get_str(ESPOS_CFG_NS_COCKPIT, ESPOS_CFG_COCKPIT_WAKE_WORD, wake_word, sizeof(wake_word), nullptr);
    if (wake_host[0]) {
      wy_cfg.on_device_wake = false;
      wy_cfg.wake_host = wake_host;
      wy_cfg.wake_port = 10400;
      if (wake_word[0]) wy_cfg.wake_words = {wake_word};
      // An explicit host is a deliberate choice -- a second wake server, or a
      // specific word. Discovery would overwrite it with the SK server and the
      // setting would silently do nothing.
      s_wake_configured = true;
    } else {
      wy_cfg.on_device_wake = true;
    }
  }
  wy_cfg.wake_input_gain = 6;   // mic quiet (~665 raw); x6 into WakeNet range
  wy_cfg.wake_threshold = 0.45f;
  // Fixed gain, not RMS normalisation: the normaliser is an AGC that lifts
  // quiet ambient toward the same target as speech, compressing the
  // speech-vs-silence contrast the orchestrator's energy gate endpoints on
  // (~1.5:1 at the gate; the mic's real ratio is ~4:1). The orchestrator's
  // adaptive floor handles absolute levels.
  wy_cfg.mic_stream_target_rms = 0;
  wy_cfg.mic_stream_gain = 8;
  // The cue tells the talker when the mic opens; without it they pause and
  // the endpointer closes on silence before the question begins. Safe with
  // the shared I2S bus: the orchestrator mutes the cue + 0.5 s before
  // endpointing, so the tone cannot seed its noise floor.
  wy_cfg.awake_cue = true;
  static espos_voice::WyomingSatellite wyoming_sat(&audio, wy_cfg);
  s_wyoming_sat = &wyoming_sat;
  wyoming_sat.set_mic_muted_fn([] { return jlp::voice().mic_muted(); });
  jlp::http_api_set_wyoming(&wyoming_sat);
#endif

  // ---- JLP on the UI thread: overlay, layout manager, stored/default layout
  cockpit_hal::ui::post([] {
    char host[33] = "";
    espos_config_get_str(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_HOSTNAME, host, sizeof(host), nullptr);
    // Before the first build, so the stored layout comes up in the
    // panel's chosen theme rather than switching after a second.
    jlp::theme::g_panel_choice = configured_theme();
    jlp::overlay().init();
    jlp::overlay().set_hostname(host[0] ? host : "cockpit");
    jlp::overlay().set_sk("no network");   // events take it from here
    jlp::layout_manager().init(jlp::overlay().content_root());
    jlp::store_init();
#if CONFIG_COCKPIT_HAS_AUDIO
    jlp::chime().init(&audio);
    jlp::voice().init(&wyoming_sat, &audio);
#else
    jlp::chime().init(nullptr);
    jlp::voice().init(nullptr, nullptr);
#endif
    jlp::voice().set_on_wake_wanted(discover_wake);
    jlp::voice().set_allowed(cockpit_flag(ESPOS_CFG_COCKPIT_VOICE));
    std::string stored;
    jlp::ApplyResult r{};
    // Before reading it: a stored layout that keeps crashing the panel at
    // start is set aside, and the default comes up instead.
    const bool set_aside = jlp::crash_guard().check_at_boot();
    if (!set_aside && jlp::store_read(&stored)) {
      r = jlp::layout_manager().apply(stored, jlp::ApplySource::BootStore);
      if (!r.ok) {
        ESP_LOGW(TAG, "stored layout rejected (%s); clearing + falling back", r.err.c_str());
        jlp::store_clear();
      }
    }
    if (!r.ok) {
      r = jlp::layout_manager().apply(jlp::kDefaultLayoutJson, jlp::ApplySource::BootDefault);
      if (!r.ok) ESP_LOGE(TAG, "default layout rejected: %s", r.err.c_str());
    }
    // After a layout swap that introduces new paths, seed their values via
    // REST (SK only streams on change); espOS subscribes them itself.
    jlp::layout_manager().set_post_swap_hook(
        [](bool /*new_paths_introduced*/, const std::set<std::string>& new_paths, jlp::ApplySource src,
           const std::set<std::string>& all_paths) {
          const bool boot = src == jlp::ApplySource::BootStore || src == jlp::ApplySource::BootFetched;
          const std::set<std::string>& to_fetch = boot ? all_paths : new_paths;
          if (to_fetch.empty()) return;
          // No server yet (the stored layout applies before the network):
          // the first stream connect seeds known_paths() instead.
          espos_sk_server_t srv;
          if (espos_sk_get_server(&srv) == ESP_OK) {
            jlp::zone_fetch_for_paths(std::vector<std::string>(to_fetch.begin(), to_fetch.end()));
          }
        });
    jlp::zones().hook_sk_ws();
    jlp::notifications().hook_sk_ws();
    jlp::sun_state().hook_sk_ws();
    jlp::alert_overlay().init();
    jlp::mic_overlay().init();    // after alert_overlay: an alarm wins
    jlp::wake_overlay().init();   // after alert_overlay: z-order
    jlp::settings_overlay().init();
    jlp::setup_overlay().init();  // after settings: it opens from there
    jlp::idle_dimmer().init();
    // Wake for an escalation the layout wants the operator to notice: a
    // level that is shown or sounds. Hidden, silent levels leave it dark.
    (void)jlp::notifications().on_change([]() {
      if (!jlp::notifications().last_change_was_escalation()) return;
      const jlp::Notification* n =
          jlp::notifications().find(jlp::notifications().last_changed_path());
      if (n && jlp::alert_overlay().wants_attention(*n)) jlp::idle_dimmer().wake();
    });
    cockpit_hal::ui::every(1000, poll_status_line);
    // Last, so it sits above the overlays created before it.
    jlp::crash_guard().show_notice();
  });
  return ESP_OK;
}

}  // namespace

extern "C" void app_main(void) {
  // Subscribed before anything can post, so the first NETWORK_UP and the
  // first stream connect are not missed.
  for (int32_t id : {ESPOS_EVENT_NETWORK_UP, ESPOS_EVENT_NETWORK_DOWN, ESPOS_EVENT_SK_TOKEN_APPROVED,
                     ESPOS_EVENT_SK_STREAM_CONNECTED, ESPOS_EVENT_SK_STREAM_DISCONNECTED}) {
    ESP_ERROR_CHECK(espos_event_subscribe(id, on_espos_event, nullptr));
  }

  // Not fatal: without it an updated panel starts with voice and NMEA 2000
  // off, which the menu switches back on, while an abort would loop the boot.
  if (esp_err_t err = espos_config_register_migration(ESPOS_CFG_NS_COCKPIT, 1, cockpit_migrate_1_to_2, nullptr);
      err != ESP_OK) {
    ESP_LOGE(TAG, "cockpit settings migration not registered: %s", esp_err_to_name(err));
  }

  // ---- espOS: log → config → panel (before_network) → httpd → wifi → sk → ota
  espos_start_opts_t opts = ESPOS_START_OPTS_DEFAULT;
  opts.app_name = "p4-cockpit";   // "p4-cockpit <hostname>" in the server's access-request list
  // Which panel this image was built for, in /api/v1/system/info. Nothing can
  // discover it: the boards differ in controller, resolution and pins, and the
  // wrong image leaves the screen black -- so a fleet manager must be told
  // rather than guess before it offers an update.
  opts.board = COCKPIT_BOARD_NAME;
  opts.before_network = panel_up;
  ESP_ERROR_CHECK(espos_start(&opts));
#if defined(ESPOS_CFG_NS_BLE) && defined(CONFIG_BT_BLUEDROID_ENABLED)
  {
    // The status fills `enabled` before it takes its lock, so a busy
    // gateway still reads as running.
    espos_ble_status_t st;
    espos_ble_get_status(&st);
    jlp::set_ble_started(st.enabled);
  }
#endif
  // displays.<hostname>.screen: the page shown, and a PUT to change it.
  jlp::screen_path_start();
  // A stream that connected before the paths were set published nothing.
  cockpit_hal::ui::post([] { jlp::screen_path_publish(); });

#if CONFIG_COCKPIT_HAS_N2K
  // ---- NMEA 2000 gateway: TWAI rx/tx + candump TCP server (:2599), when
  // cockpit.n2k is on. Read once: the driver starts here or not at all.
  if (cockpit_flag(ESPOS_CFG_COCKPIT_N2K)) {
    // Pins live here, not in espos_n2k: the 7B's on-board TJA1051T CAN
    // transceiver is wired to GPIO22/21, which is a fact about this board.
    static espos_n2k::TwaiReceiver n2k_rx(
        {.tx_pin = GPIO_NUM_22, .rx_pin = GPIO_NUM_21});
    static espos_n2k::TwaiTransmitter n2k_tx;
    static espos_n2k::CandumpTcpServer n2k_server(&n2k_rx, &n2k_tx);
    s_n2k_rx = &n2k_rx;
    s_n2k_server = &n2k_server;
    n2k_rx.start();
    n2k_tx.start();
    // A node of its own, held for good (Dirk's call: a panel may claim an
    // address), so it knows the bus's switch banks before the server goes.
    jlp::n2k_failback::start(&n2k_rx, &n2k_tx, &n2k_server);
    cockpit_hal::ui::post([] { cockpit_hal::ui::after(kBootStreamWaitMs, check_boot_stream); });
    n2k_server.start();
    /* GET /api/v1/n2k on the espOS server: whether the driver is up, whether
     * anything has ever arrived, how long ago, and whether the controller is
     * seeing bus errors. Without it a silent bus and an unplugged one are the
     * same empty candump socket.
     *
     * Read `frames: 0, errors: 0` with `running: true` as "the wire is
     * electrically quiet" -- and check the boot order first: the TWAI driver
     * started here does not pick up a bus connected afterwards, so a panel
     * powered before its network stays deaf until it is restarted. That order
     * is the normal one on a boat, which makes a reboot the first thing to
     * try rather than the last. Cause unproven, evidence in
     * signalk-espOS/espOS#15. */
    espos_n2k_api_register(&n2k_rx);
    // A driver that failed to start reads as off, so the menu offers the
    // restart that retries it. The candump server cannot report a failed
    // start yet.
    jlp::set_n2k_started(n2k_rx.bus_running() && n2k_tx.running());
  } else {
    ESP_LOGI(TAG, "NMEA 2000 gateway off (cockpit.n2k)");
  }
#endif

  // ---- the layout push API (designer) on the espOS httpd + mDNS
  jlp::http_api_register();
  int32_t http_port = 80;
  espos_config_get_i32(ESPOS_CFG_NS_HTTPD, ESPOS_CFG_HTTPD_PORT, &http_port);
  // Keep widgets + firmware in lockstep with /hello in http_api.cpp. mDNS
  // browsers use these for capability discovery before falling back to a
  // real /hello fetch. Canonical kinds only, for the same reason /hello
  // lists them: this is what a client should offer, not every spelling the
  // device will accept. espOS holds the record until its responder is up
  // and re-announces it after every reconnect.
  // The same string /hello reports, from the running app's version
  // (version.txt), so the record cannot drift from the build the way a
  // literal did.
  static char fw_txt[64];
  snprintf(fw_txt, sizeof(fw_txt), "firmware=p4-cockpit-jlp-%s",
           esp_app_get_description()->version);
  static const char* const kPlayerTxt[] = {
      "schema=1",
      "widgets=label,value,toggle,arc,bar,bargroup,button,notifications,"
      "anchor,anchor_track,slider"
#if CONFIG_COCKPIT_HAS_AUDIO
      ",voice,speaker,mic,volume"
#endif
#if SOC_JPEG_DECODE_SUPPORTED
      ",stream"
#endif
      ,
      fw_txt,
      "api=/layout,/hello,/healthz,/screenshot",
  };
  esp_err_t merr = espos_mdns_add_service("_signalk-player", "_tcp", (uint16_t)http_port, kPlayerTxt,
                                          sizeof(kPlayerTxt) / sizeof(kPlayerTxt[0]));
  if (merr != ESP_OK) ESP_LOGW(TAG, "_signalk-player._tcp not advertised: %s", esp_err_to_name(merr));
  // Network is up (lwIP initialised by espOS): safe to open the satellite's
  // TCP listener and the wake pipeline, if the layout wants them. Through
  // the UI queue, so it lands after panel_up()'s callback has wired the
  // satellite into voice() and applied the boot layout.
#if CONFIG_COCKPIT_HAS_AUDIO
  cockpit_hal::ui::post([] { jlp::voice().set_network_ready(); });
#endif

  ESP_LOGI(TAG, "boot: iram=%u iram_big=%u psram=%lu", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}
