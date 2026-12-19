/*
 * app_video.c — MJPEG + PCM AVI 录制实现
 *
 * 文件布局（标准 AVI，两个流：视频 MJPG + 音频 PCM）：
 *
 *   RIFF 'AVI '
 *     LIST 'hdrl'
 *       'avih'   主头（帧数 / 帧率 / 尺寸在收尾时回填）
 *       LIST 'strl'  'strh' vids/MJPG + 'strf' BITMAPINFOHEADER
 *       LIST 'strl'  'strh' auds/PCM  + 'strf' WAVEFORMATEX
 *     LIST 'movi'
 *       '00dc' <jpeg> [pad]   × N
 *       '01wb' <pcm>  [pad]   × M
 *     'idx1' 索引（两流混排，收尾时写）
 *
 * 视频目标 QVGA 12fps，音频 16kHz/16bit/单声道。停止时按真实耗时回填
 * 视频帧率、帧数和两个流的长度，掉帧也不会让播放时长失真。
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
#include "app_mic.h"
#include "app_sound.h"
#include "app_storage.h"

static const char *TAG = "video";

#define APP_VIDEO_MAX_INDEX  3600        /* 视频帧 + 音频块合计 */
#define APP_AUDIO_RATE       16000
#define INDEX_ENTRY_SIZE     16

typedef struct {
    uint32_t offset;
    uint32_t size;
    uint32_t flags;
    char     cc[4];
} avi_index_entry_t;

static FILE                *s_file = NULL;
static SemaphoreHandle_t    s_lock = NULL;
static volatile bool        s_active = false;
static volatile bool        s_stop_req = false;
static avi_index_entry_t   *s_index = NULL;
static char                 s_path[96] = { 0 };
static uint32_t             s_frames = 0;
static uint32_t             s_index_count = 0;
static uint32_t             s_audio_bytes = 0;
static uint32_t             s_bytes = 0;
static TickType_t           s_start_tick = 0;

static long s_avih_data_off = 0;
static long s_strh_data_off = 0;
static long s_aud_strh_data_off = 0;
static long s_movi_size_off = 0;
static long s_movi_data_off = 0;

/*---------------------------------------------------------------------------
 * 小工具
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

    put_fourcc(b, "RIFF");
    put_u32(b + 4, 0);
    put_fourcc(b + 8, "AVI ");
    if (!write_blob(s_file, b, 12)) {
        return ESP_FAIL;
    }

    /* hdrl = 'hdrl'(4) + avih chunk(64) + video strl LIST(124) + audio strl LIST(102) */
    put_fourcc(b, "LIST");
    put_u32(b + 4, 294);
    put_fourcc(b + 8, "hdrl");
    if (!write_blob(s_file, b, 12)) {
        return ESP_FAIL;
    }

    memset(b, 0, 64);
    put_fourcc(b, "avih");
    put_u32(b + 4, 56);
    uint8_t *avih = b + 8;
    put_u32(avih + 0, 1000000 / APP_VIDEO_FPS);
    put_u32(avih + 4, 0);
    put_u32(avih + 8, 0);
    put_u32(avih + 12, 0x10);
    put_u32(avih + 16, 0);
    put_u32(avih + 20, 0);
    put_u32(avih + 24, 2);                          /* 两个流 */
    put_u32(avih + 28, APP_VIDEO_W * APP_VIDEO_H * 3);
    put_u32(avih + 32, APP_VIDEO_W);
    put_u32(avih + 36, APP_VIDEO_H);
    if (!write_blob(s_file, b, 64)) {
        return ESP_FAIL;
    }
    s_avih_data_off = ftell(s_file) - 56;

    /* ---- 视频流 ---- */
    put_fourcc(b, "LIST");
    put_u32(b + 4, 116);
    put_fourcc(b + 8, "strl");
    if (!write_blob(s_file, b, 12)) {
        return ESP_FAIL;
    }

    memset(b, 0, 64);
    put_fourcc(b, "strh");
    put_u32(b + 4, 56);
    uint8_t *strh = b + 8;
    put_fourcc(strh + 0, "vids");
    put_fourcc(strh + 4, "MJPG");
    put_u32(strh + 20, 1000);
    put_u32(strh + 24, APP_VIDEO_FPS * 1000);
    put_u32(strh + 32, 0);
    put_u32(strh + 36, 64 * 1024);
    put_u32(strh + 40, 0xffffffff);
    put_u16(strh + 52, APP_VIDEO_W);
    put_u16(strh + 54, APP_VIDEO_H);
    if (!write_blob(s_file, b, 64)) {
        return ESP_FAIL;
    }
    s_strh_data_off = ftell(s_file) - 56;

    memset(b, 0, 48);
    put_fourcc(b, "strf");
    put_u32(b + 4, 40);
    uint8_t *strf = b + 8;
    put_u32(strf + 0, 40);
    put_u32(strf + 4, APP_VIDEO_W);
    put_u32(strf + 8, APP_VIDEO_H);
    put_u16(strf + 12, 1);
    put_u16(strf + 14, 24);
    put_fourcc(strf + 16, "MJPG");
    put_u32(strf + 20, APP_VIDEO_W * APP_VIDEO_H * 3);
    if (!write_blob(s_file, b, 48)) {
        return ESP_FAIL;
    }

    /* ---- 音频流：PCM 16kHz mono ---- */
    put_fourcc(b, "LIST");
    put_u32(b + 4, 94);                             /* 'strl'(4)+strh(64)+strf(26) */
    put_fourcc(b + 8, "strl");
    if (!write_blob(s_file, b, 12)) {
        return ESP_FAIL;
    }

    memset(b, 0, 64);
    put_fourcc(b, "strh");
    put_u32(b + 4, 56);
    uint8_t *astrh = b + 8;
    put_fourcc(astrh + 0, "auds");
    put_u32(astrh + 20, 1);                         /* dwScale */
    put_u32(astrh + 24, APP_AUDIO_RATE);            /* dwRate */
    put_u32(astrh + 32, 0);                         /* dwLength，收尾回填样本数 */
    put_u32(astrh + 36, 640);                       /* dwSuggestedBufferSize */
    put_u32(astrh + 40, 0);                         /* dwQuality */
    put_u32(astrh + 44, 2);                         /* dwSampleSize */
    if (!write_blob(s_file, b, 64)) {
        return ESP_FAIL;
    }
    s_aud_strh_data_off = ftell(s_file) - 56;

    memset(b, 0, 26);
    put_fourcc(b, "strf");
    put_u32(b + 4, 18);
    uint8_t *wfx = b + 8;
    put_u16(wfx + 0, 1);                            /* WAVE_FORMAT_PCM */
    put_u16(wfx + 2, 1);                            /* channels */
    put_u32(wfx + 4, APP_AUDIO_RATE);
    put_u32(wfx + 8, APP_AUDIO_RATE * 2);
    put_u16(wfx + 12, 2);                           /* block align */
    put_u16(wfx + 14, 16);                          /* bits per sample */
    if (!write_blob(s_file, b, 26)) {
        return ESP_FAIL;
    }

    /* ---- movi ---- */
    put_fourcc(b, "LIST");
    put_u32(b + 4, 0);
    put_fourcc(b + 8, "movi");
    if (!write_blob(s_file, b, 12)) {
        return ESP_FAIL;
    }
    s_movi_size_off = ftell(s_file) - 8;
    s_movi_data_off = ftell(s_file);
    return ESP_OK;
}

/*---------------------------------------------------------------------------
 * 收尾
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
        if (rate == 0) rate = 1;
    }

    fseek(s_file, s_avih_data_off + 0, SEEK_SET);
    write_file_u32(s_file, microsec);
    if (elapsed_ms > 0) {
        write_file_u32(s_file, (uint32_t)((uint64_t)s_bytes * 1000 / elapsed_ms));
    }
    fseek(s_file, s_avih_data_off + 16, SEEK_SET);
    write_file_u32(s_file, frames);

    fseek(s_file, s_strh_data_off + 20, SEEK_SET);
    write_file_u32(s_file, 1000);
    write_file_u32(s_file, rate);
    fseek(s_file, s_strh_data_off + 32, SEEK_SET);
    write_file_u32(s_file, frames);

    fseek(s_file, s_aud_strh_data_off + 32, SEEK_SET);
    write_file_u32(s_file, s_audio_bytes / 2);

    fseek(s_file, 0, SEEK_END);
    const long movi_end = ftell(s_file);
    fseek(s_file, s_movi_size_off, SEEK_SET);
    write_file_u32(s_file, (uint32_t)(movi_end - s_movi_data_off + 4));

    const uint32_t riff_size = (uint32_t)(movi_end + (long)(s_index_count * INDEX_ENTRY_SIZE));
    fseek(s_file, 4, SEEK_SET);
    write_file_u32(s_file, riff_size);

    fseek(s_file, 0, SEEK_END);
    uint8_t hdr[8];
    put_fourcc(hdr, "idx1");
    put_u32(hdr + 4, s_index_count * INDEX_ENTRY_SIZE);
    write_blob(s_file, hdr, 8);
    for (uint32_t i = 0; i < s_index_count; i++) {
        uint8_t e[16];
        memcpy(e, s_index[i].cc, 4);
        put_u32(e + 4, s_index[i].flags);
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
    if (frames == 0 && s_audio_bytes == 0) {
        /* 采集启动失败（例如麦克风打不开）时不要留一堆 0 帧的空 AVI 在卡里 */
        remove(s_path);
        ESP_LOGW(TAG, "empty video discarded: %s (%u ms)", s_path, (unsigned)elapsed_ms);
        return;
    }
    ESP_LOGI(TAG, "video saved: %s (%u frames, %u audio bytes, %u ms)",
             s_path, (unsigned)frames, (unsigned)s_audio_bytes, (unsigned)elapsed_ms);
}

static esp_err_t write_chunk_locked(const char *cc, const uint8_t *data, size_t len,
                                    uint32_t flags)
{
    if (s_index_count >= APP_VIDEO_MAX_INDEX) {
        s_stop_req = true;
        return ESP_ERR_NO_MEM;
    }
    const long pos = ftell(s_file);
    uint8_t hdr[8];
    put_fourcc(hdr, cc);
    put_u32(hdr + 4, (uint32_t)len);
    bool ok = write_blob(s_file, hdr, 8) && write_blob(s_file, data, len);
    if (ok && (len & 1)) {
        ok = write_blob(s_file, "\0", 1);
    }
    if (!ok) {
        s_stop_req = true;
        return ESP_FAIL;
    }
    memcpy(s_index[s_index_count].cc, cc, 4);
    s_index[s_index_count].offset = (uint32_t)(pos - s_movi_data_off);
    s_index[s_index_count].size = (uint32_t)len;
    s_index[s_index_count].flags = flags;
    s_index_count++;
    return ESP_OK;
}

/*---------------------------------------------------------------------------
 * 对外接口
 *-------------------------------------------------------------------------*/
esp_err_t app_video_start(char *out_path, size_t path_len)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) return ESP_ERR_NO_MEM;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE) return ESP_ERR_TIMEOUT;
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
        APP_VIDEO_MAX_INDEX * sizeof(avi_index_entry_t), MALLOC_CAP_SPIRAM);
    if (idx == NULL) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }

    build_video_path(s_path, sizeof(s_path));
    FILE *f = fopen(s_path, "wb+");
    if (f == NULL) {
        heap_caps_free(idx);
        xSemaphoreGive(s_lock);
        return ESP_FAIL;
    }

    s_file = f;
    s_index = idx;
    s_frames = 0;
    s_index_count = 0;
    s_audio_bytes = 0;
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
        return err;
    }

    s_active = true;
    if (out_path != NULL && path_len > 0) {
        strlcpy(out_path, s_path, path_len);
    }
    xSemaphoreGive(s_lock);

    /* 麦克风和快门声共用 I2S_NUM_1：先把 ES8311 TX 通路放掉，再开 ES7210 RX */
    app_sound_release_hw();

    /* 音轨启动失败就不录：用户要的是带声音的视频 */
    err = app_mic_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mic start failed: %s", esp_err_to_name(err));
        app_video_request_stop();
        app_video_service();
        return err;
    }

    ESP_LOGI(TAG, "recording -> %s (video+audio)", s_path);
    return ESP_OK;
}

esp_err_t app_video_write_frame(const uint8_t *jpg, size_t jpg_len)
{
    if (jpg == NULL || jpg_len == 0) return ESP_ERR_INVALID_ARG;
    if (!s_active) return ESP_ERR_INVALID_STATE;
    if (s_lock == NULL || xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (!s_active || s_file == NULL) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if ((s_frames % 50) == 0 && app_storage_free_bytes() < 256 * 1024) {
        s_stop_req = true;
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = write_chunk_locked("00dc", jpg, jpg_len, 0x10);
    if (err == ESP_OK) {
        s_frames++;
        s_bytes += jpg_len;
        if ((s_frames % 30) == 0) fflush(s_file);
    }
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t app_video_write_audio(const uint8_t *pcm, size_t pcm_len)
{
    if (pcm == NULL || pcm_len == 0) return ESP_ERR_INVALID_ARG;
    if (!s_active) return ESP_OK;       /* 停止过程中音频任务还在收尾，丢弃 */
    if (s_lock == NULL || xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (!s_active || s_file == NULL) {
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }
    esp_err_t err = write_chunk_locked("01wb", pcm, pcm_len, 0);
    if (err == ESP_OK) {
        s_audio_bytes += pcm_len;
        s_bytes += pcm_len;
        if ((s_index_count % 50) == 0) fflush(s_file);
    }
    xSemaphoreGive(s_lock);
    return err;
}

bool app_video_stop_requested(void)
{
    return s_stop_req;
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
    /* 先把 AVI 收尾：这一步决定用户按停止后多久能看到"Video saved"，
     * 也决定文件什么时候可用。必须先做，不能排在音频拆卸后面——
     * esp_codec_dev_delete / i2s disable 会阻塞，之前先停音频导致
     * 文件收尾被拖住，表现就是"按了停止却停不下来"。
     * 音频任务在 s_active 清零后写音轨会被 app_video_write_audio() 丢弃，
     * 所以先关文件是安全的。 */
    if (s_lock == NULL || xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) != pdTRUE) {
        return;                 /* 拿不到锁就下轮再试，不阻塞取帧 */
    }
    avi_finalize_locked();      /* 内部置 s_active=false */
    xSemaphoreGive(s_lock);

    /* 文件已落盘，音频拆卸即便慢也不再影响文件和界面反馈 */
    app_mic_stop();
}

bool app_video_is_active(void)
{
    return s_active;
}

uint32_t app_video_frame_count(void)
{
    return s_frames;
}

esp_err_t app_video_wait_stopped(uint32_t timeout_ms)
{
    if (!s_active) return ESP_OK;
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
