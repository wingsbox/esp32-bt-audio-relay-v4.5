/* HFP AG：ESP32 充当音频网关（相当于手机），从耳机麦克风收语音。
   与 A2DP Source 互斥使用：进入录音模式才 init，退出时 deinit。 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "esp_bt.h"

#include "esp_hf_ag_api.h"

#include "app_config.h"
#include "hfp_ag.h"
#include "rec_upload.h"

static const char *TAG = "hfp_ag";
static esp_bd_addr_t s_target_bda = APP_HEADSET_BDA;
static bool s_audio_connected = false;
static bool s_slc_connected = false;
static bool s_profile_ready = false;
static bool s_started = false;
static bool s_call_answered = false;
static esp_timer_handle_t s_reconnect_timer = NULL;
static esp_timer_handle_t s_tx_ready_timer = NULL;
static esp_timer_handle_t s_answer_timer = NULL;   /* 一次性：延时触发接听+SCO */

static void bt_hf_ag_incoming_data(const uint8_t *buf, uint32_t len);
static uint32_t bt_hf_ag_outgoing_data(uint8_t *buf, uint32_t len);
static void tx_ready_cb(void *arg);
static void answer_timer_cb(void *arg);

static void reconnect_cb(void *arg)
{
    (void)arg;
    if (!s_started || !s_profile_ready || s_slc_connected) return;
    esp_err_t err = esp_hf_ag_slc_connect(s_target_bda);
    if (err == ESP_OK) ESP_LOGI(TAG, "SLC reconnect attempt started");
    else ESP_LOGW(TAG, "SLC reconnect failed: %s", esp_err_to_name(err));
}

static void tx_ready_cb(void *arg)
{
    (void)arg;
    /* 必须周期性通知底层来取 outgoing 数据，否则 eSCO 没有下行包，链路会掉。 */
    if (s_audio_connected) esp_hf_ag_outgoing_data_ready();
}

static void answer_and_connect(esp_bd_addr_t addr)
{
    if (s_call_answered) return;
    s_call_answered = true;
    char number[] = "123456";
    esp_err_t e1 = esp_hf_ag_answer_call(
        addr, 1, 0,
        ESP_HF_CALL_STATUS_CALL_IN_PROGRESS, ESP_HF_CALL_SETUP_STATUS_IDLE,
        number, ESP_HF_CALL_ADDR_TYPE_UNKNOWN);
    esp_err_t e2 = esp_hf_ag_ciev_report(addr, ESP_HF_IND_TYPE_CALL, 1);
    esp_err_t e3 = esp_hf_ag_ciev_report(addr, ESP_HF_IND_TYPE_CALLSETUP, 0);
    esp_err_t e4 = esp_hf_ag_audio_connect(addr);
    ESP_LOGI(TAG, "answer+connect: answer=%s call=%s setup=%s audio=%s",
             esp_err_to_name(e1), esp_err_to_name(e2), esp_err_to_name(e3),
             esp_err_to_name(e4));
}

/* 用 esp_timer 延时接听，替代临时 xTaskCreate：运行时堆紧张时 2048 栈任务
   会创建失败导致 SCO 永远建不起来；timer 复用系统任务不额外占栈。 */
static void answer_timer_cb(void *arg)
{
    (void)arg;
    if (s_started && s_slc_connected && !s_audio_connected) {
        /* 如果耳机没有主动发 ATA，则 AG 侧自动接听并建立 SCO。 */
        answer_and_connect(s_target_bda);
    }
}

static void bt_hf_ag_cb(esp_hf_cb_event_t event, esp_hf_cb_param_t *param)
{
    switch (event) {
    case ESP_HF_PROF_STATE_EVT:
        ESP_LOGI(TAG, "profile state=%d", param->prof_stat.state);
        if (param->prof_stat.state == ESP_HF_INIT_SUCCESS) {
            s_profile_ready = true;
            esp_hf_ag_slc_connect(s_target_bda);
        } else if (param->prof_stat.state == ESP_HF_DEINIT_SUCCESS) {
            s_profile_ready = false;
            s_slc_connected = false;
            s_audio_connected = false;
        }
        break;
    case ESP_HF_CONNECTION_STATE_EVT:
        ESP_LOGI(TAG, "SLC state=%d", param->conn_stat.state);
        /* 部分耳机只到 CONNECTED(2) 不发 SLC_CONNECTED(3)，随后 RFCOMM 超时断开。
           放宽到 >=2 即发起来电流程，抢在 5 秒超时前建立 SCO。 */
        s_slc_connected = (param->conn_stat.state >=
                           ESP_HF_CONNECTION_STATE_CONNECTED);
        /* 只在真正 SLC_CONNECTED(3) 才发来电流程；CONNECTED(2) 期间
           CIND 协商未完成，提前发 CIEV 会让耳机状态机混乱并断开 RFCOMM。 */
        if (s_slc_connected && param->conn_stat.state ==
                               ESP_HF_CONNECTION_STATE_SLC_CONNECTED) {
            s_call_answered = false;
            /* HFP SLC 建好后才分配录音缓冲：连接/SDP 协商阶段需要连续 4KB，
               此时分配会把堆切碎导致 SDP 失败、耳机连不上。 */
            rec_upload_alloc();
            esp_err_t e1 = esp_hf_ag_ciev_report(s_target_bda, ESP_HF_IND_TYPE_SERVICE, 1);
            esp_err_t e2 = esp_hf_ag_ciev_report(s_target_bda, ESP_HF_IND_TYPE_CALL, 0);
            esp_err_t e3 = esp_hf_ag_ciev_report(s_target_bda, ESP_HF_IND_TYPE_CALLSETUP, 1);
            ESP_LOGI(TAG, "incoming indicators: svc=%s call=%s setup=%s",
                     esp_err_to_name(e1), esp_err_to_name(e2), esp_err_to_name(e3));
            if (s_answer_timer) {
                esp_timer_start_once(s_answer_timer, 300 * 1000);
            }
        }
        break;
    case ESP_HF_AUDIO_STATE_EVT:
        ESP_LOGI(TAG, "SCO audio state=%d", param->audio_stat.state);
        /* 2=CVSD CONNECTED, 3=mSBC CONNECTED，两者都要注册数据回调。 */
        s_audio_connected = (param->audio_stat.state >= ESP_HF_AUDIO_STATE_CONNECTED);
        if (s_audio_connected) {
            /* 与 ESP-IDF hfp_ag 示例一致：SCO 连上后才注册数据回调。 */
            esp_err_t e = esp_hf_ag_register_data_callback(
                bt_hf_ag_incoming_data, bt_hf_ag_outgoing_data);
            ESP_LOGI(TAG, "register SCO data callbacks on audio connected: %s",
                     esp_err_to_name(e));
        }
        break;
    case ESP_HF_ATA_RESPONSE_EVT:
        ESP_LOGI(TAG, "HF sent ATA, answer call now");
        answer_and_connect(param->ata_rep.remote_addr);
        break;
    /* ---- 以下为 HFP SLC 服务级协商：HF 发 AT 查询，AG 必须逐条回复，
           否则 SLC 停在 CONNECTED(2) 无法升到 SLC_CONNECTED(3)，SCO 建不起来。 ---- */
    case ESP_HF_CIND_RESPONSE_EVT: {
        esp_err_t e = esp_hf_ag_cind_response(
            param->cind_rep.remote_addr,
            0,  /* call: 无呼叫 */
            0,  /* callsetup: 空闲 */
            1,  /* service: 有服务 */
            4,  /* signal 强度 */
            0,  /* roaming */
            3,  /* battery */
            0); /* callheld */
        ESP_LOGI(TAG, "SLC reply CIND: %s", esp_err_to_name(e));
        break;
    }
    case ESP_HF_COPS_RESPONSE_EVT: {
        esp_err_t e = esp_hf_ag_cops_response(param->cops_rep.remote_addr, "CHINA MOBILE");
        ESP_LOGI(TAG, "SLC reply COPS: %s", esp_err_to_name(e));
        break;
    }
    case ESP_HF_CLCC_RESPONSE_EVT: {
        esp_err_t e = esp_hf_ag_clcc_response(
            param->clcc_rep.remote_addr, 0,
            ESP_HF_CURRENT_CALL_DIRECTION_OUTGOING,
            ESP_HF_CURRENT_CALL_STATUS_ACTIVE,
            ESP_HF_CURRENT_CALL_MODE_VOICE,
            ESP_HF_CURRENT_CALL_MPTY_TYPE_SINGLE, "0",
            ESP_HF_CALL_ADDR_TYPE_UNKNOWN);
        ESP_LOGI(TAG, "SLC reply CLCC: %s", esp_err_to_name(e));
        break;
    }
    case ESP_HF_WBS_RESPONSE_EVT:
        ESP_LOGI(TAG, "SLC codec WBS=%d", (int)param->wbs_rep.codec);
        break;
    default:
        ESP_LOGI(TAG, "HFP event=%d (unhandled)", (int)event);
        break;
    }
}

/* 收到耳机麦克风 SCO 语音数据（Voice over HCI），转给录音模块。 */
static void bt_hf_ag_incoming_data(const uint8_t *buf, uint32_t len)
{
    if (!s_audio_connected) return;
    static uint32_t s_frames = 0;
    if ((s_frames++ % 50) == 0) {
        ESP_LOGI(TAG, "SCO incoming len=%u frame=%u", (unsigned)len, (unsigned)s_frames);
    }
    rec_upload_feed(buf, len);
}

static uint32_t bt_hf_ag_outgoing_data(uint8_t *buf, uint32_t len)
{
    /* eSCO 是双向的，AG 需持续下行数据，耳机才稳定上行麦克风数据。
       验证阶段填 0（CVSD 零比特流），仅用于保持 eSCO 链路。 */
    if (buf == NULL || len == 0) return 0;
    memset(buf, 0, len);
    static uint32_t s_tx_frames = 0;
    if ((s_tx_frames++ % 200) == 0) {
        ESP_LOGI(TAG, "SCO outgoing fill len=%u frame=%u", (unsigned)len,
                 (unsigned)s_tx_frames);
    }
    return len;
}

void hfp_ag_start(void)
{
    if (s_started) return;
    for (int i = 0; i < 6; i++) {
        if (s_target_bda[i] != 0) break;
        if (i == 5) { ESP_LOGW(TAG, "BDA not configured"); return; }
    }

    /* SCO 数据路径运行时切到 HCI，数据才能进 incoming 回调 */
    esp_err_t e = esp_bredr_sco_datapath_set(ESP_SCO_DATA_PATH_HCI);
    ESP_LOGI(TAG, "set SCO datapath HCI: %s", esp_err_to_name(e));

    esp_hf_ag_register_callback(bt_hf_ag_cb);
    e = esp_hf_ag_init();
    ESP_LOGI(TAG, "esp_hf_ag_init: %s", esp_err_to_name(e));
    s_started = true;

    const esp_timer_create_args_t timer_args = {
        .callback = reconnect_cb,
        .name = "hfp_reconnect",
    };
    esp_timer_create(&timer_args, &s_reconnect_timer);
    esp_timer_start_periodic(s_reconnect_timer, 12000000);

    const esp_timer_create_args_t tx_args = {
        .callback = tx_ready_cb,
        .name = "hfp_tx_ready",
    };
    esp_timer_create(&tx_args, &s_tx_ready_timer);
    esp_timer_start_periodic(s_tx_ready_timer, 10000); /* 10ms 触发下行取数 */

    const esp_timer_create_args_t answer_args = {
        .callback = answer_timer_cb,
        .name = "hfp_answer",
    };
    esp_timer_create(&answer_args, &s_answer_timer);
    ESP_LOGI(TAG, "HFP AG started, auto-reconnect every 12s, TX ready every 10ms");
}

void hfp_ag_stop(void)
{
    if (!s_started) return;
    if (s_reconnect_timer) {
        esp_timer_stop(s_reconnect_timer);
        esp_timer_delete(s_reconnect_timer);
        s_reconnect_timer = NULL;
    }
    if (s_tx_ready_timer) {
        esp_timer_stop(s_tx_ready_timer);
        esp_timer_delete(s_tx_ready_timer);
        s_tx_ready_timer = NULL;
    }
    if (s_answer_timer) {
        esp_timer_stop(s_answer_timer);
        esp_timer_delete(s_answer_timer);
        s_answer_timer = NULL;
    }
    if (s_audio_connected) esp_hf_ag_audio_disconnect(s_target_bda);
    if (s_slc_connected) esp_hf_ag_slc_disconnect(s_target_bda);
    esp_hf_ag_deinit();
    s_started = false;
    s_profile_ready = false;
    s_slc_connected = false;
    s_audio_connected = false;
    s_call_answered = false;
    ESP_LOGI(TAG, "HFP AG stopped");
}

bool hfp_ag_audio_connected(void)
{
    return s_audio_connected;
}
