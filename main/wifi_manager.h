#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化 WiFi STA（NVS 中若已有配置会尝试连接）
 *        内部会注册事件处理器、创建 netif、启动 esp_wifi。
 *        调用前请先初始化 nvs_flash。
 */
esp_err_t wifi_manager_init(void);

/**
 * @brief 应用 SSID/密码并连接。
 *        如果与上一次完全相同且已连接，会被跳过。
 *
 * @param ssid     以 '\0' 结尾的 SSID（最长 32 字节）
 * @param password 以 '\0' 结尾的密码（开放网络传空字符串，最长 64 字节）
 */
esp_err_t wifi_manager_apply_credentials(const char *ssid, const char *password);

/**
 * @brief 是否已连上 WiFi 并获取到 IP
 */
bool wifi_manager_is_connected(void);

/**
 * @brief 主动启动 HTTP OTA 服务器（通常不需要调用，拿到 IP 后会自动启动）
 */
esp_err_t wifi_manager_start_http_ota(void);

#ifdef __cplusplus
}
#endif