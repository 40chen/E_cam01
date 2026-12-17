/*
 * app_video.c — MJPEG AVI 录制实现
 *
 * 文件布局（标准 AVI，单视频流、无音频）：
 *
 *   RIFF 'AVI '
 *     LIST 'hdrl'
 *       'avih'   主头（帧数 / 帧率 / 尺寸在收尾时回填）
 *       LIST 'strl'
 *         'strh' 视频流头（vids / MJPG）
 *         'strf' BITMAPINFOHEADER（24bpp / MJPG）
 *     LIST 'movi'
 *       '00dc' <jpeg> [pad]   × N
 *     'idx1' 索引（每帧一条，收尾时写）
 *
 * 为什么要回填：录制帧率和实际编码速度有关（QVGA 软编码 + TF 卡写入），
 * 所以先把 10fps 的标称值写进去，停止时按真实耗时把 avih 的微秒/帧和 strh
 * 的 rate 改掉。这样即使掉帧，播放时长也和真实录制时长一致。
 */
#include "app_video.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "app_camera.h"
#include "app_storage.h"

static const char *TAG = "video";

typedef struct {
    uint32_t offset;    /* 相对 movi 数据区（'movi' 四个字节之后） */
    uint32_t size;
} avi_index_entry_t;

static FILE                *s_file = NULL;
static SemaphoreHandle_t    s_lock = NULL;
static volatile bool        s_active = false;
static volatile bool        s_stop_req = false;
static avi_index_entry_t   *s_index = NULL;
static char                 s_path[96] = { 0 };
static uint32_t             s_frames = 0;
static uint32_t             s_bytes = 0;
static TickType_t           s_start_tick = 0;

static long s_avih_data_off = 0;
static long s_strh_data_off = 0;
static long s_movi_size_off = 0;
static long s_movi_data_off = 0;

/*---------------------------------------------------------------------------
 * 小工具：所有字段都按 little-endian 手工写，避免结构体对齐带来的坑
 *-------------------------------------------------------------------------*/
static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static void put_fourcc(uint8_t *p, const char *cc)
{
    memcpy(p, cc, 4);
}

static esp_err_t write_file_u32(FILE *f, uint32_t v)
{
    uint8_t b[4];
    put_u32(b, v);
    return fwrite(b, 1, 4, f) == 4 ? ESP_OK : ESP_FAIL;
}

static bool write_blob(FILE *f, const void *buf, size_t len)
{
    return fwrite(buf, 1, len, f) == len;
}

/*---------------------------------------------------------------------------
 * 文件名
 *-------------------------------------------------------------------------*/
static bool scan_max_index_cb(const char *name, void *user)
{
    unsigned *max = (unsigned *)user;
    if (strncmp(name, "VID_", 4) != 0) {
        return true;
    }
    const char *p = name + 4;
    if (*p < '0' || *p > '9') {
        return true;
    }
    unsigned v = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (unsigned)(*p - '0');
        p++;
    }
    if (strcmp(p, ".avi") == 0 && v > *max) {
        *max = v;
    }
    return true;
}

static void build_video_path(char *out, size_t len)
{
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);

    if (tm_now.tm_year + 1900 >= 2020) {
        snprintf(out, len, APP_VIDEO_DIR "/VID_%04d%02d%02d_%02d%02d%02d.avi",
                 tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
                 tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
        return;
    }

    /* 还没对时：所有文件会落到 1970 年同一秒，退化成序号 */
    unsigned max = 0;
    app_storage_list(APP_VIDEO_DIR, ".avi", scan_max_index_cb, &max);
    snprintf(out, len, APP_VIDEO_DIR "/VID_%05u.avi", max + 1);
}

/*---------------------------------------------------------------------------
 * AVI 头
 *-------------------------------------------------------------------------*/
static esp_err_t avi_write_header(void)
{
    uint8_t b[256];

    /* RIFF */
    put_fourcc(b, "RIFF");
    put_u32(b + 4, 0);              /* 收尾回填 */
    put_fourcc(b + 8, "AVI ");
    if (!write_blob(s_file, b, 12)) {
        return ESP_FAIL;
    }

    /* LIST hdrl。数据量 = 'hdrl'(4) + avih chunk(64) + strl LIST(124) */
    put_fourcc(b, "LIST");
    put_u32(b + 4, 192);
    put_fourcc(b + 8, "hdrl");
    if (!write_blob(s_file, b, 12)) {
        return ESP_FAIL;
    }

    /* avih：56 字节 */
    memset(b, 0, 64);
    put_fourcc(b, "avih");
    put_u32(b + 4, 56);
    uint8_t *avih = b + 8;
    put_u32(avih + 0, 1000000 / APP_VIDEO_FPS);     /* dwMicroSecPerFrame */
    put_u32(avih + 4, 0);                           /* dwMaxBytesPerSec，收尾算 */
    put_u32(avih + 8, 0);                           /* dwPaddingGranularity */
    put_u32(avih + 12, 0x10);                       /* AVIF_HASINDEX */
    put_u32(avih + 16, 0);                          /* dwTotalFrames，收尾回填 */
    put_u32(avih + 20, 0);                          /* dwInitialFrames */
    put_u32(avih + 24, 1);                          /* dwStreams */
    put_u32(avih + 28, APP_VIDEO_W * APP_VIDEO_H * 3);
    put_u32(avih + 32, APP_VIDEO_W);
    put_u32(avih + 36, APP_VIDEO_H);
    if (!write_blob(s_file, b, 64)) {
        return ESP_FAIL;
    }
    s_avih_data_off = ftell(s_file) - 56;

    /* LIST strl：数据量 = 'strl'(4) + strh chunk(64) + strf chunk(48) */
    put_fourcc(b, "LIST");
    put_u32(b + 4, 116);
    put_fourcc(b + 8, "strl");
    if (!write_blob(s_file, b, 12)) {
        return ESP_FAIL;
    }

    /* strh：56 字节 */
    memset(b, 0, 64);
    put_fourcc(b, "strh");
    put_u32(b + 4, 56);
    uint8_t *strh = b + 8;
    put_fourcc(strh + 0, "vids");
    put_fourcc(strh + 4, "MJPG");
    /* +8 flags=0, +12 priority=0, +14 language=0, +16 initial=0 */
    put_u32(strh + 20, 1000);                       /* dwScale */
    put_u32(strh + 24, APP_VIDEO_FPS * 1000);       /* dwRate，收尾按实测修 */
    put_u32(strh + 28, 0);                          /* dwStart */
    put_u32(strh + 32, 0);                          /* dwLength，收尾回填 */
    put_u32(strh + 36, 64 * 1024);                  /* dwSuggestedBufferSize */
    put_u32(strh + 40, 0xffffffff);                 /* dwQuality */
    put_u32(strh + 44, 0);                          /* dwSampleSize */
    put_u16(strh + 48, 0);                          /* rcFrame.left */
    put_u16(strh + 50, 0);                          /* rcFrame.top */
    put_u16(strh + 52, APP_VIDEO_W);                /* rcFrame.right */
    put_u16(strh + 54, APP_VIDEO_H);                /* rcFrame.bottom */
    if (!write_blob(s_file, b, 64)) {
        return ESP_FAIL;
    }
    s_strh_data_off = ftell(s_file) - 56;

    /* strf：BITMAPINFOHEADER，40 字节 */
    memset(b, 0, 48);
    put_fourcc(b, "strf");
    put_u32(b + 4, 40);
    uint8_t *strf = b + 8;
    put_u32(strf + 0, 40);                          /* biSize */
    put_u32(strf + 4, APP_VIDEO_W);
    put_u32(strf + 8, APP_VIDEO_H);
    put_u16(strf + 12, 1);                          /* biPlanes */
    put_u16(strf + 14, 24);                         /* biBitCount */
    put_fourcc(strf + 16, "MJPG");
    put_u32(strf + 20, APP_VIDEO_W * APP_VIDEO_H * 3);
    if (!write_blob(s_file, b, 48)) {
        return ESP_FAIL;
    }

    /* LIST movi：size 收尾回填 */
    put_fourcc(b, "LIST");
    put_u32(b + 4, 0);
    put_fourcc(b + 8, "movi");
    if (!write_blob(s_file, b, 12)) {
        return ESP_FAIL;
    }
    s_movi_size_off = ftell(s_file) - 8;            /* LIST 的 size 字段 */
    s_movi_data_off = ftell(s_file);                /* 'movi' 之后 */
    return ESP_OK;
}

/*---------------------------------------------------------------------------
 * 收尾：回填头 + 写 idx1 + 关文件。调用时必须持有 s_lock。
 *-------------------------------------------------------------------------*/
static void avi_finalize_locked(void)
{
    if (!s_active || s_file == NULL) {
        return;
    }

    const uint32_t elapsed_ms = pdTICKS_TO_MS(xTaskGetTickCount() - s_start_tick);
    const uint32_t frames = s_frames;
    uint32_t rate = APP_VIDEO_FPS * 1000;
    uint32_t microsec = 1000000 / APP_VIDEO_FPS;
    if (frames > 0 && elapsed_ms > 0) {
        rate = (frames * 1000 + elapsed_ms / 2) / elapsed_ms;
        microsec = (elapsed_ms * 1000 + frames / 2) / frames;
        if (rate == 0) {
            rate = 1;
        }
    }

    /* avih: 微秒/帧、最大码率、总帧数 */
    fseek(s_file, s_avih_data_off + 0, SEEK_SET);
    write_file_u32(s_file, microsec);
    if (elapsed_ms > 0) {
        write_file_u32(s_file, (uint32_t)((uint64_t)s_bytes * 1000 / elapsed_ms));
    }
    fseek(s_file, s_avih_data_off + 16, SEEK_SET);
    write_file_u32(s_file, frames);

    /* strh: scale=1000, rate, length */
    fseek(s_file, s_strh_data_off + 20, SEEK_SET);
    write_file_u32(s_file, 1000);
    write_file_u32(s_file, rate);
    fseek(s_file, s_strh_data_off + 32, SEEK_SET);
    write_file_u32(s_file, frames);

    /* 当前位置回到文件尾（前面几步 fseek 过） */
    fseek(s_file, 0, SEEK_END);
    const long movi_end = ftell(s_file);
    const uint32_t movi_size = (uint32_t)(movi_end - s_movi_data_off + 4);
    fseek(s_file, s_movi_size_off, SEEK_SET);
    write_file_u32(s_file, movi_size);

    /* RIFF size = 最终文件大小 - 8；idx1 还没写，按它的长度算进去 */
    const uint32_t riff_size = (uint32_t)(movi_end + (long)(frames * 16));
    fseek(s_file, 4, SEEK_SET);
    write_file_u32(s_file, riff_size);

    /* idx1 */
    fseek(s_file, 0, SEEK_END);
    uint8_t hdr[8];
    put_fourcc(hdr, "idx1");
    put_u32(hdr + 4, frames * 16);
    write_blob(s_file, hdr, 8);
    for (uint32_t i = 0; i < frames; i++) {
        uint8_t e[16];
        put_fourcc(e, "00dc");
        put_u32(e + 4, 0x10);                       /* AVIIF_KEYFRAME */
        put_u32(e + 8, s_index[i].offset);
        put_u32(e + 12, s_index[i].size);
        write_blob(s_file, e, 16);
    }

    fclose(s_file);
    s_file = NULL;
    heap_caps_free(s_index);
    s_index = NULL;
    s_active = false;
    s_stop_req = false;
    ESP_LOGI(TAG, "video saved: %s (%u frames, %u ms, %u bytes)",
             s_path, (unsigned)frames, (unsigned)elapsed_ms, (unsigned)s_bytes);
}

/*---------------------------------------------------------------------------
 * 对外接口
 *-------------------------------------------------------------------------*/
esp_err_t app_video_start(char *out_path, size_t path_len)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (s_active) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (!app_camera_is_running() || !app_storage_ready()) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (app_storage_free_bytes() < APP_VIDEO_MIN_FREE) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }

    avi_index_entry_t *idx = heap_caps_malloc(
        APP_VIDEO_MAX_FRAMES * sizeof(avi_index_entry_t), MALLOC_CAP_SPIRAM);
    if (idx == NULL) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }

    build_video_path(s_path, sizeof(s_path));
    FILE *f = fopen(s_path, "wb+");
    if (f == NULL) {
        heap_caps_free(idx);
        xSemaphoreGive(s_lock);
        ESP_LOGE(TAG, "cannot create %s", s_path);
        return ESP_FAIL;
    }

    s_file = f;
    s_index = idx;
    s_frames = 0;
    s_bytes = 0;
    s_stop_req = false;
    s_start_tick = xTaskGetTickCount();
    esp_err_t err = avi_write_header();
    if (err != ESP_OK) {
        fclose(s_file);
        s_file = NULL;
        heap_caps_free(s_index);
        s_index = NULL;
        remove(s_path);
        xSemaphoreGive(s_lock);
        ESP_LOGE(TAG, "write AVI header failed: %s", esp_err_to_name(err));
        return err;
    }

    s_active = true;
    if (out_path != NULL && path_len > 0) {
        strlcpy(out_path, s_path, path_len);
    }
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "recording -> %s", s_path);
    return ESP_OK;
}

esp_err_t app_video_write_frame(const uint8_t *jpg, size_t jpg_len)
{
    if (jpg == NULL || jpg_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_active) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_lock == NULL || xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (!s_active || s_file == NULL) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }

    if (s_frames >= APP_VIDEO_MAX_FRAMES) {
        s_stop_req = true;                  /* 3 分钟上限，下一拍 service 收尾 */
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    if ((s_frames % 50) == 0 && app_storage_free_bytes() < 256 * 1024) {
        s_stop_req = true;
        xSemaphoreGive(s_lock);
        ESP_LOGW(TAG, "TF card almost full, stopping");
        return ESP_ERR_NO_MEM;
    }

    const long pos = ftell(s_file);
    uint8_t hdr[8];
    put_fourcc(hdr, "00dc");
    put_u32(hdr + 4, (uint32_t)jpg_len);
    bool ok = write_blob(s_file, hdr, 8) &&
              write_blob(s_file, jpg, jpg_len);
    /* RIFF chunk 必须偶数对齐 */
    if (ok && (jpg_len & 1)) {
        ok = write_blob(s_file, "\0", 1);
    }
    if (!ok) {
        s_stop_req = true;
        xSemaphoreGive(s_lock);
        ESP_LOGE(TAG, "write frame %u failed", (unsigned)s_frames);
        return ESP_FAIL;
    }

    s_index[s_frames].offset = (uint32_t)(pos - s_movi_data_off);
    s_index[s_frames].size = (uint32_t)jpg_len;
    s_frames++;
    s_bytes += jpg_len;
    if ((s_frames % 30) == 0) {
        fflush(s_file);
    }

    xSemaphoreGive(s_lock);
    return ESP_OK;
}

void app_video_request_stop(void)
{
    s_stop_req = true;
}

void app_video_service(void)
{
    if (!s_stop_req || !s_active) {
        return;
    }
    if (s_lock == NULL || xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) != pdTRUE) {
        return;
    }
    avi_finalize_locked();
    xSemaphoreGive(s_lock);
}

bool app_video_is_active(void)
{
    return s_active;
}

esp_err_t app_video_wait_stopped(uint32_t timeout_ms)
{
    if (!s_active) {
        return ESP_OK;
    }
    app_video_request_stop();
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (s_active && xTaskGetTickCount() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return s_active ? ESP_ERR_TIMEOUT : ESP_OK;
}

const char *app_video_last_path(void)
{
    return s_path;
}
