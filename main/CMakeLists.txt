idf_component_register(
    SRCS "main.c" "wifi.c"
    INCLUDE_DIRS "."
    REQUIRES
        rtsp_audio_server
        improv_serial
        esp_app_format
        esp_wifi
        esp_netif
        esp_event
        esp_timer
        nvs_flash
        esp_driver_i2s
        esp_driver_gpio
        log
        freertos
)
