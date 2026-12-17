#ifndef BT_SCAN_H
#define BT_SCAN_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_bt_defs.h"
#include "esp_gap_bt_api.h"

/* 设置页最多显示的发现设备数（OLED 最多 6 行，留余量） */
#define BT_SCAN_MAX_DEV  8

typedef struct {
    esp_bd_addr_t bda;
    char name[ESP_BT_GAP_MAX_BDNAME_LEN + 1];
} bt_scan_dev_t;

/* 由 bt_init 的唯一 GAP 回调转发发现相关事件，禁止本模块自行注册回调
   （esp_bt_gap_register_callback 全局只能有一个，重复注册会覆盖配对回调）。 */
void bt_scan_gap_handler(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param);

/* 启动一次 discovery：清空列表后开始 inquiry（约 15 秒自动结束）。 */
void bt_scan_begin(void);

/* 停止 discovery：只取消 inquiry，保留已发现列表。 */
void bt_scan_end(void);

/* 清空列表。 */
void bt_scan_clear(void);

/* 列表查询。返回 -1 表示 discovery 未激活，>=0 表示剩余秒数（粗略）。 */
int  bt_scan_count(void);
const bt_scan_dev_t *bt_scan_get(int idx);
bool bt_scan_active(void);

#endif
