idf_component_register(
    SRCS "improv_serial.c"
    INCLUDE_DIRS "include"
    REQUIRES
        esp_driver_uart
        freertos
        log
)
