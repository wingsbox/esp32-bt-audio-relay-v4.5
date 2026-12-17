/* 系统模式状态机：PLAY(A2DP 播放) 与 RECORD(HFP AG 录音) 互斥切换。
   切换由 GPIO12 触发；录音由 GPIO13 按下/松开控制。
   profile 的 init/deinit 有异步回调，切换时在按键任务里串行执行并留稳定延时。 */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "nvs.h"

#include "app_mode.h"
#include "oled_display.h"
#include "a2d_source.h"
#include "hfp_ag.h"
#include "rec_upload.h"
#include "audio_sink.h"

static const char *TAG = "app_mode";

static app_mode_t s_mode = APP_MODE_PLAY;
static rec_state_t s_rec = REC_IDLE;

/* V3.3: 录音键按下状态与待开始意图。
   s_rec_key_down: GPIO13 物理是否按下（press/release 维护）。
   s_rec_pending : 按下时撞上初始化门控/SCO 未就绪，暂存意图，就绪后自动开始。
   这样"切完马上按住"的那一下不会被门控吞掉——用户保持按住即可，就绪自动录。 */
static bool s_rec_key_down = false;
static bool s_rec_pending = false;

/* V3.2: 切到 RECORD 后录音键的就绪时刻（绝对时间，us）。
   HFP profile init + SLC/SCO 建链需要约 2-3 秒；这段时间内即使按键也不开始录音，
   OLED 最后一行显示 "REC INIT" 提示就绪倒计时，到期后恢复 IDLE 显示。 */
#define REC_READY_DELAY_MS  2000
static int64_t s_rec_ready_at_us = 0;

/* 目标模式持久化（软重启方案）：切模式时写 NVS 再重启，
   开机读回目标决定进 PLAY 还是 RECORD。彻底避开运行时反复
   init/deinit A2DP/HFP 导致的堆碎片、socket 僵死、fetch 卡死。 */
#define NVS_NS_MODE   "app_mode"
#define NVS_KEY_MODE  "boot_mode"

bool app_mode_boot_read(app_mode_t *out_mode)
{
    if (out_mode == NULL) return false;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS_MODE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return false;   /* 未写入过 -> 调用方默认 PLAY */
    }
    uint8_t v = 0xFF;
    err = nvs_get_u8(h, NVS_KEY_MODE, &v);
    nvs_close(h);
    if (err != ESP_OK || v > APP_MODE_RECORD) {
        return false;
    }
    *out_mode = (app_mode_t)v;
    return true;
}

void app_mode_boot_save(app_mode_t mode)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS_MODE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open failed: %s", esp_err_to_name(err));
        return;
    }
    err = nvs_set_u8(h, NVS_KEY_MODE, (uint8_t)mode);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    ESP_LOGI(TAG, "saved boot mode=%d err=%s", mode, esp_err_to_name(err));
}

void app_mode_init(void)
{
    s_mode = APP_MODE_PLAY;
    s_rec = REC_IDLE;
    s_rec_key_down = false;
    s_rec_pending = false;
    rec_upload_init();
    ESP_LOGI(TAG, "mode init: PLAY");
}

app_mode_t app_mode_get(void) { return s_mode; }
rec_state_t app_rec_state_get(void) { return s_rec; }

void app_mode_start_record(void)
{
    if (s_mode == APP_MODE_RECORD) return;
    hfp_ag_start();
    /* 录音缓冲延迟到 hfp_ag SLC_CONNECTED 回调里分配 */
    s_mode = APP_MODE_RECORD;
    /* V3.4: 同样按 REC_READY_DELAY_MS 门控 + REC INIT 提示（与运行时切换一致）。 */
    s_rec_ready_at_us = esp_timer_get_time() + (int64_t)REC_READY_DELAY_MS * 1000LL;
    oled_display_set_status_ms("REC INIT", REC_READY_DELAY_MS);
    ESP_LOGI(TAG, "boot into RECORD mode (HFP only, no A2DP), REC key ready in %d ms",
             REC_READY_DELAY_MS);
}

void app_mode_toggle(void)
{
    if (s_rec != REC_IDLE) {
        ESP_LOGW(TAG, "busy (rec state=%d), ignore mode toggle", s_rec);
        return;
    }
    /* V3.3: 切换模式时清掉录音键的残留状态，避免上一模式的按住意图带到新模式。 */
    s_rec_pending = false;
    s_rec_key_down = false;
    /* GPIO12 切换期间在 OLED 最后一行提示等待目标模式（英文，至少显示 1.2s）。 */
    oled_display_set_status(s_mode == APP_MODE_PLAY ? "WAIT: REC MODE" : "WAIT: PLAY MODE");

    /* 运行时切换（不重启整机、不断 WiFi/BT）：
       之前软重启是为了绕开"卡死的 fetch 任务救不回来"，但代价是断链约 10 秒重连。
       现在 fetch 任务在安全点自己退出清理（不杀任务，也不递增 epoch 误判过期），
       audio_sink_stop() 等它确认退出后再清缓冲；切回播放用 audio_sink_start()
       重建任务从头拉流。A2DP profile 本就常驻（只 disconnect 不 deinit），
       HFP 按需 init/deinit，堆碎片风险已大幅降低。全程链路保持，切换更快。 */
    if (s_mode == APP_MODE_PLAY) {
        ESP_LOGI(TAG, "switch PLAY -> RECORD (V3.1: keep BT link, suspend only)");
        /* 1. V3.1：A2DP 只 SUSPEND 音频流，ACL 链路保持不断——
           这样切回播放无需重新握手，消除切换那一刻的中断。 */
        a2d_source_pause();
        /* 2. 等 fetch 任务协作退出 + 清空播放缓冲（这就是"切录音清缓存"）。 */
        audio_sink_stop();
        vTaskDelay(pdMS_TO_TICKS(300));
        /* 3. 起 HFP AG 录音链路（profile init 是异步的，录音缓冲在 SLC 连上后分配）。
           两个 profile 共用同一 ACL 链路：A2DP 已 SUSPEND 不再推流，
           不会与 HFP SCO 争抢音频上下文（历史崩溃根因是堆耗尽，非 profile 冲突）。 */
        hfp_ag_start();
        s_mode = APP_MODE_RECORD;
        /* V3.4: 录音键就绪门控(REC_READY_DELAY_MS) + OLED REC INIT 提示。 */
        s_rec_ready_at_us = esp_timer_get_time() + (int64_t)REC_READY_DELAY_MS * 1000LL;
        ESP_LOGI(TAG, "now RECORD mode (waiting HFP SLC connect), REC key ready in %d ms",
                 REC_READY_DELAY_MS);
    } else {
        ESP_LOGI(TAG, "switch RECORD -> PLAY (V3.1: keep BT link, resume only)");
        /* 1. 先释放录音缓冲，给 A2DP SBC 编码让出连续堆。
           2. 停 HFP profile（deinit 异步，留稳定延时）。 */
        rec_upload_free();
        hfp_ag_stop();
        vTaskDelay(pdMS_TO_TICKS(1500));
        /* 3. 重建 fetch 任务、清空缓冲，从头播放（这就是"切回播放清缓存重播"）。 */
        audio_sink_start();
        /* 4. V3.1：在保持的 A2DP 链路上直接 START，不再 disconnect/connect 重握手。 */
        a2d_source_resume();
        s_mode = APP_MODE_PLAY;
        ESP_LOGI(TAG, "now PLAY mode");
    }
    /* 切换动作完成后的最后一行提示：
       - 切到 RECORD：显示 REC INIT（与 REC_READY_DELAY_MS 门控同步），到期自动恢复；
       - 切回 PLAY：清掉 WAIT 提示（保留最短展示时间），恢复播放时间显示。 */
    if (s_mode == APP_MODE_RECORD) {
        oled_display_set_status_ms("REC INIT", REC_READY_DELAY_MS);
    } else {
        oled_display_set_status(NULL);
    }
}

void app_mode_track_change(int delta)
{
    if (s_mode != APP_MODE_PLAY) {
        ESP_LOGW(TAG, "not in PLAY mode, ignore track change");
        return;
    }
    /* 切歌：最后一行显示 PREV/NEXT 3 秒，期间音频静默缓冲（见 audio_fetch 门控）。 */
    oled_display_set_status_ms(delta > 0 ? "NEXT" : "PREV", 3000);
    audio_sink_change_track(delta);
    ESP_LOGI(TAG, "track change queued: %+d", delta);
}

/* V3.4: 自锁开关录音键——每次按下的沿翻转一次：
   空闲 -> 开始录音（撞门控/SCO 未就绪则 pending，就绪后自动开始）；
   录音中 -> 立即停止并上传。不再依赖"松开"动作。 */
void app_rec_toggle(void)
{
    if (s_mode != APP_MODE_RECORD) {
        ESP_LOGW(TAG, "not in RECORD mode, ignore rec toggle");
        return;
    }
    if (s_rec == RECORDING || s_rec_pending) {
        /* 录音中（或等待就绪的 pending）：停止并开始上传。 */
        s_rec_pending = false;
        s_rec_key_down = false;
        if (s_rec == RECORDING) {
            s_rec = UPLOADING;
            int rc = rec_upload_finish_and_post();
            ESP_LOGI(TAG, "upload result=%d", rc);
            s_rec = REC_IDLE;
        } else {
            ESP_LOGI(TAG, "REC pending toggled off before ready");
        }
        return;
    }
    if (s_rec == UPLOADING) return;   /* 上传中，忽略 */
    /* 空闲 -> 开始录音（走 press 的门控/pending/立即开始逻辑）。 */
    app_rec_press();
}

void app_rec_press(void)
{
    s_rec_key_down = true;

    if (s_mode != APP_MODE_RECORD) {
        ESP_LOGW(TAG, "not in RECORD mode, ignore rec press");
        return;
    }
    if (s_rec != REC_IDLE) return;   /* 已在录音/上传，忽略重复按下 */

    /* 撞上 2 秒门控或 SCO 未就绪时，不丢弃按键，暂存意图，
       由 app_rec_poll_pending() 在就绪后自动开始。 */
    if (esp_timer_get_time() < s_rec_ready_at_us || !hfp_ag_audio_connected()) {
        s_rec_pending = true;
        ESP_LOGI(TAG, "REC press pending (gate=%d sco=%d), wait ready",
                 (esp_timer_get_time() < s_rec_ready_at_us),
                 hfp_ag_audio_connected());
        return;
    }

    /* 已就绪：立即开始录音。 */
    s_rec_pending = false;
    s_rec = RECORDING;
    rec_upload_begin();
    ESP_LOGI(TAG, "REC begin (ready)");
}

/* V3.4: 按键任务每轮轮询调用。就绪后兑现 pending 的按下意图。
   自锁开关语义：按下一次即锁定意图，不再要求"仍按住"，SCO 就绪即自动开始；
   若要取消，由 app_rec_toggle() 的第二次按下清 pending。 */
void app_rec_poll_pending(void)
{
    if (!s_rec_pending) return;
    if (s_mode != APP_MODE_RECORD) {
        s_rec_pending = false;      /* 已切回播放，取消 */
        return;
    }
    if (esp_timer_get_time() < s_rec_ready_at_us) return;  /* 门控未过，继续等 */
    if (!hfp_ag_audio_connected()) return;                 /* SCO 未连，继续等 */
    if (s_rec != REC_IDLE) {
        s_rec_pending = false;
        return;
    }

    /* 门控已过 + SCO 已连 -> 自动开始录音。 */
    s_rec_pending = false;
    s_rec = RECORDING;
    rec_upload_begin();
    ESP_LOGI(TAG, "REC auto-begin after ready (pending held)");
}

void app_rec_release(void)
{
    s_rec_key_down = false;

    /* 仍处于 pending（SCO 尚未就绪、录音还没真正开始）时松开：
       取消这次待开始的意图，符合"按住说话"语义。 */
    if (s_rec_pending) {
        s_rec_pending = false;
        ESP_LOGI(TAG, "REC pending cancelled by release");
        return;
    }
    if (s_rec != RECORDING) return;
    s_rec = UPLOADING;
    /* 流式方案：上传任务在 rec_upload_begin() 时已启动（8192 栈），
       finish 只发 final 段信号 + 等 semaphore，HTTP POST 不在本任务执行，
       因此可直接在按键任务调用，无需再建大栈任务（否则堆不足创建失败）。 */
    int rc = rec_upload_finish_and_post();
    ESP_LOGI(TAG, "upload result=%d", rc);
    s_rec = REC_IDLE;
}
