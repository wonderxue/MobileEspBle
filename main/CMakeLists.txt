# ---------------------------------------------------------------------------
# ESP-IDF v5.2 及以前：UART/GPIO 等驱动属于旧的 "driver" 组件
# ESP-IDF v5.3 及以后：拆分为 esp_driver_uart / esp_driver_gpio 等
# ---------------------------------------------------------------------------
if(IDF_VERSION_MAJOR GREATER 5 OR
   (IDF_VERSION_MAJOR EQUAL 5 AND IDF_VERSION_MINOR GREATER_EQUAL 3))
    set(DRIVER_REQUIRES esp_driver_uart esp_driver_gpio)
else()
    set(DRIVER_REQUIRES driver)
endif()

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
        esp_http_client
        esp_https_ota
        app_update
        bt
        esp_timer
        json
        mbedtls              # 修复 esp_crt_bundle.h 找不到
        esp_service          # esp_ota_service 事件订阅所需
        ${DRIVER_REQUIRES}
)