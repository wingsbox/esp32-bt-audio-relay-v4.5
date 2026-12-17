/* A2DP Source：把 PCM 推送给作为 Sink 的蓝牙耳机。
   初始化与数据回调签名来自乐鑫 esp_a2dp API 文档。 */
#include <string.h>
#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"

#include "esp_a2dp_api.h"
#include "esp_avrc_api.h"
#include "nvs_flash.h"
#include "nvs.h"

#include "app_config.h"
#include "audio_sink.h"
#include "a2d_source.h"

static const char *TAG = "a2d_src";

/* V3.5: 目标耳机 BDA 开机从 NVS 读回（设置页选中的耳机），未写入过用默认值。 */
#define NVS_NS_BT    "app_bt"
#define NVS_KEY_BDA  "headset_bda"
static esp_bd_addr_t s_target_bda = APP_HEADSET_BDA;
static bool s_streaming = false;
static bool s_connected = false;
static bool s_inited = false;             /* profile 只 init 一次，常驻不 deinit */
static bool s_paused = false;             /* V3.1：切到录音时挂起 A2DP 音频，链路保持 */
static esp_timer_handle_t s_reconnect_timer = NULL;
static esp_timer_handle_t s_prefill_timer = NULL;

/* AVRCP Target：接收耳机作为控制器发来的 passthrough 按键命令。 */
static void bt_avrc_tg_cb(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *param)
{
    switch (event) {
    case ESP_AVRC_TG_PASSTHROUGH_CMD_EVT:
        ESP_LOGI(TAG, "AVRC key code=0x%02x state=%u",
                 param->psth_cmd.key_code, (unsigned)param->psth_cmd.key_state);
        break;
    case ESP_AVRC_TG_CONNECTION_STATE_EVT:
        ESP_LOGI(TAG, "AVRC TG connected=%d", param->conn_stat.connected ? 1 : 0);
        break;
    default:
        break;
    }
}

/* 缓冲达到阈值后再发 START，避免 A2DP 一开始就拉取空 ring。 */
static void prefill_start_cb(void *arg)
{
    (void)arg;
    if (!s_connected || s_streaming) {
        return;
    }
    if (!audio_sink_ready()) {
        return;   /* 下一轮 tick 再查，不重复发 START */
    }
    esp_err_t err = esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "START issued after audio prefill");
        if (s_prefill_timer != NULL) {
            esp_timer_stop(s_prefill_timer);
        }
    } else {
        ESP_LOGW(TAG, "START after prefill failed: %s", esp_err_to_name(err));
    }
}

/* 未连接时周期性重试连接，连上后停止定时器。 */
static void reconnect_cb(void *arg)
{
    /* 挂起期间（录音模式）不主动连 A2DP：链路本来就保持，
       若真掉了等 resume 时统一处理，避免和 HFP 抢同一链路。 */
    if (s_connected || s_paused) {
        return;
    }
    esp_err_t err = esp_a2d_source_connect(s_target_bda);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "reconnect attempt started");
    } else {
        ESP_LOGW(TAG, "reconnect failed: %s", esp_err_to_name(err));
    }
}

/* A2DP 事件回调 */
static void bt_a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param)
{
    switch (event) {
    case ESP_A2D_CONNECTION_STATE_EVT:
        ESP_LOGI(TAG, "connection state=%d", param->conn_stat.state);
        if (param->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
            s_connected = true;
            memcpy(s_target_bda, param->conn_stat.remote_bda, sizeof(esp_bd_addr_t));
            esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
        } else if (param->conn_stat.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
            s_connected = false;
            s_streaming = false;
            if (s_prefill_timer != NULL) {
                esp_timer_stop(s_prefill_timer);
            }
        }
        break;
    case ESP_A2D_AUDIO_STATE_EVT:
        ESP_LOGI(TAG, "audio state=%d", param->audio_stat.state);
        s_streaming = (param->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED);
        break;
    case ESP_A2D_MEDIA_CTRL_ACK_EVT:
        ESP_LOGI(TAG, "media ctrl ack cmd=%d status=%d",
                 param->media_ctrl_stat.cmd, param->media_ctrl_stat.status);
        /* 只在 CHECK_SRC_RDY 成功后发一次 START。
           原实现对所有 ACK 都回 START，导致 START->ACK->START 无限递归。 */
        if (param->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY &&
                param->media_ctrl_stat.status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS &&
                !s_streaming) {
            if (audio_sink_ready()) {
                esp_err_t err = esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
                if (err != ESP_OK) {
                    ESP_LOGW(TAG, "START failed: %s", esp_err_to_name(err));
                }
            } else {
                ESP_LOGI(TAG, "audio not prefilled; defer START");
                if (s_prefill_timer != NULL) {
                    esp_err_t err = esp_timer_start_periodic(s_prefill_timer, 100000);
                    if (err != ESP_OK) {
                        ESP_LOGW(TAG, "prefill timer start failed: %s", esp_err_to_name(err));
                    }
                }
            }
        }
        break;
    default:
        break;
    }
}

/* PCM 数据输入回调：协议栈在需要数据时调用本函数填充 buf。 */
static int32_t bt_a2d_data_cb(uint8_t *buf, int32_t len)
{
    if (buf == NULL || len <= 0) {
        return 0;
    }
    if (!s_streaming) {
        memset(buf, 0, len);
        return len;
    }
    return audio_sink_read_pcm(buf, len);
}

/* 开机读回上次设置页选中的耳机 BDA。NVS 未写入或数据无效时保留默认地址。 */
static void load_bda_from_nvs(void)
{
#if APP_CLEAR_TEST_BDA
    /* 一次性调试：清除自动测试写入的目标 BDA，恢复默认耳机。用完改回 0。 */
    {
        nvs_handle_t ch;
        if (nvs_open(NVS_NS_BT, NVS_READWRITE, &ch) == ESP_OK) {
            nvs_erase_key(ch, NVS_KEY_BDA);
            nvs_commit(ch);
            nvs_close(ch);
            ESP_LOGW(TAG, "TEST: erased headset_bda from NVS");
        }
    }
#endif
    nvs_handle_t h;
    if (nvs_open(NVS_NS_BT, NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof(esp_bd_addr_t);
    uint8_t tmp[sizeof(esp_bd_addr_t)] = {0};
    esp_err_t err = nvs_get_blob(h, NVS_KEY_BDA, tmp, &len);
    nvs_close(h);
    if (err != ESP_OK || len != sizeof(esp_bd_addr_t)) return;
    bool any = false;
    for (int i = 0; i < 6; i++) if (tmp[i]) { any = true; break; }
    if (!any) return;
    memcpy(s_target_bda, tmp, sizeof(esp_bd_addr_t));
    ESP_LOGI(TAG, "BDA loaded from NVS: %02x:%02x:%02x:%02x:%02x:%02x",
             s_target_bda[0], s_target_bda[1], s_target_bda[2],
             s_target_bda[3], s_target_bda[4], s_target_bda[5]);
}

bool a2d_source_set_bda(const esp_bd_addr_t bda)
{
    if (bda == NULL) return false;
    bool any = false;
    for (int i = 0; i < 6; i++) if (bda[i]) { any = true; break; }
    if (!any) return false;

    memcpy(s_target_bda, bda, sizeof(esp_bd_addr_t));

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS_BT, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, NVS_KEY_BDA, s_target_bda, sizeof(esp_bd_addr_t));
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "target BDA saved (err=%s): %02x:%02x:%02x:%02x:%02x:%02x",
             esp_err_to_name(err), s_target_bda[0], s_target_bda[1],
             s_target_bda[2], s_target_bda[3], s_target_bda[4], s_target_bda[5]);
    return true;
}

void a2d_source_get_bda(esp_bd_addr_t out_bda)
{
    if (out_bda != NULL) memcpy(out_bda, s_target_bda, sizeof(esp_bd_addr_t));
}

bool a2d_source_connected(void)
{
    return s_connected;
}

bool a2d_source_streaming(void)
{
    return s_streaming;
}

void a2d_source_start(void)
{
    /* Profile 只 init 一次并常驻：反复 deinit/init 会把 BT 内部堆切碎，
       切回 PLAY 时 SBC 编码缓冲 malloc(4112) 失败(largest=4096)，
       A2DP 停在 audio state=1、ring 无消费者、fetch 停摆、UND 狂涨。
       改为运行时只 disconnect/connect，缓冲常驻，避免堆碎片。 */
    if (!s_inited) {
        /* 先用 AVRC 再用 A2DP，文档要求与 AVRC 联用时先初始化 AVRC。 */
        esp_avrc_ct_init();
        /* 同时启用 Target，才能收到耳机按键；只启用 CT 时应用收不到按键事件。 */
        ESP_ERROR_CHECK(esp_avrc_tg_register_callback(bt_avrc_tg_cb));
        ESP_ERROR_CHECK(esp_avrc_tg_init());
        esp_a2d_register_callback(&bt_a2d_cb);
        esp_a2d_source_register_data_callback(bt_a2d_data_cb);
        esp_a2d_source_init();
        s_inited = true;

        const esp_timer_create_args_t prefill_args = {
            .callback = prefill_start_cb,
            .name = "a2d_prefill_start",
        };
        ESP_ERROR_CHECK(esp_timer_create(&prefill_args, &s_prefill_timer));
        ESP_LOGI(TAG, "A2DP profile init once (resident)");
        /* V3.5: profile 首次初始化时读回设置页记忆的耳机地址。 */
        load_bda_from_nvs();
    }

    /* 目标地址为全 0 时未配置，跳过连接，等待用户填 app_config.h。 */
    bool any = false;
    for (int i = 0; i < 6; i++) {
        if (s_target_bda[i] != 0) { any = true; break; }
    }
    if (!any) {
        ESP_LOGW(TAG, "headset BDA not configured; set APP_HEADSET_BDA in app_config.h");
        return;
    }

    /* 立即连接一次，并挂上 12 秒周期重连定时器。
       V3.5: 定时器可能已存在但被 suspend_for_scan 停掉，故统一先 stop 再 start，
       既能首次启动，也能在设置页选完耳机后恢复重连。 */
    esp_a2d_source_connect(s_target_bda);
    if (s_reconnect_timer == NULL) {
        const esp_timer_create_args_t timer_args = {
            .callback = reconnect_cb,
            .name = "a2d_reconnect",
        };
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_reconnect_timer));
    }
    esp_timer_stop(s_reconnect_timer);
    ESP_ERROR_CHECK(esp_timer_start_periodic(s_reconnect_timer, 12000000));
    ESP_LOGI(TAG, "auto-reconnect armed every 12s");
}

void a2d_source_stop(void)
{
    if (s_reconnect_timer) {
        esp_timer_stop(s_reconnect_timer);
        esp_timer_delete(s_reconnect_timer);
        s_reconnect_timer = NULL;
    }
    if (s_prefill_timer) {
        esp_timer_stop(s_prefill_timer);
    }
    if (s_connected) {
        esp_a2d_source_disconnect(s_target_bda);
    }
    s_streaming = false;
    s_connected = false;

    /* 只断开连接，不 deinit profile：保留 SBC/AVRC 缓冲常驻，
       避免与 HFP 反复切换时堆碎片化导致下次 start 分配失败。 */
    s_paused = false;
    ESP_LOGI(TAG, "A2DP source disconnected (profile kept resident)");
}

/* V3.5 扫描前让出射频：停掉重连定时器 + 断开当前链路。
   inquiry 与 A2DP 连接不能并发（会触发 LMP 0x22 超时），故扫描期间彻底停连。 */
void a2d_source_suspend_for_scan(void)
{
    if (s_reconnect_timer != NULL) {
        esp_timer_stop(s_reconnect_timer);
    }
    if (s_prefill_timer != NULL) {
        esp_timer_stop(s_prefill_timer);
    }
    if (s_connected) {
        esp_a2d_source_disconnect(s_target_bda);
    }
    s_connected = false;
    s_streaming = false;
    s_paused = false;
    ESP_LOGI(TAG, "A2DP suspended for BT inquiry (timer stopped, link down)");
}

/* V3.1 pause：只挂起音频流，ACL 链路保持，不 disconnect。
   这样切到录音时耳机不会被断链，切回播放也无需重新握手。 */
void a2d_source_pause(void)
{
    s_paused = true;
    if (s_prefill_timer != NULL) {
        esp_timer_stop(s_prefill_timer);
    }
    if (s_connected && s_streaming) {
        esp_err_t err = esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_SUSPEND);
        ESP_LOGI(TAG, "A2DP SUSPEND issued (link kept): %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "A2DP pause (not streaming, link state=%d)", s_connected ? 1 : 0);
    }
    s_streaming = false;
}

/* V3.1 resume：在已有链路上重新启动音频流，跳过 connect/握手。
   若链路意外已断，退回完整 connect 流程兜底。 */
void a2d_source_resume(void)
{
    s_paused = false;
    if (!s_connected) {
        /* 链路意外断开，走完整连接流程兜底 */
        ESP_LOGW(TAG, "A2DP link lost during pause, full reconnect");
        esp_a2d_source_connect(s_target_bda);
        if (s_reconnect_timer != NULL) {
            esp_timer_start_periodic(s_reconnect_timer, 12000000);
        }
        return;
    }
    /* 链路还在：等 ring 预填充后发 START（复用 CHECK_SRC_RDY 确认源就绪）。 */
    esp_err_t err = esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
    ESP_LOGI(TAG, "A2DP resume: CHECK_SRC_RDY on live link: %s", esp_err_to_name(err));
    if (err != ESP_OK) {
        /* CHECK_SRC_RDY 失败时直接尝试 START */
        esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
    }
}
