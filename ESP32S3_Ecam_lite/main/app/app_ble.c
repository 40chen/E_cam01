/*
 * app_ble.c — BLE 传输层（NimBLE / Nordic UART Service）
 *
 * 只负责 BLE 链路本身：广播、连接、GATT 读写、JSON 行分包通知。
 * 命令处理全部交给 app_control.c，WiFi 控制走同一套命令，避免分叉。
 * 不做图传：JPEG 帧只走 WiFi HTTP。
 */
#include "app_ble.h"

#include <stdbool.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include "app_control.h"
#include "app_wifi.h"

static const char *TAG = "ble_lite";

void ble_store_config_init(void);

/* Nordic UART Service UUID（NimBLE 用 little-endian 字节序） */
static const ble_uuid128_t s_nus_svc_uuid = BLE_UUID128_INIT(
    0x9E, 0xCA, 0xDC, 0x24, 0x0E, 0xE5, 0xA9, 0xE0,
    0x93, 0xF3, 0xA3, 0xB5, 0x01, 0x00, 0x40, 0x6E);
static const ble_uuid128_t s_nus_rx_uuid = BLE_UUID128_INIT(
    0x9E, 0xCA, 0xDC, 0x24, 0x0E, 0xE5, 0xA9, 0xE0,
    0x93, 0xF3, 0xA3, 0xB5, 0x02, 0x00, 0x40, 0x6E);
static const ble_uuid128_t s_nus_tx_uuid = BLE_UUID128_INIT(
    0x9E, 0xCA, 0xDC, 0x24, 0x0E, 0xE5, 0xA9, 0xE0,
    0x93, 0xF3, 0xA3, 0xB5, 0x03, 0x00, 0x40, 0x6E);

static uint8_t  s_own_addr_type = 0;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_tx_handle = 0;
static char     s_line[512];
static size_t   s_line_len = 0;
static bool     s_adv_on = false;

static int gap_event_cb(struct ble_gap_event *event, void *arg);

void app_ble_notify_json(const char *json)
{
    if (json == NULL || s_conn_handle == BLE_HS_CONN_HANDLE_NONE || s_tx_handle == 0) {
        return;
    }
    const char *p = json;
    size_t left = strlen(json);
    while (left > 0) {
        size_t chunk = left > 100 ? 100 : left;
        struct os_mbuf *om = ble_hs_mbuf_from_flat(p, chunk);
        if (om == NULL) {
            return;
        }
        ble_gatts_notify_custom(s_conn_handle, s_tx_handle, om);
        p += chunk;
        left -= chunk;
    }
    struct os_mbuf *eol = ble_hs_mbuf_from_flat("\n", 1);
    if (eol != NULL) {
        ble_gatts_notify_custom(s_conn_handle, s_tx_handle, eol);
    }
}

static int gatt_rx_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    struct os_mbuf *om = ctxt->om;
    while (om != NULL) {
        for (uint16_t i = 0; i < om->om_len; i++) {
            char ch = (char)om->om_data[i];
            if (ch == '\n') {
                s_line[s_line_len] = '\0';
                if (s_line_len > 0) {
                    app_control_handle(s_line, NULL, true);
                }
                s_line_len = 0;
            } else if (s_line_len + 1 < sizeof(s_line)) {
                s_line[s_line_len++] = ch;
            }
        }
        om = om->om_next.sle_next;
    }
    return 0;
}

/* TX 只做 notify，但 NimBLE 的 ble_gatts_count_cfg 要求每个特征都有非空
 * access_cb，否则直接返回 BLE_HS_EINVAL(3)——之前 GATT 注册失败就是这里
 * 传了 NULL。给一个空回调占位即可。 */
static int gatt_tx_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)ctxt;
    (void)arg;
    return 0;
}

static const struct ble_gatt_svc_def s_gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_nus_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            {
                .uuid = &s_nus_rx_uuid.u,
                .access_cb = gatt_rx_access,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            {
                .uuid = &s_nus_tx_uuid.u,
                .access_cb = gatt_tx_access,
                .flags = BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_tx_handle,
            },
            { 0 },
        },
    },
    { 0 },
};

static void gatt_register_cb(struct ble_gatt_register_ctxt *ctxt, void *arg)
{
    (void)arg;
    if (ctxt->op == BLE_GATT_REGISTER_OP_CHR &&
        ble_uuid_cmp(ctxt->chr.chr_def->uuid, &s_nus_tx_uuid.u) == 0) {
        s_tx_handle = ctxt->chr.val_handle;
    }
}

static void start_advertising(void)
{
    struct ble_hs_adv_fields fields = { 0 };
    struct ble_gap_adv_params params = { 0 };
    const char *name = ble_svc_gap_device_name();

    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = (uint8_t *)name;
    fields.name_len = strlen(name);
    fields.name_is_complete = 1;
    fields.tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;
    fields.tx_pwr_lvl_is_present = 1;
    ble_gap_adv_set_fields(&fields);

    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    params.itvl_min = BLE_GAP_ADV_ITVL_MS(250);
    params.itvl_max = BLE_GAP_ADV_ITVL_MS(270);
    int rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &params,
                               gap_event_cb, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "advertise start failed: %d", rc);
    } else {
        s_adv_on = true;
        ESP_LOGI(TAG, "advertising as %s", name);
    }
}

static void stop_advertising(void)
{
    if (!s_adv_on) {
        return;
    }
    ble_gap_adv_stop();
    s_adv_on = false;
    ESP_LOGI(TAG, "advertising stopped (WiFi connected)");
}

static int gap_event_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    if (event->type == BLE_GAP_EVENT_CONNECT) {
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            ESP_LOGI(TAG, "BLE connected");
            app_control_handle("{\"t\":\"status\"}", NULL, true);
        } else {
            s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            if (!app_wifi_is_connected()) {
                start_advertising();
            }
        }
    } else if (event->type == BLE_GAP_EVENT_DISCONNECT) {
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        if (!app_wifi_is_connected()) {
            start_advertising();
        }
    }
    return 0;
}

static void on_sync(void)
{
    int rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "infer addr type failed: %d", rc);
        return;
    }
    if (!app_wifi_is_connected()) {
        start_advertising();
    }
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE reset: %d", reason);
}

/* WiFi 连上后 BLE 只作兜底：断掉当前连接并停广播；掉网再恢复 */
static void ble_wifi_watch_task(void *param)
{
    (void)param;
    bool last_wifi_up = false;
    while (1) {
        bool up = app_wifi_is_connected();
        if (up != last_wifi_up) {
            last_wifi_up = up;
            if (up) {
                if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
                    ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
                }
                stop_advertising();
            } else {
                start_advertising();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

static void ble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t app_ble_start(void)
{
    app_control_set_default_reply(app_ble_notify_json);

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble init failed: %s", esp_err_to_name(err));
        return err;
    }

    ble_svc_gap_device_name_set("ECAM-A1");
    ble_svc_gap_init();
    ble_svc_gatt_init();

    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.gatts_register_cb = gatt_register_cb;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_store_config_init();

    int rc = ble_gatts_count_cfg(s_gatt_svcs);
    if (rc == 0) {
        rc = ble_gatts_add_svcs(s_gatt_svcs);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "GATT register failed: %d", rc);
        return ESP_FAIL;
    }

    nimble_port_freertos_init(ble_host_task);
    /* 4096：2048 实测在 WiFi 连上、调用 ble_gap_adv_stop() 时栈溢出
     * （NimBLE GAP/HCI 调用链较深）。内部 RAM 现在有 40KB+ 余量。 */
    xTaskCreatePinnedToCore(ble_wifi_watch_task, "ble_wifi", 4096, NULL, 3, NULL, 0);
    ESP_LOGI(TAG, "BLE control started (fallback only; no image over BLE)");
    return ESP_OK;
}
