/*
 * app_led2812.c — WS2812 8x8 氛围灯（lite 版：手动 + 灯珠测试）
 *
 * RMT 时序和 GRB 线序沿用完整版：10MHz 分辨率，T0H/T0L/T1H/T1L = 4/9/8/5
 * tick，一次 rmt_transmit 丢整帧 1536 个符号，DMA 连续输出，不依赖中断续灌。
 *
 * 与完整版的差别：
 *  - 不依赖 app_audio / app_module，删除 PCM 环形缓冲、FFT、频段表；
 *  - 刷新周期 33ms -> 50ms（20fps），静态颜色没必要 30fps 占 RMT 和 CPU；
 *  - 任务优先级 3 -> 2，低于相机预览任务（3）和 LVGL（6），录制时让路。
 */
#include "app_led2812.h"

#include <math.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "led2812";

#define LED_PIN             GPIO_NUM_10
#define LED_RMT_RES_HZ      (10 * 1000 * 1000)
#define LED_MAX_MA          800
#define LED_MA_IDLE         1
#define LED_MA_PER_CH       20
#define LED_FRAME_MS        50
#define LED_TEST_STEP_MS    100

static rmt_channel_handle_t  s_chan = NULL;
static rmt_encoder_handle_t  s_encoder = NULL;
static TaskHandle_t          s_task = NULL;
static volatile bool         s_stop = false;

static uint8_t s_gamma[256];
static uint8_t s_hue = 160;
static uint8_t s_sat = 255;
static uint8_t s_bright = 40;
static uint8_t s_effect = APP_LED_EFFECT_MANUAL;
static uint8_t s_test_position = 0;

/*---------------------------------------------------------------------------
 * RMT
 *-------------------------------------------------------------------------*/
static esp_err_t strip_init(void)
{
    const rmt_tx_channel_config_t cfg = {
        .gpio_num = LED_PIN,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = LED_RMT_RES_HZ,
        .mem_block_symbols = APP_LED_COUNT * 24,
        .trans_queue_depth = 4,
        .intr_priority = 2,
        .flags = { .invert_out = false, .with_dma = true },
    };
    esp_err_t err = rmt_new_tx_channel(&cfg, &s_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "RMT channel create failed: %s", esp_err_to_name(err));
        return err;
    }

    const rmt_bytes_encoder_config_t enc = {
        .bit0 = { .level0 = 1, .duration0 = 4, .level1 = 0, .duration1 = 9 },
        .bit1 = { .level0 = 1, .duration0 = 8, .level1 = 0, .duration1 = 5 },
        .flags = { .msb_first = 1 },
    };
    err = rmt_new_bytes_encoder(&enc, &s_encoder);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "encoder create failed: %s", esp_err_to_name(err));
        rmt_del_channel(s_chan);
        s_chan = NULL;
        return err;
    }

    err = rmt_enable(s_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "RMT enable failed: %s", esp_err_to_name(err));
        rmt_del_encoder(s_encoder);
        rmt_del_channel(s_chan);
        s_encoder = NULL;
        s_chan = NULL;
        return err;
    }
    return ESP_OK;
}

static void strip_deinit(void)
{
    if (s_chan != NULL) {
        rmt_disable(s_chan);
    }
    if (s_encoder != NULL) {
        rmt_del_encoder(s_encoder);
        s_encoder = NULL;
    }
    if (s_chan != NULL) {
        rmt_del_channel(s_chan);
        s_chan = NULL;
    }
}

static esp_err_t strip_send(const uint8_t *rgb, size_t count)
{
    if (s_chan == NULL || s_encoder == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const rmt_transmit_config_t cfg = { .loop_count = 0 };
    esp_err_t err = rmt_transmit(s_chan, s_encoder, rgb, count * 3, &cfg);
    if (err != ESP_OK) {
        return err;
    }
    return rmt_tx_wait_all_done(s_chan, 100);
}

/* RMT 不会替我们归还 GPIO；不用时摆回输入 + 上拉 */
static void port_idle(void)
{
    gpio_reset_pin(LED_PIN);
    gpio_set_direction(LED_PIN, GPIO_MODE_INPUT);
    gpio_set_pull_mode(LED_PIN, GPIO_PULLUP_ONLY);
}

/*---------------------------------------------------------------------------
 * 颜色
 *-------------------------------------------------------------------------*/
static inline void rgb_put(uint8_t *dst, uint8_t r, uint8_t g, uint8_t b)
{
    dst[0] = g;     /* WS2812B: G -> R -> B */
    dst[1] = r;
    dst[2] = b;
}

static void gamma_init(void)
{
    for (int i = 0; i < 256; i++) {
        s_gamma[i] = (uint8_t)(powf((float)i / 255.0f, 2.2f) * 255.0f + 0.5f);
    }
}

static void hsv2rgb(uint8_t h, uint8_t s, uint8_t v,
                    uint8_t *r, uint8_t *g, uint8_t *b)
{
    if (s == 0) {
        *r = *g = *b = v;
        return;
    }
    const uint8_t region = h / 43;
    const uint8_t rem    = (uint8_t)((h - region * 43) * 6);
    const uint8_t p = (uint8_t)(((int)v * (255 - s)) >> 8);
    const uint8_t q = (uint8_t)(((int)v * (255 - (((int)s * rem) >> 8))) >> 8);
    const uint8_t t = (uint8_t)(((int)v * (255 - (((int)s * (255 - rem)) >> 8))) >> 8);

    switch (region) {
    case 0:  *r = v; *g = t; *b = p; break;
    case 1:  *r = q; *g = v; *b = p; break;
    case 2:  *r = p; *g = v; *b = t; break;
    case 3:  *r = p; *g = q; *b = v; break;
    case 4:  *r = t; *g = p; *b = v; break;
    default: *r = v; *g = p; *b = q; break;
    }
}

static void apply_current_cap(uint8_t *rgb, size_t count)
{
    uint32_t sum = 0;
    for (size_t i = 0; i < count * 3; i++) {
        sum += rgb[i];
    }
    const uint32_t est_ma = (uint32_t)count * LED_MA_IDLE +
                            (uint32_t)((uint64_t)sum * LED_MA_PER_CH / 255);
    if (est_ma <= LED_MAX_MA) {
        return;
    }
    const uint32_t scale = (uint32_t)((uint64_t)LED_MAX_MA * 256 / est_ma);
    for (size_t i = 0; i < count * 3; i++) {
        rgb[i] = (uint8_t)((rgb[i] * scale) >> 8);
    }
}

static void render_manual(uint8_t *rgb)
{
    uint8_t r, g, b;
    hsv2rgb(s_hue, s_sat, 255, &r, &g, &b);
    for (int i = 0; i < APP_LED_COUNT; i++) {
        rgb_put(&rgb[i * 3], r, g, b);
    }
}

static void render_test(uint8_t *rgb)
{
    memset(rgb, 0, APP_LED_COUNT * 3);
    uint8_t r, g, b;
    hsv2rgb(s_hue, s_sat, 255, &r, &g, &b);
    rgb_put(&rgb[s_test_position * 3], r, g, b);
}

static esp_err_t push_frame(uint8_t *rgb)
{
    for (int i = 0; i < APP_LED_COUNT * 3; i++) {
        rgb[i] = s_gamma[((int)rgb[i] * s_bright) / 100];
    }
    apply_current_cap(rgb, APP_LED_COUNT);
    esp_err_t err = strip_send(rgb, APP_LED_COUNT);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "send failed: %s", esp_err_to_name(err));
    }
    return err;
}

/*---------------------------------------------------------------------------
 * 效果任务
 *-------------------------------------------------------------------------*/
static void led_task(void *arg)
{
    (void)arg;
    uint8_t rgb[APP_LED_COUNT * 3];
    TickType_t last = xTaskGetTickCount();
    TickType_t test_last_step = 0;

    while (!s_stop) {
        if ((app_led_effect_t)s_effect == APP_LED_EFFECT_TEST) {
            const TickType_t now = xTaskGetTickCount();
            if (test_last_step == 0) {
                test_last_step = now;
            } else if ((now - test_last_step) >= pdMS_TO_TICKS(LED_TEST_STEP_MS)) {
                s_test_position = (s_test_position + 1) % APP_LED_COUNT;
                test_last_step = now;
            }
            render_test(rgb);
        } else {
            test_last_step = 0;
            render_manual(rgb);
        }

        push_frame(rgb);
        vTaskDelayUntil(&last, pdMS_TO_TICKS(LED_FRAME_MS));
    }

    s_task = NULL;
    vTaskDelete(NULL);
}

/*---------------------------------------------------------------------------
 * 对外接口
 *-------------------------------------------------------------------------*/
esp_err_t app_led2812_enable(void)
{
    if (s_task != NULL) {
        return ESP_OK;
    }
    gamma_init();
    esp_err_t err = strip_init();
    if (err != ESP_OK) {
        return err;
    }
    s_stop = false;
    if (xTaskCreatePinnedToCore(led_task, "led2812", 3072, NULL, 2, &s_task, 1) != pdPASS) {
        s_task = NULL;
        strip_deinit();
        port_idle();
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "LED board started (%d LEDs, GPIO%d)", APP_LED_COUNT, LED_PIN);
    return ESP_OK;
}

void app_led2812_disable(void)
{
    if (s_task == NULL) {
        port_idle();
        return;
    }
    s_stop = true;
    for (int i = 0; i < 25 && s_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (s_task != NULL) {
        ESP_LOGE(TAG, "effect task did not exit; leaving RMT as is");
        return;
    }

    /* 灯板自己带电会保持最后一帧，必须先发全黑再拆通道 */
    uint8_t black[APP_LED_COUNT * 3] = { 0 };
    strip_send(black, APP_LED_COUNT);
    strip_deinit();
    port_idle();
    ESP_LOGI(TAG, "LED board stopped");
}

bool app_led2812_is_active(void)
{
    return s_task != NULL;
}

esp_err_t app_led2812_set_effect(app_led_effect_t effect)
{
    if (effect != APP_LED_EFFECT_MANUAL && effect != APP_LED_EFFECT_TEST) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_task == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (effect == APP_LED_EFFECT_TEST && s_effect != APP_LED_EFFECT_TEST) {
        s_test_position = 0;
    }
    s_effect = (uint8_t)effect;
    ESP_LOGI(TAG, "effect -> %s", effect == APP_LED_EFFECT_MANUAL ? "manual" : "test");
    return ESP_OK;
}

app_led_effect_t app_led2812_effect(void)
{
    return (app_led_effect_t)s_effect;
}

uint8_t app_led2812_test_position(void)
{
    return s_test_position + 1;
}

esp_err_t app_led2812_set_hsv(uint8_t h, uint8_t s)
{
    s_hue = h;
    s_sat = s;
    return ESP_OK;
}

void app_led2812_get_hsv(uint8_t *h, uint8_t *s)
{
    if (h != NULL) *h = s_hue;
    if (s != NULL) *s = s_sat;
}

esp_err_t app_led2812_set_brightness(uint8_t percent)
{
    s_bright = (percent > 100) ? 100 : percent;
    return ESP_OK;
}

uint8_t app_led2812_brightness(void)
{
    return s_bright;
}
