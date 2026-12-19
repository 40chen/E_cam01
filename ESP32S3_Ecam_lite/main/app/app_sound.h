/*
 * app_sound.h — 一次性音效（快门声）
 *
 * lite 分支没有 MP3 播放，这里只做一件小事：把 flash 里的快门声 PCM 分块
 * 喂给 ES8311 播放。和 app_mic.c 的 ES7210 采集时分复用 I2S_NUM_1：
 *   - 拍照时用 ES8311 TX 播快门声；
 *   - 录像开始前 app_video_start() 调用 app_sound_release_hw() 释放 TX 通路，
 *     把 I2S / 引脚交给 ES7210 RX；
 *   - 录像结束后下次拍照再惰性重新初始化 ES8311。
 *
 * 快门声开关和音量目前只存在 RAM（掉电回默认：开 / 60），未落盘。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 播一段 PCM（交错立体声 16bit）。**阻塞**：写完还在等 DMA 排空，全部放完
 * 才返回，所以必须在自己的任务里调，不能在 LVGL 任务里调。
 * 录像正在使用麦克风时返回 ESP_ERR_INVALID_STATE。
 */
esp_err_t app_sound_play_pcm(const uint8_t *pcm, uint32_t bytes, uint32_t rate);

/* 设置页的快门声开关。默认开 */
void app_sound_set_shutter_enabled(bool on);
bool app_sound_shutter_enabled(void);

/* 播一声快门声。开关关着时什么都不做、直接返回 ESP_OK。阻塞 */
esp_err_t app_sound_play_shutter(void);

/* 播一声快门声，无视开关（设置页调音量时试听用）。阻塞 */
esp_err_t app_sound_play_shutter_preview(void);

/* 音量 0~100（BSP 内部夹到 93），默认 60 */
void app_sound_set_volume(int volume);
int  app_sound_get_volume(void);

/*
 * 等当前播放结束并释放 ES8311 / I2S TX，把 I2S_NUM_1 让给 ES7210 麦克风。
 * app_video_start() 必须先调用它再 app_mic_start()。
 */
void app_sound_release_hw(void);

/*
 * 连续音频流（录像回放用）。和一次性快门声不同，它一次初始化 I2S TX
 * 后持续喂 PCM，暂停/退出时才关功放并释放硬件。
 *  - rate: 采样率；bits 固定 16；channels 支持 1(mono)/2(stereo)
 *  - write 是阻塞的：内部按 I2S DMA 速率排空，调用方应在自己的任务里用
 *  - 正在录像（ES7210 RX 占用 I2S_NUM_1）时 open 会返回 INVALID_STATE
 */
esp_err_t app_sound_stream_open(uint32_t rate, uint32_t bits, int channels);
esp_err_t app_sound_stream_write(const uint8_t *pcm, uint32_t bytes);
void app_sound_stream_close(void);

#ifdef __cplusplus
}
#endif
