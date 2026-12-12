#include "wifi_manager.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "esp_log.h"
#include "esp_err.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "wifi_mgr";

#define WIFI_CONNECTED_BIT BIT0

#define WIFI_NVS_NAMESPACE "wifi_cfg"
#define WIFI_NVS_KEY_SSID  "ssid"
#define WIFI_NVS_KEY_PASS  "password"

static EventGroupHandle_t s_wifi_event_group = NULL;
static wifi_config_t      s_sta_config;
static wifi_config_t      s_last_config;
static bool               s_has_last_config = false;
static httpd_handle_t     s_http_server     = NULL;
static char               s_ip_str[16]      = "0.0.0.0";

/* ============================================================
 *  NVS 存取
 * ============================================================ */
static esp_err_t nvs_save_credentials(const char *ssid, const char *password)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(WIFI_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open(rw) 失败: %s", esp_err_to_name(err));
        return err;
    }

    err = nvs_set_str(h, WIFI_NVS_KEY_SSID, ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(h, WIFI_NVS_KEY_PASS, password ? password : "");
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "凭据已保存到 NVS: SSID='%s'", ssid);
    } else {
        ESP_LOGE(TAG, "保存凭据失败: %s", esp_err_to_name(err));
    }
    return err;
}

static bool nvs_load_credentials(char *ssid, size_t ssid_len,
                                 char *pass, size_t pass_len)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }

    size_t len = ssid_len;
    esp_err_t err = nvs_get_str(h, WIFI_NVS_KEY_SSID, ssid, &len);
    if (err != ESP_OK || ssid[0] == '\0') {
        nvs_close(h);
        return false;
    }

    len = pass_len;
    err = nvs_get_str(h, WIFI_NVS_KEY_PASS, pass, &len);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        pass[0] = '\0';
    } else if (err != ESP_OK) {
        nvs_close(h);
        return false;
    }

    nvs_close(h);
    return true;
}

/* ============================================================
 *  HTTP OTA
 * ============================================================ */
static const char *INDEX_HTML =
"<!DOCTYPE html><html><head><meta charset='utf-8'><title>OTA</title></head><body>"
"<h2>ESP32-S3 OTA</h2>"
"<p>固件: <b id='v'>...</b></p>"
"<input type='file' id='f' accept='.bin'><br><br>"
"<button onclick='u()'>上传升级</button>"
"<p id='s'></p>"
"<script>"
"fetch('/info').then(r=>r.text()).then(t=>document.getElementById('v').textContent=t);"
"function u(){"
"var f=document.getElementById('f').files[0];"
"if(!f){alert('请选择 .bin 固件');return;}"
"var x=new XMLHttpRequest();x.open('POST','/update');"
"x.upload.onprogress=function(e){document.getElementById('s').textContent=Math.round(e.loaded/e.total*100)+'%';};"
"x.onload=function(){document.getElementById('s').textContent=x.status===200?'升级成功，重启中...':'失败';};"
"x.send(f);}"
"</script></body></html>";

static esp_err_t root_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t info_get_handler(httpd_req_t *req)
{
    const esp_app_desc_t *app = esp_app_get_description();
    char buf[160];
    snprintf(buf, sizeof(buf), "%s v%s", app->project_name, app->version);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

static esp_err_t update_post_handler(httpd_req_t *req)
{
    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (!update_part) {
        httpd_resp_sendstr(req, "no partition");
        return ESP_FAIL;
    }

    esp_ota_handle_t ota_handle = 0;
    if (esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle) != ESP_OK) {
        httpd_resp_sendstr(req, "ota_begin failed");
        return ESP_FAIL;
    }

    char *buf = malloc(4096);
    if (!buf) {
        esp_ota_abort(ota_handle);
        httpd_resp_sendstr(req, "oom");
        return ESP_FAIL;
    }

    int remaining = req->content_len;
    int total = 0;
    while (remaining > 0) {
        int to_read = remaining < 4096 ? remaining : 4096;
        int recv_len = httpd_req_recv(req, buf, to_read);
        if (recv_len == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (recv_len <= 0) {
            free(buf);
            esp_ota_abort(ota_handle);
            httpd_resp_sendstr(req, "recv error");
            return ESP_FAIL;
        }
        if (esp_ota_write(ota_handle, buf, recv_len) != ESP_OK) {
            free(buf);
            esp_ota_abort(ota_handle);
            httpd_resp_sendstr(req, "write error");
            return ESP_FAIL;
        }
        total += recv_len;
        remaining -= recv_len;
    }
    free(buf);

    if (esp_ota_end(ota_handle) != ESP_OK) {
        httpd_resp_sendstr(req, "ota_end failed");
        return ESP_FAIL;
    }
    if (esp_ota_set_boot_partition(update_part) != ESP_OK) {
        httpd_resp_sendstr(req, "set boot failed");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "OTA 完成 %d 字节，重启", total);
    httpd_resp_sendstr(req, "OK");
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
    return ESP_OK;
}

esp_err_t wifi_manager_start_http_ota(void)
{
    if (s_http_server) return ESP_OK;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers  = 8;
    cfg.lru_purge_enable  = true;
    cfg.recv_wait_timeout = 30;
    cfg.send_wait_timeout = 30;

    if (httpd_start(&s_http_server, &cfg) != ESP_OK) {
        s_http_server = NULL;
        return ESP_FAIL;
    }

    httpd_uri_t root_uri   = {.uri = "/",       .method = HTTP_GET,  .handler = root_get_handler};
    httpd_uri_t info_uri   = {.uri = "/info",   .method = HTTP_GET,  .handler = info_get_handler};
    httpd_uri_t update_uri = {.uri = "/update", .method = HTTP_POST, .handler = update_post_handler};

    httpd_register_uri_handler(s_http_server, &root_uri);
    httpd_register_uri_handler(s_http_server, &info_uri);
    httpd_register_uri_handler(s_http_server, &update_uri);

    ESP_LOGI(TAG, "HTTP OTA 已启动");
    return ESP_OK;
}

/* ============================================================
 *  WiFi 事件
 * ============================================================ */
static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;

    if (event_base == WIFI_EVENT) {
        if (event_id == WIFI_EVENT_STA_START) {
            if (s_sta_config.sta.ssid[0] != 0) {
                esp_wifi_set_config(WIFI_IF_STA, &s_sta_config);
                esp_wifi_connect();
            }
        } else if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
            strncpy(s_ip_str, "0.0.0.0", sizeof(s_ip_str));
            xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
            if (s_sta_config.sta.ssid[0] != 0) {
                vTaskDelay(pdMS_TO_TICKS(2000));
                esp_wifi_connect();
            }
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)event_data;
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&e->ip_info.ip));
        ESP_LOGI(TAG, "IP=%s  →  http://%s/", s_ip_str, s_ip_str);
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        wifi_manager_start_http_ota();
    }
}

/* ============================================================
 *  对外 API
 * ============================================================ */
esp_err_t wifi_manager_init(void)
{
    if (!s_wifi_event_group) {
        s_wifi_event_group = xEventGroupCreate();
        if (!s_wifi_event_group) return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    /* 从 NVS 加载已保存凭据 */
    char ssid[33] = {0};
    char pass[65] = {0};
    if (nvs_load_credentials(ssid, sizeof(ssid), pass, sizeof(pass))) {
        ESP_LOGI(TAG, "从 NVS 加载 WiFi: SSID='%s' (pwd len=%d)",
                 ssid, (int)strlen(pass));

        memset(&s_sta_config, 0, sizeof(s_sta_config));
        strncpy((char *)s_sta_config.sta.ssid, ssid,
                sizeof(s_sta_config.sta.ssid) - 1);
        strncpy((char *)s_sta_config.sta.password, pass,
                sizeof(s_sta_config.sta.password) - 1);
        s_sta_config.sta.threshold.authmode =
            strlen(pass) > 0 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

        s_last_config     = s_sta_config;
        s_has_last_config = true;
    } else {
        ESP_LOGI(TAG, "NVS 中无 WiFi 凭据，等待 BLE 配网");
    }

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "WiFi STA 已启动");
    return ESP_OK;
}

esp_err_t wifi_manager_apply_credentials(const char *ssid, const char *password)
{
    if (!ssid || ssid[0] == '\0') return ESP_ERR_INVALID_ARG;
    if (!password) password = "";

    if (wifi_manager_is_connected() && s_has_last_config &&
        strcmp((const char *)s_last_config.sta.ssid, ssid) == 0 &&
        strcmp((const char *)s_last_config.sta.password, password) == 0) {
        ESP_LOGI(TAG, "已连接且凭据未变化，跳过");
        return ESP_OK;
    }

    nvs_save_credentials(ssid, password);

    memset(&s_sta_config, 0, sizeof(s_sta_config));
    strncpy((char *)s_sta_config.sta.ssid, ssid,
            sizeof(s_sta_config.sta.ssid) - 1);
    strncpy((char *)s_sta_config.sta.password, password,
            sizeof(s_sta_config.sta.password) - 1);
    s_sta_config.sta.threshold.authmode =
        strlen(password) > 0 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    s_last_config     = s_sta_config;
    s_has_last_config = true;

    ESP_LOGI(TAG, "应用 WiFi 配置: %s", ssid);

    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(200));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &s_sta_config));
    return esp_wifi_connect();
}

esp_err_t wifi_manager_erase_credentials(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(WIFI_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        nvs_erase_key(h, WIFI_NVS_KEY_SSID);
        nvs_erase_key(h, WIFI_NVS_KEY_PASS);
        nvs_commit(h);
        nvs_close(h);
    }

    memset(&s_sta_config, 0, sizeof(s_sta_config));
    memset(&s_last_config, 0, sizeof(s_last_config));
    s_has_last_config = false;
    strncpy(s_ip_str, "0.0.0.0", sizeof(s_ip_str));
    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);

    if (esp_wifi_disconnect() != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_disconnect 返回非 OK（可能本来就未连接）");
    }
    ESP_LOGI(TAG, "已清除 NVS 中的 WiFi 凭据");
    return ESP_OK;
}

bool wifi_manager_is_connected(void)
{
    if (!s_wifi_event_group) return false;
    return (xEventGroupGetBits(s_wifi_event_group) & WIFI_CONNECTED_BIT) != 0;
}

bool wifi_manager_get_ip(char *buf, size_t len)
{
    if (!buf || len == 0) return false;
    if (!wifi_manager_is_connected()) {
        snprintf(buf, len, "0.0.0.0");
        return false;
    }
    strncpy(buf, s_ip_str, len - 1);
    buf[len - 1] = '\0';
    return true;
}
/* ==== 文件结束 ==== */