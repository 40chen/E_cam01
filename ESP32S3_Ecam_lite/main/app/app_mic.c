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
#define MIC_CHUNK_MS    40
#define MIC_CHUNK_BYTES (MIC_RATE * 2 / 1000 * MIC_CHUNK_MS)   /* 640 B = 320 samples */

static i2s_chan_handle_t             s_rx = NULL;
static esp_codec_dev_handle_t        s_dev = NULL;
static const audio_codec_data_if_t  *s_data_if = NULL;
static const audio_codec_ctrl_if_t  *s_ctrl_if = NULL;
static const audio_codec_if_t       *s_codec_if = NULL;
static TaskHandle_t                  s_task = NULL;
static volatile bool                 s_stop = false;

/* 探测 I2C 总线上某个 8 位写地址是否有器件应答。
 * I2C_NUM_0 由 bsp_i2c_init() 用 legacy 驱动安装，这里必须用同一套 legacy API。 */
static bool mic_i2c_probe(uint8_t addr8)
{
    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    if (cmd == NULL) {
        return false;
    }
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, addr8, true);   /* 写地址，要求 ACK */
    i2c_master_stop(cmd);
    const esp_err_t ret = i2c_master_cmd_begin(I2C_NUM_0, cmd, pdMS_TO_TICKS(100));
    i2c_cmd_link_delete(cmd);
    return ret == ESP_OK;
}

static void mic_task(void *arg)
{
    (void)arg;
    uint8_t buf[MIC_CHUNK_BYTES];
    uint32_t quiet = 0;
    while (!s_stop) {
        size_t got = 0;
        /*
         * 不能走 esp_codec_dev_read()：esp_codec_dev 1.3.x 的
         * _i2s_data_read() 返回的是 esp_codec_dev 状态码（成功为 0），
         * 不是读到的字节数。旧代码把 `got > 0` 当"有数据"，于是录音全程
         * 一个字节都写不进 AVI——日志里 codec 打开成功、mic started，
         * 但 video saved 显示 0 audio bytes，根因就在这里。
         *
         * 这里直接读我们已经 enable 好的 s_rx，拿到真实字节数。codec dev
         * 只负责 ES7210 的寄存器配置，数据流绕开它的这层返回值转换。
         */
        esp_err_t err = i2s_channel_read(s_rx, buf, sizeof(buf), &got,
                                         pdMS_TO_TICKS(MIC_CHUNK_MS * 2));
        if (err == ESP_OK && got > 0) {
            app_video_write_audio(buf, got);
            quiet = 0;
        } else {
            /* 只在持续 1 秒没数据时打一次，避免刷屏 */
            if (++quiet == 25) {
                ESP_LOGW(TAG, "i2s rx no data (%s), check ES7210 clocks",
                         esp_err_to_name(err));
                quiet = 0;
            }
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
        /* ES7210 在 es7210_set_fs() 里配成 ES_I2S_NORMAL（标准 Philips I2S，
         * 1 bit 延迟），这里必须用 PHILIPS 槽位；之前用 MSB（左对齐）会整体
         * 错 1 bit。 */
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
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

    /* ES7210 的 I2C 地址由 ADDR 引脚电平决定：接 GND 为 0x80，接 VDD 为 0x82
     * （都是 8 位写法）。12-18 修掉了"多右移一位"的 bug，真机日志里的
     * `Fail to write to dev 80` 证明现在确实按 0x80 发，但整条 I2C 上
     * ES8311（0x30）工作正常、只有 0x80 全部 NACK——说明板上 ES7210 要么
     * ADDR 接高在 0x82，要么没焊 / 没供电。这里上电时逐个探测，选真正应答
     * 的那个，避免再靠猜地址反复烧录。 */
    uint8_t mic_addr = ES7210_CODEC_DEFAULT_ADDR;
    if (!mic_i2c_probe(mic_addr)) {
        const uint8_t alt = 0x82;
        if (mic_i2c_probe(alt)) {
            ESP_LOGW(TAG, "ES7210 at 0x82 (ADDR high), use it");
            mic_addr = alt;
        } else {
            ESP_LOGE(TAG, "ES7210 no ACK at 0x80/0x82 - check solder / power / ADDR pin");
            goto fail;
        }
    } else {
        ESP_LOGI(TAG, "ES7210 ACK at 0x80");
    }

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = I2C_NUM_0,
        /* IDF 5.x 下 esp_codec_dev 的 legacy 分支把 addr 直接塞进
         * i2c_master_write_byte()（见 audio_codec_ctrl_i2c.c），因此这里必须
         * 传 8 位写地址，不能再 >>1。 */
        .addr = mic_addr,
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
        /*
         * 不能再 disable：esp_codec_dev_close() 内部已经通过
         * data_if->enable(false) 关过一次 I2S RX。旧代码在这里重复 disable，
         * 真机日志每次停止都报 `i2s_channel_disable: channel has not been
         * enabled yet`。通道关掉后只需删除句柄。
         */
        i2s_del_channel(s_rx);
        s_rx = NULL;
    }
    ESP_LOGI(TAG, "mic stopped");
}

bool app_mic_is_active(void)
{
    return s_task != NULL;
}
