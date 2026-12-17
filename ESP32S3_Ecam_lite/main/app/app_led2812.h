/*
 * app_led2812.h — WS2812 8x8 氛围灯（lite 版）
 *
 * 与完整版相比只保留两种效果：
 *   MANUAL  色轮选色 + 亮度滑条，整块板一个颜色
 *   TEST    按 WS2812 串行顺序逐颗点亮，检查灯珠排列
 *
 * 原来的 Spectrum（音乐频谱）依赖 app_audio 的 PCM 回调和 512 点 FFT。
 * lite 分支移除了音频整条链路，频谱灯没有输入，连同 FFT 工作区一起删掉，
 * 把 CPU 和静态内存全部让给相机录制。
 *
 * DIN 固定在 GPIO10。灯跟的是"模式"不是"页面"：离开页面不熄灯，只有
 * app_led2812_disable() 才停任务、拆 RMT、把 GPIO10 还给输入上拉态。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_LED_COUNT   64
#define APP_LED_COLS    8
#define APP_LED_ROWS    8

typedef enum {
    APP_LED_EFFECT_MANUAL = 0,
    APP_LED_EFFECT_TEST,
} app_led_effect_t;

/* 启动灯板：建 RMT 通道 + 起 20fps 效果任务。已经开着时是空操作。 */
esp_err_t app_led2812_enable(void);

/* 停灯板：发一帧全黑、停任务、拆 RMT、还脚。 */
void app_led2812_disable(void);

bool app_led2812_is_active(void);

esp_err_t app_led2812_set_effect(app_led_effect_t effect);
app_led_effect_t app_led2812_effect(void);

/* 测试效果当前点亮的灯珠编号（1~APP_LED_COUNT） */
uint8_t app_led2812_test_position(void);

/* 手动氛围灯的颜色（h/s 都是 0~255，h 是色轮角度）与全局亮度（0~100） */
esp_err_t app_led2812_set_hsv(uint8_t h, uint8_t s);
esp_err_t app_led2812_set_brightness(uint8_t percent);
uint8_t   app_led2812_brightness(void);
void      app_led2812_get_hsv(uint8_t *h, uint8_t *s);

#ifdef __cplusplus
}
#endif
