idf_component_register(
    SRCS
        "app_main.c"
        "app/app_storage.c"
        "app/app_camera.c"
        "app/app_video.c"
        "app/app_settings.c"
        "app/app_wifi.c"
        "app/app_mail.c"
        "app/app_led2812.c"
        "app/app_web.c"
        "app/app_control.c"
        "app/app_ble.c"
        "app/app_mic.c"
        "ui/ui.c"
        "ui/splash_logo.c"
        "ui/ui_theme.c"
        "ui/ui_input.c"
        "ui/ui_scan.c"
        "ui/page_home.c"
        "ui/page_camera.c"
        "ui/page_photos.c"
        "ui/page_settings.c"
        "ui/page_mod_led.c"
    INCLUDE_DIRS
        "."
        "app"
        "ui"
    REQUIRES
        lckfb_bsp
        driver
        esp_timer
        nvs_flash
        esp_wifi
        esp_netif
        esp_event
        ## 精简 HTTP 桥（app_web.c）
        esp_http_server
        json
        ## BLE 配网 + 控制（NimBLE，不做图传）
        bt
        ## SMTP 邮件（app_mail.c）
        esp-tls
        mbedtls
        ## 相册缩略图解码
        espressif__esp_jpeg
        espressif__esp_codec_dev
)
