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
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "cJSON.h"

static const char *TAG = "wifi_mgr";

#define WIFI_CONNECTED_BIT BIT0

#define WIFI_NVS_NAMESPACE "wifi_cfg"
#define WIFI_NVS_KEY_SSID  "ssid"
#define WIFI_NVS_KEY_PASS  "password"

/* ---- 从 README 解析固件链接的特征串 ---- */
#define FW_URL_FEATURE "esp32s3_ble_ota.bin"
#define README_URL_PLACEHOLDER "<!-- OTA_FW_URL -->"

/* ---- 兜底：Kconfig 未声明时也能编译 ---- */
#ifndef CONFIG_README_URL
#define CONFIG_README_URL ""
#endif
#ifndef CONFIG_VERSIONS_URL
#define CONFIG_VERSIONS_URL ""
#endif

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
    if (err != ESP_OK) return err;

    err = nvs_set_str(h, WIFI_NVS_KEY_SSID, ssid);
    if (err == ESP_OK) err = nvs_set_str(h, WIFI_NVS_KEY_PASS, password ? password : "");
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static bool nvs_load_credentials(char *ssid, size_t ssid_len,
                                 char *pass, size_t pass_len)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return false;

    size_t len = ssid_len;
    esp_err_t err = nvs_get_str(h, WIFI_NVS_KEY_SSID, ssid, &len);
    if (err != ESP_OK || ssid[0] == '\0') { nvs_close(h); return false; }

    len = pass_len;
    err = nvs_get_str(h, WIFI_NVS_KEY_PASS, pass, &len);
    if (err == ESP_ERR_NVS_NOT_FOUND) pass[0] = '\0';
    else if (err != ESP_OK) { nvs_close(h); return false; }

    nvs_close(h);
    return true;
}

/* ============================================================
 *  HTTP 客户端拉取文本
 * ============================================================ */
static esp_err_t http_get_text(const char *url, char *buf, size_t buf_len,
                               int *out_len)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return ESP_FAIL;

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        return err;
    }

    esp_http_client_fetch_headers(client);
    int total = 0;
    while (total < (int)buf_len - 1) {
        int r = esp_http_client_read(client, buf + total, buf_len - 1 - total);
        if (r <= 0) break;
        total += r;
    }
    buf[total] = '\0';
    if (out_len) *out_len = total;

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return (total > 0) ? ESP_OK : ESP_FAIL;
}

/* ============================================================
 *  README 解析（/check-update 用）
 * ============================================================ */
static bool extract_fw_url(const char *readme, char *out, size_t out_len)
{
    const char *p = strstr(readme, README_URL_PLACEHOLDER);
    if (p) {
        p += strlen(README_URL_PLACEHOLDER);
        while (*p == ' ' || *p == '\n' || *p == '\r') p++;
        if (strncmp(p, "https://", 8) == 0) {
            size_t n = 0;
            while (p[n] && p[n] != ' ' && p[n] != '\n' && p[n] != '\r' &&
                   p[n] != ')' && p[n] != ']' && p[n] != '"' && n < out_len - 1) {
                out[n] = p[n]; n++;
            }
            out[n] = '\0';
            if (strstr(out, FW_URL_FEATURE)) return true;
        }
    }

    const char *q = readme;
    while ((q = strstr(q, "https://")) != NULL) {
        size_t n = 0;
        while (q[n] && q[n] != ' ' && q[n] != '\n' && q[n] != '\r' &&
               q[n] != ')' && q[n] != ']' && q[n] != '"' && n < out_len - 1) {
            out[n] = q[n]; n++;
        }
        out[n] = '\0';
        if (strstr(out, FW_URL_FEATURE)) return true;
        q++;
    }
    return false;
}

/* ============================================================
 *  /check-update
 * ============================================================ */
static void check_update_task(void *arg)
{
    httpd_req_t *req = (httpd_req_t *)arg;
    static char readme_buf[8192];

    cJSON *root = cJSON_CreateObject();

    if (!CONFIG_README_URL[0]) {
        cJSON_AddBoolToObject(root, "ok", false);
        cJSON_AddStringToObject(root, "error", "未配置 README_URL");
    } else if (http_get_text(CONFIG_README_URL, readme_buf,
                             sizeof(readme_buf), NULL) != ESP_OK) {
        cJSON_AddBoolToObject(root, "ok", false);
        cJSON_AddStringToObject(root, "error", "无法获取 README");
    } else {
        char url[256] = {0};
        if (extract_fw_url(readme_buf, url, sizeof(url))) {
            cJSON_AddBoolToObject(root, "ok", true);
            cJSON_AddStringToObject(root, "url", url);
        } else {
            cJSON_AddBoolToObject(root, "ok", false);
            cJSON_AddStringToObject(root, "error", "README 中未找到固件链接");
        }
    }

    char *json_str = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json_str);

    free(json_str);
    cJSON_Delete(root);
    httpd_req_async_handler_complete(req);
    vTaskDelete(NULL);
}

static esp_err_t check_update_get_handler(httpd_req_t *req)
{
    httpd_req_t *copy = NULL;
    if (httpd_req_async_handler_begin(req, &copy) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    xTaskCreate(check_update_task, "check_fw", 8192, copy, 5, NULL);
    return ESP_OK;
}

/* ============================================================
 *  /versions —— 拉取 versions.json 原样转发
 * ============================================================ */
static void versions_task(void *arg)
{
    httpd_req_t *req = (httpd_req_t *)arg;
    char *buf = malloc(16384);
    bool ok = false;

    if (buf) {
        if (CONFIG_VERSIONS_URL[0]) {
            if (http_get_text(CONFIG_VERSIONS_URL, buf, 16384, NULL) == ESP_OK) {
                httpd_resp_set_type(req, "application/json");
                httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
                ok = true;
            }
        }
        free(buf);
    }

    if (!ok) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"versions\":[]}");
    }

    httpd_req_async_handler_complete(req);
    vTaskDelete(NULL);
}

static esp_err_t versions_get_handler(httpd_req_t *req)
{
    httpd_req_t *copy = NULL;
    if (httpd_req_async_handler_begin(req, &copy) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    xTaskCreate(versions_task, "versions", 8192, copy, 5, NULL);
    return ESP_OK;
}

/* ============================================================
 *  /ota-from-url —— 从指定 URL 下载并升级
 * ============================================================ */
static void ota_from_url_task(void *arg)
{
    httpd_req_t *req = (httpd_req_t *)arg;

    char url[256] = {0};
    int received = httpd_req_recv(req, url, sizeof(url) - 1);
    if (received <= 0) {
        httpd_resp_sendstr(req, "empty body");
        httpd_req_async_handler_complete(req);
        vTaskDelete(NULL);
        return;
    }
    url[received] = '\0';

    ESP_LOGI(TAG, "OTA from URL: %s", url);

    esp_http_client_config_t http_cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 30000,
        .keep_alive_enable = true,
    };
    esp_https_ota_config_t ota_cfg = { .http_config = &http_cfg };

    esp_err_t err = esp_https_ota(&ota_cfg);
    if (err == ESP_OK) {
        httpd_resp_sendstr(req, "OK");
        vTaskDelay(pdMS_TO_TICKS(800));
        esp_restart();
    } else {
        ESP_LOGE(TAG, "esp_https_ota failed: %s", esp_err_to_name(err));
        httpd_resp_sendstr(req, "ota failed");
    }

    httpd_req_async_handler_complete(req);
    vTaskDelete(NULL);
}

static esp_err_t ota_from_url_post_handler(httpd_req_t *req)
{
    httpd_req_t *copy = NULL;
    if (httpd_req_async_handler_begin(req, &copy) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    xTaskCreate(ota_from_url_task, "ota_url", 8192, copy, 5, NULL);
    return ESP_OK;
}

/* ============================================================
 *  Web UI
 * ============================================================ */
static const char *INDEX_HTML =
"<!DOCTYPE html><html><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>ESP32-S3 OTA</title>"
"<style>"
"*{box-sizing:border-box}body{font-family:system-ui,-apple-system,sans-serif;"
"max-width:560px;margin:2.5rem auto;padding:0 1.25rem;color:#1a1a2e;background:#f8f9fc}"
"h1{font-size:1.35rem;margin-bottom:.25rem;font-weight:600}"
".ver{color:#6b7280;font-size:.85rem;margin-bottom:1.25rem}"
".card{background:#fff;border:1px solid #e5e7eb;border-radius:12px;padding:1.25rem;"
"box-shadow:0 1px 3px rgba(0,0,0,.04);margin-bottom:1rem}"
".card h3{font-size:.95rem;font-weight:600;margin:0 0 .75rem;color:#374151}"
"label{display:block;font-size:.8rem;font-weight:500;margin-bottom:.4rem;color:#6b7280}"
"input[type=file],input[type=text],select{width:100%;padding:.65rem;border:1.5px solid #d1d5db;"
"border-radius:8px;font-size:.85rem;background:#fafafa;outline:none;transition:border .15s}"
"input[type=text],select{margin-bottom:.75rem}"
"input[type=text]:focus,select:focus{border-color:#6366f1;background:#fff}"
"input[type=file]{border-style:dashed;cursor:pointer}"
"input[type=file]:hover{border-color:#6366f1;background:#f5f3ff}"
"button{width:100%;padding:.7rem;margin-top:.6rem;border:none;border-radius:8px;"
"background:#4f46e5;color:#fff;font-size:.9rem;font-weight:500;cursor:pointer;transition:background .15s}"
"button:hover{background:#4338ca}button:disabled{background:#a5b4fc;cursor:not-allowed}"
"button.sec{background:#f3f4f6;color:#374151;margin-top:.5rem}"
"button.sec:hover{background:#e5e7eb}"
".bar{height:8px;background:#e5e7eb;border-radius:99px;overflow:hidden;margin:.9rem 0 .4rem;display:none}"
".bar>div{height:100%;width:0;background:linear-gradient(90deg,#6366f1,#8b5cf6);"
"border-radius:99px;transition:width .2s}"
"#msg{font-size:.82rem;color:#6b7280;min-height:1.1em;margin-top:.4rem}"
"#msg.ok{color:#059669}#msg.err{color:#dc2626}"
"</style></head><body>"
"<h1>ESP32-S3 OTA</h1>"
"<p class='ver'>当前固件：<b id='v'>加载中…</b></p>"

/* ---- 卡片 1：多版本选择 + URL 升级 ---- */
"<div class='card'>"
"<h3>🌐 从 GitHub 选择版本升级</h3>"
"<label>选择版本（自动填充下方链接）</label>"
"<select id='verSel'><option value=''>加载中…</option></select>"
"<label>固件下载链接（可手动修改）</label>"
"<input type='text' id='url' placeholder='https://github.com/.../releases/download/v1.0.0/esp32s3_ble_ota.bin'>"
"<button id='checkBtn' onclick='checkUpdate()'>检查最新</button>"
"<button class='sec' id='upBtn' onclick='otaFromUrl()' disabled>确认升级</button>"
"<div class='bar' id='bar1'><div id='prog1'></div></div>"
"<p id='msg'></p>"
"</div>"

/* ---- 卡片 2：本地文件上传 ---- */
"<div class='card'>"
"<h3>📁 本地固件上传</h3>"
"<input type='file' id='f' accept='.bin'>"
"<button id='uploadBtn' onclick='uploadLocal()'>上传并升级</button>"
"<div class='bar' id='bar2'><div id='prog2'></div></div>"
"<p id='msg2' style='font-size:.82rem;color:#6b7280;min-height:1.1em;margin-top:.4rem'></p>"
"</div>"

"<script>"
"fetch('/info').then(r=>r.text()).then(t=>document.getElementById('v').textContent=t);"

/* 加载版本列表 */
"(function loadVersions(){"
"var sel=document.getElementById('verSel');"
"fetch('/versions').then(r=>r.json()).then(j=>{"
"var vs=(j&&j.versions)||[];"
"if(vs.length===0){sel.innerHTML='<option value=\"\">（暂无版本列表，请手动输入链接）</option>';return;}"
"sel.innerHTML='<option value=\"\">-- 请选择版本 --</option>';"
"vs.forEach(function(v){var o=document.createElement('option');"
"o.value=v.url;o.textContent=v.version+'  ('+v.date+')';sel.appendChild(o);});"
"}).catch(function(){sel.innerHTML='<option value=\"\">（无法获取版本列表，请手动输入）</option>';});"
"})();"

/* 版本选择 → 自动填充 URL */
"document.getElementById('verSel').onchange=function(){"
"var v=this.value;if(!v)return;"
"document.getElementById('url').value=v;"
"document.getElementById('upBtn').disabled=false;"
"var m=document.getElementById('msg');m.textContent='已选择版本';m.className='ok';};"

/* 检查最新 */
"function checkUpdate(){"
"var btn=document.getElementById('checkBtn'),msg=document.getElementById('msg');"
"btn.disabled=true;msg.textContent='正在获取 README…';msg.className='';"
"fetch('/check-update').then(r=>r.json()).then(j=>{"
"if(j.ok){document.getElementById('url').value=j.url;msg.textContent='已获取最新链接';"
"msg.className='ok';document.getElementById('upBtn').disabled=false;}"
"else{msg.textContent='获取失败：'+(j.error||'未知');msg.className='err';}"
"}).catch(e=>{msg.textContent='网络错误';msg.className='err';}).finally(()=>{btn.disabled=false;});}"

/* 从 URL 升级 */
"function otaFromUrl(){"
"var url=document.getElementById('url').value.trim();"
"if(!url){alert('请选择版本或输入固件链接');return;}"
"if(!confirm('确认从以下地址升级？\\n'+url))return;"
"var btn=document.getElementById('upBtn'),bar=document.getElementById('bar1'),"
"prog=document.getElementById('prog1'),msg=document.getElementById('msg');"
"btn.disabled=true;bar.style.display='block';msg.textContent='正在下载并写入…';msg.className='';"
"var x=new XMLHttpRequest();x.open('POST','/ota-from-url');"
"x.timeout=180000;"
"x.onload=function(){if(x.status===200){msg.textContent='升级成功，设备重启中…';"
"msg.className='ok';prog.style.width='100%';}"
"else{msg.textContent='失败: '+x.responseText;msg.className='err';btn.disabled=false;}};"
"x.onerror=function(){msg.textContent='网络错误';msg.className='err';btn.disabled=false;};"
"x.send(url);}"

/* 本地文件上传 */
"function uploadLocal(){"
"var f=document.getElementById('f').files[0];"
"if(!f){alert('请先选择 .bin 固件');return;}"
"var btn=document.getElementById('uploadBtn'),bar=document.getElementById('bar2'),"
"prog=document.getElementById('prog2'),msg=document.getElementById('msg2');"
"btn.disabled=true;bar.style.display='block';msg.textContent='上传中…';"
"var x=new XMLHttpRequest();x.open('POST','/update');"
"x.upload.onprogress=function(e){if(e.lengthComputable){var p=Math.round(e.loaded/e.total*100);"
"prog.style.width=p+'%';msg.textContent='上传 '+p+'%';}};"
"x.onload=function(){if(x.status===200){msg.textContent='升级成功，设备重启中…';}"
"else{msg.textContent='失败: '+x.responseText;btn.disabled=false;bar.style.display='none';}};"
"x.onerror=function(){msg.textContent='网络错误';btn.disabled=false;bar.style.display='none';};"
"x.send(f);}"
"</script></body></html>";

/* ============================================================
 *  基础 handlers
 * ============================================================ */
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
    if (!update_part) { httpd_resp_sendstr(req, "no partition"); return ESP_FAIL; }

    esp_ota_handle_t ota_handle = 0;
    if (esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle) != ESP_OK) {
        httpd_resp_sendstr(req, "ota_begin failed"); return ESP_FAIL;
    }

    char *buf = malloc(4096);
    if (!buf) { esp_ota_abort(ota_handle); httpd_resp_sendstr(req, "oom"); return ESP_FAIL; }

    int remaining = req->content_len, total = 0;
    while (remaining > 0) {
        int to_read = remaining < 4096 ? remaining : 4096;
        int recv_len = httpd_req_recv(req, buf, to_read);
        if (recv_len == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (recv_len <= 0) { free(buf); esp_ota_abort(ota_handle); httpd_resp_sendstr(req, "recv error"); return ESP_FAIL; }
        if (esp_ota_write(ota_handle, buf, recv_len) != ESP_OK) {
            free(buf); esp_ota_abort(ota_handle); httpd_resp_sendstr(req, "write error"); return ESP_FAIL;
        }
        total += recv_len; remaining -= recv_len;
    }
    free(buf);

    if (esp_ota_end(ota_handle) != ESP_OK) { httpd_resp_sendstr(req, "ota_end failed"); return ESP_FAIL; }
    if (esp_ota_set_boot_partition(update_part) != ESP_OK) { httpd_resp_sendstr(req, "set boot failed"); return ESP_FAIL; }

    ESP_LOGI(TAG, "本地 OTA 完成 %d 字节，重启", total);
    httpd_resp_sendstr(req, "OK");
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
    return ESP_OK;
}

esp_err_t wifi_manager_start_http_ota(void)
{
    if (s_http_server) return ESP_OK;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers  = 12;
    cfg.lru_purge_enable  = true;
    cfg.recv_wait_timeout = 30;
    cfg.send_wait_timeout = 30;

    if (httpd_start(&s_http_server, &cfg) != ESP_OK) { s_http_server = NULL; return ESP_FAIL; }

    httpd_uri_t root_uri      = {.uri = "/",             .method = HTTP_GET,  .handler = root_get_handler};
    httpd_uri_t info_uri      = {.uri = "/info",         .method = HTTP_GET,  .handler = info_get_handler};
    httpd_uri_t update_uri    = {.uri = "/update",       .method = HTTP_POST, .handler = update_post_handler};
    httpd_uri_t check_uri     = {.uri = "/check-update", .method = HTTP_GET,  .handler = check_update_get_handler};
    httpd_uri_t versions_uri  = {.uri = "/versions",     .method = HTTP_GET,  .handler = versions_get_handler};
    httpd_uri_t ota_url_uri   = {.uri = "/ota-from-url", .method = HTTP_POST, .handler = ota_from_url_post_handler};

    httpd_register_uri_handler(s_http_server, &root_uri);
    httpd_register_uri_handler(s_http_server, &info_uri);
    httpd_register_uri_handler(s_http_server, &update_uri);
    httpd_register_uri_handler(s_http_server, &check_uri);
    httpd_register_uri_handler(s_http_server, &versions_uri);
    httpd_register_uri_handler(s_http_server, &ota_url_uri);

    ESP_LOGI(TAG, "HTTP OTA 已启动（含 /versions 多版本选择）");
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

    char ssid[33] = {0}, pass[65] = {0};
    if (nvs_load_credentials(ssid, sizeof(ssid), pass, sizeof(pass))) {
        ESP_LOGI(TAG, "从 NVS 加载 WiFi: SSID='%s'", ssid);
        memset(&s_sta_config, 0, sizeof(s_sta_config));
        strncpy((char *)s_sta_config.sta.ssid, ssid, sizeof(s_sta_config.sta.ssid) - 1);
        strncpy((char *)s_sta_config.sta.password, pass, sizeof(s_sta_config.sta.password) - 1);
        s_sta_config.sta.threshold.authmode = strlen(pass) > 0 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        s_last_config = s_sta_config; s_has_last_config = true;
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
        return ESP_OK;
    }

    nvs_save_credentials(ssid, password);

    memset(&s_sta_config, 0, sizeof(s_sta_config));
    strncpy((char *)s_sta_config.sta.ssid, ssid, sizeof(s_sta_config.sta.ssid) - 1);
    strncpy((char *)s_sta_config.sta.password, password, sizeof(s_sta_config.sta.password) - 1);
    s_sta_config.sta.threshold.authmode = strlen(password) > 0 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    s_last_config = s_sta_config; s_has_last_config = true;

    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(200));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &s_sta_config));
    return esp_wifi_connect();
}

esp_err_t wifi_manager_erase_credentials(void)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, WIFI_NVS_KEY_SSID);
        nvs_erase_key(h, WIFI_NVS_KEY_PASS);
        nvs_commit(h); nvs_close(h);
    }
    memset(&s_sta_config, 0, sizeof(s_sta_config));
    memset(&s_last_config, 0, sizeof(s_last_config));
    s_has_last_config = false;
    strncpy(s_ip_str, "0.0.0.0", sizeof(s_ip_str));
    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    esp_wifi_disconnect();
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
    if (!wifi_manager_is_connected()) { snprintf(buf, len, "0.0.0.0"); return false; }
    strncpy(buf, s_ip_str, len - 1); buf[len - 1] = '\0';
    return true;
}

esp_err_t wifi_manager_fetch_fw_url(char *out_url, size_t len)
{
    if (!out_url || len == 0) return ESP_ERR_INVALID_ARG;
    if (!wifi_manager_is_connected()) return ESP_ERR_INVALID_STATE;
    if (!CONFIG_README_URL[0]) return ESP_ERR_INVALID_STATE;

    static char readme_buf[8192];
    if (http_get_text(CONFIG_README_URL, readme_buf, sizeof(readme_buf), NULL) != ESP_OK) {
        return ESP_FAIL;
    }

    if (!extract_fw_url(readme_buf, out_url, len)) {
        return ESP_ERR_NOT_FOUND;
    }
    return ESP_OK;
}

esp_err_t wifi_manager_ota_from_url(const char *url)
{
    if (!url || url[0] == '\0') return ESP_ERR_INVALID_ARG;
    if (!wifi_manager_is_connected()) return ESP_ERR_INVALID_STATE;

    esp_http_client_config_t http_cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 30000,
        .keep_alive_enable = true,
    };
    esp_https_ota_config_t ota_cfg = { .http_config = &http_cfg };

    ESP_LOGI(TAG, "从 URL OTA: %s", url);
    esp_err_t err = esp_https_ota(&ota_cfg);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "URL OTA 完成，准备重启");
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
    return err;
}
/* ==== 文件结束 ==== */