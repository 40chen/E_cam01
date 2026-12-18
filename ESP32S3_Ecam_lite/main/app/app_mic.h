/*
 * app_mic.h — ES7210 板载麦克风采集（录像音轨）
 *
 * 16kHz / 16bit / 单声道，采集任务把 PCM 直接交给 app_video 写进 AVI
 * 的第二个流。不录制时不占 I2S 和 CPU。
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t app_mic_start(void);
void      app_mic_stop(void);
bool      app_mic_is_active(void);

#ifdef __cplusplus
}
#endif
