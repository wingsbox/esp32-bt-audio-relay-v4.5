/* SSD1306 128x64 OLED 状态显示。
   I2C0: SDA=GPIO21, SCL=GPIO22, 设备地址 0x3C。
   使用 esp_lcd 官方 SSD1306 面板驱动 + 自带 5x7 ASCII 点阵，
   不引入 LVGL（内部 DRAM 紧张，留给 A2DP SBC 编码缓冲）。
   独立低优先级任务 2Hz 刷新，只读各模块状态，不修改音频链路。 */
#include <string.h>
#include <stdio.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "driver/i2c_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ssd1306.h"

#include "app_config.h"
#include "audio_sink.h"
#include "a2d_source.h"
#include "wifi_link.h"
#include "app_mode.h"
#include "rec_upload.h"
#include "bt_scan.h"
#include "headset_setup.h"
#include "oled_display.h"

static const char *TAG = "oled";

#define OLED_I2C_PORT       0
#define OLED_PIN_SDA        22
#define OLED_PIN_SCL        23
#define OLED_I2C_ADDR       0x3C
#define OLED_CLK_HZ         400000
#define OLED_WIDTH          128
#define OLED_HEIGHT         64
#define OLED_REFRESH_MS     500
#define OLED_VFLIP          1              /* 面板上下颠倒时置 1：帧缓冲层垂直镜像 */
#define OLED_HFLIP          1              /* 面板左右镜像时置 1：帧缓冲层水平镜像 */

/* 单色帧缓冲：128x64 位 = 1024 字节，按页组织，每字节 8 行(垂直)。 */
static uint8_t s_fb[OLED_WIDTH * OLED_HEIGHT / 8];
static esp_lcd_panel_handle_t s_panel = NULL;

/* 最后一行临时状态提示（如 GPIO12 切换模式时的 WAIT 提示）。
   写入端（按键任务）与读取端（OLED 任务）用临界区保护；
   清除时至少保留 1.2s，保证 2Hz 刷新一定能看到，且不拖慢切换流程。 */
#define OLED_STATUS_MIN_SHOW_US  1200000LL
static portMUX_TYPE s_status_mux = portMUX_INITIALIZER_UNLOCKED;
static char s_status_buf[24];
static volatile bool s_status_active = false;
static volatile int64_t s_status_set_us = 0;
static volatile int64_t s_status_until_us = 0;

static void status_set_internal(const char *msg, int64_t min_show_us)
{
    int64_t now = esp_timer_get_time();
    taskENTER_CRITICAL(&s_status_mux);
    if (msg != NULL && msg[0] != '\0') {
        strncpy(s_status_buf, msg, sizeof(s_status_buf) - 1);
        s_status_buf[sizeof(s_status_buf) - 1] = '\0';
        s_status_active = true;
        s_status_set_us = now;
        /* 指定时长：到点自动撤销；时长<=0 表示常驻直到下一次 set_status(NULL)。 */
        s_status_until_us = (min_show_us > 0) ? (now + min_show_us) : INT64_MAX;
    } else if (s_status_active) {
        int64_t elapsed = now - s_status_set_us;
        int64_t remain = min_show_us - elapsed;
        s_status_until_us = now + (remain > 0 ? remain : 0);
    }
    taskEXIT_CRITICAL(&s_status_mux);
}

void oled_display_set_status(const char *msg)
{
    status_set_internal(msg, OLED_STATUS_MIN_SHOW_US);
}

void oled_display_set_status_ms(const char *msg, int ms)
{
    status_set_internal(msg, (int64_t)ms * 1000LL);
}

/* 5x7 ASCII 点阵，仅包含显示需要的字符：空格 0-9 A-Z : . - / % 等。
   每字符 5 列，每列低位在上。 */
typedef struct {
    char c;
    uint8_t col[5];
} font_glyph_t;

static const font_glyph_t FONT[] = {
    {' ', {0x00,0x00,0x00,0x00,0x00}},
    {'0', {0x3E,0x51,0x49,0x45,0x3E}},
    {'1', {0x00,0x42,0x7F,0x40,0x00}},
    {'2', {0x42,0x61,0x51,0x49,0x46}},
    {'3', {0x21,0x41,0x45,0x4B,0x31}},
    {'4', {0x18,0x14,0x12,0x7F,0x10}},
    {'5', {0x27,0x45,0x45,0x45,0x39}},
    {'6', {0x3C,0x4A,0x49,0x49,0x30}},
    {'7', {0x01,0x71,0x09,0x05,0x03}},
    {'8', {0x36,0x49,0x49,0x49,0x36}},
    {'9', {0x06,0x49,0x49,0x29,0x1E}},
    {'A', {0x7E,0x11,0x11,0x11,0x7E}},
    {'B', {0x7F,0x49,0x49,0x49,0x36}},
    {'C', {0x3E,0x41,0x41,0x41,0x22}},
    {'D', {0x7F,0x41,0x41,0x22,0x1C}},
    {'E', {0x7F,0x49,0x49,0x49,0x41}},
    {'F', {0x7F,0x09,0x09,0x09,0x01}},
    {'G', {0x3E,0x41,0x49,0x49,0x7A}},
    {'H', {0x7F,0x08,0x08,0x08,0x7F}},
    {'I', {0x00,0x41,0x7F,0x41,0x00}},
    {'J', {0x20,0x40,0x41,0x3F,0x01}},
    {'K', {0x7F,0x08,0x14,0x22,0x41}},
    {'L', {0x7F,0x40,0x40,0x40,0x40}},
    {'M', {0x7F,0x02,0x0C,0x02,0x7F}},
    {'N', {0x7F,0x04,0x08,0x10,0x7F}},
    {'O', {0x3E,0x41,0x41,0x41,0x3E}},
    {'P', {0x7F,0x09,0x09,0x09,0x06}},
    {'Q', {0x3E,0x41,0x51,0x21,0x5E}},
    {'R', {0x7F,0x09,0x19,0x29,0x46}},
    {'S', {0x46,0x49,0x49,0x49,0x31}},
    {'T', {0x01,0x01,0x7F,0x01,0x01}},
    {'U', {0x3F,0x40,0x40,0x40,0x3F}},
    {'V', {0x1F,0x20,0x40,0x20,0x1F}},
    {'W', {0x3F,0x40,0x38,0x40,0x3F}},
    {'X', {0x63,0x14,0x08,0x14,0x63}},
    {'Y', {0x07,0x08,0x70,0x08,0x07}},
    {'Z', {0x61,0x51,0x49,0x45,0x43}},
    {':', {0x00,0x36,0x36,0x00,0x00}},
    {'.', {0x00,0x60,0x60,0x00,0x00}},
    {'-', {0x08,0x08,0x08,0x08,0x08}},
    {'/', {0x20,0x10,0x08,0x04,0x02}},
    {'%', {0x23,0x13,0x08,0x64,0x62}},
    {'+', {0x08,0x08,0x3E,0x08,0x08}},
    {'?', {0x02,0x01,0x51,0x09,0x06}},
    {'>', {0x40,0x20,0x10,0x20,0x40}},   /* 选择箭头（指向右） */
    {'<', {0x02,0x04,0x08,0x04,0x02}},   /* 选择箭头（指向左） */
};

static const font_glyph_t *font_find(char c)
{
    if (c >= 'a' && c <= 'z') {
        c = (char)(c - 'a' + 'A');
    }
    for (size_t i = 0; i < sizeof(FONT) / sizeof(FONT[0]); i++) {
        if (FONT[i].c == c) {
            return &FONT[i];
        }
    }
    return &FONT[0];   /* 未知字符显示空格 */
}

/* 过滤 UTF-8 汉字等多字节字符，只保留可显示 ASCII（0x20~0x7E）。
   例如 "小米盒子S3" -> "S3"。源串中 >=0x80 的字节整体跳过。 */
static void ascii_only(const char *src, char *dst, size_t dst_size)
{
    if (src == NULL || dst == NULL || dst_size == 0) return;
    size_t j = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p != '\0'; p++) {
        if (*p >= 0x20 && *p <= 0x7E) {
            if (j + 1 >= dst_size) break;
            dst[j++] = (char)*p;
        }
    }
    dst[j] = '\0';
}

static void fb_clear(void)
{
    memset(s_fb, 0, sizeof(s_fb));
}

/* 在像素坐标 (x, y) 处画一个 5x7 字符。y 按 8 像素页对齐。 */
static void fb_putc(int x, int y, char ch)
{
    const font_glyph_t *g = font_find(ch);
    for (int col = 0; col < 5; col++) {
        uint8_t bits = g->col[col];
        int px = x + col;
        if (px < 0 || px >= OLED_WIDTH) {
            continue;
        }
        /* 面板物理左右镜像：帧缓冲层水平镜像抵消，与 VFLIP 叠加即旋转 180°。 */
#if OLED_HFLIP
        px = OLED_WIDTH - 1 - px;
#endif
        for (int row = 0; row < 7; row++) {
            if (bits & (1 << row)) {
                int py = y + row;
                /* 面板物理上下颠倒：在帧缓冲层做垂直镜像抵消。
                   若以后换了正向屏，把 OLED_VFLIP 改成 0 即可。 */
#if OLED_VFLIP
                py = OLED_HEIGHT - 1 - py;
#endif
                if (py >= 0 && py < OLED_HEIGHT) {
                    int page = py / 8;
                    int bit = py % 8;
                    s_fb[page * OLED_WIDTH + px] |= (uint8_t)(1 << bit);
                }
            }
        }
    }
}

/* 从 (x, y) 起打印字符串，字符宽 6 像素。 */
static void fb_text(int x, int y, const char *s)
{
    int cx = x;
    while (*s && cx + 5 < OLED_WIDTH) {
        fb_putc(cx, y, *s++);
        cx += 6;
    }
}

/* 标题用大字：把 5x7 点阵纵向放大 2 倍，占满屏幕上方两行(黄色区)。
   字符宽仍 6px，"BT AUDIO RELAY" 共 14 字符 = 84px，128px 屏放得下。 */
static void fb_text_big(int x, int y, const char *s)
{
    int cx = x;
    while (*s && cx + 5 < OLED_WIDTH) {
        const font_glyph_t *g = font_find(*s++);
        for (int col = 0; col < 5; col++) {
            uint8_t bits = g->col[col];
            for (int row = 0; row < 7; row++) {
                if (!(bits & (1 << row))) continue;
                for (int dy = 0; dy < 2; dy++) {
                    int px = cx + col;
                    int py = y + row * 2 + dy;
#if OLED_HFLIP
                    px = OLED_WIDTH - 1 - px;
#endif
#if OLED_VFLIP
                    py = OLED_HEIGHT - 1 - py;
#endif
                    if (px >= 0 && px < OLED_WIDTH && py >= 0 && py < OLED_HEIGHT) {
                        s_fb[(py / 8) * OLED_WIDTH + px] |= (uint8_t)(1 << (py % 8));
                    }
                }
            }
        }
        cx += 6;
    }
}

static void oled_task(void *arg)
{
    (void)arg;
    char line[40];
    char status_copy[sizeof(s_status_buf)];
    audio_sink_status_t st;

    while (1) {
        /* 取最后一次行临时提示；到期的提示自动撤销。 */
        bool show_status = false;
        int64_t now = esp_timer_get_time();
        taskENTER_CRITICAL(&s_status_mux);
        if (s_status_active && now >= s_status_until_us) {
            s_status_active = false;
        }
        if (s_status_active) {
            strncpy(status_copy, s_status_buf, sizeof(status_copy) - 1);
            status_copy[sizeof(status_copy) - 1] = '\0';
            show_status = true;
        }
        taskEXIT_CRITICAL(&s_status_mux);

        fb_clear();

        /* === V3.5 耳机设置页：标题大字 + 第 3 行起只显示发现设备列表 === */
        if (headset_setup_active()) {
            int n = bt_scan_count();
            int cur = headset_setup_cursor();
            fb_text_big((OLED_WIDTH - 13 * 6) / 2, 1, "HEADSET SETUP");

            if (n <= 0) {
                /* 尚无设备：第 3 行给出扫描中提示 */
                fb_text(2, 16, "SCAN... NO DEV");
                fb_text(116, 16, bt_scan_active() ? "<" : " ");
            } else {
                /* 列表最多 6 行(y=16..56)，按游标滚动窗口。
                   名称左对齐，选择箭头固定在右侧(x=116)：游标行显示 "<"。 */
                int start = (cur >= 5) ? (cur - 5) : 0;
                for (int i = 0; i < 6 && (start + i) < n; i++) {
                    int idx = start + i;
                    const bt_scan_dev_t *d = bt_scan_get(idx);
                    int row_y = 16 + i * 8;
                    char ascii_name[32];
                    if (d != NULL && d->name[0] != '\0') {
                        /* V3.5: 过滤汉字，只显示英文/数字；限宽 17 给右侧箭头留位 */
                        ascii_only(d->name, ascii_name, sizeof(ascii_name));
                    } else {
                        ascii_name[0] = '\0';
                    }
                    if (ascii_name[0] != '\0') {
                        snprintf(line, sizeof(line), "%.17s", ascii_name);
                    } else if (d != NULL) {
                        snprintf(line, sizeof(line), "%02X%02X%02X%02X%02X%02X",
                                 d->bda[0], d->bda[1], d->bda[2],
                                 d->bda[3], d->bda[4], d->bda[5]);
                    } else {
                        line[0] = '\0';
                    }
                    fb_text(2, row_y, line);
                    /* 右侧选择箭头：仅当前游标行显示 */
                    fb_text(116, row_y, (idx == cur) ? "<" : " ");
                }
            }

            if (s_panel != NULL) {
                esp_lcd_panel_draw_bitmap(s_panel, 0, 0, OLED_WIDTH, OLED_HEIGHT, s_fb);
            }
            vTaskDelay(pdMS_TO_TICKS(OLED_REFRESH_MS));
            continue;
        }

        /* 黄色区：标题纵向放大 2 倍并水平居中；下一行留空，与蓝色 IP 行拉开空隙 */
        fb_text_big((OLED_WIDTH - 14 * 6) / 2, 1, "BT AUDIO RELAY");

        /* 蓝色首行空一行；IP 下移到第 4 行 */
        if (wifi_link_connected()) {
            char ip[16];
            wifi_link_ip(ip, sizeof(ip));
            snprintf(line, sizeof(line), "IP %s", ip);
        } else {
            snprintf(line, sizeof(line), "IP NO LINK");
        }
        fb_text(2, 24, line);

        /* 行3：模式 + 录音状态 */
        {
            app_mode_t mode = app_mode_get();
            rec_state_t rec = app_rec_state_get();
            if (mode == APP_MODE_PLAY) {
                bool playing = a2d_source_streaming();
                snprintf(line, sizeof(line), "MODE PLAY %s",
                         playing ? ">" : "-");
            } else {
                const char *rs = (rec == RECORDING) ? "REC" :
                                 (rec == UPLOADING) ? "UP" : "IDLE";
                snprintf(line, sizeof(line), "MODE REC %s", rs);
            }
        }
        fb_text(2, 32, line);

        /* 行5：音频格式 / 录音码率 */
        audio_sink_get_status(&st);
        if (app_mode_get() == APP_MODE_RECORD) {
            snprintf(line, sizeof(line), "MIC 8K MONO %uB",
                     (unsigned)rec_upload_bytes());
        } else if (st.src_rate >= 40000) {
            snprintf(line, sizeof(line), "AUD 44K %s",
                     st.src_channels == 2 ? "STEREO" : "MONO");
        } else {
            snprintf(line, sizeof(line), "AUD %dK %s",
                     st.src_rate / 1000,
                     st.src_channels == 2 ? "STEREO" : "MONO");
        }
        fb_text(2, 40, line);

        /* 行6：缓冲/UND 与堆状态合并一行，给标题下方留空隙 */
        int ring_pct = 0;
        if (st.ring_len > 0) {
            ring_pct = (int)(st.ring_len * 100 / 24576);
        }
        uint32_t free_kb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024;
        uint32_t large_kb = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024;
        snprintf(line, sizeof(line), "BUF %d%% U%lu H%luK L%luK",
                 ring_pct, (unsigned long)st.underrun,
                 (unsigned long)free_kb, (unsigned long)large_kb);
        fb_text(2, 48, line);

        /* 行8（最后一行 y=56）：平时显示当前曲目播放时间 T mm:ss，
           模式切换等待提示(WAIT)优先占用此行，提示结束后恢复时间显示。 */
        if (show_status) {
            fb_text(2, 56, status_copy);
        } else if (app_mode_get() == APP_MODE_PLAY) {
            uint32_t sec = st.play_sec;
            snprintf(line, sizeof(line), "T %02u:%02u",
                     (unsigned)(sec / 60), (unsigned)(sec % 60));
            fb_text(2, 56, line);
        }

        if (s_panel != NULL) {
            esp_lcd_panel_draw_bitmap(s_panel, 0, 0, OLED_WIDTH, OLED_HEIGHT, s_fb);
        }
        vTaskDelay(pdMS_TO_TICKS(OLED_REFRESH_MS));
    }
}

void oled_display_start(void)
{
    ESP_LOGI(TAG, "init I2C0 SDA=%d SCL=%d", OLED_PIN_SDA, OLED_PIN_SCL);

    i2c_master_bus_handle_t i2c_bus = NULL;
    i2c_master_bus_config_t bus_cfg = {
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .i2c_port = OLED_I2C_PORT,
        .scl_io_num = OLED_PIN_SCL,
        .sda_io_num = OLED_PIN_SDA,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &i2c_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c_new_master_bus failed: %s", esp_err_to_name(err));
        return;
    }

    /* 先探测屏幕是否真的接着：SSD1306 常见地址 0x3C/0x3D。
       探测失败时只打日志并返回，绝不 abort——音频链路必须照常运行。 */
    uint8_t addr = 0;
    const uint8_t candidates[] = {OLED_I2C_ADDR, 0x3D};
    for (size_t i = 0; i < sizeof(candidates); i++) {
        if (i2c_master_probe(i2c_bus, candidates[i], 100) == ESP_OK) {
            addr = candidates[i];
            break;
        }
    }
    if (addr == 0) {
        ESP_LOGW(TAG, "OLED not found on I2C0 (tried 0x3C/0x3D); "
                      "audio runs without display. Check wiring: SDA=%d SCL=%d",
                 OLED_PIN_SDA, OLED_PIN_SCL);
        return;
    }
    ESP_LOGI(TAG, "OLED probed at 0x%02X", addr);

    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_panel_io_i2c_config_t io_cfg = {
        .dev_addr = addr,
        .scl_speed_hz = OLED_CLK_HZ,
        .control_phase_bytes = 1,
        .dc_bit_offset = 6,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .flags.disable_control_phase = 0,
    };
    err = esp_lcd_new_panel_io_i2c(i2c_bus, &io_cfg, &io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "panel io failed: %s", esp_err_to_name(err));
        return;
    }

    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = -1,
        .bits_per_pixel = 1,
    };
    esp_lcd_panel_ssd1306_config_t ssd_cfg = {
        .height = OLED_HEIGHT,
    };
    panel_cfg.vendor_config = &ssd_cfg;
    err = esp_lcd_new_panel_ssd1306(io, &panel_cfg, &s_panel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ssd1306 panel failed: %s", esp_err_to_name(err));
        return;
    }

    err = esp_lcd_panel_reset(s_panel);
    if (err != ESP_OK) { ESP_LOGE(TAG, "panel reset failed: %s", esp_err_to_name(err)); return; }
    err = esp_lcd_panel_init(s_panel);
    if (err != ESP_OK) { ESP_LOGE(TAG, "panel init failed: %s", esp_err_to_name(err)); return; }
    err = esp_lcd_panel_disp_on_off(s_panel, true);
    if (err != ESP_OK) { ESP_LOGE(TAG, "panel disp on failed: %s", esp_err_to_name(err)); return; }

    ESP_LOGI(TAG, "OLED ready; starting 2Hz status task");
    xTaskCreate(oled_task, "oled", 3072, NULL, 3, NULL);
}
