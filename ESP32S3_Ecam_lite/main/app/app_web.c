/*
 * app_web.c — 精简 HTTP 桥（R_rcbot 上位机兼容）
 *
 * 完整版 app_web.c 带音乐 / 履带车 / 模块 / U 盘等一整套接口，lite 分支没有
 * 这些功能。这里只实现相机链路真正需要的接口，并保留 R_rcbot 的
 * ecam.normalize() 所需的 music/module 占位字段，避免上位机解析失败。
 *
 * 所有接口都在 httpd 任务里跑；耗时操作（JPEG 编码、写卡）由 app_camera /
 * app_video 自己的锁串行化，不直接操作 LVGL 对象。
 */
#include "app_web.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "lwip/inet.h"

#include "app_camera.h"
#include "app_control.h"
#include "app_led2812.h"
#include "app_settings.h"
#include "app_storage.h"
#include "app_video.h"
#include "app_wifi.h"
#include "firmware_version.h"

static const char *TAG = "web_lite";
static httpd_handle_t s_server = NULL;
static volatile bool s_stream_enabled = true;
static char s_http_reply[1024] = { 0 };

static void control_reply_cb(const char *json)
{
    if (json != NULL) {
        strlcpy(s_http_reply, json, sizeof(s_http_reply));
    }
}

/*---------------------------------------------------------------------------
 * 小工具
 *-------------------------------------------------------------------------*/
static void send_json(httpd_req_t *req, cJSON *root, const char *status)
{
    char *text = cJSON_PrintUnformatted(root);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, text ? text : "{}", HTTPD_RESP_USE_STRLEN);
    if (text != NULL) {
        free(text);
    }
    cJSON_Delete(root);
}

static cJSON *ok_json(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", cJSON_True);
    return root;
}

static void send_error(httpd_req_t *req, const char *status, const char *msg)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", cJSON_False);
    cJSON_AddStringToObject(root, "error", msg);
    send_json(req, root, status);
}

static bool get_query(httpd_req_t *req, char *buf, size_t len)
{
    return httpd_req_get_url_query_str(req, buf, len) == ESP_OK;
}

static bool query_str(httpd_req_t *req, const char *key, char *out, size_t len)
{
    char query[256] = { 0 };
    if (!get_query(req, query, sizeof(query))) {
        return false;
    }
    return httpd_query_key_value(query, key, out, len) == ESP_OK;
}

static bool query_int(httpd_req_t *req, const char *key, int *out)
{
    char buf[32] = { 0 };
    if (!query_str(req, key, buf, sizeof(buf))) {
        return false;
    }
    char *end = NULL;
    long v = strtol(buf, &end, 10);
    if (end == buf) {
        return false;
    }
    *out = (int)v;
    return true;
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

/*---------------------------------------------------------------------------
 * GET /api/status
 *-------------------------------------------------------------------------*/
static esp_err_t h_status(httpd_req_t *req)
{
    cJSON *root = ok_json();
    char ip[16] = { 0 };
    sta_ip(ip, sizeof(ip));

    cJSON_AddStringToObject(root, "ip", ip);
    cJSON_AddStringToObject(root, "firmware", FW_VERSION);
    cJSON_AddStringToObject(root, "build", FW_BUILD_STAMP);

    cJSON *wifi = cJSON_CreateObject();
    cJSON_AddBoolToObject(wifi, "connected", app_wifi_is_connected());
    cJSON_AddStringToObject(wifi, "ssid", app_settings_wifi_ssid());
    cJSON_AddStringToObject(wifi, "ip", ip);
    cJSON_AddStringToObject(wifi, "status", app_wifi_status_str());
    cJSON_AddItemToObject(root, "wifi", wifi);

    cJSON *storage = cJSON_CreateObject();
    cJSON_AddBoolToObject(storage, "ready", app_storage_ready());
    cJSON_AddNumberToObject(storage, "free", (double)app_storage_free_bytes());
    cJSON_AddItemToObject(root, "storage", storage);

    cJSON *camera = cJSON_CreateObject();
    cJSON_AddBoolToObject(camera, "running", app_camera_is_running());
    cJSON_AddNumberToObject(camera, "effect", (int)app_camera_get_effect());
    cJSON_AddItemToObject(root, "camera", camera);

    /* lite 没有音乐和模块。给占位字段，R_rcbot 的 normalize() 才不会空白。 */
    cJSON *music = cJSON_CreateObject();
    cJSON_AddNumberToObject(music, "state", 0);
    cJSON_AddNumberToObject(music, "index", 0);
    cJSON_AddStringToObject(music, "name", "");
    cJSON_AddNumberToObject(music, "position", 0);
    cJSON_AddNumberToObject(music, "duration", 0);
    cJSON_AddNumberToObject(music, "count", 0);
    cJSON_AddNumberToObject(music, "volume", 0);
    cJSON_AddItemToObject(root, "music", music);

    cJSON *led = cJSON_CreateObject();
    uint8_t h = 0, s = 0;
    app_led2812_get_hsv(&h, &s);
    cJSON_AddBoolToObject(led, "active", app_led2812_is_active());
    cJSON_AddNumberToObject(led, "effect", (int)app_led2812_effect());
    cJSON_AddNumberToObject(led, "brightness", app_led2812_brightness());
    cJSON_AddNumberToObject(led, "h", h);
    cJSON_AddNumberToObject(led, "s", s);
    cJSON_AddItemToObject(root, "led", led);

    cJSON *module = cJSON_CreateObject();
    cJSON_AddNumberToObject(module, "selected", 0);
    cJSON_AddArrayToObject(module, "implemented");
    cJSON_AddItemToObject(root, "module", module);

    cJSON *video = cJSON_CreateObject();
    cJSON_AddBoolToObject(video, "active", app_video_is_active());
    cJSON_AddNumberToObject(video, "frames", app_video_frame_count());
    cJSON_AddStringToObject(video, "path", app_video_last_path());
    cJSON_AddItemToObject(root, "video", video);

    /* 上位机按这张能力表灰显按钮：lite 没有音乐/履带车/模块，图传可控 */
    cJSON *features = cJSON_CreateObject();
    cJSON_AddBoolToObject(features, "photo", cJSON_True);
    cJSON_AddBoolToObject(features, "video", cJSON_True);
    cJSON_AddBoolToObject(features, "audio", cJSON_True);
    cJSON_AddBoolToObject(features, "stream", cJSON_True);
    cJSON_AddBoolToObject(features, "led", cJSON_True);
    cJSON_AddBoolToObject(features, "music", cJSON_False);
    cJSON_AddBoolToObject(features, "tank", cJSON_False);
    cJSON_AddBoolToObject(features, "module", cJSON_False);
    cJSON_AddBoolToObject(features, "streamOn", s_stream_enabled);
    cJSON_AddItemToObject(root, "features", features);

    send_json(req, root, "200 OK");
    return ESP_OK;
}

/*---------------------------------------------------------------------------
 * GET /api/frame.jpg
 *-------------------------------------------------------------------------*/
static esp_err_t h_frame(httpd_req_t *req)
{
    if (!s_stream_enabled) {
        send_error(req, "503 Service Unavailable", "Stream disabled");
        return ESP_OK;
    }
    uint8_t *jpg = NULL;
    size_t len = 0;
    esp_err_t err = app_camera_preview_jpeg(&jpg, &len);
    if (err != ESP_OK || jpg == NULL) {
        send_error(req, "503 Service Unavailable", "Camera frame unavailable");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_send(req, (const char *)jpg, len);
    free(jpg);
    return ESP_OK;
}

/*---------------------------------------------------------------------------
 * POST /api/capture
 *-------------------------------------------------------------------------*/
static esp_err_t h_capture(httpd_req_t *req)
{
    if (!app_camera_is_running()) {
        send_error(req, "409 Conflict", "Camera not running");
        return ESP_OK;
    }
    char path[96] = { 0 };
    esp_err_t err = app_camera_capture(path, sizeof(path));
    if (err != ESP_OK) {
        send_error(req, "500 Internal Server Error", "Capture failed");
        return ESP_OK;
    }
    cJSON *root = ok_json();
    cJSON_AddStringToObject(root, "path", path);
    send_json(req, root, "200 OK");
    return ESP_OK;
}

/*---------------------------------------------------------------------------
 * GET /api/photos  +  GET /api/photo?name=
 *-------------------------------------------------------------------------*/
typedef struct {
    cJSON *array;
    int    count;
} photo_ctx_t;

static bool photo_cb(const char *name, void *user)
{
    photo_ctx_t *ctx = (photo_ctx_t *)user;
    char path[128] = { 0 };
    snprintf(path, sizeof(path), APP_PHOTO_DIR "/%s", name);
    struct stat st;
    long size = (stat(path, &st) == 0) ? (long)st.st_size : 0;

    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "name", name);
    cJSON_AddNumberToObject(item, "size", size);
    cJSON_AddItemToArray(ctx->array, item);
    ctx->count++;
    return true;
}

static esp_err_t h_photos(httpd_req_t *req)
{
    cJSON *root = ok_json();
    cJSON *array = cJSON_CreateArray();
    if (array == NULL) {
        cJSON_Delete(root);
        send_error(req, "500 Internal Server Error", "Out of memory");
        return ESP_OK;
    }
    photo_ctx_t ctx = { .array = array, .count = 0 };
    if (app_storage_ready()) {
        app_storage_list(APP_PHOTO_DIR, ".jpg", photo_cb, &ctx);
    }
    cJSON_AddNumberToObject(root, "total", ctx.count);
    cJSON_AddItemToObject(root, "photos", array);
    send_json(req, root, "200 OK");
    return ESP_OK;
}

static esp_err_t h_photo(httpd_req_t *req)
{
    char name[96] = { 0 };
    if (!query_str(req, "name", name, sizeof(name)) || name[0] == '\0' ||
        strchr(name, '/') != NULL || strchr(name, '\\') != NULL ||
        strstr(name, "..") != NULL) {
        send_error(req, "400 Bad Request", "Invalid photo name");
        return ESP_OK;
    }
    char path[160] = { 0 };
    snprintf(path, sizeof(path), APP_PHOTO_DIR "/%s", name);
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        send_error(req, "404 Not Found", "Photo not found");
        return ESP_OK;
    }

    httpd_resp_set_type(req, "image/jpeg");
    char buf[2048];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (httpd_resp_send_chunk(req, buf, n) != ESP_OK) {
            break;
        }
    }
    fclose(f);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

/*---------------------------------------------------------------------------
 * POST /api/camera
 *-------------------------------------------------------------------------*/
static esp_err_t h_camera_ctl(httpd_req_t *req)
{
    int effect = -1;
    if (!query_int(req, "effect", &effect) || effect < 0 || effect > 2) {
        send_error(req, "400 Bad Request", "effect must be 0..2");
        return ESP_OK;
    }
    esp_err_t err = app_camera_set_effect((app_camera_effect_t)effect);
    if (err != ESP_OK) {
        send_error(req, "409 Conflict", "Effect unavailable");
        return ESP_OK;
    }
    cJSON *root = ok_json();
    cJSON_AddNumberToObject(root, "effect", effect);
    send_json(req, root, "200 OK");
    return ESP_OK;
}

/*---------------------------------------------------------------------------
 * GET/POST /api/led
 *-------------------------------------------------------------------------*/
static esp_err_t h_led(httpd_req_t *req)
{
    if (req->method == HTTP_POST) {
        int effect = -1, h = -1, s = -1, bright = -1;
        if (query_int(req, "effect", &effect)) {
            /* lite 只有 MANUAL(0) / TEST(1)，没有频谱(2)。
             * R_rcbot 老 UI 的 1=频谱、2=测试，这里做兼容映射。 */
            app_led_effect_t target;
            if (effect == 0) {
                target = APP_LED_EFFECT_MANUAL;
            } else if (effect == 1 || effect == 2) {
                target = APP_LED_EFFECT_TEST;
            } else {
                send_error(req, "400 Bad Request", "effect must be 0..2");
                return ESP_OK;
            }
            esp_err_t err = app_led2812_set_effect(target);
            if (err != ESP_OK) {
                send_error(req, "409 Conflict", "LED not active");
                return ESP_OK;
            }
        }
        if (query_int(req, "h", &h) || query_int(req, "s", &s)) {
            if (h < 0) h = 0;
            if (s < 0) s = 255;
            app_led2812_set_hsv((uint8_t)(h & 0xff), (uint8_t)(s & 0xff));
        }
        if (query_int(req, "brightness", &bright)) {
            app_led2812_set_brightness((uint8_t)(bright < 0 ? 0 :
                                                 bright > 100 ? 100 : bright));
        }
    }

    cJSON *root = ok_json();
    uint8_t h = 0, s = 0;
    app_led2812_get_hsv(&h, &s);
    cJSON_AddBoolToObject(root, "active", app_led2812_is_active());
    cJSON_AddNumberToObject(root, "effect", (int)app_led2812_effect());
    cJSON_AddNumberToObject(root, "brightness", app_led2812_brightness());
    cJSON_AddNumberToObject(root, "h", h);
    cJSON_AddNumberToObject(root, "s", s);
    send_json(req, root, "200 OK");
    return ESP_OK;
}

/*---------------------------------------------------------------------------
 * GET/POST /api/video
 *-------------------------------------------------------------------------*/
static esp_err_t h_video(httpd_req_t *req)
{
    if (req->method == HTTP_POST) {
        char action[16] = { 0 };
        if (!query_str(req, "action", action, sizeof(action))) {
            send_error(req, "400 Bad Request", "action required");
            return ESP_OK;
        }
        if (strcmp(action, "start") == 0) {
            /* HTTP 远程录制的常见场景：用户不在取景页，取帧任务没跑。
             * 先起预览（无 UI 回调时 app_camera 仍会供帧给录像）。 */
            if (!app_camera_is_running()) {
                esp_err_t err = app_camera_start();
                if (err != ESP_OK) {
                    send_error(req, "503 Service Unavailable", "Camera start failed");
                    return ESP_OK;
                }
            }
            char path[96] = { 0 };
            esp_err_t err = app_video_start(path, sizeof(path));
            if (err != ESP_OK) {
                send_error(req, err == ESP_ERR_NO_MEM ? "507 Insufficient Storage" :
                                 "409 Conflict", "Video start failed");
                return ESP_OK;
            }
        } else if (strcmp(action, "stop") == 0) {
            app_video_request_stop();
        } else {
            send_error(req, "400 Bad Request", "action must be start|stop");
            return ESP_OK;
        }
    }

    cJSON *root = ok_json();
    cJSON_AddBoolToObject(root, "active", app_video_is_active());
    cJSON_AddNumberToObject(root, "frames", app_video_frame_count());
    cJSON_AddStringToObject(root, "path", app_video_last_path());
    send_json(req, root, "200 OK");
    return ESP_OK;
}

/*---------------------------------------------------------------------------
 * POST /api/control —— WiFi 链路也能下发和 BLE 一样的 JSON 命令
 *-------------------------------------------------------------------------*/
static esp_err_t h_control(httpd_req_t *req)
{
    char body[1024] = { 0 };
    int len = httpd_req_recv(req, body, sizeof(body) - 1);
    if (len <= 0) {
        send_error(req, "400 Bad Request", "empty body");
        return ESP_OK;
    }
    body[len] = '\0';
    s_http_reply[0] = '\0';
    esp_err_t err = app_control_handle(body, control_reply_cb, false);
    if (err != ESP_OK || s_http_reply[0] == '\0') {
        send_error(req, "400 Bad Request", "invalid command");
        return ESP_OK;
    }
    httpd_resp_set_status(req, "200 OK");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, s_http_reply);
    return ESP_OK;
}

/*---------------------------------------------------------------------------
 * 路由表
 *-------------------------------------------------------------------------*/
static const httpd_uri_t s_uris[] = {
    { .uri = "/api/status",  .method = HTTP_GET,  .handler = h_status },
    { .uri = "/api/frame.jpg", .method = HTTP_GET, .handler = h_frame },
    { .uri = "/api/capture", .method = HTTP_POST, .handler = h_capture },
    { .uri = "/api/photos",  .method = HTTP_GET,  .handler = h_photos },
    { .uri = "/api/photo",   .method = HTTP_GET,  .handler = h_photo },
    { .uri = "/api/camera",  .method = HTTP_POST, .handler = h_camera_ctl },
    { .uri = "/api/led",     .method = HTTP_GET,  .handler = h_led },
    { .uri = "/api/led",     .method = HTTP_POST, .handler = h_led },
    { .uri = "/api/video",   .method = HTTP_GET,  .handler = h_video },
    { .uri = "/api/video",   .method = HTTP_POST, .handler = h_video },
    { .uri = "/api/control", .method = HTTP_POST, .handler = h_control },
};

esp_err_t app_web_start(void)
{
    if (s_server != NULL) {
        return ESP_OK;
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 80;
    cfg.stack_size = 6144;
    /* httpd 放 core 1、优先级 2：低于预览(3)/录像编码(4)/音频(5)，只用 core 1
     * 的空闲时间（IDLE1 约 80%），既不再和 core 0 上的 LVGL(48%)+cam_task(20%)
     * 抢 CPU（之前 /api/capture 编码 4.8s、写卡 5~9s 就是被饿出来的），也不会
     * 抢占预览任务的取帧节拍。 */
    cfg.task_priority = 2;
    cfg.core_id = 1;
    /* IDF 5.1 的 httpd_config_t 没有 max_req_hdr_len 字段；
     * 请求头上限由 CONFIG_HTTPD_MAX_REQ_HDR_LEN 在 sdkconfig 里配。
     *
     * 路由表有 11 条，而 HTTPD_DEFAULT_CONFIG() 的 max_uri_handlers 只有 8。
     * 不放大就会在第 9 条起注册失败（ESP_ERR_HTTPD_HANDLERS_FULL），实测
     * /api/video（GET/POST）和 /api/control 全被丢掉：上位机能看图传，
     * 但点"关图传"发的 POST /api/control 返回 404，开关关不掉；录像也调不了。
     * 留一点余量给以后加接口。 */
    cfg.max_uri_handlers = 16;

    esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd start failed: %s", esp_err_to_name(err));
        return err;
    }
    for (size_t i = 0; i < sizeof(s_uris) / sizeof(s_uris[0]); i++) {
        err = httpd_register_uri_handler(s_server, &s_uris[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed: %s", s_uris[i].uri, esp_err_to_name(err));
        }
    }
    char ip[16] = { 0 };
    sta_ip(ip, sizeof(ip));
    ESP_LOGI(TAG, "HTTP bridge ready: http://%s:80", ip[0] ? ip : "<dhcp>");
    return ESP_OK;
}

void app_web_set_stream_enabled(bool enabled)
{
    s_stream_enabled = enabled;
    ESP_LOGI(TAG, "image stream %s", enabled ? "on" : "off");
}

bool app_web_stream_enabled(void)
{
    return s_stream_enabled;
}

void app_web_stop(void)
{
    if (s_server != NULL) {
        httpd_stop(s_server);
        s_server = NULL;
    }
}
