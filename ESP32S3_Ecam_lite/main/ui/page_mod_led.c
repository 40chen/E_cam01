/*
 * page_mod_led.c — 氛围灯页（lite 版）
 *
 * 两种效果互斥，顶上按钮切：
 *   Manual  色轮选色 + 亮度滑条，整块板一个颜色
 *   Test    按灯带串行顺序逐颗点亮，检查灯珠排列
 *
 * Spectrum 效果依赖音乐 PCM，lite 分支移除音频后没有输入，已连同 FFT 一起
 * 从 app_led2812 删除，界面上也不再放这个按钮。
 *
 * 进入本页自动开灯；离开页面不熄灯（灯跟的是模式不是页面），要关走底部
 * "Turn off light"。所有动作只是往 app_led2812 写目标值，渲染和发送在
 * 那个服务自己的任务里。
 */
#include "page_mod_led.h"

#include "esp_log.h"

#include "app_led2812.h"
#include "ui.h"
#include "ui_theme.h"

static const char *TAG = "page_mod_led";

#define BTN_H        30
#define EFFECT_BTN_W 140
#define CW_SIZE      94
#define SLIDER_W     20
#define SLIDER_H     88
#define PANEL_H      114

static lv_obj_t   *s_btn_manual;
static lv_obj_t   *s_btn_test;
static lv_obj_t   *s_panel_manual;
static lv_obj_t   *s_panel_test;
static lv_obj_t   *s_wheel;
static lv_obj_t   *s_bright;
static lv_obj_t   *s_bright_label;
static lv_obj_t   *s_test_position_label;
static lv_timer_t *s_timer;

static lv_obj_t *panel_card(lv_obj_t *parent)
{
    lv_obj_t *card = ui_card_create(parent);
    lv_obj_set_size(card, LV_PCT(100), PANEL_H);
    lv_obj_set_style_pad_all(card, 8, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    return card;
}

static void effect_buttons_refresh(void)
{
    const app_led_effect_t effect = app_led2812_effect();
    lv_obj_t *buttons[] = { s_btn_manual, s_btn_test };
    const app_led_effect_t effects[] = {
        APP_LED_EFFECT_MANUAL, APP_LED_EFFECT_TEST
    };
    for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i++) {
        const bool selected = (effect == effects[i]);
        lv_obj_t *button = buttons[i];
        lv_obj_set_style_bg_color(button, selected ? UI_COLOR_ACCENT : UI_COLOR_CARD, 0);
        lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
        lv_obj_set_style_text_color(lv_obj_get_child(button, 0),
                                    selected ? UI_COLOR_ON_ACCENT : UI_COLOR_TEXT, 0);
    }

    lv_obj_add_flag(s_panel_manual, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_panel_test, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(effect == APP_LED_EFFECT_TEST ? s_panel_test : s_panel_manual,
                      LV_OBJ_FLAG_HIDDEN);
}

static void effect_cb(lv_event_t *e)
{
    const app_led_effect_t which =
        (app_led_effect_t)(intptr_t)lv_event_get_user_data(e);
    const esp_err_t err = app_led2812_set_effect(which);
    if (err != ESP_OK) {
        ui_toast_show(esp_err_to_name(err), UI_COLOR_DANGER);
        return;
    }
    effect_buttons_refresh();
}

static void wheel_cb(lv_event_t *e)
{
    (void)e;
    /* 色轮 0~360 / 0~100 -> 服务里的 0~255 */
    const lv_color_hsv_t hsv = lv_colorwheel_get_hsv(s_wheel);
    app_led2812_set_hsv((uint8_t)((uint32_t)hsv.h * 255 / 360),
                        (uint8_t)((uint32_t)hsv.s * 255 / 100));
}

static void bright_cb(lv_event_t *e)
{
    lv_obj_t *sl = lv_event_get_target(e);
    const uint8_t v = (uint8_t)lv_slider_get_value(sl);
    app_led2812_set_brightness(v);
    if (s_bright_label != NULL) {
        lv_label_set_text_fmt(s_bright_label, "%d%%", v);
    }
}

static void ui_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (s_test_position_label != NULL) {
        lv_label_set_text_fmt(s_test_position_label, "LED %u / %u",
                              app_led2812_test_position(), APP_LED_COUNT);
    }
}

static void disable_cb(lv_event_t *e)
{
    (void)e;
    /* 停的是灯本身，不是这个页面。停完回主菜单 */
    app_led2812_disable();
    ui_go_home_async();
}

static lv_obj_t *make_button(lv_obj_t *parent, const char *text, int w,
                             lv_event_cb_t cb, void *user)
{
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_size(btn, w, BTN_H);
    lv_obj_set_style_radius(btn, UI_RADIUS_BTN, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, UI_FONT_BODY, 0);
    lv_obj_center(lbl);
    if (cb != NULL) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user);
    }
    return btn;
}

lv_obj_t *page_mod_led_create(lv_obj_t *parent)
{
    lv_obj_t *shell = ui_page_shell_create(parent, "Ambient Light");
    lv_obj_t *content = ui_page_shell_content(shell);

    if (!app_led2812_is_active()) {
        esp_err_t err = app_led2812_enable();
        if (err != ESP_OK) {
            ui_toast_show("LED start failed", UI_COLOR_DANGER);
        }
    }

    lv_obj_t *bar = lv_obj_create(content);
    lv_obj_set_size(bar, LV_PCT(100), BTN_H);
    lv_obj_set_style_bg_opa(bar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(bar, 12, 0);

    s_btn_manual = make_button(bar, "Manual", EFFECT_BTN_W, effect_cb,
                               (void *)(intptr_t)APP_LED_EFFECT_MANUAL);
    s_btn_test = make_button(bar, "Test", EFFECT_BTN_W, effect_cb,
                             (void *)(intptr_t)APP_LED_EFFECT_TEST);

    /* 手动面板：色轮 + 竖排亮度 */
    s_panel_manual = panel_card(content);
    s_wheel = lv_colorwheel_create(s_panel_manual, true);
    lv_obj_set_size(s_wheel, CW_SIZE, CW_SIZE);
    lv_colorwheel_set_mode(s_wheel, LV_COLORWHEEL_MODE_HUE);
    lv_colorwheel_set_mode_fixed(s_wheel, true);
    {
        lv_color_hsv_t hsv = lv_colorwheel_get_hsv(s_wheel);
        hsv.h = 160;
        lv_colorwheel_set_hsv(s_wheel, hsv);
    }
    lv_obj_align(s_wheel, LV_ALIGN_LEFT_MID, 40, 0);
    lv_obj_add_event_cb(s_wheel, wheel_cb, LV_EVENT_VALUE_CHANGED, NULL);

    s_bright = lv_slider_create(s_panel_manual);
    lv_obj_set_size(s_bright, SLIDER_W, SLIDER_H);
    lv_slider_set_range(s_bright, 0, 100);
    lv_slider_set_value(s_bright, app_led2812_brightness(), LV_ANIM_OFF);
    lv_obj_align(s_bright, LV_ALIGN_RIGHT_MID, -40, 0);
    lv_obj_add_event_cb(s_bright, bright_cb, LV_EVENT_VALUE_CHANGED, NULL);

    s_bright_label = lv_label_create(s_panel_manual);
    lv_obj_set_style_text_font(s_bright_label, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(s_bright_label, UI_COLOR_TEXT_SUB, 0);
    lv_label_set_text_fmt(s_bright_label, "%d%%", app_led2812_brightness());
    lv_obj_align(s_bright_label, LV_ALIGN_RIGHT_MID, 0, 0);

    /* 灯珠排列测试 */
    s_panel_test = panel_card(content);
    lv_obj_t *test_hint = lv_label_create(s_panel_test);
    lv_obj_set_style_text_color(test_hint, UI_COLOR_TEXT_SUB, 0);
    lv_label_set_text(test_hint, "One LED at a time");
    lv_obj_align(test_hint, LV_ALIGN_CENTER, 0, -16);

    s_test_position_label = lv_label_create(s_panel_test);
    lv_obj_set_style_text_font(s_test_position_label, UI_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_test_position_label, UI_COLOR_ACCENT, 0);
    lv_obj_align(s_test_position_label, LV_ALIGN_CENTER, 0, 16);

    lv_obj_t *off_row = ui_list_row_create_clickable(content, "Turn off light", "",
                                                     false, disable_cb, NULL);
    if (off_row != NULL && lv_obj_get_child_cnt(off_row) > 0) {
        lv_obj_set_style_text_color(lv_obj_get_child(off_row, 0), UI_COLOR_DANGER, 0);
    }

    effect_buttons_refresh();
    lv_label_set_text_fmt(s_test_position_label, "LED %u / %u",
                          app_led2812_test_position(), APP_LED_COUNT);
    s_timer = lv_timer_create(ui_timer_cb, 100, NULL);

    ESP_LOGI(TAG, "led page created (effect=%d, active=%d)",
             (int)app_led2812_effect(), (int)app_led2812_is_active());
    return shell;
}

void page_mod_led_destroy(void)
{
    if (s_timer != NULL) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
    /* 不停灯：灯跟的是模式不是页面 */
    s_btn_manual = s_btn_test = NULL;
    s_panel_manual = s_panel_test = NULL;
    s_wheel = s_bright = s_bright_label = NULL;
    s_test_position_label = NULL;
}
