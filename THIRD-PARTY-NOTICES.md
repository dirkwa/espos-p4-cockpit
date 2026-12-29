# Third-party notices

espos-p4-cockpit is licensed under the Apache License 2.0, see
[LICENSE](LICENSE). The following third-party code is vendored into this
repository under its own licence, which continues to apply to it unchanged:

| Component | Copyright | License |
| --- | --- | --- |
| `components/esp_lcd_st7703` | 2024 Espressif Systems (Shanghai) CO LTD | Apache-2.0 |
| `components/esp_lcd_ek79007` | 2023-2024 Espressif Systems (Shanghai) CO LTD | Apache-2.0 |
| ST7701S init table in `components/cockpit_hal/src/guition.cpp` | ESPHome (`mipi_rgb/models/st7701s.py`) | MIT |
| `components/cockpit_hal/src/ili9881c_init_cmds.inc` | Waveshare, from the `esp32_p4_wifi6_touch_lcd_x` BSP 2.0.3 | Apache-2.0 |
| `main/jlp/fonts/Montserrat-Medium.ttf`, `main/jlp/fonts/jlp_font_*.c` | 2011 The Montserrat Project Authors; the TTF is LVGL 9.6.0's copy of Montserrat Medium, the bitmaps are generated from it | SIL OFL 1.1, text in [`main/jlp/fonts/OFL.txt`](main/jlp/fonts/OFL.txt), attached to every release as `OFL-Montserrat.txt` |
| `main/jlp/fonts/jlp_icons_*.c`, `main/jlp/icons/jlp_icons.{ttf,json}` | OpenBridge Components AS (icons from `@oicl/openbridge-webcomponents` 2.0.0-next.79) and Pictogrammers (Material Design Icons, `@mdi/svg` 7.4.47); outlines converted by `scripts/gen-icons.sh` | Apache-2.0; [`main/jlp/icons/icons.json`](main/jlp/icons/icons.json) names the source of each icon |

Their SPDX headers are retained in the source files.

Libraries resolved at build time (ESP-IDF, espOS, the registry components in
`idf_component.yml`) are not part of this repository, but they are linked into
the published firmware images. espOS lists them with their licences in its
[THIRD-PARTY-NOTICES.md](https://github.com/signalk-espOS/espOS/blob/main/THIRD-PARTY-NOTICES.md);
most are MIT or Apache-2.0. Two need attention when you redistribute an image:

| Component | Used for | License |
| --- | --- | --- |
| `espressif/esp-sr` (WakeNet/AFE) | wake word, through espOS's voice component | Apache-2.0 for the API; the wake-word model binaries (`srmodels.bin`) are under Espressif's own model licence |
| `espressif/esp_new_jpeg` | JPEG encoding of `/screenshot` | Espressif proprietary (binary library); see the component's LICENSE |
