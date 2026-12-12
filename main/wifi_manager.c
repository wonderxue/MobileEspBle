#include "wifi_manager.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <inttypes.h>
#include <stdarg.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"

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

/* 引入 CMake 嵌入的 HTML 文件 */
extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[]   asm("_binary_index_html_end");

static const char *TAG = "wifi_mgr";

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_NVS_NAMESPACE "wifi_cfg"
#define WIFI_NVS_KEY_SSID  "ssid"
#define WIFI_NVS_KEY_PASS  "password"

#define FW_URL_FEATURE "esp32s3_ble_ota.bin"
#define README_URL_PLACEHOLDER "<!-- OTA_FW_URL_START -->"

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
static bool               s_is_reconfiguring = false;
static httpd_handle_t     s_http_server     = NULL;
static char               s_ip_str[16]      = "0.0.0.0";

/* ---- WebSocket 日志缓冲 ---- */
#define WS_BUF_SIZE 8192
static char s_ws_buf[WS_BUF_SIZE] = {0};
static size_t s_ws_buf_len = 0;
static SemaphoreHandle_t s_ws_buf_mutex = NULL;
static vprintf_like_t s_old_vprintf = NULL;

// 判断是否为重要日志（过滤掉底层库的频繁刷屏）
static bool is_important_log(const char *log_str)
{
    // 错误和警告绝对发
    if (strstr(log_str, "E (") || strstr(log_str, "W (")) return true;
    // 自己的模块逻辑发
    if (strstr(log_str, "wifi_mgr") || strstr(log_str, "ble_mgr") || strstr(log_str, "app")) return true;
    
    // 其他（如 NimBLE, wifi 底层协议栈等）发到串口就行，不发给网页
    return false;
}

static int log_vprintf(const char *fmt, va_list ap)
{
    char buf[256];
    va_list ap_copy;
    va_copy(ap_copy, ap);
    int len = vsnprintf(buf, sizeof(buf), fmt, ap_copy);
    va_end(ap_copy);

    // 保证所有日志都输出到串口
    if (s_old_vprintf) s_old_vprintf(fmt, ap);

    // 只有重要日志才存入 WiFi 缓冲区
    if (len > 0 && is_important_log(buf) && s_ws_buf_mutex) {
        if (xSemaphoreTake(s_ws_buf_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
            if (s_ws_buf_len + len >= WS_BUF_SIZE) {
                // 缓冲区满了，丢弃旧的一半，保留最新的
                size_t keep = WS_BUF_SIZE / 2;
                memmove(s_ws_buf, s_ws_buf + (s_ws_buf_len - keep), keep);
                s_ws_buf_len = keep;
            }
            memcpy(s_ws_buf + s_ws_buf_len, buf, len);
            s_ws_buf_len += len;
            s_ws_buf[s_ws_buf_len] = '\0';
            xSemaphoreGive(s_ws_buf_mutex);
        }
    }
    return len;
}

// 每 1 秒打包发送一次日志
static void ws_log_task(void *arg)
{
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        
        if (!s_http_server || s_ws_buf_len == 0) continue;

        size_t max_clients = 5;
        int client_fds[5];
        size_t clients_num = max_clients;
        
        if (httpd_get_client_list(s_http_server, &clients_num, client_fds) == ESP_OK) {
            bool has_ws = false;
            for (int i = 0; i < clients_num; i++) {
                if (httpd_ws_get_fd_info(s_http_server, client_fds[i]) == HTTPD_WS_CLIENT_WEBSOCKET) {
                    has_ws = true; break;
                }
            }
            
            if (has_ws && xSemaphoreTake(s_ws_buf_mutex, portMAX_DELAY) == pdTRUE) {
                if (s_ws_buf_len > 0) {
                    // 拷贝一份数据异步发送，防止发送过程中被 log_vprintf 篡改
                    char *send_buf = strdup(s_ws_buf);
                    if (send_buf) {
                        httpd_ws_frame_t ws_pkt = {
                            .type = HTTPD_WS_TYPE_TEXT,
                            .payload = (uint8_t*)send_buf,
                            .len = strlen(send_buf)
                        };
                        for (int i = 0; i < clients_num; i++) {
                            if (httpd_ws_get_fd_info(s_http_server, client_fds[i]) == HTTPD_WS_CLIENT_WEBSOCKET) {
                                httpd_ws_send_frame_async(s_http_server, client_fds[i], &ws_pkt);
                            }
                        }
                        free(send_buf);
                        
                        // 发送完毕，清空缓冲区
                        s_ws_buf_len = 0;
                        s_ws_buf[0] = '\0';
                    }
                }
                xSemaphoreGive(s_ws_buf_mutex);
            }
        }
    }
}

static esp_err_t ws_handler(httpd_req_t *req)
{
    if (req->method == HTTP_GET) return ESP_OK;
    httpd_ws_frame_t ws_pkt;
    uint8_t buf[128] = {0};
    ws_pkt.payload = buf;
    ws_pkt.len = sizeof(buf) - 1;
    esp_err_t ret = httpd_ws_recv_frame(req, &ws_pkt, ws_pkt.len);
    if (ret != ESP_OK) return ret;

    if (ws_pkt.type == HTTPD_WS_TYPE_TEXT) {
        if (strcmp((char*)ws_pkt.payload, "__GET_HISTORY__") == 0) {
            // 网页刚连上，立刻把积压的历史日志发过去
            if (s_ws_buf_len > 0 && xSemaphoreTake(s_ws_buf_mutex, portMAX_DELAY) == pdTRUE) {
                httpd_ws_frame_t frame = {
                    .type = HTTPD_WS_TYPE_TEXT,
                    .payload = (uint8_t*)s_ws_buf,
                    .len = s_ws_buf_len
                };
                httpd_ws_send_frame(req, &frame);
                s_ws_buf_len = 0;
                s_ws_buf[0] = '\0';
                xSemaphoreGive(s_ws_buf_mutex);
            }
            return ESP_OK;
        }
        // 网页发来的手动指令直接回显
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

static bool nvs_load_credentials(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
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
 *  HTTP 拉取（自动处理重定向）
 * ============================================================ */
typedef struct {
    char *buf;
    size_t buf_len;
    int total_read;
} http_resp_buf_t;

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    http_resp_buf_t *resp = (http_resp_buf_t *)evt->user_data;
    switch(evt->event_id) {
        case HTTP_EVENT_ON_DATA:
            if (resp->total_read + evt->data_len < resp->buf_len - 1) {
                memcpy(resp->buf + resp->total_read, evt->data, evt->data_len);
                resp->total_read += evt->data_len;
                resp->buf[resp->total_read] = '\0';
            }
            break;
        default:
            break;
    }
    return ESP_OK;
}

static esp_err_t http_get_text(const char *url, char *buf, size_t buf_len, int *out_len)
{
    ESP_LOGI(TAG, ">>> 正在请求 URL: %s", url);
    buf[0] = '\0';
    http_resp_buf_t resp = { .buf = buf, .buf_len = buf_len, .total_read = 0 };
    
    esp_http_client_config_t cfg = { 
        .url = url, 
        .crt_bundle_attach = esp_crt_bundle_attach, 
        .timeout_ms = 15000, 
        .disable_auto_redirect = false,
        .event_handler = http_event_handler,
        .user_data = &resp
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return ESP_FAIL;

    esp_err_t err = esp_http_client_perform(client);
    if (err == ESP_OK) {
        int status = esp_http_client_get_status_code(client);
        ESP_LOGI(TAG, ">>> 获取成功 (状态码 %d)，前 300 字节:\n%.300s\n...", status, buf);
    } else {
        ESP_LOGE(TAG, ">>> 请求失败: %s", esp_err_to_name(err));
    }
    
    esp_http_client_cleanup(client);
    if (out_len) *out_len = resp.total_read;
    
    return (resp.total_read > 0) ? ESP_OK : ESP_FAIL;
}

static bool extract_fw_url(const char *readme, char *out, size_t out_len)
{
    const char *p = strstr(readme, README_URL_PLACEHOLDER);
    if (p) {
        p += strlen(README_URL_PLACEHOLDER);
        while (*p == ' ' || *p == '\n' || *p == '\r') p++;
        if (strncmp(p, "https://", 8) == 0) {
            size_t n = 0;
            while (p[n] && p[n] != ' ' && p[n] != '\n' && p[n] != '\r' && p[n] != ')' && p[n] != ']' && p[n] != '"' && n < out_len - 1) { out[n] = p[n]; n++; }
            out[n] = '\0';
            if (strstr(out, FW_URL_FEATURE)) return true;
        }
    }
    
    const char *q = readme;
    while ((q = strstr(q, "https://")) != NULL) {
        size_t n = 0;
        while (q[n] && q[n] != ' ' && q[n] != '\n' && q[n] != '\r' && q[n] != ')' && q[n] != ']' && q[n] != '"' && n < out_len - 1) { out[n] = q[n]; n++; }
        out[n] = '\0';
        if (strstr(out, FW_URL_FEATURE)) return true;
        q++;
    }
    return false;
}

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
            ESP_LOGI(TAG, ">>> 解析出的固件链接: %s", url);
        } else {
            cJSON_AddBoolToObject(root, "ok", false);
            cJSON_AddStringToObject(root, "error", "README 中未找到固件链接");
            ESP_LOGE(TAG, ">>> 解析失败，未找到标记或固件名");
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
    if (httpd_req_async_handler_begin(req, &copy) != ESP_OK) { httpd_resp_send_500(req); return ESP_FAIL; }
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
    if (httpd_req_async_handler_begin(req, &copy) != ESP_OK) { httpd_resp_send_500(req); return ESP_FAIL; }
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

    for (int i = 0; i < received; i++) {
        if (url[i] == '\r' || url[i] == '\n') { url[i] = '\0'; break; }
    }

    ESP_LOGI(TAG, "开始 OTA 下载: %s", url);

    esp_https_ota_handle_t ota_handle = NULL;
    esp_http_client_config_t http_cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,
        .keep_alive_enable = true,
        .disable_auto_redirect = false,
    };
    esp_https_ota_config_t ota_cfg = { .http_config = &http_cfg };

    esp_err_t err = esp_https_ota_begin(&ota_cfg, &ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA 初始化失败: %s", esp_err_to_name(err));
        httpd_resp_sendstr(req, "ota_begin_failed");
        goto cleanup;
    }

    int last_progress = -1;
    while (1) {
        err = esp_https_ota_perform(ota_handle);
        if (err != ESP_ERR_HTTPS_OTA_IN_PROGRESS) break;

        int total_size = esp_https_ota_get_image_size(ota_handle);
        int read_size = esp_https_ota_get_image_len_read(ota_handle);
        
        if (total_size > 0) {
            int progress = (read_size * 100) / total_size;
            if (progress / 10 > last_progress / 10) {
                ESP_LOGI(TAG, "OTA 进度: %d%% (%d/%d bytes)", progress, read_size, total_size);
                last_progress = progress;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA 下载中断: %s", esp_err_to_name(err));
        httpd_resp_sendstr(req, "ota_perform_failed");
    } else {
        if (esp_https_ota_finish(ota_handle) == ESP_OK) {
            ESP_LOGI(TAG, "OTA 校验成功，准备重启");
            httpd_resp_sendstr(req, "OK");
            vTaskDelay(pdMS_TO_TICKS(1000));
            esp_restart();
        } else {
            ESP_LOGE(TAG, "OTA 校验失败");
            httpd_resp_sendstr(req, "ota_finish_failed");
        }
    }

cleanup:
    httpd_req_async_handler_complete(req);
    vTaskDelete(NULL);
}

static esp_err_t ota_from_url_post_handler(httpd_req_t *req)
{
    httpd_req_t *copy = NULL;
    if (httpd_req_async_handler_begin(req, &copy) != ESP_OK) { httpd_resp_send_500(req); return ESP_FAIL; }
    xTaskCreate(ota_from_url_task, "ota_url", 8192, copy, 5, NULL);
    return ESP_OK;
}

/* ============================================================
 *  基础 handlers
 * ============================================================ */
static esp_err_t root_get_handler(httpd_req_t *req)
{
    size_t size = index_html_end - index_html_start;
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, index_html_start, size);
    return ESP_OK;
}

static esp_err_t info_get_handler(httpd_req_t *req)
{
    const esp_app_desc_t *app = esp_app_get_description();
    char buf[160];
    if (strncmp(app->version, "v", 1) == 0) {
        snprintf(buf, sizeof(buf), "%s %s", app->project_name, app->version);
    } else {
        snprintf(buf, sizeof(buf), "%s v%s", app->project_name, app->version);
    }
    char *v_ptr = strstr(buf, " vv");
    if (v_ptr) memmove(v_ptr + 2, v_ptr + 3, strlen(v_ptr + 3) + 1);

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
    httpd_uri_t ws_uri        = {.uri = "/ws",           .method = HTTP_GET,  .handler = ws_handler, .is_websocket = true};

    httpd_register_uri_handler(s_http_server, &root_uri);
    httpd_register_uri_handler(s_http_server, &info_uri);
    httpd_register_uri_handler(s_http_server, &update_uri);
    httpd_register_uri_handler(s_http_server, &check_uri);
    httpd_register_uri_handler(s_http_server, &versions_uri);
    httpd_register_uri_handler(s_http_server, &ota_url_uri);
    httpd_register_uri_handler(s_http_server, &ws_uri);

    ESP_LOGI(TAG, "HTTP OTA 与 WebSocket 终端已启动");
    return ESP_OK;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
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
            if (s_is_reconfiguring) return;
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

esp_err_t wifi_manager_init(void)
{
    if (!s_wifi_event_group) {
        s_wifi_event_group = xEventGroupCreate();
        if (!s_wifi_event_group) return ESP_ERR_NO_MEM;
    }

    if (!s_ws_buf_mutex) {
        s_ws_buf_mutex = xSemaphoreCreateMutex();
        if (s_ws_buf_mutex) {
            s_old_vprintf = esp_log_set_vprintf(log_vprintf);
            xTaskCreate(ws_log_task, "ws_log", 8192, NULL, 5, NULL);
        }
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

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

    ESP_LOGI(TAG, "应用 WiFi 配置: %s", ssid);
    s_is_reconfiguring = true;
    nvs_save_credentials(ssid, password);

    memset(&s_sta_config, 0, sizeof(s_sta_config));
    strncpy((char *)s_sta_config.sta.ssid, ssid, sizeof(s_sta_config.sta.ssid) - 1);
    strncpy((char *)s_sta_config.sta.password, password, sizeof(s_sta_config.sta.password) - 1);
    s_sta_config.sta.threshold.authmode = strlen(password) > 0 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    s_last_config = s_sta_config; s_has_last_config = true;

    esp_wifi_disconnect();
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &s_sta_config));
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_err_t err = esp_wifi_connect();
    s_is_reconfiguring = false;
    return err;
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
        .disable_auto_redirect = false,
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