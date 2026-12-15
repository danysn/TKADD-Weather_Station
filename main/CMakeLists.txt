idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES sensor_types esp_system spi_flash i2c_bus aht20 bmp280 temperature humidity pressure analysis communicate battery power_mgr display esp_timer esp_driver_tsens
)
