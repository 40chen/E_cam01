/* ============================================================================
 * firmware_version.h —— ESP32S3_Ecam 主机固件发版版本（唯一事实来源）
 * ----------------------------------------------------------------------------
 * 版本线（仓库级，见 E_cam01/README.md 的「版本记录」）：
 *   v1.0.0 = 已 push 到 origin/main 的基线（ad2c4cd, 2026-10-10）
 *   v1.1.0 = HTTP 控制桥 / 深空霓虹 UI / POST /api/tank + 文档对齐
 *   v1.2.0 = 上位机显式动作让下位机屏幕跟随（拍照→取景页、音乐→播放器、
 *            选模块→灯板/履带车），GET 与高频 POST 不切屏；当时新增
 *            ui_goto_wait()（v1.3.0 起已改 ui_goto_deferred，见下行）
 *   v1.3.0 = 触摸手感修复 —— 触摸采样 30ms→10ms、拖动门限 10→18px、
 *            LVGL 任务优先级 4→6；/api/frame.jpg 改 QVGA 编码（1/4 计算量）、
 *            屏幕跟随改 ui_goto_deferred 由 LVGL 任务重建页面
 *   v1.3.1 = 修 HTTP 431「header fields are too long」：httpd 请求头上限
 *            CONFIG_HTTPD_MAX_REQ_HDR_LEN 默认 512 字节，微信小程序的
 *            UA + Referer + X-WECHAT-* 常到 700~1200 字节，超了被 httpd
 *            拒成 431，上位机表现为「点任何按钮都报错」。该上限是编译期
 *            Kconfig，改在 sdkconfig（2048，sdkconfig.defaults 同步兜底）。
 *   v1.3.2 = 修「上位机点播放没反应」：音频解码任务原先只有设备屏幕的
 *            「音乐」页才会启动（ui/page_music.c 调 app_audio_init），
 *            从网页直接下发播放动作时命令队列还是 NULL，播放/暂停/切歌
 *            一律返回 ESP_ERR_INVALID_STATE，而列表能正常显示。现在
 *            h_music_ctl 先幂等地 app_audio_init()（任务已在就直接返回），
 *            曲目数为 0 时补扫一次；播放类动作前若相机在跑则先停相机
 *            （相机与音频抢内部 DMA RAM，与设备屏幕进音乐页的行为一致）。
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

#define FW_VERSION      "v1.3.2"
#define FW_BUILD_STAMP  __DATE__ " " __TIME__
