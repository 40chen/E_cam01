/*
 * app_video_play.h — TF 卡里 MJPEG AVI 的机内回放
 *
 * 播放器自己开任务做 AVI 索引解析、JPEG 解码和 PCM 音轨投递；on_frame 在
 * 播放任务里被调用，UI 用 lvgl_port_lock() 拿锁后把 buf 指针交给 lv_img（不要
 * 在任务里裸调 lv_async_call，LVGL 8 的异步队列不是线程安全的），装完调用
 * app_video_play_frame_done()。两块 RGB565 缓冲交替使用并常驻 PSRAM，解码任务
 * 不会踩到 LVGL 正在画的那块，播完最后一帧也保持有效。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*app_video_frame_cb_t)(uint8_t *buf, uint16_t w, uint16_t h,
                                     int buf_index, void *user);
typedef void (*app_video_state_cb_t)(bool playing, void *user);

typedef struct {
    app_video_frame_cb_t  on_frame;   /* 在播放任务里调用，不要直接碰 LVGL */
    app_video_state_cb_t  on_state;   /* 播放结束/异常时调用 */
    void                 *user;
} app_video_play_cb_t;

/* 开始回放。同一时间只允许一个播放器。文件没有音轨时静音播放，仍返回 ESP_OK。 */
esp_err_t app_video_play_start(const char *path, const app_video_play_cb_t *cb);

/* UI 在 on_frame 里装好图之后调用，放行下一帧解码 */
void app_video_play_frame_done(void);

void app_video_play_set_paused(bool paused);
bool app_video_play_is_paused(void);
/* 停止播放并等待任务收尾（内部任务会在后台关文件、释放索引和 I2S）。 */
void app_video_play_stop(void);
bool app_video_play_is_active(void);
bool app_video_play_has_audio(void);

#ifdef __cplusplus
}
#endif
