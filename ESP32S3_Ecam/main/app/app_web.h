/*
 * app_web.h — HTTP 桥（给微信小程序 / 浏览器用）
 *
 * 设备本身的交互全在触摸屏上，本模块只做"把已有服务 API 暴露成 JSON"这一件事：
 * 不新增业务逻辑、不碰 LVGL、不改变任何既有默认行为。
 *
 * 单独成一个模块的原因：这些 handler 是薄薄一层映射，混进 app/ 任何一个业务
 * 文件里都会让那个文件的职责变形；而且关掉它时（不调 app_web_start）整机行为
 * 必须和以前完全一样。
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 启动 HTTP 服务（默认 80 端口）。可重复调用，重复调用只生效第一次。
 * WiFi 没连上也能起——AP 回落时手机照样能访问 192.168.4.1。 */
esp_err_t app_web_start(void);

/* 停服务并释放。正在跑的相机预览如果是本模块拉起来的，会顺手停掉。 */
void app_web_stop(void);

bool app_web_is_running(void);

#ifdef __cplusplus
}
#endif
