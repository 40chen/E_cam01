/*
 * app_mic.c — ES7210 + I2S RX 采集
 *
 * 完整版从来没有初始化 ES7210（README 明确写"不使用"），lite 为了录像带声音
 * 重新接上这一路。只在一路录像期间工作，停止录像即释放 I2S 和 codec。
 */
#include "app_mic.h"

#include <string.h>

#include "driver/i2c.h"
#include "driver/i2s_std.h"
#include "esp_log.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "es7210_adc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_video.h"

static const char *TAG = "mic";

#define MIC_RATE        16000
#define MIC_CHUNK_MS    20
#define MIC_CHUNK_BYTES (MIC_RATE * 2 / 1000 * MIC_CHUNK_MS)   /* 640 B = 320 samples */

static i2s_chan_handle_t             s_rx = NULL;
static esp_codec_dev_handle_t        s_dev = NULL;
static const audio_codec_data_if_t  *s_data_if = NULL;
static const audio_codec_ctrl_if_t  *s_ctrl_if = NULL;
static const audio_codec_if_t       *s_codec_if = NULL;
static TaskHandle_t                  s_task = NULL;
static volatile bool                 s_stop = false;

static void mic_task(void *arg)
{
    (void)arg;
    uint8_t buf[MIC_CHUNK_BYTES];
    while (!s_stop) {
        int got = esp_codec_dev_read(s_dev, buf, sizeof(buf));
        if (got > 0) {
            app_video_write_audio(buf, (size_t)got);
        } else {
            vTaskDelay(pdMS_TO_TICKS(MIC_CHUNK_MS));
        }
    }
    s_task = NULL;
    vTaskDelete(NULL);
}

static esp_err_t mic_hw_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    esp_err_t err = i2s_new_channel(&chan_cfg, NULL, &s_rx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s rx create failed: %s", esp_err_to_name(err));
        return err;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MIC_RATE),
        .slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                   I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = GPIO_NUM_38,
            .bclk = GPIO_NUM_14,
            .ws   = GPIO_NUM_13,
            .dout = GPIO_NUM_NC,
            .din  = GPIO_NUM_12,
        },
    };
    err = i2s_channel_init_std_mode(s_rx, &std_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s std init failed: %s", esp_err_to_name(err));
        i2s_del_channel(s_rx);
        s_rx = NULL;
        return err;
    }
    err = i2s_channel_enable(s_rx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s enable failed: %s", esp_err_to_name(err));
        i2s_del_channel(s_rx);
        s_rx = NULL;
        return err;
    }

    audio_codec_i2s_cfg_t i2s_cfg = { .rx_handle = s_rx };
    s_data_if = audio_codec_new_i2s_data(&i2s_cfg);
    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = I2C_NUM_0,
        .addr = ES7210_CODEC_DEFAULT_ADDR >> 1,
    };
    s_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (s_data_if == NULL || s_ctrl_if == NULL) {
        ESP_LOGE(TAG, "codec interface create failed");
        goto fail;
    }

    es7210_codec_cfg_t es7210_cfg = {
        .ctrl_if = s_ctrl_if,
        .mic_selected = ES7120_SEL_MIC1 | ES7120_SEL_MIC2,
    };
    s_codec_if = es7210_codec_new(&es7210_cfg);
    if (s_codec_if == NULL) {
        ESP_LOGE(TAG, "ES7210 codec new failed");
        goto fail;
    }

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN,
        .codec_if = s_codec_if,
        .data_if = s_data_if,
    };
    s_dev = esp_codec_dev_new(&dev_cfg);
    if (s_dev == NULL) {
        ESP_LOGE(TAG, "codec dev new failed");
        goto fail;
    }
    esp_codec_dev_set_in_gain(s_dev, 30.0);
    esp_codec_dev_sample_info_t fs = {
        .sample_rate = MIC_RATE,
        .channel = 1,
        .bits_per_sample = 16,
    };
    err = esp_codec_dev_open(s_dev, &fs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "codec open failed: %d", err);
        goto fail;
    }
    return ESP_OK;

fail:
    if (s_dev != NULL) {
        esp_codec_dev_delete(s_dev);
        s_dev = NULL;
    }
    if (s_codec_if != NULL) {
        audio_codec_delete_codec_if(s_codec_if);
        s_codec_if = NULL;
    }
    if (s_ctrl_if != NULL) {
        audio_codec_delete_ctrl_if(s_ctrl_if);
        s_ctrl_if = NULL;
    }
    if (s_data_if != NULL) {
        audio_codec_delete_data_if(s_data_if);
        s_data_if = NULL;
    }
    i2s_channel_disable(s_rx);
    i2s_del_channel(s_rx);
    s_rx = NULL;
    return ESP_FAIL;
}

esp_err_t app_mic_start(void)
{
    if (s_task != NULL) {
        return ESP_OK;
    }
    esp_err_t err = mic_hw_init();
    if (err != ESP_OK) {
        return err;
    }
    s_stop = false;
    if (xTaskCreatePinnedToCore(mic_task, "mic", 4096, NULL, 4, &s_task, 0) != pdPASS) {
        s_task = NULL;
        app_mic_stop();
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "mic started: ES7210 %d Hz mono", MIC_RATE);
    return ESP_OK;
}

void app_mic_stop(void)
{
    if (s_task != NULL) {
        s_stop = true;
        for (int i = 0; i < 50 && s_task != NULL; i++) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    if (s_dev != NULL) {
        esp_codec_dev_close(s_dev);
        esp_codec_dev_delete(s_dev);
        s_dev = NULL;
    }
    if (s_codec_if != NULL) {
        audio_codec_delete_codec_if(s_codec_if);
        s_codec_if = NULL;
    }
    if (s_ctrl_if != NULL) {
        audio_codec_delete_ctrl_if(s_ctrl_if);
        s_ctrl_if = NULL;
    }
    if (s_data_if != NULL) {
        audio_codec_delete_data_if(s_data_if);
        s_data_if = NULL;
    }
    if (s_rx != NULL) {
        i2s_channel_disable(s_rx);
        i2s_del_channel(s_rx);
        s_rx = NULL;
    }
    ESP_LOGI(TAG, "mic stopped");
}

bool app_mic_is_active(void)
{
    return s_task != NULL;
}
