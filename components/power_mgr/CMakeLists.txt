idf_component_register(
    SRCS "power_mgr.c" "offline_buffer.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer esp_hw_support esp_driver_gpio
)
