/*
 * ui.h — 屏幕管理
 *
 * 导航模型：图标主菜单（开机页）+ 全屏子页。
 * 同一时刻只有一个页面对象存在，切换即销毁旧页、创建新页。
 *
 * 线程约定：
 *  - ui_goto() / ui_go_home() 可以在任意任务调用，内部会加 LVGL 锁。
 *  - 在 LVGL 事件回调里切页必须用 ui_goto_async()：回调执行期间直接
 *    销毁控件（尤其是触发事件的那个控件的父链）在 LVGL 里是不安全的。
 */
#pragma once

#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UI_PAGE_HOME = 0,
    UI_PAGE_CAMERA,
    UI_PAGE_PHOTOS,
    UI_PAGE_MUSIC,
    UI_PAGE_SETTINGS,
    UI_PAGE_WORKMODE,       /* 工作模式：会改变整机形态的开关 */
    UI_PAGE_MODULES,        /* 外接模块：选模块的地方 */
    UI_PAGE_MOD_LED,        /* 模块控制页：WS2812 氛围灯 */
    UI_PAGE_MOD_TANK,       /* 模块控制页：履带车 */
    UI_PAGE_PCMON,          /* 副屏：上位机推过来的系统状态 */
    UI_PAGE_COUNT,
} ui_page_id_t;

/* 初始化 LVGL 端口与触摸，先显示 ERDCX 启动页，随后自动进入主菜单 */
esp_err_t ui_init(void);

/* 立即切换页面（任意任务可调）。内部按「试一次」拿 LVGL 锁，
 * 拿不到就放弃——从别的任务调用、又必须切成功时用 ui_goto_wait。 */
void ui_goto(ui_page_id_t page);

/* 同上，但最多等 timeout_ms 拿 LVGL 锁。
 * 为什么要这个：lvgl_port_lock(0) 是 try-lock，而 LVGL 任务每帧渲染都持锁
 * 十几毫秒，从 httpd 任务里用 ui_goto() 切页大约有一半会静默失败。 */
void ui_goto_wait(ui_page_id_t page, uint32_t timeout_ms);

/* 就地推迟到下一次 LVGL 处理时切页（事件回调里用这个） */
void ui_goto_async(ui_page_id_t page);

/*
 * 从别的任务（httpd / 蓝牙回调…）请求切页：拿锁只为了**投递**，真正的
 * 销毁 + 重建留给 LVGL 任务自己做。
 *
 * 为什么不直接用 ui_goto_wait：页面的 create 是几百个 lv_obj_create，整个
 * 过程都在 LVGL 锁里。放着 LVGL 任务自己干没事（它本来就在锁内跑），但让
 * httpd 任务拿着锁建页面，LVGL 任务就进不来——触摸读取和渲染一起停摆几十
 * 毫秒，手感上是"点了没反应"。这里只投递，锁的持有时间降到微秒级。
 */
void ui_goto_deferred(ui_page_id_t page, uint32_t timeout_ms);

/* 回到主菜单 */
void ui_go_home(void);
void ui_go_home_async(void);

/* 当前页面 id */
ui_page_id_t ui_current_page(void);

/*---------------------------------------------------------------------------
 * 页面模块实现。ui.c 通过下表调用，每个页面都是"create 返回外壳、destroy
 * 负责善后"这一对。
 *-------------------------------------------------------------------------*/
lv_obj_t *page_home_create(lv_obj_t *parent);
void      page_home_destroy(void);

lv_obj_t *page_camera_create(lv_obj_t *parent);
void      page_camera_destroy(void);

lv_obj_t *page_photos_create(lv_obj_t *parent);
void      page_photos_destroy(void);

lv_obj_t *page_music_create(lv_obj_t *parent);
void      page_music_destroy(void);

lv_obj_t *page_settings_create(lv_obj_t *parent);
void      page_settings_destroy(void);

lv_obj_t *page_workmode_create(lv_obj_t *parent);
void      page_workmode_destroy(void);

lv_obj_t *page_modules_create(lv_obj_t *parent);
void      page_modules_destroy(void);

lv_obj_t *page_mod_led_create(lv_obj_t *parent);
void      page_mod_led_destroy(void);

lv_obj_t *page_mod_tank_create(lv_obj_t *parent);
void      page_mod_tank_destroy(void);

lv_obj_t *page_pcmon_create(lv_obj_t *parent);
void      page_pcmon_destroy(void);

/* 主菜单按钮触发的动作，供 page_home.c 使用 */
void ui_open_photos(void);
void ui_open_music(void);
void ui_open_settings(void);
void ui_open_workmode(void);
void ui_open_modules(void);
void ui_open_mod_led(void);
void ui_open_mod_tank(void);
void ui_open_pcmon(void);

#ifdef __cplusplus
}
#endif
