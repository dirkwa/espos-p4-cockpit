#pragma once

// Process-lifetime hub for the panel's voice + audio controls, so JLP widgets
// (mic button, mute/volume) can drive them without each widget depending on
// the satellite / audio-driver types. Mirrors chime().

#include <atomic>
#include <cstdint>

namespace espos_voice {
class WyomingSatellite;
}
namespace espos_audio {
class AudioDriver;
}

namespace jlp {

class VoiceControl {
 public:
  // Wires the satellite + audio driver and restores the persisted
  // speaker/mic mute state, so the panel comes back the way it was left.
  // Call after store_init() — the flags live in the same NVS namespace.
  void init(espos_voice::WyomingSatellite* sat,
            espos_audio::AudioDriver* audio);

  // --- Voice (Wyoming satellite) ---

  // Whether the satellite runs, and whether it listens for the wake word: the
  // layout's `voice` object, set on the UI task by the layout manager. The
  // satellite follows on a short-lived worker, because stopping it blocks
  // for seconds while its tasks exit. Nothing runs until a layout asks.
  void set_mode(bool enabled, bool wake);
  // The satellite's listener needs lwIP, so it starts no earlier than this.
  void set_network_ready();
  bool enabled() const { return (want_mode_.load() & kModeEnabled) != 0; }
  // The layout's wake setting, also while voice is off.
  bool wake() const { return (want_mode_.load() & kModeWake) != 0; }
  bool wake_wanted() const { return allowed_.load() && is_wake_wanted(want_mode_.load()); }
  // The panel's own switch (cockpit.voice), above the layout: off, the
  // satellite never runs, whatever the layout asks. Set on the UI task.
  void set_allowed(bool allowed);
  bool allowed() const { return allowed_.load(); }
  // Called on the UI task when a layout turns the wake word on, so wake
  // discovery can start then instead of at the next SignalK connect.
  void set_on_wake_wanted(void (*fn)()) { on_wake_wanted_ = fn; }

  // True if a satellite is wired and an orchestrator is connected.
  bool available() const;

  // Push-to-talk, press-and-hold: held=true on button press, false on
  // release. No-op if unavailable or the mic is muted.
  void set_ptt_held(bool held);

  // 0 disconnected, 1 idle, 2 listening, 3 speaking — for a UI indicator.
  int state_code() const;

  // --- Speaker (TTS/alert output) ---

  // Mute/unmute the panel speaker output (holds the amp disabled). Panel-
  // local; does not touch SignalK.
  //
  // Stored as "is muted" while the `speaker` widget reads ON = working. The
  // negation is deliberate: unmuted is the power-on default, so a false-means-
  // working field needs no migration and no NVS default to get right. It is
  // also what /hello publishes as audio_state.speaker_muted.
  void set_speaker_muted(bool muted);
  bool speaker_muted() const { return speaker_muted_.load(); }
  // Counts the times the speaker was switched off, so the alert overlay
  // also sees an off-and-on between two of its repeat ticks.
  uint32_t speaker_mutes() const { return speaker_mutes_.load(); }

  // Output volume 0-100 (applied at the codec). get_volume returns the last
  // set value (or a default) for a slider's initial position.
  // Applies immediately. `persist` writes the value to NVS — pass false
  // while a slider is being dragged (LV_EVENT_VALUE_CHANGED fires per pixel,
  // so persisting each one would burn NVS for a single sweep) and true once
  // on release.
  void set_volume(uint8_t pct, bool persist = true);
  uint8_t volume() const { return volume_.load(); }

  // --- Microphone ---

  // Mute/unmute the mic: while muted, push-to-talk and wake-word streaming
  // are suppressed — the privacy switch. Panel-local.
  //
  // Stored as "is muted" while the `mic` widget reads ON = live, for the
  // same reason set_speaker_muted above is: unmuted is the power-on default.
  void set_mic_muted(bool muted);
  // Atomic: written on the UI task (widget callback) but read from the
  // httpd task (the /mic_probe privacy gate + the satellite mute predicate).
  bool mic_muted() const { return mic_muted_.load(); }

 private:
  espos_voice::WyomingSatellite* sat_ = nullptr;
  espos_audio::AudioDriver* audio_ = nullptr;
  // All three are written on the UI task (widget callbacks) and read from
  // the httpd task (/hello's audio_state, the /mic_probe privacy gate, the
  // satellite mute predicate), so they are atomic for the same reason
  // mic_muted_ always was. Relaxed ordering is enough: each is an independent
  // scalar and no reader infers anything from the order of the others.
  std::atomic<bool> speaker_muted_{false};
  std::atomic<uint32_t> speaker_mutes_{0};
  std::atomic<bool> mic_muted_{false};
  std::atomic<uint8_t> volume_{50};  // matches WaveshareAudio's default

  void kick();
  static void worker(void* arg);
  bool reconcile();  // false: not in the state asked for; worth a retry
  // The layout's voice object as one value, so the worker never reads the
  // new `enabled` with the old `wake`: going from off-with-wake to
  // push-to-talk would otherwise pass through on-with-wake and start the wake
  // word for a moment. Written on the UI task (set_mode), read by the worker
  // and by /hello.
  static constexpr uint8_t kModeEnabled = 1;
  static constexpr uint8_t kModeWake = 2;
  static constexpr bool is_wake_wanted(uint8_t mode) {
    return (mode & (kModeEnabled | kModeWake)) == (kModeEnabled | kModeWake);
  }
  std::atomic<uint8_t> want_mode_{kModeWake};  // off, wake word on
  // cockpit.voice; read by the worker and by /hello. Off until init reads it.
  std::atomic<bool> allowed_{false};
  // Written on the main task (set_network_ready), read by the worker.
  std::atomic<bool> net_ready_{false};
  // A change the worker has not applied yet, and whether a worker runs.
  std::atomic<bool> dirty_{false};
  std::atomic<bool> worker_running_{false};
  std::atomic<bool> gave_up_{false};  // the worker's retries ran out
  void (*on_wake_wanted_)() = nullptr;  // UI task only
};

VoiceControl& voice();

}  // namespace jlp
