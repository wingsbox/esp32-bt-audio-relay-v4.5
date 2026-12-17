/* 耳机设置页状态机（V3.5）。
   播放模式按 GPIO14 进入 → BR/EDR inquiry → 列表上下选 → 再按 GPIO14 确认，
   选中 BDA 存 NVS 并连接，回播放页。闪烁/扫描细节由 OLED 模块呈现。 */
#include <string.h>
#include "esp_log.h"

#include "bt_scan.h"
#include "a2d_source.h"
#include "app_mode.h"
#include "headset_setup.h"

static const char *TAG = "hs_setup";

static hs_state_t s_state = HS_IDLE;
static int s_cursor = 0;

bool headset_setup_active(void)
{
    return s_state != HS_IDLE;
}

hs_state_t headset_setup_state(void) { return s_state; }
int headset_setup_cursor(void) { return s_cursor; }

bool headset_setup_enter(void)
{
    if (s_state != HS_IDLE) return false;
    if (app_mode_get() != APP_MODE_PLAY) {
        ESP_LOGW(TAG, "not in PLAY mode, ignore setup key");
        return false;
    }

    /* 让出射频：停 A2DP 重连定时器并断开当前链路。
       BR/EDR inquiry 与 A2DP 连接不能并发（LMP 0x22 超时）。 */
    a2d_source_suspend_for_scan();

    s_cursor = 0;
    s_state = HS_SCANNING;
    bt_scan_begin();
    ESP_LOGI(TAG, "enter headset setup (scanning)");
    return true;
}

void headset_setup_move(int delta)
{
    if (s_state == HS_IDLE) return;
    int n = bt_scan_count();
    if (n <= 0) return;
    if (s_cursor >= n) s_cursor = n - 1;

    if (delta < 0) {
        if (s_cursor > 0) s_cursor--;
    } else if (delta > 0) {
        if (s_cursor < n - 1) s_cursor++;
    }
    ESP_LOGI(TAG, "cursor=%d/%d", s_cursor, n);
}

void headset_setup_confirm(void)
{
    if (s_state == HS_IDLE) return;

    const bt_scan_dev_t *dev = bt_scan_get(s_cursor);
    if (dev == NULL) {
        /* 列表还没结果：不取消扫描。若 inquiry 已自然结束则重新发起一轮，
           让用户在设置页反复按 14 都能继续发现设备。 */
        ESP_LOGW(TAG, "no device yet, keep/redo scanning");
        if (!bt_scan_active()) bt_scan_begin();
        s_state = HS_SCANNING;
        return;
    }

    bt_scan_end();  /* 选中有效设备才停止 inquiry，避免连接与扫描并发 */

    a2d_source_set_bda(dev->bda);

    s_state = HS_IDLE;

    /* 重新连接选中的耳机（profile 常驻，只走 connect + arm timer）。
       fetch/ring 未停，重连 START 后自然续上播放。 */
    a2d_source_start();

    ESP_LOGI(TAG, "selected '%s', back to PLAY", dev->name);
}
