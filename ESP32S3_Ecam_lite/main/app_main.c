/*
 * ESP32S3_Ecam_lite — 精简版主机固件
 *
 * 保留：相机（拍照 + MJPEG AVI 录制）、WS2812 氛围灯、WiFi、邮件、
 *       相册（浏览 / 删除 / 邮件附件）、设置（网络 / 邮箱 / 存储）。
 * 移除：MP3 播放、快门声、HTTP 桥、U 盘模式、副屏、履带车、自动翻转、
 *       音乐频谱灯和对应的中文字库。省出的内部 DMA RAM / PSRAM / CPU
 *       全部留给相机录制。
 *
 * 启动容错原则和完整版一致：任何单个外设失败只记日志继续，不用
 * ESP_ERROR_CHECK 中止，避免"黑屏 + 反复复位"掩盖真正的故障点。
 */
#include <stdlib.h>
#include <time.h>

#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "nvs_flash.h"

#include "app_ble.h"
#include "app_settings.h"
#include "app_storage.h"
#include "app_web.h"
#include "app_wifi.h"
#include "lckfb_bsp.h"
#include "ui.h"

static const char *TAG = "app";

static bool nvs_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS unusable (%s), erasing and retrying", esp_err_to_name(err));
        err = nvs_flash_erase();
        if (err == ESP_OK) {
            err = nvs_flash_init();
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed: %s (settings will not persist)", esp_err_to_name(err));
        return false;
    }
    return true;
}

void app_main(void)
{
    ESP_LOGI(TAG, "app_main entered");

    /* 照片和视频文件名用北京时间；SNTP 在 app_wifi 连上网后启动 */
    setenv("TZ", "CST-8", 1);
    tzset();

    /* 模块口两根脚先摆到确定的空闲态，避免悬空输入 */
    const gpio_num_t idle_pins[] = { GPIO_NUM_10, GPIO_NUM_11 };
    for (size_t i = 0; i < sizeof(idle_pins) / sizeof(idle_pins[0]); i++) {
        gpio_reset_pin(idle_pins[i]);
        gpio_set_direction(idle_pins[i], GPIO_MODE_INPUT);
        gpio_set_pull_mode(idle_pins[i], GPIO_PULLUP_ONLY);
    }

    esp_err_t berr = bsp_backlight_init();
    ESP_LOGI(TAG, "=== ESP32S3_Ecam_lite boot === backlight=%s",
             berr == ESP_OK ? "configured" : esp_err_to_name(berr));

    bool ok_nvs = nvs_init();

    esp_err_t err = bsp_i2c_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2C init failed: %s (LCD CS / camera / touch all depend on it)",
                 esp_err_to_name(err));
    }

    err = bsp_pca9557_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PCA9557 init failed: %s", esp_err_to_name(err));
    }

    err = bsp_display_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "display init failed: %s", esp_err_to_name(err));
    }

    err = ui_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UI init failed: %s", esp_err_to_name(err));
        return;
    }

    /* 挂卡放在启动页后面，几百毫秒藏在启动页停留时间里 */
    bool ok_sd = (app_storage_init() == ESP_OK);

    esp_err_t serr = app_settings_init();
    if (serr != ESP_OK) {
        ESP_LOGW(TAG, "settings init failed: %s (fields will read as empty)",
                 esp_err_to_name(serr));
    }

    serr = app_wifi_init();
    if (serr != ESP_OK) {
        ESP_LOGE(TAG, "wifi init failed: %s", esp_err_to_name(serr));
    } else if (app_settings_has_wifi()) {
        app_wifi_connect(app_settings_wifi_ssid(), app_settings_wifi_pass());
    }

    /* BLE 只作配网 / 无网兜底控制；连上 WiFi 后自动停广播 */
    if (app_ble_start() != ESP_OK) {
        ESP_LOGW(TAG, "BLE control unavailable (WiFi control still works)");
    }

    /* 精简 HTTP 桥：给 R_rcbot 上位机用，只开相机相关接口 */
    if (app_web_start() != ESP_OK) {
        ESP_LOGW(TAG, "HTTP bridge unavailable (screen functions unaffected)");
    }

    ESP_LOGI(TAG, "=== boot summary: nvs=%s  sd=%s  ui=ok  wifi=%s ===",
             ok_nvs ? "ok" : "FAIL", ok_sd ? "ok" : "FAIL",
             app_settings_has_wifi() ? "auto-connect" : "unconfigured");
    ESP_LOGI(TAG, "main menu: Camera / Ambient / Photos / Settings");
}
