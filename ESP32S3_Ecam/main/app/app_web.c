/*
 * app_web.c — HTTP 桥
 * ============================================================================
 * 接口契约（小程序 utils/ecam.js 与这里靠字段名耦合，改一边必须改另一边）：
 *
 *   GET  /api/status      → 整机状态（firmware = 发版版本号，build = 编译时间戳）
 *   GET  /api/frame.jpg   → 单帧 JPEG（取景轮询；先缩到 QVGA 再编码，
 *                            见 app_camera_preview_jpeg()）
 *   POST /api/capture     → 拍一张存 TF 卡，回 {ok,path}（屏幕跟到取景页）
 *   GET  /api/photos      → {ok,total,photos:[{name,size}]}，按文件名倒序
 *   GET  /api/photo?name= → 原图 JPEG
 *   GET  /api/music       → {ok,count,tracks:[{index,name}],state,index,name,position,duration,volume}
 *   POST /api/music       → action=play&value=N | toggle | pause | resume | next | prev
 *                            | stop | volume&value=0~100 | seek&value=ms（屏幕跟到播放器）
 *   GET  /api/led         → {ok,active,effect,brightness,h,s}
 *   POST /api/led         → effect=0|1|2，可带 h / s / brightness（**不切屏**，高频）
 *   GET  /api/module      → {ok,selected,implemented:[...]}
 *   POST /api/module      → id=0|1|2|3（屏幕跟到 灯板 / 履带车 页）
 *   POST /api/camera      → effect=0|1|2 | action=start|stop（start 屏幕跟到取景页）
 *   POST /api/tank        → x/y=-100..100 履带车矢量（模块未启用回 409，
 *                           900ms 无新矢量自动归零；**不切屏**，高频）
 *
 * 几条刻意的取舍：
 *
 * 1. **参数只从 URL query 解析。** ESP-IDF 的 httpd 不帮你把 form body 拆成
 *    键值对，而小程序的封装把参数同时放在 query 和 body 里（见 utils/http.js），
 *    所以这一侧只认 query——少一段 body 读取、少一处缓冲区大小的坑。
 *
 * 2. **取景是轮询单帧，不是 MJPEG。** MJPEG 要一直占着一个连接和一份发送
 *    缓冲，而这块板子的 PSRAM 还得留给相机自己的 VGA 帧；1 秒一张对"看一眼
 *    画面对不对"完全够用，掉线也只是一次请求超时。
 *
 * 3. **相机按需拉起、闲置自动停。** 相机和音乐抢内部 DMA RAM（见 app_audio.h
 *    的约定），所以第一次取帧前先 app_audio_stop_and_wait()，而 20 秒没人来
 *    取帧就把相机放掉——不能因为网页看了一眼就让整机一直占着 1.5MB PSRAM。
 *    只停"本模块拉起来的"那一次，用户自己从屏幕进取景页的不归这里管。
 *
 * 4. **不做 U 盘模式、Wi-Fi/邮箱配置、照片删除与邮件。** 前两个会改整机形态
 *    或写 NVS，后两个在本地屏上做更可靠；这些都不适合做成一个 GET 就能触发。
 *
 * 5. **显式动作会让下位机屏幕跟随（v1.2.0）。** 拍照 / 进取景 → 取景页，
 *    音乐任意操作 → 播放器页，选模块 → 灯板 / 履带车页。**GET 一律不切**：
 *    上位机每 1~3 秒就要拉 status / frame / music，GET 能切页的话屏幕就成了
 *    被上位机牵着走的幻灯片。/api/led、/api/tank 这种 100ms 级的高频 POST 也
 *    不切——模块页和取景页互斥，把屏幕拽走会停掉相机，反过来打断上位机自己
 *    的实时画面。屏幕上停在设置 / 工作模式时不抢（物理用户正在做的事）。
 *    v1.3.0 起切页改用 ui_goto_deferred()：httpd 任务只投递一次异步调用，
 *    页面由 LVGL 任务重建，不再拿锁同步建控件（避免触摸与渲染一起卡住）。
 * ============================================================================
 */

#include "app_web.h"
#include "firmware_version.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "cJSON.h"
#include "esp_err.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_audio.h"
#include "app_camera.h"
#include "app_led2812.h"
#include "app_mail.h"
#include "app_module.h"
#include "app_settings.h"
#include "app_storage.h"
#include "app_tank.h"
#include "app_wifi.h"
#include "ui.h"

static const char *TAG = "web";

#define WEB_PORT              80
#define WEB_MAX_PHOTOS        200
#define PHOTO_NAME_LEN        48
#define PHOTO_CHUNK           4096
#define CAM_IDLE_STOP_US      (20 * 1000 * 1000)   /* 20 秒没人取帧就放掉相机 */

static httpd_handle_t s_server = NULL;
static TaskHandle_t   s_idle_task = NULL;

static volatile int64_t s_last_frame_us = 0;
static volatile bool    s_cam_owned_by_web = false;   /* 相机是本模块拉起来的 */

/* 照片名录缓冲放静态区：httpd 的栈只有几 KB，200 个文件名不能往栈上放 */
typedef struct {
    int  count;
    char names[WEB_MAX_PHOTOS][PHOTO_NAME_LEN];
} photo_list_t;
static photo_list_t s_photos;

/*---------------------------------------------------------------------------
 * 小工具
 *-------------------------------------------------------------------------*/

static void local_ip_str(char *buf, size_t n)
{
    if (buf == NULL || n == 0) return;
    esp_netif_ip_info_t info;

    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta != NULL && esp_netif_get_ip_info(sta, &info) == ESP_OK && info.ip.addr != 0) {
        esp_ip4addr_ntoa(&info.ip, buf, n);
        return;
    }
    esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (ap != NULL && esp_netif_get_ip_info(ap, &info) == ESP_OK && info.ip.addr != 0) {
        esp_ip4addr_ntoa(&info.ip, buf, n);
        return;
    }
    snprintf(buf, n, "0.0.0.0");
}

/** 取 query 参数；缺省时返回 dft */
static int q_int(httpd_req_t *req, const char *key, int dft)
{
    char q[160];
    char val[40];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return dft;
    if (httpd_query_key_value(q, key, val, sizeof(val)) != ESP_OK) return dft;
    return atoi(val);
}

static bool q_str(httpd_req_t *req, const char *key, char *out, size_t n)
{
    char q[256];
    if (out == NULL || n == 0) return false;
    out[0] = '\0';
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return false;
    return httpd_query_key_value(q, key, out, n) == ESP_OK;
}

static esp_err_t send_json(httpd_req_t *req, int code, cJSON *root)
{
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    if (body == NULL) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_FAIL;
    }

    char status[24];
    const char *reason = (code == 200) ? "OK"
                       : (code == 400) ? "Bad Request"
                       : (code == 404) ? "Not Found"
                       : (code == 409) ? "Conflict"
                       : (code == 503) ? "Service Unavailable"
                       : "Internal Server Error";
    snprintf(status, sizeof(status), "%d %s", code, reason);

    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
    free(body);
    return err;
}

static esp_err_t send_ok(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, 200, root);
}

static esp_err_t send_err(httpd_req_t *req, int code, const char *msg)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", msg ? msg : "error");
    return send_json(req, code, root);
}

/*---------------------------------------------------------------------------
 * 屏幕跟随：上位机按了某个键，下位机跳到对应页面
 *
 * 只认「用户在上位机点了按钮」这类显式动作（拍照 / 播放 / 选模块 / 进取景）。
 * GET 一律不切——上位机每 1~3 秒就要拉一次 status、frame、music，让 GET 也能
 * 切页的话屏幕会一直被人拽着走。
 *
 * 两个刻意的例外：
 *  - 屏幕上停在「设置 / 工作模式」时不抢：那是物理用户正在做的事，切走会丢掉
 *    未保存的选择；Wi-Fi 扫描、U 盘模式都是从设置页挂上去的浮层，也算这一类。
 *  - 摇杆 / 灯板滑块那种 100ms 级的高频 POST 不切（见 h_tank_set / h_led_set
 *    的注释）：上位机在取景页拖滑块时把屏幕拽去模块页，会连带把相机停掉，
 *    上位机的实时画面跟着断，等于自己打自己。
 *
 * 调用点都在响应发出之后：切页要拿 LVGL 锁、建新页面，慢的时候几十毫秒，
 * 不能让上位机等这个。锁拿不到（LVGL 正在渲染）就这次不切，下次动作再来。
 *-------------------------------------------------------------------------*/
#define WEB_UI_LOCK_TIMEOUT_MS  200

static void ui_focus(ui_page_id_t page)
{
    ui_page_id_t cur = ui_current_page();
    if (cur == page) {
        return;
    }
    if (cur == UI_PAGE_SETTINGS || cur == UI_PAGE_WORKMODE) {
        ESP_LOGD(TAG, "ui focus %d skipped: user is on page %d", (int)page, (int)cur);
        return;
    }
    /* 只投递，页面由 LVGL 任务自己重建：在这里同步建页面会把 LVGL 锁占几十
     * 毫秒，触摸读取跟着停——见 ui.h 的 ui_goto_deferred */
    ui_goto_deferred(page, WEB_UI_LOCK_TIMEOUT_MS);
}

/*---------------------------------------------------------------------------
 * 状态
 *-------------------------------------------------------------------------*/

static esp_err_t h_status(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) return send_err(req, 500, "oom");

    char ip[16];
    local_ip_str(ip, sizeof(ip));

    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "ip", ip);
    /* firmware = 发版版本号（见 main/firmware_version.h）；build 保留原来的
     * 编译时间戳语义。老客户端只把 firmware 当字符串显示，替换不影响兼容。 */
    cJSON_AddStringToObject(root, "firmware", FW_VERSION);
    cJSON_AddStringToObject(root, "build", FW_BUILD_STAMP);

    cJSON *wifi = cJSON_AddObjectToObject(root, "wifi");
    cJSON_AddBoolToObject(wifi, "connected", app_wifi_is_connected());
    cJSON_AddStringToObject(wifi, "ssid", app_wifi_is_connected() ? app_settings_wifi_ssid() : "");
    cJSON_AddStringToObject(wifi, "ip", ip);
    cJSON_AddStringToObject(wifi, "status", app_wifi_status_str());

    cJSON *storage = cJSON_AddObjectToObject(root, "storage");
    cJSON_AddBoolToObject(storage, "ready", app_storage_ready());
    cJSON_AddNumberToObject(storage, "free", (double)app_storage_free_bytes());

    cJSON *cam = cJSON_AddObjectToObject(root, "camera");
    cJSON_AddBoolToObject(cam, "running", app_camera_is_running());
    cJSON_AddNumberToObject(cam, "effect", (int)app_camera_get_effect());

    int index = app_audio_current_index();
    int count = app_audio_track_count();
    /* 曲目名拷出来再用：app_audio_scan() 可能在别的任务里重写这张表 */
    char name_buf[APP_AUDIO_NAME_LEN];
    name_buf[0] = '\0';
    if (count > 0 && index >= 0 && index < count) {
        app_audio_track_name_copy(index, name_buf, sizeof(name_buf));
    }
    int volume = 0;
    app_audio_get_volume(&volume);

    cJSON *music = cJSON_AddObjectToObject(root, "music");
    cJSON_AddNumberToObject(music, "state", (int)app_audio_state());
    cJSON_AddNumberToObject(music, "index", index);
    cJSON_AddStringToObject(music, "name", name_buf);
    cJSON_AddNumberToObject(music, "position", (double)app_audio_position_ms());
    cJSON_AddNumberToObject(music, "duration", (double)app_audio_duration_ms());
    cJSON_AddNumberToObject(music, "count", count);
    cJSON_AddNumberToObject(music, "volume", volume);

    uint8_t led_h = 0, led_s = 0;
    app_led2812_get_hsv(&led_h, &led_s);
    cJSON *led = cJSON_AddObjectToObject(root, "led");
    cJSON_AddBoolToObject(led, "active", app_led2812_is_active());
    cJSON_AddNumberToObject(led, "effect", (int)app_led2812_effect());
    cJSON_AddNumberToObject(led, "brightness", app_led2812_brightness());
    cJSON_AddNumberToObject(led, "h", led_h);
    cJSON_AddNumberToObject(led, "s", led_s);

    cJSON *mod = cJSON_AddObjectToObject(root, "module");
    cJSON_AddNumberToObject(mod, "selected", (int)app_module_selected());
    cJSON *impl = cJSON_AddArrayToObject(mod, "implemented");
    for (int id = 0; id < APP_MODULE_COUNT; id++) {
        if (app_module_implemented((app_module_id_t)id)) {
            cJSON_AddItemToArray(impl, cJSON_CreateNumber(id));
        }
    }

    return send_json(req, 200, root);
}

/*---------------------------------------------------------------------------
 * 相机
 *-------------------------------------------------------------------------*/

/** 确保相机在跑。相机与音乐互斥，抢不到就返回错误让调用方给 503 */
static esp_err_t ensure_camera(void)
{
    if (app_camera_is_running()) return ESP_OK;

    /* 固件既有的资源规则：相机一开，音乐必须停（内部 DMA RAM 只有一份） */
    app_audio_stop_and_wait(1000);

    esp_err_t err = app_camera_start();
    if (err == ESP_OK) {
        s_cam_owned_by_web = true;
        ESP_LOGI(TAG, "camera started for web preview");
    } else {
        ESP_LOGW(TAG, "camera start failed: %s", esp_err_to_name(err));
    }
    return err;
}

static esp_err_t h_frame(httpd_req_t *req)
{
    esp_err_t err = ensure_camera();
    if (err != ESP_OK) {
        return send_err(req, 503, "camera unavailable");
    }

    uint8_t *jpg = NULL;
    size_t len = 0;
    err = app_camera_preview_jpeg(&jpg, &len);
    if (err != ESP_OK || jpg == NULL) {
        return send_err(req, 503, "snapshot failed");
    }
    s_last_frame_us = esp_timer_get_time();

    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t sent = httpd_resp_send(req, (const char *)jpg, len);
    free(jpg);
    return sent;
}

static esp_err_t h_capture(httpd_req_t *req)
{
    if (ensure_camera() != ESP_OK) {
        return send_err(req, 503, "camera unavailable");
    }
    if (!app_storage_ready()) {
        return send_err(req, 503, "no storage");
    }

    char path[96] = {0};
    if (app_camera_capture(path, sizeof(path)) != ESP_OK) {
        return send_err(req, 500, "capture failed");
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "path", path);
    esp_err_t sent = send_json(req, 200, root);
    ui_focus(UI_PAGE_CAMERA);       /* 拍照 = 上位机在取景，屏幕跟到取景页 */
    return sent;
}

static esp_err_t h_camera_cfg(httpd_req_t *req)
{
    /* action=start|stop（取景页开关），或 effect=0|1|2 */
    char action[16];
    if (q_str(req, "action", action, sizeof(action))) {
        if (strcmp(action, "start") == 0) {
            if (ensure_camera() != ESP_OK) {
                return send_err(req, 503, "camera unavailable");
            }
            esp_err_t sent = send_ok(req);
            ui_focus(UI_PAGE_CAMERA);   /* 上位机进取景 → 屏幕也进取景 */
            return sent;
        }
        if (strcmp(action, "stop") == 0) {
            /* 只有本模块拉起来的才由本模块关，用户屏幕上的取景不归这里管 */
            if (s_cam_owned_by_web) {
                app_camera_stop();
                s_cam_owned_by_web = false;
            }
            return send_ok(req);
        }
        return send_err(req, 400, "unknown action");
    }

    int effect = q_int(req, "effect", -1);
    if (effect < 0 || effect > 2) {
        return send_err(req, 400, "effect must be 0..2");
    }
    esp_err_t err = app_camera_set_effect((app_camera_effect_t)effect);
    if (err != ESP_OK) {
        return send_err(req, 500, "effect not supported");
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddNumberToObject(root, "effect", effect);
    return send_json(req, 200, root);
}

/*---------------------------------------------------------------------------
 * 相册
 *-------------------------------------------------------------------------*/

static bool photo_collect_cb(const char *name, void *user)
{
    photo_list_t *list = (photo_list_t *)user;
    if (list->count >= WEB_MAX_PHOTOS) return false;
    strlcpy(list->names[list->count], name, PHOTO_NAME_LEN);
    list->count++;
    return true;
}

/* 文件名是 IMG_YYYYMMDD_HHMMSS / IMG_00001，按字符串倒序就是"新的在前" */
static int photo_cmp_desc(const void *a, const void *b)
{
    return strcmp((const char *)b, (const char *)a);
}

static esp_err_t h_photos(httpd_req_t *req)
{
    if (!app_storage_ready()) {
        return send_err(req, 503, "no storage");
    }

    s_photos.count = 0;
    app_storage_list(APP_PHOTO_DIR, ".jpg", photo_collect_cb, &s_photos);
    if (s_photos.count > 1) {
        qsort(s_photos.names, s_photos.count, PHOTO_NAME_LEN, photo_cmp_desc);
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddNumberToObject(root, "total", s_photos.count);
    cJSON *arr = cJSON_AddArrayToObject(root, "photos");

    for (int i = 0; i < s_photos.count; i++) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "name", s_photos.names[i]);

        char path[128];
        snprintf(path, sizeof(path), "%s/%s", APP_PHOTO_DIR, s_photos.names[i]);
        struct stat st;
        cJSON_AddNumberToObject(item, "size", (stat(path, &st) == 0) ? (double)st.st_size : 0);

        cJSON_AddItemToArray(arr, item);
    }
    return send_json(req, 200, root);
}

/** 文件名只允许出现在一个层级里：不许带路径分隔符、不许 .. */
static bool safe_photo_name(const char *name)
{
    if (name == NULL || name[0] == '\0') return false;
    if (strstr(name, "..") != NULL) return false;
    if (strchr(name, '/') != NULL || strchr(name, '\\') != NULL) return false;
    size_t n = strlen(name);
    return n < PHOTO_NAME_LEN;
}

static esp_err_t h_photo(httpd_req_t *req)
{
    char name[PHOTO_NAME_LEN];
    if (!q_str(req, "name", name, sizeof(name)) || !safe_photo_name(name)) {
        return send_err(req, 400, "bad name");
    }

    char path[128];
    snprintf(path, sizeof(path), "%s/%s", APP_PHOTO_DIR, name);

    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0) {
        return send_err(req, 404, "not found");
    }

    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return send_err(req, 500, "open failed");
    }

    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=60");

    /* 分块发，不把整张图读进内存（VGA JPEG 一两百 KB，PSRAM 要留给相机） */
    static char chunk[PHOTO_CHUNK];
    size_t got;
    esp_err_t err = ESP_OK;
    while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        err = httpd_resp_send_chunk(req, chunk, got);
        if (err != ESP_OK) break;
    }
    fclose(f);

    if (err == ESP_OK) {
        httpd_resp_send_chunk(req, NULL, 0);   /* 结束分块 */
    }
    return err;
}

/*---------------------------------------------------------------------------
 * 音乐
 *-------------------------------------------------------------------------*/

static esp_err_t music_dump(httpd_req_t *req, bool refresh)
{
    int count = app_audio_track_count();
    if (refresh || count == 0) {
        count = app_audio_scan(NULL);
    }

    int index = app_audio_current_index();
    int volume = 0;
    app_audio_get_volume(&volume);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddNumberToObject(root, "count", count);
    cJSON *arr = cJSON_AddArrayToObject(root, "tracks");
    /* 每条名字都拷进局部缓冲再写进 JSON：曲目表随时可能被
     * app_audio_scan() 重写，直接用 app_audio_track_name() 的返回值
     * 可能拿到半写的字符串。 */
    char name_buf[APP_AUDIO_NAME_LEN];
    for (int i = 0; i < count; i++) {
        cJSON *t = cJSON_CreateObject();
        cJSON_AddNumberToObject(t, "index", i);
        app_audio_track_name_copy(i, name_buf, sizeof(name_buf));
        cJSON_AddStringToObject(t, "name", name_buf);
        cJSON_AddItemToArray(arr, t);
    }
    cJSON_AddNumberToObject(root, "state", (int)app_audio_state());
    cJSON_AddNumberToObject(root, "index", index);
    name_buf[0] = '\0';
    if (count > 0 && index >= 0 && index < count) {
        app_audio_track_name_copy(index, name_buf, sizeof(name_buf));
    }
    cJSON_AddStringToObject(root, "name", name_buf);
    cJSON_AddNumberToObject(root, "position", (double)app_audio_position_ms());
    cJSON_AddNumberToObject(root, "duration", (double)app_audio_duration_ms());
    cJSON_AddNumberToObject(root, "volume", volume);
    return send_json(req, 200, root);
}

static esp_err_t h_music_get(httpd_req_t *req)
{
    return music_dump(req, q_int(req, "refresh", 0) != 0);
}

static esp_err_t h_music_ctl(httpd_req_t *req)
{
    char action[16];
    if (!q_str(req, "action", action, sizeof(action))) {
        return send_err(req, 400, "action required");
    }
    const int value = q_int(req, "value", 0);

    /* 音频解码任务平时由设备屏幕的「音乐」页启动（ui/page_music.c 里
     * 调 app_audio_init()）。上位机直接从网页下发播放动作时它还没起来，
     * 命令队列 s_cmd_q 是 NULL，所有播放类动作都会返回
     * ESP_ERR_INVALID_STATE —— 上位机表现就是「列表能看到，点播放没反应」。
     * 后面那句 ui_focus(UI_PAGE_MUSIC) 切屏是异步的（页面由 LVGL 任务
     * 重建），救不了这一次调用。app_audio_init() 是幂等的（任务已在就直接
     * 返回），这里补一次即可。 */
    if (app_audio_init() != ESP_OK) {
        return send_err(req, 500, "audio init failed");
    }
    if (app_audio_track_count() <= 0) {
        app_audio_scan(NULL);        /* 上位机没先拉过列表时曲目数还是 0 */
    }

    /* 相机与音频抢内部 DMA RAM（固件既定互斥）：设备屏幕进音乐页时也是
     * 先停相机，这里保持一致，否则解码多半因 DMA 不足起不来。
     * 上位机之后重新取景时，/api/frame.jpg 的 ensure_camera() 会自动拉回来。 */
    const bool starts_audio = (strcmp(action, "play") == 0 ||
                               strcmp(action, "toggle") == 0 ||
                               strcmp(action, "resume") == 0);
    if (starts_audio && app_camera_is_running()) {
        app_camera_stop();
    }

    esp_err_t err = ESP_OK;
    if (strcmp(action, "play") == 0) {
        err = app_audio_play_index(value);
    } else if (strcmp(action, "toggle") == 0) {
        err = app_audio_toggle();
    } else if (strcmp(action, "pause") == 0) {
        err = app_audio_pause();
    } else if (strcmp(action, "resume") == 0) {
        err = app_audio_resume();
    } else if (strcmp(action, "next") == 0) {
        err = app_audio_play_next();
    } else if (strcmp(action, "prev") == 0) {
        err = app_audio_play_prev();
    } else if (strcmp(action, "stop") == 0) {
        err = app_audio_stop();
    } else if (strcmp(action, "volume") == 0) {
        err = app_audio_set_volume(value);
    } else if (strcmp(action, "seek") == 0) {
        err = app_audio_seek_ms((uint32_t)value);
    } else {
        return send_err(req, 400, "unknown action");
    }

    if (err != ESP_OK) {
        return send_err(req, 500, esp_err_to_name(err));
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    esp_err_t sent = send_json(req, 200, root);
    ui_focus(UI_PAGE_MUSIC);        /* 播放/暂停/切歌/音量 → 屏幕切到播放器 */
    return sent;
}

/*---------------------------------------------------------------------------
 * 灯板 / 模块
 *-------------------------------------------------------------------------*/

static esp_err_t h_led_get(httpd_req_t *req)
{
    uint8_t h = 0, s = 0;
    app_led2812_get_hsv(&h, &s);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "active", app_led2812_is_active());
    cJSON_AddNumberToObject(root, "effect", (int)app_led2812_effect());
    cJSON_AddNumberToObject(root, "brightness", app_led2812_brightness());
    cJSON_AddNumberToObject(root, "h", h);
    cJSON_AddNumberToObject(root, "s", s);
    return send_json(req, 200, root);
}

static esp_err_t h_led_set(httpd_req_t *req)
{
    if (!app_led2812_is_active()) {
        return send_err(req, 409, "led module not active");
    }

    /* 这里**故意不切屏幕**：上位机拖滑块是 100ms 级的高频 POST，而模块页和取景
     * 页互斥——把屏幕拽到灯板页会连带停掉相机，上位机自己的实时画面就断了。
     * 切页交给一次性的 h_module_set（id=1）。 */

    char q[200];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) {
        return send_err(req, 400, "no parameters");
    }

    int effect = q_int(req, "effect", -1);
    int h = q_int(req, "h", -1);
    int s = q_int(req, "s", -1);
    int bright = q_int(req, "brightness", -1);

    if (effect >= 0) {
        if (effect > 2) return send_err(req, 400, "effect must be 0..2");
        app_led2812_set_effect((app_led_effect_t)effect);
    }
    if (h >= 0 || s >= 0) {
        uint8_t ch = 0, cs = 0;
        app_led2812_get_hsv(&ch, &cs);
        app_led2812_set_hsv(h >= 0 ? (uint8_t)(h > 255 ? 255 : h) : ch,
                            s >= 0 ? (uint8_t)(s > 255 ? 255 : s) : cs);
    }
    if (bright >= 0) {
        app_led2812_set_brightness((uint8_t)(bright > 100 ? 100 : bright));
    }

    return h_led_get(req);
}

static esp_err_t h_module_get(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddNumberToObject(root, "selected", (int)app_module_selected());
    cJSON *arr = cJSON_AddArrayToObject(root, "implemented");
    for (int id = 0; id < APP_MODULE_COUNT; id++) {
        if (app_module_implemented((app_module_id_t)id)) {
            cJSON_AddItemToArray(arr, cJSON_CreateNumber(id));
        }
    }
    return send_json(req, 200, root);
}

static esp_err_t h_module_set(httpd_req_t *req)
{
    int id = q_int(req, "id", -1);
    if (id < 0 || id >= APP_MODULE_COUNT) {
        return send_err(req, 400, "id out of range");
    }
    esp_err_t err = app_module_select((app_module_id_t)id);
    if (err != ESP_OK) {
        return send_err(req, err == ESP_ERR_NOT_SUPPORTED ? 400 : 500,
                        err == ESP_ERR_NOT_SUPPORTED ? "module not implemented" : esp_err_to_name(err));
    }

    esp_err_t sent = h_module_get(req);   /* 先把新状态回给上位机 */

    /* 选中模块是「一次性的显式动作」，不像摇杆/滑块那样高频，适合让屏幕跟随：
     * 上位机把模块切到灯板，屏幕上就停在灯板页，两边看到的是同一个东西。 */
    ui_page_id_t page = UI_PAGE_MODULES;
    if (id == APP_MODULE_LED2812)     page = UI_PAGE_MOD_LED;
    else if (id == APP_MODULE_TANK)   page = UI_PAGE_MOD_TANK;
    ui_focus(page);
    return sent;
}

/*---------------------------------------------------------------------------
 * 履带车（模块 id=2）：小程序「取景页模块快控卡」的摇杆
 *
 * 屏幕上摇杆松手归零在 UI 层做；网络侧小程序断线时不会"松手"，所以这里放
 * 一只 900ms 看门狗：每收到一次 vector 就续命，超时没续就自己归零——
 * 失控的车比无聊的车危险。vector 本身是两个 float 直写，与屏幕 UI 并发
 * 最多出现一次半新半旧的瞬态读，50ms 任务侧无感，不加锁。
 *-------------------------------------------------------------------------*/
#define TANK_NET_TIMEOUT_US  (900 * 1000)

static esp_timer_handle_t s_tank_watchdog = NULL;

static void tank_watchdog_cb(void *arg)
{
    (void)arg;
    app_tank_set_vector(0.0f, 0.0f);
    ESP_LOGI(TAG, "tank net watchdog: no vector for %dms, zeroed",
             (int)(TANK_NET_TIMEOUT_US / 1000));
}

static esp_err_t h_tank_set(httpd_req_t *req)
{
    if (!app_tank_is_active()) {
        return send_err(req, 409, "tank module not active");
    }

    char q[48];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) {
        return send_err(req, 400, "no parameters");
    }

    /* x / y 取整数百分比 -100..100，避免 query 上解析浮点；
     * y 与屏幕摇杆同语义：正 = 前进 */
    int x = q_int(req, "x", 0);
    int y = q_int(req, "y", 0);
    if (x < -100) x = -100;
    if (x > 100)  x = 100;
    if (y < -100) y = -100;
    if (y > 100)  y = 100;

    /* 同 h_led_set：摇杆推着走的时候不切屏幕（140ms 一次，且会抢相机）。 */


    app_tank_set_vector(x / 100.0f, y / 100.0f);

    if (s_tank_watchdog == NULL) {
        const esp_timer_create_args_t args = {
            .callback = tank_watchdog_cb,
            .name = "tank_net_wdt",
        };
        (void)esp_timer_create(&args, &s_tank_watchdog);
    }
    if (s_tank_watchdog != NULL) {
        (void)esp_timer_stop(s_tank_watchdog);
        (void)esp_timer_start_once(s_tank_watchdog, TANK_NET_TIMEOUT_US);
    }

    return send_ok(req);
}

/*---------------------------------------------------------------------------
 * 相机闲置看门狗
 *-------------------------------------------------------------------------*/

static void web_idle_task(void *arg)
{
    (void)arg;
    while (s_server != NULL) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        if (!s_cam_owned_by_web || !app_camera_is_running()) continue;

        int64_t now = esp_timer_get_time();
        if (s_last_frame_us != 0 && now - s_last_frame_us > CAM_IDLE_STOP_US) {
            /* 屏幕上正停在取景页时不能放：v1.2.0 起拍照会把屏幕切到取景页，
             * 这时即使上位机不再取帧，本地用户看到的也应该是一路活的预览，
             * 而不是停在上位机取到的最后一帧上。离开取景页后 20s 照常释放。 */
            if (ui_current_page() == UI_PAGE_CAMERA) {
                s_last_frame_us = now;
                continue;
            }
            ESP_LOGI(TAG, "no preview for 20s, releasing camera");
            app_camera_stop();
            s_cam_owned_by_web = false;
            s_last_frame_us = 0;
        }
    }
    s_idle_task = NULL;
    vTaskDelete(NULL);
}

/*---------------------------------------------------------------------------
 * 启动
 *-------------------------------------------------------------------------*/

/*
 * GET /api/mailtest — 邮件诊断（2026-11-20 加）
 *
 * 为什么要有这个接口：设备上的邮件失败只给一句 "Cannot reach server"，
 * 而真正的原因可能是 DNS、证书校验、内存不足三选一，光看屏幕分不出来，
 * 串口日志又不一定抓得到。这里把 app_mail_send_test() 的结果和错误码
 * 直接回给 HTTP，用浏览器/curl 就能看到。
 *
 * **必须另起任务**：TLS 握手要几 KB 栈，塞进 httpd 任务会把它顶爆，
 * 而且整个对话要几秒，会堵住所有其它请求。所以这里只投一个任务，
 * 轮询接口拿结果。
 *
 * 用法：
 *   curl http://<ip>/api/mailtest        → {"state":"started"},
 *   curl http://<ip>/api/mailtest        → {"state":"done","result":"...","code":N}
 */
static volatile int s_mailtest_state = 0;   /* 0=idle 1=running 2=done */
static volatile int s_mailtest_code  = 0;

static void mailtest_task(void *arg)
{
    (void)arg;
    s_mailtest_code  = (int)app_mail_send_test();
    s_mailtest_state = 2;
    vTaskDelete(NULL);
}

static esp_err_t h_mailtest(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();

    if (s_mailtest_state == 1) {
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddStringToObject(root, "state", "running");
        return send_json(req, 200, root);
    }

    if (s_mailtest_state == 2) {
        app_mail_result_t r = (app_mail_result_t)s_mailtest_code;
        cJSON_AddBoolToObject(root, "ok", r == APP_MAIL_OK);
        cJSON_AddStringToObject(root, "state", "done");
        cJSON_AddStringToObject(root, "result", app_mail_result_str(r));
        cJSON_AddNumberToObject(root, "code", (int)r);
        cJSON_AddStringToObject(root, "host", app_settings_smtp_host());
        s_mailtest_state = 0;               /* 允许再触发一次 */
        return send_json(req, 200, root);
    }

    /* idle：配置检查先做掉，省得白起任务 */
    cJSON_AddStringToObject(root, "host", app_settings_smtp_host());
    const char *missing = app_mail_missing_field();
    if (missing != NULL) {
        cJSON_AddBoolToObject(root, "ok", false);
        cJSON_AddStringToObject(root, "state", "not_configured");
        cJSON_AddStringToObject(root, "missing", missing);
        return send_json(req, 200, root);
    }

    s_mailtest_state = 1;
    if (xTaskCreate(mailtest_task, "mailtest", 8192, NULL, 4, NULL) != pdPASS) {
        s_mailtest_state = 0;
        cJSON_AddBoolToObject(root, "ok", false);
        cJSON_AddStringToObject(root, "state", "task_failed");
        return send_json(req, 500, root);
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "state", "started");
    return send_json(req, 200, root);
}

static const httpd_uri_t ROUTES[] = {
    { .uri = "/api/status",  .method = HTTP_GET,  .handler = h_status },
    { .uri = "/api/frame.jpg", .method = HTTP_GET, .handler = h_frame },
    { .uri = "/api/capture", .method = HTTP_POST, .handler = h_capture },
    { .uri = "/api/camera",  .method = HTTP_POST, .handler = h_camera_cfg },
    { .uri = "/api/photos",  .method = HTTP_GET,  .handler = h_photos },
    { .uri = "/api/photo",   .method = HTTP_GET,  .handler = h_photo },
    { .uri = "/api/music",   .method = HTTP_GET,  .handler = h_music_get },
    { .uri = "/api/music",   .method = HTTP_POST, .handler = h_music_ctl },
    { .uri = "/api/led",     .method = HTTP_GET,  .handler = h_led_get },
    { .uri = "/api/led",     .method = HTTP_POST, .handler = h_led_set },
    { .uri = "/api/module",  .method = HTTP_GET,  .handler = h_module_get },
    { .uri = "/api/module",  .method = HTTP_POST, .handler = h_module_set },
    { .uri = "/api/tank",    .method = HTTP_POST, .handler = h_tank_set },
    { .uri = "/api/mailtest", .method = HTTP_GET,  .handler = h_mailtest },
};

esp_err_t app_web_start(void)
{
    if (s_server != NULL) {
        return ESP_OK;
    }

    /* 微信小程序的请求头远大于 curl：User-Agent + Referer + 各种
     * X-WECHAT-* 加起来常到 700~1200 字节，HTTPD 默认只给 512
     * (CONFIG_HTTPD_MAX_REQ_HDR_LEN)，超了直接回 431
     * "Header fields are too long"，上位机表现成「点任何按钮都报错」。
     * 这个上限在 IDF 5.x 是**编译期 Kconfig**，不是 httpd_config_t 的
     * 运行期字段：值在 sdkconfig 的 CONFIG_HTTPD_MAX_REQ_HDR_LEN（已设
     * 2048），sdkconfig.defaults 里也有同名兜底。别在这里写赋值。 */
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = WEB_PORT;
    cfg.max_uri_handlers = sizeof(ROUTES) / sizeof(ROUTES[0]);
    cfg.lru_purge_enable = true;
    cfg.stack_size = 8192;      /* cJSON 构 200 条照片名录要深一点的栈 */
    cfg.recv_wait_timeout = 8;
    cfg.send_wait_timeout = 8;
    /* Pin httpd (prio 5) to core 0: frame.jpg encoding runs here, and on
     * core 1 it would preempt the priority-3 preview task and freeze the
     * viewfinder for the whole encode. On core 0 LVGL (prio 6) still wins. */
    cfg.core_id = 0;

    esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        s_server = NULL;
        return err;
    }

    for (size_t i = 0; i < sizeof(ROUTES) / sizeof(ROUTES[0]); i++) {
        httpd_register_uri_handler(s_server, &ROUTES[i]);
    }

    xTaskCreate(web_idle_task, "web_idle", 2560, NULL, 3, &s_idle_task);

    char ip[16];
    local_ip_str(ip, sizeof(ip));
    ESP_LOGI(TAG, "HTTP bridge on http://%s/", ip);
    return ESP_OK;
}

void app_web_stop(void)
{
    if (s_server == NULL) return;

    httpd_handle_t server = s_server;
    s_server = NULL;                /* 先让看门狗任务自己退出 */
    vTaskDelay(pdMS_TO_TICKS(60));

    if (s_cam_owned_by_web && app_camera_is_running()) {
        app_camera_stop();
        s_cam_owned_by_web = false;
    }
    httpd_stop(server);
}

bool app_web_is_running(void)
{
    return s_server != NULL;
}
