#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 收到完整 WiFi 凭据（SSID + 密码都写过）时会被调用。
 * 回调运行在 NimBLE host 任务上下文中，请勿长时间阻塞。
 *
 * @param ssid      WiFi SSID（以 '\0' 结尾）
 * @param password  WiFi 密码（以 '\0' 结尾；开放网络为 ""）
 */
typedef void (*ble_provision_cb_t)(const char *ssid, const char *password);

/**
 * @brief 初始化 NimBLE、注册 GATT 服务、开始广播、启动周期通知任务。
 *
 * @param cb  配网凭据回调，不能为 NULL
 */
esp_err_t ble_manager_init(ble_provision_cb_t cb);

#ifdef __cplusplus
}
#endif