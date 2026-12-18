# ESP32S3_Ecam_lite 项目档案

> 记录开发过程、设计取舍、未完成需求与已知风险。硬件配置、功能说明和日常使用请看 [`README.md`](README.md)。

## 1. 项目概览

| 项目 | 内容 |
| --- | --- |
| 工程目录 | `ESP32S3_Ecam_lite/` |
| 分支 | `ecam-lite`（从 `main` 的 `1fc506a` / v1.3.6 分出） |
| 当前版本 | `v1.2.0-lite` |
| 目标平台 | 立创·实战派 ESP32-S3（LCKFB-SZPI-ESP32-S3-VA） |
| 工具链 | ESP-IDF 5.1.7 |
| 定位 | 把音频播放、U 盘、副屏、履带车、IMU、频谱灯等整机功能移出，把 Flash / PSRAM / 内部 RAM / CPU 让给相机取景与音视频录制，并保留 WiFi / 邮件 / 氛围灯 |

## 2. 开发过程

### 2026-12-17：分支与 v1.0.0-lite

1. 从 `main`（v1.3.6，`1fc506a`）创建 `ecam-lite` 分支，把 `ESP32S3_Ecam/` 的受控文件复制为 `ESP32S3_Ecam_lite/`。
2. 删除的功能模块：
   - `app_audio`、`app_sound`、`app_usbmsc`、`app_pcmon`、`app_module`、`app_tank`、`app_imu`、`app_web`、`app_ble`（后补）
   - `page_music`、`page_mod_tank`、`page_modules`、`page_workmode`、`page_pcmon`、`ui_usbmsc`
   - `font_cjk_20`（GB2312 中文字库）、`shutter_sound`（后补回）
   - `dependencies.lock` 重新生成，移除 Helix MP3、TinyUSB、qrcode 依赖
3. 重写核心模块：
   - `app_camera.c/h`：保留 VGA 拍照与 QVGA 预览；移除 HTTP 预览接口（后在 v1.1.0 恢复）
   - `app_storage.c/h`：去掉 `/sdcard/MUSIC`，增加 `/sdcard/VIDEO`、`app_storage_free_bytes()` 等
   - `app_led2812.c/h`：只保留 Manual / Test，移除 Spectrum 与 FFT；刷新降至 20fps，任务优先级降到 2
   - 新增 `app_video.c/h`：单流 MJPEG AVI 录制
   - `page_camera.c` 重写为运动相机风格：开机直接取景，底部 PHOTO/VIDEO 切换 + 大快门，Boot 键跟随当前模式
4. 提交 `532791f feat(lite): 新增运动相机风格精简固件分支`。

### 2026-12-18 上午：UI 压缩与构建问题

5. 按大疆 Nano 布局把 `PHOTO` / `VIDEO` 切换移到右侧边缘竖排，压缩顶栏（30→24px）、底栏（92→60px）、快门（56→46px）和滤镜按钮（52x24→38x18），降低覆盖层透明度。
6. 用户遇到编译报错：`bootloader` 的 CMake source 路径与缓存不一致。根因是 build 缓存由 IDF 5.1.7 生成，却用 5.3.2 编译。处理方式：恢复被 5.3.2 改写的 `sdkconfig` / `dependencies.lock`，固定用 5.1.7 重新 configure；**未删除 build 目录**。此后本分支统一使用 IDF 5.1.7。
7. 提交 `e8c567d ui(lite): 压缩取景覆盖层并将模式切换移至右侧`。

### 2026-12-18 下午：控制链路与录音（v1.1.0-lite）

8. 需求变化：
   - R_rcbot 上位机填相机 IP 连不上 → 精简版删掉了整条 HTTP 桥
   - 要求 WiFi 也能控制，不只做图传
   - 蓝牙直连不做图传；配网成功后 BLE 应断开，只在没网时工作
   - 录像需要带声音
   - 上位机增加录制按钮和图传开关，并按固件能力灰显不可用功能
9. 固件改动：
   - 新增 `app_web.c/h`：精简 HTTP 桥，只保留相机 / 灯 / 录像 / 相册等接口；`app_camera_preview_jpeg()` 恢复
   - 新增 `app_control.c/h`：BLE 与 WiFi `POST /api/control` 共用的命令分发
   - 新增 `app_ble.c/h`：NimBLE Nordic UART Service，设备名 `ECAM-A1`，只做配网与控制，不传图；联网后断开并停广播，掉网后恢复
   - 新增 `app_mic.c/h`：ES7210 + I2S RX，16kHz / 16bit / 单声道采集
   - `app_video.c` 改为 MJPG 视频 + PCM 音频双流 AVI：新增音频流头、`01wb` 块、`idx1` 混排索引，停止时回填真实帧率与两流长度
   - `app_camera.c` 取帧任务在没有 UI 回调时也会产出 QVGA 缓冲供录像使用（支持 HTTP/BLE 远程录制）
   - `/api/status` 与 BLE `status` 返回 `features` 能力表（photo / video / audio / stream / led / music / tank / module / streamOn）
   - 版本升到 `v1.1.0-lite`
10. 上位机改动（`O:\OneDrive\ERDCX\Ai_design\R_rcbot`，非 git 仓库）：
    - `utils/ecam.js` 解析 `features`，新增录像、图传开关、控制命令封装
    - `pages/cam/*` 增加录制 / 停止录制、图传开 / 关按钮；不支持的 tab 与按钮按能力表灰显禁用
    - `node --check` 语法检查通过
11. 提交 `f3a8753 feat(lite): 加回 HTTP/WiFi 控制、BLE 兜底配网与带音轨录制`。

### 2026-12-18 晚：恢复快门声与项目文档（v1.2.0-lite）

12. 用户提出"快门声不能保留吗"。结论：可以保留，且资源代价很小（PCM 约 26KB 常驻 flash，播放任务临时占用 4KB DMA 缓冲）。
13. 实现方式——**快门声与录像麦克风时分复用 I2S_NUM_1**，不尝试全双工：
    - 从完整版恢复 BSP 的 ES8311 音频输出代码（`bsp_audio_init/deinit/set_fs/write/volume_*`），恢复 `esp_codec_dev` 对 BSP 的依赖
    - 恢复 `shutter_sound.c/h`（定稿 Raw 音色，26544 字节立体声 16bit PCM）、源素材 `assets/clear-camera-shutter-sound.mp3` 和生成脚本 `tools/gen_shutter_sound.py`
    - 新增 `app_sound.c/h`：快门声播放、开关、音量（默认 60）、`app_sound_release_hw()`；用互斥锁串行化播放与释放
    - `app_video_start()` 在 `app_mic_start()` 前调用 `app_sound_release_hw()` 释放 ES8311/I2S TX，把 I2S 交给 ES7210；`app_sound_play_pcm()` 检测到麦克风活动时直接返回不播
    - `page_camera.c` 拍照时在独立任务播放快门声（优先级 6）
    - 设置页恢复 `SOUND` 分组：Shutter Sound 开关 + Volume 滑条（松手试听），仅存 RAM
    - 版本升到 `v1.2.0-lite`
14. 文档整理：README 只保留硬件配置 / 功能说明 / 使用说明；开发过程、设计取舍和未完成需求移到本档案。

## 3. 关键设计决策

| 主题 | 决策 | 原因 |
| --- | --- | --- |
| 为什么删掉 HTTP 又加回 | v1.0.0 删除全部 HTTP 桥；v1.1.0 加回精简版 | R_rcbot 上位机依赖 `/api/*` 连接相机，完全删除会导致上位机无法使用；精简版只保留相机链路，不搬回音乐 / 履带车 / 模块接口 |
| 控制通道分层 | WiFi HTTP 为主；BLE 兜底只做配网与控制 | 用户明确 BLE 不做图传；BLE 与 WiFi 共用 `app_control.c` 避免两份命令逻辑分叉 |
| BLE 生命周期 | 联网后主动断开并停广播，掉网后恢复 | 用户要求"配网之后 BLE 就可以断开，没网的时候才用 BLE"，同时降低 2.4G 共存干扰与功耗 |
| 录像规格 | QVGA 320x240、目标 10fps、JPEG 质量约 65、16kHz 单声道 PCM | GC0308 无硬件编码，软编码 VGA 一帧需几百毫秒会压住 LVGL；QVGA 像素数为 1/4，与屏幕分辨率一致 |
| AVI 收尾 | 停止时回填真实帧率、帧数、两流长度和 `idx1` | 软编码 + SD 写入可能掉帧，固定 10fps 头会导致播放时长失真 |
| 拍照定格 | 冻结预览最后一帧 1 秒，不重新读卡解码 | 省掉读 JPEG + 解码 + 153KB PSRAM，且与照片画面一致 |
| 音频总线 | ES8311（快门声）与 ES7210（麦克风）分时复用 I2S_NUM_1 | 全双工需要统一 slot 配置，而完整版只验证过 ES8311 单向播放，ES7210 从未在硬件上跑通；分时复用几乎零风险且不需要额外引脚 |
| 频谱灯 | 移除 | 依赖音乐解码 PCM 与 FFT；用户接受用 Manual + Test 替代 |
| 中文字库 | 移除 | 界面文案全英文；唯一的中文文件名场景（音乐页）已移除，省约 530KB flash |
| 上位机兼容 | `/api/status` 保留 `music` / `module` 占位对象，并新增 `features` | 老版 `ecam.normalize()` 直接读取这些字段，缺字段会报错；能力表用于新 UI 灰显 |

## 4. 已实现功能

- 取景：GC0308 VGA 采集，软件 2x2 抽样 QVGA 预览，目标 15fps；B&W / Neg 滤镜
- 拍照：VGA JPEG 存 `/sdcard/PHOTO/IMG_*.jpg`；屏幕快门 / Boot 键 / HTTP `POST /api/capture` / BLE `cam capture`
- 录像：带音轨 MJPEG AVI 存 `/sdcard/VIDEO/VID_*.avi`；屏幕快门 / Boot 键 / HTTP `POST /api/video` / HTTP/BLE `cam record`
- 快门声：ES8311 播放内置 PCM；设置页开关 + 音量 + 试听
- 氛围灯：WS2812 8x8 手动调色 / 亮度、逐颗测试；HTTP `/api/led` 与 BLE `led set`
- WiFi：扫描、连接、状态、忘记、SNTP 对时
- 邮件：SMTP 465 隐式 TLS、自动补服务器、照片附件、测试邮件
- 相册：缩略图 / 大图 / 删除 / 批量选择 / 邮件附件
- 精简 HTTP 桥：状态、图传、拍照、相册、滤镜、灯、录像、统一控制
- BLE 兜底：Nordic UART、配网、状态、控制、能力表
- 设置：Network / Mail / Sound / Storage / Reset

## 5. 未完成 / 未实现需求

### 待真机验证（代码已编译通过，但未烧录实测）

- [ ] **录像音画同步与帧率实测**：ES7210 在完整版从未启用过，lite 中首次接入；耳麦是否实际焊接、增益 30dB 是否合适、录制是否稳定 10fps、音画是否同步都需要烧录后确认。若掉帧明显，可降到 8fps 或降低 JPEG 质量。
- [ ] **快门声真机播放**：ES8311 播放在完整版验证过，但 lite 中与录像录音切换（释放 / 重新初始化 I2S）后的首次播放和连续拍照是否正常仍需实测。
- [ ] **BLE 配网全流程**：未在 R_rcbot 真机上验证扫描、连接、下发凭据、IP 回报、联网后断开、掉网恢复广播。
- [ ] **HTTP 桥与 R_rcbot 联调**：新 `/api/video`、`/api/control`、`features` 灰显逻辑未真机联调。
- [ ] 录像中通过 HTTP/BLE 发起拍照的互斥行为未验证。

### 明确未做 / 延后的功能

- [ ] **视频相册与板载回放**：视频不出现在相册中，也没有板载播放器；只能把 TF 卡插到电脑播放。
- [ ] **录像中拍照**：当前互斥（提示先停止录制），不支持抓拍帧。
- [ ] **快门声 / 音量持久化**：目前仅保存内存，掉电回默认（开 / 60）。完整版也未落盘。
- [ ] **设置项持久化**：设置页无其他新增持久化项；LED 手动颜色/亮度同样不跨重启保存。
- [ ] **频谱氛围灯替代方案**："画面亮度律动"曾作为可选项提出，未实现。
- [ ] **BLE 图传**：按需求明确不做，只走 WiFi。
- [ ] **BLE OTA / WiFi OTA 固件升级**：未实现。
- [ ] **BLE 配网专用二维码 / 引导页**：当前通过设置页或 R_rcbot BLE 下发完成配网。
- [ ] **录像自动分段**：单段上限 3600 索引块（约 3 分钟），超限自动结束，不自动续录新文件。
- [ ] **录像码率 / 质量自适应**：帧率、JPEG 质量固定配置，未根据剩余空间或 CPU 负载动态调整。
- [ ] **音频采样率 / 双声道 / 回声消除**：固定 16kHz 单声道；录像时喇叭不播放任何提示音。
- [ ] **视频邮件附件**：邮件附件只支持相册里的照片，视频不能通过邮件发送。
- [ ] **蓝牙/WiFi 并发压测、长时间录制稳定性、低电量保护**（本板未接电量计）。
- [ ] **上位机 R_rcbot 改动未入库**：`R_rcbot` 目录不是 git 仓库，`utils/ecam.js` 与 `pages/cam/*` 的改动只在本地磁盘。
- [ ] **完整版与 lite 的共享代码合并策略**：两套工程目前各自维护，没有抽出公共组件。

## 6. 已知问题与注意事项

- **编译必须用 ESP-IDF 5.1.7**：混用 5.3.x 会导致 bootloader 的 CMake 缓存 source 路径不一致而失败；若误用需恢复 `sdkconfig` / `dependencies.lock` 并用 5.1.7 reconfigure。
- **Windows Python 环境**：`export.ps1` 默认查找的 Python 版本可能与本机不一致，构建前设置 `IDF_PYTHON_ENV_PATH=C:\Espressif\python_env\idf5.1_py3.11_env`。
- **OneDrive 同步目录**：搬动目录后必须删除 `build/` 全量重建，避免旧绝对路径与时间戳导致固件版本混入或启动异常。
- **`sdkconfig.defaults` 只能写 ASCII**：kconfgen 在中文 Windows 下用 GBK 解码，非 ASCII 注释会导致配置解析失败（历史已踩坑）。
- **mbedTLS 必须关闭硬件 MPI**：QQ 邮箱换用 4096-bit RSA 证书后硬件 MPI 验签错误，关闭后走软件实现；TLS 缓冲分配到 PSRAM。
- **内存账**：固件约 2.17MB，应用分区剩余约 48%；PSRAM 8MB 中相机 VGA 双缓冲占大头；内部 DMA RAM 较紧，快门声分块 4KB 拷贝而不是整段复制。
- **HTTP 头长度**：微信小程序请求头常见 700~1200 字节，`CONFIG_HTTPD_MAX_REQ_HDR_LEN=2048`，否则 httpd 返回 431。
- **录像文件系统**：录像过程中拔出 TF 卡或断电会导致 AVI 未收尾（无索引），文件可能不可播放；应在屏幕提示保存完成后再拔卡。
- **上位机 `features.music/module` 为 false**：这是 lite 的真实能力，不是故障；`/api/status` 仍返回空的 `music` / `module` 占位对象仅为兼容旧版解析。

## 7. 构建与验证记录

- 工具链：ESP-IDF 5.1.7（`C:\Espressif\frameworks\esp-idf-v5.1.7`），Python 3.11 环境（`C:\Espressif\python_env\idf5.1_py3.11_env`）
- 关键构建命令：

```powershell
$env:IDF_PYTHON_ENV_PATH = "C:\Espressif\python_env\idf5.1_py3.11_env"
. "C:\Espressif\frameworks\esp-idf-v5.1.7\export.ps1"
python "C:\Espressif\frameworks\esp-idf-v5.1.7\tools\idf.py" -C "O:\OneDrive\ERDCX\Hybrid_architecture\VS_ESP_IDF\E_cam01\ESP32S3_Ecam_lite" build
```

- 固件大小演进：
  - v1.0.0-lite：约 1.83MB
  - v1.1.0-lite：约 2.14MB
  - v1.2.0-lite（恢复快门声）：约 2.17MB（`0x213260`，应用分区剩余 48%）
- 对照组：完整版 `ESP32S3_Ecam` 构建产物约 2.91MB
- 已验证项：固定 IDF 5.1.7 下编译通过；R_rcbot 改动通过 `node --check`
- 未验证项：见第 5 节"待真机验证"

## 8. 提交记录

| 提交 | 日期 | 说明 |
| --- | --- | --- |
| `1fc506a` | 2026-11-20 | 完整版 main：v1.3.6 黑胶大图界面音质修复 |
| `532791f` | 2026-12-17 | feat(lite): 新增运动相机风格精简固件分支（v1.0.0-lite） |
| `e8c567d` | 2026-12-18 | ui(lite): 压缩取景覆盖层并将模式切换移至右侧 |
| `f3a8753` | 2026-12-18 | feat(lite): 加回 HTTP/WiFi 控制、BLE 兜底配网与带音轨录制（v1.1.0-lite） |
| 本次改动 | 2026-12-18 | 恢复 ES8311 快门声与 Sound 设置组；整理 README 与本档案（v1.2.0-lite） |

## 9. 关键文件索引

| 文件 | 职责 |
| --- | --- |
| `main/app_main.c` | 启动编排：背光、NVS、I2C、PCA9557、显示、UI、TF、设置、WiFi、BLE、HTTP |
| `main/app/app_camera.c/h` | 相机初始化、预览取帧任务、拍照、滤镜、HTTP 单帧预览 |
| `main/app/app_video.c/h` | 双流 AVI 录制、索引与收尾 |
| `main/app/app_mic.c/h` | ES7210 麦克风采集 |
| `main/app/app_sound.c/h` | ES8311 快门声播放、开关、音量、释放 I2S |
| `main/app/shutter_sound.c/h` | 快门声 PCM 数据（由 `tools/gen_shutter_sound.py` 生成） |
| `main/app/app_web.c/h` | 精简 HTTP 桥 |
| `main/app/app_control.c/h` | BLE / WiFi 共用命令分发与能力表 |
| `main/app/app_ble.c/h` | NimBLE 兜底配网与控制 |
| `main/app/app_led2812.c/h` | WS2812 氛围灯 |
| `main/app/app_storage.c/h` | TF 卡挂载与目录管理 |
| `main/app/app_wifi.c/h`、`app_mail.c/h`、`app_settings.c/h` | 网络、邮件、NVS 配置 |
| `main/ui/page_camera.c` | 运动相机风格取景页 |
| `main/ui/page_settings.c` | 设置页（Network / Mail / Sound / Storage / Reset） |
| `main/ui/page_photos.c` | 相册页 |
| `main/ui/page_mod_led.c` | 氛围灯控制页 |
| `components/lckfb_bsp/` | 板级支持（I2C、LCD、触摸、TF、相机、ES8311 音频输出） |
