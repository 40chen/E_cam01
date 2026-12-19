/*
 * app_video.h — MJPEG AVI 录制服务
 *
 * GC0308 没有硬件 JPEG 编码器。录制走和拍照同一条软件编码路径：
 * 取 VGA 帧 -> 2x2 抽成 QVGA(320x240) -> frame2jpg(quality 60) -> 写成
 * 单流 MJPEG AVI 文件，存到 /sdcard/VIDEO/VID_*.avi。
 *
 * 设计目标是把音频/FFT/HTTP 等模块让出来的 CPU 和内存都留给相机：
 *  - 一帧一编码，编码后立刻写卡，不缓存整段视频；
 *  - 索引常驻 PSRAM，最多 APP_VIDEO_MAX_FRAMES 帧（3 分钟 @12fps）；
 *  - 写卡和索引由本模块独占，取帧任务只负责把编好的 JPEG 交过来。
 *
 * 线程约定：
 *  - app_video_start() 可在 UI 任务调用，内部加锁，非阻塞；
 *  - app_video_write_frame() / app_video_service() 只在相机取帧任务里调；
 *  - app_video_request_stop() 只置标志，真正收尾在取帧任务的下一次 service；
 *  - app_video_wait_stopped() 给切页/停相机用，最多等 timeout_ms。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_VIDEO_W            320
#define APP_VIDEO_H            240
#define APP_VIDEO_FPS          12
#define APP_VIDEO_MAX_FRAMES   2160        /* 3 分钟 @12fps */
#define APP_VIDEO_MIN_FREE     (2 * 1024 * 1024)

/* 开始录制。成功时 out_path 回填完整文件路径；相机没在跑会返回 INVALID_STATE。 */
esp_err_t app_video_start(char *out_path, size_t path_len);

/* 请求停止。非阻塞；用 app_video_wait_stopped() 等文件真正写完。 */
void app_video_request_stop(void);

/* 是否已收到停止请求。取帧任务据此停止往编码任务送新帧，
 * 让 s_record_busy 尽快清掉，停止收尾不用等当前帧编完。 */
bool app_video_stop_requested(void);

/* 取帧任务每次循环调用：处理 pending 的停止请求。 */
void app_video_service(void);

/* 写一帧已经编码好的 JPEG。只能在相机取帧任务里调用。 */
esp_err_t app_video_write_frame(const uint8_t *jpg, size_t jpg_len);

/* 写一段 16kHz/16bit/单声道 PCM 音轨。只能在音频采集任务里调用。 */
esp_err_t app_video_write_audio(const uint8_t *pcm, size_t pcm_len);

bool     app_video_is_active(void);
uint32_t app_video_frame_count(void);
esp_err_t app_video_wait_stopped(uint32_t timeout_ms);
const char *app_video_last_path(void);

#ifdef __cplusplus
}
#endif
