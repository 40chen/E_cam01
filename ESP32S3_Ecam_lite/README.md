# ESP32S3_Ecam_lite

立创·实战派 ESP32-S3（LCKFB-SZPI-ESP32-S3-VA）固件的相机特化分支。保留相机、氛围灯、WiFi、邮件和相册；提供 **MJPEG + PCM 双流 AVI 录制（带声音）**、WiFi 图传与控制、BLE 兜底配网与控制；移除 MP3、U 盘、副屏、履带车、IMU 自动翻转等整机形态功能。

分支：`ecam-lite`（从 `main` 的 v1.3.6 分出）。

## 保留 / 移除

| 保留 | 移除 |
| --- | --- |
| GC0308 取景、VGA 拍照（JPEG 存 `/sdcard/PHOTO`） | MP3 播放、快门声、GB2312 中文字库 |
| **MJPEG + PCM AVI 录制**（QVGA 320x240 / 10fps / 16kHz 单声道音轨） | U 盘模式、PC 副屏 |
| WS2812 8x8 氛围灯：Manual + Test | 氛围灯 Spectrum（依赖音乐解码 PCM 和 FFT） |
| WiFi 扫描 / 配置 / 状态、SNTP 对时 | 履带车模块、二维码、IMU 自动翻转 |
| **精简 HTTP 桥**（图传 / 状态 / 控制 / 拍照 / 录像 / 灯） | HTTP 桥里的音乐 / 履带车 / 模块接口 |
| **BLE 兜底配网 + 控制**（Nordic UART，不做图传） | TinyUSB、qrcode 依赖 |
| SMTP 邮件（465 隐式 TLS）、照片附件、测试邮件 | Helix MP3 解码器 |
| ES7210 板载麦克风采集（仅录像时工作） | BSP 里的音频输出初始化 |
| 相册：缩略图、大图、邮件、批量删除 | — |
| 设置：Network / Mail / Storage / Reset | 设置里的 Sound / Display 分组 |

## 目录

```
ESP32S3_Ecam_lite/
  main/
    app_main.c              启动编排
    app/                    存储、相机、视频、麦克风、WiFi、邮件、设置、氛围灯、
                            HTTP 桥、BLE 兜底、控制命令分发
    ui/                     LVGL 页面（主菜单、相机、相册、设置、氛围灯）
    firmware_version.h
  components/lckfb_bsp/     板级支持（音频相关代码已删）
  assets/                   启动页 logo
  tools/                    启动页图片转 C 数组脚本
  hardware/                 原理图
```

## 构建与烧录

使用 ESP-IDF 5.1.7（和完整版一致）：

```bash
idf.py set-target esp32s3
idf.py build
idf.py -p COMx flash monitor
```

> ⚠️ 工程在 OneDrive 同步盘下。搬动目录后必须**全新构建**（删掉 `build/`），不要贪图增量编译——旧 `CMakeCache.txt` 里的绝对路径和 ninja 时间戳会编出混版本的固件，表现为卡在启动阶段反复重启。详见完整版 README 的“构建目录与 OneDrive 同步”一节。

`dependencies.lock` 已按精简后的 `main/idf_component.yml` 重新生成并提交，只锁 esp32-camera / LVGL / esp_lvgl_port / LCD touch / esp_jpeg 五个组件。

## UI 逻辑（运动相机风格）

开机启动页结束后**直接进入取景页**，不再先进九宫格菜单，逻辑参照 DJI Action 一类运动相机：

- 顶部状态栏压缩到 24px：左侧 `MENU` 进入主菜单；中间显示当前模式（`PHOTO VGA` / `VIDEO QVGA/10`）或录制红点 + `REC mm:ss` 时间码；右侧三个快捷入口依次是氛围灯、相册、设置。
- `PHOTO` / `VIDEO` 切换竖排在**右侧边缘**，不再占底部整行；按钮半透明，平时只露出小块边缘。
- 底部控制区压缩到 60px：中间一个快门，左右两个极小的 `B&W` / `Neg` 滤镜药丸；中间画面基本不被遮挡。
- `PHOTO` 模式快门为白色，点一下拍照；`VIDEO` 模式快门变红，点一下开始录制，再点一下停止。录制期间模式切换会置灰，顶部走红点和时间码。
- Boot 键（GPIO0）跟随当前模式：照片模式拍照，视频模式切换录制，按住仍只触发一次。
- 主菜单保留为 2x2（Camera / Ambient / Photos / Settings），从左上角 `MENU` 进入，作为快捷入口之外的完整导航。

## 拍照与录制

- **拍照**：取景页大快门或 Boot 键（GPIO0），按住只拍一张。传感器全程 VGA(640x480)，预览在软件里 2x2 抽成 QVGA，照片存 `/sdcard/PHOTO/IMG_*.jpg`。
- **录制**：切到 `VIDEO` 模式后点大快门开始 / 再点一次停止。视频每帧从预览缓冲抽成 QVGA 后软编码成 JPEG，音频由 ES7210 板载麦克风采集为 16kHz/16bit/单声道 PCM；两者作为 AVI 的两个流写入 `/sdcard/VIDEO/VID_*.avi`。停止时回填真实帧率、两流长度和 `idx1` 索引，掉帧也不会让播放时长失真。
- **上限**：视频+音频索引合计 3600 块（约 3 分钟 @10fps）；TF 卡剩余空间低于 256KB 时自动停止。录满或空间不足会自动收尾并写完整索引。
- **并发**：录制期间不能再按快门（会提示先停止录制），避免两条 JPEG 编码路径抢同一把锁。离开取景页会自动停止并等待文件写完。

为什么视频是 QVGA 而不是 VGA：软编码 640x480 一帧要几百毫秒，会直接把 LVGL 触摸采样压住；320x240 的像素数是 1/4，编码时间约 1/4，而屏幕本身也只有 320x240，画面细节没有损失。

## 氛围灯

进 **Ambient** 页自动开灯，离开页面不熄灯，底部 **Turn off light** 才真正关灯并把 GPIO10 还给输入上拉态。

- **Manual**：色轮调色相 + 竖条调亮度（0~100）。
- **Test**：按 WS2812 串行顺序逐颗点亮，100ms 一颗，用于查灯珠顺序。

RMT 沿用完整版的 DMA 整帧发送和 GRB 线序；刷新降到 20fps、任务优先级降到 2，低于相机预览任务（3）和 LVGL（6），录制时主动让路。

## HTTP 桥（上位机）

为了让 R_rcbot 上位机重新连上，lite 分支加回了一个**精简 HTTP 桥**（`app/app_web.c`），只保留相机链路需要的接口：

- `GET /api/status`：状态。为兼容上位机的 `ecam.normalize()`，`music` / `module` 返回占位字段。
- `GET /api/frame.jpg`：QVGA 单帧 JPEG（复用 `app_camera_preview_jpeg`）。
- `POST /api/capture`、相册 `GET /api/photos`、`GET /api/photo?name=`。
- `POST /api/camera`（滤镜）、`GET/POST /api/led`、`GET/POST /api/video`（开始/停止录制）。
- `POST /api/control`：下发和 BLE 完全相同的 JSON 命令（WiFi 配网、拍照、录像、灯、图传开关），因此 WiFi 也能完整控制。
- 没有音乐 / 履带车 / 模块 / U 盘接口。LED 的 `effect=1` 在上位机老 UI 里是频谱，lite 会按 Test 处理。
- `/api/status` 返回 `features` 能力表，上位机据此灰显不支持的按钮。

地址填相机 IP 即可，上位机会自动补 `:80`；设备端不再有“连不上”的问题。

## BLE 兜底（配网 + 控制，不做图传）

NimBLE Nordic UART Service（设备名 `ECAM-A1`），JSON 行协议：

- `{"t":"wifi","cmd":"scan|join|status|forget"}`：配网与 IP 回报；
- `{"t":"status"}`：状态 + `features` 能力表；
- `{"t":"cam","cmd":"capture|record|effect"}`、`{"t":"led","cmd":"set"}`、`{"t":"stream","cmd":"on|off"}`：控制。

**只在没 WiFi 时工作**：开机若无已保存网络则广播；配网成功拿到 IP 后主动断开 BLE 并停止广播，掉网后自动恢复广播。BLE 永不传 JPEG 帧，图传只走 WiFi。

## WiFi 与邮件

设置页应保持和完整版一致：Network 扫 AP、软键盘输密码、Status 实时状态、失败可重连；Mail 按 From 域名自动补 SMTP 服务器，只支持 465 隐式 TLS。相册大图页的 **Email** 把照片作为附件发出（流式 base64，单封上限 18MB）。

视频文件不会出现在相册里，也没有板载播放器；把 TF 卡插到电脑上即可播放 `.avi`（VLC / PotPlayer 均可）。

## 版本

`main/firmware_version.h` 中为 `v1.1.0-lite`。本分支独立版本号，不与完整版 `v1.3.x` 或履带车固件跟随。
