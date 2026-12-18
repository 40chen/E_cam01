/*
 * app_control.c — BLE / WiFi 共用的控制命令分发
 *
 * 支持：
 *   {"t":"status"}                       状态 + 能力表
 *   {"t":"wifi","cmd":"scan|join|status|forget"}
 *   {"t":"cam","cmd":"capture|record|effect"}
 *   {"t":"led","cmd":"set",...}
 *   {"t":"stream","cmd":"on|off"}
 *
 * 图传不在命令里：BLE 永远不做图传，WiFi 图传由 /api/frame.jpg 提供，
 * 这里只控制它的开关。
 */
#include "app_control.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"

#include "app_camera.h"
#include "app_led2812.h"
#include "app_settings.h"
#include "app_video.h"
#include "app_web.h"
#include "app_wifi.h"
#include "firmware_version.h"

static const char *TAG = "control";
static app_control_reply_cb_t s_default_reply = NULL;

static void reply_obj(app_control_reply_cb_t reply, cJSON *root)
{
    char *text = cJSON_PrintUnformatted(root);
    if (text != NULL) {
        app_control_reply_cb_t cb = reply ? reply : s_default_reply;
        if (cb != NULL) {
            cb(text);
        }
        free(text);
    }
    cJSON_Delete(root);
}

static void reply_simple(app_control_reply_cb_t reply, const char *t,
                         const char *field, const char *value)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "t", t);
    if (field != NULL) {
        cJSON_AddStringToObject(root, field, value);
    }
    reply_obj(reply, root);
}

static void sta_ip(char *buf, size_t len)
{
    buf[0] = '\0';
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif == NULL) {
        return;
    }
    esp_netif_ip_info_t info;
    if (esp_netif_get_ip_info(netif, &info) == ESP_OK) {
        inet_ntoa_r(info.ip.addr, buf, len);
    }
}

void app_control_set_default_reply(app_control_reply_cb_t cb)
{
    s_default_reply = cb;
}

/*---------------------------------------------------------------------------
 * 状态 + 能力表
 *-------------------------------------------------------------------------*/
static void cmd_status(app_control_reply_cb_t reply)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "t", "status");
    cJSON_AddStringToObject(root, "firmware", FW_VERSION);

    char ip[16] = { 0 };
    sta_ip(ip, sizeof(ip));
    cJSON_AddStringToObject(root, "ip", ip);
    cJSON_AddStringToObject(root, "wifi_status", app_wifi_status_str());

    cJSON *features = cJSON_CreateObject();
    cJSON_AddBoolToObject(features, "photo", cJSON_True);
    cJSON_AddBoolToObject(features, "video", cJSON_True);
    cJSON_AddBoolToObject(features, "audio", cJSON_True);
    cJSON_AddBoolToObject(features, "stream", cJSON_True);
    cJSON_AddBoolToObject(features, "led", cJSON_True);
    cJSON_AddBoolToObject(features, "music", cJSON_False);
    cJSON_AddBoolToObject(features, "tank", cJSON_False);
    cJSON_AddBoolToObject(features, "module", cJSON_False);
    cJSON_AddBoolToObject(features, "streamOn", app_web_stream_enabled());
    cJSON_AddItemToObject(root, "features", features);

    cJSON *video = cJSON_CreateObject();
    cJSON_AddBoolToObject(video, "active", app_video_is_active());
    cJSON_AddNumberToObject(video, "frames", app_video_frame_count());
    cJSON_AddItemToObject(root, "video", video);
    reply_obj(reply, root);
}

/*---------------------------------------------------------------------------
 * WiFi 配网
 *-------------------------------------------------------------------------*/
static void wifi_scan_cb(const app_wifi_ap_t *aps, int count, esp_err_t err)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "t", "wifi_list");
    cJSON_AddNumberToObject(root, "err", (int)err);
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < count && aps != NULL; i++) {
        cJSON *ap = cJSON_CreateObject();
        cJSON_AddStringToObject(ap, "ssid", aps[i].ssid);
        cJSON_AddNumberToObject(ap, "rssi", aps[i].rssi);
        cJSON_AddBoolToObject(ap, "needs_pass", aps[i].needs_pass);
        cJSON_AddItemToArray(arr, ap);
    }
    cJSON_AddItemToObject(root, "aps", arr);
    reply_obj(NULL, root);      /* 扫描结果总是走 BLE 主动上报 */
}

static void cmd_wifi(app_control_reply_cb_t reply, cJSON *obj)
{
    cJSON *jc = cJSON_GetObjectItemCaseSensitive(obj, "cmd");
    const char *cmd = (jc && cJSON_IsString(jc)) ? jc->valuestring : "";

    if (strcmp(cmd, "scan") == 0) {
        if (app_wifi_scan(wifi_scan_cb) != ESP_OK) {
            reply_simple(reply, "wifi_list", "error", "scan busy");
        }
        return;
    }
    if (strcmp(cmd, "join") == 0) {
        cJSON *js = cJSON_GetObjectItemCaseSensitive(obj, "ssid");
        cJSON *jp = cJSON_GetObjectItemCaseSensitive(obj, "pass");
        const char *ssid = (js && cJSON_IsString(js)) ? js->valuestring : "";
        const char *pass = (jp && cJSON_IsString(jp)) ? jp->valuestring : "";
        if (ssid[0] == '\0') {
            reply_simple(reply, "wifi_state", "error", "empty ssid");
            return;
        }
        app_settings_set_wifi_ssid(ssid);
        app_settings_set_wifi_pass(pass);
        app_wifi_connect(ssid, pass);
        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "t", "wifi_state");
        cJSON_AddStringToObject(root, "state", "connecting");
        cJSON_AddStringToObject(root, "ssid", ssid);
        reply_obj(reply, root);
        return;
    }
    if (strcmp(cmd, "status") == 0) {
        char ip[16] = { 0 };
        sta_ip(ip, sizeof(ip));
        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "t", "wifi_state");
        cJSON_AddStringToObject(root, "state", app_wifi_is_connected() ? "ok" : "down");
        cJSON_AddStringToObject(root, "ip", ip);
        cJSON_AddStringToObject(root, "ssid", app_settings_wifi_ssid());
        reply_obj(reply, root);
        return;
    }
    if (strcmp(cmd, "forget") == 0) {
        app_settings_reset_wifi();
        app_wifi_disconnect();
        reply_simple(reply, "wifi_state", "state", "forgot");
        return;
    }
    reply_simple(reply, "wifi_state", "error", "unknown cmd");
}

/*---------------------------------------------------------------------------
 * 相机
 *-------------------------------------------------------------------------*/
static void capture_task(void *arg)
{
    (void)arg;
    char path[96] = { 0 };
    esp_err_t err = app_camera_capture(path, sizeof(path));
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "t", "cam_result");
    cJSON_AddStringToObject(root, "cmd", "capture");
    cJSON_AddBoolToObject(root, "ok", err == ESP_OK);
    if (err == ESP_OK) {
        cJSON_AddStringToObject(root, "path", path);
    }
    reply_obj(NULL, root);      /* BLE 异步回包 */
    vTaskDelete(NULL);
}

static void cmd_cam(app_control_reply_cb_t reply, cJSON *obj, bool async_capture)
{
    cJSON *jc = cJSON_GetObjectItemCaseSensitive(obj, "cmd");
    const char *cmd = (jc && cJSON_IsString(jc)) ? jc->valuestring : "";

    if (strcmp(cmd, "capture") == 0) {
        if (!app_camera_is_running() && app_camera_start() != ESP_OK) {
            reply_simple(reply, "cam_result", "error", "camera start failed");
            return;
        }
        if (async_capture) {
            if (xTaskCreate(capture_task, "ctl_cap", 4096, NULL, 5, NULL) != pdPASS) {
                reply_simple(reply, "cam_result", "error", "no memory");
            }
            return;
        }
        char path[96] = { 0 };
        esp_err_t err = app_camera_capture(path, sizeof(path));
        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "t", "cam_result");
        cJSON_AddStringToObject(root, "cmd", "capture");
        cJSON_AddBoolToObject(root, "ok", err == ESP_OK);
        if (err == ESP_OK) {
            cJSON_AddStringToObject(root, "path", path);
        }
        reply_obj(reply, root);
        return;
    }

    if (strcmp(cmd, "record") == 0) {
        cJSON *ja = cJSON_GetObjectItemCaseSensitive(obj, "action");
        const char *action = (ja && cJSON_IsString(ja)) ? ja->valuestring : "";
        if (strcmp(action, "start") == 0) {
            if (!app_camera_is_running() && app_camera_start() != ESP_OK) {
                reply_simple(reply, "cam_result", "error", "camera start failed");
                return;
            }
            char path[96] = { 0 };
            esp_err_t err = app_video_start(path, sizeof(path));
            if (err != ESP_OK) {
                reply_simple(reply, "cam_result", "error", "video start failed");
                return;
            }
            cJSON *root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "t", "cam_result");
            cJSON_AddStringToObject(root, "cmd", "record");
            cJSON_AddStringToObject(root, "action", "start");
            cJSON_AddStringToObject(root, "path", path);
            reply_obj(reply, root);
        } else {
            app_video_request_stop();
            reply_simple(reply, "cam_result", "cmd", "record_stop");
        }
        return;
    }

    if (strcmp(cmd, "effect") == 0) {
        cJSON *jv = cJSON_GetObjectItemCaseSensitive(obj, "value");
        int v = (jv && cJSON_IsNumber(jv)) ? jv->valueint : -1;
        if (v < 0 || v > 2 || app_camera_set_effect((app_camera_effect_t)v) != ESP_OK) {
            reply_simple(reply, "cam_result", "error", "effect failed");
        } else {
            reply_simple(reply, "cam_result", "cmd", "effect_ok");
        }
        return;
    }
    reply_simple(reply, "cam_result", "error", "unknown cmd");
}

/*---------------------------------------------------------------------------
 * 灯 / 图传
 *-------------------------------------------------------------------------*/
static void cmd_led(app_control_reply_cb_t reply, cJSON *obj)
{
    cJSON *jc = cJSON_GetObjectItemCaseSensitive(obj, "cmd");
    const char *cmd = (jc && cJSON_IsString(jc)) ? jc->valuestring : "set";
    if (strcmp(cmd, "set") == 0) {
        if (!app_led2812_is_active() && app_led2812_enable() != ESP_OK) {
            reply_simple(reply, "led_result", "error", "led start failed");
            return;
        }
        cJSON *je = cJSON_GetObjectItemCaseSensitive(obj, "effect");
        if (je && cJSON_IsNumber(je)) {
            int v = je->valueint;
            /* 上位机老 UI：0=手动 1=频谱 2=测试；lite 没有频谱，按测试处理 */
            app_led2812_set_effect(v <= 0 ? APP_LED_EFFECT_MANUAL : APP_LED_EFFECT_TEST);
        }
        cJSON *jh = cJSON_GetObjectItemCaseSensitive(obj, "h");
        cJSON *js = cJSON_GetObjectItemCaseSensitive(obj, "s");
        if (jh || js) {
            uint8_t h = 0, s = 255;
            app_led2812_get_hsv(&h, &s);
            if (jh && cJSON_IsNumber(jh)) h = (uint8_t)jh->valueint;
            if (js && cJSON_IsNumber(js)) s = (uint8_t)js->valueint;
            app_led2812_set_hsv(h, s);
        }
        cJSON *jb = cJSON_GetObjectItemCaseSensitive(obj, "brightness");
        if (jb && cJSON_IsNumber(jb)) {
            app_led2812_set_brightness((uint8_t)jb->valueint);
        }
    }
    reply_simple(reply, "led_result", "cmd", cmd);
}

static void cmd_stream(app_control_reply_cb_t reply, cJSON *obj)
{
    cJSON *jc = cJSON_GetObjectItemCaseSensitive(obj, "cmd");
    const char *cmd = (jc && cJSON_IsString(jc)) ? jc->valuestring : "";
    if (strcmp(cmd, "on") == 0) {
        app_web_set_stream_enabled(true);
    } else if (strcmp(cmd, "off") == 0) {
        app_web_set_stream_enabled(false);
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "t", "stream_state");
    cJSON_AddBoolToObject(root, "on", app_web_stream_enabled());
    reply_obj(reply, root);
}

/*---------------------------------------------------------------------------
 * 入口
 *-------------------------------------------------------------------------*/
esp_err_t app_control_handle(const char *json, app_control_reply_cb_t reply,
                             bool async_capture)
{
    if (json == NULL || json[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *obj = cJSON_Parse(json);
    if (obj == NULL) {
        ESP_LOGW(TAG, "invalid JSON line: %.64s", json);
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *jt = cJSON_GetObjectItemCaseSensitive(obj, "t");
    const char *t = (jt && cJSON_IsString(jt)) ? jt->valuestring : "";

    if (strcmp(t, "status") == 0) {
        cmd_status(reply);
    } else if (strcmp(t, "wifi") == 0) {
        cmd_wifi(reply, obj);
    } else if (strcmp(t, "cam") == 0) {
        cmd_cam(reply, obj, async_capture);
    } else if (strcmp(t, "led") == 0) {
        cmd_led(reply, obj);
    } else if (strcmp(t, "stream") == 0) {
        cmd_stream(reply, obj);
    } else {
        reply_simple(reply, "error", "msg", "unknown t");
    }
    cJSON_Delete(obj);
    return ESP_OK;
}
