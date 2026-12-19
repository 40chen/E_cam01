/*
 * page_camera.c — 极小覆盖层取景页（DJI Nano 风格）
 *
 * 目标是"画面优先"：启动页后直接取景，控件尽量缩到边缘，不挡中间画面。
 *  - 顶部只留 24px 状态条：左侧 MENU、中间模式/REC 时间码、右侧三个快捷入口；
 *  - PHOTO / VIDEO 切换竖排在右侧边缘，不再占底部整行；
 *  - 底部只留 60px：一个快门 + 两侧极小的滤镜药丸；
 *  - 录制时右侧模式切换置灰，顶部走红点 + 时间码，快门变成停止键。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#include "app_camera.h"
#include "app_sound.h"
#include "app_storage.h"
#include "app_video.h"
#include "lckfb_bsp.h"
#include "ui.h"
#include "ui_theme.h"

static const char *TAG = "page_camera";

#define TOP_BAR_H       34
#define BOTTOM_BAR_H    62
#define SHUTTER_SIZE    50
#define MODE_BTN_W      50
#define MODE_BTN_H      42
#define MODE_BTN_Y0     -48        /* 右侧竖排：PHOTO 相对垂直中心 */
#define MODE_BTN_Y1     4          /* 右侧竖排：VIDEO */
#define FILTER_BTN_W    58
#define FILTER_BTN_H    32
#define FILTER_BTN_OFS  94
#define QBTN_W          38
#define QBTN_H          30

typedef enum {
    CAPTURE_MODE_PHOTO = 0,
    CAPTURE_MODE_VIDEO,
} capture_mode_t;

static capture_mode_t s_mode = CAPTURE_MODE_PHOTO;

static lv_obj_t      *s_img = NULL;
static lv_img_dsc_t   s_dsc;
static lv_obj_t      *s_shutter = NULL;
static lv_obj_t      *s_toast = NULL;
static lv_timer_t    *s_toast_timer = NULL;
static lv_obj_t      *s_status_label = NULL;
static lv_obj_t      *s_btn_mode[2] = { NULL, NULL };
static lv_obj_t      *s_btn_filter[2] = { NULL, NULL };
static lv_obj_t      *s_shutter_label = NULL;

static volatile bool  s_capturing = false;
static volatile bool  s_capture_done = false;   /* capture_task 完成置位，status timer 兜底复位 */
static bool           s_rec_stopping = false;
static TickType_t     s_rec_start_tick = 0;
static lv_timer_t    *s_status_timer = NULL;

static lv_timer_t    *s_key_timer = NULL;
static uint8_t        s_key_press_count = 0;
static bool           s_key_armed = true;

/*---------------------------------------------------------------------------
 * 取帧回调（摄像头任务上下文）
 *-------------------------------------------------------------------------*/
/* LVGL 8.3.11 的 lv_img 在 LV_EVENT_COVER_CHECK 里把事件参数（lv_cover_check_info_t*）
 * 误当成 lv_area_t* 使用，导致不透明图片永远被报成 NOT_COVER：整屏刷新时 LVGL 不把
 * 它当覆盖物，会绕过图片把父容器和所有兄弟控件都重绘一遍。预览图正好铺满整屏，
 * 这里在类事件之后把结果改回 COVER（数据还没来时保持原判）。 */
static void preview_cover_check_cb(lv_event_t *e)
{
    if (s_dsc.data == NULL) {
        return;
    }
    lv_cover_check_info_t *info = lv_event_get_param(e);
    if (info != NULL) {
        info->res = LV_COVER_RES_COVER;
    }
}

static void on_frame(const uint8_t *rgb565, uint32_t w, uint32_t h, void *user)
{
    (void)user;
    if (s_img == NULL) {
        return;
    }
    if (!lvgl_port_lock(50)) {
        return;                 /* 拿不到锁就丢这一帧，不卡住摄像头任务 */
    }
    s_dsc.header.w = (lv_coord_t)w;
    s_dsc.header.h = (lv_coord_t)h;
    s_dsc.data_size = w * h * 2;
    s_dsc.data = rgb565;
    lv_img_cache_invalidate_src(NULL);
    lv_img_set_src(s_img, &s_dsc);
    lvgl_port_unlock();
}

/*---------------------------------------------------------------------------
 * 提示条
 *-------------------------------------------------------------------------*/
static void hide_toast(void)
{
    if (s_toast != NULL) {
        lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
    }
}

static void toast_timer_cb(lv_timer_t *t)
{
    (void)t;
    hide_toast();
    if (s_toast_timer != NULL) {
        lv_timer_del(s_toast_timer);
        s_toast_timer = NULL;
    }
}

static void show_toast(const char *text, lv_color_t color)
{
    if (s_toast == NULL) {
        return;
    }
    lv_label_set_text(s_toast, text);
    lv_obj_set_style_text_color(s_toast, color, 0);
    lv_obj_clear_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
    if (s_toast_timer != NULL) {
        lv_timer_del(s_toast_timer);
    }
    s_toast_timer = lv_timer_create(toast_timer_cb, 1800, NULL);
}

/*---------------------------------------------------------------------------
 * 快门声
 *
 * 必须放自己的任务里：app_sound_play_pcm() 会阻塞在 I2S 写入上（写完还要等
 * DMA 排空），占着 LVGL 任务的话这段时间触摸采样整段丢失。
 * 优先级 6 比 LVGL（4 左右）高一点，让“咔”紧跟快门；阻塞在 I2S 上时会立刻
 * 让出 CPU，不会把界面压住。
 *-------------------------------------------------------------------------*/
static void shutter_sound_task(void *arg)
{
    (void)arg;
    app_sound_play_shutter();
    vTaskDelete(NULL);
}

static void play_shutter_sound(void)
{
    if (!app_sound_shutter_enabled()) {
        return;
    }
    /* 建任务失败只是没声音，不弹提示：拍照本身成功了 */
    if (xTaskCreate(shutter_sound_task, "shutter_snd", 3072, NULL, 6, NULL) != pdPASS) {
        ESP_LOGW(TAG, "no memory for shutter sound task");
    }
}

/*---------------------------------------------------------------------------
 * 拍照
 *
 * 快门只等「取帧 + 拷进 PSRAM 槽位」（几十到一百多毫秒），VGA 软编码和
 * 写卡交给 app_camera 的后台保存任务，所以按下快门后很快就能拍下一张；
 * 存完由 capture_saved_cb 回来弹文件名提示。回调在后台任务上下文，必须
 * 拿 LVGL 锁再碰控件（不要用 lv_async_call，它在非 LVGL 任务里不是线程
 * 安全的）。
 *-------------------------------------------------------------------------*/
static void capture_saved_cb(esp_err_t err, const char *path, void *user)
{
    (void)user;
    if (!lvgl_port_lock(100)) {
        return;                     /* LVGL 正忙：文件已保存，只是不弹提示 */
    }
    if (err == ESP_OK && path != NULL) {
        const char *name = strrchr(path, '/');
        show_toast(name ? name + 1 : path, lv_color_white());
    } else {
        show_toast("Save failed", UI_COLOR_DANGER);
    }
    lvgl_port_unlock();
}

static void capture_task(void *arg)
{
    (void)arg;
    const esp_err_t err = app_camera_capture_async(capture_saved_cb, NULL);
    if (err != ESP_OK) {
        if (lvgl_port_lock(100)) {
            show_toast(err == ESP_ERR_INVALID_STATE ? "Saving, please wait"
                                                    : "Save failed",
                       UI_COLOR_DANGER);
            lvgl_port_unlock();
        }
    }
    /* 帧已经拿到（或失败），通知 status_timer_cb 尽快恢复快门，不等保存完成 */
    s_capture_done = true;
    vTaskDeleteWithCaps(NULL);
}

static void trigger_capture(void)
{
    /* 忙的时候给一句提示再返回，别静默吞掉按键——真机上是"按了没反应" */
    if (app_video_is_active()) {
        show_toast("Stop recording first", UI_COLOR_DANGER);
        return;
    }
    if (s_capturing) {
        show_toast("Saving, please wait", UI_COLOR_DANGER);
        return;
    }
    if (!app_storage_ready()) {
        show_toast("No TF card", UI_COLOR_DANGER);
        return;
    }
    if (!app_camera_is_running()) {
        show_toast("Camera busy", UI_COLOR_DANGER);
        return;
    }

    s_capturing = true;
    if (s_shutter != NULL) {
        lv_obj_add_state(s_shutter, LV_STATE_DISABLED);
    }

    show_toast("Saving...", lv_color_white());
    /* core 1、优先级 2、栈放 PSRAM：只做取帧+拷贝，不挤 core 0（LVGL），也不抢
     * 预览任务(3)，用一个空闲核心尽快把帧交给后台保存。 */
    if (xTaskCreatePinnedToCoreWithCaps(capture_task, "capture", 4096, NULL, 2, NULL, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_capturing = false;
        if (s_shutter != NULL) {
            lv_obj_clear_state(s_shutter, LV_STATE_DISABLED);
        }
        show_toast("Out of memory", UI_COLOR_DANGER);
    } else {
        play_shutter_sound();
    }
}

/*---------------------------------------------------------------------------
 * 录像：由同一个快门按钮切换，停止是异步的
 *-------------------------------------------------------------------------*/
static void toggle_record(void)
{
    if (app_video_is_active()) {
        app_video_request_stop();
        s_rec_stopping = true;
        show_toast("Saving video...", lv_color_white());
        return;
    }
    if (!app_storage_ready()) {
        show_toast("No TF card", UI_COLOR_DANGER);
        return;
    }
    if (!app_camera_is_running()) {
        show_toast("Camera busy", UI_COLOR_DANGER);
        return;
    }

    char path[96] = { 0 };
    esp_err_t err = app_video_start(path, sizeof(path));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "video start failed: %s", esp_err_to_name(err));
        show_toast(err == ESP_ERR_NO_MEM ? "Card space low" : "Video start failed",
                   UI_COLOR_DANGER);
        return;
    }
    s_rec_start_tick = xTaskGetTickCount();
    s_rec_stopping = false;
    show_toast("Recording", UI_COLOR_DANGER);
}

/* 触摸快门和 Boot 键共用：按当前模式分派 */
static void trigger_shutter(void)
{
    if (s_mode == CAPTURE_MODE_VIDEO) {
        toggle_record();
    } else {
        trigger_capture();
    }
}

static void shutter_cb(lv_event_t *e)
{
    (void)e;
    trigger_shutter();
}

/*---------------------------------------------------------------------------
 * 模式切换
 *-------------------------------------------------------------------------*/
static void refresh_controls(void)
{
    const bool recording = app_video_is_active();

    for (int i = 0; i < 2; i++) {
        lv_obj_t *btn = s_btn_mode[i];
        if (btn == NULL) {
            continue;
        }
        const bool selected = (i == (int)s_mode);
        lv_obj_set_style_bg_color(btn, selected ? UI_COLOR_ACCENT : UI_COLOR_OVERLAY, 0);
        lv_obj_set_style_bg_opa(btn, selected ? LV_OPA_COVER : LV_OPA_60, 0);
        lv_obj_set_style_border_color(btn, UI_COLOR_ACCENT, 0);
        lv_obj_set_style_border_opa(btn, selected ? LV_OPA_COVER : LV_OPA_30, 0);
        lv_obj_t *lbl = lv_obj_get_child(btn, 0);
        if (lbl != NULL) {
            lv_obj_set_style_text_color(lbl,
                selected ? UI_COLOR_ON_ACCENT : UI_COLOR_TEXT, 0);
        }
        /* 录制中不许切模式，免得状态机和文件收尾打架 */
        if (recording) {
            lv_obj_add_state(btn, LV_STATE_DISABLED);
        } else {
            lv_obj_clear_state(btn, LV_STATE_DISABLED);
        }
    }

    if (s_shutter != NULL) {
        if (s_mode == CAPTURE_MODE_VIDEO || recording) {
            lv_obj_set_style_bg_color(s_shutter, UI_COLOR_DANGER, 0);
            lv_obj_set_style_outline_color(s_shutter, lv_color_white(), 0);
        } else {
            lv_obj_set_style_bg_color(s_shutter, lv_color_white(), 0);
            lv_obj_set_style_outline_color(s_shutter, UI_COLOR_ACCENT, 0);
        }
    }
    if (s_shutter_label != NULL) {
        /* 拍照：白圈不画图标；录像：红底摄像机；录制中：停止方块 */
        lv_label_set_text(s_shutter_label,
                          recording ? LV_SYMBOL_STOP :
                          (s_mode == CAPTURE_MODE_VIDEO ? LV_SYMBOL_VIDEO : ""));
        lv_obj_set_style_text_color(s_shutter_label,
            (s_mode == CAPTURE_MODE_VIDEO || recording) ? lv_color_white() : lv_color_black(), 0);
    }
}

static void set_mode(capture_mode_t mode)
{
    if (app_video_is_active()) {
        show_toast("Stop recording first", UI_COLOR_DANGER);
        return;
    }
    if (s_mode == mode) {
        return;
    }
    s_mode = mode;
    refresh_controls();
}

static void mode_cb(lv_event_t *e)
{
    set_mode((capture_mode_t)(intptr_t)lv_event_get_user_data(e));
}

/*---------------------------------------------------------------------------
 * 状态栏：模式 / REC 时间码 / 存储状态
 *-------------------------------------------------------------------------*/
static void status_timer_cb(lv_timer_t *t)
{
    (void)t;
    const bool recording = app_video_is_active();
    char buf[32];

    if (s_status_label != NULL) {
        if (recording) {
            const uint32_t sec = pdTICKS_TO_MS(xTaskGetTickCount() - s_rec_start_tick) / 1000;
            snprintf(buf, sizeof(buf), "%sREC %02u:%02u", LV_SYMBOL_OK,
                     (unsigned)(sec / 60), (unsigned)(sec % 60));
            lv_obj_set_style_text_color(s_status_label, UI_COLOR_DANGER, 0);
        } else {
            const char *sd = app_storage_ready() ? "" : LV_SYMBOL_WARNING;
            snprintf(buf, sizeof(buf), "%s%s  %s", sd,
                     s_mode == CAPTURE_MODE_VIDEO ? "VIDEO" : "PHOTO",
                     s_mode == CAPTURE_MODE_VIDEO ? "QVGA/10" : "VGA");
            lv_obj_set_style_text_color(s_status_label, UI_COLOR_TEXT, 0);
        }
        lv_label_set_text(s_status_label, buf);
    }

    refresh_controls();

    /* 快门状态兜底复位：capture_task 把帧交给异步保存流水线（或失败）后
     * 立即置 s_capture_done，不再等 VGA 编码 + 写卡，这里把 s_capturing
     * 清掉并恢复快门；保存完成的文件名提示由 capture_saved_cb 单独弹。 */
    if (s_capture_done) {
        s_capture_done = false;
        s_capturing = false;
        if (s_shutter != NULL) {
            lv_obj_clear_state(s_shutter, LV_STATE_DISABLED);
        }
    }

    if (s_rec_stopping && !recording) {
        s_rec_stopping = false;
        show_toast("Video saved", UI_COLOR_OK);
    }
}

/*---------------------------------------------------------------------------
 * 滤镜：B&W / Neg，缩到两侧小药丸，不占中间快门
 *-------------------------------------------------------------------------*/
static const app_camera_effect_t s_filter_effect[2] = {
    APP_CAM_EFFECT_GRAYSCALE, APP_CAM_EFFECT_NEGATIVE,
};
static const char *const s_filter_text[2] = { "B&W", "Neg" };

static void refresh_filter_buttons(void)
{
    const app_camera_effect_t cur = app_camera_get_effect();
    for (int i = 0; i < 2; i++) {
        lv_obj_t *b = s_btn_filter[i];
        if (b == NULL) {
            continue;
        }
        const bool on = (cur == s_filter_effect[i]);
        lv_obj_set_style_bg_color(b, on ? UI_COLOR_ACCENT : UI_COLOR_OVERLAY, 0);
        lv_obj_set_style_bg_opa(b, on ? LV_OPA_COVER : LV_OPA_60, 0);
        lv_obj_set_style_border_color(b, UI_COLOR_ACCENT, 0);
        lv_obj_set_style_border_opa(b, on ? LV_OPA_COVER : LV_OPA_30, 0);
        lv_obj_t *lbl = lv_obj_get_child(b, 0);
        if (lbl != NULL) {
            lv_obj_set_style_text_color(lbl, on ? UI_COLOR_ON_ACCENT : UI_COLOR_TEXT, 0);
        }
    }
}

static void filter_cb(lv_event_t *e)
{
    const int idx = (int)(intptr_t)lv_event_get_user_data(e);
    const app_camera_effect_t cur = app_camera_get_effect();
    const app_camera_effect_t next =
        (cur == s_filter_effect[idx]) ? APP_CAM_EFFECT_NORMAL : s_filter_effect[idx];
    if (app_camera_set_effect(next) != ESP_OK) {
        show_toast("Filter not available", UI_COLOR_DANGER);
        return;
    }
    refresh_filter_buttons();
}

static lv_obj_t *create_small_button(lv_obj_t *parent, const char *text, int w, int h,
                                     const lv_font_t *font,
                                     lv_event_cb_t cb, void *user)
{
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_radius(btn, h / 2, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, UI_COLOR_ACCENT, 0);
    lv_obj_set_ext_click_area(btn, 6);
    if (cb != NULL) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user);
    }
    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_obj_center(lbl);
    return btn;
}

static lv_obj_t *create_icon_button(lv_obj_t *parent, const char *icon,
                                    lv_event_cb_t cb, lv_coord_t x)
{
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_size(btn, QBTN_W, QBTN_H);
    lv_obj_align(btn, LV_ALIGN_RIGHT_MID, x, 0);
    lv_obj_set_style_bg_color(btn, UI_COLOR_OVERLAY, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_60, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, UI_COLOR_ACCENT, 0);
    lv_obj_set_style_border_opa(btn, LV_OPA_30, 0);
    lv_obj_set_style_radius(btn, UI_RADIUS_BTN, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_ext_click_area(btn, 2);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, icon);
    lv_obj_set_style_text_font(lbl, UI_FONT_TITLE, 0);
    lv_obj_set_style_text_color(lbl, UI_COLOR_ACCENT, 0);
    lv_obj_center(lbl);
    return btn;
}

static void menu_cb(lv_event_t *e)      { (void)e; ui_go_home_async(); }
static void led_cb(lv_event_t *e)       { (void)e; ui_open_mod_led(); }
static void photos_cb(lv_event_t *e)    { (void)e; ui_open_photos(); }
static void settings_cb(lv_event_t *e)  { (void)e; ui_open_settings(); }

/*---------------------------------------------------------------------------
 * Boot 键：跟随当前模式，按住只触发一次
 *-------------------------------------------------------------------------*/
#define KEY_POLL_MS           50
#define KEY_DEBOUNCE_SAMPLES  3

static void boot_key_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!bsp_boot_button_pressed()) {
        s_key_press_count = 0;
        s_key_armed = true;
        return;
    }
    if (!s_key_armed || ++s_key_press_count < KEY_DEBOUNCE_SAMPLES) {
        return;
    }
    s_key_press_count = 0;
    s_key_armed = false;
    trigger_shutter();
}

/*---------------------------------------------------------------------------
 * 页面
 *-------------------------------------------------------------------------*/
lv_obj_t *page_camera_create(lv_obj_t *parent)
{
    lv_obj_t *root = lv_obj_create(parent);
    lv_obj_set_size(root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(root, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_set_style_radius(root, 0, 0);
    lv_obj_set_style_pad_all(root, 0, 0);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);

    memset(&s_dsc, 0, sizeof(s_dsc));
    s_dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
    s_dsc.header.w = BSP_LCD_H_RES;
    s_dsc.header.h = BSP_LCD_V_RES;
    s_img = lv_img_create(root);
    lv_obj_align(s_img, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_img, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_img, LV_OPA_COVER, 0);
    lv_obj_add_event_cb(s_img, preview_cover_check_cb, LV_EVENT_COVER_CHECK, NULL);

    /* ---- 顶部状态栏 ---- */
    lv_obj_t *top = lv_obj_create(root);
    lv_obj_set_size(top, LV_PCT(100), TOP_BAR_H);
    lv_obj_align(top, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_opa(top, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(top, 0, 0);
    lv_obj_set_style_pad_all(top, 0, 0);
    lv_obj_clear_flag(top, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *menu = lv_btn_create(top);
    lv_obj_set_size(menu, QBTN_W + 4, QBTN_H);
    lv_obj_align(menu, LV_ALIGN_LEFT_MID, 4, 0);
    lv_obj_set_style_bg_color(menu, UI_COLOR_OVERLAY, 0);
    lv_obj_set_style_bg_opa(menu, LV_OPA_60, 0);
    lv_obj_set_style_border_width(menu, 1, 0);
    lv_obj_set_style_border_color(menu, UI_COLOR_ACCENT, 0);
    lv_obj_set_style_border_opa(menu, LV_OPA_30, 0);
    lv_obj_set_style_radius(menu, UI_RADIUS_BTN, 0);
    lv_obj_set_style_shadow_width(menu, 0, 0);
    lv_obj_add_event_cb(menu, menu_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *menu_icon = lv_label_create(menu);
    lv_label_set_text(menu_icon, LV_SYMBOL_LIST);
    lv_obj_set_style_text_font(menu_icon, UI_FONT_TITLE, 0);
    lv_obj_set_style_text_color(menu_icon, UI_COLOR_ACCENT, 0);
    lv_obj_center(menu_icon);

    s_status_label = lv_label_create(top);
    lv_label_set_text(s_status_label, "PHOTO  VGA");
    lv_obj_set_style_text_font(s_status_label, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(s_status_label, UI_COLOR_TEXT, 0);
    lv_obj_align(s_status_label, LV_ALIGN_LEFT_MID, QBTN_W + 16, 0);

    create_icon_button(top, LV_SYMBOL_TINT, led_cb, -4);
    create_icon_button(top, LV_SYMBOL_DIRECTORY, photos_cb, -46);
    create_icon_button(top, LV_SYMBOL_SETTINGS, settings_cb, -88);

    /* 提示条 */
    s_toast = lv_label_create(root);
    lv_label_set_text(s_toast, "");
    lv_obj_set_style_text_font(s_toast, UI_FONT_SMALL, 0);
    lv_obj_set_style_bg_color(s_toast, UI_COLOR_BAR, 0);
    lv_obj_set_style_bg_opa(s_toast, LV_OPA_90, 0);
    lv_obj_set_style_border_width(s_toast, 1, 0);
    lv_obj_set_style_border_color(s_toast, UI_COLOR_SEP, 0);
    lv_obj_set_style_radius(s_toast, 6, 0);
    lv_obj_set_style_pad_all(s_toast, 5, 0);
    lv_obj_align(s_toast, LV_ALIGN_TOP_MID, 0, TOP_BAR_H + 4);
    lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);

    /* ---- 底部控制区 ---- */
    lv_obj_t *bottom = lv_obj_create(root);
    lv_obj_set_size(bottom, LV_PCT(100), BOTTOM_BAR_H);
    lv_obj_align(bottom, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_opa(bottom, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(bottom, 0, 0);
    lv_obj_set_style_pad_all(bottom, 0, 0);
    lv_obj_clear_flag(bottom, LV_OBJ_FLAG_SCROLLABLE);

    /* 模式切换：贴右侧边缘竖排，用图标（照片 / 摄像机）代替文字 */
    s_btn_mode[0] = create_small_button(root, LV_SYMBOL_IMAGE, MODE_BTN_W, MODE_BTN_H,
                                        UI_FONT_ICON, mode_cb,
                                        (void *)(intptr_t)CAPTURE_MODE_PHOTO);
    lv_obj_align(s_btn_mode[0], LV_ALIGN_RIGHT_MID, -6, MODE_BTN_Y0);
    s_btn_mode[1] = create_small_button(root, LV_SYMBOL_VIDEO, MODE_BTN_W, MODE_BTN_H,
                                        UI_FONT_ICON, mode_cb,
                                        (void *)(intptr_t)CAPTURE_MODE_VIDEO);
    lv_obj_align(s_btn_mode[1], LV_ALIGN_RIGHT_MID, -6, MODE_BTN_Y1);

    /* 大快门 */
    s_shutter = ui_round_button_create(bottom, SHUTTER_SIZE, lv_color_white());
    lv_obj_align(s_shutter, LV_ALIGN_BOTTOM_MID, 0, -6);
    lv_obj_set_style_outline_width(s_shutter, 3, 0);
    lv_obj_set_style_outline_opa(s_shutter, LV_OPA_80, 0);
    lv_obj_set_style_outline_pad(s_shutter, 3, 0);
    lv_obj_set_ext_click_area(s_shutter, 6);
    lv_obj_add_event_cb(s_shutter, shutter_cb, LV_EVENT_CLICKED, NULL);
    s_shutter_label = lv_label_create(s_shutter);
    lv_label_set_text(s_shutter_label, LV_SYMBOL_IMAGE);
    lv_obj_set_style_text_font(s_shutter_label, UI_FONT_TITLE, 0);
    lv_obj_set_style_text_color(s_shutter_label, lv_color_black(), 0);
    lv_obj_center(s_shutter_label);

    /* 两侧小滤镜 */
    for (int i = 0; i < 2; i++) {
        s_btn_filter[i] = create_small_button(bottom, s_filter_text[i],
                                              FILTER_BTN_W, FILTER_BTN_H,
                                              UI_FONT_SMALL, filter_cb, (void *)(intptr_t)i);
        lv_obj_align(s_btn_filter[i], LV_ALIGN_BOTTOM_MID,
                     i == 0 ? -FILTER_BTN_OFS : FILTER_BTN_OFS, -14);
    }
    refresh_filter_buttons();

    /* Boot 键 */
    s_capturing = false;
    s_capture_done = false;
    if (bsp_boot_button_init() == ESP_OK) {
        s_key_press_count = 0;
        s_key_armed = true;
        s_key_timer = lv_timer_create(boot_key_timer_cb, KEY_POLL_MS, NULL);
    }

    esp_err_t err = app_camera_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "camera start failed: %s", esp_err_to_name(err));
        show_toast("Camera unavailable", UI_COLOR_DANGER);
    } else {
        app_camera_set_frame_cb(on_frame, NULL);
    }

    s_rec_stopping = false;
    refresh_controls();
    status_timer_cb(NULL);
    s_status_timer = lv_timer_create(status_timer_cb, 200, NULL);
    return root;
}

void page_camera_destroy(void)
{
    app_video_request_stop();
    app_camera_set_frame_cb(NULL, NULL);
    app_camera_stop();

    if (s_status_timer != NULL) {
        lv_timer_del(s_status_timer);
        s_status_timer = NULL;
    }
    if (s_key_timer != NULL) {
        lv_timer_del(s_key_timer);
        s_key_timer = NULL;
    }
    if (s_toast_timer != NULL) {
        lv_timer_del(s_toast_timer);
        s_toast_timer = NULL;
    }
    s_capturing = false;
    s_capture_done = false;
    s_rec_stopping = false;

    s_img = NULL;
    s_shutter = NULL;
    s_shutter_label = NULL;
    s_status_label = NULL;
    s_toast = NULL;
    for (int i = 0; i < 2; i++) {
        s_btn_mode[i] = NULL;
        s_btn_filter[i] = NULL;
    }
}
