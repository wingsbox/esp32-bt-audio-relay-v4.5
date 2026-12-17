/* 工程入口：按依赖顺序启动各链路。 */
#include "esp_timer.h"
#include "esp_log.h"

#include "app_config.h"
#include "bt_init.h"
#include "wifi_link.h"
#include "audio_sink.h"
#include "a2d_source.h"
#include "hfp_ag.h"
#include "oled_display.h"
#include "app_mode.h"
#include "keys.h"
#include "headset_setup.h"

static const char *TAG = "app_main";

#if APP_SETUP_TEST
/* 临时验证 V3.5 耳机设置状态机：进设置→扫描→上下→确认→回播放。 */
static int s_setup_tick = 0;
static void setup_test_cb(void *arg)
{
    (void)arg;
    s_setup_tick++;
    if (s_setup_tick == 8) {
        ESP_LOGI(TAG, "SETUP TEST #1: enter");
        headset_setup_enter();
    } else if (s_setup_tick == 20) {
        ESP_LOGI(TAG, "SETUP TEST #2: move down");
        headset_setup_move(+1);
    } else if (s_setup_tick == 22) {
        ESP_LOGI(TAG, "SETUP TEST #3: move up");
        headset_setup_move(-1);
    } else if (s_setup_tick == 24) {
        ESP_LOGI(TAG, "SETUP TEST #4: confirm");
        headset_setup_confirm();
    }
}
static void setup_test_start(void)
{
    const esp_timer_create_args_t args = {
        .callback = setup_test_cb,
        .name = "setup_test",
    };
    esp_timer_handle_t timer = NULL;
    esp_timer_create(&args, &timer);
    esp_timer_start_periodic(timer, 1000000);
    ESP_LOGI(TAG, "SETUP TEST enabled (8s enter, 20/22 move, 24 confirm)");
}
#endif

#if APP_AUTO_SWITCH_TEST
/* 无人值守验证录音键：每秒 tick，一轮序列：
   15s 切录音 -> 22s（SCO 应已连、REC INIT 消失）模拟按住录音键
   -> 30s 松开（触发上传）。覆盖"就绪后按键没反应"的真实场景。 */
static int s_auto_tick = 0;
static void auto_switch_cb(void *arg)
{
    (void)arg;
    s_auto_tick++;
    if (s_auto_tick == 15) {
        ESP_LOGI(TAG, "AUTO TEST #1: PLAY -> RECORD");
        app_mode_toggle();
    } else if (s_auto_tick == 22) {
        ESP_LOGI(TAG, "AUTO TEST #2: REC key toggle #1 -> START");
        app_rec_toggle();
    } else if (s_auto_tick == 30) {
        ESP_LOGI(TAG, "AUTO TEST #3: REC key toggle #2 -> STOP + upload");
        app_rec_toggle();
    }
}
static void auto_switch_test_start(void)
{
    const esp_timer_create_args_t args = {
        .callback = auto_switch_cb,
        .name = "auto_switch_test",
    };
    esp_timer_handle_t timer = NULL;
    esp_timer_create(&args, &timer);
    esp_timer_start_periodic(timer, 1000000); /* 1s tick */
    ESP_LOGI(TAG, "auto REC-key pending test ENABLED (15s->REC, 16s->press, 24s->release)");
}
#endif

void app_main(void)
{
    ESP_LOGI(TAG, "bt audio relay start");

    /* 1. NVS 与经典蓝牙协议栈 */
    bt_init_start();

    /* V3.5: 经典蓝牙发现改为播放模式按 GPIO14 进入设置页时按需启动，
       不再开机常驻扫描（inquiry 与 A2DP 连接争抢射频会导致超时）。 */

    /* 2. WiFi STA 与 ESP-NOW。必须先于音频抓取：
       esp_netif_init() 建立 LwIP 内核，抓取任务才能安全发起 HTTP 连接。 */
    wifi_link_start();

#if APP_SCAN_ONLY
    /* 3. 仅扫描模式：不启动任何连接 profile，避免 inquiry 与连接争抢射频。 */
    app_mode_init();
#else
    /* 3. 开机固定进入 PLAY：音频抓取 + A2DP。
       切模式（GPIO12）走 app_mode_toggle 运行时切换——强杀/重建 fetch 任务，
       清缓冲从头播放，不重启整机、不断 WiFi/BT 链路（V1.1 不重启版本）。
       旧软重启方案的 NVS 目标模式读写函数保留但不再用于开机分发。 */
    app_mode_init();

    /* 音频缓冲与抓取任务（内部会等 WiFi 拿到 IP 再连接） */
    audio_sink_start();

    /* A2DP Source：推送音频到耳机 */
    a2d_source_start();

#if APP_ENABLE_HFP
    hfp_ag_start();
#endif
#endif

    keys_start();

    /* 7. OLED 状态显示：最后启动，失败只打日志不影响音频链路。 */
    oled_display_start();

    ESP_LOGI(TAG, "all links started");

#if APP_AUTO_SWITCH_TEST
    auto_switch_test_start();
#endif
#if APP_SETUP_TEST
    setup_test_start();
#endif
}
