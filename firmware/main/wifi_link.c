/* WiFi STA 与 ESP-NOW 接收。
   ESP-NOW 回调签名来自乐鑫 esp_now API 文档（v5.4）。
   回调运行在 WiFi 任务，只做最短处理，地址通过队列交给音频任务。 */
#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_now.h"

#include "app_config.h"
#include "audio_sink.h"
#include "wifi_link.h"

static const char *TAG = "wifi_link";
static bool s_connected = false;
static char s_ip[16] = "0.0.0.0";

static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_connected = false;
        snprintf(s_ip, sizeof(s_ip), "0.0.0.0");
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        s_connected = true;
        ip_event_got_ip_t *evt = (ip_event_got_ip_t *)data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&evt->ip_info.ip));
        ESP_LOGI(TAG, "STA got IP: %s", s_ip);
    }
}

/* ESP-NOW 收到消息：把载荷当作 URL 字符串解析。 */
static void espnow_recv_cb(const esp_now_recv_info_t *info,
                           const uint8_t *data, int data_len)
{
    if (data == NULL || data_len <= 0 || data_len > 512) {
        return;
    }
    char url[513] = {0};
    memcpy(url, data, data_len);
    url[data_len] = '\0';
    if (strncmp(url, "http://", 7) == 0) {
        audio_sink_set_url(url);
        ESP_LOGI(TAG, "espnow url updated");
    }
}

void wifi_link_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_cfg = {0};
    strncpy((char *)wifi_cfg.sta.ssid, APP_WIFI_SSID, sizeof(wifi_cfg.sta.ssid) - 1);
    strncpy((char *)wifi_cfg.sta.password, APP_WIFI_PASSWORD, sizeof(wifi_cfg.sta.password) - 1);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
    /* 关闭 STA 省电：省电唤醒会给 TCP 流引入抖动，放大音频缓冲欠载。 */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_connect());

    /* ESP-NOW 建议在 WiFi 启动后初始化。 */
    ESP_ERROR_CHECK(esp_now_init());
    ESP_ERROR_CHECK(esp_now_register_recv_cb(espnow_recv_cb));
}

bool wifi_link_connected(void)
{
    return s_connected;
}

const char *wifi_link_ip(char *buf, size_t len)
{
    if (buf != NULL && len > 0) {
        strncpy(buf, s_connected ? s_ip : "0.0.0.0", len - 1);
        buf[len - 1] = '\0';
    }
    return buf;
}
