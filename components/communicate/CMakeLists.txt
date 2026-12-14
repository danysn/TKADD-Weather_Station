idf_component_register(
    SRCS "wifi_sta.c" "web_server.c" "ble_adv.c"
    INCLUDE_DIRS "include"
    REQUIRES sensor_types analysis battery esp_wifi esp_netif esp_event nvs_flash esp_http_server bt
)
