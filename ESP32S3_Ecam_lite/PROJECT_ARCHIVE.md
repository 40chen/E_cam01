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


## 2026-12-18 取景页触控/图标调整、预览冻结修复

- 用户要求：编译只在明确要求时执行；Photo/Video 模式按钮改用图片图标；放大过小控件；修复本机画面卡死；解释为何做不到行车记录仪的 30fps。
- 取景页：右侧模式切换改为 50x42 图标按钮（`LV_SYMBOL_IMAGE` / `LV_SYMBOL_VIDEO`），顶栏 34px、按钮 38x30、滤镜 58x32、快门 50px，全部加大触控目标。
- 冻结根因与修复：
  - 旧方案录制时在预览任务里同步做 JPEG 编码 + SD 写入，且拍照/录像编码持有取帧锁，预览任务整段被挡；现拆出 `cam_record` 独立任务（核心 1，优先级 4），预览任务只做取帧、缩放、交帧，通过 `s_record_buf` + 任务通知交接。
  - 去掉取帧互斥锁，改用 esp32-camera 自带队列（`esp_camera_fb_get` / `fb_return`），编码由 `s_enc_lock` 单独串行化。
  - LVGL 任务固定到核心 0，预览/录像固定在核心 1；`CONFIG_FREERTOS_HZ` 100 → 1000，避免 100Hz 下 `pdMS_TO_TICKS(1)` 归零导致 LVGL 轮询空转抢占低优先级任务。
  - 摄像头任务优先级为 `configMAX_PRIORITIES-2` 且绑定核心 0，LVGL 放核心 0 仍可被其短暂抢占，但不影响核心 1 的预览/录像。
- 帧率现状与上限：ESP32-S3 无硬件 JPEG/H.264 编码器，GC0308 最高 VGA，软件 JPEG + LVGL 全屏刷新 + 40MHz PSRAM 共享带宽决定 QVGA 录像 10fps 已接近上限；30fps 需要硬件编码方案，非当前硬件可及。
- 注意：本轮改动尚未编译（按用户要求等待指令）。

## 2026-12-18 资源优化（80MHz 存储总线、TF 高速、录像调参）

用户要求做除两处之外的资源优化：PSRAM 80MHz（1）、Flash QIO 80MHz（2）、sensor 输出 QVGA（3）、画质/帧率调参（5）、TF 卡 40MHz（7）；不动 SPIRAM 代码搬移（4）和 WiFi 占用（6）。

- 1. `sdkconfig` / `sdkconfig.defaults`：PSRAM Octal 40MHz → 80MHz（`CONFIG_SPIRAM_SPEED_80M=y`，`CONFIG_SPIRAM_SPEED=80`）。
- 2. 同上：Flash DIO 40MHz → QIO 80MHz（`CONFIG_ESPTOOLPY_FLASHMODE_QIO=y`、`CONFIG_ESPTOOLPY_FLASHFREQ_80M=y`、`CONFIG_ESPTOOLPY_FLASHFREQ="80m"`；`ESPTOOLPY_FLASHMODE` 字符串保持 `"dio"` 是 IDF 5.1 对 QIO 的 Kconfig 默认写法）。
  - 注意：`sdkconfig.defaults` 记录 2026-09-25 曾在 PSRAM 80M 下 `esp_psram_init` 崩溃，怀疑 flash 边缘。若烧录后无法启动或随机重启，三项一起回退：`SPIRAM_SPEED_40M` + `FLASHMODE_DIO` + `FLASHFREQ_40M`。
- 3. **未实施**。核实 `managed_components/espressif__esp32-camera/driver/cam_hal.c:428`：每帧实际长度必须严格等于 `fb_size`（init 时按 `frame_size` 定死），不等就丢帧且缓冲永久占用（`app_camera.c` 文件头也记录了此坑）。让 sensor 输出 QVGA 就必须按 QVGA 重初始化相机，拍照 VGA 需 deinit/init 往返（每次拍照约 1 秒黑屏中断，还要停预览任务），体验与风险不划算。维持全程 VGA + 软件 2x2 抽样。
- 5. 录像调参：`VIDEO_JPEG_QUALITY` 70 → 60，`VIDEO_INTERVAL_MS` 100 → 83（目标 12fps），`APP_VIDEO_FPS` 10 → 12，`APP_VIDEO_MAX_FRAMES` 1800 → 2160；实际帧率仍以停止时 AVI 回填为准。
- 7. `lckfb_bsp.c` 的 `sdcard_config()`：`host->max_freq_khz = SDMMC_FREQ_HIGHSPEED`（20MHz → 40MHz）；老卡若不支持，改回 `SDMMC_FREQ_DEFAULT`。
- README 硬件配置表与录像说明同步更新。
- 注意：本轮改动尚未编译（按用户要求等待指令），也未经真机验证。

## 2026-12-18 首次烧录验证：黑屏 / 图传关不掉 / BLE 注册失败

真机启动日志（COM16）确认 **PSRAM 80MHz 与 Flash QIO 80MHz 正常**（bootloader: QIO 80MHz，esp_psram: Speed 80MHz，PSRAM memory test OK，WiFi 正常），黑屏不是频率问题。

1. **黑屏根因**：`page_camera: camera start failed: ESP_ERR_NO_MEM`（camera ready 后 1ms）。相机 init 在内部分配完 DMA 缓冲后，内部 RAM 只够建一个 4KB 任务（旧版只有 preview 一路任务所以能起）；本轮新增 `cam_record` 4096 任务，先建的这一路 `xTaskCreatePinnedToCore` 失败 → `app_camera_start()` 返回 NO_MEM → 取景页无画面。
   - 修复：`app_camera.c` 的 `record_task` 改用 `xTaskCreatePinnedToCoreWithCaps(..., MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)`，4KB 栈放 PSRAM（TCB 仍由 IDF 从内部 RAM 分配，约 100B）；退出改用 `vTaskDeleteWithCaps(NULL)` 释放，否则每次进出取景页泄漏 4KB。`preview_task` 保持原来的内部栈方式不动（旧版验证可行）。
   - 增加 `internal heap free/largest` 日志，便于下次核对内部 RAM 余量。
2. **上位机图传关不掉 / 录像接口不可用**：`app_web.c` 路由表 11 条，但 IDF 5.1 的 `HTTPD_DEFAULT_CONFIG()` 默认 `max_uri_handlers = 8`（这是 httpd_config_t 字段，不是 Kconfig，不存在 `CONFIG_HTTPD_MAX_URI_HANDLERS`）。第 9 条起注册失败（`ESP_ERR_HTTPD_HANDLERS_FULL`）：`/api/video` 两条和 `/api/control` 全被丢弃；上位机点"关图传"发 `POST /api/control` 得 404 → 开关又弹回"图传开"。
   - 修复：`app_web_start()` 设 `cfg.max_uri_handlers = 16`。
3. **BLE GATT 注册失败**：日志 `ble_lite: GATT register failed: 3`，3 = `BLE_HS_EINVAL`。NimBLE `ble_gatts_count_cfg()` 要求每个 characteristic 的 `access_cb` 非空，而 TX 特征（只做 notify）传了 NULL。
   - 修复：`app_ble.c` 增加空回调 `gatt_tx_access()` 并挂到 TX 特征上。
- 以上修改待重新编译烧录验证；仍未提交。

## 2026-12-18 二次真机日志：相机 DMA 缓冲申请失败

日志：`cam_hal: Allocating 614400 Byte frame buffer in PSRAM` ×2 之后
`cam_dma_config(548): DMA buffer 15360 Byte malloc failed, the current largest free block:13824 Byte` → `esp_camera_init failed: ESP_FAIL` → 取景页黑屏。

- 根因：BLE 的 GATT 注册修好后 NimBLE 真正启动，内部 RAM 被进一步占用，最大连续块只剩 13824B；相机当前是 `PSRAM DMA mode disabled`，需要在内部 RAM 申请 15360B 连续 DMA 缓冲，差 1.5KB 失败。相机帧缓冲/预览缩放、PSRAM/Flash 80M 均正常。
- 修复 1：`lckfb_bsp.c` 的 LVGL 显示配置改为 `buff_dma = false, buff_spiram = true`，两块 320×20×2=12.8KB 的绘制缓冲挪到 80MHz PSRAM，释放 25.6KB 内部 RAM（ESP32-S3 SPI LCD DMA 可直接读 PSRAM）。
- 修复 2（余量）：`CONFIG_CAMERA_DMA_BUFFER_SIZE_MAX` 16384 → 12288（`sdkconfig` 与 `sdkconfig.defaults`），DMA 内部缓冲由 15360B 降为 11520B（3 个 3840B half buffer），即使内部碎片化也有余量。
- 修复 3（诊断）：`app_camera_start()` 在 `bsp_camera_init()` 前打印 `internal heap before camera init: free/largest`。
- 待重新编译烧录验证；仍未提交。

## 2026-12-18 三次真机日志：LVGL 缓冲放 PSRAM 导致 SPI 发送失败

日志：相机 init 成功（`internal heap before camera init` 未见失败），随后出现 `cam_hal: EV-EOF-OVF`、`lcd_panel.io.spi: panel_io_spi_tx_color(391): spi transmit (queue) color failed`；WiFi 连上后 LVGL 任务把 CPU0 拖到 `task_wdt` 超时（LVGL task 卡在 flush 重试/不释放），`camera: internal heap free=19555 largest=7680 before task create`。

- 根因：SPI LCD 面板的 DMA 发送缓冲必须在内部 RAM；把 LVGL 绘制缓冲改到 PSRAM（`buff_spiram=true`）后 `spi_device_queue_trans` 直接拒绝，屏幕不再刷新，LVGL flush 卡死 → 看门狗。ESP32-S3 的 SPI LCD 并非所有路径都能从 PSRAM DMA。
- 修复 1：`lckfb_bsp.c` 恢复 `buff_dma=true, buff_spiram=false`。
- 修复 2：`lckfb_bsp.h` 的 `BSP_LCD_DRAW_BUF_HEIGHT` 20 → 10（双缓冲 25.6KB → 12.8KB 内部 RAM，省 12.8KB）；刷新分块更多但单次更短。
- 修复 3：`sdkconfig` / `sdkconfig.defaults` 设 `CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y`（旧别名 `CONFIG_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y`），NimBLE host 堆分配（msys/ATT/GATT 等，约 10~15KB）挪到 PSRAM，BLE 控制器自己的 DMA 内存仍走 internal 接口不受影响。
- 修复 4：`CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL` 2048 → 1024，小于 1KB 才强制内部，其余默认 malloc 可落 PSRAM，进一步减内部碎片。
- 仍保留 `CONFIG_CAMERA_DMA_BUFFER_SIZE_MAX=12288`（DMA 内部缓冲 11520B）。
- 待重新编译烧录验证；仍未提交。

## 2026-12-18 四次真机日志：启动成功，但 ble_wifi 栈溢出重启

日志确认：PSRAM 80M / Flash QIO 80M 正常；`camera: internal heap before camera init: free=60023 largest=28672`，相机 init 成功（`camera ready`，`internal heap free=43055 largest=21504 before task create`）；BLE 广播正常、HTTP bridge 正常、WiFi 连上。

- 崩溃：WiFi 连上后 `ble_wifi_watch_task` 调用 `ble_gap_adv_stop()` 时 `***ERROR*** A stack overflow in task ble_wifi has been detected`，随后重启循环（`Saved PC: spinlock_acquire / xPortEnterCriticalTimeout`）。
- 根因：`app_ble.c` 里 `ble_wifi_watch_task` 只给了 2048 字节栈，NimBLE GAP/HCI 调用链放不下；之前这个任务没走到 stop_advertising（BLE 没启动成功）所以没暴露。
- 修复 1：`app_ble.c` 中 `ble_wifi_watch_task` 栈 2048 → 4096，并 `xTaskCreatePinnedToCore(..., 0)` 固定 core0（优先级 3 低于 LVGL 6）。
- 修复 2：`CONFIG_CAMERA_DMA_BUFFER_SIZE_MAX` 12288 → 16384 恢复（内部 RAM 已因 NimBLE host 挪到 PSRAM 多出约 16KB+，free 60KB / largest 28672 足够 15360 连续块）；12288 虽能跑但 3 行半缓冲太小，开机立刻出现一次 `cam_hal: EV-EOF-OVF`。
- 待重新编译烧录验证；仍未提交。

## 2026-12-18 五次真机日志：录像启动失败，ES7210 写寄存器全部 NACK

日志：开机与快门声正常（`sound: played 26544/26544 bytes @ 16000 Hz`，`audio ready (ES8311)`），但开始录像时
`I2C_If: Fail to write to dev 40` ×9 → `ES7210: Write register fail` / `Open fail` → `mic: ES7210 codec new failed` → `video: mic start failed`，每 5s 重试并留下 0 帧空 AVI。

- 根因 1：`app_mic.c` 的 `i2c_cfg.addr = ES7210_CODEC_DEFAULT_ADDR >> 1`。IDF 5.1 下 esp_codec_dev 走 legacy i2c 驱动，`addr` 是 8 位地址直接传给 `i2c_master_write_byte()`（ES8311 传 `ES8311_CODEC_DEFAULT_ADDR = 0x30` 不移位）。ES7210 的宏本来就是 0x80（8 位），多右移一位变 0x40（7 位 0x20），总线上没有这个器件，所有写寄存器全部 NACK。
- 根因 2（顺带）：ES7210 驱动在 `es7210_set_fs()` 里配成 `ES_I2S_NORMAL`（标准 Philips I2S），而 `app_mic.c` I2S RX 用的是 `I2S_STD_MSB_SLOT_DEFAULT_CONFIG`（左对齐），即使 codec 能打开也会整体错 1 bit。改为 `I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG`。
- 修复 3：`app_video.c` 的 `avi_finalize_locked()` 在 0 帧且 0 字节音频时删除空 AVI 并打印 `empty video discarded`，不再在 TF 卡里留一堆 0 帧文件。
- 待重新编译烧录验证；仍未提交。

## 2026-12-19 六次真机日志：录像仍失败（dev 80 NACK），首次之后快门失效

日志（WiFi / SNTP / ES8311 全部正常，`sound: played 26544/26544 bytes`，`ES8311 时钟寄存器校验通过（7 个全部符合预期）`）：
- 录像两次尝试仍 `I2C_If: Fail to write to dev 80` ×10 → `ES7210: Write register fail` / `Open fail` → `mic: ES7210 codec new failed` → `video: mic start failed: ESP_FAIL` → `empty video discarded` → `page_camera: video start failed`。
- 唯一一次成功拍照：`camera: saved /sdcard/PHOTO/IMG_20261219_091859.jpg (62723 bytes)`。

**关键判断（推翻 12-18 的部分结论）**：
1. `dev 40` → `dev 80` 证明 12-18 的"多右移一位"修复**已生效**——现在确实按 8 位 0x80 发到总线。核组件源码 `managed_components/espressif__esp_codec_dev/platform/audio_codec_ctrl_i2c.c`：legacy 分支 `i2c_master_write_byte(cmd, i2c_ctrl->addr, 1)` 直接把 addr 当 8 位地址字节发送；日志能走到 `ES7210 codec new failed` 而非 `codec interface create failed`，证明走的是 legacy 分支（未传 bus_handle），写法正确。
2. 同一条 I2C（I2C_NUM_0）上 ES8311 时钟寄存器 7/7 校验通过 → **总线本身正常**。0x80 仍全部 NACK，说明总线上 `0x80`（7 位 0x40）位置没有器件应答。ES7210 地址由 ADDR 引脚决定：接 GND 写地址 0x80，接 VDD 写地址 0x82。故要么 ADDR 接高在 0x82，要么芯片未焊 / 未供电——这正是档案早期"ES7210 从未在硬件跑通、耳麦是否焊接待确认"担心的兑现。**这不是软件能靠改地址写法解决的**。
- 修复 1（诊断手段）：`app_mic.c` 新增 `mic_i2c_probe()`，上电时用 legacy I2C API 依次探测 0x80 / 0x82，选真正 ACK 的地址；两个都不应答则明确打印 `ES7210 no ACK at 0x80/0x82 - check solder / power / ADDR pin` 并 `goto fail`。一次烧录即可分辨"地址错"还是"硬件没焊"，不用再靠猜地址反复烧。
- 修复 2（快门状态机）：日志里没有第二次拍照记录，"只有首次能拍"是代码审查推断而非日志直证。代码里的确凿单点故障是 `s_capturing` 复位只挂在 `lv_async_call(capture_done_async)` 上，回调一旦丢失，`trigger_capture()` 的 `if (s_capturing || app_video_is_active()) return` 会永久挡住后续快门。改成 `capture_task()` 完成即置 `s_capture_done`，UI 回调与 `status_timer_cb`（200ms）双路复位并都清标志（两条都在 LVGL 任务上下文，无竞态）；`page_camera_destroy()` 同步清零。
- 备注：录像失败链路 `app_video_request_stop() → app_video_service() → avi_finalize_locked()` 已确认会清 `s_active`，不会因残留 active 挡住快门；I2S / LVGL 优先级布局也排除（LVGL prio6/core0 高于 capture prio5/core0）。
- **下一步依赖**：需重新编译烧录，看新打印的 `ES7210 ACK at 0x80` / `at 0x82` / `no ACK` 三选一。若 `no ACK` → 硬件问题（焊接 / 供电 / ADDR），软件无解，需查板。若 ACK 且录像仍失败 → 再抓 ES7210 初始化后的日志。
- 待重新编译烧录验证；仍未提交。

## 2026-12-19 第七次真机日志：探测命中 0x82，三个体验问题定位并修复（已编译通过）

日志（用户烧录了第六次的改动后实测）：
- `mic: ES7210 at 0x82 (ADDR high), use it` → `mic started: ES7210 16000 Hz mono` → `video: recording -> VID_20261219_093106.avi (video+audio)`：**双地址探测修复生效，硬件 ES7210 的 ADDR 接高，实际地址 0x82，录像链路打通**。12-18/12-19 前六次的"地址 NACK"问题到此闭环——不是没焊，是 ADDR 引脚接高、地址猜错。
- 照片拍成两张：`IMG_20261219_093100.jpg (54000 bytes)` 与 `IMG_20261219_093137.jpg (43341 bytes)`；录像存成 `VID_20261219_093106.avi (162 frames, 23296 ms)`。**功能本身没坏**，用户报的三个症状是收尾/状态机的体验缺陷。
- 遗留：`video saved ... 0 audio bytes`——ES7210 能被配置（收尾时 `i2s_channel_disable: channel has not been enabled yet` 提示 I2S 通道状态异常），但整个 23 秒采集到 0 字节 PCM。见下方待办，本轮未动音频采集逻辑。

**三个症状的根因与修复（均已编译通过）**：
1. **录像"无法立即停止"**：`app_video_service()` 旧版先调 `app_mic_stop()`（`esp_codec_dev_delete` + `i2s disable` 会阻塞）再 `avi_finalize_locked()`，音频拆卸卡住就把文件收尾拖住；且 `preview_task` 旧版只在 `!s_record_busy` 时才调 service，软编码一慢（frame2jpg 把帧率从 12fps 拖到约 7fps）就把停止请求压在后面。修法：① service 改为**先 AVI 收尾（置 s_active=false）再拆音频**，文件落盘/UI 反馈不再等音频；② `preview_task` **每轮都调 service**（内部自判 stop_req/active，收尾与编码共用 s_lock 不并发写坏）；③ 新增 `app_video_stop_requested()`，收到停止后**不再往 record_task 送新帧**，让 s_record_busy 尽快清零。并发安全：finalize 置 s_active=false 后，mic 任务写音轨被 `app_video_write_audio()` 丢弃、编码任务写帧被拒，不会写坏已关闭的文件。
2. **"首次拍照后再按快门无法拍照"**：`trigger_capture()` 在 `s_capturing || app_video_is_active()` 时**静默 return**，真机表现就是"按了没反应"；且上一轮的双路复位有隐患——`capture_done_async` 与 `status_timer_cb` 都会清 s_capturing，慢一拍的异步回调可能把后一次正在进行的拍照状态提前清掉。修法：① 忙时给 toast（`Stop recording first` / `Saving, please wait`），不再静默吞按键；② `capture_done_async` **只弹提示、不碰状态**，状态复位统一交给 status_timer 依据 s_capture_done 单点完成。
3. **"相册里没有录像文件"**：`page_photos.c` 旧版只 `app_storage_list(APP_PHOTO_DIR, ".jpg")`，录像在 `/sdcard/VIDEO/*.avi` 根本没列。修法：同一网格同时扫 PHOTO 的 .jpg 与 VIDEO 的 .avi（共用 MAX_PHOTOS 上限，录像 VID_ 前缀字典序排在照片前），录像格用 `LV_SYMBOL_VIDEO` 图标占位（AVI 解不了缩略图，jpeg_load 必然失败）；点录像不进 viewer（会空白）而是提示用邮件/读卡导出；删除按 is_video 选目录；批量邮件含录像时用 `application/octet-stream` 而非写死 image/jpeg。

**编译坑**：`page_photos.c` 注释里写 `来自 VIDEO/*.avi`，其中 `/*` 被编译器当成嵌套注释起始，`-Werror=comment` 直接报错。改为 `VIDEO 目录的 avi` 措辞后通过。以后 C 注释里避免出现 `/*`。

**编译验证**：用 `C:/Espressif` 的 IDF v5.1.7 + py3.11 虚拟环境，`idf.py build` 通过（`Project build complete`，bin 0x214720，app 分区 48% 空闲）。注意 `export.ps1` 默认找不存在的 py3.13 环境会报警告，需先设 `$env:PYTHON` 指向 py3.11 再 source。

**待办（未做）**：录像 `0 audio bytes`——ES7210 在 0x82 能被 codec 初始化并 unmute，但采集任务 23 秒没读到 PCM；收尾时 `i2s_channel_disable: channel has not been enabled yet` 提示 I2S RX 通道状态异常（可能 `esp_codec_dev_delete` 已关通道、app_mic_stop 又关一次，或 mic1/mic2 选型与板上实际接线不符）。下轮抓录像中段的日志再定。

**未提交、未升版**：用户本轮只给了日志、未要求提交；按项目硬约定改动已先进档案。

## 2026-12-19 第八次真机日志：音轨 0 字节定位，录像看门狗修复，机内回放落地

用户日志：`ES7210 at 0x82` 探测命中、codec open 成功、`mic started`，但两段录像分别
`54 frames / 0 audio bytes / 8042 ms`、`97 frames / 0 audio bytes / 13139 ms`；停止时
`i2s_channel_disable: channel has not been enabled yet`；录像中两次 `task_wdt`
`IDLE1 (CPU 1)` 未喂狗、`Tasks currently running: CPU 1: cam_preview`，伴随
`cam_hal: FB-SIZE: 376320/499200 != 614400`。

**根因与修复（已编译通过）**：
1. **0 audio bytes**：`esp_codec_dev_read()` 返回的是 esp_codec_dev 状态码（成功=0），
   不是读取字节数；`managed_components/.../platform/audio_codec_data_i2s.c` 的
   `_i2s_data_read()` 把 `i2s_channel_read()` 的真实 `bytes_read` 丢掉后只返回
   `ESP_CODEC_DEV_OK`。旧 `mic_task` 用 `got > 0` 判断有无数据，于是永远不成立，
   录像全程没有 PCM 落盘。修法：`app_mic.c` 直接调用 `i2s_channel_read(s_rx, ...)` 拿真实
   字节数；codec dev 只负责 ES7210 寄存器配置。连续 1 秒无数据才打一次警告，避免刷屏。
2. **重复 disable 警告**：`esp_codec_dev_close()` 内部已通过 `data_if->enable(false)` 关过
   I2S RX，`app_mic_stop()` 又调一次 `i2s_channel_disable()`。修法：正常停止路径只
   `i2s_del_channel()`，不再重复 disable。
3. **IDLE1 看门狗**：`preview_task` 的固定节拍实现在 `next <= now`（处理耗时超过帧间隔）
   时既不 delay 也不重置节拍，而编码任务 `cam_record` 也在 core 1；两者持续跑满高优先级，
   IDLE1 完全没机会喂狗。修法：落后时 `next = now; vTaskDelay(1)`，强制让出 1 tick。
   `FB-SIZE` 不匹配仍在日志中出现但录像继续保存，暂按传感器偶发短帧观察，不做盲改。

**新增机内回放（带声音）**：
- `app/app_video_play.c/.h`：解析 AVI 的 `avih` / `movi` / `idx1`，按 `00dc` 帧软解 MJPEG，
  双 RGB565 缓冲（QVGA 共约 307KB PSRAM）交替交给 UI；索引上限 8192 条（约 128KB）；
  音轨 `01wb` 按帧比例投到 16 深队列，独立音频任务阻塞写 I2S。
- `app_sound_stream_open/write/close`：连续 PCM 流，复用 I2S_NUM_1 + ES8311 TX；
  16kHz mono 逐样本复制成 stereo 才能过 `bsp_audio_set_fs()` 的 16bit/2ch 约束；
  打开/关闭各打一条日志，供真机核对 I2S 切换。正在录像（ES7210 RX 占用）时 open 返回
  `ESP_ERR_INVALID_STATE`，回放退化为静音，不与麦克风抢硬件。
- `page_photos.c`：点录像不再弹"用邮件导出"，改为打开播放器覆盖层：首帧即显示，
  顶栏有返回 / 文件名 / 播放-暂停按钮；回放期间停掉相册缩略图定时器，退出后续解。
  老文件没有音轨时提示 `No audio track in this video` 并静音播放。
- 资源：PSRAM 增量约 0.44MB（两帧 307KB + 索引 128KB + 任务栈），内部 RAM 基本不动；
  视频按 AVI 记录的实际帧间隔（约 83ms）节拍播放，软解约 20–40ms/帧。

**编译验证**：IDF v5.1.7 + py3.11 环境 `idf.py build` 通过，`Project build complete`，
bin `0x216260`（上一版 `0x214720`），app 分区仍 48% 空闲。第一次编译报
`s_audio_fed` 拼写错误（声明是 `s_aud_fed`），已修正后通过。

**真机验证清单（尚未实机跑）**：
- 录像停止日志应不再出现 `i2s_channel_disable: channel has not been enabled yet`；
- 新录像应出现 `video saved: ... (N frames, >0 audio bytes, X ms)`；
- 相册点录像应出现 `video_play: avi 320x240, 83333 us/frame`、
  `video_play: N video frames, M audio chunks (... bytes)`；
- 带声音回放应出现 `sound: audio stream open: 16000 Hz 1ch (I2S1 TX)` 与
  `audio stream closed (I2S1 TX released)`，退出后再拍照/录像应正常重新初始化 ES8311/ES7210；
- 继续观察 `task_wdt IDLE1` 是否消失、`FB-SIZE` 是否仍偶发。

**未提交、未升版**：用户本轮只要求实现与验证，未要求提交；按硬约定先写档案。

## 2026-12-19 第九次真机反馈：回放即重启 / 拍照后要等很久 / 一条截断告警

用户反馈：回放录像就重启；拍照存储时间很长、要等很久才能拍下一张；另附一条被
截断的日志 `W (6847) w...-12500`（开头是 w、结尾是 -12500；工程里 tag 以 w 开头
的只有 wifi 驱动告警，详见文末"未定位项"）。

**1. 回放录像即重启 —— 根因：LVGL 任务栈溢出**
- `app_video_play_start()` 是在 LVGL 任务（`lvgl_cfg.task_stack = 6144`）里同步调用
  的，而 `parse_avi()` 本地 `uint8_t head[4096]`，它内部又调
  `find_movi_and_index()`，后者**再开一个** `uint8_t head[4096]`；嵌套时栈上 8KB+，
  超过 6KB 任务栈 → 栈溢出复位。只要点录像就触发，和视频内容无关。
- 修复：头部扫描窗口改为文件级静态 `s_hdr[1024]`，`parse_header()` 不再自己开数组；
  `find_movi_pos()` 用 `s_hdr` 逐块扫描全文件找 `movi`（保留末 3 字节防跨块），
  `find_movi_and_index()` 直接复用 `s_movi_data`。LVGL 任务栈占用回到常量级。
- 同文件顺手修的三处隐患：
  - **帧游标用错**：`video_task` 找视频帧时用 `s_vid_idx`（已播**帧数**）当 `s_ent`
    起点，混着音频块时会重复解同一帧、跳过后面的帧（因为 `01wb` 多了以后第 k 帧
    的条目下标 ≥ k）。改成独立条目游标 `s_ent_pos`，每帧只前进一次。
  - **播完后的 UAF**：旧代码播完在任务末尾释放两块 RGB565 缓冲并置 `s_active=false`，
    但界面覆盖层还在，`lv_img` 的 `dsc.data` 仍指向已释放 PSRAM。改为两块解码缓冲
    + `s_jpeg_work`(4KB tjpgd 工作区) 常驻 PSRAM，start 时尺寸变了才重分配；播完保留
    最后一帧，下一个视频复用；`page_photos_destroy`/返回键通过 `video_close_viewer()`
    先 `lv_img_set_src(s_vimg, NULL)` 再停任务。
  - **任务清理时序**：`audio_task` 改为 50ms 轮询 `s_stop` 即可退出；`video_task` 用
    `s_audio_task == NULL` 等音频任务真正退出后才关闭 `s_file`/`s_ent`/队列/信号量
    （最多 6s，覆盖 `i2s_channel_write` 1s 超时），避免音频任务在 `app_sound_stream_write`
    阻塞时被 UAF。
- `page_photos.c` 的播放器回调从 `lv_async_call` 改为 `lvgl_port_lock(50)` 里同步
  `lv_img_set_src`：LVGL 8.3 的 `lv_async_call` 内部就是 `lv_timer_create` 改全局定时器
  链表，在非 LVGL 任务（播放任务）里无锁调用会和 LVGL 任务撞车；同时省掉每帧
  `malloc` 消息结构。播放结束/重播图标更新走 `lvgl_port_lock(30)` 同步改。
  `page_camera.c` 的拍照回调同理改为拿 LVGL 锁直接 `show_toast`，不再从非 LVGL
  任务调 `lv_async_call`。播完后再点播放键会重新开始（`s_video_path` 保留路径）。

**2. 拍照存储很久才能拍下一张 —— 根因：快门等整条编码+写卡链**
- 旧 `capture_task` 同步调 `app_camera_capture()`：取帧 → VGA q90 软编码（几百 ms 到
  1s+，且和 LVGL/WiFi/httpd 抢 core 0）→ 扫描目录/生成文件名 → `fopen/fwrite/fclose`
  → 返回后才置 `s_capture_done`，`status_timer_cb` 再等最多 200ms 才恢复快门。
- 修复（`app_camera.c`）：
  - 新增常驻 `cam_save` 任务（core 0 / prio 4 / 6KB 栈放 PSRAM）和两块 614KB PSRAM
    抓拍槽位；新增 `app_camera_capture_async(cb, user)`：只做 `esp_camera_fb_get()`
    + `memcpy` 到槽位就返回（几十到百余 ms），编码、命名、写卡在后台做，完成后回调
    （后台任务上下文，`path` 仅回调期间有效）。两个槽位，最多同时排两张，第三张
    返回 `ESP_ERR_INVALID_STATE`（界面提示 `Saving, please wait`）。
  - `page_camera.c` 快门改走异步接口：抓帧返回即置 `s_capture_done` 恢复快门；
    保存完成由 `capture_saved_cb` 拿 LVGL 锁弹文件名提示；失败弹 `Save failed`。
  - 同步 `app_camera_capture()`（HTTP `POST /api/capture`、BLE `cam capture`）保留，
    同样走共享 `save_jpeg_file()`；同步和异步都用 `s_save_lock` 串行化命名+写卡。
  - 文件名防撞：SNTP 已同步时同秒连拍会 `stat()` 检查并往后借秒（旧版同秒两张会
    互相覆盖）；未同步序号命名仍在锁内扫描目录。
  - `app_camera_stop()` 现在会等 `s_cap_inflight`（`fb_get ~ fb_return` 的计数，同步
    抓拍/异步抓拍/HTTP 预览都会累加）清零再 `bsp_camera_deinit()`，避免退出取景页时
    还有任务卡在 `esp_camera_fb_get()` 里踩到释放后的帧缓冲。
  - 新增耗时日志便于下轮定位瓶颈：
    `capture timing: fb_get=.. ms encode=.. ms write=.. ms (total .. ms)`（同步）和
    `capture timing: encode=.. ms write=.. ms`（异步）。

**3. 未定位项：`W (6847) w...-12500`**
- 该行被截断，只能看到 tag 以 `w` 开头、结尾 `-12500`。本工程 tag 以 w 开头的只有
  `wifi`（`app_wifi.c` 及 IDF WiFi 驱动；其日志格式为 `%c (%d) %s:`）和 `web_lite`
  （无 LOGW）。`-12500` 不是任何 `esp_err_t` 或本项目日志里的数值，倒像是 WiFi 驱动
  TSF/时钟偏移一类的调试数值（或其它被截断的 W 行）。它和回放重启/拍照慢没有直接
  代码关联；下次抓到完整行再判断。

**未编译、未提交、未升版**：按既有约定本轮未主动执行 `idf.py build`，用户明确要求
再编译烧录验证。

## 2026-12-19 真机实测（第十次）：拍照慢的真实根因是 core 0 被 LVGL 占满

用户连上设备后实际烧录测试（工具链 IDF 5.1.7；设备 WiFi `192.168.3.78`，COM15 为
USB-Serial-JTAG 用于烧录，UART0 在 COM16）。临时把 IDF 次控制台（USB-Serial-JTAG）
打开用于抓日志，并把 FreeRTOS 运行统计/LVGL 刷新周期计数器插桩后测得：

1. **同步拍照实测**：`capture timing: fb_get=66 ms encode=4805 ms write=5316 ms
   (total 10264 ms)`；两次 HTTP 拍照均 ~12s。`/api/frame.jpg` ~1.6s，
   `/api/status` 首字节 0.6–1.0s。
2. **录制（core 1，prio 4）对照**：`record timing: encode=110 ms write=20 ms
   (11KB)`，6.5fps 正常 → 编码器和 SD 卡本身都不慢。
3. **FreeRTOS 运行统计**：`LVGL task 60–70%`（core 0）、`cam_task 19%`（core 0）、
   `IDLE0 3–8%`、`IDLE1 79–81%`；httpd（原 core 0、prio 5）只分到几个百分点。
4. **LVGL 刷新插桩**：整屏刷新 65ms、每秒 ~15 次（= 预览 15fps 每次全屏重绘）；
   其中 `draw=1200ms/20帧`、`flush=105ms`，图片本身只占 ~4.5ms/帧，其余 ~40ms
   来自 **24 条 10 行条带**（`BSP_LCD_DRAW_BUF_HEIGHT=10` 双缓冲）每条都重走控件树
   DRAW 事件/样式查找（约 190 次 `lv_obj_redraw`/帧）。
5. **临时把 LVGL 改单缓冲 40 行（6 条）**：`ev_calls` 3780→1000/20帧、LVGL 26–36%、
   `IDLE0` 32%，frame 0.38s、encode 950ms；但 25.6KB DMA 绘制缓冲吃光内部 DMA 池
   （heap 显示 dma 仅 9KB），`sdmmc_*_sectors` 的 512B 弹跳缓冲 `malloc(NO_MEM)` →
   写卡/录像失败。最终采用 **单缓冲 20 行（12 条，12.8KB，和旧双缓冲 10 行同内存）**。

**最终保留的修改（已编译烧录，build Dec 19 2026 11:48:34）**：
- `components/lckfb_bsp`：
  - `BSP_LCD_DRAW_BUF_HEIGHT 10→20`、`double_buffer=false`（同 12.8KB，条带 24→12）；
  - `lvgl_disp->driver->wait_cb = lvgl_wait_cb`（`vTaskDelay(1)`）：LVGL 8 局部刷新
    在 `while(flushing)` 里忙等 SPI DMA，原实现把 LVGL 任务 prio 6 钉在 core 0 空转；
    单缓冲下每次条带等待必须让出 CPU，否则会饿死同核 httpd/IDLE0。
- `main/app/app_web.c`：httpd 改 **core 1 / 优先级 2**（低于预览 3/录像 4/音频 5），
  用 core 1 约 80% 的 IDLE1 时间，不再和 core 0 的 LVGL+cam_task 抢 CPU。
- `main/ui/page_camera.c`：
  - `capture_task` 改 `xTaskCreatePinnedToCoreWithCaps` 到 **core 1 / prio 2 / PSRAM 栈**，
    用完 `vTaskDeleteWithCaps`；只做取帧+拷贝，几十 ms 就交回后台上传槽位；
  - 给 `s_img` 加 `LV_EVENT_COVER_CHECK` 回调：LVGL 8.3.11 的 `lv_img` 把参数
    `lv_cover_check_info_t*` 误当 `lv_area_t*`，导致不透明图片永远报 NOT_COVER；
    数据非空时直接改回 `LV_COVER_RES_COVER`（减少整屏刷新时父容器重绘）。
- `main/app/app_camera.c`：`cam_save` 常驻保存任务已改 core 1 / prio 2 / PSRAM 栈；
  保留 `capture timing`/异步 `capture timing` 两条日志（每张照片一条，不刷屏）；
  临时加的 `record timing`、`http frame timing`、运行统计任务、LVGL 内部周期计数器
  均已删除，`managed_components` 恢复原状；sdkconfig 的 runtime-stats 与次控制台
  临时项全部回退。
- `main/app/app_video_play.c/.h`、`main/ui/page_photos.c`：见第九次段落的栈溢出/游标/
  缓冲区常驻/lvgl 锁同步修改。

**最终真机验证结果**：
- `/api/status` HTTP 0.35s（首字节 0.17s，含 WiFi 省电延迟）；`/api/frame.jpg`
  0.18–0.21s（原来 1.6s）；同步 `POST /api/capture` 0.94–1.07s（原来 11–12s），
  内部计时 `fb_get=12 ms encode=493 ms write=164–187 ms (total 698–754 ms)`，
  照片正常落盘 `/sdcard/PHOTO/IMG_20261219_114945.jpg (63923 bytes)`；
- 录像：清除临时统计任务后内部 DMA 余量恢复，HTTP 连续多次 `POST /api/video?
  action=start/stop` 正常（例：77 frames、`VID_20261219_115118.avi` 落盘后剩余
  空间减少约 1.3MB，0 帧自动删除逻辑不再触发）；
- 机内回放：栈溢出根因消除（`parse_avi` 不再在 LVGL 6KB 栈上开 4KB×2；静态 1KB 头
  缓冲 + `find_movi_pos` 分块扫描），帧游标/UAF/音频退出等待已修；**触屏点相册播放
  这一项需要用户在设备上点一下最终确认**（HTTP 测试脚本里临时加的 `/api/playtest`
  已随最终固件移除）。
- 用户报告的截断告警 `W (6847) w...-12500` 在本次抓取的日志中未复现；之前很可能
  与回放栈溢出踩坏相邻内存或 WiFi 驱动内部噪声有关。

**未提交、未升版**（按项目约定只写档；固件已烧录到设备，COM16 上原来的 `idf.py
monitor` 可继续看 UART0 日志）。
