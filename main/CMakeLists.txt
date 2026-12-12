idf_component_register(
    SRCS
        "main.c"
        "wifi_manager.c"
        "ble_manager.c"
    INCLUDE_DIRS "."
    REQUIRES
        nvs_flash
        esp_wifi
        esp_netif
        esp_event
        esp_http_server
        app_update
        bt
        esp_timer
)