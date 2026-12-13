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

static void on_provision(const char *ssid, const char *password)
{
    ESP_LOGI(TAG, "BLE 配网回调: SSID='%s'", ssid);
    esp_err_t err = wifi_manager_apply_credentials(ssid, password);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi_manager_apply_credentials: %s", esp_err_to_name(err));
    }
}

static const ble_status_provider_t s_status_provider = {
    .is_wifi_connected = wifi_manager_is_connected,
    .get_ip            = wifi_manager_get_ip,
};

void app_main(void)
{
    ESP_LOGI(TAG, "===============================================");
    ESP_LOGI(TAG, " ESP32-S3 BLE 配网 + WiFi OTA + BLE OTA");
    ESP_LOGI(TAG, "===============================================");

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state;
    if (esp_ota_get_state_partition(running, &ota_state) == ESP_OK) {
        if (ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
            ESP_LOGI(TAG, "首次启动新固件，标记为有效");
            esp_ota_mark_app_valid_cancel_rollback();
        }
    }

    // 【关键修复】先启动 BLE，避免被 WiFi 抢占资源导致 259 错误
    ESP_ERROR_CHECK(ble_manager_init(on_provision, &s_status_provider));
    
    // 再启动 WiFi
    ESP_ERROR_CHECK(wifi_manager_init());

    ESP_LOGI(TAG, "系统就绪");
}
/* ==== 文件结束 ==== */