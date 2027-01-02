# SPDX-License-Identifier: Apache-2.0
file(GLOB_RECURSE jlp_sources ${CMAKE_CURRENT_LIST_DIR}/jlp/*.cpp ${CMAKE_CURRENT_LIST_DIR}/jlp/*.c)
# espos_ota is named although nothing here calls it: consumers build with
# MINIMAL_BUILD and espos_start() only starts the optional stacks that are in
# the component list, so dropping it would silently drop OTA.
idf_build_get_property(target IDF_TARGET)
if(target STREQUAL "esp32p4")
    set(p4_only espos_n2k esp_driver_jpeg espos_ble)
endif()
idf_component_register(
    SRCS app_main.cpp ${jlp_sources}
    INCLUDE_DIRS "."
    PRIV_REQUIRES cockpit_hal espos_core espos_event espos_health espos_audio espos_voice
                  esp_app_format espos_config espos_httpd espos_wifi espos_sk espos_ota
                  lvgl__lvgl esp_http_server esp_timer nvs_flash
                  bblanchon__arduinojson espressif__esp_new_jpeg mbedtls ${p4_only})

espos_config_add_descriptor(config/cockpit.json)

if(target STREQUAL "esp32p4")
    # The panel carries the BLE gateway (espos_start() starts it because
    # espos_ble is in the build), but a panel is a display first: it shares
    # the C6's one radio with WiFi and the stream widget, and its internal RAM
    # is tight. So the gateway starts only once the user switches it on, like
    # the panel's other extras (cockpit.voice, cockpit.n2k), and then scans a
    # quarter of the time rather than the gateway firmware's half.
    espos_config_set_default(ble enabled false)
    espos_config_set_default(ble scan_win_ms 80)
endif()
