/* 按键检测：GPIO12 切模式，GPIO13 播放=上一首/录音=录音开关，GPIO14 进耳机设置页。
   耳机设置页内：GPIO12 上移 / GPIO13 下移 / GPIO14 确认选中。
   低优先级任务轮询 + 消抖，不在中断里做重活，也不在按键任务里发 HTTP。

   消抖策略（防抖要点）：
   - 10ms 轮询，连续 8 次(80ms)电平一致才认定为一次稳定变化；
   - 稳定后只在“沿”上触发一次：MODE/切歌只在下降沿(按下)触发，
     录音键按下/松开各触发一次；长按不会重复触发；
   - 模式切换后强制把三键状态重置为当前电平，防止切换瞬间的
     电平被误判成一次新的按下（这是模式复用同一按键最容易踩的坑）。 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"

#include "app_config.h"
#include "app_mode.h"
#include "headset_setup.h"
#include "keys.h"

static const char *TAG = "keys";

#define POLL_MS       10
#define DEBOUNCE_N    8            /* 10ms * 8 = 80ms 稳定窗口 */

/* 单键消抖状态：raw_prev 上一次采样电平，stable 已确认的稳定电平，
   cnt 连续一致计数。返回 true 表示稳定电平发生了变化（产生了沿）。 */
typedef struct {
    bool     raw_prev;
    bool     stable;
    uint8_t  cnt;
} key_debounce_t;

static inline bool debounce_update(key_debounce_t *d, bool now)
{
    if (now == d->raw_prev) {
        if (d->cnt < DEBOUNCE_N) d->cnt++;
    } else {
        d->cnt = 0;
        d->raw_prev = now;
    }
    if (d->cnt >= DEBOUNCE_N && now != d->stable) {
        d->stable = now;
        return true;
    }
    return false;
}

/* 把键状态强制同步到当前电平（模式切换后调用，避免误触发）。 */
static inline void debounce_reset(key_debounce_t *d, bool now)
{
    d->raw_prev = now;
    d->stable = now;
    d->cnt = 0;
}

static void keys_task(void *arg)
{
    (void)arg;
    bool level_mode = (gpio_get_level(APP_KEY_MODE_GPIO) != 0);
    bool level_13   = (gpio_get_level(APP_KEY_REC_GPIO) != 0);
    bool level_14   = (gpio_get_level(APP_KEY_NEXT_GPIO) != 0);

    key_debounce_t dbg_mode = {level_mode, level_mode, 0};
    key_debounce_t dbg_13   = {level_13,   level_13,   0};
    key_debounce_t dbg_14   = {level_14,   level_14,   0};

    app_mode_t last_mode = app_mode_get();
    bool last_setup = headset_setup_active();

    while (1) {
        bool mode_now = (gpio_get_level(APP_KEY_MODE_GPIO) != 0);
        bool k13_now  = (gpio_get_level(APP_KEY_REC_GPIO) != 0);
        bool k14_now  = (gpio_get_level(APP_KEY_NEXT_GPIO) != 0);
        app_mode_t mode = app_mode_get();
        bool in_setup = headset_setup_active();

        /* V3.3: 兑现录音键的 pending 意图（切录音时马上按住、SCO 还在建链的场景）。
           放在 debounce 之前，每轮 10ms 检查一次，就绪即自动开始录音。 */
        app_rec_poll_pending();

        /* 模式或设置页状态刚切换：把三个键状态同步到当前电平，吃掉切换瞬间的抖动。 */
        if (mode != last_mode || in_setup != last_setup) {
            debounce_reset(&dbg_mode, mode_now);
            debounce_reset(&dbg_13, k13_now);
            debounce_reset(&dbg_14, k14_now);
            /* 自锁开关：切模式时不主动触发录音。开关的当前电平就是它的实际状态，
               用户要录音会明确再按一下（产生沿）。避免切到 RECORD 时误开始。 */
            last_mode = mode;
            last_setup = in_setup;
            vTaskDelay(pdMS_TO_TICKS(POLL_MS));
            continue;
        }

        /* === 耳机设置页：GPIO12 上移 / GPIO13 下移 / GPIO14 确认 === */
        if (in_setup) {
            if (debounce_update(&dbg_mode, mode_now)) {
                if (!dbg_mode.stable) {
                    ESP_LOGI(TAG, "SETUP key -> move up");
                    headset_setup_move(-1);
                }
            }
            if (debounce_update(&dbg_13, k13_now)) {
                if (!dbg_13.stable) {
                    ESP_LOGI(TAG, "SETUP key -> move down");
                    headset_setup_move(+1);
                }
            }
            if (debounce_update(&dbg_14, k14_now)) {
                if (!dbg_14.stable) {
                    ESP_LOGI(TAG, "SETUP key -> confirm");
                    headset_setup_confirm();
                }
            }
            vTaskDelay(pdMS_TO_TICKS(POLL_MS));
            continue;
        }

        /* === 正常模式 === */
        /* GPIO12：模式切换，仅在按下的下降沿触发一次 */
        if (debounce_update(&dbg_mode, mode_now)) {
            if (!dbg_mode.stable) {
                ESP_LOGI(TAG, "MODE key -> toggle");
                app_mode_toggle();
                /* toggle 内部有延时，重新采样电平重置消抖 */
                bool m = (gpio_get_level(APP_KEY_MODE_GPIO) != 0);
                debounce_reset(&dbg_mode, m);
            }
        }

        /* GPIO13：模式复用 */
        if (debounce_update(&dbg_13, k13_now)) {
            if (mode == APP_MODE_PLAY) {
                /* 播放模式：短按上一首，仅下降沿 */
                if (!dbg_13.stable) {
                    ESP_LOGI(TAG, "PREV key (PLAY mode)");
                    app_mode_track_change(-1);
                }
            } else {
                /* 录音模式：自锁开关，按一下开始、再按一下停止上传。
                   自锁的两个动作分别是下降沿(闭合=低)和上升沿(断开=高)，
                   两个沿都翻转一次。debounce_update 已保证每个沿只触发一次。 */
                ESP_LOGI(TAG, "REC key toggle (level=%s)", dbg_13.stable ? "HIGH" : "LOW");
                app_rec_toggle();
            }
        }

        /* GPIO14：播放模式进入耳机设置页（原下一首功能取消），仅下降沿 */
        if (debounce_update(&dbg_14, k14_now)) {
            if (mode == APP_MODE_PLAY && !dbg_14.stable) {
                ESP_LOGI(TAG, "SETUP key (PLAY mode) -> enter headset setup");
                headset_setup_enter();
            }
        }

        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

void keys_start(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << APP_KEY_MODE_GPIO) |
                        (1ULL << APP_KEY_REC_GPIO) |
                        (1ULL << APP_KEY_NEXT_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);
    ESP_LOGI(TAG, "keys ready: MODE=GPIO%d PREV/REC=GPIO%d NEXT=GPIO%d",
             APP_KEY_MODE_GPIO, APP_KEY_REC_GPIO, APP_KEY_NEXT_GPIO);
    xTaskCreate(keys_task, "keys", 2048, NULL, 3, NULL);
}
