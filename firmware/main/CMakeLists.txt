idf_component_register(
    SRCS "main.c" "recorder.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_driver_i2s esp_driver_gpio esp_wifi esp_netif esp_event esp_http_server nvs_flash
)
