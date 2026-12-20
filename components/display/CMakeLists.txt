idf_component_register(
    SRCS "st7789.c" "tkadd_ui.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_lcd esp_driver_spi esp_driver_gpio esp_timer sensor_types analysis battery
)
