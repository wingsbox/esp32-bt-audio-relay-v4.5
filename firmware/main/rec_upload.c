/* 耳机麦录音：边录边流式上传（支持任意时长，不受堆缓冲上限限制）。

   HCI 数据路径下蓝牙栈已把 mSBC 解码成 16kHz/16bit 单声道 PCM 交给 feed，
   这里做 2:1 降采样到 8kHz（16KB/s，让 BT+WiFi 共存下 HTTP 上传跟得上采集），
   攒够一段就 POST 到 /upload_stream；服务端把同一次录音的多段 PCM 追加，
   收到 final 段后补 WAV 头落盘。

   缓冲管理：N_BUFS 块分段缓冲，free_q 存空闲块、data_q 存待发送块。
   feed 在 SCO(BT) 任务上下文运行，绝不阻塞：无空闲块时丢弃该段并计数。
   接口与原 app_mode/keys 兼容。 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"

#include "app_config.h"
#include "rec_upload.h"

static const char *TAG = "rec_upload";

#define SEG_BYTES    (4 * 1024)    /* 每段 PCM 字节数 @8kHz/16bit = 0.25 秒 */
#define N_BUFS       2             /* 2×4KB=8KB：HFP 下 BT 栈+HTTP 也要堆，
                                      缓冲太大会挤爆堆导致 HCI 收包断言重启 */
#define OUT_RATE     8000          /* 降采样后采样率 */
#define IN_RATE      16000         /* 栈输出采样率 */

typedef struct {
    uint8_t *data;
    uint32_t len;
    bool     final;
} seg_t;

/* 动态缓冲：只在 SLC 连上后分配（见 hfp_ag.c 在 SLC_CONNECTED 时调
   rec_upload_alloc）。连接阶段不占堆，保证 BT 栈 SDP 能拿到连续 4KB。 */
static uint8_t  *s_buffs[N_BUFS] = {0};
static QueueHandle_t s_data_q = NULL;   /* 待发送 seg_t* */
static QueueHandle_t s_free_q = NULL;   /* 空闲 uint8_t* */
static SemaphoreHandle_t s_done = NULL; /* 上传完成信号 */
static TaskHandle_t s_upload_task = NULL;

static volatile bool s_recording = false;
static uint8_t  *s_cur = NULL;          /* 当前写入缓冲 */
static uint32_t  s_cur_len = 0;
static uint32_t  s_total_pcm = 0;       /* 已采集 PCM 字节数（降采样后） */
static uint32_t  s_seg_seq = 0;
static uint32_t  s_dropped = 0;         /* 无空闲缓冲丢弃的段数 */
static char      s_rec_id[32];
static int       s_ds_phase = 0;        /* 降采样相位 */
/* 16k->8k 抗混叠 FIR：[1,4,6,4,1]/16，直流增益 1、Nyquist(8k)处为 0，
   避免直接抽偶数样本造成高频混叠（发闷/杂音）。仅移位加法，无浮点。 */
static int16_t   s_fir[4] = {0, 0, 0, 0};
#define REC_GAIN  4                     /* mSBC 输出幅度偏小，放大 4 倍 */
/* 电流噪音抑制：包络噪声门。
   安静段的低频编码噪音被增益放大后很烦人；跟踪信号包络，低于阈值时
   自动衰减、说话时全增益。软门(env/阈值)避免突变产生咔哒声。 */
#define GATE_OPEN    600                /* 噪声门全开阈值(原始域包络) */
static int32_t s_env = 0;               /* 平滑包络 |x| */

/* 尝试获取一块空闲缓冲作为当前写入缓冲（feed 中调用，不阻塞） */
static void try_get_free_buf(void)
{
    if (s_cur != NULL) return;
    uint8_t *b = NULL;
    if (xQueueReceive(s_free_q, &b, 0) == pdTRUE) {
        s_cur = b;
        s_cur_len = 0;
    }
}

/* 把当前缓冲作为一段送入发送队列 */
static void flush_segment(bool final)
{
    if (s_cur == NULL) {
        if (final) {
            seg_t *sg = (seg_t *)malloc(sizeof(seg_t));
            if (sg) { sg->data = NULL; sg->len = 0; sg->final = true;
                      xQueueSend(s_data_q, &sg, 0); }
        }
        return;
    }
    seg_t *sg = (seg_t *)malloc(sizeof(seg_t));
    if (sg == NULL) { ESP_LOGE(TAG, "seg desc malloc failed"); return; }
    sg->data = s_cur; sg->len = s_cur_len; sg->final = final;
    if (xQueueSend(s_data_q, &sg, 0) != pdTRUE) {
        free(sg);
        s_dropped++;
        /* 发送队列满：丢弃这段，缓冲仍归自己继续写 */
        s_cur_len = 0;
        return;
    }
    s_cur = NULL; s_cur_len = 0;
}

static esp_err_t post_segment(const uint8_t *data, uint32_t len, bool final)
{
    esp_http_client_config_t cfg = {
        .url = APP_UPLOAD_STREAM_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 30000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    char seq_buf[8], rate_buf[16];
    snprintf(seq_buf, sizeof(seq_buf), "%lu", (unsigned long)s_seg_seq++);
    snprintf(rate_buf, sizeof(rate_buf), "%d", OUT_RATE);
    esp_http_client_set_header(client, "X-Rec-Id", s_rec_id);
    esp_http_client_set_header(client, "X-Rec-Seq", seq_buf);
    esp_http_client_set_header(client, "X-Rec-Final", final ? "1" : "0");
    esp_http_client_set_header(client, "X-Sample-Rate", rate_buf);
    esp_http_client_set_header(client, "X-Name", "headset_mic");
    esp_http_client_set_header(client, "Content-Type", "application/octet-stream");

    esp_err_t err = esp_http_client_open(client, (int)len);
    int ret = -1;
    if (err == ESP_OK) {
        int written = 0;
        if (len > 0) {
            /* BT+WiFi 共存下大块 TCP write 会失败(written=0)，必须分小块；
               块间不延时，尽量压缩单段发送时间以减少采集侧丢帧。 */
            const int CHUNK = 1024;   /* BT+WiFi 共存下大块 write 会失败，用小段 */
            int off = 0;
            while (off < (int)len) {
                int n = len - off; if (n > CHUNK) n = CHUNK;
                int w = esp_http_client_write(client, (const char *)data + off, n);
                if (w <= 0) break;
                written += w; off += w;
                vTaskDelay(pdMS_TO_TICKS(1));
            }
        }
        esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        if (written == (int)len && status == 200) ret = 0;
        ESP_LOGI(TAG, "seg %s len=%u final=%d written=%d status=%d",
                 seq_buf, (unsigned)len, final, written, status);
    } else {
        ESP_LOGE(TAG, "seg %s open failed: %s", seq_buf, esp_err_to_name(err));
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return ret;
}

/* 常驻上传任务：开机创建一次，循环处理每一次录音周期的段。
   不能在 rec_upload_begin() 里临时创建——从 PLAY 切到 RECORD 后
   堆已碎片化，8192 字节连续栈分配会静默失败，导致队列无人消费、
   final 信号永远不来、上传 30s 超时。 */
static void upload_task(void *arg)
{
    (void)arg;
    while (1) {
        seg_t *sg = NULL;
        if (xQueueReceive(s_data_q, &sg, portMAX_DELAY) != pdTRUE) continue;
        bool is_final = sg->final;      /* 先保存，free 后不能再用 sg */
        post_segment(sg->data, sg->len, is_final);
        uint8_t *buf = sg->data;
        free(sg);
        if (buf != NULL) xQueueSend(s_free_q, &buf, 0);  /* 归还缓冲 */
        if (is_final) xSemaphoreGive(s_done);
    }
}

/* ---- 公共接口 ---- */
void rec_upload_init(void)
{
    /* 只建轻量队列/信号量。32KB 数据缓冲改为进入录音模式时才分配：
       播放模式下 BT Classic(A2DP) + WiFi + HTTP 已把内部堆逼近极限，
       常驻这 32KB 会导致 HFP 切换时蓝牙栈 malloc 失败而断言重启。 */
    s_data_q = xQueueCreate(8, sizeof(seg_t *));
    s_free_q = xQueueCreate(N_BUFS, sizeof(uint8_t *));
    s_done = xSemaphoreCreateBinary();
    /* 开机常驻创建上传任务：此时堆最完整，8192 栈能分配成功。
       若放到切到 RECORD 后创建，堆碎片会导致任务创建失败且无人察觉。 */
    BaseType_t rc = xTaskCreate(upload_task, "rec_stream", 6144, NULL, 5,
                                &s_upload_task);
    ESP_LOGI(TAG, "stream rec ctrl ready (upload task %s), buffers lazy on REC",
             rc == pdPASS ? "created" : "CREATE FAILED");
}

void rec_upload_alloc(void)
{
    if (s_buffs[0] != NULL) return;   /* 已分配 */
    int ok = 0;
    for (int i = 0; i < N_BUFS; i++) {
        s_buffs[i] = (uint8_t *)heap_caps_malloc(SEG_BYTES, MALLOC_CAP_8BIT);
        if (s_buffs[i]) {
            ok++;
            xQueueSend(s_free_q, &s_buffs[i], 0);
        } else {
            ESP_LOGE(TAG, "buf %d malloc failed (free=%d largest=%d)", i,
                     (int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (int)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        }
    }
    ESP_LOGI(TAG, "stream rec buffers: %d/%d x %d bytes, out=%dHz, heap_free=%d",
             ok, N_BUFS, SEG_BYTES, OUT_RATE,
             (int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}

void rec_upload_free(void)
{
    if (s_recording) return;          /* 录音中不能释放 */
    for (int i = 0; i < N_BUFS; i++) {
        if (s_buffs[i]) {
            free(s_buffs[i]);
            s_buffs[i] = NULL;
        }
    }
    xQueueReset(s_free_q);
    ESP_LOGI(TAG, "stream rec buffers released, heap_free=%d",
             (int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}

void rec_upload_begin(void)
{
    rec_upload_alloc();   /* 兜底：确保缓冲已分配 */
    s_total_pcm = 0; s_seg_seq = 0; s_dropped = 0; s_ds_phase = 0;
    s_fir[0] = s_fir[1] = s_fir[2] = s_fir[3] = 0;
    s_env = 0;
    s_cur_len = 0;
    snprintf(s_rec_id, sizeof(s_rec_id), "rec%lu",
             (unsigned long)xTaskGetTickCount());
    s_cur = NULL;
    s_cur_len = 0;
    /* 清空残留数据队列 */
    seg_t *old;
    while (xQueueReceive(s_data_q, &old, 0) == pdTRUE) free(old);
    /* 重置空闲缓冲队列：全部缓冲归位 */
    xQueueReset(s_free_q);
    for (int i = 0; i < N_BUFS; i++) {
        if (s_buffs[i]) xQueueSend(s_free_q, &s_buffs[i], 0);
    }
    xSemaphoreTake(s_done, 0);
    s_recording = true;
    try_get_free_buf();
    ESP_LOGI(TAG, "record begin (stream), id=%s", s_rec_id);
}

void rec_upload_feed(const uint8_t *buf, uint32_t len)
{
    if (!s_recording || buf == NULL) return;
    if (s_cur == NULL) try_get_free_buf();
    const int16_t *in = (const int16_t *)buf;
    uint32_t n = len / 2;
    for (uint32_t i = 0; i < n; i++) {
        int32_t x = in[i];
        /* 包络跟踪：|x| 平滑(约 20ms @16k)，用于噪声门 */
        int32_t ax = x < 0 ? -x : x;
        s_env = (s_env * 31 + ax) >> 5;         /* alpha=31/32 */
        /* 抗混叠低通：y = (x[n] + 4*x[n-1] + 6*x[n-2] + 4*x[n-3] + x[n-4]) / 16 */
        int32_t y = (x + 4 * (int32_t)s_fir[0] + 6 * (int32_t)s_fir[1] +
                     4 * (int32_t)s_fir[2] + (int32_t)s_fir[3]) >> 4;
        s_fir[3] = s_fir[2]; s_fir[2] = s_fir[1];
        s_fir[1] = s_fir[0]; s_fir[0] = (int16_t)x;
        if (s_ds_phase == 0) {
            if (s_cur && s_cur_len + 2 <= SEG_BYTES) {
                /* 噪声门：包络低于阈值时按 env/thresh 线性衰减，
                   安静段的低频编码噪音被压下去；说话时 env 高，门全开。 */
                int32_t gate = 256;             /* Q8, 1.0 */
                if (s_env < GATE_OPEN) {
                    gate = (s_env << 8) / GATE_OPEN;  /* 软门，线性衰减 */
                    if (gate > 256) gate = 256;
                }
                /* 增益 + 噪声门 + 硬限幅 */
                int32_t amp = (y * REC_GAIN * gate) >> 8;
                if (amp > 32767) amp = 32767;
                if (amp < -32768) amp = -32768;
                int16_t sample = (int16_t)amp;
                s_cur[s_cur_len++] = (uint8_t)(sample & 0xff);
                s_cur[s_cur_len++] = (uint8_t)((sample >> 8) & 0xff);
                s_total_pcm += 2;
            } else {
                s_dropped++;
            }
        }
        s_ds_phase ^= 1;
        if (s_cur_len >= SEG_BYTES) {
            flush_segment(false);
            try_get_free_buf();
        }
    }
}

uint32_t rec_upload_bytes(void) { return s_total_pcm; }

int rec_upload_finish_and_post(void)
{
    if (!s_recording) return -1;
    s_recording = false;
    flush_segment(true);
    ESP_LOGI(TAG, "record stop: %u pcm bytes @%dHz (~%d ms), dropped=%u, waiting upload",
             (unsigned)s_total_pcm, OUT_RATE,
             (int)(s_total_pcm * 1000 / (OUT_RATE * 2)), (unsigned)s_dropped);
    if (xSemaphoreTake(s_done, pdMS_TO_TICKS(30000)) == pdTRUE) {
        ESP_LOGI(TAG, "stream upload complete");
        return 0;
    }
    ESP_LOGE(TAG, "stream upload timeout");
    return -1;
}
