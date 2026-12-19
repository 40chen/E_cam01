/*
 * app_sound.c — 一次性音效播放（快门声）
 *
 * 就一条路径：把 flash 里的 PCM 分块喂进 I2S，喂完等 DMA 排空，关功放。
 * 播放前按素材自己的采样率重配一次 I2S。
 *
 * 与 app_mic.c（ES7210 录制）共用 I2S_NUM_1：录像开始前由 app_video_start()
 * 调用 app_sound_release_hw() 释放 ES8311 TX 通路，之后由 app_mic 独占。
 */
#include "app_sound.h"

#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "app_mic.h"
#include "lckfb_bsp.h"
#include "shutter_sound.h"

static const char *TAG = "sound";

/*
 * 每次喂给 I2S 的块大小。4096 字节 = 1024 帧立体声 = 16kHz 下 64ms。
 * I2S 的 DMA 读不了 flash，必须先把数据拷进可 DMA 的内部内存；分块拷是
 * 为了相机 + WiFi + LVGL 全跑着时也能稳拿 4KB。
 */
#define SOUND_CHUNK_BYTES 4096

/* 写完到关功放之间等 DMA 排空：默认 6×240 帧 @16kHz 约 90ms，取 120ms 留余量 */
#define SOUND_DRAIN_MS    120

static SemaphoreHandle_t s_lock = NULL;
static bool s_shutter_on = true;
static int  s_volume = 60;

static bool ensure_lock(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
    }
    return s_lock != NULL;
}

esp_err_t app_sound_play_pcm(const uint8_t *pcm, uint32_t bytes, uint32_t rate)
{
    if (pcm == NULL || bytes == 0 || rate == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (app_mic_is_active()) {
        return ESP_ERR_INVALID_STATE;   /* 录像占用麦克风时 I2S 不让给喇叭 */
    }
    if (!ensure_lock() || xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t ret = ESP_OK;
    uint8_t *buf = NULL;

    esp_err_t err = bsp_audio_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "audio init failed: %s", esp_err_to_name(err));
        ret = err;
        goto out;
    }
    /* 每次播之前把当前音量应用一遍：app_sound 的音量和 BSP 默认值不同 */
    bsp_audio_volume_set(s_volume);

    err = bsp_audio_set_fs(rate, 16, 2);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set fs %u Hz failed: %s", (unsigned)rate, esp_err_to_name(err));
        ret = err;
        goto out;
    }

    buf = heap_caps_malloc(SOUND_CHUNK_BYTES, MALLOC_CAP_DMA);
    if (buf == NULL) {
        ESP_LOGE(TAG, "no DMA mem for %d byte chunk", SOUND_CHUNK_BYTES);
        ret = ESP_ERR_NO_MEM;
        goto out;
    }

    bsp_pa_en(1);

    uint32_t done = 0;
    while (done < bytes) {
        uint32_t n = bytes - done;
        if (n > SOUND_CHUNK_BYTES) {
            n = SOUND_CHUNK_BYTES;
        }
        memcpy(buf, pcm + done, n);

        size_t written = 0;
        err = bsp_audio_write(buf, n, &written, 1000);
        done += written;
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "i2s write stopped at %u/%u: %s",
                     (unsigned)done, (unsigned)bytes, esp_err_to_name(err));
            ret = err;
            break;
        }
    }

    /* 写完 DMA 里还剩一圈没放完，等它出来再关功放 */
    vTaskDelay(pdMS_TO_TICKS(SOUND_DRAIN_MS));
    bsp_pa_en(0);
    ret = (done >= bytes) ? ESP_OK : (ret == ESP_OK ? ESP_FAIL : ret);

    ESP_LOGI(TAG, "played %u/%u bytes @ %u Hz", (unsigned)done, (unsigned)bytes,
             (unsigned)rate);

out:
    if (buf != NULL) {
        free(buf);
    }
    xSemaphoreGive(s_lock);
    return ret;
}

void app_sound_release_hw(void)
{
    if (!ensure_lock() || xSemaphoreTake(s_lock, pdMS_TO_TICKS(2000)) != pdTRUE) {
        ESP_LOGW(TAG, "release hw: lock timeout");
        return;
    }
    bsp_audio_deinit();
    xSemaphoreGive(s_lock);
}

/*---------------------------------------------------------------------------
 * 连续音频流：录像回放
 *
 * 快门声那条路径每次播放都 init/write/drain/deinit，用在 60ms 的音效上没问题，
 * 用在连续 PCM 上会让 I2S 每隔几十毫秒重启一次，声音全是咔哒声。这里把
 * init/deinit 提到 open/close，write 只做搬运。
 *-------------------------------------------------------------------------*/
#define SOUND_STREAM_CHUNK_BYTES  8192    /* 够放 2048 帧立体声 = 128ms @16k */

static uint8_t *s_stream_buf = NULL;
static bool     s_stream_open = false;
static int      s_stream_channels = 2;

esp_err_t app_sound_stream_open(uint32_t rate, uint32_t bits, int channels)
{
    if (rate == 0 || bits != 16 || (channels != 1 && channels != 2)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (app_mic_is_active()) {
        return ESP_ERR_INVALID_STATE;   /* ES7210 正占着 I2S_NUM_1 */
    }
    if (!ensure_lock() || xSemaphoreTake(s_lock, pdMS_TO_TICKS(2000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (s_stream_open) {
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }

    esp_err_t err = bsp_audio_init();
    if (err == ESP_OK) {
        err = bsp_audio_set_fs(rate, 16, 2);   /* ES8311 固定按 2 槽跑 */
    }
    if (err == ESP_OK) {
        bsp_audio_volume_set(s_volume);
        s_stream_buf = heap_caps_malloc(SOUND_STREAM_CHUNK_BYTES, MALLOC_CAP_DMA);
        if (s_stream_buf == NULL) {
            err = ESP_ERR_NO_MEM;
        }
    }
    if (err == ESP_OK) {
        bsp_pa_en(1);
        s_stream_channels = channels;
        s_stream_open = true;
        ESP_LOGI(TAG, "audio stream open: %u Hz %dch (I2S1 TX)",
                 (unsigned)rate, channels);
    } else {
        ESP_LOGE(TAG, "audio stream open failed: %s", esp_err_to_name(err));
        bsp_audio_deinit();
    }
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t app_sound_stream_write(const uint8_t *pcm, uint32_t bytes)
{
    if (pcm == NULL || bytes == 0 || !s_stream_open) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ensure_lock() || xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    uint32_t done = 0;
    esp_err_t ret = ESP_OK;
    while (done < bytes) {
        size_t n = bytes - done;
        size_t written = 0;
        size_t out_bytes;

        if (s_stream_channels == 1) {
            /* AVI 里是 16bit mono；ES8311 要 16bit stereo，逐样本复制成左右 */
            size_t frames = n / 2;
            if (frames > SOUND_STREAM_CHUNK_BYTES / 4) {
                frames = SOUND_STREAM_CHUNK_BYTES / 4;
            }
            const int16_t *src = (const int16_t *)(pcm + done);
            int16_t *dst = (int16_t *)s_stream_buf;
            for (size_t i = 0; i < frames; i++) {
                dst[i * 2] = src[i];
                dst[i * 2 + 1] = src[i];
            }
            out_bytes = frames * 4;
        } else {
            out_bytes = n;
            if (out_bytes > SOUND_STREAM_CHUNK_BYTES) {
                out_bytes = SOUND_STREAM_CHUNK_BYTES;
            }
            out_bytes &= ~(size_t)1;
            memcpy(s_stream_buf, pcm + done, out_bytes);
        }

        esp_err_t err = bsp_audio_write(s_stream_buf, out_bytes, &written, 1000);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "audio stream write failed: %s", esp_err_to_name(err));
            ret = err;
            break;
        }
        done += (s_stream_channels == 1) ? (written / 2) : written;
        if (written == 0) {
            ret = ESP_FAIL;
            break;
        }
    }
    xSemaphoreGive(s_lock);
    return ret;
}

void app_sound_stream_close(void)
{
    if (!ensure_lock() || xSemaphoreTake(s_lock, pdMS_TO_TICKS(2000)) != pdTRUE) {
        return;
    }
    if (!s_stream_open) {
        xSemaphoreGive(s_lock);
        return;
    }
    /* 等 DMA 排空再关功放，否则尾部会被直接切掉 */
    vTaskDelay(pdMS_TO_TICKS(SOUND_DRAIN_MS));
    bsp_pa_en(0);
    free(s_stream_buf);
    s_stream_buf = NULL;
    s_stream_open = false;
    bsp_audio_deinit();
    ESP_LOGI(TAG, "audio stream closed (I2S1 TX released)");
    xSemaphoreGive(s_lock);
}

/*---------------------------------------------------------------------------
 * 快门声开关 / 音量
 *-------------------------------------------------------------------------*/
void app_sound_set_shutter_enabled(bool on)
{
    s_shutter_on = on;
}

bool app_sound_shutter_enabled(void)
{
    return s_shutter_on;
}

void app_sound_set_volume(int volume)
{
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    s_volume = volume;
}

int app_sound_get_volume(void)
{
    return s_volume;
}

static esp_err_t play_variant0(void)
{
    /* 表里只有一个定稿音色（见 shutter_sound.h），直接取第 0 项 */
    const shutter_sound_t *s = &shutter_sound_variants[0];
    return app_sound_play_pcm(s->pcm, s->bytes, s->rate);
}

esp_err_t app_sound_play_shutter(void)
{
    if (!s_shutter_on) {
        return ESP_OK;
    }
    return play_variant0();
}

esp_err_t app_sound_play_shutter_preview(void)
{
    return play_variant0();
}
