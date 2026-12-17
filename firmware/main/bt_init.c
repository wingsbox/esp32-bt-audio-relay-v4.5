/* 蓝牙控制器与协议栈初始化。
   顺序来自乐鑫 a2dp_source 官方示例，仅改为经典蓝牙单模。 */
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_err.h"
#include "nvs_flash.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_coexist.h"

#include "bt_init.h"
#include "app_config.h"
#include "bt_scan.h"

static const char *TAG = "bt_init";

#if !APP_SCAN_ONLY
static void gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    /* V3.5: 发现事件统一转发给 bt_scan（本回调是全局唯一的 GAP 回调，
       bt_scan 不得自行注册，否则配对 PIN/SSP 回调会被覆盖）。 */
    if (event == ESP_BT_GAP_DISC_RES_EVT ||
            event == ESP_BT_GAP_DISC_STATE_CHANGED_EVT) {
        bt_scan_gap_handler(event, param);
        return;
    }
    switch (event) {
    case ESP_BT_GAP_AUTH_CMPL_EVT:

        ESP_LOGI(TAG, "AUTH_CMPL bda=" ESP_BD_ADDR_STR " status=%d name=%s",
                 ESP_BD_ADDR_HEX(param->auth_cmpl.bda), param->auth_cmpl.stat,
                 (char *)param->auth_cmpl.device_name);
        break;
    case ESP_BT_GAP_PIN_REQ_EVT: {
        ESP_LOGI(TAG, "PIN_REQ min16=%d, reply 1234", param->pin_req.min_16_digit);
        esp_bt_pin_code_t pin_code;
        if (param->pin_req.min_16_digit) {
            memset(pin_code, '0', 16);
            esp_bt_gap_pin_reply(param->pin_req.bda, true, 16, pin_code);
        } else {
            pin_code[0] = '1'; pin_code[1] = '2';
            pin_code[2] = '3'; pin_code[3] = '4';
            esp_bt_gap_pin_reply(param->pin_req.bda, true, 4, pin_code);
        }
        break;
    }
    case ESP_BT_GAP_CFM_REQ_EVT:
        ESP_LOGI(TAG, "SSP CFM_REQ num=%06u, auto confirm", (unsigned)param->cfm_req.num_val);
        esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
        break;
    case ESP_BT_GAP_KEY_NOTIF_EVT:
        ESP_LOGI(TAG, "SSP KEY_NOTIF passkey=%06u", (unsigned)param->key_notif.passkey);
        break;
    case ESP_BT_GAP_KEY_REQ_EVT:
        ESP_LOGI(TAG, "SSP KEY_REQ bda=" ESP_BD_ADDR_STR,
                 ESP_BD_ADDR_HEX(param->key_req.bda));
        break;
    default:
        break;
    }
}
#endif

void bt_init_start(void)
{
    /* 单射频共存偏好，可用 APP_COEX_PREFERENCE 切换做吞吐对照。 */
#if APP_COEX_PREFERENCE == 1
    ESP_ERROR_CHECK(esp_coex_preference_set(ESP_COEX_PREFER_BT));
    ESP_LOGI(TAG, "coex preference = BT");
#elif APP_COEX_PREFERENCE == 2
    ESP_ERROR_CHECK(esp_coex_preference_set(ESP_COEX_PREFER_WIFI));
    ESP_LOGI(TAG, "coex preference = WIFI");
#else
    ESP_LOGI(TAG, "coex preference = DEFAULT");
#endif

    /* NVS 存放 PHY 校准数据，蓝牙初始化前必须就绪。 */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* 释放 BLE 内存，把全部资源留给经典蓝牙。 */
    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));

    ESP_ERROR_CHECK(esp_bluedroid_init());
    ESP_ERROR_CHECK(esp_bluedroid_enable());

#if !APP_SCAN_ONLY
    /* 与官方 a2dp_source 示例一致：设置 SSP IO 能力并自动处理配对事件。 */
    ESP_ERROR_CHECK(esp_bt_gap_register_callback(gap_cb));
    esp_bt_sp_param_t param_type = ESP_BT_SP_IOCAP_MODE;
    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_IO;
    esp_err_t e = esp_bt_gap_set_security_param(param_type, &iocap, sizeof(uint8_t));
    esp_bt_pin_type_t pin_type = ESP_BT_PIN_TYPE_VARIABLE;
    esp_bt_pin_code_t pin_code;
    esp_err_t e2 = esp_bt_gap_set_pin(pin_type, 0, pin_code);
    ESP_LOGI(TAG, "BT security: iocap=%s pin=%s", esp_err_to_name(e), esp_err_to_name(e2));
#endif

#if APP_CLEAR_BT_BOND
    int bond_num = esp_bt_gap_get_bond_device_num();
    ESP_LOGI(TAG, "bonded devices before clear: %d", bond_num);
    if (bond_num > 0) {
        esp_bd_addr_t list[8];
        int n = bond_num > 8 ? 8 : bond_num;
        esp_err_t e = esp_bt_gap_get_bond_device_list(&n, list);
        ESP_LOGI(TAG, "get bond list: %s (n=%d)", esp_err_to_name(e), n);
        for (int i = 0; i < n; i++) {
            esp_err_t r = esp_bt_gap_remove_bond_device(list[i]);
            ESP_LOGI(TAG, "remove bond[%d]: %02x:%02x:%02x:%02x:%02x:%02x -> %s",
                     i, list[i][0], list[i][1], list[i][2],
                     list[i][3], list[i][4], list[i][5], esp_err_to_name(r));
        }
    }
#endif

    ESP_LOGI(TAG, "classic bluetooth stack ready");
}
