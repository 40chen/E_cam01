/*
 * app_web.h — 精简 HTTP 桥（给 R_rcbot 上位机用）
 *
 * 只暴露相机相关的最小接口集合，不恢复音乐 / 履带车 / 模块 / U 盘：
 *   GET  /api/status        状态（含 R_rcbot normalize() 需要的 music/module 占位）
 *   GET  /api/frame.jpg     QVGA 单帧 JPEG
 *   POST /api/capture       拍照
 *   GET  /api/photos        照片列表
 *   GET  /api/photo?name=   原图
 *   POST /api/camera        滤镜
 *   GET/POST /api/led       氛围灯状态 / 控制
 *   GET/POST /api/video     录像状态 / 开始停止
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t app_web_start(void);
void      app_web_stop(void);

/* 图传开关：关掉后 /api/frame.jpg 返回 503，省下 JPEG 编码和 WiFi 带宽 */
void      app_web_set_stream_enabled(bool enabled);
bool      app_web_stream_enabled(void);

#ifdef __cplusplus
}
#endif
