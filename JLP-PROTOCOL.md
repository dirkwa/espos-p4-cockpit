# JLP Protocol (schema 1)

The **JSON Layout Player (JLP)** is a runtime widget engine that lets a SignalK-aware display device load and re-render its UI from a JSON document, without a firmware rebuild. This document specifies the wire contract — the HTTP endpoints, the JSON schema, and the device behaviour a client (e.g. [signalk-hmi-designer](https://github.com/dirkwa/signalk-hmi-designer)) can rely on.

Reference implementation: this firmware. Any device that obeys this contract is a JLP device.

## Discovery

A JLP device announces itself on the local network via mDNS:

- **Service:** `_signalk-player._tcp`
- **Port:** the JLP HTTP API port. The reference firmware serves it from the
  device's own web server, port 80 by default (espOS `httpd.port`); older
  firmware ran a separate server on 8081.
- **TXT records:**
  - `schema=1` — wire protocol version.
  - `widgets=label,toggle,arc,bar` — comma-separated widget kinds the device implements.
  - `firmware=<name>-<version>` — informational.
  - `api=/layout,/hello,/healthz` — informational.

Hosts iterate `_signalk-player._tcp.local` results and confirm capabilities with `GET /hello` before pushing.

## HTTP endpoints

All endpoints live on the same TCP port, the one the mDNS record advertises. The reference firmware serves them next to its web UI and `/api/v1` on **80**.

### Authentication

On the reference firmware the JLP API follows the device's REST
authentication (espOS `docs/security.md`). A device without an API key
answers everyone, as before. Once `httpd.api_key` is set, every endpoint
except `GET /hello` and `GET /healthz` needs `Authorization: Bearer <key>`
(or the web UI's session cookie) and answers `401` without it. `/hello` and
`/healthz` stay open so a host can discover and identify the device before it
has a key.

A request the device cannot take on because its layout API is busy is
answered `503` with `Retry-After: 1`. If that request carried a body, the
device closes the connection after the answer instead of reading the body.

`POST /layout` and `POST /screen` take `Content-Type: application/json` only
and answer `415` otherwise, so a web page cannot post to the panel through a
browser on the boat network.

### `GET /hello`

Capability descriptor. Always returns 200 with a JSON body:

```json
{
  "schema": 1,
  "name": "Main helm",
  "hostname": "p4-cockpit",
  "firmware": "p4-cockpit-jlp-1.0.1",
  "display": { "w": 1024, "h": 600, "tab_strip": ["fixed", "overlay-bottom"], "tab_icons": ["engine", "generator", "navigation", "…"], "tab_strip_labels": ["below", "none"], "themes": ["auto","day","dark","night"], "theme": "day" },
  "widgets": {
    "label":  { "fields": ["x","y","w","h","label","bind","display"] },
    "toggle": { "fields": ["x","y","w","h","label","bind"] },
    "arc":    { "fields": ["x","y","w","h","label","bind","display","min","max","start_angle","end_angle"] },
    "bar":    { "fields": ["x","y","w","h","label","bind","display","min","max","vertical"] }
  },
  "active_layout_name": "Main helm",
  "layout_source": "littlefs"
}
```

Field meanings:

| Field                | Meaning                                                                 |
|----------------------|-------------------------------------------------------------------------|
| `schema`             | Wire schema version. Currently always `1`.                              |
| `name`               | Human name of the device.                                               |
| `hostname`           | Network hostname (matches mDNS).                                        |
| `firmware`           | Firmware build tag.                                                     |
| `display.w` / `.h`   | Pixel dimensions of the renderable area.                                |
| `display.tab_strip`  | The `tab_strip` values the device draws, e.g. `["fixed","overlay-bottom"]`. Absent on older firmware, which draws every layout fixed; a client offers only the listed values. |
| `display.tab_icons`  | The icon names a screen's `icon` may take. Absent on firmware without tab icons, which shows every tab's title; a client offers only the listed names. |
| `display.tab_strip_labels` | The `tab_strip_labels` values the device draws, `["below","none"]`. Present together with `tab_icons`. |
| `display.stale_s`    | `true` when the device reads the layout's [`stale_s`](#top-level). Absent on older firmware; a client offers the setting only when it is present. |
| `display.subscriptions` | How many paths a screen may bind, counted with the history paths of the whole layout (see [SignalK bindings](#signalk-bindings)): 125 on the ESP32-P4 panel, 93 on the ESP32-S3. Absent on older firmware, which has room for 45. |
| `widgets`            | Dictionary of supported widget kinds. The `fields` list is the set of JSON keys the device recognises for that kind — clients MUST NOT emit unknown keys for a kind. A panel leaves out the kinds its hardware cannot run: the audio widgets without a speaker and mics, `stream` without a JPEG decoder.                                                                              |
| `active_layout_name` | The `name` of the currently-rendered layout, or `""` if none.           |
| `layout_source`      | Where the active layout came from: `"littlefs"` \| `"default"` \| `"applicationData"` \| `"post"`. |
| `voice`              | The voice satellite: `"listening"` (waiting for an orchestrator), `"connected"`, `"off"` (voice is off on the panel or in the layout) or `"unavailable"`. |
| `layout_set_aside`   | Present only while a layout is set aside after crashes at start (see [Boot priority](#boot-priority)): `{"crashes": n}`, the number of crashes in a row that set it aside. A client offers to push a layout. |
| `voice_config`       | What the active layout's [`voice`](#top-level) object came to, defaults included: `{"enabled": bool, "wake": bool, "panel": bool}`. `panel` is the panel's own switch (`cockpit.voice`), above the layout: with it `false` nothing listens, whatever `enabled` says; firmware without the switch leaves it out. Absent on firmware without the object; a client offers the setting only when it is present. |

Clients SHOULD `GET /hello` before pushing and refuse to emit widgets/fields the device doesn't advertise.

### `POST /layout`

Apply a layout JSON. Request body: a JSON document conforming to the schema below. Max body size: **64 KB**.

The device parses, validates, builds the LVGL tree under a hidden staging parent, then atomically swaps it in. If parse, validate or build fails, the prior layout stays live — **the screen never blanks** — and the device returns a non-200 with an error body. On success the layout is persisted (LittleFS on the reference firmware) so it survives reboot.

Synchronous: on success the device replies after the swap completes, typically in under 1 s.

Success response (200):

```json
{ "ok": true, "name": "Main helm", "screens": 2, "widgets": 14 }
```

`warning` MAY be present on success — typically `"persist failed"`, meaning the layout is live in RAM but won't survive reboot.

Failure response (400 / 422 / 500):

```json
{ "ok": false, "err": "screen[0].widgets[3]: unknown type 'nope'" }
```

Timeouts:

| Status | `err` | Meaning |
|---|---|---|
| 408 | `body not received` | The body did not arrive within 10 s (a single receive can run up to 10 s past that). Nothing was queued. |
| 504 | `apply timed out; not applied` | The apply did not start within 20 s, for instance while the UI task drained a burst of deltas. It was dropped; the previous layout stays. |
| 504 | `apply still running; check /hello` | The apply started but did not finish within 8 s more. It still swaps in if it succeeds, so read `GET /hello` for the active layout. |

### `GET /screenshot`

Returns the current framebuffer.

- Default (`/screenshot` or `?fmt=jpeg`): **JPEG** encoded in software via `esp_new_jpeg` from an RGB565→RGB888 conversion in PSRAM. Content-Type: `image/jpeg`. Designed for the designer's live-mirror preview mode.
- Legacy (`?fmt=bmp`): **16-bit RGB565 BMP** — a standard 70-byte BMP header (BITMAPINFOHEADER + BI_BITFIELDS RGB565 masks) followed by bottom-up raw pixels. Content-Type: `image/bmp`.

`/hello.screenshot.formats` advertises which encodings the device supports.

### `POST /screen`

Selects the active screen — the remote equivalent of tapping a tab.
Lets SignalK-side automation put the helm on the right page (e.g. a rule
that switches to the anchor screen when `navigation.state` becomes
`anchored`).

```json
{ "id": "anchor" }
```

Addressed by `screens[].id`, not by index: the index is not stable across
layout edits or reordering, while `id` is already required and unique.

- **200** `{"ok":true,"active":"anchor"}` — switched (or already there).
- **400** — body missing, larger than 256 bytes, not JSON, or no `id`.
- **404** `{"ok":false,"err":…,"screens":[…]}` — no screen with that id, or
  the active layout is single-screen and therefore has no tab strip. The
  `screens` array lists what *is* selectable, so a caller can recover
  without a separate `/hello`.

The switch is immediate and unconditional: a remote select overrides
whatever the crew last tapped, and the next tap overrides it back. There
is no lock-out window.

`GET /hello` reports `active_screen` (the current id, empty for a
single-screen layout) and `screens` (all ids in tab order), so a caller
can read the helm's state before changing it and restore it afterwards.

#### The same over Signal K

The panel also publishes the screen shown as Signal K paths of its own,
under its espOS hostname (as in `<hostname>.local`; characters other than
letters, digits, `-` and `_` become `_`):

| Path | Value |
|------|-------|
| `displays.<hostname>.screen` | The id of the screen shown, `""` for a single-screen layout. A PUT of a screen id shows that screen; `"next"` and `"prev"` turn the page as a swipe does, unless a screen has that id. |
| `displays.<hostname>.screens` | The screen ids in tab order, `[]` for a single-screen layout. `null` when the list takes 256 bytes or more as JSON, more than one Signal K value of the panel holds; the push that brings such a layout answers with a `warning`. `.screen` is `null` too while a screen whose id alone takes that much shows. |

They are updated on every page change, swap and stream connect, and carry
`updateContract: "event"` in their meta, so the server's staleness check
leaves them alone. A PUT of an id the layout does not have, or of anything
but a string, is answered 400 and changes nothing, and so is one whose
screen went with a layout pushed before it could be shown: the answer
comes once the page is shown. Only when the panel has no room left to
hold an answer back is a valid PUT answered 200 at once, and a screen
that goes before it is shown then only shows in the log. A PUT goes through the
server's own access control, so it needs a user or device with write
access. A rule, a Node-RED flow or a phone can then put every display on
the same page, for example `PUT displays.<hostname>.screen "anchor"`; a
plugin that knows the displays can set several at once as a scene.

> Without an API key on the device, anything on the boat network can drive
> the display. With one set, this endpoint needs it (see Authentication).

### `GET /healthz`

Liveness probe. Returns 200 `{"ok":true}` if the device is up. No body fields are stable beyond `ok`.

## Layout JSON schema

```jsonc
{
  "schema": 1,                                  // required, must be 1
  "name": "Main helm",                          // required, free-form
  "status_overlay": true,                       // optional, default true
  "tab_strip_height": 56,                       // optional, default 56
  "tab_strip": "fixed",                         // optional, default "fixed"
  "tab_strip_labels": "below",                  // optional, default "below"
  "screens": [                                  // required, ≥ 1
    {
      "id": "switches",                         // required, unique within layout
      "title": "SW",                            // optional, tab button text (falls back to id)
      "icon": "switch",                         // optional, tab icon from /hello.display.tab_icons
      "widgets": [                              // required, ≥ 1
        {
          "type": "toggle",                     // required
          "id": "nav_lights",                   // required, unique within screen
          "label": "Nav lights",                // optional
          "bind": "electrical.switches.bank.0.1.state",  // optional (required for most kinds)
          "x": 20, "y": 20, "w": 220, "h": 100  // optional, see defaults below
        }
      ]
    }
  ]
}
```

### Top-level

| Field             | Type    | Required | Default | Notes                                                |
|-------------------|---------|----------|---------|------------------------------------------------------|
| `schema`          | int     | yes      | —       | MUST be `1`.                                         |
| `name`            | string  | yes      | —       | Display name; returned in `/hello.active_layout_name`. |
| `status_overlay`  | bool    | no       | `true`  | Whether the device's status strip should be visible. |
| `tab_strip_height`| int     | no       | `56`    | Pixel height of the multi-screen tab strip. Ignored when there is only one screen. |
| `tab_strip`       | string  | no       | `"fixed"` | Where the multi-screen tab strip sits. `"fixed"`: below the pages, which share the height with it. `"overlay-bottom"`: the pages take the full height; the strip is hidden and shows above the bottom of the page after a swipe up from the bottom edge or a page swipe, until a tab is tapped or for 5 s. A device draws a value it does not know as `"fixed"`; `/hello.display.tab_strip` lists the values it supports. Ignored when there is only one screen. |
| `tab_strip_labels`| string  | no       | `"below"` | What a tab with an `icon` shows besides it. `"below"`: the title, small, under the icon, ending in "…" when it is too long. `"none"`: the icon alone, larger. A strip lower than 47 has no room for the title and shows the icon alone; one lower than 28 has no room for the icon and shows the titles. A tab without an icon shows its title in either case. A device draws a value it does not know as `"below"`. Ignored when there is only one screen. |
| `display`         | object  | no       | —       | Backlight power-save. `display.idle_timeout_sec` (uint): seconds of no touch before the backlight dims; `0` or omitted disables the dimmer. `display.idle_dim_pct` (uint 0-100, default 0 = fully off): brightness while idle. While dimmed the device covers the layout with a "TAP TO WAKE" overlay so the first wake-tap can't accidentally hit a widget underneath. **Day/night gating**: the dimmer only engages at night, driven by SignalK `environment.mode` (`"day"`/`"night"`, subscribed automatically) as published by the `signalk-espos-manager` plugin, which computes it offline from `navigation.position` with `@openwaters/almanac` (`day` from sunrise to sunset); `signalk-derived-data`'s Sun calculation publishes the same path and works too. Fail-safe to always-on until SK has delivered a value (so a server without either plugin, or without a position, just leaves the panel bright). Wake sources: any touch, any incoming notification (escalation only), a fresh layout push. All three re-arm the idle timer. Capability advertised by `/hello.display.idle_timeout = true` + `idle_dim_pct = true`. |
| `theme`           | object  | no       | —       | Panel colors, see [Themes](#themes). |
| `stale_s`         | number  | no       | `0`     | Seconds a number on screen may go without an update before it shows as a dash, see [Values that stop](#values-that-stop). `0` leaves it to the server. At most 86400. |
| `voice`           | object  | no       | —       | The voice satellite. `voice.enabled` (bool): run it, so an orchestrator can connect, speak through the panel and take push-to-talk. `voice.wake` (bool, default `true`): listen for the wake word as well; `false` leaves push-to-talk only. With `enabled: false`, nothing listens: the satellite's port (10700) is closed, WakeNet is not loaded and the panel does not ask the server for a wake service. With `enabled` omitted, the panel decides from the widgets: voice runs when the layout has a `voice` or `mic` widget, and not otherwise; the built-in default layout has neither. Alert chimes do not depend on it. Changing it on a push takes effect without a restart. The panel's own switch (`cockpit.voice`, off on a new panel) comes first: while it is off, the satellite does not run whatever this object says. Capability advertised by `/hello.voice_config`. |
| `screens`         | array   | yes      | —       | At least one screen.                                 |

On a layout with more than one screen, a horizontal swipe on the page shows the next screen (swipe left) or the previous one (swipe right), in tab order; past the last screen it wraps to the first, and back. A swipe that starts on a slider, an arc, a stream or a `button` without `hold_ms`, or that scrolls a list, stays with that widget, and the widget under the finger gets no click. Such a button sends `press_value` the moment it is touched, so a swipe starting on it would end a real press in a page change; it keeps the press until the finger lifts instead. A `button` with `hold_ms` sends nothing if a swipe takes the press before the hold ends.

### Themes

The panel has three color themes: **day** (light, readable in sunlight,
espOS blue accent), **dark** (deep navy, signal-yellow accent, full zone
colors) and **night** (red on black, to keep night vision). `theme` picks
one and can override a few colors:

| Field      | Type   | Default  | Notes |
|------------|--------|----------|-------|
| `mode`     | string | `"auto"` | `auto`, `day`, `dark` or `night`. `auto` follows SignalK `environment.mode` (the same path the idle dimmer reads): night red from sunset, `day_base` by day. Until a value arrives, auto shows `day_base`. |
| `day_base` | string | `"day"`  | What `auto` shows by day: `day` or `dark`. Defaults to `dark` when the layout sets `bg`, `fg` or `accent`, since such colors were picked for the dark panel. |
| `bg`       | string | palette  | Hex screen background. Ignored at night. |
| `fg`       | string | palette  | Hex default text color. Ignored at night. |
| `accent`   | string | palette  | Hex default indicator color (bars, arcs, sliders). Ignored at night. |
| `style`    | string | `"solid"` | `solid` or `glass`. Glass draws widget tiles as frosted glass: a translucent fill, a thin light rim, rounder corners, over a screen that fades towards the accent. Gauges and plain labels without a fill keep their look. At night the rim is the dim red edge and the screen stays black. |

A theme change at sunrise or sunset rebuilds the active layout through the
same staging swap as a push, so the screen never blanks, and stays on the
selected tab. Widgets restart with the rebuild; an `anchor_track` keeps its
swing tail. Zones and notifications use the theme's shades of the same
escalation (night: red shades that brighten with severity). At night a
`label` or `value` tile shows alert and warn as a red border and keeps its
dark fill; alarm and emergency still fill the tile. Per-widget
`bg_color`/`fg_color` apply in every theme.

`/hello.display.themes` lists the accepted modes and `/hello.display.theme`
the one on screen now (`day`, `dark` or `night`). A device without them
ignores `theme.mode`.

The panel's own setting `cockpit.theme` (`auto`, `day`, `dark` or `night`,
in the espOS config API and web UI) wins over `theme.mode` when it is not
`auto`, so a crew member can switch to night at the helm whatever layout is
loaded.

#### Settings menu

The gear at the right end of the status strip opens the panel's settings:
backlight brightness, the theme and screen off. Holding a finger still
for 3 s anywhere but on a control (button, slider, switch, image) opens
it too, which also works when a layout hides the strip; the held press is
dropped, so nothing under the finger fires. The menu writes `cockpit.brightness` and `cockpit.theme` through the
config API and closes itself after 30 s without a touch. Screen off turns the
backlight fully off until the next tap, a layout push or an alarm.

### Screen object

| Field     | Type    | Required | Notes                                |
|-----------|---------|----------|--------------------------------------|
| `id`      | string  | yes      | Unique within the layout.            |
| `title`   | string  | no       | Tab button text. Falls back to `id`. |
| `icon`    | string  | no       | Tab icon, one of the names in `/hello.display.tab_icons`, such as `engine`, `tank` or `anchor`. The tab then shows the icon, with the title under it as `tab_strip_labels` says. An unknown name shows the title alone, as without `icon`. The names are the panel's own: the artwork behind one may change, the name stays. |
| `widgets` | array   | yes      | At least one widget.                 |

### Common widget fields

| Field      | Type    | Required | Default | Notes                                                  |
|------------|---------|----------|---------|--------------------------------------------------------|
| `type`     | string  | yes      | —       | Widget kind. Must be one the device's `/hello` lists.  |
| `id`       | string  | yes      | —       | Unique within the enclosing screen.                    |
| `x`, `y`   | int     | no       | `0`     | Top-left position in device pixels (origin top-left).  |
| `w`, `h`   | int     | no       | `120`, `60` | Pixel size. The sailing instruments default to `240`, `240`. |
| `label`    | string  | no       | —       | Caption text. Semantics depend on widget kind.         |
| `bind`     | string  | no       | —       | SignalK path. Required for everything except a label whose `label` is a fixed string and the kinds that own their paths (`anchor`, `anchor_track`, `chart`, the sailing instruments). |
| `display`  | object  | no       | —       | Value formatting (see below).                          |
| `bg_color` | string  | no       | theme tile color | Hex color (`#rrggbb` or `#rgb`) for the tile background. **SK zones still win** when the path matches one; this is the fallback. Use it for operator-meaningful fixed colors (STOP=red, ACK=yellow) that should be visible even without zone state. |
| `fg_color` | string  | no       | theme text / accent color | Hex color for the value text (label/bar) or arc indicator. Same zone-wins precedence. |

### `display` object

Used by label / arc / bar to format the bound numeric value.

| Field      | Type   | Default | Notes                                                |
|------------|--------|---------|------------------------------------------------------|
| `unit`     | string | `""`    | Suffix appended after the formatted number.          |
| `scale`    | float  | `1.0`   | Multiplier applied before display.                   |
| `offset`   | float  | `0.0`   | Added after `scale`.                                 |
| `decimals` | int    | `1`     | Decimal places.                                      |

Displayed value = `(raw × scale) + offset`, formatted to `decimals`, then `unit` appended.

### Widget kinds

#### `label`
- Extra fields:
  - `show_description` (bool, optional, default `false`) — show the SK meta `description` instead of the formatted value (e.g. a switch-state path reads "BMS DnC" instead of "1.0").
- Renders `label` (caption) above the formatted value from `bind`. If only `label` is set, renders a static caption.
- By default shows the formatted live value from `bind`, same as `value`. Set `show_description` to prefer the SK meta `description` text instead; if the path has no description, falls back to the formatted value.
- `display.font_size` (int, optional) — pick a compiled Montserrat size (14, 16, 20, 28, 36). Otherwise autoscales to the widget's height.
- Subject kind: `Float` if `display` set, else `String`.

#### `value`
- Extra fields:
  - `history_s` (int, optional) — see [History on tap](#history-on-tap).
- Big-number readout tile. Caption (`label`) sits at the top-left; the formatted value fills the centre; the `display.unit` is rendered separately at the bottom-right (so it stays visible even when the value has many digits).
- `display.font_size` (int, optional) — same compiled-Montserrat options as `label`.
- Background follows SK zone state of `bind` (alarm wins over `bg_color`).
- Subject kind: `Float`.

#### `toggle`
- Extra fields: none.
- Renders a caption (`label`) on the left and an LVGL switch on the right.
- Subject kind: `Int` (treats `0` as off, anything else as on). Without a value it greys out and takes no tap, see [Values that stop](#values-that-stop).
- Tap → emits a SignalK PUT to `bind` with the inverted value. The visual switches optimistically and reconciles against the SK echo (~500 ms timeout); if no echo arrives, the switch snaps back to the authoritative subscription value.
- **Local action sentinel** `bind: "@audio_mute"` — instead of a SignalK path, the toggle becomes a **panel-local audio mute**. ON = muted: the alert chime is suppressed on this panel (current and future alarms) while alarms still show on the overlay; OFF re-arms sound. No PUT, no subscription — the state is local to this device. `label` defaults to `MUTE CHIME` — the caption names the *action*, so ON = "muting" reads correctly here, unlike the `SPEAKER`/`MIC` tiles which name the hardware and therefore run ON = working.

#### `arc`
- Extra fields:
  - `min`, `max` (float, required) — value range mapped to the arc sweep.
  - `start_angle` (int, default `135`), `end_angle` (int, default `45`) — degrees; 0° is east, sweep is clockwise.
  - `ticks` (int, optional) — N evenly-spaced major tick marks around the arc. `0` or omitted = none. Drawn just inside the arc ring's inner edge so the ring (painted on top) can't cover them.
  - `tick_labels` (bool, optional, default `false`) — print each tick's display-space value next to it, in the same muted color as the tick itself. Where the numbers leave too little room for the reading in the middle, the reading is drawn smaller; a number that would cover it even then is left out. Rendered by the firmware (and, via the shared `widget_factory.cpp`, the designer's WASM preview) — there is no separate designer-side rendering path.
  - `history_s` (int, optional) — see [History on tap](#history-on-tap).
  - `bands` (array, optional) — advisory colored ring drawn just inside the arc track, under the tick marks. Each entry is `{from, to, color}` where `from`/`to` are in display-space (after the widget's `display.scale` / `offset`) and `color` is a hex string. Bands and SK zones coexist: bands are author-defined "good/warn/critical" ranges; the indicator color still follows live SK zones.
- Renders a circular arc forced into the largest square that fits inside `w × h`; caption (`label`) and formatted value are centred inside.
- Subject kind: `Float`.

#### `bar`
- Extra fields:
  - `min`, `max` (float, required) — value range.
  - `vertical` (bool, default `false`).
  - `history_s` (int, optional) — see [History on tap](#history-on-tap).
- Subject kind: `Float`.

#### History on tap
- `value`, `arc` and `bar` take `history_s` (seconds, 60 to 86400). With it the panel records the reading in the background, as a `trend` with that `bind` and `window_s` would, and a tap on the tile opens a window over the page with the reading's trend: the line, the area under it and min · Ø · max, in the tile's `label` and `display`. A tap anywhere closes the window; it also closes after a minute and when a new layout arrives. Without `history_s` (the default) the tile records nothing and ignores taps.
- The record starts when the layout is shown and lives in the panel's memory: it starts over after a restart. A `trend` without `bind2` and a tile with the same `bind` and window share one record.

#### `bargroup`
- Extra fields:
  - `bars` (array, required) — at least one sub-bar. Each entry is `{label, bind, min, max, display?}`. Each sub-bar binds to its own SK path with its own range and display formatting, and gets its own SK-zone tinting independently.
- Renders the group caption (top-level `label`) at the top-left and lays out the bars in equal-width slots beneath. Each bar fills bottom-up; the per-bar `label` prints below it.
- No top-level `bind` — the widget is a pure container. `bg_color` / `fg_color` apply to the container; per-sub-bar fill colors come from zones (or the theme accent fallback).

#### `notifications`
- Tabular viewer for the device's notifications registry (the set of
  `notifications.*` paths the device has seen, with their current
  `{state, message}`). No `bind` field — the data source is always
  the notifications registry.
- Extra fields:
  - `max_rows` (int, default `8`) — cap on rows rendered.
  - `row_height` (int, default `28`) — pixel height per row. When the
    rendered rows exceed the tile geometry, the body scrolls
    vertically (touch-drag on the device).
  - `columns` (array, required) — each entry `{label, field, width?, format?}`. `field` is a dotted path into the row object (`path`, `state`, `message`, `createdAt`). `format` is a printf-style template applied client-side (designer only; firmware shows raw text).
  - `row_color_field` (string, optional) — name of a row field whose value names a notification state (`alert`/`warn`/`alarm`/`emergency`, and optionally `normal`/`nominal` when `include_cleared` is set). When set, each row's background is tinted per the maritime palette and the row text auto-flips to dark for legibility.
  - `include_cleared` (bool, default `false`) — include rows in cleared states (`normal` / `nominal`) as well. Default is **pending only** so the list matches the device's "what needs attention" view; set `true` for an audit-style snapshot of every known notification path.
- Re-renders on every notification-registry change. Rows are sorted
  by severity descending (emergency / alarm / warn / alert /
  normal / nominal), so anything that needs attention floats to
  the top. Caption (top-level `label`) sits above a column-header
  row; rows fill the rest of the tile.

#### `button`
- Extra fields:
  - `bind` (string, required) — SK path to PUT.
  - `press_value` (bool|int|float|string, required) — value sent on press.
  - `release_value` (bool|int|float|string, optional) — value sent on release. Omit for one-shot actions like ACK.
  - `hold_ms` (int, optional) — when set, the press_value PUT only fires after the button has been held this long; releasing earlier cancels with no PUT. Use as a safety latch for STOP or anchor release.
  - `bg_color`, `fg_color` (string, optional) — fixed colors (see Common widget fields).
- Renders a centered caption on a tinted tile. Press dims the tile to ~70% opacity for visual feedback; release restores opacity.
- A finger that slides off the button keeps the press until it lifts. When the panel takes the press away (a page swipe, a page change from `POST /screen`, the settings menu, a new layout replacing the one on screen), the button never sees the lift and ends the press there: a pending hold is cancelled with no PUT, and a press already sent is followed by its `release_value` PUT, if the button has one, so the value does not stay pressed.
- **Local action sentinel** `bind: "@drop_here"` — instead of a PUT, dropping the anchor at the boat's current fix. The panel can't compose a lat/lon from a fixed `press_value`, so on press it fetches `navigation.position` over authenticated SK REST and PUTs `{latitude, longitude}` to `navigation.anchor.position` (the anchor-alarm plugin drops there). `press_value` is ignored; set a `hold_ms` (e.g. 800) as a safety latch. Pairs with the RAISE button (`bind: navigation.anchor.position`, `press_value: null`).

#### `anchor`
- Anchor-watch dial: a compass rose with a needle pointing to the dropped anchor and a radius ring showing how close the boat is to the alarm limit.
- Takes **no `bind`** — it owns a fixed SK path family published by an anchor-alarm plugin:
  - `navigation.anchor.apparentBearing` (rad) — needle, boat-relative (0 = dead ahead, so up on the rose; clockwise = starboard). Needle hides when there's no value (no heading source).
  - `navigation.anchor.currentRadius` / `navigation.anchor.maxRadius` (m) — the ring fills `current / max` and the centre shows `currentRadius`. Ring **colour** is by absolute margin to the limit: green when comfortably inside, yellow within 3 m of `maxRadius`, red once `currentRadius` exceeds `maxRadius` (dragging).
  - `navigation.anchor.state` (`"on"` / `"off"`) — anchoring is active when `state` is `"on"` **or** `maxRadius` is positive (so the dial comes alive from the REST cold-start seed, which doesn't carry the string `state`). When neither holds, the dial dims, the needle hides, and the centre reads **ANCHOR UP**.
- Extra fields:
  - `display` (object, optional) — scales/units the centre distance text (defaults to metres, the SK unit).
  - `bg_color`, `fg_color` (string, optional) — fixed colors (see Common widget fields).
- The drag alarm itself is **not** part of this widget — it rides `notifications.navigation.anchor` and is handled by the notifications registry + alert overlay.

#### `wind`
- Wind instrument: a boat-relative dial with apparent wind as a filled pointer and true wind as a hollow one, the apparent wind speed in the centre and the close-hauled sectors (20 to 60°) in green to starboard and red to port; the reaching sectors (100 to 160°) are drawn faint.
- Takes **no `bind`**; it owns `environment.wind.angleApparent` (rad, positive to starboard), `environment.wind.speedApparent` (m/s), with `true_wind` also `environment.wind.angleTrueWater` and `environment.wind.speedTrue`, and with `target_angle` `performance.targetAngle` plus `environment.wind.angleTrueWater` (the dot needs the tack), even when `true_wind` is false.
- Extra fields:
  - `range` (string, optional) — `"full"` (default) or `"close"`, which spreads ±60° over the dial for upwind work; wider angles stop at the end of the scale.
  - `true_wind` (bool, optional, default `true`) — the true wind marker and the TWS readout.
  - `target_angle` (bool, optional, default `false`) — a dot at `performance.targetAngle` (rad) on the tack the boat is on, the true wind angle that gives the best VMG. With `range: "close"` a target beyond 60° is off the scale and not drawn.
  - `display` (object, optional) — speed scale, decimals and unit; defaults to knots (`scale` 1.943844, `unit` "kn").
  - `label`, `bg_color`, `fg_color` (optional) — see Common widget fields; `fg_color` colours the speed.

#### `compass`
- Compass: a rose that turns with the heading under a fixed lubber mark, the heading in the centre, a diamond for COG, a green dot for the bearing to the active waypoint and optionally a grey pointer for the true wind direction.
- Takes **no `bind`**. `heading_ref` picks the family: `"magnetic"` (default) reads `navigation.headingMagnetic`, `navigation.courseOverGroundMagnetic`, `navigation.course.calcValues.bearingMagnetic` and `environment.wind.directionMagnetic`; `"true"` the `…True` paths.
- Extra fields:
  - `heading_ref` (string, optional) — `"magnetic"` or `"true"`.
  - `markers` (array of strings, optional) — any of `"cog"`, `"waypoint"`, `"wind"`; default `["cog", "waypoint"]`. A marker whose path has no value is not drawn.
  - `label`, `bg_color`, `fg_color` (optional).

#### `heel`
- Heel and trim: the hull seen from astern leans with the roll over a ±40° scale (spread over ±60° of arc so small angles read), with a mark at the largest roll of the last minute and the trim (pitch) as text.
- Takes **no `bind`**; it reads `roll` and `pitch` from `navigation.attitude` (one object `{roll, pitch, yaw}`, rad; roll positive to starboard, pitch positive bow up).
- Extra fields:
  - `warn_heel` (number, optional, default 25) — degrees from which the scale is drawn orange, 1 to 40 (larger values are drawn at 40).
  - `label`, `bg_color`, `fg_color` (optional).

#### `performance`
- Polar performance: speed through water in the centre and an arc filled to its share of the polar target speed (0 to 120 %, the 95 to 105 % band marked green), with the target and VMG below.
- Takes **no `bind`**; it owns `navigation.speedThroughWater`, `performance.polarSpeed` and `performance.velocityMadeGood` (m/s), which a performance plugin on the server computes from the boat's polar.
- Extra fields:
  - `display` (object, optional) — speed scale, decimals and unit; knots by default.
  - `label`, `bg_color`, `fg_color` (optional).

#### `rudder`
- Rudder angle: a pointer swinging over a half circle, port red, starboard green, with the angle and side as text.
- Takes **no `bind`**; it owns `steering.rudderAngle` (rad, positive to starboard).
- Extra fields:
  - `max` (number, optional, default 40) — degrees at the ends of the scale, 5 to 90 (values outside are drawn at the nearer limit).
  - `label`, `bg_color`, `fg_color` (optional).

The main reading (wind speed, heading, speed through water, rudder angle) takes the colour of its path's SK zone when one matches, over `fg_color`; the heel reads a field of `navigation.attitude`, which has no zones. All five draw a compact version under 130 px on the shorter side, the size of a tile in a plotter's widget bar: no scale labels, no captions or secondary values, the main reading kept.

#### `heading_tape`
- A horizontal compass tape: the scale runs past a fixed lubber line in the middle, the heading in large type above it. Along the foot of the tape a diamond marks the COG, a green dot the bearing to the active waypoint, a notched block the autopilot's heading target (only while it steers to a heading, not to a wind angle) and optionally a grey triangle the true wind direction. A marker off the visible span sits at the nearer edge, so the way to turn still shows. Wider than 300 px it also prints COG and the autopilot target (or BTW) beside the heading.
- Takes **no `bind`**; a layout that gives one is rejected. `heading_ref` picks the family as for `compass`; the autopilot marker reads `steering.autopilot.target` (rad), `steering.autopilot.target.headingMagnetic` and `.headingTrue`, `navigation.magneticVariation`, `steering.autopilot.mode`, `steering.autopilot.state` and `steering.autopilot.engaged`. The target is turned into the tape's reference as on the `autopilot` dial: where it equals one of the named headings the panel knows its reference, and a target in the other reference than `heading_ref` is converted with the variation; without a variation such a target gets no mark. A target whose reference is not known is taken to be in that of `heading_ref`.
- Extra fields:
  - `heading_ref` (string, optional) — `"magnetic"` (default) or `"true"`.
  - `markers` (array of strings, optional) — any of `"cog"`, `"waypoint"`, `"autopilot"`, `"wind"`; default `["cog", "waypoint", "autopilot"]`.
  - `span` (number, optional, default 90) — degrees across the tape, 20 to 180.
  - `label`, `bg_color`, `fg_color` (optional).
- Under 90 px high it draws the compact form: the heading in a box on the lubber line.
- Subject kinds: `Float` for the angles, `String` for the autopilot mode and state, `Int` for `engaged`, like a `toggle` on the same path.

#### `autopilot`
- Remote for the default autopilot through the Signal K **v2 autopilot API** (`/signalk/v2/api/vessels/self/autopilots/_default/…`), which a provider plugin (pypilot, Raymarine and others) serves. The panel shows the pilot's state top right (`STANDBY`, `AUTO`, `WIND`, `TRACK`, `OFF-LINE`, or `NO PILOT` before any value arrived), the set course against the heading, the rudder and the next waypoint as far as the tile has room (below), and two rows of buttons:
  - `-10`, `-1`, `+1`, `+10` — `PUT …/target/adjust` with `{"value": n, "units": "deg"}`, positive to starboard as the API defines it (in wind mode the provider turns the wind angle that way). Only while the pilot steers; in standby a tap says so instead. A course change still waiting after two seconds (server slow or gone) is dropped, not applied late.
  - `Standby` — `POST …/disengage`, at once: it goes ahead of anything still waiting and drops it.
  - `Auto`, `Wind`, `Track` — the first tap arms the button (it turns yellow and reads `Confirm`), a second tap within four seconds acts: `Auto` sends `PUT …/mode` `{"value": "compass"}` and, once the server took it, `POST …/engage`; `Wind` the same with `"wind"`; `Track` `POST …/courseCurrentPoint` (steer to the active destination). A tap on the mode the pilot already steers in does nothing.
  - `Tack port`, `Tack stbd` — above the two rows, only while the pilot can tack: it steers and lists `tack` in `steering.autopilot.availableActions`, or that path has no value and it steers in wind mode. An empty list means no action right now, so no buttons. Armed and confirmed like the modes, then `POST …/tack/port` or `…/tack/starboard`, the side the boat turns to. A tack still waiting after two seconds is dropped. They take their room from the reading, so a tile under 216 px high never shows them.
- The reading above the buttons:
  - **Dial:** a compass card that turns under a grey mark at the top, the bow. The arrow is the course to steer, so on course the tips of both meet, and a band along the card shows how far the boat is off it. In wind mode the arrow is the turn that brings the wind to the set angle, and a hollow triangle on the card's edge is the apparent wind, red from port and green from starboard; for a true wind mode there is no arrow. The API does not say whether `target` is magnetic or true. Where it equals `steering.autopilot.target.headingMagnetic` or `.headingTrue` the panel knows, and turns it into the reference of `heading_ref` with `navigation.magneticVariation` (without one there is no arrow, and the number says `M` or `T`); until it has equalled one, the panel takes it to be in that reference. A reference once known changes only after five seconds of the other match, or of none, which is taken as not known again. There is no arrow either before the mode is known, or in a mode that is none of the three. The card is a half circle where the height allows it and a flatter arc where it does not. Under 72 px of reading the tile shows the numbers alone.
  - **Numbers:** the target large (a heading, or a wind angle as `38° port` in wind mode; the heading while in standby), and the heading, the apparent wind angle and the waypoint as room permits.
  - **Rudder:** a bar from amidships, red to port and green to starboard, full at 35°. A boat without `steering.rudderAngle` keeps the room for the dial.
  - **Waypoint**, while the course API has a destination: its distance, the point's number in the route, the bearing (also a green dot on the card), the cross track error with the boat beside the track line (a tenth of a nautical mile to each end) and the time to go.
- Buttons light up from the subscription only, never on the tap: the mode the pilot steers in is filled with the accent. When the server does not answer 2xx, the widget shows "No answer from the autopilot" for a few seconds.
- Takes **no `bind`**; a layout that gives one is rejected. It reads `steering.autopilot.state`, `steering.autopilot.mode` (strings), `steering.autopilot.target` (rad), `steering.autopilot.target.headingMagnetic` and `.headingTrue`, `navigation.magneticVariation`, `steering.autopilot.engaged` (bool), the heading of `heading_ref` and, for the tack buttons, `steering.autopilot.availableActions` (an array of action ids, kept as its JSON text). A tile with at least 64 px of reading adds `navigation.course.calcValues.distance`; one with 72 px `environment.wind.angleApparent` and `navigation.course.calcValues.bearingMagnetic` or `.bearingTrue`; one with 86 px `steering.rudderAngle`. Where more of the waypoint fits (from 300 px wide with 114 px of reading, and in very wide or very tall tiles) `.crossTrackError`, `.timeToGo` and the fields `pointIndex` and `pointTotal` of `navigation.course.activeRoute` join them: 17 paths then, 13 at the default size. Providers name modes differently; the widget reads a mode containing `wind` as wind, `route`, `gps`, `track` or `nav` as track, and `compass`, `auto` or `heading` as auto.
- Extra fields:
  - `modes` (array of strings, optional) — which of `"auto"`, `"wind"`, `"track"` get a button; default all three. `Standby` is always there.
  - `tack` (bool, optional, default `true`) — `false` leaves the tack buttons out.
  - `heading_ref` (string, optional) — `"magnetic"` (default) or `"true"`, for the heading shown.
  - `label` (default `Autopilot`), `bg_color`, `fg_color` (optional).
- Buttons are at least 44 px high; the default size is 320 × 260. From about 350 × 320 the dial also stays beside the tack buttons.
- The panel sends the requests in order from its own task. Standby leaves at once from a second task, drops what waits and cancels the engage that would follow a mode change still under way. A browser display hands them to the page as `Module.jlpApi(method, path, json)`, which sends them as the signed-in user and returns whether the server answered 2xx (a boolean or a promise of one).
- The server publishes only the default pilot under `steering.autopilot.*`, so the widget drives that one. The panel asks for its id (`autopilots/_providers/_default`) before a mode change and sends the mode and the engage to that id, so a default changed in between cannot split them; a browser display sends both to `_default`.

#### `chart`
- A nautical chart around the own vessel, **north up**, with the boat in the middle, its course vector (six minutes ahead) and the AIS targets around it. `+` and `−` buttons in the bottom right corner zoom; the zoom level is shown top left.
- The chart itself comes from the [signalk-espos-charts](https://github.com/signalk-espOS/signalk-espos-charts) plugin on the Signal K server: it draws the server's charts (Open Data Charts, ENCs from charts-provider-simple, raster charts) into 256 px tiles in the panel's theme (`day`, `dark`, `night` in red), which the panel fetches from `/plugins/signalk-espos-charts/tiles/…` as RGB565 + zlib and keeps in a small PSRAM cache. Without the plugin the widget shows only the own vessel on the plain background: the AIS targets come from the plugin too.
- AIS targets come from the plugin's `/plugins/signalk-espos-charts/targets`, every two seconds: the panel does not subscribe to `vessels.*`. A target is drawn as a triangle along its heading (or COG) with its course vector, in the warn or alarm colour when its CPA and TCPA are inside the plugin's limits or a `notifications.navigation.closestApproach` says so, hollow and grey when lost.
- Takes **no `bind`**; it owns `navigation.position` (fields `latitude` and `longitude`), `navigation.courseOverGroundTrue`, `navigation.speedOverGround` and `navigation.headingTrue`. Without a position it shows "No position".
- Extra fields:
  - `chart` (string, default `"auto"`) — a chart id from the plugin's `/charts`, or `auto` for all vector charts (all raster charts when there are none). Letters, digits, `-`, `_` and `.` only.
  - `zoom` (int, default `14`, 3..18) — the starting zoom.
  - `ais` (bool, default `true`) — draw AIS targets.
  - `ais_range` (number, default `6`, 0.5..50) — nautical miles around the boat to fetch targets for.
  - `label`, `bg_color` (optional); `fg_color` (optional) colours the own vessel and its course vector, the theme's accent by default.
- Subject kind: `Float` (all five).

#### `anchor_track`
- Anchor-swing plot, **north up**: the anchor at centre, the watch-zone ring, and the boat's recent track around it (the "cycle" the anchor-alarm webapp shows). The frame is geographically fixed (north at top), so the swing reflects real wind/current shifts, not the boat's heading.
- Takes **no `bind`** — it owns the same SK path family as `anchor`, but uses the **true** bearing:
  - `navigation.anchor.bearingTrue` (rad, 0 = North) — plots each sample at the boat's compass position relative to the anchor.
  - `navigation.anchor.currentRadius` / `navigation.anchor.maxRadius` (m) — `current / max` positions the boat relative to the fixed boundary circle (`maxRadius` = the circle). The boundary circle is **labelled with `maxRadius`** (chain out) and the boundary + boat dot colour follow the same drag-margin palette as `anchor` (green inside, yellow near the limit, red once `currentRadius` exceeds `maxRadius`).
  - `navigation.anchor.state` — same `"on"` / `maxRadius > 0` gating as `anchor`; when idle the plot clears and the caption reads **ANCHOR UP**.
- **Live tail only**: the track is built from samples received since the widget loaded (a rolling buffer, ~256 points), not the whole anchoring session (which would need the SK History API). The track **fades with age** — newest bright, oldest dim.
- Extra fields: `display` (distance-text scaling), `fg_color` (track colour). Same as `anchor`.

#### `voice`
- Press-and-hold push-to-talk button for the on-board Wyoming voice satellite. The widget itself only does two things: it drives the satellite's PTT held-state — **held on press, released on lift or when the press is lost** — and it reflects the satellite's state in the caption. It takes **no `bind`** and never touches SignalK — it is a panel-local action, like the `@audio_mute` toggle.
- What happens while held is the satellite's job (espOS `espos_voice`), not the widget's: the satellite streams the panel mic to the orchestrator (signalk-wyoming / Home Assistant), which transcribes it and publishes the text to `voice.command`. The panel never publishes.
- Caption by satellite state: the configured `label` (default `TALK`) when idle, **`LISTENING`** (green) once a pipeline is active, `…` (grey) when no orchestrator is connected.
- Requires an orchestrator to have armed the satellite (`run-satellite`); when the satellite is output-only (`pause-satellite`) a press is a no-op.
- Requires voice on in the layout. A layout that leaves `voice.enabled` out gets it because of this widget; one that sets it to `false` shows `…` here.
- Extra fields: `label` (idle caption, default `TALK`), `bg_color`, `fg_color`.

#### `speaker`

- Panel-local speaker switch. **ON = you hear things, OFF = silent.** Off holds the audio power amp disabled, so **all** panel output — TTS/voice replies and alert chimes — goes quiet. Defaults to ON. No `bind`, no SignalK; a "quiet helm" switch.
- Extra fields: `label` (default `SPEAKER`), `bg_color`, `fg_color`.
- `mute_speaker` is accepted as a legacy alias so existing layouts keep rendering. New layouts should use `speaker`.

#### `mic`

- Panel-local mic switch / privacy control. **ON = mic live, OFF = the mic never streams** (push-to-talk and wake-word both suppressed). Defaults to ON. No `bind`, no SignalK.
- Like `voice`, it turns voice on in a layout that leaves `voice.enabled` out. To switch voice off for good rather than mute it, set `voice.enabled` to `false`.
- Extra fields: `label` (default `MIC`), `bg_color`, `fg_color`.
- `mute_mic` is accepted as a legacy alias. New layouts should use `mic`.

#### `volume`
- Draggable speaker-volume slider (0–100), applied at the codec. Panel-local; caption above the bar. No `bind`.
- Extra fields: `label` (default `VOLUME`), `bg_color` (tile), `fg_color` (slider indicator/knob).

#### `slider`
- `volume`'s look and feel — caption above a full-width draggable slider — bound to an arbitrary SK path instead of the panel's own audio codec.
- Extra fields:
  - `bind` (string, required) — SK path read AND written (unlike `bar`/`arc`, which are read-only).
  - `min`, `max` (float, required) — value range, in display-space (after `display.scale`/`offset`), same convention as `bar`/`arc`.
  - `display` (object, optional) — `scale`/`offset` map the path's raw unit onto the slider's `min`–`max` UI range (e.g. `scale: 100` for a path reported as a 0–1 ratio); `decimals`/`unit` are accepted for schema parity with `bar`/`arc` but unused here — the widget shows no value text, only the knob position.
  - `bg_color` (tile), `fg_color` (slider indicator/knob, overridden by SK zone color when the bound path has zones).
- **Local action sentinel** `bind: "@brightness"` — instead of a SignalK path, the slider becomes this **panel's backlight control**, 5–100 %. It is the same `cockpit.brightness` setting the config API exposes: dragging previews the level on the backlight at once, releasing persists it, so it survives a reboot and the idle dimmer restores it on the next wake. A change made elsewhere (the config API, the designer) moves the knob. No SignalK PUT and no SignalK subscription. `min`, `max` and `display` are ignored; the range is the setting's. One per layout.
- Subject kind: `Float`. Without a value (not `@brightness`) it is dimmed and cannot be dragged, see [Values that stop](#values-that-stop).
- While the operator is dragging, the knob follows the touch and ignores subject updates so an in-flight SK echo can't fight the gesture. Releasing (or a press lost off the widget) computes the raw value from the knob position (inverse of the display transform) and PUTs it once, then the widget resumes following the subject — which silently corrects the knob if the PUT is ever rejected. No separate reconcile timer.

#### `stream`

- Remote view: shows a live MJPEG stream rendered on the SignalK box (the
  `signalk-esp32-stream` plugin captures a webapp — Freeboard-SK, KIP,
  Grafana — with Xvfb + Chromium + ffmpeg) and forwards touches back, so the
  panel can display things it cannot render natively. No `bind`, no SignalK
  data path.
- Wire protocol (v2): TCP to `host:port`, frames as `[u32 BE length][baseline
  JPEG]`; the panel sends a **1-byte ACK after each frame is handed to the
  renderer and the server sends only the latest frame per ACK** — at most one
  frame is in flight, which self-paces the fps to the panel and avoids the
  sustained-inbound-TCP profile that wedges the esp-hosted SDIO link
  (esp-hosted-mcu#184). Frames are decoded by the P4's hardware JPEG engine
  (baseline JPEG only, ≤128 KB per frame).
- **Streams only while its screen is visible.** Switching to another tab (or
  a layout swap that drops the widget) closes the TCP connection; switching
  back reconnects (1 s → 10 s backoff, "connecting…"/"no signal" caption over
  the last frame meanwhile). Only one stream widget decodes at a time — the
  hardware decoder and the client are singletons.
- Touch: while the screen is visible, presses on the widget are forwarded as
  8-byte UDP packets to `host:touch_port` (LE `u16 x`, `u16 y`, `u8 type`
  0=down/1=move/2=up, 3 pad) in **capture coordinates** — the capture
  resolution must equal the panel resolution (`display.w`×`display.h` from
  `/hello`) for the 1:1 mapping.
- Sized for full-screen use: place it alone on its own screen at the panel
  resolution (`x:0,y:0,w:1024,h:600` on the reference 7B panel); frames are
  shown at native size, not scaled. Frames that are not exactly panel-sized
  are rejected (counted as decode errors) — they would render as garbage
  rows and break the touch mapping.
- Trust model: `host`/`port`/`touch_port` come from the layout JSON, which
  is exactly as trusted as `POST /layout` itself (open on a device without an
  API key, key-protected with one). The override exists so a dedicated capture
  box can serve the stream; anyone who can push a layout can already replace
  the whole UI, so the stream fields add no new trust boundary.
- Extra fields:
  - `host` (string, optional) — stream server; empty/omitted = the SignalK
    server the panel is connected to.
  - `port` (int, default `5004`) — MJPEG TCP port.
  - `touch` (bool, default `true`) — forward touches.
  - `touch_port` (int, default `5005`) — UDP touch port.
  - `bg_color` (letterbox/background), `fg_color` (status caption).

#### `tank`
- A tank's level as a lit tube, a flat bar or a column of segments, with the percentage under it and, given a capacity, the volume ("112 / 180 l").
- Extra fields:
  - `bind` (string, required) — the level as a ratio 0..1, Signal K's `tanks.<type>.<id>.currentLevel`.
  - `style` (string, default `"tube"`) — `tube`, `flat` or `segments`.
  - `fluid` (string, optional) — colour by fluid: `fuel` amber, `freshWater` blue, `blackWater` brown, `wasteWater` grey, `lubrication`, `liveWell`, `baitWell`, `gas`, `ballast`. Omitted, it is read from the path (`tanks.fuel.*` is fuel); unknown, the theme accent. At night every fluid is the same red.
  - `capacity_bind` (string, optional) — the capacity in m³, Signal K's `tanks.<type>.<id>.capacity`.
  - `capacity` (float, optional) — a fixed capacity in display units (litres by default), for a tank whose capacity is not on the server. `capacity_bind` wins once it has a value.
  - `display` (object, optional) — formats the volume, from m³: default `scale: 1000`, `unit: "l"`, `decimals: 0`. US gallons are `scale: 264.172, unit: "gal"`.
  - `fg_color` (optional) — the fluid colour instead of the fluid's (not at night).
- The percentage takes the path's zone colour when a zone other than normal matches (low fuel, a full holding tank).
- Small tiles (under 80 px wide or 150 px high) drop the caption and the volume.
- Subject kind: `Float` (both paths).

#### `battery`
- A battery body filled to the state of charge, a charging bolt while the current is positive, and under it the bound side values with their captions.
- Extra fields:
  - `bind` (string, required) — state of charge as a ratio 0..1, `electrical.batteries.<id>.capacity.stateOfCharge`.
  - `voltage_bind` (string, optional) — volts, `electrical.batteries.<id>.voltage`.
  - `current_bind` (string, optional) — amps, positive while charging, `electrical.batteries.<id>.current`. Drives the bolt.
  - `time_bind` (string, optional) — seconds, `electrical.batteries.<id>.capacity.timeRemaining`.
  - `fg_color` (optional) — fill colour when the SoC path has no zones (not at night).
- The fill takes the SoC path's zone colour; without zones it is green above 50 %, yellow above 25 %, red below.
- Small tiles (under 150 px wide or 110 px high) drop the caption and show only the voltage.
- Subject kind: `Float` (all four paths).

#### `lamp`
- A round status light with a glow in its colour, and its `label` under it or, on a tile at least 1.6 times as wide as high, beside it. Replaces 0..1 bars for switch and alarm states.
- Extra fields:
  - `bind` (string, required) — either a value path, lit while the value is non-zero (a switch state, a flag; read as an integer, so `true`/`false` and whole numbers, and 0.4 counts as 0), or a `notifications.<path>`, lit while that notification is not normal.
  - `active` (string, default `"normal"`) — for a value path, the state colour when lit: `normal` (green), `alert`, `warn`, `alarm`, `emergency`. A high-water sensor is `alarm`.
  - `fg_color` (optional) — the lit colour instead of the state's (not at night).
- A notification lamp shows the notification's own state colour. Alarm and emergency blink, every blinking lamp in step, once a second.
- Subject kind: `Int` for a value path, like `toggle`, so a lamp and a switch can share one; none for a notification. A value lamp without a value is dimmed and unlit, see [Values that stop](#values-that-stop).

#### `trend`
- The reading large, and its recent history as a line with the area under it filled.
- Extra fields:
  - `bind` (string, required) — any numeric path.
  - `window_s` (int, default `600`, 60..86400) — the time the line spans. 120 samples, each the mean of the readings in its slice.
  - `invert` (bool, default `false`) — draws larger values lower and starts the scale at 0, so a depth trend shows the bottom coming up.
  - `min`, `max` (float, optional) — a fixed scale, in display units. Omitted, the scale follows the samples.
  - `limit` (float, optional) — a dashed line at this display value, labelled, in the warn colour (a shoal depth).
  - `bind2` (string, optional) and `display2` (object, optional) — a second line in the accent colour on its own scale, its reading beside the window (TWS under TWD).
  - `stats` (bool, default `true`) — min, mean and max of the window along the bottom, on tiles at least 160 px high.
- The reading takes the path's zone colour when a zone other than normal matches.
- The samples are kept raw and outlive the widget: a theme change or a new layout with the same `bind`, `bind2` and `window_s` keeps the line, even with another `display`. History starts when the widget first shows, not from the server's history. A period without a reading repeats the last one for up to two minutes (or three periods, if longer); after that the line breaks.
- Small tiles (under 180 px wide or 130 px high) show only the reading and the line.
- Subject kind: `Float` (both paths).

#### `position`
- The boat's position as latitude over longitude, longitudes with three degree digits so the lines align. A dash when there is no reading.
- Extra fields:
  - `bind` (string, optional) — a position path, an object `{latitude, longitude}` in degrees; default `navigation.position`. `navigation.course.nextPoint.position` shows the active waypoint.
  - `format` (string, optional) — `"dm"` (default, `54°19.123'N`), `"dms"` (`54°19'07.4"N`) or `"dd"` (`54.31872°N`).
  - `label`, `bg_color`, `fg_color` (optional).
- The type size follows the tile. Subject kind: `Float`, one field subject each for `latitude` and `longitude` (`<path>#latitude`).

#### `clock`
- The time of the display's own clock, in the time zone of its settings (the panel's espOS time zone, the browser's on a browser display). A dash until the clock has been set.
- Takes **no `bind`**.
- Extra fields:
  - `format` (string, optional) — `"hm"` (default, `14:05`), `"hms"`, `"date"` (`2026-12-23`) or `"datetime"` (the time large, the date under it).
  - `utc` (bool, default `false`) — UTC instead of local time.
  - `label`, `bg_color`, `fg_color` (optional).

#### `horizon`
- An artificial horizon: sky and ground split by a line that rolls and moves with the boat, a pitch ladder every 5° (labelled every 10°), a roll scale along the top with a pointer that turns with the horizon, and roll and pitch as text in the bottom corners.
- Takes **no `bind`**; a layout that gives one is rejected. It reads `roll` and `pitch` from `navigation.attitude` (rad; roll positive to starboard, pitch positive bow up), the same field subjects as `heel`.
- Extra fields:
  - `pitch_range` (number, optional, default 20) — degrees of pitch from the middle to the top edge, 5 to 45.
  - `label`, `fg_color` (optional) — `fg_color` colours the lines and text (white by default). Sky and ground follow the theme; at night they are the night palette's dark reds.

#### `select`
- A row of 2 to 6 buttons, one per value of a path, such as a wiper's `off`/`slow`/`fast` or a light's scene. The button matching the path's value is filled with the accent; a tap sends a Signal K PUT with that button's value.
- No optimistic latch: like `toggle`, a button lights only when the server's value says so. A value that matches no button lights none.
- Extra fields:
  - `bind` (string, required) — the path.
  - `options` (array, required) — 2 to 6 entries, each `{"label": "Slow", "value": "slow"}` or a bare value. The value is a string, a number or a boolean and is sent with that JSON type; the label defaults to the value (`On`/`Off` for booleans). The panel sends a value exactly as written, so it refuses a layout with a whole number outside 32 bits, a number outside float range or with more than 6 significant digits, a text value that is empty or `"null"` (those read as no value) or longer than 63 bytes (what the panel keeps of a text path), or two options whose values read the same once the server echoes them, such as `1` and `true` or `"2"` and `2`.
  - `label`, `bg_color` (optional).
- Buttons are at least 44 px high; the widget grows to fit them under its caption.
- Subject kind: `String`: the path's value as text, a number or boolean as its JSON text, which an option matches by value. A path bound as a number elsewhere (a `label`, a `toggle`) cannot also be a `select` in the same layout.

#### `timer`
- A race start countdown: minutes and seconds large, and `Start`/`Pause`, `Sync` and `Reset`. `Sync` rounds the count to the nearest whole minute, as at a minute gun. After zero it counts up (`+0:12`).
- The last minute is drawn in the warn colour, the last ten seconds in the alarm colour, the count after zero in the normal colour.
- Runs on the display alone, nothing is sent to Signal K. The count lives outside the widget, keyed by its `id` and `minutes`: a new layout, a theme change or a page change does not stop it; a restart of the display does.
- Takes **no `bind`**.
- Extra fields:
  - `minutes` (int, optional, default 5) — where the count starts, 1 to 60.
  - `label`, `bg_color`, `fg_color` (optional).

#### `alert`
- One notification as a tile: its name in the corner, its state large (`OK`, `ALERT`, `WARN`, `ALARM`, `EMERGENCY`, a dash while the display has not seen the notification) and, on tiles at least 90 px high, its message. The tile takes the state's colour while the notification is not normal.
- Extra fields:
  - `bind` (string, required) — a `notifications.<path>`, such as `notifications.bilge`.
  - `label` (optional, default the path after `notifications.`), `bg_color`, `fg_color` (optional).
- The alert overlay still raises and acknowledges the notification; the tile only shows it. Subject kind: none.

### Validation rules

A layout MUST be rejected if any of the following holds:

1. `schema` is not `1`.
2. `screens` is missing or empty.
3. Two screens share an `id`.
4. Two widgets in the same screen share an `id`.
5. A widget's `type` is not advertised by the device's `/hello`.
6. A widget declares a `bind` whose subject kind conflicts with another widget binding the same path (e.g. one wants `Int`, another wants `Float`).
7. A widget references a field not in `/hello.widgets[type].fields`.

On rejection the device keeps the previously-active layout and returns `400` (or `422` for kind/field validation, `500` for build failures) with a human-readable `err`.

## Boot priority

A JLP device that has just booted resolves which layout to render in this order. The first one that builds successfully wins; the screen never blanks.

1. **`littlefs`** — the most recently persisted layout from a successful `POST /layout`.
2. **`default`** — a compiled-in minimal layout shipped with the firmware.
3. **`applicationData`** *(async, after boot)* — fetched from `http://<sk-host>:<sk-port>/signalk/v1/applicationData/global/<hostname>/1/layout.json`. If present and different from the active layout, it's applied after the synchronous boot path has already put something on screen.

`POST /layout` always takes precedence at runtime and overwrites the persisted layout on success.

### When a layout crashes the panel

A layout that crashes the panel would otherwise crash it on every boot, since
it is applied before anyone can reach the device. After **3 crashes in a
row** (espOS's crash streak: a panic, a CPU lockup or a watchdog; the first
counts whenever it comes, each further one only within espOS's settle window
of the boot before it, 2 minutes by default), each while a stored or fetched
layout was being built or on screen, the panel sets the stored layout aside.
A crash with only the default up, or with a pushed layout that was being
built or could not be stored, is not the stored layout's and starts the count
over, and so does a push that is stored:

- it boots the compiled-in `default` and does not fetch `applicationData`,
  which is as likely to hold the same layout;
- it shows a notice on screen, reports `layout_set_aside` in `/hello` and
  raises the espOS health warning `layoutSetAside`, which reaches SignalK as a
  notification;
- it stays that way across power cycles until a `POST /layout` is applied and
  persisted.

The set-aside layout is not deleted. A firmware update tries it once more,
because the update may be the fix; if it is not, the next three crashes set
it aside again. That retry needs the firmware version stored when the layout
was set aside; if it could not be stored or read, the layout stays aside
after an update too, and a push is the way to bring a layout back.

## SignalK bindings

The device subscribes to the `bind` paths of the screen shown over a single SignalK WebSocket, and changes the subscriptions when another screen is shown; the server then sends each path's last value at once. A widget that records a history (`trend`, a tile with `history_s`) keeps its paths subscribed on every screen. Updates arrive as deltas; the device updates the corresponding widget on the next render tick. The device takes up to three subscriptions for itself (`notifications.*`, `environment.mode`, and `navigation.datetime` until the clock is set) and reports how many are left for a screen in `/hello` as [`display.subscriptions`](#get-hello): 125 on the ESP32-P4 panel, 93 on the ESP32-S3, 45 on firmware that does not report it. A screen should bind no more paths than that, counted together with the history paths of the whole layout. A path beyond that gets no subscription and shows no reading (see [Values that stop](#values-that-stop)) until it is subscribed, which is tried again on every screen change and when the stream comes back. The designer warns about a screen over the limit.

`bind` values follow SignalK convention: dot-separated paths under `vessels.self.`, e.g. `environment.depth.belowKeel`, `electrical.switches.bank.0.1.state`.

### Values that stop

A value the panel can no longer vouch for goes back to how it looked before its first reading. A number shows no reading: a tile shows a dash (`—`) and drops its zone colour, a bar or an arc falls back to empty, and an instrument shows no reading for that value. A switch state greys out, the way N2KView greys a device that stopped answering: a `toggle` is dimmed, neither on nor off, and takes no tap; a value `lamp` is dimmed and unlit; a `slider` is dimmed and cannot be dragged. Nothing is sent for a control in that state, as no answer could confirm it. The autopilot tiles keep the last `engaged` the pilot reported, also when built while it is gone, as their state and mode say the rest. This happens when:

- **The path has had no value yet** since it was subscribed: the server sends every subscribed path's last value at once, so one that stays empty has none on the server either.
- **The server sends `null`.** A sensor with nothing to report (a sounder without a bottom) does that, and so does signalk-server's own staleness check once a path has been quiet longer than its timeout ("Enforce Data Timeouts" in the server's settings, off by default); a plugin may empty a path the same way, as signalk-zigbee does for a device that went unavailable. A text path then reads empty. An NMEA 2000 switch bank reports its state periodically, so with that check on, a bank that drops off the bus greys out its switches.
- **The path got no subscription**, because the page needs more than espOS has free (see [SignalK bindings](#signalk-bindings)).
- **The stream is down for 10 s.** A reconnect within that keeps the numbers; the server sends every subscribed path's last value when the stream comes back.
- **The layout sets `stale_s` and a path on screen has had no update for that long.** A path's own meta wins: `updateContract: "event"` (a value sent only when it changes) or `timeout: 0` is never stale, and a positive `timeout` (seconds) is that path's limit instead. A path counts from the moment its page is shown, so a page shown just now waits a full `stale_s` before it blanks a quiet value.

Whole numbers (`Int` subjects: `toggle`, value `lamp`, the autopilot's `engaged`) follow the same rules as numbers, except that `stale_s` alone does not grey them out: it is sized for instruments that update every second, and a switch that reports twice a minute would be locked most of the time. A switch state goes stale on a layout with `stale_s` only past a positive `timeout` in its path's meta. A value that comes back ends the grey state at once. A `button` has no state of its own and never greys out, and neither do texts (`select`, string labels), which read empty instead.

### Meta and zones

The device requests meta in-stream (`sendMeta=all`) and uses two kinds of meta per path:

- **`displayUnits` formula** (preferred when available): inferred `scale` / `offset` / `unit` so a widget without an explicit `display` block still formats sensibly.
- **`zones[]`**: array of `{lower?, upper?, state}` entries where `state ∈ {nominal, alert, warn, alarm, emergency}`. Matching is in **raw SK units** (`lower ≤ raw_value < upper`, or `raw_value == lower` when `lower == upper` for point zones on bool/int paths). Zones are first-match in declaration order. Matching widget's background is tinted per the state, using a maritime-helm escalation palette: nominal/normal → green, alert → yellow, warn → orange, alarm → red, emergency → purple. Widgets without zone meta get the theme default. The shades follow the active [theme](#themes). *Note: this palette is one severity step warmer than the SK spec defaults (which puts alert at blue) — chosen so a glance at the helm reads like a traffic light.*

When the layout's explicit `display` block is present it overrides the path's `displayUnits` formula.

## SignalK PUT (`toggle`)

Tap on a `toggle` widget emits:

```
PUT /signalk/v1/api/vessels/self/<dotted bind path>
{ "value": <inverted current> }
```

over the same WebSocket as a SignalK REST request envelope. The device does **not** send a `source` field — if the path has multiple cached sources, SK rejects the PUT; the layout author or operator is expected to clear stale sources (or the source-disambiguation work in [SK PR #2703](https://github.com/SignalK/signalk-server/pull/2703) needs to be live).

The visual flips optimistically on tap and reconciles against the authoritative subscription value 500 ms later. If no echo lands in time the switch snaps back.

## Alert overlay

A layout-level setting (NOT a widget) configures a full-screen modal that the device pops above the active screen whenever SK delivers a notification with state >= a configured threshold.

Top-level layout fields:

| Field                    | Type   | Default       | Notes                                                  |
|--------------------------|--------|---------------|--------------------------------------------------------|
| `notifications.enabled`  | bool   | `true`        | Master switch for the overlay.                         |
| `notifications.min_state`| string | `"alarm"`     | One of `alert` \| `warn` \| `alarm` \| `emergency`. The default threshold: states at or above it show the modal and chime as the source asks. `levels` overrides it per state. |
| `notifications.ack_method`| string | `"modal"`    | v1: `"modal"` only. Future versions may add `"toast"` for non-blocking auto-dismiss alerts. |
| `notifications.levels`   | object | —             | Optional. Per-state overrides, keyed `alert` \| `warn` \| `alarm` \| `emergency`. A state left out keeps what `min_state` implies. |

Each `levels.<state>` entry takes:

| Field      | Type   | Default from `min_state`              | Notes |
|------------|--------|---------------------------------------|-------|
| `show`     | bool   | `true` at or above `min_state`        | The modal pops for this state. |
| `sound`    | string | `"source"` at or above, else `"off"`  | `off`: never chime. `source`: chime when the notification's SK `method` contains `"sound"`. `always`: chime regardless of `method`. |
| `repeat_s` | int    | `0`                                   | Chime again every so many seconds until the notification is acked, cleared or the panel is muted. Unmuting does not restart them; the next escalation does. `0` plays once. Clamped to 0..3600. |

```json
"notifications": {
  "enabled": true,
  "min_state": "warn",
  "levels": {
    "warn":  { "show": true, "sound": "always" },
    "alarm": { "show": true, "sound": "source", "repeat_s": 10 }
  }
}
```

A designer that writes `levels` also writes `min_state` as the lowest shown state. Firmware without `levels` shows every state from `min_state` up, so a state hidden above a shown one (`warn` shown, `alarm` hidden) still shows there. A dimmed panel wakes only for a state that is shown or would chime; a hidden state that would only chime does not wake a muted panel.

The device subscribes to `notifications.*` and consumes every delta. Notifications in `state: "normal"` / `"nominal"` are treated as cleared and removed from the registry. The most-severe pending notification among the shown states is shown.

ACK: tapping the on-screen ACK button sends a SignalK delta over the WebSocket with `{updates: [{values: [{path: "notifications.<...>", value: {state: "normal", message: "", method: []}}]}]}`. signalk-server's `filterNotifications` interceptor routes the delta to its NotificationManager, which syncs the alarm's state to `normal`; the server then echoes the cleared state back to all clients (including ours). The overlay observes the registry change and either refills with the next-most-severe pending notification or hides. (Note: the server's modern notification API does NOT honour a REST/WS PUT-with-state-normal against the path directly — only the inbound-delta route is wired through.)

The overlay z-order is above the layout content AND above the status overlay strip, so an unacknowledged alarm always remains visible.

## Versioning

Wire schema versions are integers. A schema change that breaks compatibility increments the integer; the device's `/hello.schema` is authoritative. Clients refuse to push to a device whose `schema` they don't understand.

Field additions inside a kind's `fields` list are not breaking — clients ignore unknown fields, devices ignore values they don't recognise. Removing a field, renaming one, or changing its semantics is a schema bump.
