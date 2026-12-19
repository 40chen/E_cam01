# ESP32S3_Ecam_lite

立创·实战派 ESP32-S3（LCKFB-SZPI-ESP32-S3-VA）的运动相机风格精简固件。开发过程、设计取舍和未完成需求见 [`PROJECT_ARCHIVE.md`](PROJECT_ARCHIVE.md)。

## 硬件配置

### 核心

| 项目 | 规格 |
| --- | --- |
| 主控 | ESP32-S3，双核 240MHz |
| Flash | 16MB（运行配置 QIO 80MHz） |
| PSRAM | 8MB Octal（运行配置 80MHz） |
| 分区 | `nvs` 24KB + `phy_init` 4KB + `factory` 4MB（`partitions.csv`） |
| 无线 | WiFi 2.4GHz STA + BLE（NimBLE） |
| USB / 串口 | 单个 Type-C 经 CH334F 分给 CH340K（UART0，日志与烧录）和 ESP32-S3 原生 USB（本分支未使用） |
| 控制台 | UART0（GPIO43/44），115200 8N1 |

### 显示与交互

| 项目 | 规格 |
| --- | --- |
| 屏幕 | 320x240 SPI TFT（ST7789 类），LVGL 8.3 |
| LCD 引脚 | MOSI GPIO40、CLK GPIO41、DC GPIO39、背光 GPIO42；片选由 PCA9557 bit0 控制 |
| 触摸 | FT5x06 电容触摸，走 I2C（SDA GPIO1 / SCL GPIO2） |
| 按键 | Boot 键 GPIO0（拍照 / 录像切换） |
| IO 扩展 | PCA9557 @0x19：bit0 LCD_CS，bit1 PA_EN（功放使能），bit2 DVP_PWDN（摄像头掉电） |
| 模块口 | GPIO10 / GPIO11（本分支 GPIO10 由 WS2812 占用，GPIO11 空闲） |

### 相机与存储

| 项目 | 规格 |
| --- | --- |
| 摄像头 | GC0308，DVP 8bit，原生 VGA 640x480，无硬件 JPEG 编码 |
| 相机引脚 | XCLK GPIO5、PCLK GPIO7、VSYNC GPIO3、HREF GPIO46、D0~D7 GPIO16/18/8/17/15/6/4/9 |
| 摄像头电源 | PCA9557 bit2（DVP_PWDN）控制 |
| TF 卡 | SDMMC 1-bit 高速 40MHz，FAT32，挂载点 `/sdcard` |
| TF 引脚 | CLK GPIO47、CMD GPIO48、DAT0 GPIO21 |
| 照片目录 | `/sdcard/PHOTO`（`IMG_*.jpg`） |
| 视频目录 | `/sdcard/VIDEO`（`VID_*.avi`） |

### 音频

| 项目 | 规格 |
| --- | --- |
| 扬声器链路 | ES8311 DAC → 板载功放（PCA9557 bit1 使能），仅用于快门声 |
| 麦克风链路 | ES7210 ADC + 板载麦克风，仅录像时采集音轨 |
| I2S | 两路芯片共用 I2S_NUM_1，分时复用：拍照用 TX，录像用 RX |
| 音频引脚 | MCLK GPIO38、BCLK GPIO14、WS GPIO13、DOUT GPIO45、DIN GPIO12 |
| I2C 地址 | ES8311 @0x18，PCA9557 @0x19（与触摸 / 摄像头 SCCB 共用 I2C0） |
| 默认格式 | 16kHz / 16bit；快门声为立体声 PCM，录像音轨为单声道 PCM |

### 氛围灯

| 项目 | 规格 |
| --- | --- |
| 灯板 | WS2812 8x8（64 颗），GRB 线序 |
| 数据脚 | DIN GPIO10，RMT DMA 整帧发送 |

原理图见 `hardware/SCH_ESP32-S3-V1_0_1_2026-09-14.pdf`。

## 功能说明

- **拍照**：VGA 640x480 JPEG，存入 `/sdcard/PHOTO/IMG_*.jpg`；支持 `B&W` / `Neg` 滤镜（传感器寄存器直出，预览与照片一致）。
- **录像**：QVGA 320x240、目标 12fps（JPEG quality 60）的 MJPEG 视频 + 16kHz/16bit 单声道 PCM 音轨，封装为标准 AVI，存入 `/sdcard/VIDEO/VID_*.avi`，无音轨以外编码；停止时回填真实帧率、两流长度和 `idx1` 索引。上限 3600 个索引块，TF 卡剩余空间低于 256KB 自动收尾。JPEG 编码与写卡在独立任务里执行，录制期间本机预览不冻结。
- **快门声**：拍照时由 ES8311 播放 flash 内置 PCM（约 415ms）；设置页可开关、可调音量并试听。录像占用麦克风期间不播放。
- **取景**：传感器全程 VGA，预览在软件内 2x2 抽样到 QVGA 显示，目标 15fps；拍照编码、录像编码都不占用预览任务。
- **氛围灯**：Manual 色轮调色相 + 亮度 0~100；Test 按灯珠顺序逐颗点亮；刷新 20fps，低于相机预览优先级。
- **WiFi**：设置页扫描 AP、软键盘输入密码、连接、状态刷新、忘记网络；联网后 SNTP 对时，文件名用北京时间。
- **邮件**：SMTP 465 隐式 TLS，按发件人域名自动补服务器；相册大图页可把照片作为附件发送（单封上限 18MB）；设置页可发测试邮件。
- **相册**：三列缩略图，支持大图、删除、批量选择与邮件附件；照片与录像混排，录像用摄像机图标占位（AVI 无法在设备解码，点选后提示用邮件或读卡导出）。
- **设置**：Network / Mail / Sound / Storage / Reset 五组。
- **HTTP 桥（给 R_rcbot 上位机）**：`GET /api/status`（含 `features` 能力表）、`GET /api/frame.jpg`、`POST /api/capture`、`GET /api/photos`、`GET /api/photo?name=`、`POST /api/camera`、`GET/POST /api/led`、`GET/POST /api/video`、`POST /api/control`。图传可远程开关，关闭后不再编码 JPEG。
- **BLE 兜底**：设备名 `ECAM-A1`，Nordic UART Service，JSON 行协议；用于 WiFi 配网、状态回报和控制命令，**不传图像**。只在没有 WiFi 连接时广播，配网成功拿到 IP 后主动断开并停止广播，掉网后自动恢复。
- **WiFi 控制**：`POST /api/control` 与 BLE 共用同一套命令分发（配网、拍照、录像、灯、图传开关）。

## 使用说明

### 开机与取景

1. 上电后显示启动页，随后直接进入取景页。
2. 顶栏（34px）：左侧菜单按钮进入 2x2 主菜单（Camera / Ambient / Photos / Settings）；旁边显示 `PHOTO VGA` 或 `VIDEO QVGA/10`，录制时变为红点 + `REC mm:ss`；右侧依次是氛围灯、相册、设置快捷入口（38×30 图标按钮）。
3. 右侧边缘竖排两个大图标按钮（50×42）：图片图标切换照片，摄像机图标切换录像；录制期间置灰不可切换。
4. 底部中间是 50px 圆形快门，两侧是 58×32 的 `B&W` / `Neg` 滤镜按钮。

### 拍照

- 在 `PHOTO` 模式下点底部白色快门，或短按 Boot 键（GPIO0）。
- 拍照时只做取帧（拷贝到 PSRAM 槽位）就恢复快门，VGA JPEG 编码与写卡在后台任务完成，可以马上拍下一张（最多同时排队两张）；保存完成后屏幕提示文件名。
- 拍照时会播快门声；可在 **Settings → SOUND** 关闭或调节音量（拖动滑条松手试听）。

### 录像

1. 点右侧 `VIDEO` 切换模式，快门变红。
2. 点红色快门或短按 Boot 键开始录制，屏幕出现 `REC mm:ss` 时间码并提示 Recording。
3. 再点一次快门 / Boot 键停止，提示 Saving video...，完成后提示 Video saved。
4. 录像带声音：视频 320x240 目标 12fps，音频 16kHz 单声道。录制期间不能拍照；离开取景页会自动停止并保存。
5. 录像会作为摄像机图标出现在相册里，点选即可在设备上回放（MJPEG 逐帧解码，带 16kHz PCM 音轨）；顶栏可暂停/继续、返回。老录像没有音轨时会静音播放并提示。仍可用邮件发出或在电脑用 VLC / PotPlayer 播放 `/sdcard/VIDEO/VID_*.avi`。

### 氛围灯 / 相册 / 设置

- 顶栏氛围灯图标或主菜单 **Ambient** 进入；离开页面不熄灯，点页面底部 **Turn off light** 关闭。
- 顶栏相册图标或主菜单 **Photos** 进入相册；点照片缩略图看大图，大图页可发送邮件或删除；点摄像机图标的录像条目进入机内播放器，可播放/暂停，带音轨时从 ES8311 喇叭出声。
- 顶栏齿轮或主菜单 **Settings** 进入设置：先配置 WiFi，再按需配置邮箱。

### 上位机（R_rcbot）

- 手机与相机接入同一 WiFi，在 R_rcbot 填相机 IP（默认自动补 `:80`）。
- 相机页支持拍照、开始/停止录制、图传开/关、滤镜和氛围灯。
- 上位机读取 `/api/status` 的 `features`，对不支持的按钮灰显不可点。
- 无 WiFi 时用 BLE 搜索 `ECAM-A1` 连接，可下发配网和控制命令；配网成功后 BLE 会自动断开，这是正常行为。

### 编译与烧录

使用 **ESP-IDF 5.1.7**（不要与 5.3.x 混用）：

```bash
idf.py set-target esp32s3
idf.py build
idf.py -p COMx flash monitor
```

Windows 上若 `export.ps1` 找不到默认 Python 环境，先设置：

```powershell
$env:IDF_PYTHON_ENV_PATH = "C:\Espressif\python_env\idf5.1_py3.11_env"
. "C:\Espressif\frameworks\esp-idf-v5.1.7\export.ps1"
idf.py build
```

工程位于 OneDrive 同步目录，搬动目录后请删除 `build/` 全量重建，避免旧路径缓存编出混版本固件。
