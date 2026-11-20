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
 *   v1.3.3 = 修 WS2812 氛围灯两个问题：① 红绿反向 —— WS2812B 的线序是
 *            GRB 不是 RGB，原来 render_* 直接按 R/G/B 写发送缓冲，红的命
 *            中绿的通道。现在统一走 rgb_put() 单点换成 GRB。② 手动氛围灯
 *            频闪 —— RMT 原来走非 DMA 乒乓续灌，一帧 1536 符号要续 ~16 次，
 *            core 1 上 httpd 编 JPEG / LVGL 重绘压住 RMT 中断，半场发完没
 *            数据续就输出低电平（= WS2812 复位），后半段灯珠当新帧从头收。
 *            改 DMA 一次发完整帧（mem_block_symbols = 整帧符号数），不再
 *            依赖中断续灌。另把手动面板色环往右移 40px，不再贴卡片左边。
 *            C2 侧代码未变，仅跟随版本线抬号。
 *
 *   v1.3.4 = 修「上位机曲目列表不随 TF 卡新增歌曲更新」，并给曲目表加锁。
 *            ① 列表不更新：上位机 GET /api/music 默认返回固件**缓存**的曲目表
 *            （music_dump() 里只有 refresh=1 或曲目数为 0 才重新扫 TF 卡），
 *            所以往卡里新拷的歌曲在上位机列表里永远看不到。小程序侧改为
 *            切标签 / 下拉刷新 / onShow 三处都带 refresh=1，并用响应里的 count
 *            同步「N 首」。固件侧不用改接口，refresh=1 本来就支持。
 *            ② 曲目表并发竞态：s_names / s_track_count 以前是「httpd 任务扫卡
 *            重写」与「音频任务读表拼路径」**并发无锁**访问 —— 上位机播放中
 *            点一次刷新，读到半写的文件名会拼出错路径，表现为切歌失败或
 *            某首播不出来。现在加 s_names_mutex 互斥量，并新增
 *            app_audio_track_name_copy() 取名字的快照（拷贝在锁内完成），
 *            app_audio.c 的 play_file()、app_web.c 的 /api/status 与
 *            music_dump()、page_music.c 4 处、page_mod_led.c 1 处全部改用它。
 *            C2 侧代码未变，仅跟随版本线抬号。
 *
 *            （2026-11-20 补记：本版原先还带一个「PCM 送 I2S 前加一阶 DC
 *            阻断高通」的底噪改进，**已按用户要求回退** —— 音频解码任务与
 *            相机争的是同一块内部 RAM 与同一个 core 1（见子目录 README 的
 *            「相机和音乐只能跑一个」），在解码热路径里加逐采样滤波会加重
 *            这个竞争。底噪问题因此维持原状。）
 *
 *   v1.3.5 = 修「设备发邮件一直报 Cannot reach server」，并加邮件诊断接口。
 *            根因不是网络也不是内存：smtp.qq.com 的 CA 已轮换为
 *            DigiCert Secure Site OV G5 TLS CN RSA4096（4096 位），而
 *            CONFIG_MBEDTLS_HARDWARE_MPI=y 时 ESP32-S3 的硬件 MPI 对 4096
 *            位公钥验签会算错 —— 日志特征是 `Certificate validated` 之后
 *            紧接 `PK verify failed FFFFBD70`（-0x4290），mbedtls 握手报
 *            -0x3000。S3 的 SOC_RSA_MAX_BIT_LEN=4096，所以 IDF 的
 *            MBEDTLS_LARGE_KEY_SOFTWARE_MPI 既不默认开、也只管 >4096 的
 *            密钥，救不了这个场景；只能关掉硬件 MPI 让 RSA 走软件实现
 *            （慢几十毫秒，本板只有 SMTP 握手用 RSA，可忽略）。
 *            同时把 TLS 缓冲改到 PSRAM（MBEDTLS_EXTERNAL_MEM_ALLOC），
 *            避免 200 张证书的 bundle 在碎片化的内部堆上拿不到大块内存。
 *            app_mail.c 的失败日志改为打印 mbedtls + esp_tls 双错误码；
 *            app_web.c 新增 GET /api/mailtest（起任务发测试信、两次轮询
 *            拿结果），不必接串口就能定位邮件故障。
 *            C2 侧代码未变，仅跟随版本线抬号。
 *
 *   v1.3.6 = 修「黑胶大图界面音质比曲目列表界面差」。列表界面没有高频重绘，
 *            黑胶大图有 s_disc_timer 每 60ms 调 lv_arc_set_rotation() 触发整块
 *            重绘；LVGL 任务优先级 6 与音频解码任务（core 1 / 优先级 4）同核，
 *            重绘高频抢占音频 → I2S DMA 喂不及时 → 听感音质差。把旋转周期
 *            60→140ms、每拍角度 4°→9°（线速度不变，转一圈仍约 5.4 秒），
 *            重绘次数减半以上；不改 LVGL 优先级，触摸手感不受影响。
 *            C2 侧代码未变，仅跟随版本线抬号。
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

#define FW_VERSION      "v1.3.6"
#define FW_BUILD_STAMP  __DATE__ " " __TIME__
