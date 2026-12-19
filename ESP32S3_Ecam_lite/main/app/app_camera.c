#include "app_camera.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "app_storage.h"
#include "app_video.h"
#include "lckfb_bsp.h"

static const char *TAG = "camera";

/*
 * 15fps。这个数字同时压着两件事：
 *
 * 1. 输入延迟。预览每帧都让整屏失效，LVGL 跟着重绘；这个任务每帧还要抢一次
 *    LVGL 锁（见 on_frame），抢不到的那一轮 esp_lvgl_port 主循环整轮跳过——
 *    连触摸采样定时器都不跑。触摸是纯轮询的（板子没接触摸中断脚），采样间隔
 *    被拉长且不规律时，快速轻点整段落在空隙里就不会被记录。
 *
 * 2. 撕裂。板子没接 TE 信号，面板自己在逐行扫描，而我们往 GRAM 里写的时候
 *    没有任何同步手段——刷新的那 15ms（153KB @ 80MHz）里面板扫到哪儿哪儿就是
 *    接缝。写多久由 SPI 速率定死了，所以只能减少写入频率。
 *
 * 从 30fps 一路降到 15fps，这两个问题各缓解一半左右。取景会顿一点，
 * 但"按键点了没反应"和"画面撕裂"都比它更影响使用。
 */
#define PREVIEW_INTERVAL_MS   66      /* 15fps */
#define VIDEO_INTERVAL_MS     83      /* 录制目标 12fps（编不过来时自动掉帧，不会积压） */
#define JPEG_QUALITY          90      /* 拍照：VGA，要好看 */
#define VIDEO_JPEG_QUALITY    60      /* 录像：QVGA，质量换帧率（原 70） */
#define HTTP_JPEG_QUALITY     75      /* HTTP 预览：QVGA，够看就行 */
/* 时间未同步时用序号命名，扫描目录取当前最大值 +1 */
#define PHOTO_INDEX_UNSYNCED  1

/* 预览尺寸 = 屏幕尺寸。传感器跑 VGA，这一路自己缩一半（见 downscale_half） */
#define PREVIEW_W             BSP_LCD_H_RES
#define PREVIEW_H             BSP_LCD_V_RES

static TaskHandle_t      s_task = NULL;
static volatile bool     s_running = false;

static app_camera_frame_cb_t s_frame_cb = NULL;
static void                 *s_frame_user = NULL;

/* 编码器锁：frame2jpg 在拍照 / HTTP 预览 / 录像三处共用，只保护编码本身。
 * 取帧走 esp_camera_fb_get()（内部是队列），归还走 cam_give()，都不需要
 * 再包一层互斥——以前那个 s_lock 把取帧和编码绑在一起，拍照/录像编码时
 * 预览任务被整段挡在外面，画面就定住了。 */
static SemaphoreHandle_t s_enc_lock = NULL;

/* 录像编码任务：预览任务只负责把 QVGA 帧拷进 s_record_buf 并通知它，
 * JPEG 编码和写卡都在这个任务里做。编码再慢、SD 写入再抖，预览任务都
 * 照常每 66ms 出一帧，不会把本机画面冻住。 */
static TaskHandle_t  s_record_task = NULL;
static uint16_t     *s_record_buf = NULL;
static volatile bool s_record_busy = false;

/*
 * 预览用的双缓冲。传感器给的是 VGA，缩到 QVGA 之后交给界面。
 * 要两块交替：lv_img_set_src() 只是换指针，真正的绘制发生在 LVGL 任务里，
 * 用一块的话下一帧会把正在画的那份覆掉，画面上就是撕裂。
 */
static uint16_t *s_preview_buf[2] = { NULL, NULL };
static int       s_preview_idx = 0;          /* 当前交给界面的那块 */

/*
 * QVGA JPEG 预览缓冲（惰性分配、常驻 PSRAM）。只给 HTTP /api/frame.jpg 用：
 * 320x240 的像素数是 VGA 的 1/4，软编码时间也降到 1/4，不会把 LVGL 触摸
 * 采样压住。和录像共用 s_enc_lock 串行化 encoder。
 */
static uint16_t *s_http_buf = NULL;

/* 用户选的特效。相机关着的时候也得记住，见 app_camera_start() 里的补写 */
static app_camera_effect_t s_effect = APP_CAM_EFFECT_NORMAL;

/* 拍照文件的「命名 + 写卡」锁：同步抓拍（HTTP/BLE）和后台异步保存可能同时在跑，
 * 串行化后第二个才会在第一个文件落盘之后再扫描目录/生成文件名，不会撞名。 */
static SemaphoreHandle_t s_save_lock = NULL;

/* 正在取帧（fb_get ~ fb_return）的抓拍数：app_camera_stop() 先等它清零再
 * deinit 摄像头，否则等待中的 fb_get 会踩到已删除的帧队列。 */
static volatile int s_cap_inflight = 0;

/* 异步拍照：抓帧后拷进两块 PSRAM 槽位之一，由常驻 saving 任务编码写卡。 */
#define CAP_SLOTS      2
#define CAP_VGA_W      (PREVIEW_W * 2)
#define CAP_VGA_H      (PREVIEW_H * 2)
#define CAP_VGA_BYTES  ((size_t)CAP_VGA_W * CAP_VGA_H * sizeof(uint16_t))

typedef struct {
    int                          slot;
    uint8_t                     *buf;
    size_t                       len;
    uint16_t                     width;
    uint16_t                     height;
    pixformat_t                  format;
    app_camera_capture_done_cb_t cb;
    void                        *user;
} cap_job_t;

static uint8_t        *s_cap_buf[CAP_SLOTS] = { NULL, NULL };
static bool            s_cap_slot_busy[CAP_SLOTS] = { false, false };
static SemaphoreHandle_t s_cap_lock = NULL;    /* 保护槽位和 inflight 计数 */
static QueueHandle_t    s_cap_q = NULL;
static TaskHandle_t     s_cap_task = NULL;     /* 常驻：软件编码 + 写卡 */

/*---------------------------------------------------------------------------
 * VGA -> QVGA：2x2 抽取
 *
 * 为什么不让传感器自己输出 QVGA：**cam_hal 会校验收到帧的长度和配置的
 * fb_size 是否相等**（driver/cam_hal.c 的 ISR 里），不相等就不把帧入队，
 * 而且那块缓冲还会被永久标记为占用。几帧之后所有缓冲全卡死，取帧一直超时，
 * 最后中断看门狗复位。所以传感器只能全程跑一种尺寸，预览这里自己缩。
 *
 * 每 2x2 取左上角那一个点。不做平均：一来省掉 RGB565 拆通道的运算，二来
 * GC0308 自己的 QVGA 模式也是抽样出来的，观感一致。
 *-------------------------------------------------------------------------*/
static void downscale_half(const uint16_t *src, int src_w,
                           uint16_t *dst, int dst_w, int dst_h)
{
    for (int y = 0; y < dst_h; y++) {
        const uint16_t *row = src + (size_t)(y * 2) * src_w;
        uint16_t *out = dst + (size_t)y * dst_w;
        for (int x = 0; x < dst_w; x++) {
            out[x] = row[x * 2];
        }
    }
}

/*---------------------------------------------------------------------------
 * 文件名
 *-------------------------------------------------------------------------*/
static bool parse_unsynced_index(const char *name, unsigned *out)
{
    /* 期望形如 IMG_00042.jpg */
    if (strncmp(name, "IMG_", 4) != 0) {
        return false;
    }
    unsigned v = 0;
    const char *p = name + 4;
    if (*p < '0' || *p > '9') {
        return false;
    }
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (unsigned)(*p - '0');
        p++;
    }
    if (strcmp(p, ".jpg") != 0) {
        return false;
    }
    *out = v;
    return true;
}

static bool scan_max_index_cb(const char *name, void *user)
{
    unsigned *max = (unsigned *)user;
    unsigned v;
    if (parse_unsynced_index(name, &v) && v > *max) {
        *max = v;
    }
    return true;
}

static void build_photo_path(char *out, size_t len)
{
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);

    if (tm_now.tm_year + 1900 >= 2020) {
        /* SNTP 已同步，按需求用 IMG_YYYYMMDD_HHMMSS.jpg。
         * 同一秒内连拍两张会撞名，这里往后借秒直到文件名不存在。 */
        for (int bump = 0; bump < 600; bump++) {
            const time_t t = now + bump;
            localtime_r(&t, &tm_now);
            snprintf(out, len, APP_PHOTO_DIR "/IMG_%04d%02d%02d_%02d%02d%02d.jpg",
                     tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
                     tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
            struct stat st;
            if (stat(out, &st) != 0) {
                return;
            }
        }
        return;
    }

    /* 还没对时：所有照片都会落到 1970 年同一秒，必须退化成序号命名，
     * 否则会互相覆盖。 */
    unsigned max = 0;
    app_storage_list(APP_PHOTO_DIR, ".jpg", scan_max_index_cb, &max);
    snprintf(out, len, APP_PHOTO_DIR "/IMG_%05u.jpg", max + PHOTO_INDEX_UNSYNCED);
}

/* 生成文件名并写卡。s_save_lock 串行化「命名 + 写卡」，避免并发抓拍撞名
 * 或在目录扫描和文件创建之间被另一张插队。write_ms 回填纯写卡耗时。 */
static esp_err_t save_jpeg_file(const uint8_t *jpg, size_t jpg_len,
                                char *out_path, size_t path_len,
                                int64_t *write_ms)
{
    if (s_save_lock == NULL ||
        xSemaphoreTake(s_save_lock, pdMS_TO_TICKS(5000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    char path[96];
    build_photo_path(path, sizeof(path));
    const int64_t t0 = esp_timer_get_time();
    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        xSemaphoreGive(s_save_lock);
        ESP_LOGE(TAG, "capture: cannot open %s", path);
        return ESP_FAIL;
    }
    const size_t written = fwrite(jpg, 1, jpg_len, f);
    fclose(f);
    const int64_t t1 = esp_timer_get_time();

    if (written != jpg_len) {
        ESP_LOGE(TAG, "capture: short write %u/%u", (unsigned)written, (unsigned)jpg_len);
        remove(path);
        xSemaphoreGive(s_save_lock);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "saved %s (%u bytes)", path, (unsigned)jpg_len);
    if (write_ms != NULL) {
        *write_ms = (t1 - t0) / 1000;
    }
    if (out_path != NULL && path_len > 0) {
        strlcpy(out_path, path, path_len);
    }
    xSemaphoreGive(s_save_lock);
    return ESP_OK;
}

/*---------------------------------------------------------------------------
 * 拍照 inflight 计数 / 异步槽位
 *
 * cap_begin() 在 s_cap_lock 内检查 s_running 并给 inflight 加一，和
 * app_camera_stop() 在锁内置 s_running=false 互斥：stop 等到 inflight 归零
 * 时，不可能再有新的 fb_get 刚进来，避免 deinit 删掉队列后还在等帧。
 *-------------------------------------------------------------------------*/
static bool cap_begin(void)
{
    bool ok = false;
    if (s_cap_lock == NULL) {
        return false;
    }
    xSemaphoreTake(s_cap_lock, portMAX_DELAY);
    if (s_running) {
        s_cap_inflight++;
        ok = true;
    }
    xSemaphoreGive(s_cap_lock);
    return ok;
}

static void cap_end(void)
{
    if (s_cap_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_cap_lock, portMAX_DELAY);
    if (s_cap_inflight > 0) {
        s_cap_inflight--;
    }
    xSemaphoreGive(s_cap_lock);
}

static int cap_inflight_count(void)
{
    int v;
    if (s_cap_lock != NULL) {
        xSemaphoreTake(s_cap_lock, portMAX_DELAY);
    }
    v = s_cap_inflight;
    if (s_cap_lock != NULL) {
        xSemaphoreGive(s_cap_lock);
    }
    return v;
}

static void cap_slot_release(int slot)
{
    if (slot < 0 || slot >= CAP_SLOTS || s_cap_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_cap_lock, portMAX_DELAY);
    s_cap_slot_busy[slot] = false;
    xSemaphoreGive(s_cap_lock);
}

/* 异步拍照的常驻保存任务：VGA JPEG 软编码 + 写卡 */
static void capture_saver_task(void *arg)
{
    (void)arg;
    cap_job_t job;
    for (;;) {
        if (xQueueReceive(s_cap_q, &job, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        camera_fb_t fb;
        memset(&fb, 0, sizeof(fb));
        fb.buf = job.buf;
        fb.len = job.len;
        fb.width = job.width;
        fb.height = job.height;
        fb.format = job.format;

        const int64_t t0 = esp_timer_get_time();
        uint8_t *jpg = NULL;
        size_t jpg_len = 0;
        bool encoded = false;
        if (s_enc_lock != NULL &&
            xSemaphoreTake(s_enc_lock, pdMS_TO_TICKS(3000)) == pdTRUE) {
            encoded = frame2jpg(&fb, JPEG_QUALITY, &jpg, &jpg_len) && jpg != NULL;
            if (!encoded) {
                jpg = NULL;
                ESP_LOGE(TAG, "async capture: jpeg encode failed");
            }
            xSemaphoreGive(s_enc_lock);
        } else {
            ESP_LOGW(TAG, "async capture: encode lock timeout");
        }
        const int64_t t1 = esp_timer_get_time();

        char path[96] = { 0 };
        esp_err_t err = ESP_FAIL;
        int64_t write_ms = 0;
        if (encoded) {
            err = save_jpeg_file(jpg, jpg_len, path, sizeof(path), &write_ms);
        }
        free(jpg);
        if (encoded) {
            ESP_LOGI(TAG, "capture timing: encode=%lld ms write=%lld ms%s",
                     (long long)((t1 - t0) / 1000), (long long)write_ms,
                     err == ESP_OK ? "" : " (write failed)");
        }
        cap_slot_release(job.slot);
        if (job.cb != NULL) {
            job.cb(err, err == ESP_OK ? path : NULL, job.user);
        }
    }
}

esp_err_t app_camera_capture_async(app_camera_capture_done_cb_t cb, void *user)
{
    if (cb == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_running || !app_storage_ready() ||
        s_enc_lock == NULL || s_cap_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    /* 建队列 / 常驻保存任务（只建一次） */
    if (s_cap_q == NULL) {
        s_cap_q = xQueueCreate(CAP_SLOTS, sizeof(cap_job_t));
        if (s_cap_q == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_cap_task == NULL) {
        /* 放 core 1、优先级 2（低于预览任务 3）：core 1 大部分时间是 IDLE1，
         * 编码写卡用空闲时间跑，既不挤 core 0 的 LVGL/httpd，也不抢预览。 */
        if (xTaskCreatePinnedToCoreWithCaps(capture_saver_task, "cam_save", 6144,
                                            NULL, 2, &s_cap_task, 1,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            s_cap_task = NULL;
            return ESP_ERR_NO_MEM;
        }
    }

    /* 领一个空闲槽位；两个都在存就提示稍等 */
    int slot = -1;
    xSemaphoreTake(s_cap_lock, portMAX_DELAY);
    for (int i = 0; i < CAP_SLOTS; i++) {
        if (!s_cap_slot_busy[i]) {
            slot = i;
            break;
        }
    }
    if (slot >= 0) {
        s_cap_slot_busy[slot] = true;
    }
    xSemaphoreGive(s_cap_lock);
    if (slot < 0) {
        return ESP_ERR_INVALID_STATE;
    }

    if (s_cap_buf[slot] == NULL) {
        s_cap_buf[slot] = heap_caps_malloc(CAP_VGA_BYTES, MALLOC_CAP_SPIRAM);
        if (s_cap_buf[slot] == NULL) {
            cap_slot_release(slot);
            return ESP_ERR_NO_MEM;
        }
    }

    if (!cap_begin()) {
        cap_slot_release(slot);
        return ESP_ERR_INVALID_STATE;
    }
    camera_fb_t *fb = esp_camera_fb_get();
    if (fb == NULL) {
        cap_end();
        cap_slot_release(slot);
        ESP_LOGE(TAG, "async capture: no frame");
        return ESP_FAIL;
    }
    if (fb->format != PIXFORMAT_RGB565 || fb->len != CAP_VGA_BYTES) {
        ESP_LOGW(TAG, "async capture: unexpected frame %ux%u len %u fmt %d",
                 (unsigned)fb->width, (unsigned)fb->height,
                 (unsigned)fb->len, (int)fb->format);
        esp_camera_fb_return(fb);
        cap_end();
        cap_slot_release(slot);
        return ESP_FAIL;
    }
    memcpy(s_cap_buf[slot], fb->buf, fb->len);
    const cap_job_t job = {
        .slot = slot,
        .buf = s_cap_buf[slot],
        .len = fb->len,
        .width = fb->width,
        .height = fb->height,
        .format = fb->format,
        .cb = cb,
        .user = user,
    };
    esp_camera_fb_return(fb);
    cap_end();

    if (xQueueSend(s_cap_q, &job, 0) != pdTRUE) {
        cap_slot_release(slot);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/*---------------------------------------------------------------------------
 * 录像编码任务（独立于预览任务）
 *-------------------------------------------------------------------------*/
static void record_task(void *arg)
{
    (void)arg;
    while (s_running) {
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200)) == 0) {
            continue;
        }
        if (!app_video_is_active() || s_record_buf == NULL) {
            s_record_busy = false;
            continue;
        }

        camera_fb_t small;
        memset(&small, 0, sizeof(small));
        small.buf = (uint8_t *)s_record_buf;
        small.len = (size_t)PREVIEW_W * PREVIEW_H * 2;
        small.width = PREVIEW_W;
        small.height = PREVIEW_H;
        small.format = PIXFORMAT_RGB565;

        uint8_t *jpg = NULL;
        size_t jpg_len = 0;
        if (s_enc_lock != NULL && xSemaphoreTake(s_enc_lock, pdMS_TO_TICKS(500)) == pdTRUE) {
            if (!frame2jpg(&small, VIDEO_JPEG_QUALITY, &jpg, &jpg_len) || jpg == NULL) {
                ESP_LOGW(TAG, "video frame encode failed");
                jpg = NULL;
            }
            xSemaphoreGive(s_enc_lock);
        }
        if (jpg != NULL) {
            app_video_write_frame(jpg, jpg_len);
            free(jpg);
        }
        s_record_busy = false;
    }
    s_record_busy = false;
    s_record_task = NULL;
    /* 本任务栈在 PSRAM（xTaskCreatePinnedToCoreWithCaps 分配），必须用配套的
     * 删除接口，否则 4KB 栈 + TCB 每次进出取景页都会泄漏。 */
    vTaskDeleteWithCaps(NULL);
}

/*---------------------------------------------------------------------------
 * 取帧任务
 *-------------------------------------------------------------------------*/
static void preview_task(void *arg)
{
    TickType_t next = xTaskGetTickCount();

    while (s_running) {
        /* 每轮都试收尾：service 内部自己判 stop_req/active，且关文件和编码
         * 用同一把 s_lock，不会并发写坏。旧版只在 !s_record_busy 时调，
         * 编码一慢（frame2jpg 软编码）就把停止请求压在后面，表现是
         * "按了停止却要等好几秒"。 */
        app_video_service();
        if (!s_running) {
            break;
        }

        /*
         * 回调读到局部变量再用：退出取景页时另一边会把它清掉。
         */
        app_camera_frame_cb_t cb = s_frame_cb;
        void *user = s_frame_user;
        const bool recording = app_video_is_active();
        if (cb == NULL && !recording) {
            vTaskDelay(pdMS_TO_TICKS(50));
            next = xTaskGetTickCount();
            continue;
        }

        camera_fb_t *fb = esp_camera_fb_get();

        uint16_t *frame = NULL;
        if (fb != NULL) {
            if (fb->width != PREVIEW_W * 2 || fb->height != PREVIEW_H * 2) {
                ESP_LOGE(TAG, "unexpected frame %ux%u, preview needs %ux%u (frame skipped)",
                         (unsigned)fb->width, (unsigned)fb->height,
                         PREVIEW_W * 2, PREVIEW_H * 2);
            } else {
                /* 写另一块，界面上正在画的那块不能踩 */
                uint16_t *back = s_preview_buf[s_preview_idx ^ 1];
                downscale_half((const uint16_t *)fb->buf, fb->width,
                               back, PREVIEW_W, PREVIEW_H);
                s_preview_idx ^= 1;
                frame = back;
                if (cb != NULL) {
                    cb((const uint8_t *)frame, PREVIEW_W, PREVIEW_H, user);
                }
            }
            esp_camera_fb_return(fb);
        }

        /* 录像：把这一帧交给独立任务去编码 / 写卡，预览立刻继续下一轮。
         * 编码任务还没空出来就跳过这一帧（丢帧比冻屏好）。 */
        /* 收到停止请求后不再送新帧：让编码任务手里那帧编完就退出，
         * s_record_busy 尽快清零。否则停止期间还在不停喂帧，收尾被拖住。 */
        if (frame != NULL && app_video_is_active() && !app_video_stop_requested() &&
            !s_record_busy && s_record_buf != NULL && s_record_task != NULL) {
            memcpy(s_record_buf, frame, (size_t)PREVIEW_W * PREVIEW_H * 2);
            s_record_busy = true;
            xTaskNotifyGive(s_record_task);
        }

        /* 按固定节拍排下一帧：以本轮开始时间 + 间隔为准，不把处理耗时
         * 再加到间隔上（以前是 work + delay，实际帧率被拖低） */
        const TickType_t interval = pdMS_TO_TICKS(
            app_video_is_active() ? VIDEO_INTERVAL_MS : PREVIEW_INTERVAL_MS);
        next += interval;
        const TickType_t now = xTaskGetTickCount();
        if ((int32_t)(next - now) > 0) {
            vTaskDelay(next - now);
        } else {
            /*
             * 处理耗时超过帧间隔时不能一路裸跑：录制期间编码任务也在 core 1，
             * next 一直落后于 now，旧代码不 delay，两个高优先级任务把 IDLE1
             * 完全饿死，真机日志每 5s 一次 task_wdt（IDLE1 / cam_preview）。
             * 落后时强制让出 1 tick，IDLE1 能喂狗，帧率最多掉一档。
             */
            next = now;
            vTaskDelay(1);
        }
    }

    /* 退出前兜底收尾：先让录像任务把手里那一帧编完 */
    app_video_request_stop();
    for (int i = 0; i < 100; i++) {
        if (!s_record_busy) {
            app_video_service();
        }
        if (!app_video_is_active() && !s_record_busy) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    if (s_task == xTaskGetCurrentTaskHandle()) {
        s_task = NULL;
    }
    vTaskDelete(NULL);
}

/*---------------------------------------------------------------------------
 * 特效
 *-------------------------------------------------------------------------*/
static esp_err_t apply_effect(void)
{
    sensor_t *s = esp_camera_sensor_get();
    if (s == NULL) {
        return ESP_ERR_INVALID_STATE;   /* 相机没初始化 */
    }
    if (s->set_special_effect == NULL) {
        /* esp32-camera 的传感器结构体里这一项是函数指针，没实现的就是 NULL。
         * 换成别的传感器型号时可能整个没有，那时要退到软件变换 */
        return ESP_ERR_NOT_SUPPORTED;
    }
    return s->set_special_effect(s, (int)s_effect) == 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t app_camera_set_effect(app_camera_effect_t effect)
{
    if (effect != APP_CAM_EFFECT_NORMAL &&
        effect != APP_CAM_EFFECT_NEGATIVE &&
        effect != APP_CAM_EFFECT_GRAYSCALE) {
        return ESP_ERR_INVALID_ARG;
    }
    s_effect = effect;
    if (!s_running) {
        return ESP_OK;                  /* 记下来，start 时补写 */
    }
    esp_err_t err = apply_effect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "set effect %d failed: %s", (int)effect, esp_err_to_name(err));
    }
    return err;
}

app_camera_effect_t app_camera_get_effect(void)
{
    return s_effect;
}

/*---------------------------------------------------------------------------
 * 对外接口
 *-------------------------------------------------------------------------*/
esp_err_t app_camera_start(void)
{
    if (s_running) {
        return ESP_OK;
    }
    /*
     * 上一轮的取帧任务还没退出（app_camera_stop 等超时了）时不能再建一个：
     * 两个任务会同时取帧，而且新句柄写进 s_task 之后旧任务就没人管了——
     * 它退出时还会把新句柄清掉，让下一次 stop 以为没人在跑。
     * 宁可让界面显示"相机不可用"，也不要这种状态。
     */
    if (s_task != NULL) {
        ESP_LOGE(TAG, "previous preview task still running, refusing to start");
        return ESP_ERR_INVALID_STATE;
    }
    if (s_enc_lock == NULL) {
        s_enc_lock = xSemaphoreCreateMutex();
        if (s_enc_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_save_lock == NULL) {
        s_save_lock = xSemaphoreCreateMutex();
        if (s_save_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_cap_lock == NULL) {
        s_cap_lock = xSemaphoreCreateMutex();
        if (s_cap_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    /* 预览缩放用的双缓冲。放 PSRAM：一块 153KB，内部 RAM 放不下 */
    if (s_preview_buf[0] == NULL) {
        const size_t sz = (size_t)PREVIEW_W * PREVIEW_H * sizeof(uint16_t);
        for (int i = 0; i < 2; i++) {
            s_preview_buf[i] = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM);
            if (s_preview_buf[i] == NULL) {
                ESP_LOGE(TAG, "no PSRAM for preview buffer %d", i);
                for (int j = 0; j < 2; j++) {
                    free(s_preview_buf[j]);
                    s_preview_buf[j] = NULL;
                }
                return ESP_ERR_NO_MEM;
            }
        }
    }
    if (s_record_buf == NULL) {
        s_record_buf = heap_caps_malloc((size_t)PREVIEW_W * PREVIEW_H * sizeof(uint16_t),
                                        MALLOC_CAP_SPIRAM);
        if (s_record_buf == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    s_preview_idx = 0;
    s_record_busy = false;

    ESP_LOGI(TAG, "internal heap before camera init: free=%u largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    esp_err_t err = bsp_camera_init();
    if (err != ESP_OK) {
        return err;
    }

    /*
     * bsp_camera_init() 每次都会把传感器整套寄存器重写一遍，特效寄存器
     * （0x23）跟着回到 Normal。所以**每次起预览都要把用户选的那一档补回去**，
     * 否则"退出取景页再进来，滤镜就没了"。
     *
     * 只在非 Normal 时才写：Normal 是传感器的上电默认值，刚 init 完已经是它。
     */
    if (s_effect != APP_CAM_EFFECT_NORMAL) {
        esp_err_t eerr = apply_effect();
        if (eerr != ESP_OK) {
            ESP_LOGW(TAG, "effect %d lost after re-init: %s",
                     (int)s_effect, esp_err_to_name(eerr));
        }
    }

    s_running = true;
    /*
     * 优先级 3，**必须低于 LVGL 任务的 4**。
     *
     * 以前是 5（比 UI 高）。那时取帧只是把指针交给 lv_img，几乎不占 CPU，
     * 高优先级无所谓。现在每帧要做 VGA->QVGA 的缩放，那是十几毫秒的纯 CPU
     * 循环，比 UI 高的话每帧都会把 LVGL 抢占一次——而触摸采样就跑在 LVGL
     * 任务里（板子没接触摸中断脚），被抢占期间整段采样丢失，表现就是
     * 取景页"按了没反应"。
     *
     * 降到 3 之后预览变成尽力而为：UI 忙时掉帧，但按键跟手。预览掉几帧
     * 用户几乎看不出来，按键不灵是一眼就能看出来的。
     */
    /* 录像任务：优先级 4，比预览（3）高一点，保证编码不被预览拖死；
     * 仍低于 LVGL（6），触摸和按钮响应不受影响。
     *
     * 栈放 PSRAM：相机 init 在内部分配完 DMA 缓冲后，内部 RAM 只剩够建一个
     * 4KB 任务（旧版只建 preview 一路时能成功）。再加一路 record 任务直接
     * xTaskCreate 会 ESP_ERR_NO_MEM，取景页黑屏——这是 2026-12-18 实测踩到
     * 的。用 xTaskCreatePinnedToCoreWithCaps 把 4KB 栈放到 PSRAM，TCB 仍由
     * IDF 从内部 RAM 拿（约 100B），内部分配就回到旧版的水平。
     * 注意这类任务栈不能做 flash 写/擦（NVS 等会短暂关 cache），取景页期间
     * 没有 flash 写入，安全。 */
    ESP_LOGI(TAG, "internal heap free=%u largest=%u before task create",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    if (xTaskCreatePinnedToCoreWithCaps(record_task, "cam_record", 4096, NULL, 4,
                                        &s_record_task, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_running = false;
        bsp_camera_deinit();
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCore(preview_task, "cam_preview", 4096, NULL, 3, &s_task, 1) != pdPASS) {
        s_running = false;
        s_record_task = NULL;   /* record_task 会在 200ms 内看到 s_running=false 退出 */
        bsp_camera_deinit();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t app_camera_stop(void)
{
    if (!s_running) {
        return ESP_OK;
    }
    /* 先让录制任务把 AVI 写完再停相机；wait 在 UI 任务里，finalize 在取帧任务里 */
    app_video_request_stop();
    app_video_wait_stopped(3000);

    /* 和 cap_begin() 用同一把锁：置 false 之后不会再有新的 fb_get 进来 */
    if (s_cap_lock != NULL) {
        xSemaphoreTake(s_cap_lock, portMAX_DELAY);
    }
    s_running = false;
    s_frame_cb = NULL;
    if (s_cap_lock != NULL) {
        xSemaphoreGive(s_cap_lock);
    }

    /* 等取帧任务和录像任务自己退出，避免它们还在用摄像头时被 deinit */
    for (int i = 0; i < 50 && s_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    for (int i = 0; i < 20 && s_record_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    s_record_busy = false;

    /* 拍照任务可能正卡在 esp_camera_fb_get() 里（最长 4s 超时），等它
     * 归还/退出再 deinit 摄像头，避免踩到已删除的帧队列。异步保存任务只用
     * 拷贝出来的缓冲，不碰摄像头，不用等。 */
    for (int i = 0; i < 250 && cap_inflight_count() > 0; i++) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    bsp_camera_deinit();

    /*
     * 预览缓冲**不释放**，一次分配一直留着（共 300KB PSRAM）。
     *
     * 曾经在这里 free 过，结果是进出取景页几次之后整机复位：上面的等待只有
     * 1 秒，而取帧任务可能正卡在 esp_camera_fb_get() 里（那个内部超时是
     * 4 秒），等不到它就把它脚下的 153KB 缓冲释放了。任务接着往已释放的堆块
     * 上写缩放结果，堆被踩烂，下一次 xTaskCreate 拿到的任务入口指针成了垃圾，
     * 一跑就是 InstrFetchProhibited（PC=0）。
     *
     * 300KB 换掉这一整类堆损坏，划算。
     *
     * 另外：等超时之后摄像头仍会被 deinit，这本身是安全的——
     * esp_camera_fb_get() 开头就是 if (s_state == NULL) return NULL;
     */
    ESP_LOGI(TAG, "camera stopped");
    return ESP_OK;
}

bool app_camera_is_running(void)
{
    return s_running;
}

void app_camera_set_frame_cb(app_camera_frame_cb_t cb, void *user)
{
    s_frame_user = user;
    s_frame_cb = cb;
}

esp_err_t app_camera_capture(char *out_path, size_t path_len)
{
    if (!s_running) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!app_storage_ready()) {
        ESP_LOGW(TAG, "capture refused: no storage");
        return ESP_ERR_INVALID_STATE;
    }
    if (s_enc_lock == NULL || s_save_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const int64_t t0 = esp_timer_get_time();
    if (!cap_begin()) {
        return ESP_ERR_INVALID_STATE;
    }
    camera_fb_t *fb = esp_camera_fb_get();
    if (fb == NULL) {
        cap_end();
        ESP_LOGE(TAG, "capture: no frame");
        return ESP_FAIL;
    }
    const int64_t t1 = esp_timer_get_time();

    uint8_t *jpg = NULL;
    size_t jpg_len = 0;
    /* GC0308 不输出 JPEG，这里用 esp32-camera 内置的软件编码器
     * （frame2jpg -> esp_jpeg），把 RGB565 帧转成 JPEG。 */
    if (xSemaphoreTake(s_enc_lock, pdMS_TO_TICKS(3000)) == pdTRUE) {
        if (!frame2jpg(fb, JPEG_QUALITY, &jpg, &jpg_len) || jpg == NULL) {
            ESP_LOGE(TAG, "capture: jpeg encode failed");
            jpg = NULL;
        }
        xSemaphoreGive(s_enc_lock);
    } else {
        ESP_LOGW(TAG, "capture: encode lock timeout");
    }
    esp_camera_fb_return(fb);
    cap_end();
    if (jpg == NULL) {
        return ESP_FAIL;
    }
    const int64_t t2 = esp_timer_get_time();

    int64_t write_ms = 0;
    const esp_err_t err = save_jpeg_file(jpg, jpg_len, out_path, path_len, &write_ms);
    const int64_t t3 = esp_timer_get_time();
    free(jpg);

    ESP_LOGI(TAG, "capture timing: fb_get=%lld ms encode=%lld ms write=%lld ms (total %lld ms)",
             (long long)((t1 - t0) / 1000), (long long)((t2 - t1) / 1000),
             (long long)write_ms, (long long)((t3 - t0) / 1000));
    return err;
}

/* 与拍照同一条取帧路径，只是不落盘，并且先缩到 QVGA 再编码（HTTP 预览用）。 */
esp_err_t app_camera_preview_jpeg(uint8_t **out_jpg, size_t *out_len)
{
    if (out_jpg == NULL || out_len == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_jpg = NULL;
    *out_len = 0;

    if (!s_running || s_enc_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (!cap_begin()) {
        return ESP_ERR_INVALID_STATE;
    }
    camera_fb_t *fb = esp_camera_fb_get();
    if (fb == NULL) {
        cap_end();
        ESP_LOGW(TAG, "http frame: no frame");
        return ESP_FAIL;
    }

    camera_fb_t small;
    camera_fb_t *src = fb;
    if (fb->width == PREVIEW_W * 2 && fb->height == PREVIEW_H * 2) {
        if (s_http_buf == NULL) {
            s_http_buf = heap_caps_malloc((size_t)PREVIEW_W * PREVIEW_H * 2,
                                          MALLOC_CAP_SPIRAM);
        }
        if (s_http_buf != NULL) {
            downscale_half((const uint16_t *)fb->buf, (int)fb->width,
                           s_http_buf, PREVIEW_W, PREVIEW_H);
            memset(&small, 0, sizeof(small));
            small.buf = (uint8_t *)s_http_buf;
            small.len = (size_t)PREVIEW_W * PREVIEW_H * 2;
            small.width = PREVIEW_W;
            small.height = PREVIEW_H;
            small.format = PIXFORMAT_RGB565;
            src = &small;
        }
    }

    esp_err_t ret = ESP_FAIL;
    uint8_t *jpg = NULL;
    size_t jpg_len = 0;
    if (xSemaphoreTake(s_enc_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        if (frame2jpg(src, HTTP_JPEG_QUALITY, &jpg, &jpg_len) && jpg != NULL) {
            *out_jpg = jpg;
            *out_len = jpg_len;
            ret = ESP_OK;
        } else {
            ESP_LOGW(TAG, "http frame: jpeg encode failed");
        }
        xSemaphoreGive(s_enc_lock);
    }
    esp_camera_fb_return(fb);
    cap_end();
    return ret;
}
