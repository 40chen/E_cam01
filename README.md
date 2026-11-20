# E_cam 智能相机与控制终端

> **当前仓库版本 v1.3.4**（2026-11-20）。版本常量在 `ESP32S3_Ecam/main/firmware_version.h` 与 `ESP32C2_tank/src/firmware_version.h`（两份必须一致），S3 的 `/api/status` 与 C2 的 `/status` 都会上报；变更内容见文末「版本记录」。小程序 `R_rcbot_app` 是另一条独立版本线。

基于 ESP32-S3 的智能相机与控制终端项目，包含相机、音乐播放、TF 卡管理、外接 ESP32-C2 履带车控制，以及用于 API 用量和电脑硬件状态监控的 Windows 上位机。

本仓库将主机固件、履带车固件和上位机集中管理；各模块仍使用各自的工具链独立构建。

## 项目组成

| 目录 | 模块 | 主要功能 | 详细说明 |
| --- | --- | --- | --- |
| [`ESP32S3_Ecam/`](ESP32S3_Ecam/) | ESP32-S3 主机固件 | 相机取景与拍照、照片浏览、音乐播放、Wi-Fi 与邮箱配置、TF 卡 USB 读卡器模式、外接模块及状态副屏 | [`README.md`](ESP32S3_Ecam/README.md) |
| [`ESP32C2_tank/`](ESP32C2_tank/) | ESP32-C2 履带车固件 | 双电机履带底盘控制、Wi-Fi 配网、UDP 遥控、手机网页遥控和失联停车保护 | [`README.md`](ESP32C2_tank/README.md) |
| [`Ecam_display/`](Ecam_display/) | Windows 上位机 | API 余额与 Tokens 用量估算、CPU/内存/GPU/网速监控，并通过串口向 ESP32-S3 副屏发送状态 | [`README.md`](Ecam_display/README.md) |

## 模块协作

```text
Windows 上位机 ── UART0：电脑状态 JSON ──→ ESP32-S3 主机
                                             │
                                             ├── UART1：Wi-Fi 配网
                                             └── UDP :3333：履带车遥控
                                                        ↓
                                                 ESP32-C2 履带车
```

- ESP32-S3 主机负责相机、触摸屏界面和外接模块入口。
- ESP32-C2 履带车保存 Wi-Fi 凭据后，通过 UDP 接收主机的运动指令；UART1 用于配网和状态交互。
- Windows 上位机通过串口将电脑状态发送给 ESP32-S3 的副屏功能。
- 主机与履带车之间的串口消息格式、UDP 端口和控制行为必须保持一致。修改通信协议时，请同时检查两侧固件及各自 README 中的协议说明。

## 构建与运行

### ESP32-S3 主机固件

需要 ESP-IDF 5.1 或更新版本，并先按 ESP-IDF 文档配置好开发环境。

```powershell
cd ESP32S3_Ecam
idf.py set-target esp32s3
idf.py build
idf.py -p COMx flash monitor
```

将 `COMx` 替换为开发板实际使用的串口。目标芯片已配置过时，可跳过 `set-target`。

### ESP32-C2 履带车固件

需要 PlatformIO Core 及项目所需的 ESP-IDF 环境：

```powershell
cd ESP32C2_tank
pio run
pio run -t upload
pio device monitor
```

该项目的串口监视器波特率为 74880；详细板卡配置和通信协议请参阅 [履带车固件说明](ESP32C2_tank/README.md)。

### Windows 上位机

需要 Python 3.8 或更新版本。安装依赖并启动：

```powershell
cd Ecam_display
pip install requests psutil pyserial pynvml keyring
python Ecam_Status_Display.py
```

其中 GPU 监控依赖 NVIDIA 显卡及驱动；详细配置、打包和安全存储说明请参阅 [上位机说明](Ecam_display/README.md)。

## 安全提示

履带车的 UDP 控制和手机网页遥控目前没有认证或加密。请仅在可信的本地网络中使用，不要将履带车控制服务暴露到公共网络。

---

## 版本记录

本仓库用**一条版本线覆盖三个子工程**：`ESP32S3_Ecam` 与 `ESP32C2_tank` 各有一份同名版本头（内容必须一致），`Ecam_display` 是纯桌面工具、不烧进设备，随仓库版本走但不单独发版。

版本号单一事实来源是这两份 `firmware_version.h` 的 `FW_VERSION`。改版本时同步：两份头文件、本表、小程序 `R_rcbot_app/utils/ecam.js` 与 `utils/docs.js` 的接口文档示例、`ESP32C2_tank/README.md` 的 `/status` 示例，以及 `ESP32S3_Ecam/README.md` 顶部的版本补记。

语义化版本：bug 修复 / 内部改进 → patch；新增功能 → minor；协议或字段语义不兼容 → major。

| 版本 | 日期 | 基线 | 内容 |
|---|---|---|---|
| **v1.0.0** | 2026-10-10 | `ad2c4cd`（已 push 的 `origin/main`） | **已发布的基线版本**。三个子工程合仓：S3 主机固件（LVGL 触摸屏、相机 / 音乐 / TF 卡 / 邮件 / U 盘模式 / 副屏 / 外接模块）、C2 履带车固件（UART1 配网 + UDP 3333 + 网页遥控 + 500ms 看门狗）、Windows 上位机（API 用量反推 + 硬件监控 + 串口推送）。此时**没有 HTTP 控制桥**，S3 只能本地触摸屏操作，`/api/*` 尚不存在，也没有版本号宏 |
| **v1.1.0** | 2026-11-12 | `71940f4`（含 `0696963` / `a46aab1` / `3eefbdf`；本地 tag `v1.1.0`） | ① **HTTP 控制桥**（`0696963`）：新增 `main/app/app_web.c`，`esp_http_server` 起在 80 端口，13 条 `/api/*` 路由（整机状态 / 取景快照 / 拍照 / 相册 / 音乐 / 灯板 / 模块 / 相机滤镜 / 履带车矢量），让微信小程序与浏览器可远程控制相机。② **深空霓虹换肤**（`a46aab1`）：`ui_theme.h` 统一主题色板、取景页覆盖层改全透明，10 个 UI 文件编译通过。③ **`POST /api/tank`**（`3eefbdf`）：履带车矢量 x/y 取 -100..100，带 900ms 失控看门狗。④ 新增固件版本宏：`firmware` 改回报发版版本号、编译时间戳移到 `build`（S3 `/api/status`；C2 `/status` 同步新增 `firmware` 字段）。⑤ **接口文档对齐**：`app_web.c` 头注释补 `/api/tank`，并与小程序 `utils/ecam.js` / `utils/docs.js` / `README.md` 三处同步 |
| **v1.2.0** | 2026-11-13 | `4484187` | **上位机动作 → 下位机屏幕跟随**。`app_web.c` 新增 `ui_focus()`：`POST /api/capture`、`POST /api/camera?action=start` → 取景页；`POST /api/music` 任意 action → 播放器页；`POST /api/module?id=1\|2` → 灯板 / 履带车页。三条边界：`GET` 一律不切（上位机每秒轮询，切了屏幕会被牵着走）、`/api/led` 与 `/api/tank` 这类 100ms 级高频 `POST` 不切（模块页与取景页互斥，切走会停相机、反过来打断上位机画面）、屏幕上停在设置 / 工作模式时不抢。切页在响应发出之后做，当时新增 `ui_goto_wait(page, 200)`——`ui_goto()` 内部是 `lvgl_port_lock(0)` 试锁，从 httpd 任务调用时约一半会静默失败（**v1.3.0 起该函数已改为 `ui_goto_deferred()`，见下一行**）。C2 侧代码未变，仅随版本线抬版本号 |
| **v1.3.0** | 2026-11-13 | `4765e40`（+ 文档补记 `0fea928` / `88ac473`） | **触摸手感修复**。① 触摸采样 30ms → 10ms：面板没接触摸中断脚，`esp_lcd_touch` 只能靠 LVGL 的读定时器轮询，30ms 一拍时一次快速轻点（20~30ms）会整拍落在空隙里被丢掉；10ms 与 FT5x06 自己 100Hz 的报点率对齐，一次读 31 字节在 400kHz 下约 1ms。② 拖动门限 `scroll_limit` 10 → 18px：LVGL 在按下后累计位移超过门限就进入拖动并立刻发 `LV_EVENT_PRESS_LOST`，按钮的 `CLICKED` 永远不来，2.4 寸屏上手指落下那点滚动很容易超过 10px。③ LVGL 任务优先级 4 → 6：触摸读回调就在该任务里跑，原来低于 httpd(5)、持平音频解码(4)，手机轮询取帧时直接被压住。④ `GET /api/frame.jpg` 改为先缩到 QVGA 再编码（像素 1/4、耗时约 1/4），原来对 VGA 原帧 q90 软编码要几百毫秒且整段在 httpd 任务里。⑤ 屏幕跟随改用新增的 `ui_goto_deferred()`：只持锁投递，页面由 LVGL 任务自己重建，不再让 httpd 任务拿着 LVGL 锁建几百个控件。C2 侧代码未变，仅随版本线抬号 |

| **v1.3.1** | 2026-11-13 | `8a7ea8a`（+ 文档补记） | **修 HTTP 431「header fields are too long」**。上位机（微信小程序）点任何按钮都报这个错：ESP-IDF httpd 的请求头上限 `CONFIG_HTTPD_MAX_REQ_HDR_LEN` 默认只有 **512 字节**，而小程序请求头（User-Agent / Referer / X-WECHAT-*）常到 700~1200 字节，超了 httpd 直接回 431 并断开，业务接口一个都进不去。IDF 5.x 里这个上限是**编译期 Kconfig**，不是 `httpd_config_t` 的运行期字段，所以改在 `sdkconfig` 的 `CONFIG_HTTPD_MAX_REQ_HDR_LEN=2048`（`sdkconfig.defaults` 同步兜底，7 个 socket × 2KB ≈ 14KB 堆，S3 上可忽略）。**该配置已于 `12f5964` 一并固化提交**——本仓库把 `sdkconfig` 纳入版本管理，此前 2048 只存在于工作区，checkout 后会退回 512、手机端 431 立刻复现。C2 侧代码未变，仅跟随版本线抬号 |

| **v1.3.4** | 2026-11-20 | `4e03fa6`（本地 tag `v1.3.4`，未 push） | **音乐底噪改进：PCM 送 I2S 前加一阶 DC 阻断高通**。用户实测「部分音乐有底噪」。先按代码逐条排查并**排除了所有常见嫌疑**：DMA 供给不足（v1.3.2 前的供给统计已证明 DMA 一直喂饱）、电平过载削顶（默认音量 50 → BSP 46/93 ≈ −23dB，余量充足）、I2S 16bit 数据被当 32bit 读（`esp_codec_dev_open(bits=16)` 会把 slot 重配成 16bit，实测 `set_drv_fs` 传入的 `slot_bits` 就是 `bits_per_sample`）、音量寄存器被 close 清零（v1.3.2 已修）、采样率切换时钟分频（v1.3.3 已加回读校验）。真因落在 **ES8311 的 DAC 侧没有硬件高通**（`es8311_reg.h` 里只有 ADC 侧有 HPF：DAC 侧是 mute/volume/offset/DRC/ramprate），而 MP3 解码出的 PCM 可能带直流偏移（编码器残留、量化不对称、素材本身带偏置），直流经 DAC 与功放后让喇叭膜片一直偏离中位 —— 听感上是一层底噪加低频「噗噗」声，音乐越安静越明显，还占掉喇叭的动态余量。修法：`app_audio.c` 新增一阶高通 `y[n] = x[n] - x[n-1] + R·y[n-1]`，直流增益正好为 0，截止 20Hz（人耳听阈以下，不损失任何可闻内容）。用 **Q15 定点**（`R_q15 = round((1 − 2π·fc/fs)·32768)`），与 Helix 定点解码器保持一致，不在 core 1 上引入浮点开销；系数按当前采样率重算（`R = 1 − 2π·fc/fs`），切歌与 seek 时重置滤波器状态，避免上一段残留造成开头「啪」声。位置在 `mono_to_stereo` **之后**（滤波器按立体声两路处理，单声道未铺开时声道数对不上）、频谱抽头**之前**（灯反映喇叭真正在放的东西）。**② 曲目列表不随 TF 卡新增歌曲更新**：上位机 `GET /api/music` 默认返回固件**缓存**的曲目表，只有曲目数为 0 或显式带 `refresh=1` 时才重新扫卡 —— 所以往卡里新拷的歌曲，在上位机列表里永远看不到。小程序侧改为切标签 / 下拉刷新 / `onShow` 三处都带 `refresh=1`，并用响应里的 `count` 同步「N 首」；固件侧给曲目表加**互斥锁** —— `s_names` 以前是「httpd 任务扫卡重写」与「音频任务读表拼路径」并发无锁访问，上位机播放中点一次刷新就可能读到半写的文件名，表现为切歌失败或某首播不出来。新增 `app_audio_track_name_copy()` 取名字快照，`app_web.c` / `page_music.c` / `page_mod_led.c` 的读表处全部改用它。ESP-IDF 5.1.7 编译通过；烧录与实测由用户在 VSCode + COM15 完成。C2 侧代码未变，仅跟随版本线抬号 |

| **v1.3.2** | 2026-11-14 | `f4f42a2`（+ 文档补记） | **修「上位机点播放没反应」**。症状：小程序音乐标签里曲目列表能正常列出（`GET /api/music` 现场扫 TF 卡），但点播放/暂停/上一首/下一首一律没反应，接口回 `{"ok":false,"error":"ESP_ERR_INVALID_STATE"}`。根因：音频解码任务**只有设备屏幕的「音乐」页才会启动**（`ui/page_music.c` 里调 `app_audio_init()`），上位机直接从网页下发播放动作时命令队列 `s_cmd_q` 还是 NULL，`send_cmd()` 只能回 `ESP_ERR_INVALID_STATE`；后面那句 `ui_focus(UI_PAGE_MUSIC)` 切屏是异步的（页面由 LVGL 任务重建），救不了这一次调用。修法：`h_music_ctl` 先幂等地 `app_audio_init()`（任务已在就直接返回），曲目数为 0 时补扫一次；播放类动作前若相机在跑则先停相机（相机与音频抢内部 DMA RAM，与设备屏幕进音乐页的行为一致，之后上位机再取景时 `/api/frame.jpg` 的 `ensure_camera()` 会自动拉回来）。实测：play / next / prev / volume / seek / toggle 全部正常，position 与 duration 正常推进。C2 侧代码未变，仅跟随版本线抬号 |

| **v1.3.3** | 2026-11-19 | `6df5de1`（本地 tag `v1.3.3`，未 push） | **修 WS2812 氛围灯两个实测问题 + 色环位置**。① **红绿反向**：WS2812B 的线序是 **GRB 不是 RGB**，`app_led2812.c` 原来三个 `render_*` 直接按 R/G/B 写发送缓冲，于是红色的值进了绿的通道。现在统一走新增的 `rgb_put()` 单点换成 GRB（内部仍按 RGB 语义算 hsv2rgb 与整帧限流，只落地时换序），三个 render 全覆盖。② **手动氛围灯频闪**：RMT 原来走非 DMA 乒乓续灌，`mem_block_symbols` 192 字 = 半场 96 符号 ≈ 125µs，一帧 1536 符号要被 TX_THRESH 中断续 ~16 次；core 1 上 httpd 编 JPEG（几百 ms）、LVGL 重绘会压住中断，半场发完没数据续就输出空闲低电平——那正是 WS2812 的复位条件，后半段灯珠把剩下的字节当新一帧从头收，静态纯色灯看着就频闪。改为 RMT **DMA 模式**（`with_dma=true`，`mem_block_symbols`=整帧 1536 符号，`intr_priority=2`），一次 transmit 交给 GDMA 连续输出，不再依赖中断续灌；`rmt_tx_wait_all_done` 同步等完成，栈缓冲安全。③ 手动面板色轮从贴卡片左边右移 40px（内容区 304、内边距 8，右移到 x∈[40,134]，与右侧亮度滑条 [228,248] 不挤）。ESP-IDF 5.1.7 编译通过，未烧录（暂由用户自行验证）。C2 侧代码未变，仅跟随版本线抬号 |

> 「基线」列写的是该版本对应的提交（v1.1.0 一行另列出构成它的三个功能提交）。tag 已补齐 `v1.0.0`（`ad2c4cd`）/ `v1.1.0`（`71940f4`）/ `v1.2.0`（`4484187`）/ `v1.3.0`（`4765e40`）/ `v1.3.1`（`8a7ea8a`）/ `v1.3.2`（`f4f42a2`），并与全部提交一并推到 `origin/main`（2026-11-16）。v1.3.3（`6df5de1`）/ v1.3.4（`4e03fa6`）为本地 tag，**尚未 push**。
> C2 的 UART 握手 `#ok v1 tank` 里的 `v1` 是**链路协议版本**，不是本表的发版版本，不要跟着改。
> 本版本线只覆盖本仓库。微信小程序 `R_rcbot_app` 与光剑仓库 `E_saber02` 各有独立版本线，版本号互不对齐；改串口行协议或 `/api/*` 契约时，仍按「两侧固件 + 各自 README + 小程序接口文档」同步的约定执行。
