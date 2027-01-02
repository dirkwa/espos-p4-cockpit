# espos-p4-cockpit

ESP32-P4 firmware for Waveshare's capacitive-touch helm displays, which double as an NMEA 2000 ↔ SignalK gateway.

| Board | Panel | Cockpit sees | Status |
|---|---|---|---|
| [ESP32-P4-WIFI6-Touch-LCD-7B](https://www.waveshare.com/wiki/ESP32-P4-WIFI6-Touch-LCD-7B) | 1024×600 EK79007, landscape | 1024×600 | verified |
| [ESP32-P4-WIFI6-Touch-LCD-X](https://docs.waveshare.com/ESP32-P4-WIFI6-Touch-LCD-X/Resources-And-Documents), 7″ | 720×1280 ILI9881C, portrait | 1280×720 | verified |

**Pick the board before building** — `idf.py menuconfig` → *Cockpit hardware* → *Panel board*, default 7B. The two are not interchangeable at runtime: different display controller, resolution, orientation, and backlight/reset pins. Building for the wrong one leaves the screen **black**, because each board's backlight GPIO is unconnected on the other.

The X 7″ panel is physically portrait; the driver rotates it to landscape in hardware using the P4's PPA, so layouts stay landscape and rotation costs no CPU. The X series' 8″ and 10.1″ panels use a different controller (JD9365) and are not supported yet.

**2.x runs on [espOS](https://github.com/signalk-espOS/espOS)** (pure ESP-IDF 6): WiFi + provisioning portal, the config store and web
UI, SignalK discovery / access token / delta stream in both directions,
logs, core dumps and signed OTA with rollback all come from the `espos/`
submodule; this repository is the panel on top — display HAL, LVGL, the
JSON Layout Player and (in later 2.x phases) audio/voice, the N2K gateway
and the BLE gateway. The 1.x releases were an Arduino build and are no
longer maintained.

The UI is **runtime-loadable**: instead of rebuilding firmware per layout change, the device boots a JSON layout, renders it with LVGL widgets, and binds each widget to a SignalK path over WebSocket. Push a new layout via HTTP from [signalk-hmi-designer](https://github.com/dirkwa/signalk-hmi-designer) and the screen swaps atomically — no flash, no reboot.

## Guition ESP32-S3-4848S040

Community-supported board, not tested by the maintainer. Contact:
[@edouardkleinhans](https://github.com/edouardkleinhans).

The same player also builds for this 4 inch 480x480 ESP32-S3 panel. It has no
voice satellite, chime, NMEA 2000 gateway or `stream` widget, is not part of
the release images yet, and has its own partition table (`s3_16mb.csv`).

```bash
scripts/build.sh -B build-s3 -D SDKCONFIG=build-s3/sdkconfig -D IDF_TARGET=esp32s3
```

## Capabilities

- Native LVGL UI on the panel's MIPI-DSI display, capacitive touch.
- **JSON Layout Player (JLP)** — widgets driven by a JSON schema, hot-swap via `POST /layout`.
- Built-in widget kinds: `label`, `value`, `toggle`, `arc`, `bar`, `bargroup`, `button`, `notifications`, and for levels and status `tank`, `battery`, `lamp`, `trend`, and a `chart` with AIS targets (full list in JLP-PROTOCOL.md).
- Sailing instruments: `wind`, `compass`, `heel`, `performance` (polar speed and VMG) and `rudder`, each with a compact form for small tiles.
- At the helm: an `autopilot` remote (Signal K v2 autopilot API, ±1/±10, standby, and auto, wind, track and tacking behind a confirming second tap, with the set course against the heading on a dial, the rudder and the next waypoint) and a `heading_tape` with COG, waypoint and autopilot marks. A `horizon` for roll and pitch, `position`, a `clock`, a race start `timer`, a `select` row of buttons for a path's values, and an `alert` tile for one notification. `value`, `arc` and `bar` open the reading's trend when tapped, with `history_s`.
- Two-way SignalK binding: widgets observe paths, taps emit SK PUTs (bool, int, float, string, notification ACK).
- **Zone-color tinting** from SK path metadata (nominal / alert / warn / alarm / emergency), maritime-helm palette.
- **Notifications subsystem** — subscribes to `notifications.*`, surfaces a full-screen alert overlay when any pending notification meets the configured `min_state`, ACK button PUTs the cleared state back as a delta.
- **Audible alert chime** — the panel speaker (ES8311 codec + NS4150B amp) sounds a severity-shaped tone when a notification newly escalates past `min_state` (single beep for warn, urgent double for alarm, fast triple for emergency). Silent on ack/clear.
- **Idle backlight dimmer** — configurable timeout + dim-to brightness per layout. Touch, an incoming notification, or a fresh push all wake the panel.
- **Per-widget colors** — optional `bg_color` / `fg_color` overrides (zone state still wins for alarm cases).
- **Configurable font size** on `label` / `value` widgets via `display.font_size`.
- Always-on status overlay (WiFi, SK WS, N2K rx age, heap, uptime) survives every layout swap.
- **NMEA 2000 gateway** (with *NMEA 2000* on, see Extras) — TWAI receiver/transmitter plus a candump-style TCP server (port 2599) so the bus is reachable from a laptop. `GET /api/v1/n2k` says what the bus is doing without a serial cable.

  **If the bus is silent, reboot the panel first.** The TWAI driver starts at boot and does not pick up a bus connected afterwards, so a panel powered before its network stays deaf until it is restarted — and it does not recover on its own, however long you wait. That order is the normal one on a boat, which makes this the common case rather than an edge one. Nothing reports it either: "never received" is deliberately not an alarm, because a panel may run with no N2K at all. Cause unproven, evidence in [signalk-espOS/espOS#15](https://github.com/signalk-espOS/espOS/issues/15).

  `GET /api/v1/n2k` tells the two apart: `running: true` with `frames: 0` *and* `errors: 0` means the wire is electrically quiet — unplugged, unpowered, or the driver missed the bus. Errors climbing with no frames can indicate the opposite: the bus is live and not being understood (the flags are symptoms, not proof: `ack_err` alone, no node acknowledging the frame, usually means nothing else is listening; repeated `stuff_err`/`form_err` point at a bitrate or wiring mismatch).
- **Without a server, the bus** (with *NMEA 2000* on). The panel holds an address of its own on the bus. When the Signal K stream has been gone for 10 seconds (or has not come up 30 seconds after boot), it reads tanks, engines, batteries and switch bank states straight from the bus under the paths signalk-server gives them, and a toggle bound to `electrical.switches.bank.<bank>.<channel>.state` switches that channel itself: 127502, plus the 126208 command a Maretron DCR100 needs. The banner then reads *Signal K server unreachable - values from NMEA 2000*. Zones and other metadata stay as they were, a value the bus stops sending turns back to a dash after 30 seconds, and once the server is back the panel shows only what it sends. A switch renamed on the server (an alias path) has no bus value. The decoding is espOS's ([espos/docs/n2k.md](espos/docs/n2k.md), "Signal K values without a server").
- **Extras, off until you switch them on**: the BLE gateway, voice and the NMEA 2000 gateway, on the boards that have them. Switch them in the panel's settings menu (*Extras*) or on the config page. Voice follows its switch at once; the BLE and NMEA 2000 gateways start at boot, so the menu offers a restart after a change. A panel updated from a firmware before the switches keeps voice and NMEA 2000 on; a new panel starts with all three off.
- **BLE gateway** (P4 panels) — the same gateway as [espos-ble-gateway](https://github.com/dirkwa/espos-ble-gateway), which forwards BLE advertisements and GATT sessions to signalk-server's BLE provider API, through the panel's C6 co-processor. WiFi and BLE share the C6's one radio, so the panel scans 80 ms of every 320 ms rather than the gateway's 160; raise `ble.scan_win_ms` if sensors are missed and the stream widget and voice still run smoothly. Not yet measured on a panel: internal RAM and the stream with the gateway on, and GATT over the C6. The S3 panel does not carry it.
- **Persistence** — successful pushes are saved to the `layout` NVS partition so the layout survives a power cycle, with a compiled-in default fallback.
- **Boot-time fetch** from SK `applicationData` so a fresh device picks up the fleet's last-known layout.
- mDNS-announced as `_signalk-player._tcp` so designers can discover it.
- Everything else a device needs — WiFi setup portal, config UI at `http://<device>/`, SignalK server discovery + access request, the REST client the panel fetches meta/values/layouts with, mDNS, the device watchdog (low memory, stalled task, stalled SignalK link), signed OTA from a URL or a version manifest with automatic rollback, log ring and core-dump viewer — is espOS ([its docs](https://github.com/dirkwa/espOS/tree/main/docs)).

Port status (2.x): display, layouts, SK values/meta/notifications, anchor
PUTs, the layout API, the audio/voice satellite (ES8311 + ES7210, esp-sr
WakeNet or signalk-openwakeword) and the NMEA 2000 gateway are all ported
and running on the panel. On the P4 boards the panel also carries espOS's
BLE gateway, off until it is switched on under Extras; it scans through the
C6 over esp_hosted. On a 7B with the gateway on, about 345 KB of internal
RAM stays free and it takes some 300 advertisements a minute. GATT through
the C6 and BLE beside voice or the stream widget are untested. The S3 build
has no BLE.

## Boot

`app_main` is one `espos_start()` call: espOS brings up its log ring and
config store, runs the panel bring-up as the `before_network` hook (display,
touch, LVGL and the stored layout are on screen within a second, then audio
and the voice satellite), and only then starts the HTTP server, WiFi, SignalK
and OTA. The N2K gateway, the layout API on the espOS web server and its
`_signalk-player._tcp` record follow. From there the panel reacts to espOS
events — network up/down, token approved, stream connected/disconnected —
rather than polling: the first stream connect seeds quiet paths and fetches
the fleet layout, and drives the status strip and the connection-lost banner.

Watchdog: espOS's health policy owns it (`espos/docs/health.md`) — `lowMemory`,
`taskStalled`, `netDown` (never fatal) and `skLinkStalled` are built in; the
panel adds `n2kBus` (fatal once a bus that talked falls silent for 30 s) and
registers its UI task as a watched task. Every condition also reaches the
server as `notifications.espos.<hostname>.<key>`.

## Boot priority chain

The device never blanks. At boot the JLP applies layouts in this order, and any later push from `POST /layout` (the design loop) takes precedence at runtime:

1. **NVS `layout` partition** — the last successful push.
2. **Compiled-in default** — minimal "no layout pushed yet" fallback in `default_layout.h`.
3. **SignalK `applicationData`** — async GET, applied if it differs from what's already on screen.

If a pushed or fetched layout fails parse/validate/build, the previous layout stays live and the request returns an error — the screen never goes dark.

## HTTP endpoints

| Port | Method | Endpoint        | Purpose                                       |
|------|--------|-----------------|-----------------------------------------------|
| 80   | GET    | `/hello`        | Capability descriptor (schema, widgets, display, active layout, screenshot formats) |
| 80   | POST   | `/layout`       | Apply a layout JSON (≤64 KB), atomic swap + NVS persist |
| 80   | GET    | `/screenshot`   | Framebuffer dump. Default: software-encoded JPEG. `?fmt=bmp` for the legacy RGB565 BMP. |
| 80   | POST   | `/screen`       | Select the active screen by `screens[].id` (remote tab tap) |
| 80   | GET    | `/healthz`      | Liveness probe                                |
| 80   | *      | `/`, `/api/v1/…` | espOS web UI + REST API (config, WiFi, SignalK, OTA, logs, core dump) |
| 80   | GET    | `/api/v1/n2k`   | CAN bus diagnostics: `running`, `ever_received`, `idle_s`, frames, dropped, errors, bus_off, decoded last-error flags |
| 2599 | TCP    | (candump)       | Stream raw N2K frames in candump format       |
| 10700| TCP    | (wyoming)       | Voice satellite: the orchestrator dials in (only while voice is on, on the panel and in the layout) |

The full contract — request/response shapes, schema, widget fields, error codes — is in [JLP-PROTOCOL.md](JLP-PROTOCOL.md).

## Architecture

```
   ┌────────────────────────────────────────────────────────┐
   │ HMI Designer (browser) ──POST /layout──> JLP HTTP API  │
   │                         <─── /hello /screenshot ───    │
   └────────────────────────────────────────────────────────┘
                                  │
                                  ▼
        ┌───────────────────────────────────────────────┐
        │ JLP LayoutManager (UI task, LVGL-only)        │
        │  parse → validate → stage (hidden) → swap     │
        │                                  → NVS store  │
        │                  → idle_dimmer.configure(...)  │
        │                  → alert_overlay.configure(...)│
        └───────────────────────────────────────────────┘
              │                                  ▲
              │ creates                          │ subject updates +
              ▼                                  │ zone meta + notifs
   ┌───────────────────────┐         ┌──────────────────────────┐
   │ LVGL widget tree      │         │ Subject + Zone +         │
   │ label / value /       │         │ Notifications registries │
   │ toggle / arc / bar /  │         └──────────────────────────┘
   │ bargroup / button /   │                  ▲
   │ notifications         │                  │
   └───────────────────────┘                  │ on_meta / on_value
                                              │ + REST /meta fetch
                                       ┌──────────────┐
                                       │ espOS SK     │──> SK server
                                       │ stream       │
                                       │ (sendMeta=all)│
                                       └──────────────┘

   ┌───────────────────────────────┐
   │ N2K gateway (TWAI rx/tx)      │── candump TCP server (port 2599)
   └───────────────────────────────┘
```

LVGL is single-threaded. One FreeRTOS task (`cockpit_hal::ui`) owns it; the HTTP task parses + validates a posted layout, then hands the build/swap over with `ui::post(...)`, and espOS' SignalK stream callbacks do the same for values, meta and notifications, so only one task ever touches LVGL.

The **status overlay** sits above the layout tabview in z-order and is created once at boot; it survives every layout swap. The **alert overlay** sits above the status overlay and pops up whenever an incoming notification clears the configured `min_state` threshold.

## Idle backlight dimmer

Layouts can opt the device into a power-save mode via the top-level `display` block:

```jsonc
{
  "schema": 1,
  "name": "Helm",
  "display": {
    "idle_timeout_sec": 300,   // 0 / omitted = always on
    "idle_dim_pct": 80         // 0-100, default 80
  },
  "screens": [...]
}
```

Hardware note (7B): the Waveshare 7B's GT911 touch controller's sensitivity drops sharply as soon as the LCD backlight dims, because the LCD's continued sync signals dominate the touch sensing layer. **Tap-wake is only reliable at brightnesses close to full.** The 80 % default reads as clearly "asleep" while keeping tap-wake working. Lower dim levels save more power but only notifications and fresh layout pushes will then wake the panel.

Wake sources:
- any touch (always, but only effective at high `idle_dim_pct`)
- any incoming SignalK notification at or above the configured `min_state`
- a fresh `POST /layout`

## Build & flash

Pure ESP-IDF, pinned to the version in `.idf-version` (the same one espOS
pins).

```bash
git clone --recursive https://github.com/dirkwa/espos-p4-cockpit   # espos/ is a submodule
. ~/esp-idf-v6.0.3/export.sh                                          # or wherever that IDF lives
scripts/build.sh -DIDF_TARGET=esp32p4      # first build sets the target
scripts/build.sh                           # afterwards
scripts/build.sh -p /dev/ttyACM0 flash monitor
```

`scripts/build.sh` hands everything to espOS's wrapper
(`espos/scripts/build.sh`): one lock per machine so two espOS builds never
run at once, `nice`/`ionice`, `idf.py reconfigure` followed by `ninja` on
half the cores (IDF 6's `idf.py` has no `-j`; `BUILD_JOBS` overrides), and
`TMPDIR` moved off the RAM disk. Anything that is not a plain build
(`flash`, `monitor`, `menuconfig`) it passes to `idf.py` unchanged, still
locked. On a 4-core Pi a bare `idf.py build` takes the machine away from
your editor; on a big workstation it is fine.

No Node is needed: the espOS web UI bundle is committed in
`espos/ui/dist-gz` and packed into the `storage` partition by the build.

The sdkconfig is layered: espOS's `sdkconfig.d/espos.defaults(.esp32p4)`
first, this project's `sdkconfig.defaults` (only what differs — flash,
PSRAM, LVGL, esp-sr, the panel's memory tuning) on top, then a git-ignored
`sdkconfig.local` for bench overrides. After changing any of them delete
`sdkconfig` (or `build/sdkconfig`) once — IDF applies defaults only to a
fresh one.

The first build generates a *development* app-signing key
(`secure_boot_signing_key.pem`, git-ignored). Devices flashed with a
dev-key build only accept OTA images signed with that same key — for
anything you ship, create and keep your own key (espos/docs/ota.md).

Published releases are signed with a separate release key held as the
`COCKPIT_SIGNING_KEY_PEM` repository secret, so a locally-built device
does **not** accept release OTAs until it has been USB-flashed once with a
release image. After that first flash, release OTAs work normally.

### Forking

Ordinary builds need nothing: a development key is generated when
`secure_boot_signing_key.pem` is absent, so pushes and pull requests on a
fork build unchanged. Only **publishing a release** needs a decision —
either give CI a signing key so devices can take OTA updates:

```sh
espsecure generate-signing-key --version 2 --scheme rsa3072 signing_key.pem
gh secret set COCKPIT_SIGNING_KEY_PEM < signing_key.pem
```

…or set the repository *variable* `COCKPIT_ALLOW_UNSIGNED_RELEASE=true` to
release a USB-flash-only build, which is labelled as such in its own
release notes.

The reasoning behind both — why losing the key strands every flashed
device, and why there is deliberately no committed default key — is
[espOS' OTA documentation](https://github.com/dirkwa/espOS/blob/main/docs/ota.md#releasing-and-forking),
since signing is inherited from espOS and applies to every project built
on it.

To build such an image locally, drop the release key in as
`secure_boot_signing_key.pem` and rebuild. ESP-IDF's signing step depends
only on the unsigned binary, so swapping the key would otherwise leave the
*previous* signature in place with nothing in the build log to say so; the
root `CMakeLists.txt` fingerprints the key and forces a re-link when it
changes. Confirm before flashing anything you cannot recover over the air:

```sh
espsecure verify-signature --version 2 --keyfile <key>.pem build/cockpit.bin
```

**Provisioning**: no credentials are compiled in. A fresh panel raises the
`espOS-xxxx` setup portal (WiFi + SignalK) and shows a QR code for it:
scan it with a phone camera, the phone joins and opens the setup page. The
same card opens later from the settings menu (Wi-Fi setup), which holds the
setup network up while it is shown. Or write an NVS image with
`wifi.ssid0/psk0` and `sk.server_*` (espos/docs/wifi.md). The SignalK access
request appears in the server's Security → Access Requests; approve it
once. Updates afterwards go over espOS OTA (`http://<device>/` → OTA, or
`POST /api/v1/ota {"url": …}`), signed and rollback-protected.

The build produces `build/cockpit.bin` (signed) and `build/storage.bin`
(the espOS web UI); `python scripts/merge_firmware.py --build-dir
build --chip esp32p4 --out p4_cockpit-merged.bin` makes the single image
the release workflow attaches (flash at `0x0`). Releases publish it as
`p4_cockpit-<version>-<board>-merged.bin`, alongside
`p4_cockpit-<version>-<board>-ota.bin` — the bare app image for OTA — and
`p4_cockpit-<version>-<board>-<elf-sha>.elf`, the symbols for decoding a core
dump. `<elf-sha>` is the `app_elf_sha256` that `GET /api/v1/system/coredump`
reports; fetch the dump from `/api/v1/system/coredump/raw` and run
`espcoredump.py --chip esp32p4 info_corefile -c coredump.bin -t raw <elf>`.
Releases up to 1.2.0 name their images without the `-<board>` segment, and
only releases after this change carry the ELF.

## Wake word

**Voice is switched on the panel, then set per layout.** With the panel's
*Voice* switch off (`cockpit.voice`, the default on a new panel) the panel
never listens. With it on, the layout's `voice` object switches the
satellite on, and the wake word with it or without
([JLP-PROTOCOL.md](JLP-PROTOCOL.md#top-level)); the designer has it under
*Voice control*. A layout that does not set it gets voice when it has a
`voice` or `mic` widget. The built-in default layout has neither, so a
freshly flashed panel does not listen.

The hands-free wake word is now **runtime configuration**, not a build
variant. `cockpit.wake_host` empty runs on-device esp-sr WakeNet ("Hi ESP",
from the `model` partition); set it to the host running
[signalk-openwakeword](https://github.com/dirkwa/signalk-openwakeword) (plus
`cockpit.wake_word`) to stream the mic there instead and use any
custom-trained word. Both are set from the espOS config UI at
`http://<device>/` — no reflash. `GET /hello` reports which mode is live
under `wake`.

**The panel stops listening while a firmware update downloads**, and starts
again when it finishes — whether the update succeeded or not. On-device
detection is hard real-time (16 kHz from two microphones through esp-sr's
AFE), and draining a 4.5 MB image starves it badly enough that the task
watchdog reboots the panel mid-download. espOS parks the wake pipeline for
the duration instead; the log says so (`ota: parking the wake pipeline`).
An update takes a couple of minutes, so a wake word spoken during one is
simply not heard.

## Flashing without a toolchain (browser-based)

For the very first flash — or recovery if a device won't boot —
[ESP Tool](https://www.espboards.dev/tools/program/) flashes over USB
directly from the browser (Chrome/Edge). Every published
[release](https://github.com/dirkwa/espos-p4-cockpit/releases) has
`p4_cockpit-<version>-merged.bin` (bootloader + partition table + app +
web UI + wake-word model), flashable in one shot at offset `0x0`, flash
settings `dio` / `80m` / `16MB`. Hold **BOOT**, tap **RESET** if the board does not auto-enter
download mode.

## Push your first layout

Once the device log (`http://<device>/` → Logs) shows `advertising _signalk-player._tcp on port 80`.
Port 80 is the default; when `httpd.port` is set to another port, the log
and the mDNS record name that port, and the URLs below need it
(`http://$IP:<port>/hello`):

```bash
IP=<device-ip>
curl -sf http://$IP/hello | jq .                   # see what the device supports
curl -sf -X POST -H "Content-Type: application/json" \
  --data-binary @my-layout.json \
  http://$IP/layout                                 # swap atomically
```

With an API key set on the device (`httpd.api_key`), add
`-H "Authorization: Bearer <key>"` to the POST; `/hello` stays open.

Or open the SK admin UI, launch **HMI Designer**, point it at `http://<device-ip>`, and drag.

## Related projects

- [signalk-hmi-designer](https://github.com/dirkwa/signalk-hmi-designer) — the SignalK webapp that designs and pushes layouts (drag-and-drop canvas, pixel-perfect WASM preview, live mirror mode).
- [espos-p4-cockpit-wasm](https://github.com/dirkwa/espos-p4-cockpit-wasm) — the same `widget_factory.cpp` compiled to WebAssembly so the designer can render layouts pixel-identically to the device without one being connected.
- [espOS](https://github.com/signalk-espOS/espOS) — the ESP-IDF 6 runtime under 2.x (submodule `espos/`).

## License

Apache-2.0, see [LICENSE](LICENSE). The vendored display drivers and other
third-party code are listed in [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

Releases 1.0.0 through 1.5.6, including those published as sensesp-p4-cockpit
(its previous name), shipped under a source-available licence and keep those
terms; 0.3.0 and earlier were published without a licence file.

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md).
