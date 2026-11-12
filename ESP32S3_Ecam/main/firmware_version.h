/* ============================================================================
 * firmware_version.h —— ESP32S3_Ecam 主机固件发版版本（唯一事实来源）
 * ----------------------------------------------------------------------------
 * 版本线（仓库级，见 E_cam01/README.md 的「版本记录」）：
 *   v1.0.0 = 已 push 到 origin/main 的基线（ad2c4cd, 2026-10-10）
 *   v1.1.0 = 本次：HTTP 控制桥 / 深空霓虹 UI / POST /api/tank + 文档对齐
 *
 * 改版本号时必须同步四处：
 *   1) 本文件
 *   2) ESP32C2_tank/src/firmware_version.h（同一仓库版本，两份必须一致）
 *   3) 仓库根 README.md 的「版本记录」章节
 *   4) 小程序 R_rcbot_app/utils/docs.js 与 utils/ecam.js 里的示例值
 *
 * /api/status 的 firmware 语义从「编译时间戳」改为「发版版本号」，
 * 旧内容改由 build 承载；老客户端只把它当字符串显示，替换不影响兼容。
 * ==========================================================================*/
#pragma once

#define FW_VERSION      "v1.1.0"
#define FW_BUILD_STAMP  __DATE__ " " __TIME__
