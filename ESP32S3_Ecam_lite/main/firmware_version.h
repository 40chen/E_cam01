/* ============================================================================
 * firmware_version.h —— ESP32S3_Ecam_lite 固件版本（唯一事实来源）
 *
 * v1.1.0-lite = 在 v1.0.0-lite 基础上加回精简 HTTP 桥、BLE 兜底配网与控制、
 *               ES7210 音轨录制（AVI 双流）、上位机能力表与录像/图传按钮。
 * v1.0.0-lite = 从 main @ v1.3.6 分出的精简分支：
 *   - 移除 MP3 / 快门声 / HTTP 桥 / U 盘 / 副屏 / 履带车 / IMU / 频谱灯；
 *   - 保留相机、氛围灯(Manual+Test)、WiFi、邮件、相册；
 *   - 新增 MJPEG AVI 录制（QVGA 320x240 / 10fps / 存 /sdcard/VIDEO）；
 *   - 相机预览维持 15fps、氛围灯降到 20fps 且优先级低于相机。
 *
 * 本分支独立发版，不与完整版 v1.3.x 或 ESP32C2_tank 跟随。
 * ==========================================================================*/
#pragma once

#define FW_VERSION      "v1.1.0-lite"
#define FW_BUILD_STAMP  __DATE__ " " __TIME__
