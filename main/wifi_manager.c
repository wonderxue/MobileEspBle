#include "wifi_manager.h"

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

static const char *TAG = "wifi_mgr";

#define WIFI_CONNECTED_BIT BIT0

static EventGroupHandle_t s_wifi_event_group;
static wifi_config_t      s_sta_config;
static wifi_config_t      s_last_config;
static bool               s_has_last_config = false;
static httpd_handle_t     s_http_server     = NULL;

/* ============================================================
 *  HTTP OTA
 * ============================================================ */
static const char *INDEX_HTML =
"<!DOCTYPE html><html><head><meta charset='utf-8'><title>ESP32-S3 OTA</title>"
"<style>body{font-family:sans-serif;max-width:640px;margin:40px auto;padding:0 20px}"
"input,button{margin:8px 0;padding:8px;font-size:14px}"
".bar{height:22px;background:#eee;border-radius:4px;overflow:hidden;margin:10px 0}"
".bar>div{height:100%;width:0;background:#4caf50;transition:width .1s}"
"#msg{color:#333}</style></head><body>"
"<h2>ESP32-S3 网页 OTA 升级</h2>"
"<p>当前固件：<b id='ver'>加载中…</b></p>"
"<input type='file' id='file' accept='.bin'>"
"<br><button onclick='upload()'>上传并升级</button>"
"<div class='bar'><div id='bar'></div></div>"
"<p id='msg'></p>"
"<script>"
"fetch('/info').then(r=>r.text()).then(t=>document.getElementById('ver').textContent=t);"
"function upload(){"
"  var f=document.getElementById('file').files[0];"
"  if(!f){alert('请先选择 .bin 固件');return;}"
"  var bar=document.getElementById('bar'),msg=document.getElementById('msg');"
"  var xhr=new XMLHttpRequest();xhr.open('POST','/update');"
"  xhr.upload.onprogress=function(e){if(e.lengthComputable)bar.style.width=(e.loaded/e.total*100)+'%';};"
"  xhr.onload=function(){msg.textContent=xhr.status===200?'升级成功，设备正在重启…':'失败: '+xhr.responseText;};"
"  xhr.onerror=function(){msg.textContent='网络错误';};"
"  xhr.send(f);"
"}"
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
    snprintf(buf, sizeof(buf), "%s v%s (%s %s)",
             app->project_name, app->version, app->date, app->time);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

static esp_err_t update_post_handler(httpd_req_t *req)
{
    esp_ota_handle_t ota_handle = 0;
    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (update_part == NULL) {
        httpd_resp_sendstr(req, "no OTA partition");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "OTA 开始: 分区=%s 大小=0x%" PRIx32 " 总长度=%d",
             update_part->label, update_part->size, req->content_len);

    esp_err_t err = esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin: %s", esp_err_to_name(err));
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
        if (recv_len == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (recv_len <= 0) {
            ESP_LOGE(TAG, "socket 接收错误: %d", recv_len);
            free(buf);
            esp_ota_abort(ota_handle);
            httpd_resp_sendstr(req, "recv error");
            return ESP_FAIL;
        }
        err = esp_ota_write(ota_handle, buf, recv_len);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write: %s", esp_err_to_name(err));
            free(buf);
            esp_ota_abort(ota_handle);
            httpd_resp_sendstr(req, "ota_write failed");
            return ESP_FAIL;
        }
        total += recv_len;
        remaining -= recv_len;
    }
    free(buf);

    if (total == 0) {
        esp_ota_abort(ota_handle);
        httpd_resp_sendstr(req, "empty body");
        return ESP_FAIL;
    }

    err = esp_ota_end(ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end: %s (固件不匹配?)", esp_err_to_name(err));
        httpd_resp_sendstr(req, "ota_end failed");
        return ESP_FAIL;
    }

    err = esp_ota_set_boot_partition(update_part);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_boot_partition: %s", esp_err_to_name(err));
 