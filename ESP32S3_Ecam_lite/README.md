# ESP32S3_Ecam_lite

立创·实战派 ESP32-S3（LCKFB-SZPI-ESP32-S3-VA）固件的精简分支。目标是把音频、HTTP、U 盘、副屏、履带车、IMU 自动翻转等功能的 Flash / RAM / CPU 全部让给相机，在保留拍照的前提下增加 **MJPEG AVI 视频录制**，并让取景和录制更跟手。

分支：`ecam-lite`（从 `main` 的 v1.3.6 分出）。

## 保留 / 移除

| 保留 | 移除 |
| --- | --- |
| GC0308 取景、VGA 拍照（JPEG 存 `/sdcard/PHOTO`） | MP3 播放、快门声、GB2312 中文字库 |
| **MJPEG AVI 录制**（QVGA 320x240 / 10fps / 存 `/sdcard/VIDEO`） | HTTP 控制桥、U 盘模式、PC 副屏 |
| WS2812 8x8 氛围灯：Manual + Test | 氛围灯 Spectrum（依赖音乐 PCM 和 FFT） |
| WiFi 扫描 / 配置 / 状态、SNTP 对时 | 履带车模块、二维码、IMU 自动翻转 |
| SMTP 邮件（465 隐式 TLS）、照片附件、测试邮件 | Helix MP3 解码器、esp_codec_dev、TinyUSB、qrcode 依赖 |
| 相册：缩略图、大图、邮件、批量删除 | — |
| 设置：Network / Mail / Storage / Reset | 设置里的 Sound / Display 分组 |

## 目录

```
ESP32S3_Ecam_lite/
  main/
    app_main.c              启动编排
    app/                    存储、相机、视频、WiFi、邮件、设置、氛围灯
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
- **录制**：切到 `VIDEO` 模式后点大快门开始 / 再点一次停止。每帧从预览缓冲抽成 QVGA 后软编码成 JPEG，按标准单流 MJPEG AVI 写入 `/sdcard/VIDEO/VID_*.avi`，无音轨。停止时会回填真实帧率、帧数和 `idx1` 索引，因此掉帧也不会让播放时长失真。
- **上限**：最多 1800 帧（约 3 分钟 @10fps）；TF 卡剩余空间低于 256KB 时自动停止。录满或空间不足会自动收尾并写完整索引。
- **并发**：录制期间不能再按快门（会提示先停止录制），避免两条 JPEG 编码路径抢同一把锁。离开取景页会自动停止并等待文件写完。

为什么视频是 QVGA 而不是 VGA：软编码 640x480 一帧要几百毫秒，会直接把 LVGL 触摸采样压住；320x240 的像素数是 1/4，编码时间约 1/4，而屏幕本身也只有 320x240，画面细节没有损失。

## 氛围灯

进 **Ambient** 页自动开灯，离开页面不熄灯，底部 **Turn off light** 才真正关灯并把 GPIO10 还给输入上拉态。

- **Manual**：色轮调色相 + 竖条调亮度（0~100）。
- **Test**：按 WS2812 串行顺序逐颗点亮，100ms 一颗，用于查灯珠顺序。

RMT 沿用完整版的 DMA 整帧发送和 GRB 线序；刷新降到 20fps、任务优先级降到 2，低于相机预览任务（3）和 LVGL（6），录制时主动让路。

## WiFi 与邮件

设置页应保持和完整版一致：Network 扫 AP、软键盘输密码、Status 实时状态、失败可重连；Mail 按 From 域名自动补 SMTP 服务器，只支持 465 隐式 TLS。相册大图页的 **Email** 把照片作为附件发出（流式 base64，单封上限 18MB）。

视频文件不会出现在相册里，也没有板载播放器；把 TF 卡插到电脑上即可播放 `.avi`（VLC / PotPlayer 均可）。

## 版本

`main/firmware_version.h` 中为 `v1.0.0-lite`。本分支独立版本号，不与完整版 `v1.3.x` 或履带车固件跟随。
