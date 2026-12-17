/*
 * lckfb_bsp.c — 立创·实战派 ESP32-S3 板级支持实现
 *
 * 硬件参数移植自立创官方示例 14-handheld/main/esp32_s3_szp.c（已在该板验证）。
 * 错误处理策略改为「返回错误码 + 记日志」，不在此层中止启动。
 */
#include <stdlib.h>
#include <string.h>

#include "lckfb_bsp.h"

#include "esp_check.h"
#include "esp_log.h"
#include "esp_heap_caps.h"

#include "driver/i2c.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "driver/sdmmc_host.h"

#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_touch_ft5x06.h"
#include "esp_lvgl_port.h"


#include "esp_camera.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"

static const char *TAG = "bsp";

/*==============================================================================
 * I2C
 *============================================================================*/
esp_err_t bsp_i2c_init(void)
{
    i2c_config_t conf = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = BSP_I2C_SDA,
        .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_io_num = BSP_I2C_SCL,
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = BSP_I2C_FREQ_HZ,
    };
    ESP_RETURN_ON_ERROR(i2c_param_config(BSP_I2C_NUM, &conf), TAG, "i2c param config failed");
    ESP_RETURN_ON_ERROR(i2c_driver_install(BSP_I2C_NUM, conf.mode, 0, 0, 0), TAG, "i2c driver install failed");
    return ESP_OK;
}

esp_err_t bsp_i2c_write(uint8_t dev_addr, uint8_t reg, uint8_t value)
{
    uint8_t buf[2] = {reg, value};
    return i2c_master_write_to_device(BSP_I2C_NUM, dev_addr, buf, sizeof(buf),
                                      pdMS_TO_TICKS(1000));
}

esp_err_t bsp_i2c_read(uint8_t dev_addr, uint8_t reg, uint8_t *out, size_t len)
{
    return i2c_master_write_read_device(BSP_I2C_NUM, dev_addr, &reg, 1, out, len,
                                        pdMS_TO_TICKS(1000));
}

/*==============================================================================
 * PCA9557 IO 扩展芯片
 *
 * 这块芯片控制着 LCD 片选、功放使能和摄像头电源，是 I2C 上最关键的器件：
 * 它一旦不响应，屏幕注定点不亮。所以每次失败都要留下明确日志。
 *============================================================================*/
esp_err_t bsp_pca9557_set(uint8_t bit, uint8_t level)
{
    uint8_t value = 0;
    esp_err_t err = bsp_i2c_read(BSP_PCA9557_ADDR, BSP_PCA9557_REG_OUTPUT, &value, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PCA9557 read failed: %s", esp_err_to_name(err));
        return err;
    }
    value = level ? (value | bit) : (value & ~bit);
    err = bsp_i2c_write(BSP_PCA9557_ADDR, BSP_PCA9557_REG_OUTPUT, value);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PCA9557 write failed: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t bsp_lcd_cs(uint8_t level)     { return bsp_pca9557_set(BSP_PCA9557_LCD_CS, level); }
esp_err_t bsp_pa_en(uint8_t level)      { return bsp_pca9557_set(BSP_PCA9557_PA_EN, level); }
esp_err_t bsp_dvp_pwdn(uint8_t level)   { return bsp_pca9557_set(BSP_PCA9557_DVP_PWDN, level); }

esp_err_t bsp_pca9557_init(void)
{
    /* 先写输出寄存器，再把 bit0~2 配成输出。引脚在配置为输出的瞬间就会
     * 输出寄存器里的值，所以顺序不能反。 */
    ESP_RETURN_ON_ERROR(bsp_i2c_write(BSP_PCA9557_ADDR, BSP_PCA9557_REG_OUTPUT,
                                      BSP_PCA9557_DEFAULT_OUTPUT),
                        TAG, "PCA9557 output init failed (chip not responding?)");
    ESP_RETURN_ON_ERROR(bsp_i2c_write(BSP_PCA9557_ADDR, BSP_PCA9557_REG_CONFIG,
                                      BSP_PCA9557_DEFAULT_CONFIG),
                        TAG, "PCA9557 config init failed");
    return ESP_OK;
}

/*==============================================================================
 * 背光（LEDC PWM）
 *============================================================================*/
esp_err_t bsp_backlight_set(int percent)
{
    if (percent < 0) {
        percent = 0;
    } else if (percent > 100) {
        percent = 100;
    }
    /* 10bit 满量程 1023。配合 output_invert=true，1023 对应引脚输出低电平，
     * 也就是背光最亮（见头文件里 P 沟道 MOS 的说明）。 */
    uint32_t duty = (1023u * (uint32_t)percent) / 100u;
    ESP_RETURN_ON_ERROR(ledc_set_duty(LEDC_LOW_SPEED_MODE, BSP_LCD_LEDC_CH, duty),
                        TAG, "backlight set duty failed");
    ESP_RETURN_ON_ERROR(ledc_update_duty(LEDC_LOW_SPEED_MODE, BSP_LCD_LEDC_CH),
                        TAG, "backlight update duty failed");
    return ESP_OK;
}

static bool s_backlight_ready = false;

esp_err_t bsp_backlight_init(void)
{
    if (s_backlight_ready) {
        return ESP_OK;
    }
    const ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = BSP_LCD_LEDC_RES,
        .timer_num = BSP_LCD_LEDC_TIMER,
        .freq_hz = BSP_LCD_LEDC_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    const ledc_channel_config_t channel = {
        .gpio_num = BSP_LCD_BACKLIGHT,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = BSP_LCD_LEDC_CH,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = BSP_LCD_LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
        .flags.output_invert = true,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer), TAG, "backlight timer config failed");
    ESP_RETURN_ON_ERROR(ledc_channel_config(&channel), TAG, "backlight channel config failed");
    s_backlight_ready = true;

    /* 只配置，不点亮。面板复位后 GRAM 里是上电随机值，这时候把灯点起来
     * 看到的就是一片花屏。点亮交给 bsp_display_init()：它刷黑 GRAM、
     * 打开显示之后才点灯。 */
    return bsp_backlight_set(0);
}

/*==============================================================================
 * 按键（Boot 键，GPIO0，低电平有效）
 *============================================================================*/
static bool s_boot_button_ready = false;

esp_err_t bsp_boot_button_init(void)
{
    if (s_boot_button_ready) {
        return ESP_OK;
    }
    const gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << BSP_BOOT_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        /* 板上已经有上拉（按键另一端接地），内部再开一个只是多一层保险：
         * GPIO0 是 strapping 脚，上电瞬间的采样电平不该被这里的配置影响 */
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,     /* 轮询就够了，不占用中断资源 */
    };
    ESP_RETURN_ON_ERROR(gpio_config(&cfg), TAG, "boot button gpio config failed");
    s_boot_button_ready = true;
    return ESP_OK;
}

bool bsp_boot_button_pressed(void)
{
    if (!s_boot_button_ready) {
        return false;
    }
    return gpio_get_level(BSP_BOOT_BUTTON_GPIO) == 0;
}

/*==============================================================================
 * LCD + LVGL
 *============================================================================*/
static esp_lcd_panel_io_handle_t s_io_handle = NULL;
static esp_lcd_panel_handle_t    s_panel_handle = NULL;
static esp_lcd_touch_handle_t    s_touch_handle = NULL;
static lv_disp_t                *s_lvgl_disp = NULL;
static lv_indev_t               *s_lvgl_indev = NULL;

static esp_err_t lcd_panel_init(void)
{
    const spi_bus_config_t buscfg = {
        .sclk_io_num = BSP_LCD_SPI_CLK,
        .mosi_io_num = BSP_LCD_SPI_MOSI,
        .miso_io_num = GPIO_NUM_NC,
        .quadwp_io_num = GPIO_NUM_NC,
        .quadhd_io_num = GPIO_NUM_NC,
        /* 官方示例取 320*40*2：够 LVGL 一次刷 40 行即可，无需开满整屏，
         * 能省下 DMA 描述符。 */
        .max_transfer_sz = BSP_LCD_H_RES * 40 * sizeof(uint16_t),
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(BSP_LCD_HOST, &buscfg, SPI_DMA_CH_AUTO),
                        TAG, "LCD SPI bus init failed");

    const esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = BSP_LCD_DC,
        /* 片选在 PCA9557 上，这里必须留空，否则 esp_lcd 会和扩展芯片抢这个脚 */
        .cs_gpio_num = GPIO_NUM_NC,
        .pclk_hz = BSP_LCD_PIXEL_CLOCK_HZ,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = BSP_LCD_SPI_MODE,
        .trans_queue_depth = 10,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)BSP_LCD_HOST,
                                                 &io_config, &s_io_handle),
                        TAG, "new panel io failed");

    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = GPIO_NUM_NC,          /* 板上没有接 RST，靠软复位 */
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = BSP_LCD_BITS_PER_PIXEL,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7789(s_io_handle, &panel_config, &s_panel_handle),
                        TAG, "new ST7789 panel failed");

    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_panel_handle), TAG, "panel reset failed");
    /* 复位之后立刻拉低片选并一直保持——面板收不到片选就会忽略所有指令，
     * 这正是“背光亮但屏幕全黑”的一个典型原因。 */
    ESP_RETURN_ON_ERROR(bsp_lcd_cs(0), TAG, "LCD CS assert failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel_handle), TAG, "panel init failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(s_panel_handle, true), TAG, "panel invert failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_swap_xy(s_panel_handle, true), TAG, "panel swap_xy failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_mirror(s_panel_handle, true, false), TAG, "panel mirror failed");
    return ESP_OK;
}

/*
 * 把整屏刷成纯黑。
 *
 * 面板复位后 GRAM 里是上电随机值，只要面板处于显示状态、背光又亮着，
 * 屏幕上就是一片花屏——它会一直持续到 LVGL 画出第一帧（中间还隔着挂
 * TF 卡、LVGL 初始化，实测约一秒）。这里先刷黑，把这段窗口变成黑屏。
 *
 * 纯黑在 RGB565 里是全 0，无论 LV_COLOR_16_SWAP 怎么换字节序都是黑，
 * 所以可以直接 memset 而不用管字节序。
 */
static esp_err_t lcd_clear_black(void)
{
    enum { CHUNK_LINES = 20 };      /* 320*20*2 = 12.8KB，在 max_transfer_sz 之内 */
    const size_t px = (size_t)BSP_LCD_H_RES * CHUNK_LINES;

    uint16_t *buf = heap_caps_malloc(px * sizeof(uint16_t), MALLOC_CAP_DMA);
    if (buf == NULL) {
        return ESP_ERR_NO_MEM;
    }
    memset(buf, 0, px * sizeof(uint16_t));

    esp_err_t err = ESP_OK;
    for (int y = 0; y < BSP_LCD_V_RES && err == ESP_OK; y += CHUNK_LINES) {
        err = esp_lcd_panel_draw_bitmap(s_panel_handle, 0, y,
                                        BSP_LCD_H_RES, y + CHUNK_LINES, buf);
    }
    free(buf);
    return err;
}

esp_err_t bsp_display_init(void)
{
    /* 幂等：app_main 在启动最开始就已经配置过（那时只配置不点亮）。
     * 这里再调一次只是确认 PWM 通道可用。 */
    esp_err_t berr = bsp_backlight_init();
    if (berr != ESP_OK) {
        ESP_LOGE(TAG, "backlight init failed: %s", esp_err_to_name(berr));
    }

    esp_err_t err = lcd_panel_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LCD panel init failed: %s — forcing the backlight on so the "
                 "fault stays visible (bright screen = firmware alive, even here)",
                 esp_err_to_name(err));
        bsp_backlight_set(100);
        return err;
    }

    /*
     * 顺序是这里的关键，反过来就会开机闪一下花屏：
     *
     *   1. 先刷黑 GRAM —— 此时显示还没打开，写进去谁也看不见
     *   2. 再 DISPON    —— 打开显示的瞬间整屏已经是黑的
     *   3. 最后点背光   —— 这时候屏幕内容已经是确定的了
     *
     * 原来写成 DISPON → 刷黑，于是从打开显示到刷完那几十毫秒里，
     * 屏幕上是 GRAM 的上电随机值（那时背光早就亮着了，是启动第一条
     * 硬件动作点起来的），就是开机那一闪而过的花屏。
     */
    err = lcd_clear_black();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "clear panel failed: %s (screen may show noise until first draw)",
                 esp_err_to_name(err));
    }

    err = esp_lcd_panel_disp_on_off(s_panel_handle, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "panel display on failed: %s", esp_err_to_name(err));
        bsp_backlight_set(100);
        return err;
    }

    /* GRAM 已刷黑、显示已开，现在点灯不会闪 */
    return bsp_backlight_set(100);
}

void *bsp_display_get_lvgl_disp(void)
{
    return s_lvgl_disp;
}

static esp_err_t touch_init(void)
{
    esp_lcd_touch_config_t tp_cfg = {
        /* 触摸面板与 LCD 是旋转 90° 的关系，x/y 上限要互换 */
        .x_max = BSP_LCD_V_RES,
        .y_max = BSP_LCD_H_RES,
        .rst_gpio_num = GPIO_NUM_NC,
        .int_gpio_num = GPIO_NUM_NC,
        .levels = { .reset = 0, .interrupt = 0 },
        .flags = { .swap_xy = 1, .mirror_x = 1, .mirror_y = 0 },
    };
    esp_lcd_panel_io_handle_t tp_io = NULL;
    esp_lcd_panel_io_i2c_config_t tp_io_cfg = ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG();
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c((esp_lcd_i2c_bus_handle_t)BSP_I2C_NUM,
                                                 &tp_io_cfg, &tp_io),
                        TAG, "touch panel io create failed");
    ESP_RETURN_ON_ERROR(esp_lcd_touch_new_i2c_ft5x06(tp_io, &tp_cfg, &s_touch_handle),
                        TAG, "FT5x06 touch create failed (not detected?)");
    return ESP_OK;
}

/*---------------------------------------------------------------------------
 * 触摸输入参数
 *-------------------------------------------------------------------------*/
/*
 * 面板没接 INT 引脚（tp_cfg.int_gpio_num = NC），esp_lcd_touch 只能靠 LVGL 的
 * 读定时器轮询，周期就是 LV_INDEV_DEF_READ_PERIOD（30ms）。
 *
 * 30ms 对"一直按住不放"没影响，但对**轻点**是硬伤：一次快速点击的实际按压
 * 常常只有 20~30ms，正好落在两次采样之间，整拍被错过——表现出来就是"有时候
 * 点得动、有时候点不动，得点两次"。
 *
 * 改成 10ms（100Hz）。代价是每拍一次 I2C 读：FT5x06 一次读 1+5*6 字节，
 * 400kHz 下约 1ms，占空比 10%，正好和触摸芯片自己 100Hz 的报点率对齐——
 * 再快也没有新数据了。
 */
#define BSP_TOUCH_READ_PERIOD_MS 10

/*
 * 拖动门限 10 → 18px。
 *
 * LVGL 默认 LV_INDEV_DEF_SCROLL_LIMIT = 10，而这个宏写死在 lv_hal_indev.h、
 * Kconfig 里没有，只能在运行时改驱动结构体。判定逻辑是：按下后指针累计位移
 * 超过 scroll_limit 就进入拖动，立刻给被按的控件发 LV_EVENT_PRESS_LOST——
 * 按钮的 CLICKED 永远不会来。2.4 寸屏上手指落下时那点滚动很容易超过 10px，
 * 于是"明明按在按钮上却没反应"。
 *
 * 本工程几乎所有页面根容器都 clear 了 SCROLLABLE，真正要滚列表的只有相册和
 * 音乐列表，18px 对它们仍然好拖。
 */
#define BSP_TOUCH_SCROLL_LIMIT   18

static void touch_indev_tune(lv_indev_t *indev)
{
    if (indev == NULL || indev->driver == NULL) {
        return;
    }
    if (indev->driver->read_timer != NULL) {
        lv_timer_set_period(indev->driver->read_timer, BSP_TOUCH_READ_PERIOD_MS);
    }
    indev->driver->scroll_limit = BSP_TOUCH_SCROLL_LIMIT;
    ESP_LOGI(TAG, "touch: read every %dms, scroll limit %dpx",
             BSP_TOUCH_READ_PERIOD_MS, BSP_TOUCH_SCROLL_LIMIT);
}

esp_err_t bsp_lvgl_start(void)
{
    ESP_RETURN_ON_FALSE(s_panel_handle != NULL, ESP_ERR_INVALID_STATE, TAG,
                        "call bsp_display_init() before bsp_lvgl_start()");

    lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    /*
     * 往上提栈。默认只有 4096（esp_lvgl_port 给"轻量 UI"的预设），但本工程
     * 在 LVGL 任务里做的事已经远超这个预期：相册页要跑 esp_jpeg 解码、
     * FATFS 的 opendir/readdir、以及删除后整棵缩略图控件树的重建。
     * 这些都是深调用链，栈溢出会直接复位，而且现场看不出是这个原因。
     */
    lvgl_cfg.task_stack = 6144;
    /*
     * 优先级 4 → 6。**触摸读取就发生在这个任务里**（esp_lvgl_port 的 indev
     * 读回调由 lv_timer_handler 调用，整段在 LVGL 锁内），所以它的调度优先级
     * 直接决定"点了多久才有反应"。
     *
     * 原来 4 比下面这些都低或持平，于是只要它们在跑，触摸就被压着：
     *   - httpd 任务 5（HTTPD_DEFAULT_CONFIG）：/api/frame.jpg 一次 VGA q90
     *     软编码是几百毫秒，手机轮询期间正好压在触摸上；
     *   - 音频解码 4（AUDIO_TASK_PRIO）；
     *   - 取景任务 3（cam_preview，15fps 缩放 + 触发整屏重绘）。
     *
     * 提到 6 之后 LVGL 能抢占这些任务；它自己每轮 lv_timer_handler 之后都会
     * vTaskDelay 让出 CPU，不会反过来把它们饿死（WiFi/lwIP 是 18~23，仍在上面）。
     */
    lvgl_cfg.task_priority = 6;
    ESP_RETURN_ON_ERROR(lvgl_port_init(&lvgl_cfg), TAG, "lvgl port init failed");

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = s_io_handle,
        .panel_handle = s_panel_handle,
        .buffer_size = BSP_LCD_H_RES * BSP_LCD_DRAW_BUF_HEIGHT,
        .double_buffer = true,
        .hres = BSP_LCD_H_RES,
        .vres = BSP_LCD_V_RES,
        .monochrome = false,
        /* 必须与 lcd_panel_init() 里的 swap_xy / mirror 保持一致，
         * 否则画面方向对了但触摸坐标会错位。 */
        .rotation = {
            .swap_xy = true,
            .mirror_x = true,
            .mirror_y = false,
        },
        .flags = {
            .buff_dma = true,      /* 注意：buff_dma 与 buff_spiram 不能同时为 true */
            .buff_spiram = false,
        },
    };
    s_lvgl_disp = lvgl_port_add_disp(&disp_cfg);
    ESP_RETURN_ON_FALSE(s_lvgl_disp != NULL, ESP_FAIL, TAG, "lvgl add disp failed");

    if (touch_init() == ESP_OK) {
        const lvgl_port_touch_cfg_t touch_cfg = {
            .disp = s_lvgl_disp,
            .handle = s_touch_handle,
        };
        s_lvgl_indev = lvgl_port_add_touch(&touch_cfg);
        if (s_lvgl_indev == NULL) {
            ESP_LOGW(TAG, "lvgl add touch failed; UI will be read-only");
        } else {
            /* 采样率与拖动门限见 touch_indev_tune 上方的注释 */
            touch_indev_tune(s_lvgl_indev);
        }
    } else {
        ESP_LOGW(TAG, "touch not available; UI will be read-only");
    }

    return ESP_OK;
}

/* 当前是不是翻着的。面板上电时是 (mirror_x=true, mirror_y=false)，
 * "翻过来"就是把它取反——MX/MY 同时反 = 旋转 180° */
static bool s_flipped = false;

esp_err_t bsp_lvgl_set_flip(bool upside_down)
{
    ESP_RETURN_ON_FALSE(s_panel_handle != NULL, ESP_ERR_INVALID_STATE, TAG,
                        "display not initialized");
    ESP_RETURN_ON_FALSE(s_lvgl_disp != NULL, ESP_ERR_INVALID_STATE, TAG,
                        "call bsp_lvgl_start() first");
    if (upside_down == s_flipped) {
        return ESP_OK;              /* 幂等：每 200ms 轮询一次，别每次都翻 */
    }

    if (!lvgl_port_lock(0)) {
        return ESP_ERR_TIMEOUT;
    }

    /*
     * 面板：走 LVGL 的旋转接口，**不要直接调 esp_lcd_panel_mirror()**。
     *
     * MADCTL 管的是"写进来的像素落到 GRAM 的哪个地址"，不是"屏幕上怎么扫"。
     * 所以只翻 MX/MY 的话，**已经显示着的这一屏一个像素都不会动**——必须让
     * LVGL 把整屏重画一遍，新写进去的像素才会按新的映射落位。只改寄存器不
     * 重画，看上去就是"翻转没生效"。
     *
     * lv_disp_set_rotation() → lv_disp_drv_update() 正好把两件事一起做了，
     * 结尾依次是：整屏失效 + 全树 layout 失效 + drv_update_cb。而
     * esp_lvgl_port 的 drv_update_cb 按 disp_cfg.rotation（= swap_xy/mirror_x
     * /mirror_y = true/true/false，和 lcd_panel_init() 里写死的那组一致）算出
     * ROT_180 的镜像位 = (!true, !false) = (false, true)，正是我们要的 180°。
     *
     * 另外：LVGL 只在 sw_rotate 置位时才做软件旋转，而 esp_lvgl_port 从不设它，
     * 所以这里的 rotated 标志**只**驱动 MADCTL，画布依旧是 320x240，没有额外
     * 的每帧重绘开销。
     */
    lv_disp_set_rotation(s_lvgl_disp, upside_down ? LV_DISP_ROT_180 : LV_DISP_ROT_NONE);

    /*
     * 触摸：FT6336 是**另一颗芯片**，面板翻它不会跟着翻，得单独告诉它，
     * 否则画面对着、手指却按在镜像的位置上。
     * 它的初值和面板一致（swap_xy=1, mirror_x=1, mirror_y=0），所以加同样的
     * 180° 就行——两边永远同步，这正是"改一个必须改另一个"的地方。
     *
     * 这里不能指望 esp_lvgl_port 代劳：它的触摸读回调只看得到
     * esp_lcd_touch_get_coordinates() 的结果，完全不看 driver->rotated
     * （只有 USB HID 鼠标那条路会自己按 rotated 换算）。
     */
    if (s_touch_handle != NULL) {
        esp_lcd_touch_set_mirror_x(s_touch_handle, !upside_down);
        esp_lcd_touch_set_mirror_y(s_touch_handle, upside_down);
    }

    lvgl_port_unlock();

    s_flipped = upside_down;
    ESP_LOGI(TAG, "画面%s", upside_down ? "翻转 180°" : "恢复正立");
    return ESP_OK;
}

/*==============================================================================
 * TF 卡
 *============================================================================*/
static sdmmc_card_t *s_card = NULL;
static bool s_sd_mounted = false;

/*
 * host + slot 的配置**只有这一份**，两条路共用：挂 FATFS（bsp_sdcard_mount）
 * 和只建卡不挂文件系统（bsp_sdcard_card_init，U 盘模式用）。
 * 各写一份迟早会改漏一处，而这里改漏的代价很大——见下面引脚的注释。
 */
static void sdcard_config(sdmmc_host_t *host, sdmmc_slot_config_t *slot)
{
    /*
     * 这两个宏都展开成 `{ ... }` 花括号初始化列表，**只能在声明时用**，
     * 不能写成 `*host = SDMMC_HOST_DEFAULT();`（那不是合法的 C）。
     * 所以先各自声明一个，再拷出去。
     */
    const sdmmc_host_t h = SDMMC_HOST_DEFAULT();       /* slot 1 */
    const sdmmc_slot_config_t s = SDMMC_SLOT_CONFIG_DEFAULT();
    *host = h;
    *slot = s;

    /*
     * 必须显式指定引脚。ESP32-S3 的 SDMMC_SLOT_CONFIG_DEFAULT() 会填入
     * clk=GPIO14、cmd=GPIO15、d0=GPIO2，而本板上：
     *   GPIO2  = 整板 I2C 的 SCL（PCA9557 / QMI8658 / 触摸 / ES8311 / 摄像头 SCCB）
     *   GPIO15 = 摄像头 DVP_D4
     *   GPIO14 = I2S_BCLK
     * 挂载失败后这些引脚会一直停在 SDMMC 功能上不恢复，I2C 与摄像头会双双失效。
     */
    slot->clk = BSP_SD_CLK_IO;
    slot->cmd = BSP_SD_CMD_IO;
    slot->d0 = BSP_SD_DAT0_IO;
    slot->d1 = GPIO_NUM_NC;
    slot->d2 = GPIO_NUM_NC;
    slot->d3 = GPIO_NUM_NC;
    slot->d4 = GPIO_NUM_NC;
    slot->d5 = GPIO_NUM_NC;
    slot->d6 = GPIO_NUM_NC;
    slot->d7 = GPIO_NUM_NC;
    slot->width = 1;                                   /* 1-line SD 模式 */
    slot->flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
}

/* IDF 内部就是这么收尾的：带参数的新版 deinit 和旧版二选一 */
static void sdcard_host_deinit(const sdmmc_host_t *host)
{
    if (host->flags & SDMMC_HOST_FLAG_DEINIT_ARG) {
        host->deinit_p(host->slot);
    } else {
        (*host->deinit)();
    }
}

esp_err_t bsp_sdcard_mount(void)
{
    if (s_sd_mounted) {
        return ESP_OK;
    }

    const esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 8,
        .allocation_unit_size = 8 * 1024,
    };

    sdmmc_host_t host;
    sdmmc_slot_config_t slot;
    sdcard_config(&host, &slot);

    esp_err_t err = esp_vfs_fat_sdmmc_mount(BSP_SD_MOUNT_POINT, &host, &slot,
                                            &mount_config, &s_card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "TF card mount failed: %s", esp_err_to_name(err));
        s_card = NULL;
        return err;
    }
    s_sd_mounted = true;
    ESP_LOGI(TAG, "TF card mounted at %s", BSP_SD_MOUNT_POINT);
    return ESP_OK;
}

/*
 * 只把卡初始化到"能读扇区"，**不挂 FATFS**。
 *
 * 为什么需要这条独立的路：U 盘模式要把**裸块设备**交给 TinyUSB，而
 * esp_vfs_fat_sdcard_unmount() 内部会 `call_host_deinit(&card->host); free(card);`
 * ——卸载之后主机被 deinit、卡结构体被 free，根本没有东西可以交给 TinyUSB。
 * 所以进 U 盘模式时的顺序是：卸 FATFS → 用这个函数重新建卡 → 交给 TinyUSB。
 *
 * 注意**不要**像官方例程那样 `while (sdmmc_card_init(...))` 无限重试：
 * 这里是从界面点进来的，没插卡就要立刻报错回去，不能把界面卡住。
 */
esp_err_t bsp_sdcard_card_init(void)
{
    if (s_card != NULL) {
        return ESP_OK;
    }

    sdmmc_host_t host;
    sdmmc_slot_config_t slot;
    sdcard_config(&host, &slot);

    sdmmc_card_t *card = malloc(sizeof(sdmmc_card_t));
    ESP_RETURN_ON_FALSE(card != NULL, ESP_ERR_NO_MEM, TAG, "no mem for sdmmc_card_t");

    bool host_up = false;
    esp_err_t err = (*host.init)();
    if (err == ESP_OK) {
        host_up = true;
        err = sdmmc_host_init_slot(host.slot, &slot);
    }
    if (err == ESP_OK) {
        err = sdmmc_card_init(&host, card);
    }
    if (err != ESP_OK) {
        /* 失败要收干净：主机没 deinit 的话，下次进模式 (*host.init)() 会报
         * "already initialized"，引脚也会一直停在 SDMMC 功能上 */
        if (host_up) {
            sdcard_host_deinit(&host);
        }
        free(card);
        ESP_LOGW(TAG, "TF card init failed: %s", esp_err_to_name(err));
        return err;
    }

    s_card = card;
    ESP_LOGI(TAG, "TF card initialized (raw, no filesystem)");
    return ESP_OK;
}

/* 释放 bsp_sdcard_card_init() 建的卡。**只在没挂 FATFS 时用**——
 * 走着 FATFS 的那条路要调 bsp_sdcard_unmount()，它自己会收尾。 */
void bsp_sdcard_card_deinit(void)
{
    if (s_card == NULL) {
        return;
    }
    sdcard_host_deinit(&s_card->host);
    free(s_card);
    s_card = NULL;
}

esp_err_t bsp_sdcard_unmount(void)
{
    if (!s_sd_mounted) {
        /* 卡是用 bsp_sdcard_card_init() 建的（U 盘模式那条路）——这里也顺手
         * 收掉，免得调用方以为"卸载过了"就把卡泄漏在那儿 */
        bsp_sdcard_card_deinit();
        return ESP_OK;
    }
    esp_err_t err = esp_vfs_fat_sdcard_unmount(BSP_SD_MOUNT_POINT, s_card);
    if (err == ESP_OK) {
        s_sd_mounted = false;
        s_card = NULL;
    }
    return err;
}

bool bsp_sdcard_is_mounted(void)
{
    return s_sd_mounted;
}

sdmmc_card_t *bsp_sdcard_get_card(void)
{
    return s_card;
}

/*==============================================================================
 * 摄像头
 *============================================================================*/
static bool s_camera_ready = false;

esp_err_t bsp_camera_init(void)
{
    if (s_camera_ready) {
        return ESP_OK;
    }

    /* 拉低 DVP_PWDN 给摄像头上电，等电源稳定后再做 SCCB 探测 */
    ESP_RETURN_ON_ERROR(bsp_dvp_pwdn(0), TAG, "camera power on failed");
    vTaskDelay(pdMS_TO_TICKS(100));

    camera_config_t config = {
        .ledc_channel = LEDC_CHANNEL_1,
        .ledc_timer = LEDC_TIMER_1,
        .pin_d0 = BSP_CAM_PIN_D0,
        .pin_d1 = BSP_CAM_PIN_D1,
        .pin_d2 = BSP_CAM_PIN_D2,
        .pin_d3 = BSP_CAM_PIN_D3,
        .pin_d4 = BSP_CAM_PIN_D4,
        .pin_d5 = BSP_CAM_PIN_D5,
        .pin_d6 = BSP_CAM_PIN_D6,
        .pin_d7 = BSP_CAM_PIN_D7,
        .pin_xclk = BSP_CAM_PIN_XCLK,
        .pin_pclk = BSP_CAM_PIN_PCLK,
        .pin_vsync = BSP_CAM_PIN_VSYNC,
        .pin_href = BSP_CAM_PIN_HREF,
        /* -1 表示复用 bsp_i2c_init() 已经装好的 I2C 端口，不再单独建 SCCB 总线 */
        .pin_sccb_sda = -1,
        .pin_sccb_scl = BSP_I2C_SCL,
        .sccb_i2c_port = BSP_I2C_NUM,
        .pin_pwdn = -1,          /* 电源由 PCA9557 控制 */
        .pin_reset = -1,
        .xclk_freq_hz = BSP_CAM_XCLK_FREQ_HZ,
        .pixel_format = PIXFORMAT_RGB565,
        /*
         * 按 VGA 分配帧缓冲。GC0308 是 30 万像素的传感器，640x480 才是它的
         * 原生分辨率，拍照要用这个尺寸。
         *
         * 帧缓冲的大小是在这里定死的（esp_camera_init 按 frame_size 分配），
         * 运行时改不了，所以必须一开始就按最大的来——不能等拍照时才发现缓冲
         * 装不下。代价是 2 个 614KB 的缓冲常驻 PSRAM（原来是 2 x 153KB）。
         *
         * 实际输出尺寸在下面用 set_framesize() 降回 QVGA 给预览用。
         */
        .frame_size = FRAMESIZE_VGA,
        .jpeg_quality = 12,
        .fb_count = 2,
        .fb_location = CAMERA_FB_IN_PSRAM,
        .grab_mode = CAMERA_GRAB_WHEN_EMPTY,
    };

    /*
     * Keep PSRAM DMA disabled: this project's 64-byte cache lines are not
     * compatible with the managed camera driver's PSRAM cache-sync alignment.
     * The 16 KB DMA-buffer limit in sdkconfig.defaults keeps the driver's
     * internal staging buffer to 15 KB for VGA RGB565, below available heap.
     */
    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_camera_init failed: %s", esp_err_to_name(err));
        bsp_dvp_pwdn(1);
        return err;
    }

    sensor_t *s = esp_camera_sensor_get();
    if (s != NULL && s->id.PID == GC0308_PID) {
        /* 关闭水平镜像；预览和拍摄照片都使用传感器输出方向。 */
        s->set_hmirror(s, 0);
    }
    /*
     * 传感器**全程**跑 VGA(640x480)，不再切回 QVGA。
     *
     * 曾经试过"缓冲按 VGA 分配、平时输出 QVGA、拍照时切上去"，不成立：
     * cam_hal 在 ISR 里会校验收到帧的长度和配置的 fb_size 是否相等
     * （driver/cam_hal.c），不相等就不把帧入队，而且那块缓冲还会被永久
     * 标记成占用——几帧之后所有缓冲卡死，取帧一直超时，最后中断看门狗复位。
     *
     * 所以只能全程一种尺寸，预览那一路由 app_camera.c 自己在软件里缩一半
     * （downscale_half），效果和传感器抽样出来的 QVGA 差不多。
     */

    s_camera_ready = true;
    ESP_LOGI(TAG, "camera ready");
    return ESP_OK;
}

esp_err_t bsp_camera_deinit(void)
{
    if (!s_camera_ready) {
        return ESP_OK;
    }
    esp_camera_deinit();
    /* SCCB 复用 I2C 端口 0，由 board 层持有，不会被 camera 关掉 */
    bsp_dvp_pwdn(1);
    s_camera_ready = false;
    return ESP_OK;
}
