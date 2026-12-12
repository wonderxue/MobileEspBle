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
esp_err_t wifi_manager_erase_credentials(void);

/**
 * @brief 拉取 README 并解析出最新 OTA 固件 URL（阻塞，建议在后台任务调用）
 * @param out_url  输出缓冲
 * @param len      缓冲大小
 * @return ESP_OK 成功解析；ESP_ERR_NOT_FOUND 未找到链接；其他为网络/解析错误
 */
esp_err_t wifi_manager_fetch_fw_url(char *out_url, size_t len);

/**
 * @brief 从指定 URL 下载固件并写入 OTA 分区（阻塞，调用后设备会重启）
 * @param url  固件直链（.bin）
 * @return ESP_OK 成功（内部会 esp_restart，不返回）；其他为错误
 */
esp_err_t wifi_manager_ota_from_url(const char *url);

#ifdef __cplusplus
}
#endif
/* ==== 文件结束 ==== */