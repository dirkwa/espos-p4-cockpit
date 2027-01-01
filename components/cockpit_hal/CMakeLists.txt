# SPDX-License-Identifier: Apache-2.0
#
# Both board drivers are compiled in, and each one's contents are guarded by
# its CONFIG_COCKPIT_BOARD_* symbol so exactly one provides the panel and the
# shared i2c_bus(). REQUIRES cannot be made conditional on CONFIG_*: component
# CMakeLists run once in early expansion BEFORE Kconfig values exist, and the
# requirements resolved in that pass are the ones used -- an if() here silently
# takes the else branch and the chosen board's headers go missing.
# The target, unlike a CONFIG_* symbol, is known in that early pass.
idf_build_get_property(target IDF_TARGET)
if(target STREQUAL "esp32s3")
    idf_component_register(
        SRCS src/guition.cpp src/ui.cpp
        INCLUDE_DIRS include
        REQUIRES espos_audio lvgl__lvgl esp_lcd
        PRIV_REQUIRES esp_driver_i2c esp_driver_ledc esp_driver_gpio esp_timer espos_health
                      espressif__esp_lcd_st7701 espressif__esp_lcd_panel_io_additions
                      espressif__esp_lcd_touch_gt911)
    # The ST7701 vendor macros leave fields unset.
    set_source_files_properties(src/guition.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
else()
    idf_component_register(
        SRCS src/waveshare_7b.cpp src/waveshare_lcd_x.cpp src/waveshare_audio.cpp src/ui.cpp
        INCLUDE_DIRS include
        REQUIRES espos_audio lvgl__lvgl esp_lcd esp_lcd_ek79007 waveshare__esp_lcd_ili9881c esp_driver_ppa
                 esp_driver_i2s esp_driver_i2c espressif__esp_codec_dev
        PRIV_REQUIRES esp_driver_i2c esp_driver_ledc esp_driver_gpio esp_driver_i2s esp_timer espressif__esp_codec_dev espos_health esp_mm)
endif()
