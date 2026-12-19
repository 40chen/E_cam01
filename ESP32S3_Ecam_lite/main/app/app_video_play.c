/*
 * app_video_play.c — MJPEG AVI 机内回放
 *
 * 只读 app_video.c 写出来的那种 AVI：视频 MJPG + 音频 16kHz/16bit mono PCM，
 * 结尾带 idx1。解析索引后按帧解码，音轨交给 app_sound 的流式 I2S TX 通道。
 *
 * 资源约定：
 *  - 解码缓冲两块 RGB565（QVGA 共约 307KB），常驻 PSRAM；播放结束后不释放，
 *    留给界面继续显示最后一帧，下次 start 复用（尺寸变化时才重分配）；
 *  - 索引一次读入 PSRAM（最多 8192 条 × 12B ≈ 96KB），不逐帧随机扫 movi；
 *  - 音视频共用一个 FILE*，读写都过 s_file_lock；
 *  - 解码任务优先级 4、绑 core 0，低于 LVGL(6)，不抢触摸；
 *  - 音频任务优先级 5，阻塞在 I2S DMA 上，用 16 深队列吸收抖动；
 *  - parse_avi() 在 LVGL 任务里被调用，LVGL 任务栈只有 6KB，所以头/索引扫描
 *    不复用大块栈缓冲（之前的 4KB x 2 会把 LVGL 任务栈打爆，回放即重启）。
 */
#include "app_video_play.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "app_sound.h"
#include "jpeg_decoder.h"

static const char *TAG = "video_play";

#define MAX_ENTRIES        8192
#define AUDIO_QUEUE_LEN    16
#define VIDEO_TASK_STACK   6144
#define AUDIO_TASK_STACK   4096
#define DEFAULT_FRAME_US   83333          /* 12fps */
#define HDR_SCAN_BYTES     1024           /* AVI 头扫描窗口（静态区，不占任务栈） */
#define JPEG_WORK_BUF_BYTES 4096          /* tjpgd 工作区（ROM 解码器需要约 3.1KB） */

typedef struct {
    char     cc[4];
    uint32_t offset;                      /* chunk 头（fourcc+size）的绝对文件偏移 */
    uint32_t size;                        /* 数据长度，不含 8B chunk 头 */
} play_entry_t;

static FILE                *s_file = NULL;
static play_entry_t        *s_ent = NULL;
static int                  s_ent_count = 0;
static int                  s_ent_pos = 0;     /* 顺序找 00dc 条目的游标 */
static long                 s_movi_data = 0;
static uint32_t             s_frame_us = DEFAULT_FRAME_US;
static uint16_t             s_w = 320, s_h = 240;

static int                  s_vid_count = 0;
static int                  s_aud_count = 0;
static uint32_t             s_aud_total = 0;
static int                  s_vid_idx = 0;
static int                  s_aud_idx = 0;
static int                  s_aud_pos = 0;     /* 顺序找 01wb 条目的游标 */
static uint32_t             s_aud_fed = 0;

static uint8_t             *s_rgb[2] = { NULL, NULL };
static size_t               s_rgb_bytes = 0;
static uint8_t             *s_jpeg_work = NULL;
static int                  s_front = 0;

static TaskHandle_t         s_video_task = NULL;
static TaskHandle_t         s_audio_task = NULL;
static QueueHandle_t        s_audio_q = NULL;
static SemaphoreHandle_t    s_frame_ack = NULL;
static SemaphoreHandle_t    s_file_lock = NULL;

static app_video_play_cb_t  s_cb = { 0 };
static volatile bool        s_active = false;
static volatile bool        s_stop = false;
static volatile bool        s_paused = false;
static volatile bool        s_audio_quit = false;   /* 强制音频任务退出（异常收尾用） */
static bool                 s_audio_opened = false;

/* AVI 头扫描窗口放静态区：parse_avi 在 LVGL 任务（6KB 栈）里跑，字节数稍大就溢出 */
static uint8_t s_hdr[HDR_SCAN_BYTES];

/*---------------------------------------------------------------------------
 * 小工具
 *-------------------------------------------------------------------------*/
static uint32_t rd32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* 从 AVI 头里拿帧时长和尺寸；avih 在 hdrl 最前面，前 1KB 足够 */
static void parse_header(const uint8_t *buf, size_t len)
{
    for (size_t i = 0; i + 48 <= len; i++) {
        if (memcmp(buf + i, "avih", 4) != 0) {
            continue;
        }
        const uint8_t *d = buf + i + 8;    /* 跳过 fourcc + size */
        uint32_t us = rd32le(d);
        uint32_t w = rd32le(d + 32);
        uint32_t h = rd32le(d + 36);
        if (us >= 1000 && us <= 1000000) s_frame_us = us;
        if (w >= 64 && w <= 2048) s_w = (uint16_t)w;
        if (h >= 64 && h <= 2048) s_h = (uint16_t)h;
        ESP_LOGI(TAG, "avi %ux%u, %u us/frame", s_w, s_h, (unsigned)s_frame_us);
        return;
    }
    ESP_LOGW(TAG, "avih not found, assume %ux%u @12fps", s_w, s_h);
}

/* 在文件里找 "movi" fourcc，返回它后面第一个 chunk 的文件偏移。
 * 逐块扫描、保留末尾 3 字节防关键字跨块；只用静态 s_hdr，不占栈。 */
static long find_movi_pos(FILE *f, long file_size)
{
    rewind(f);
    long pos = 0;
    size_t carry = 0;
    while (pos < file_size) {
        size_t want = sizeof(s_hdr) - carry;
        if ((long)want > file_size - pos) {
            want = (size_t)(file_size - pos);
        }
        const size_t n = fread(s_hdr + carry, 1, want, f);
        if (n == 0) {
            break;
        }
        const size_t total = carry + n;
        for (size_t i = 0; i + 4 <= total; i++) {
            if (memcmp(s_hdr + i, "movi", 4) == 0) {
                const long off = pos - (long)carry + (long)i;
                return off + 4;         /* 'movi' 后面就是第一个 chunk */
            }
        }
        if (total >= 3) {
            memmove(s_hdr, s_hdr + total - 3, 3);
            carry = 3;
        } else {
            carry = total;
        }
        pos += (long)n;
        if (n < want) {
            break;
        }
    }
    return -1;
}

/* 从 movi 数据起点顺扫 chunk 头找结尾 idx1。idx1 的 size 必须刚好延续到
 * 文件末尾，这样即使 JPEG 数据里碰巧出现 "idx1" 四个字节也不会误判。 */
static bool find_movi_and_index(FILE *f, long file_size, long *idx_pos,
                                uint32_t *idx_size)
{
    long pos = s_movi_data;
    fseek(f, pos, SEEK_SET);
    while (pos + 8 <= file_size) {
        uint8_t h[8];
        if (fread(h, 1, 8, f) != 8) {
            break;
        }
        uint32_t sz = rd32le(h + 4);
        pos += 8;
        if (memcmp(h, "idx1", 4) == 0 && (sz & 15) == 0 &&
            sz > 0 && pos + (long)sz == file_size) {
            *idx_pos = pos;
            *idx_size = sz;
            return true;
        }
        if (sz > (uint32_t)(file_size - pos)) {
            break;
        }
        pos += (long)sz + (long)(sz & 1);
        fseek(f, pos, SEEK_SET);
    }
    return false;
}

/* 没有 idx1 的老文件：顺序扫 movi，把每个 chunk 当一条索引 */
static bool scan_movi(FILE *f, long file_size)
{
    long pos = s_movi_data;
    fseek(f, pos, SEEK_SET);
    while (pos + 8 <= file_size && s_ent_count < MAX_ENTRIES) {
        uint8_t h[8];
        if (fread(h, 1, 8, f) != 8) {
            break;
        }
        uint32_t sz = rd32le(h + 4);
        pos += 8;
        if (memcmp(h, "idx1", 4) == 0) {
            break;
        }
        if (sz == 0 || sz > (uint32_t)(file_size - pos)) {
            break;
        }
        play_entry_t *e = &s_ent[s_ent_count++];
        memcpy(e->cc, h, 4);
        e->offset = (uint32_t)(pos - 8);    /* chunk 头在文件里的绝对偏移 */
        e->size = sz;
        pos += (long)sz + (long)(sz & 1);
        fseek(f, pos, SEEK_SET);
    }
    return s_ent_count > 0;
}

static esp_err_t parse_avi(const char *path)
{
    s_file = fopen(path, "rb");
    if (s_file == NULL) {
        ESP_LOGE(TAG, "open failed: %s", path);
        return ESP_FAIL;
    }
    fseek(s_file, 0, SEEK_END);
    const long file_size = ftell(s_file);
    rewind(s_file);
    if (file_size < 1024) {
        fclose(s_file);
        s_file = NULL;
        return ESP_FAIL;
    }

    const size_t n = fread(s_hdr, 1, sizeof(s_hdr), s_file);
    parse_header(s_hdr, n);

    const long movi_pos = find_movi_pos(s_file, file_size);
    if (movi_pos < 0) {
        ESP_LOGW(TAG, "movi not found: %s", path);
        fclose(s_file);
        s_file = NULL;
        return ESP_FAIL;
    }
    s_movi_data = movi_pos;

    long idx_pos = -1;
    uint32_t idx_size = 0;
    if (!find_movi_and_index(s_file, file_size, &idx_pos, &idx_size)) {
        ESP_LOGW(TAG, "idx1 missing, fall back to sequential movi scan");
    }

    s_ent = heap_caps_malloc(MAX_ENTRIES * sizeof(play_entry_t), MALLOC_CAP_SPIRAM);
    if (s_ent == NULL) {
        fclose(s_file);
        s_file = NULL;
        return ESP_ERR_NO_MEM;
    }

    if (idx_pos >= 0) {
        int count = (int)(idx_size / 16);
        if (count > MAX_ENTRIES) {
            ESP_LOGW(TAG, "index truncated %d -> %d", count, MAX_ENTRIES);
            count = MAX_ENTRIES;
        }
        const size_t raw_size = (size_t)count * 16;
        uint8_t *raw = heap_caps_malloc(raw_size, MALLOC_CAP_SPIRAM);
        if (raw == NULL) {
            free(s_ent);
            s_ent = NULL;
            fclose(s_file);
            s_file = NULL;
            return ESP_ERR_NO_MEM;
        }
        fseek(s_file, idx_pos, SEEK_SET);
        if (fread(raw, 1, raw_size, s_file) != raw_size) {
            free(raw);
            free(s_ent);
            s_ent = NULL;
            fclose(s_file);
            s_file = NULL;
            return ESP_FAIL;
        }
        for (int i = 0; i < count; i++) {
            const uint8_t *p = raw + (size_t)i * 16;
            play_entry_t *e = &s_ent[s_ent_count++];
            memcpy(e->cc, p, 4);
            e->offset = rd32le(p + 8) + (uint32_t)s_movi_data;
            e->size = rd32le(p + 12);
        }
        free(raw);
    } else if (!scan_movi(s_file, file_size)) {
        free(s_ent);
        s_ent = NULL;
        fclose(s_file);
        s_file = NULL;
        return ESP_FAIL;
    }

    for (int i = 0; i < s_ent_count; i++) {
        if (memcmp(s_ent[i].cc, "00dc", 4) == 0) {
            s_vid_count++;
        } else if (memcmp(s_ent[i].cc, "01wb", 4) == 0) {
            s_aud_count++;
            s_aud_total += s_ent[i].size;
        }
    }
    if (s_vid_count == 0) {
        free(s_ent);
        s_ent = NULL;
        fclose(s_file);
        s_file = NULL;
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "%d video frames, %d audio chunks (%u bytes)",
             s_vid_count, s_aud_count, (unsigned)s_aud_total);
    return ESP_OK;
}

/* 音视频任务同时读同一个 FILE，统一从这儿走。
 * e->offset 指向 chunk 头（4B fourcc + 4B size），数据跟在头后面 8 字节。
 * 之前直接从头位置读 e->size，JPEG 开头变成 "00dc"，jd_prepare 报
 * JDR_FMT1(6) "Error in preparing JPEG image! 6"。这里读头校验一下，
 * 万一遇到 offset 直接指向数据的文件也能回退兼容。 */
static uint8_t *read_entry(const play_entry_t *e, size_t *len)
{
    if (e->size == 0 || e->size > (4 * 1024 * 1024)) {
        return NULL;
    }
    uint8_t *buf = heap_caps_malloc(e->size, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        return NULL;
    }
    bool ok = false;
    xSemaphoreTake(s_file_lock, portMAX_DELAY);
    fseek(s_file, (long)e->offset, SEEK_SET);
    uint8_t h[8];
    if (fread(h, 1, 8, s_file) == 8 && memcmp(h, e->cc, 4) == 0 &&
        rd32le(h + 4) == e->size) {
        ok = (fread(buf, 1, e->size, s_file) == e->size);
    } else {
        fseek(s_file, (long)e->offset, SEEK_SET);
        ok = (fread(buf, 1, e->size, s_file) == e->size);
    }
    xSemaphoreGive(s_file_lock);
    if (!ok) {
        free(buf);
        return NULL;
    }
    *len = e->size;
    return buf;
}

/*---------------------------------------------------------------------------
 * 解码
 *-------------------------------------------------------------------------*/
/* jpg 是我们自己从 PSRAM 读出来的缓冲，esp_jpeg 只读它，直接原地解，省一次拷贝 */
static esp_err_t decode_frame(uint8_t *jpg, size_t jpg_len, uint8_t *out)
{
    esp_jpeg_image_cfg_t cfg = {
        .indata      = jpg,
        .indata_size = (uint32_t)jpg_len,
        .out_format  = JPEG_IMAGE_FORMAT_RGB565,
        .out_scale   = JPEG_IMAGE_SCALE_0,
        .outbuf      = out,
        .outbuf_size = (uint32_t)s_w * s_h * 2,
        .flags.swap_color_bytes = 1,
        .advanced = {
            .working_buffer      = s_jpeg_work,
            .working_buffer_size = JPEG_WORK_BUF_BYTES,
        },
    };
    esp_jpeg_image_output_t info = { 0 };
    esp_err_t err = esp_jpeg_decode(&cfg, &info);
    if (err == ESP_OK && (info.width != s_w || info.height != s_h)) {
        ESP_LOGW(TAG, "frame %ux%u != avi %ux%u",
                 (unsigned)info.width, (unsigned)info.height,
                 (unsigned)s_w, (unsigned)s_h);
        err = ESP_FAIL;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "decode failed: %s", esp_err_to_name(err));
    }
    return err;
}

/*---------------------------------------------------------------------------
 * 音轨任务
 *-------------------------------------------------------------------------*/
static void audio_task(void *arg)
{
    (void)arg;
    for (;;) {
        int idx = -1;
        if (xQueueReceive(s_audio_q, &idx, pdMS_TO_TICKS(50)) != pdTRUE) {
            if (s_stop || s_audio_quit) {
                break;                      /* 停止时不再等哨兵 */
            }
            continue;
        }
        if (idx < 0 || s_stop || s_audio_quit) {
            break;                          /* -1 是收尾哨兵 */
        }
        if (!s_audio_opened || idx >= s_ent_count) {
            continue;
        }
        size_t len = 0;
        uint8_t *pcm = read_entry(&s_ent[idx], &len);
        if (pcm != NULL) {
            app_sound_stream_write(pcm, (uint32_t)len);
            free(pcm);
        }
    }
    s_audio_task = NULL;
    vTaskDelete(NULL);
}

/*---------------------------------------------------------------------------
 * 播放任务
 *-------------------------------------------------------------------------*/
/* 队列里传的必须是 s_ent 里的真实条目下标：s_ent 里视频/音频块是混排的，
 * 之前把 0..s_aud_count-1 当条目下标送过去，音频任务会按到 00dc 视频条目，
 * 把整段 JPEG 当 PCM 塞给 I2S——听起来就是满音量噪声，时长也拖成两倍。 */
static int next_audio_entry(void)
{
    while (s_aud_pos < s_ent_count) {
        const int i = s_aud_pos++;
        if (memcmp(s_ent[i].cc, "01wb", 4) == 0) {
            return i;
        }
    }
    return -1;
}

static void feed_audio_for_frame(int frame_no)
{
    if (!s_audio_opened || s_aud_count == 0 || s_audio_q == NULL) {
        return;
    }
    uint32_t target = (uint32_t)(((uint64_t)s_aud_total * (frame_no + 1)) / s_vid_count);
    while (s_aud_fed < target) {
        const int idx = next_audio_entry();
        if (idx < 0) {
            break;
        }
        /* 队列满时先丢音：宁可短促静音一下，也不能让画面卡住 */
        if (xQueueSend(s_audio_q, &idx, 0) != pdTRUE) {
            ESP_LOGW(TAG, "audio queue full, drop chunk entry %d", idx);
        }
        s_aud_fed += s_ent[idx].size;
        s_aud_idx++;
    }
}

static void video_task(void *arg)
{
    (void)arg;
    TickType_t next = xTaskGetTickCount();
    const uint32_t frame_ms = (s_frame_us / 1000) ? (s_frame_us / 1000) : 83;

    while (!s_stop && s_vid_idx < s_vid_count) {
        if (s_paused) {
            vTaskDelay(pdMS_TO_TICKS(20));
            next = xTaskGetTickCount();
            continue;
        }

        feed_audio_for_frame(s_vid_idx);

        /* 从上次停下的位置继续找下一个视频帧。
         * 以前用 s_vid_idx（帧数）当索引起点，音频块一多就会重复解同一帧并
         * 跳过后面的帧，这里改成独立的条目游标 s_ent_pos。 */
        int v = -1;
        while (s_ent_pos < s_ent_count) {
            const int i = s_ent_pos++;
            if (memcmp(s_ent[i].cc, "00dc", 4) == 0) {
                v = i;
                break;
            }
        }
        if (v < 0) {
            break;
        }

        size_t len = 0;
        uint8_t *jpg = read_entry(&s_ent[v], &len);
        if (jpg != NULL) {
            const int back = s_front ^ 1;
            if (decode_frame(jpg, len, s_rgb[back]) == ESP_OK) {
                if (s_cb.on_frame != NULL) {
                    s_cb.on_frame(s_rgb[back], s_w, s_h, back, s_cb.user);
                    if (s_frame_ack != NULL) {
                        xSemaphoreTake(s_frame_ack, pdMS_TO_TICKS(200));
                    }
                }
                s_front = back;
            }
            free(jpg);
        }
        s_vid_idx++;

        next += pdMS_TO_TICKS(frame_ms);
        TickType_t now = xTaskGetTickCount();
        int32_t wait = (int32_t)(next - now);
        if (wait > 0) {
            vTaskDelay((TickType_t)wait);
        } else {
            next = now;
            vTaskDelay(1);
        }
    }

    /* 自然播完时把尾部音轨送完再给哨兵；中途停止直接让音频任务看到 s_stop 退出 */
    if (!s_stop && s_audio_q != NULL) {
        while (!s_stop && !s_audio_quit) {
            const int idx = next_audio_entry();
            if (idx < 0) {
                break;
            }
            /* 队列满时等音频任务消费，不能直接丢尾部 */
            while (!s_stop && !s_audio_quit &&
                   xQueueSend(s_audio_q, &idx, pdMS_TO_TICKS(100)) != pdTRUE) {
            }
        }
    }
    /* 哨兵必须送到：以前队列满时 100ms 超时就放弃，音频任务永远等不到 -1，
     * 卡在空队列上导致 6s 后 "audio task still running"，下次播放还会多出一个
     * 旧音频任务抢同一个队列。这里给足重试，停止路径则由 s_stop 让它自己退出。 */
    if (s_audio_q != NULL && !s_stop && !s_audio_quit) {
        const int end = -1;
        while (!s_stop && !s_audio_quit &&
               xQueueSend(s_audio_q, &end, pdMS_TO_TICKS(100)) != pdTRUE) {
        }
    }

    /* 必须等音频任务真正退出后再释放 s_file / s_ent / 队列，否则它在
     * app_sound_stream_write 阻塞一会儿就会被 UAF。写 I2S 每次超时 1s，
     * 6s 足够它收尾；再不放行就用 s_audio_quit 强制它在下一次 50ms 超时退出。 */
    bool audio_gone = (s_audio_task == NULL);
    for (int i = 0; i < 300 && !audio_gone; i++) {
        vTaskDelay(pdMS_TO_TICKS(20));
        audio_gone = (s_audio_task == NULL);
    }
    if (!audio_gone) {
        ESP_LOGW(TAG, "audio task slow to exit, forcing quit");
        s_audio_quit = true;
        for (int i = 0; i < 150 && !audio_gone; i++) {
            vTaskDelay(pdMS_TO_TICKS(20));
            audio_gone = (s_audio_task == NULL);
        }
    }
    if (!audio_gone) {
        ESP_LOGE(TAG, "audio task still running, skip resource cleanup");
    }

    if (audio_gone) {
        if (s_audio_opened) {
            app_sound_stream_close();
            s_audio_opened = false;
        }
        if (s_file != NULL) {
            fclose(s_file);
            s_file = NULL;
        }
        free(s_ent);
        s_ent = NULL;
        if (s_audio_q != NULL) {
            vQueueDelete(s_audio_q);
            s_audio_q = NULL;
        }
        if (s_frame_ack != NULL) {
            vSemaphoreDelete(s_frame_ack);
            s_frame_ack = NULL;
        }
        if (s_file_lock != NULL) {
            vSemaphoreDelete(s_file_lock);
            s_file_lock = NULL;
        }
    }

    /* 停止路径里界面正关着播放器（且 LVGL 锁被占着），不用再回报状态 */
    if (!s_stop && s_cb.on_state != NULL) {
        s_cb.on_state(false, s_cb.user);
    }

    vTaskDelay(pdMS_TO_TICKS(20));
    s_stop = false;
    s_paused = false;
    s_audio_quit = false;
    s_video_task = NULL;
    s_active = false;
    vTaskDelete(NULL);
}

/*---------------------------------------------------------------------------
 * 对外接口
 *-------------------------------------------------------------------------*/
void app_video_play_frame_done(void)
{
    if (s_frame_ack != NULL) {
        xSemaphoreGive(s_frame_ack);
    }
}

esp_err_t app_video_play_start(const char *path, const app_video_play_cb_t *cb)
{
    if (path == NULL || cb == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_active) {
        return ESP_ERR_INVALID_STATE;
    }

    s_ent_count = s_vid_count = s_aud_count = 0;
    s_ent_pos = 0;
    s_aud_pos = 0;
    s_aud_total = s_aud_idx = s_vid_idx = s_aud_fed = 0;
    s_frame_us = DEFAULT_FRAME_US;
    s_w = 320;
    s_h = 240;
    s_front = 0;
    s_stop = false;
    s_paused = false;
    s_audio_quit = false;
    s_audio_opened = false;

    esp_err_t err = parse_avi(path);
    if (err != ESP_OK) {
        return err;
    }

    const size_t rgb_sz = (size_t)s_w * s_h * 2;
    if (s_rgb_bytes != rgb_sz || s_rgb[0] == NULL || s_rgb[1] == NULL) {
        free(s_rgb[0]);
        free(s_rgb[1]);
        s_rgb[0] = s_rgb[1] = NULL;
        s_rgb_bytes = 0;
        for (int i = 0; i < 2; i++) {
            s_rgb[i] = heap_caps_malloc(rgb_sz, MALLOC_CAP_SPIRAM);
            if (s_rgb[i] == NULL) {
                free(s_rgb[0]);
                free(s_rgb[1]);
                s_rgb[0] = s_rgb[1] = NULL;
                free(s_ent);
                s_ent = NULL;
                if (s_file != NULL) {
                    fclose(s_file);
                    s_file = NULL;
                }
                return ESP_ERR_NO_MEM;
            }
        }
        s_rgb_bytes = rgb_sz;
    }
    if (s_jpeg_work == NULL) {
        s_jpeg_work = heap_caps_malloc(JPEG_WORK_BUF_BYTES, MALLOC_CAP_DEFAULT);
        if (s_jpeg_work == NULL) {
            free(s_ent);
            s_ent = NULL;
            if (s_file != NULL) {
                fclose(s_file);
                s_file = NULL;
            }
            return ESP_ERR_NO_MEM;
        }
    }

    s_file_lock = xSemaphoreCreateMutex();
    s_frame_ack = xSemaphoreCreateBinary();
    s_audio_q = xQueueCreate(AUDIO_QUEUE_LEN, sizeof(int));
    if (s_file_lock == NULL || s_frame_ack == NULL || s_audio_q == NULL) {
        if (s_file_lock) vSemaphoreDelete(s_file_lock);
        if (s_frame_ack) vSemaphoreDelete(s_frame_ack);
        if (s_audio_q) vQueueDelete(s_audio_q);
        s_file_lock = s_frame_ack = NULL;
        s_audio_q = NULL;
        free(s_ent);
        s_ent = NULL;
        if (s_file != NULL) {
            fclose(s_file);
            s_file = NULL;
        }
        return ESP_ERR_NO_MEM;
    }

    s_cb = *cb;
    s_active = true;

    if (s_aud_count > 0) {
        err = app_sound_stream_open(16000, 16, 1);
        if (err == ESP_OK) {
            s_audio_opened = true;
            if (xTaskCreatePinnedToCore(audio_task, "vid_audio", AUDIO_TASK_STACK,
                                        NULL, 5, &s_audio_task, 0) != pdPASS) {
                s_audio_task = NULL;
                app_sound_stream_close();
                s_audio_opened = false;
                ESP_LOGW(TAG, "audio task create failed, play muted");
            }
        } else {
            ESP_LOGW(TAG, "audio stream open failed (%s), play muted",
                     esp_err_to_name(err));
        }
    }

    if (xTaskCreatePinnedToCore(video_task, "vid_play", VIDEO_TASK_STACK,
                                NULL, 4, &s_video_task, 0) != pdPASS) {
        s_video_task = NULL;
        s_active = false;
        if (s_audio_opened) {
            const int end = -1;
            if (s_audio_q != NULL) xQueueSend(s_audio_q, &end, 0);
            app_sound_stream_close();
            s_audio_opened = false;
        }
        if (s_file != NULL) { fclose(s_file); s_file = NULL; }
        free(s_ent);
        s_ent = NULL;
        if (s_audio_q != NULL) { vQueueDelete(s_audio_q); s_audio_q = NULL; }
        if (s_frame_ack != NULL) { vSemaphoreDelete(s_frame_ack); s_frame_ack = NULL; }
        if (s_file_lock != NULL) { vSemaphoreDelete(s_file_lock); s_file_lock = NULL; }
        return ESP_ERR_NO_MEM;
    }

    if (cb->on_state != NULL) {
        cb->on_state(true, cb->user);
    }
    return ESP_OK;
}

void app_video_play_set_paused(bool paused)
{
    s_paused = paused;
}

bool app_video_play_is_paused(void)
{
    return s_paused;
}

void app_video_play_stop(void)
{
    if (!s_active) {
        return;
    }
    s_stop = true;
    s_audio_quit = true;
    for (int i = 0; i < 300 && s_active; i++) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    s_video_task = NULL;
    s_audio_task = NULL;
}

bool app_video_play_is_active(void)
{
    return s_active;
}

bool app_video_play_has_audio(void)
{
    return s_aud_count > 0;
}
