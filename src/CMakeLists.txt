idf_component_register(SRCS "main.c" "ws2815.c" "led_output.c" "ota.c" "ble.c" "ble_ota.c" "audio_input.c" "audio_pulse.c" "audio_spectrum.c" "spatial_effect.c" "fire_effect.c" "orbit_effect.c" "graph_effect.c" "effect_config.c" "effect_tuning.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES esp_driver_gpio esp_driver_i2s esp_driver_spi esp_driver_usb_serial_jtag esp_timer
                                     app_update esp_event esp_http_server esp_netif esp_wifi lwip nvs_flash bt mbedtls)
