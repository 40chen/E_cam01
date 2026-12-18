/*
 * app_ble.h — BLE 配网 + 控制通道（不做图传）
 *
 * 用 NimBLE 暴露 Nordic UART Service（和 R_rcbot 机甲一致）：
 *   Service 6E400001-B5A3-F393-E0A9-E50E24DCCA9E
 *   RX      6E400002-B5A3-F393-E0A9-E50E24DCCA9E  (write)
 *   TX      6E400003-B5A3-F393-E0A9-E50E24DCCA9E  (notify)
 *
 * 帧格式：JSON + '\n'，按 t 字段分发。图传不走 BLE，继续走 WiFi HTTP。
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t app_ble_start(void);

/* 从任意任务发一行 JSON（回调里不带换行） */
void app_ble_notify_json(const char *json);

#ifdef __cplusplus
}
#endif
