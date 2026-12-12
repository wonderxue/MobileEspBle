#include "ble_manager.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_err.h"
#include "esp_system.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "os/os_mbuf.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char *TAG = "ble_mgr";

#define BLE_DEVICE_NAME      "ESP32S3_OTA"
#define BLE_NOTIFY_PERIOD_MS 1000

/* ---- 配网服务 UUID ---- */
static const ble_uuid16_t g_svc_uuid  = BLE_UUID16_INIT(0xFF00);
static const ble_uuid16_t g_ssid_uuid = BLE_UUID16_INIT(0xFF01);
static const ble_uuid16_t g_pass_uuid = BLE_UUID16_INIT(0xFF02);
static const ble_uuid16_t g_noti_uuid = BLE_UUID16_INIT(0xFF03);

/* ---- 状态服务 UUID ---- */
static const ble_uuid16_t g_status_svc_uuid  = BLE_UUID16_INIT(0xFF10);
static const ble_uuid16_t g_status_conn_uuid = BLE_UUID16_INIT(0xFF11);
static const ble_uuid16_t g_status_ip_uuid   = BLE_UUID16_INIT(0xFF12);

/* ---- 状态 ---- */
static uint16_t g_noti_val_handle = 0;
static uint16_t g_conn_handle     = BLE_HS_CONN_HANDLE_NONE;

static char g_ssid[33] = {0};
static char g_pass[65] = {0};
static bool g_have_ssid = false;
static bool g_have_pass = false;

static ble_provision_cb_t    g_prov_cb = NULL;
static const ble_status_provider_t *g_status = NULL;

static uint32_t g_hello_cnt = 0;

/* ---- 前置声明 ---- */
static int gap_event_cb(struct ble_gap_event *event, void *arg);
static void start_advertising(void);

/* ============================================================
 *  GATT 读写回调
 * ============================================================ */
static void try_emit_provision(void)
{
    if (g_have_ssid && g_have_pass && g_prov_cb) {
        ESP_LOGI(TAG, "回调配网: SSID='%s'", g_ssid);
        g_prov_cb(g_ssid, g_pass);
    }
}

static int gatt_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;

    uint16_t uuid16 = ble_uuid_u16(ctxt->chr->uuid);

    /* ===== READ：状态服务 ===== */
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        char buf[32] = {0};

        if (uuid16 == 0xFF11) {
            const char *st = "disconnected";
            if (g_status && g_status->is_wifi_connected &&
                g_status->is_wifi_connected()) {
                st = "connected";
            }
            snprintf(buf, sizeof(buf), "%s", st);
        } else if (uuid16 == 0xFF12) {
            bool ok = false;
            if (g_status && g_status->get_ip) {
                ok = g_status->get_ip(buf, sizeof(buf));
            }
            if (!ok) snprintf(buf, sizeof(buf), "0.0.0.0");
        } else {
            return BLE_ATT_ERR_READ_NOT_PERMITTED;
        }

        if (os_mbuf_append(ctxt->om, buf, strlen(buf)) != 0) {
            return BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        return 0;
    }

    /* ===== WRITE：配网服务 ===== */
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        char buf[128] = {0};
        uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
        if (len >= sizeof(buf)) len = sizeof(buf) - 1;

        uint16_t out_len = 0;
        if (ble_hs_mbuf_to_flat(ctxt->om, buf, len, &out_len) != 0) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        buf[out_len] = '\0';

        if (uuid16 == 0xFF01) {
            strncpy(g_ssid, buf, sizeof(g_ssid) - 1);
            g_ssid[sizeof(g_ssid) - 1] = '\0';
            g_have_ssid = true;
            ESP_LOGI(TAG, "收到 SSID: %s", g_ssid);
            try_emit_provision();
        } else if (uuid16 == 0xFF02) {
            strncpy(g_pass, buf, sizeof(g_pass) - 1);
            g_pass[sizeof(g_pass) - 1] = '\0';
            g_have_pass = true;
            ESP_LOGI(TAG, "收到密码 (len=%d)", (int)strlen(g_pass));
            try_emit_provision();
        } else {
            return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
        }
        return 0;
    }

    return BLE_ATT_ERR_UNLIKELY;
}

/* ============================================================
 *  GATT 服务表
 * ============================================================ */
static const struct ble_gatt_svc_def g_gatt_svcs[] = {
    /* ---- 0xFF00 配网服务 ---- */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &g_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid      = &g_ssid_uuid.u,
                .access_cb = gatt_access_cb,
                .flags     = BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid      = &g_pass_uuid.u,
                .access_cb = gatt_access_cb,
                .flags     = BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid       = &g_noti_uuid.u,
                .access_cb  = gatt_access_cb,
                .flags      = BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &g_noti_val_handle,
            },
            { 0 }
        },
    },
    /* ---- 0xFF10 状态服务 ---- */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &g_status_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid      = &g_status_conn_uuid.u,
                .access_cb = gatt_access_cb,
                .flags     = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid      = &g_status_ip_uuid.u,
                .access_cb = gatt_access_cb,
                .flags     = BLE_GATT_CHR_F_READ,
            },
            { 0 }
        },
    },
    { 0 }
};

/* ============================================================
 *  广播
 * ============================================================ */
static void start_advertising(void)
{
    struct ble_hs_adv_fields fields = {0};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = (uint8_t *)BLE_DEVICE_NAME;
    fields.name_len = strlen(BLE_DEVICE_NAME);
    fields.name_is_complete = 1;

    if (ble_gap_adv_set_fields(&fields) != 0) {
        ESP_LOGE(TAG, "adv_set_fields failed");
        return;
    }

    struct ble_gap_adv_params adv_params = {0};
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;

    int rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, NULL, BLE_HS_FOREVER,
                               &adv_params, gap_event_cb, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "adv_start: %d", rc);
    } else {
        ESP_LOGI(TAG, "BLE 广播已启动: %s", BLE_DEVICE_NAME);
    }
}

static int gap_event_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;

    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            g_conn_handle = event->connect.conn_handle;
            ESP_LOGI(TAG, "BLE 已连接, handle=%d", g_conn_handle);
            ble_gap_adv_stop();
        } else {
            ESP_LOGW(TAG, "连接失败 status=%d", event->connect.status);
            start_advertising();
        }
        break;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "BLE 已断开, reason=%d", event->disconnect.reason);
        g_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        start_advertising();
        break;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        start_advertising();
        break;

    case BLE_GAP_EVENT_SUBSCRIBE:
        ESP_LOGI(TAG, "订阅: attr=%d notify=%d",
                 event->subscribe.attr_handle, event->subscribe.cur_notify);
        break;

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "MTU: %d", event->mtu.value);
        break;

    default:
        break;
    }
    return 0;
}

/* ============================================================
 *  NimBLE 回调 & 任务
 * ============================================================ */
static void on_sync(void)
{
    if (ble_hs_util_ensure_addr(0) != 0) {
        ESP_LOGE(TAG, "ensure_addr failed");
    }
    start_advertising();
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "BLE reset, reason=%d", reason);
}

static void notify_task(void *arg)
{
    (void)arg;

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(BLE_NOTIFY_PERIOD_MS));

        if (g_conn_handle == BLE_HS_CONN_HANDLE_NONE || g_noti_val_handle == 0) {
            continue;
        }

        g_hello_cnt++;
        char msg[32];
        snprintf(msg, sizeof(msg), "hello world %lu", (unsigned long)g_hello_cnt);

        struct os_mbuf *om = ble_hs_mbuf_from_flat(msg, strlen(msg));
        if (!om) continue;

        int rc = ble_gatts_notify_custom(g_conn_handle, g_noti_val_handle, om);
        if (rc == 0) {
            ESP_LOGI(TAG, "notify: %s", msg);
        } else {
            ESP_LOGW(TAG, "notify failed: %d", rc);
        }
    }
}

static void host_task(void *param)
{
    (void)param;
    ESP_LOGI(TAG, "NimBLE host 任务启动");
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/* ============================================================
 *  对外 API
 * ============================================================ */
esp_err_t ble_manager_init(ble_provision_cb_t cb,
                           const ble_status_provider_t *status_provider)
{
    if (!cb) return ESP_ERR_INVALID_ARG;
    g_prov_cb = cb;
    g_status  = status_provider;

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init: %s", esp_err_to_name(err));
        return err;
    }

    ble_hs_cfg.sync_cb  = on_sync;
    ble_hs_cfg.reset_cb = on_reset;

    ble_svc_gap_init();
    ble_svc_gatt_init();

    if (ble_gatts_count_cfg(g_gatt_svcs) != 0) return ESP_FAIL;
    if (ble_gatts_add_svcs(g_gatt_svcs) != 0) return ESP_FAIL;

    ble_svc_gap_device_name_set(BLE_DEVICE_NAME);
    nimble_port_freertos_init(host_task);

    if (xTaskCreate(notify_task, "ble_notify", 4096, NULL, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "BLE 初始化完成: %s", BLE_DEVICE_NAME);
    return ESP_OK;
}
/* ==== 文件结束 ==== */