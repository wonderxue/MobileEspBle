#include "wifi_manager.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <inttypes.h>
#include <stdarg.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"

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

#define FW_URL_FEATURE "esp32s3_ble_ota.bin"
#define README_URL_PLACEHOLDER "<!-- OTA_FW_URL -->"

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

/* ---- WebSocket 日志转发相关 ---- */
static QueueHandle_t s_log_queue = NULL;
static vprintf_like_t s_old_vprintf = NULL;

// 日志拦截回调
static int log_vprintf(const char *fmt, va_list ap)
{
    char buf[256];
    va_list ap_copy;
    va_copy(ap_copy, ap);
    int len = vsnprintf(buf, sizeof(buf), fmt, ap_copy);
    va_end(ap_copy);

    if (s_old_vprintf) {
        s_old_vprintf(fmt, ap); // 保留串口输出
    }

    if (len > 0 && s_log_queue) {
        char *copy = strdup(buf);
        if (copy) {
            if (xQueueSend(s_log_queue, &copy, 0) != pdPASS) {
                free(copy); // 队列满则丢弃，防止内存泄漏
            }
        }
    }
    return len;
}

// WebSocket 日志推送任务
static void ws_log_task(void *arg)
{
    char *log_str = NULL;
    while (1) {
        if (xQueueReceive(s_log_queue, &log_str, portMAX_DELAY) == pdPASS) {
            if (s_http_server) {
                size_t max_clients = 5;
                int client_fds[5];
                size_t clients_num = max_clients;
                if (httpd_get_client_list(s_http_server, &clients_num, client_fds) == ESP_OK) {
                    for (int i = 0; i < clients_num; i++) {
                        if (httpd_ws_get_fd_info(s_http_server, client_fds[i]) == HTTPD_WS_CLIENT_WEBSOCKET) {
                            httpd_ws_frame_t ws_pkt;
                            memset(&ws_pkt, 0, sizeof(ws_pkt));
                            ws_pkt.payload = (uint8_t*)log_str;
                            ws_pkt.len = strlen(log_str);
                            ws_pkt.type = HTTPD_WS_TYPE_TEXT;
                            httpd_ws_send_frame_async(s_http_server, client_fds[i], &ws_pkt);
                        }
                    }
                }
            }
            free(log_str);
        }
    }
}

/* ---- WebSocket Handler ---- */
static esp_err_t ws_handler(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        // 客户端刚连接
        return ESP_OK;
    }

    httpd_ws_frame_t ws_pkt;
    uint8_t buf[128] = {0};
    ws_pkt.payload = buf;
    ws_pkt.len = sizeof(buf) - 1;

    esp_err_t ret = httpd_ws_recv_frame(req, &ws_pkt, ws_pkt.len);
    if (ret != ESP_OK) {
        return ret;
    }

    if (ws_pkt.type == HTTPD_WS_TYPE_TEXT) {
        ESP_LOGI(TAG, "收到网页消息: %s", ws_pkt.payload);
        // 可以在这里把网页发来的指令交给串口或其他逻辑
        // 这里演示回显
        httpd_ws_send_frame(req, &ws_pkt); 
    }
    return ESP_OK;
}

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
 *  HTTP 客户端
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
 *  README 解析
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
 *  异步 OTA 任务
 * ============================================================ */
static void check_update_task(void *arg)
{
    httpd_req_t *req = (httpd_req_t *)arg;
    static char readme_buf[8192];
    cJSON *root = cJSON_CreateObject();

    if (!CONFIG_README_URL[0]) {
        cJSON_AddBoolToObject(root, "ok", false);
        cJSON_AddStringToObject(root, "error", "未配置 README_URL");
    } else if (http_get_text(CONFIG_README_URL, readme_buf, sizeof(readme_buf), NULL) != ESP_OK) {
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
 *  Web UI（带侧边栏 + 串口日志）
 * ============================================================ */
static const char *INDEX_HTML =
"<!DOCTYPE html><html><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>ESP32-S3 控制台</title>"
"<style>"
"*{box-sizing:border-box;margin:0;padding:0}"
"body{font-family:system-ui,-apple-system,sans-serif;background:#f8f9fc;color:#1a1a2e;display:flex;height:100vh;overflow:hidden}"
".sidebar{width:200px;background:#fff;border-right:1px solid #e5e7eb;display:flex;flex-direction:column;padding:1rem 0;flex-shrink:0}"
".sidebar h2{font-size:1.1rem;padding:0 1rem;margin-bottom:1.5rem;color:#4f46e5}"
".menu-item{padding:.75rem 1rem;cursor:pointer;font-size:.9rem;color:#4b5563;transition:all .2s}"
".menu-item:hover{background:#f3f4f6}"
".menu-item.active{background:#eef2ff;color:#4f46e5;font-weight:600;border-right:3px solid #4f46e5}"
".content{flex:1;padding:2rem;overflow-y:auto;display:none}"
".content.active{display:block}"
"h1{font-size:1.35rem;margin-bottom:1.25rem;font-weight:600}"
".card{background:#fff;border:1px solid #e5e7eb;border-radius:12px;padding:1.25rem;box-shadow:0 1px 3px rgba(0,0,0,.04);margin-bottom:1rem;max-width:600px}"
".card h3{font-size:.95rem;font-weight:600;margin:0 0 .75rem;color:#374151}"
"label{display:block;font-size:.8rem;font-weight:500;margin-bottom:.4rem;color:#6b7280}"
"input[type=file],input[type=text],select{width:100%;padding:.65rem;border:1.5px solid #d1d5db;border-radius:8px;font-size:.85rem;background:#fafafa;outline:none}"
"input[type=text],select{margin-bottom:.75rem}"
"button{width:100%;padding:.7rem;margin-top:.6rem;border:none;border-radius:8px;background:#4f46e5;color:#fff;font-size:.9rem;font-weight:500;cursor:pointer;transition:background .15s}"
"button:hover{background:#4338ca}button:disabled{background:#a5b4fc;cursor:not-allowed}"
"button.sec{background:#f3f4f6;color:#374151}"
".bar{height:8px;background:#e5e7eb;border-radius:99px;overflow:hidden;margin:.9rem 0 .4rem;display:none}"
".bar>div{height:100%;width:0;background:linear-gradient(90deg,#6366f1,#8b5cf6);transition:width .2s}"
".msg{font-size:.82rem;color:#6b7280;min-height:1.1em;margin-top:.4rem}"
".msg.ok{color:#059669}.msg.err{color:#dc2626}"
/* 串口终端样式 */
"#terminal{background:#1e1e1e;color:#d4d4d4;font-family:monospace;font-size:.85rem;padding:1rem;border-radius:8px;height:60vh;overflow-y:auto;white-space:pre-wrap;margin-bottom:1rem;border:1px solid #333}"
".input-group{display:flex;gap:.5rem;max-width:800px}"
".input-group input{flex:1;margin:0}"
".input-group button{width:auto;margin:0;padding:0 1.5rem}"
"</style></head><body>"

/* 侧边栏 */
"<aside class='sidebar'>"
"<h2>ESP32 工具箱</h2>"
"<div class='menu-item active' onclick='switchTab(\"ota\")'>网络 OTA 升级</div>"
"<div class='menu-item' onclick='switchTab(\"log\")'>串口日志监控</div>"
"</aside>"

/* 主体内容区 */
"<main style='flex:1;overflow:hidden;'>"

/* Tab 1: OTA */
"<div id='page-ota' class='content active'>"
"<h1>网络 OTA 升级</h1>"
"<p style='color:#6b7280;font-size:.85rem;margin-bottom:1rem'>当前固件：<b id='v'>加载中…</b></p>"
"<div class='card'>"
"<h3>🌐 从 GitHub 选择版本</h3>"
"<label>选择版本</label>"
"<select id='verSel'><option value=''>加载中…</option></select>"
"<label>固件下载链接 (可手动修改)</label>"
"<input type='text' id='url' placeholder='https://...'>"
"<button id='checkBtn' onclick='checkUpdate()'>检查最新</button>"
"<button class='sec' id='upBtn' onclick='otaFromUrl()' disabled>确认升级</button>"
"<div class='bar' id='bar1'><div id='prog1'></div></div>"
"<p id='msg' class='msg'></p>"
"</div>"
"<div class='card'>"
"<h3>📁 本地固件上传</h3>"
"<input type='file' id='f' accept='.bin'>"
"<button id='uploadBtn' onclick='uploadLocal()'>上传并升级</button>"
"<div class='bar' id='bar2'><div id='prog2'></div></div>"
"<p id='msg2' class='msg'></p>"
"</div>"
"</div>"

/* Tab 2: 串口终端 */
"<div id='page-log' class='content'>"
"<h1>串口实时日志</h1>"
"<div id='terminal'></div>"
"<div class='input-group'>"
"<input type='text' id='cmdInput' placeholder='发送数据到 ESP32...' onkeypress='if(event.key===\"Enter\") sendCmd()'>"
"<button onclick='sendCmd()'>发送</button>"
"</div>"
"</div>"

"</main>"

"<script>"
/* ---- Tab 切换 ---- */
"function switchTab(tab){"
"document.querySelectorAll('.menu-item').forEach(el=>el.classList.remove('active'));"
"document.querySelectorAll('.content').forEach(el=>el.classList.remove('active'));"
"event.target.classList.add('active');"
"document.getElementById('page-'+tab).classList.add('active');"
"}"

/* ---- WebSocket 连接 ---- */
"var ws = new WebSocket('ws://' + location.host + '/ws');"
"var term = document.getElementById('terminal');"
"ws.onmessage = function(e) {"
"term.innerHTML += e.data;"
"term.scrollTop = term.scrollHeight;"
"};"
"ws.onclose = function() {"
"term.innerHTML += '<span style=\"color:red\">[WebSocket 已断开]</span>\n';"
"};"
"function sendCmd(){"
"var input = document.getElementById('cmdInput');"
"if(ws.readyState === WebSocket.OPEN && input.value){"
"ws.send(input.value);"
"input.value='';"
"}}"

/* ---- 原有 OTA 逻辑 ---- */
"fetch('/info').then(r=>r.text()).then(t=>document.getElementById('v').textContent=t);"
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
"document.getElementById('verSel').onchange=function(){"
"var v=this.value;if(!v)return;"
"document.getElementById('url').value=v;"
"document.getElementById('upBtn').disabled=false;"
"var m=document.getElementById('msg');m.textContent='已选择版本';m.className='msg ok';};"
"function checkUpdate(){"
"var btn=document.getElementById('checkBtn'),msg=document.getElementById('msg');"
"btn.disabled=true;msg.textContent='正在获取 README…';msg.className='msg';"
"fetch('/check-update').then(r=>r.json()).then(j=>{"
"if(j.ok){document.getElementById('url').value=j.url;msg.textContent='已获取最新链接';"
"msg.className='msg ok';document.getElementById('upBtn').disabled=false;}"
"else{msg.textContent='获取失败：'+(j.error||'未知');msg.className='msg err';}"
"}).catch(e=>{msg.textContent='网络错误';msg.className='msg err';}).finally(()=>{btn.disabled=false;});}"
"function otaFromUrl(){"
"var url=document.getElementById('url').value.trim();"
"if(!url){alert('请选择版本或输入固件链接');return;}"
"if(!confirm('确认升级？\\n'+url))return;"
"var btn=document.getElementById('upBtn'),bar=document.getElementById('bar1'),"
"prog=document.getElementById('prog1'),msg=document.getElementById('msg');"
"btn.disabled=true;bar.style.display='block';msg.textContent='正在下载并写入…';msg.className='msg';"
"var x=new XMLHttpRequest();x.open('POST','/ota-from-url');"
"x.timeout=180000;"
"x.onload=function(){if(x.status===200){msg.textContent='升级成功，设备重启中…';"
"msg.className='msg ok';prog.style.width='100%';}"
"else{msg.textContent='失败: '+x.responseText;msg.className='msg err';btn.disabled=false;}};"
"x.onerror=function(){msg.textContent='网络错误';msg.className='msg err';btn.disabled=false;};"
"x.send(url);}"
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
    
    // 注册 WebSocket
    httpd_uri_t ws_uri = {
        .uri = "/ws",
        .method = HTTP_GET,
        .handler = ws_handler,
        .user_ctx = NULL,
        .is_websocket = true
    };

    httpd_register_uri_handler(s_http_server, &root_uri);
    httpd_register_uri_handler(s_http_server, &info_uri);
    httpd_register_uri_handler(s_http_server, &update_uri);
    httpd_register_uri_handler(s_http_server, &check_uri);
    httpd_register_uri_handler(s_http_server, &versions_uri);
    httpd_register_uri_handler(s_http_server, &ota_url_uri);
    httpd_register_uri_handler(s_http_server, &ws_uri);

    ESP_LOGI(TAG, "HTTP OTA / WebSocket 已启动");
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

    // 初始化日志队列和重定向
    if (!s_log_queue) {
        s_log_queue = xQueueCreate(32, sizeof(char *));
        if (s_log_queue) {
            s_old_vprintf = esp_log_set_vprintf(log_vprintf);
            xTaskCreate(ws_log_task, "ws_log", 4096, NULL, 5, NULL);
        }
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