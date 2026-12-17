/* 经典蓝牙（BR/EDR）设备发现，供 OLED 耳机设置页使用。
   API 与回调签名照 ESP-IDF v5.4.5 的 esp_gap_bt_api.h 实现。

   V3.5: 发现结果存入去重列表供 OLED 显示；GAP 回调统一由 bt_init 注册，
   本模块只提供 bt_scan_gap_handler 让 bt_init 转发事件——绝不自行注册，
   否则会覆盖 bt_init 里的配对 PIN/SSP 回调，导致新耳机配不上。 */
#include <stdbool.h>
#include <string.h>
#include "esp_log.h"
#include "esp_bt.h"
#include "esp_gap_bt_api.h"
#include "esp_err.h"

#include "bt_scan.h"

static const char *TAG = "bt_scan";

static bt_scan_dev_t s_devs[BT_SCAN_MAX_DEV];
static int s_count = 0;
static volatile bool s_active = false;

/* 从 EIR 字节流中提取 Complete/Short Local Name。 */
static void name_from_eir(const uint8_t *eir, int len, char *out, size_t out_size)
{
    if (eir == NULL || len <= 0 || out_size == 0) {
        return;
    }
    int i = 0;
    while (i < len) {
        int field_len = eir[i];
        if (field_len == 0 || i + field_len > len) {
            break;
        }
        uint8_t type = eir[i + 1];
        if (type == ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME ||
                type == ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME) {
            int name_len = field_len - 1;
            if (name_len > (int)out_size - 1) {
                name_len = (int)out_size - 1;
            }
            memcpy(out, &eir[i + 2], name_len);
            out[name_len] = '\0';
            return;
        }
        i += field_len + 1;
    }
}

/* 按 BDA 去重：已存在则（若有名字）更新名字，否则追加到列表末尾。 */
static void dev_add(const esp_bd_addr_t bda, const char *name)
{
    for (int i = 0; i < s_count; i++) {
        if (memcmp(s_devs[i].bda, bda, sizeof(esp_bd_addr_t)) == 0) {
            if (name != NULL && name[0] != '\0' && s_devs[i].name[0] == '\0') {
                strncpy(s_devs[i].name, name, sizeof(s_devs[i].name) - 1);
                s_devs[i].name[sizeof(s_devs[i].name) - 1] = '\0';
            }
            return;
        }
    }
    if (s_count >= BT_SCAN_MAX_DEV) {
        return;
    }
    memcpy(s_devs[s_count].bda, bda, sizeof(esp_bd_addr_t));
    s_devs[s_count].name[0] = '\0';
    if (name != NULL) {
        strncpy(s_devs[s_count].name, name, sizeof(s_devs[s_count].name) - 1);
        s_devs[s_count].name[sizeof(s_devs[s_count].name) - 1] = '\0';
    }
    s_count++;
}

void bt_scan_gap_handler(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_BT_GAP_DISC_RES_EVT: {
        char name[ESP_BT_GAP_MAX_BDNAME_LEN + 1] = {0};
        /* v5.4: 名称/EIR 都在 disc_res.prop[] 里，按类型提取 */
        for (int i = 0; i < param->disc_res.num_prop; i++) {
            esp_bt_gap_dev_prop_t *p = &param->disc_res.prop[i];
            if (p->type == ESP_BT_GAP_DEV_PROP_BDNAME) {
                int n = p->len > ESP_BT_GAP_MAX_BDNAME_LEN ?
                        ESP_BT_GAP_MAX_BDNAME_LEN : p->len;
                memcpy(name, (const char *)p->val, n);
                name[n] = '\0';
            } else if (p->type == ESP_BT_GAP_DEV_PROP_EIR && name[0] == '\0') {
                name_from_eir((const uint8_t *)p->val, p->len, name, sizeof(name));
            }
        }
        dev_add(param->disc_res.bda, name);
        ESP_LOGI(TAG, "found " ESP_BD_ADDR_STR " name='%s'",
                 ESP_BD_ADDR_HEX(param->disc_res.bda), name);
        break;
    }
    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
        ESP_LOGI(TAG, "discovery state=%d (0=idle/complete)",
                 param->disc_st_chg.state);
        if (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
            s_active = false;
            ESP_LOGI(TAG, "discovery complete, %d device(s) in list", s_count);
        }
        break;
    default:
        break;
    }
}

void bt_scan_clear(void)
{
    memset(s_devs, 0, sizeof(s_devs));
    s_count = 0;
}

void bt_scan_begin(void)
{
    bt_scan_clear();
    s_active = true;
    /* GENERAL_INQUIRY，inq_len=0x0C（约 15.4 秒），num_rsps=0 不限数量 */
    esp_err_t err = esp_bt_gap_start_discovery(
        ESP_BT_INQ_MODE_GENERAL_INQUIRY, 0x0C, 0);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "inquiry started (max ~15s)");
    } else {
        s_active = false;
        ESP_LOGW(TAG, "start discovery failed: %s", esp_err_to_name(err));
    }
}

void bt_scan_end(void)
{
    if (s_active) {
        esp_bt_gap_cancel_discovery();
        s_active = false;
        ESP_LOGI(TAG, "inquiry cancelled, list kept (%d)", s_count);
    }
}

int bt_scan_count(void) { return s_count; }

const bt_scan_dev_t *bt_scan_get(int idx)
{
    if (idx < 0 || idx >= s_count) return NULL;
    return &s_devs[idx];
}

bool bt_scan_active(void) { return s_active; }
