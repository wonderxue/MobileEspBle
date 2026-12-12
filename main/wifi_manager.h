#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t wifi_manager_init(void);
esp_err_t wifi_manager_apply_credentials(const char *ssid, const char *password);
bool      wifi_manager_is_connected(void);
esp_err_t wifi_manager_start_http_ota(void);
bool      wifi_manager_get_ip(char *buf, size_t len);

/**
 * @brief 清除 NVS 中保存的 WiFi 凭据（同时断开当前连接）
 */
esp_err_t wifi_manager_erase_credentials(void);

#ifdef __cplusplus
}
#endif
/* ==== 文件结束 ==== */