/*
 * app_control.h — 控制命令分发（BLE 与 WiFi 共用）
 *
 * 帧格式：JSON 文本，按 t 字段分发。两种链路共用同一套命令，
 * 上层只需要提供"回包怎么送出去"的回调。
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*app_control_reply_cb_t)(const char *json);

/* BLE 链路启动时把默认回包函数设成 BLE notify */
void app_control_set_default_reply(app_control_reply_cb_t cb);

/*
 * 处理一行 JSON。
 *  - reply 非空：本次回包走它（HTTP 控制接口用栈上缓冲收集）；
 *  - reply 为 NULL：走默认回包（BLE notify）；
 *  - async_capture=true：拍照起任务异步做（BLE 用），false：同步做完再回（HTTP 用）。
 */
esp_err_t app_control_handle(const char *json, app_control_reply_cb_t reply,
                             bool async_capture);

#ifdef __cplusplus
}
#endif
