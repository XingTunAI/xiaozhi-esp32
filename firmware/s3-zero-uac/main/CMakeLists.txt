idf_component_register(SRCS "main.c" "audio_usb.c" "playback.c" INCLUDE_DIRS "."
    REQUIRES esp_driver_i2s esp_driver_i2c esp_driver_gpio esp_hw_support esp_timer)
idf_component_get_property(tusb_lib espressif__tinyusb COMPONENT_LIB)
target_include_directories(${tusb_lib} PUBLIC "${COMPONENT_DIR}")
