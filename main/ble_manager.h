#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 收到完整 WiFi 凭据时回调 */
typedef void (*ble_provision_cb_t)(const char *ssid, const char *password);

/** BLE 状态特征从外部获取状态的提供者 */
typedef struct {
    bool (*is_wifi_connected)(void);
    bool (*get_ip)(char *buf, size_t len);
} ble_status_provider_t;

/**
 * @brief 初始化 BLE
 * @param cb               配网凭据回调，不能为 NULL
 * @param status_provider  状态查询函数，可为 NULL
 */
esp_err_t ble_manager_init(ble_provision_cb_t cb,
                           const ble_status_provider_t *status_provider);

#ifdef __cplusplus
}
#endif
/* ==== 文件结束 ==== */