#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_err.h"
#include "esp_system.h"
#include "esp_ota_ops.h"
#include "nvs_flash.h"

#include "wifi_manager.h"
#include "ble_manager.h"

static const char *TAG = "app";

/* BLE 收到完整凭据后调用 WiFi 模块 */
static void on_provision(const char *ssid, const char *password)
{
    ESP_LOGI(TAG, "BLE 配网回调: SSID='%s'", ssid);
    esp_err_t err = wifi_manager_apply_credentials(ssid, password);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi_manager_apply_credentials: %s", esp_err_to_name(err));
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "===============================================");
    ESP_LOGI(TAG, " ESP32-S3 BLE 配网 + WiFi OTA (模块化)");
    ESP_LOGI(TAG, "===============================================");

    // 1) NVS
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    // 2) OTA 回滚检查（首次启动新固件时标记有效）
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state;
    if (esp_ota_get_state_partition(running, &ota_state) == ESP_OK) {
        if (ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
            ESP_LOGI(TAG, "首次启动新固件，标记为有效");
            esp_ota_mark_app_valid_cancel_rollback();
        }
    }

    // 3) 两个模块
    ESP_ERROR_CHECK(wifi_manager_init());
    ESP_ERROR_CHECK(ble_manager_init(on_provision));

    ESP_LOGI(TAG, "系统就绪，等待 BLE 配网...");
}