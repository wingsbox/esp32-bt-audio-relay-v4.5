/* 音频抓取、WAV 解码、线性插值重采样 -> A2DP Source PCM。
   WAV 解析依据 RIFF/WAVE 规范；A2DP 输入要求 44.1kHz/双声道/16 位小端。
   流式为：HTTP 逐块读取 -> 解析头 -> 16 位采样 -> 上采样到 44100 -> 双声道 -> 环形缓冲。 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <inttypes.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"

#include "app_config.h"
#include "audio_sink.h"
#include "wifi_link.h"
#include "a2d_source.h"
#include "opus_decode.h"

#ifndef APP_PLAYLIST_CONTROL_URL
#define APP_PLAYLIST_CONTROL_URL "http://192.168.31.77:8123/control"
#endif

/* V3.6：Opus 模式改用 /audio.opus（长度前缀裸包流）。
   APP_AUDIO_URL 可被 ESP-NOW 运行时覆盖，这里只作为上电默认值。 */
#if APP_USE_OPUS
#define APP_DEFAULT_AUDIO_URL "http://192.168.31.77:8123/audio.opus"
#else
#define APP_DEFAULT_AUDIO_URL APP_AUDIO_URL
#endif

static const char *TAG = "audio_fetch";

#define OUT_RATE        44100             /* A2DP SBC 目标采样率 */
/* V3.6 Opus: ring 在 bss，直接挤占 heap 起点(_heap_start=bss_end)。
   Opus 解码器需 26KB heap + 12KB 任务栈，BT 建链另需 4096 连续块；
   把 ring 从 24576 减半到 12288（仍有 ~70ms 缓冲）腾出 12KB heap，
   让建链期与解码期的 heap 峰值都能满足。 */
#define RING_BYTES      8192              /* V3.8: 12288->8192, 腾 4KB heap 给 fetch 栈; 约 46ms 缓冲 */
#define PREFILL_BYTES   6144              /* START 前最低预填充量（约 35ms）；必须小于 RING_BYTES */
#define LOCAL_OUT_BYTES 2048              /* 重采样输出暂存，减少加锁次数 */
#define HDR_BYTES       128               /* WAV 头读取缓冲 */
#define INPUT_BYTES     2048              /* HTTP 每次读取字节数；减少调用次数，提高吞吐 */

/* 环形缓冲：单生产者(fetch 任务)、单消费者(A2DP data cb)，mutex 保护。 */
static uint8_t s_ring[RING_BYTES];
static size_t s_head = 0;
static size_t s_tail = 0;
static size_t s_len = 0;
static uint8_t s_local[LOCAL_OUT_BYTES];
static size_t s_local_len = 0;
static char s_url[512] = APP_DEFAULT_AUDIO_URL;
static SemaphoreHandle_t s_mutex = NULL;
static SemaphoreHandle_t s_space = NULL;   /* ring 有空间时由消费者唤醒生产者 */

/* 供诊断的计数器：underrun 次数反映 HTTP 供数是否跟得上 A2DP 实时消耗。 */
static volatile uint32_t s_underrun = 0;
/* 当前曲目已播放的有效音频字节（不含补静音），供 OLED 显示播放时间。
   44.1kHz/双声道/16位 => 176400 B/s；切歌/切模式时归零。 */
static volatile uint32_t s_play_bytes = 0;

/* 切歌静默缓冲期：切歌后 3 秒内 A2DP data_cb 只补静音、不消耗 ring，
   让 fetch 任务把新歌填满缓冲；恢复播放时 ring 已充足，避免切换瞬间的
   欠载停顿/滴声。纯应用层门控，不动蓝牙 streaming 状态机（最稳）。
   与 OLED 的 PREV/NEXT 显示同步（同为 3 秒）。 */
#define TRACK_GAP_US  3000000LL
static volatile int64_t s_track_gap_until = 0;
static volatile uint32_t s_read_calls = 0;
static volatile uint32_t s_http_bytes = 0;
static volatile uint32_t s_http_reads = 0;

/* 诊断：记录 fetch_task 最近执行阶段与时间戳，随 stats 输出以定位卡点。
   step 含义见 fetch_task/fetch_once 内 FSTEP() 标注。 */
static volatile uint8_t  s_fstep = 0;
static volatile int64_t  s_fstep_t = 0;
#define FSTEP(s) do { s_fstep = (s); s_fstep_t = esp_timer_get_time(); } while (0)

/* 供 OLED 状态显示读取的当前音频格式快照。 */
static volatile int s_src_rate = 0;
static volatile int s_src_channels = 0;

/* 切歌曲标志：按键任务只累加，fetch 任务消费。
   volatile 足够（单写单读），不引入额外锁，避免阻塞按键检测。 */
static volatile int s_track_delta = 0;
static volatile bool s_enabled = true;

/* 任务级重启（不重启整机）——协作式退出：不强杀任务，而是让它自己在
   安全点 cleanup 后 return。三层机制保证可靠：
   1) s_stop_req：退出标志，任务在循环顶部和每个 read 检查点都查看；
   2) s_epoch：世代计数，每次 start 递增。任务携带创建时的 epoch，一旦
      发现与全局不符就自我淘汰——即使它正卡在 HTTP read 里，超时醒来后
      也会自己消失，绝不干扰新一代任务（这就是"逻辑上让它自己消失"）；
   3) s_exited：退出确认信号量，stop() 阻塞等待任务确认退出后才继续，
      保证切 profile 前旧任务已真正消失。
   s_fetch_client 供 stop 在任务退出后回收可能遗留的 HTTP 资源。 */
static TaskHandle_t s_fetch_task_h = NULL;
#if APP_USE_OPUS
static esp_timer_handle_t s_boot_timer = NULL;  /* V3.6 错峰：等 BT 建链后再建 fetch 任务 */
static int64_t s_boot_start_us = 0;             /* 错峰等待起始时间，用于超时兜底 */
#endif
static esp_http_client_handle_t s_fetch_client = NULL;
static volatile bool s_stop_req = false;
static volatile uint32_t s_epoch = 0;
static SemaphoreHandle_t s_exited = NULL;

/* 统一中止条件：切歌、暂停或退出请求任一成立，就放弃当前下载/写入。
   供 fetch_once 的所有阻塞循环与 ring_flush 使用，保证退出请求能及时生效。 */
#define FETCH_ABORTED()  (s_stop_req || !s_enabled || (s_track_delta != 0))

/* 切索引在 fetch 任务内同步执行（playlist_control 用 perform()+超时，短请求
   不会卡死），保证"先切索引、再拉流"的顺序。已移除旧的异步 ctrl 任务/队列。 */

/* 统一关闭+回收 HTTP client，并清空全局句柄（四处 return 都走这里，避免遗漏）。 */
static void http_client_close(esp_http_client_handle_t client)
{
    if (client == NULL) return;
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    if (s_fetch_client == client) s_fetch_client = NULL;
}

/* WAV 解析结果 */
typedef struct {
    int rate;
    int channels;
    int bits;
    int data_offset;
} wav_fmt_t;

/* 重采样状态：输出驱动 + 输入滑动窗口 + 线性插值。
   s_pos_q16 表示下一个输出样本在输入时间轴上的位置(Q16)；
   s_step 每输出一个样本累加，等于 input_rate<<16 / OUT_RATE。
   该写法同时支持上采样(输入率<44100)与下采样(输入率>44100)。 */
/* 位置与计数用 64 位：Q16 位置在 32 位下仅能表示约 65535 个输入样本，
   长音频(数百万样本)会回绕导致重采样错乱。 */
#define RW_WINDOW 8
static int16_t s_win[RW_WINDOW];
static uint64_t s_in_count = 0;
static uint64_t s_pos_q16 = 0;
static uint32_t s_step = 0;

/* V3.6 Opus 双声道重采样状态：左右各自滑动窗口，共用输入计数与输出位置。
   Opus 固定输出 48kHz 双声道，目标 A2DP 为 44.1kHz，属于轻微下采样
   (step=48000<<16/44100≈1.088)，每输入帧产出 0 或 1 个输出帧。 */
#if APP_USE_OPUS
static int16_t s_win_l[RW_WINDOW];
static int16_t s_win_r[RW_WINDOW];
static void *s_opus_dec = NULL;   /* Opus 解码器句柄，全生命周期常驻 */
#endif

static void resample_reset(void)
{
    s_in_count = 0;
    s_pos_q16 = 0;
}

static uint32_t read_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t read_u16_le(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

/* 扫描 RIFF chunk，定位 fmt 与 data。校验通过后填充 fmt 并返回 true。 */
static bool parse_wav(const uint8_t *b, size_t n, wav_fmt_t *out)
{
    if (n < 12) {
        return false;
    }
    if (memcmp(b, "RIFF", 4) != 0 || memcmp(b + 8, "WAVE", 4) != 0) {
        ESP_LOGE(TAG, "not RIFF/WAVE stream");
        return false;
    }
    memset(out, 0, sizeof(*out));
    size_t pos = 12;
    bool got_fmt = false;
    while (pos + 8 <= n) {
        const uint8_t *id = b + pos;
        uint32_t sz = read_u32_le(b + pos + 4);
        size_t payload = pos + 8;
        if (memcmp(id, "fmt ", 4) == 0 && sz >= 16 && payload + 16 <= n) {
            out->channels = read_u16_le(b + payload + 2);
            out->rate = (int)read_u32_le(b + payload + 4);
            out->bits = read_u16_le(b + payload + 14);
            got_fmt = true;
        } else if (memcmp(id, "data", 4) == 0) {
            out->data_offset = (int)payload;
            if (got_fmt && out->rate > 0 && out->bits == 16 &&
                    (out->channels == 1 || out->channels == 2)) {
                return true;
            }
            ESP_LOGE(TAG, "unsupported wav: rate=%d bits=%d ch=%d",
                     out->rate, out->bits, out->channels);
            return false;
        }
        pos = payload + sz + (sz & 1u);   /* chunk 按偶字节对齐 */
    }
    return false;
}

/* 清空缓冲：切歌/模式切换时丢弃上一首残留，保证新曲目从头播放。 */
static void ring_clear(void)
{
    if (s_mutex == NULL) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_head = 0;
    s_tail = 0;
    s_len = 0;
    xSemaphoreGive(s_mutex);
    s_local_len = 0;
    s_play_bytes = 0;
    resample_reset();
}

/* 把暂存数据写入环形缓冲；缓冲满时等消费者唤醒，避免丢帧也不忙等。 */
static void ring_flush(const uint8_t *data, size_t n)
{
    while (n > 0) {
        /* 切歌、切模式或退出请求时立即放弃本次剩余数据，避免卡在满环等待 */
        if (FETCH_ABORTED()) {
            s_local_len = 0;
            break;
        }
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        size_t room = RING_BYTES - s_len;
        size_t w = n < room ? n : room;
        if (w > 0) {
            size_t first = RING_BYTES - s_tail;
            size_t c1 = w < first ? w : first;
            memcpy(s_ring + s_tail, data, c1);
            if (w > c1) {
                memcpy(s_ring, data + c1, w - c1);
            }
            s_tail = (s_tail + w) % RING_BYTES;
            s_len += w;
        }
        xSemaphoreGive(s_mutex);
        if (w == 0) {
            /* ring 满：等消费者取走数据后发信号唤醒。
               固定 tick 轮询会把下载压到 ~102KB/s，事件驱动可跟上消费速率。
               带超时是为了耳机未连时生产者也能退出，不至于永久卡死。 */
            xSemaphoreTake(s_space, pdMS_TO_TICKS(500));
        }
        data += w;
        n -= w;
    }
}

/* 把一个重采样后的单声道样本写成左右两个声道的小端 16 位 PCM。 */
static void local_emit(int16_t y)
{
    if (s_local_len + 4 > LOCAL_OUT_BYTES) {
        ring_flush(s_local, s_local_len);
        s_local_len = 0;
    }
    s_local[s_local_len++] = (uint8_t)(y & 0xff);
    s_local[s_local_len++] = (uint8_t)((y >> 8) & 0xff);
    s_local[s_local_len++] = (uint8_t)(y & 0xff);
    s_local[s_local_len++] = (uint8_t)((y >> 8) & 0xff);
}

#if APP_USE_OPUS
/* 写一个重采样后的双声道帧（左右不同），小端 16 位交错 L,R。 */
static inline void local_emit_stereo(int16_t l, int16_t r)
{
    if (s_local_len + 4 > LOCAL_OUT_BYTES) {
        ring_flush(s_local, s_local_len);
        s_local_len = 0;
    }
    s_local[s_local_len++] = (uint8_t)(l & 0xff);
    s_local[s_local_len++] = (uint8_t)((l >> 8) & 0xff);
    s_local[s_local_len++] = (uint8_t)(r & 0xff);
    s_local[s_local_len++] = (uint8_t)((r >> 8) & 0xff);
}

/* 48k 双声道 -> 44.1k 双声道：左右各自线性插值，共用输出位置。
   每输入一帧(L,R)写入两个窗口；s_pos_q16 指向的样本对都在窗口内即产出。 */
static inline int16_t interp_i16(const int16_t *win, uint32_t idx, uint32_t frac)
{
    int16_t a = win[idx & (RW_WINDOW - 1)];
    int16_t b = win[(idx + 1) & (RW_WINDOW - 1)];
    int32_t diff = (int32_t)b - a;
    int32_t y = (int32_t)a + ((diff * (int32_t)frac) >> 16);
    if (y > 32767) y = 32767;
    else if (y < -32768) y = -32768;
    return (int16_t)y;
}

static void resample_push_stereo(int16_t xl, int16_t xr)
{
    s_win_l[s_in_count & (RW_WINDOW - 1)] = xl;
    s_win_r[s_in_count & (RW_WINDOW - 1)] = xr;
    s_in_count++;

    while ((s_pos_q16 >> 16) + 1 <= s_in_count - 1) {
        uint32_t idx = (uint32_t)(s_pos_q16 >> 16);
        uint32_t frac = (uint32_t)(s_pos_q16 & 0xffff);
        int16_t yl = interp_i16(s_win_l, idx, frac);
        int16_t yr = interp_i16(s_win_r, idx, frac);
        local_emit_stereo(yl, yr);
        s_pos_q16 += s_step;
    }
}

/* 把一帧 Opus 解码出的 48k/双声道 PCM 送进双声道重采样。
   输入交错 L,R 16 位小端。 */
static void feed_opus_pcm(const uint8_t *pcm, int nbytes)
{
    for (int i = 0; i + 4 <= nbytes; i += 4) {
        int16_t l = (int16_t)(pcm[i] | (pcm[i + 1] << 8));
        int16_t r = (int16_t)(pcm[i + 2] | (pcm[i + 3] << 8));
        resample_push_stereo(l, r);
    }
}
#endif /* APP_USE_OPUS */

/* 线性插值重采样：每来一个输入样本写入窗口，只要下一个输出位置
   落已有样本范围内就插值产出，直到需要更新的输入样本为止。 */
static void resample_push(int16_t x)
{
    s_win[s_in_count & (RW_WINDOW - 1)] = x;
    s_in_count++;

    /* 输出位置 s_pos_q16 对应的整数样本索引必须 <= s_in_count-2，
       这样插值所需的 x[i] 与 x[i+1] 都已在窗口中。 */
    while ((s_pos_q16 >> 16) + 1 <= s_in_count - 1) {
        uint32_t idx = (uint32_t)(s_pos_q16 >> 16);
        uint32_t frac = (uint32_t)(s_pos_q16 & 0xffff);
        int16_t a = s_win[idx & (RW_WINDOW - 1)];
        int16_t b = s_win[(idx + 1) & (RW_WINDOW - 1)];
        int32_t diff = (int32_t)b - a;
        int32_t y = (int32_t)a + ((diff * (int32_t)frac) >> 16);
        if (y > 32767) {
            y = 32767;
        } else if (y < -32768) {
            y = -32768;
        }
        local_emit((int16_t)y);
        s_pos_q16 += s_step;
    }
}

/* 直通模式：输入已是 44.1kHz/双声道时无需重采样，原样搬进缓冲。
   用于对照实验，区分"重采样算力不足"与"HTTP 供给速率不足"。 */
static bool s_passthrough = false;

static void feed_passthrough(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i + 4 <= n; i += 4) {
        if (s_local_len + 4 > LOCAL_OUT_BYTES) {
            ring_flush(s_local, s_local_len);
            s_local_len = 0;
        }
        memcpy(s_local + s_local_len, p + i, 4);
        s_local_len += 4;
    }
}

/* 把一段 16 位 PCM 帧转换为重采样后的双声道数据。 */
static void feed_pcm(const uint8_t *p, size_t n, const wav_fmt_t *fmt)
{
    if (s_passthrough) {
        feed_passthrough(p, n);
        return;
    }
    size_t frame = (size_t)fmt->channels * 2;
    for (size_t i = 0; i + frame <= n; i += frame) {
        int16_t sample;
        if (fmt->channels == 1) {
            sample = (int16_t)read_u16_le(p + i);
        } else {
            int32_t l = (int16_t)read_u16_le(p + i);
            int32_t r = (int16_t)read_u16_le(p + i + 2);
            sample = (int16_t)((l + r) >> 1);
        }
        resample_push(sample);
    }
}

/* A2DP 数据回调从这里取 PCM。数据不足时补静音，避免断流。 */
int32_t audio_sink_read_pcm(uint8_t *buf, int32_t len)
{
    if (s_mutex == NULL || buf == NULL || len <= 0) {
        return 0;
    }
    /* 切歌静默缓冲期：补静音但不消耗 ring，让 fetch 把新歌填满缓冲。
       不计 underrun（主动静默非欠载），也不计播放时间。ring 里的旧歌残留
       会被 fetch 任务的 ring_clear() 清掉，恢复后立即是新歌数据。 */
    if (s_track_gap_until > 0 && esp_timer_get_time() < s_track_gap_until) {
        memset(buf, 0, (size_t)len);
        return len;
    }
    s_read_calls++;
    /* 每 500 次读取打印一次，测量的正是播放中的堆状态。 */
    if (s_read_calls % 500 == 0) {
        uint32_t http = s_http_bytes;
        uint32_t reads = s_http_reads;
        s_http_bytes = 0;
        s_http_reads = 0;
        ESP_LOGI(TAG, "stats: underrun=%" PRIu32 " http=%" PRIu32 "B reads=%" PRIu32 " heap_free=%" PRIu32 " heap_largest=%" PRIu32 " stk_hwm=%u fstep=%u fage=%lldms",
                 s_underrun, http, reads,
                 (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)uxTaskGetStackHighWaterMark(NULL),
                 s_fstep, (long long)((esp_timer_get_time() - s_fstep_t) / 1000));
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int32_t written = 0;
    bool space_freed = false;
    while (written < len) {
        if (s_len > 0) {
            size_t want = (size_t)(len - written);
            size_t take = want < s_len ? want : s_len;
            size_t first = RING_BYTES - s_head;
            size_t c1 = take < first ? take : first;
            memcpy(buf + written, s_ring + s_head, c1);
            if (take > c1) {
                memcpy(buf + written + c1, s_ring, take - c1);
            }
            s_head = (s_head + take) % RING_BYTES;
            s_len -= take;
            written += (int32_t)take;
            s_play_bytes += (uint32_t)take;   /* 累计真实播放字节，用于 OLED 播放时间 */
            space_freed = true;
        } else {
            buf[written++] = 0;   /* 欠载补静音 */
            s_underrun++;
        }
    }
    xSemaphoreGive(s_mutex);
    if (space_freed) {
        xSemaphoreGive(s_space);   /* 唤醒被 ring 满阻塞的下载任务 */
    }
    return written;
}

bool audio_sink_ready(void)
{
    if (s_mutex == NULL) {
        return false;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool ready = (s_len >= PREFILL_BYTES);
    xSemaphoreGive(s_mutex);
    return ready;
}

int audio_sink_set_url(const char *url)
{
    if (url == NULL || strncmp(url, "http://", 7) != 0) {
        return -1;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    strncpy(s_url, url, sizeof(s_url) - 1);
    s_url[sizeof(s_url) - 1] = '\0';
    xSemaphoreGive(s_mutex);
    return 0;
}

/* 通知服务端推进曲目索引（cmd=next/prev）。在 fetch 任务内调用，
   不在按键任务做 HTTP，避免低栈任务网络操作导致崩溃。 */
static void playlist_control(int delta)
{
    if (delta == 0) return;
    ESP_LOGI(TAG, "playlist_control ENTER delta=%+d", delta);
    /* 把多次连按合并成净位移，避免排队发 N 个 HTTP 请求拖慢服务端。
       只发一次 GET，服务端按净位移推进索引即可。 */
    char url[256];
    snprintf(url, sizeof(url), "%s?cmd=%s", APP_PLAYLIST_CONTROL_URL,
             delta > 0 ? "next" : "prev");

    /* perform() 用一个统一状态机完成 open+headers+read，配合 recv 超时；
       Connection: close 强制短连接，避免 keep-alive 半开连接上 read 永久挂起。 */
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 2500,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    esp_http_client_set_header(client, "Connection", "close");
    esp_err_t err = esp_http_client_perform(client);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "playlist control(%+d): status=%d len=%" PRId64,
                 delta, esp_http_client_get_status_code(client),
                 esp_http_client_get_content_length(client));
    } else {
        ESP_LOGE(TAG, "playlist control failed: %s", esp_err_to_name(err));
    }
    esp_http_client_cleanup(client);
    ESP_LOGI(TAG, "playlist_control EXIT delta=%+d", delta);
}

/* 单次抓取：打开流 -> 解析头 -> 逐块解码重采样 -> 关闭。
   用分步 read() 而非阻塞式 perform()：每次 read 都会在 timeout_ms 内返回，
   回到循环即可检查切歌/切模式标志，绝不会像 perform 那样卡在单次调用里
   无法自愈（半开连接时 perform 的事件回调不触发，abort 检查失效）。 */
#if APP_USE_OPUS
/* V3.6 Opus 拉流：服务端返回 [u16 LE len][opus packet] 连续包流。
   逐包解码成 48k/双声道 PCM，再重采样到 44.1k 双声道灌进 ring。
   复用与 WAV 路径相同的 HTTP 分步 read / 协作退出 / 测速框架。 */
static bool fetch_once_opus(void)
{
    static uint8_t inbuf[INPUT_BYTES];
    ESP_LOGI(TAG, "fetch_once_opus ENTER");

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    char url[512];
    strncpy(url, s_url, sizeof(url) - 1);
    url[sizeof(url) - 1] = '\0';
    xSemaphoreGive(s_mutex);

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 5000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    s_fetch_client = client;
    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "opus open failed: %s", esp_err_to_name(err));
        http_client_close(client);
        return false;
    }
    esp_http_client_fetch_headers(client);

    if (s_opus_dec == NULL) {
        ESP_LOGE(TAG, "opus decoder unavailable");
        http_client_close(client);
        return false;
    }
    opus_dec_reset(s_opus_dec);
    resample_reset();
    s_play_bytes = 0;
    s_src_rate = OPUS_DEC_RATE;
    s_src_channels = OPUS_DEC_CHANNELS;
    /* 48k -> 44.1k 下采样步长；与 WAV 路径共用 s_step。 */
    s_step = (uint32_t)(((uint64_t)OPUS_DEC_RATE << 16) / OUT_RATE);
    ESP_LOGI(TAG, "opus stream ready, step(Q16)=%" PRIu32, s_step);

    static uint8_t pktbuf[512];    /* 单包上限远小于此（实测 ~100 字节） */
    int pkt_len = -1;              /* -1=正在读2字节长度；>=0=正在读包体 */
    int pkt_have = 0;
    int hdr_have = 0;
    uint8_t hdr_bytes[2];
    uint8_t *pcm = opus_dec_get_pcm_buf();   /* 堆分配常驻，不占 DRAM bss */
    if (pcm == NULL) {
        ESP_LOGE(TAG, "no opus pcm buffer");
        http_client_close(client);
        return false;
    }
    bool completed = true;
    int idle = 0;
    int64_t dl_tick = esp_timer_get_time();
    uint32_t dl_bytes = 0, dl_reads = 0;

    while (1) {
        if (FETCH_ABORTED()) {
            completed = false;
            break;
        }
        int r = esp_http_client_read(client, (char *)inbuf, (int)sizeof(inbuf));
        if (r <= 0) {
            if (r < 0 && ++idle < 3) {
                vTaskDelay(pdMS_TO_TICKS(200));
                continue;
            }
            if (r < 0) {
                completed = false;
                ESP_LOGW(TAG, "opus read idle %d times, abort", idle);
            }
            break;
        }
        idle = 0;
        s_http_bytes += (uint32_t)r;
        s_http_reads++;
        dl_bytes += (uint32_t)r;
        dl_reads++;

        /* 逐字节喂入包解析器：先凑 2 字节长度，再凑整包，凑齐即解码。 */
        for (int i = 0; i < r; i++) {
            uint8_t b = inbuf[i];
            if (pkt_len < 0) {
                hdr_bytes[hdr_have++] = b;
                if (hdr_have == 2) {
                    pkt_len = hdr_bytes[0] | (hdr_bytes[1] << 8);
                    hdr_have = 0;
                    pkt_have = 0;
                    if (pkt_len <= 0 || pkt_len > (int)sizeof(pktbuf)) {
                        ESP_LOGW(TAG, "bad opus pkt len=%d, resync", pkt_len);
                        pkt_len = -1;   /* 丢弃异常包，重新对齐长度字段 */
                    }
                }
            } else {
                pktbuf[pkt_have++] = b;
                if (pkt_have == pkt_len) {
                    int pcm_len = opus_dec_frame(s_opus_dec, pktbuf, pkt_len, pcm);
                    if (pcm_len > 0) {
                        feed_opus_pcm(pcm, pcm_len);
                    }
                    pkt_len = -1;
                }
            }
        }

        if (esp_timer_get_time() - dl_tick >= 5000000) {
            ESP_LOGI(TAG, "opus dlrate: %" PRIu32 "B/5s reads=%" PRIu32 " avg=%" PRIu32 "B",
                     dl_bytes, dl_reads, dl_reads ? dl_bytes / dl_reads : 0);
            dl_tick = esp_timer_get_time();
            dl_bytes = 0;
            dl_reads = 0;
        }
    }
    if (s_local_len > 0) {
        ring_flush(s_local, s_local_len);
        s_local_len = 0;
    }
    http_client_close(client);
    ESP_LOGI(TAG, "fetch_once_opus END completed=%d", completed ? 1 : 0);
    return completed;
}
#endif /* APP_USE_OPUS */

static bool fetch_once(void)
{
    static uint8_t hdr[HDR_BYTES];
    static uint8_t inbuf[INPUT_BYTES];
    ESP_LOGI(TAG, "fetch_once ENTER");

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    char url[512];
    strncpy(url, s_url, sizeof(url) - 1);
    url[sizeof(url) - 1] = '\0';
    xSemaphoreGive(s_mutex);

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 5000,   /* 每次 read 的 socket 超时，保证循环能回到标志检查 */
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    s_fetch_client = client;   /* 登记全局句柄：stop 强杀任务后可据此回收 */
    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "open failed: %s", esp_err_to_name(err));
        http_client_close(client);
        return false;
    }
    ESP_LOGI(TAG, "fetch_once opened, fetching headers");
    esp_http_client_fetch_headers(client);

    /* 头读取：连续多次 read 无数据(超时)就放弃本轮，避免半开连接卡在此循环。 */
    size_t hn = 0;
    int idle = 0;
    while (hn < sizeof(hdr)) {
        if (FETCH_ABORTED()) {
            http_client_close(client);
            return false;
        }
        int r = esp_http_client_read(client, (char *)hdr + hn, (int)(sizeof(hdr) - hn));
        if (r <= 0) {
            if (++idle >= 3) break;   /* 3 次超时(约15s)放弃，回到循环重试 */
            continue;
        }
        idle = 0;
        hn += (size_t)r;
        if (hn >= 44) {
            wav_fmt_t probe;
            if (parse_wav(hdr, hn, &probe)) {
                break;
            }
        }
    }

    wav_fmt_t fmt;
    if (!parse_wav(hdr, hn, &fmt)) {
        ESP_LOGE(TAG, "cannot parse WAV header (%d bytes)", hn);
        http_client_close(client);
        return false;
    }
    bool completed = true;   /* 是否被切歌/切模式中止 */
    ESP_LOGI(TAG, "decoded wav rate=%d bits=%d ch=%d data_off=%d",
             fmt.rate, fmt.bits, fmt.channels, fmt.data_offset);

    /* 输入已是 44.1kHz 双声道时直通，省去重采样算力；其余走重采样。 */
    s_passthrough = (fmt.rate == OUT_RATE && fmt.channels == 2);
    s_src_rate = fmt.rate;
    s_src_channels = fmt.channels;
    /* 每个输出样本对应的输入位置增量（Q16），上/下采样通用。 */
    s_step = (uint32_t)(((uint64_t)fmt.rate << 16) / OUT_RATE);
    resample_reset();
    /* 每首新歌从头计时：无论自然播完切下一首还是按键切歌，都会走到这里。
       A2DP 仍在消费 ring 里上一首的少量残留，误差最多约一环(139ms)，可忽略。 */
    s_play_bytes = 0;
    ESP_LOGI(TAG, "resample step(Q16)=%" PRIu32 " from %dHz passthrough=%d",
             s_step, fmt.rate, s_passthrough);

    if (fmt.data_offset < (int)hn) {
        feed_pcm(hdr + fmt.data_offset, hn - (size_t)fmt.data_offset, &fmt);
    } else if (fmt.data_offset > (int)hn) {
        int skip = fmt.data_offset - (int)hn;
        idle = 0;
        while (skip > 0) {
            if (FETCH_ABORTED()) {
                completed = false;
                break;
            }
            int want = skip < (int)sizeof(inbuf) ? skip : (int)sizeof(inbuf);
            int r = esp_http_client_read(client, (char *)inbuf, want);
            if (r <= 0) {
                if (++idle >= 3) { completed = false; break; }
                continue;
            }
            idle = 0;
            skip -= r;
        }
    }

    /* 下载侧独立测速：每约 5 秒打印纯读取字节数与次数，
       不依赖 A2DP 回调，用于区分“网络慢”还是“ring 阻塞拖慢”。 */
    int64_t dl_tick = esp_timer_get_time();
    uint32_t dl_bytes = 0;
    uint32_t dl_reads = 0;
    while (1) {
        /* 切歌/切模式/退出请求：立即中止当前曲目下载，让 fetch 任务
           尽快处理新索引或退出，而不是把整首剩余数据读完才响应。 */
        if (FETCH_ABORTED()) {
            completed = false;
            break;
        }
        int r = esp_http_client_read(client, (char *)inbuf, (int)sizeof(inbuf));
        if (r <= 0) {
            /* 区分正常 EOF(r==0，整首下完)与半开/超时(r<0)。
               超时重试若干次仍无数据则放弃本轮，绝不无限卡在单次 read。 */
            if (r < 0 && ++idle < 3) {
                vTaskDelay(pdMS_TO_TICKS(200));
                continue;
            }
            if (r < 0) {
                completed = false;   /* 连续超时未完成整首 */
                ESP_LOGW(TAG, "read idle %d times, abort this track", idle);
            }
            break;
        }
        idle = 0;
        s_http_bytes += (uint32_t)r;
        s_http_reads++;
        dl_bytes += (uint32_t)r;
        dl_reads++;
        feed_pcm(inbuf, (size_t)r, &fmt);
        if (esp_timer_get_time() - dl_tick >= 5000000) {
            ESP_LOGI(TAG, "dlrate: %" PRIu32 "B/5s reads=%" PRIu32 " avg=%" PRIu32 "B len=%d",
                     dl_bytes, dl_reads, dl_reads ? dl_bytes / dl_reads : 0, (int)sizeof(inbuf));
            dl_tick = esp_timer_get_time();
            dl_bytes = 0;
            dl_reads = 0;
        }
    }
    if (s_local_len > 0) {
        ring_flush(s_local, s_local_len);
        s_local_len = 0;
    }
    http_client_close(client);
    ESP_LOGI(TAG, "fetch_once END completed=%d", completed ? 1 : 0);
    return completed;
}

static void fetch_task(void *arg)
{
    /* 携带创建时的世代；一旦全局 epoch 变化或收到退出请求，就自己在安全点退出。 */
    uint32_t my_epoch = (uint32_t)(uintptr_t)arg;
    while (1) {
        /* 协作式退出：退出请求或世代过期时，跳出循环走下面的清理流程自己消失。 */
        if (s_stop_req || my_epoch != s_epoch) {
            ESP_LOGI(TAG, "fetch task self-exit (stop=%d epoch=%" PRIu32 "/%" PRIu32 ")",
                     s_stop_req ? 1 : 0, my_epoch, s_epoch);
            break;
        }
        /* 无条件秒级心跳：记录 enabled/wifi/delta/ring，判断任务是否存活及卡在哪分支。 */
        {
            static int64_t beat_t = 0;
            int64_t now = esp_timer_get_time();
            if (now - beat_t >= 1000000) {
                beat_t = now;
                xSemaphoreTake(s_mutex, portMAX_DELAY);
                int rlen = (int)s_len;
                xSemaphoreGive(s_mutex);
                ESP_LOGI(TAG, "BEAT en=%d wifi=%d delta=%d ring=%d step=%u age=%lldms",
                         s_enabled ? 1 : 0, wifi_link_connected() ? 1 : 0,
                         s_track_delta, rlen, s_fstep,
                         (long long)((now - s_fstep_t) / 1000));
            }
        }
        FSTEP(1);   /* loop-top */
        /* 录音模式暂停抓取：A2DP 已停，不再下载音频浪费带宽。 */
        if (!s_enabled) {
            FSTEP(2);   /* disabled-wait */
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        /* 等 WiFi 拿到 IP 后再连接，避免 LwIP 内核未就绪时触发 Invalid mbox 断言。 */
        FSTEP(3);   /* wifi-check */
        if (!wifi_link_connected()) {
            ESP_LOGI(TAG, "waiting for WiFi before HTTP fetch");
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        /* 处理按键切歌请求（可能连续多次，累加一次生效）。
           只调整服务端索引并清缓冲，拉流交给下面的统一逻辑，
           保证“切歌”和“正常播放”走同一条推进路径，不会重复播放。 */
        int delta = s_track_delta;
        if (delta != 0) {
            s_track_delta = 0;
            ESP_LOGI(TAG, "track change request: %+d", delta);
            FSTEP(4);   /* track-change dispatch */
            /* 同步切索引：先让服务端 /control 生效再拉流，避免高优先级 fetch
               先用旧索引把当前歌又拉一遍（切歌慢/一首播两遍的竞态）。
               playlist_control 是 perform() 短请求+超时，不会卡死。 */
            playlist_control(delta);
            ring_clear();
        }

        /* 抓当前曲目。fetch_once 改为分步 read，每次 read 都会检查标志并
           在超时后返回，不会卡死。completed 表示整首正常播完（未被切歌/模式打断）。 */
#if APP_USE_OPUS
        bool completed = fetch_once_opus();
#else
        bool completed = fetch_once();
#endif
        if (completed && s_track_delta == 0) {
            playlist_control(+1);   /* 播完自然进入下一首 */
        }
        /* 缩短两首之间的静音间隔。 */
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    /* 协作式退出清理：任务走到这里说明它自己在安全点决定消失。
       关键：只有"当前世代"的任务才动全局状态。若世代已过期（stop 超时后
       新任务已启动），旧任务醒来后只删除自己，绝不碰 client/ring/句柄/信号量，
       避免干扰新一代任务——这就是"逻辑上让自己消失"。 */
    if (my_epoch == s_epoch) {
        if (s_fetch_client != NULL) {
            esp_http_client_cleanup(s_fetch_client);
            s_fetch_client = NULL;
        }
        s_head = 0;
        s_tail = 0;
        s_len = 0;
        s_local_len = 0;
        s_play_bytes = 0;
        resample_reset();
        s_fetch_task_h = NULL;
        ESP_LOGI(TAG, "fetch task exited cleanly (epoch=%" PRIu32 "), signal waiters", my_epoch);
        if (s_exited != NULL) {
            xSemaphoreGive(s_exited);
        }
    } else {
        ESP_LOGW(TAG, "stale fetch task (epoch=%" PRIu32 " != %" PRIu32 ") self-remove, no global touch",
                 my_epoch, s_epoch);
    }
    vTaskDelete(NULL);   /* 自己删自己，任务自然消亡 */
}

#if APP_USE_OPUS
/* V3.6 错峰自举：开机时 BT(A2DP/AVRCP) 建链需要一次性大块 heap（SDP 4096、
   AVRCP 4112）。若此时 fetch 的大栈(12KB)+HTTP buffer 同时占用，建链会因
   largest_block 不足而失败。延迟 APP_OPUS_BOOT_DELAY_MS 让 BT 先建链完成，
   再创建 fetch 任务；期间若已被 stop 或世代变更则不创建（自愈）。 */
static void opus_boot_cb(void *arg)
{
    (void)arg;
    if (s_stop_req || !s_enabled) {
        ESP_LOGI(TAG, "opus boot aborted (stopped)");
        if (s_boot_timer != NULL) esp_timer_stop(s_boot_timer);
        return;
    }
    bool linked = a2d_source_connected();
    int64_t waited = esp_timer_get_time() - s_boot_start_us;
    if (!linked && waited < (int64_t)APP_OPUS_BOOT_TIMEOUT_MS * 1000) {
        /* 还没连上且未超时：继续让 BT 独占 heap 建链，本轮不启动 Opus */
        ESP_LOGI(TAG, "opus boot wait: BT not linked (%.1fs), free=%u",
                 waited / 1000000.0,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        return;
    }
    if (s_boot_timer != NULL) {
        esp_timer_stop(s_boot_timer);   /* 连上或超时：停止周期检查，只自举一次 */
    }
    ESP_LOGI(TAG, "opus boot firing: linked=%d waited=%.1fs free=%u largest=%u epoch=%" PRIu32,
             linked ? 1 : 0, waited / 1000000.0,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             s_epoch);
    /* 解码器(26KB)也延后到建链完成后创建，避免占用建链期 heap */
    if (s_opus_dec == NULL) {
        s_opus_dec = opus_dec_create();
        if (s_opus_dec == NULL) {
            ESP_LOGE(TAG, "opus decoder init FAILED; playback will be silent");
            return;
        }
    }
    if (s_fetch_task_h == NULL) {
        /* V3.8: 栈 12288->16384，libopus CELT 复杂帧深层调用需 ~14-16KB，
           12288 在长跑偶发栈溢出导致 SW_CPU_RESET。ring 同步减 4KB 保持 heap 中性。 */
        BaseType_t tc = xTaskCreate(fetch_task, "audio_fetch", 16384,
                                    (void *)(uintptr_t)s_epoch, 12, &s_fetch_task_h);
        if (tc != pdPASS) {
            ESP_LOGE(TAG, "opus fetch task create FAILED (%d), heap insufficient", (int)tc);
        } else {
            ESP_LOGI(TAG, "opus fetch task booted (epoch=%" PRIu32 ")", s_epoch);
        }
    }
}
#endif

void audio_sink_change_track(int delta)
{
    if (delta == 0) return;
    /* 简单累加，不需要 CAS：按键任务单写、fetch 任务单读，int 原子足够。 */
    s_track_delta += delta;
    /* 启动 3 秒静默缓冲：与 OLED PREV/NEXT 显示同步。单写 volatile int64，
       按键任务写、A2DP 回调读；先写 until 再写 delta 均可，误差可忽略。 */
    s_track_gap_until = esp_timer_get_time() + TRACK_GAP_US;
}

void audio_sink_set_enabled(bool enabled)
{
    if (s_enabled == enabled) return;
    s_enabled = enabled;
    if (!enabled) {
        s_track_delta = 0;
        ring_clear();
    }
    ESP_LOGI(TAG, "fetch %s", enabled ? "enabled" : "paused");
}

#if APP_AUDIO_FROM_FLASH
/* 由 CMake target_add_binary_data 生成的链接符号，指向内嵌 PCM 首末地址。 */
extern const uint8_t _binary_test_44100_raw_start[] asm("_binary_test_44100_raw_start");
extern const uint8_t _binary_test_44100_raw_end[]   asm("_binary_test_44100_raw_end");

/* flash 数据源：完全绕过 HTTP/WiFi，把内嵌 44.1kHz/双声道 PCM 循环喂进 ring。
   用于对照实验——若此模式流畅，则断续根因在 HTTP/WiFi 供给端。 */
static void flash_fetch_task(void *arg)
{
    (void)arg;
    const uint8_t *base = _binary_test_44100_raw_start;
    size_t total = (size_t)(_binary_test_44100_raw_end - _binary_test_44100_raw_start);
    size_t pos = 0;
    s_passthrough = true;   /* 内嵌数据已是 44.1kHz/双声道/16 位小端 */
    ESP_LOGI(TAG, "FLASH source: %" PRIu32 " bytes (%.2fs @176400B/s), passthrough=1",
             (uint32_t)total, (float)total / 176400.0f);

    /* 每 tick 尽量把 ring 填到接近满，让缓冲维持高位以吸收 A2DP 请求的
       不均匀间隔。ring 满时不喂（room<512 跳过），绝不阻塞等待消费者，
       这样耳机未连时任务也不会卡住。s_underrun 只由取数端(补静音)统计，
       这里不触碰，避免两种相反语义混在一个计数器里。 */
    while (1) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        size_t room = RING_BYTES - s_len;
        xSemaphoreGive(s_mutex);

        if (room >= 512) {
            size_t n = room;
            if (n > total - pos) {
                n = total - pos;   /* 不越过音频尾部，保持循环块完整 */
            }
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            size_t first = RING_BYTES - s_tail;
            size_t c1 = n < first ? n : first;
            memcpy(s_ring + s_tail, base + pos, c1);
            if (n > c1) {
                memcpy(s_ring, base + pos + c1, n - c1);
            }
            s_tail = (s_tail + n) % RING_BYTES;
            s_len += n;
            xSemaphoreGive(s_mutex);

            pos += n;
            if (pos >= total) {
                pos = 0;   /* 循环播放 */
            }
        }
        vTaskDelay(1);   /* 1 tick = 10ms，必须 >0，否则不让出 CPU 触发 WDT */
    }
}
#endif

void audio_sink_get_status(audio_sink_status_t *st)
{
    if (st == NULL) {
        return;
    }
    st->underrun = s_underrun;
    st->http_bytes = s_http_bytes;
    st->src_rate = s_src_rate;
    st->src_channels = s_src_channels;
    st->passthrough = s_passthrough;
    /* 176400 B/s = 44.1kHz * 2ch * 2byte。计数只在真实取数时累加，切歌归零。 */
    st->play_sec = s_play_bytes / 176400u;

    if (s_mutex != NULL && xSemaphoreTake(s_mutex, 0) == pdTRUE) {
        st->ring_len = s_len;
        xSemaphoreGive(s_mutex);
    } else {
        st->ring_len = 0;
    }
}

/* 停止抓取任务（任务级重启的核心，协作式）：切到录音模式时调用。
   不强杀任务——只发退出请求并递增世代，让任务自己在安全点 cleanup 后
   return。这样 HTTP socket/PCB 由任务自己正常释放，不会留下半开连接，
   也不会因"强杀持锁任务"导致 mutex 永久死锁。 */
void audio_sink_stop(void)
{
    ESP_LOGI(TAG, "fetch stop: request cooperative exit");

#if APP_USE_OPUS
    /* V3.6：取消尚未触发的错峰 boot timer，避免 stop 后仍创建 fetch 任务 */
    if (s_boot_timer != NULL) {
        esp_timer_stop(s_boot_timer);
    }
#endif
    /* 1. 发退出请求 + 递增世代。双重保险：即使任务卡在 HTTP read，
       超时醒来后发现 epoch 变了，也会主动自我淘汰。 */
    s_stop_req = true;
    s_enabled = false;
    s_track_delta = 0;
    /* 关键：正常停止不递增 epoch！任务携带创建时的 epoch，若这里递增，
       它醒来会发现 my_epoch != s_epoch，走 stale 分支不给退出信号量，
       stop() 就会白等 8 秒（切换慢 8s 的根因）。
       epoch 只在 start() 创建新任务时递增，或这里超时兜底时才递增。 */

    /* 2. 等待任务确认已自己退出。正常路径任务走 my_epoch==s_epoch 分支，
       cleanup 后 give s_exited，这里能立即拿到（毫秒级）。 */
    bool acked = false;
    if (s_exited != NULL && s_fetch_task_h != NULL) {
        acked = (xSemaphoreTake(s_exited, pdMS_TO_TICKS(8000)) == pdTRUE);
    }
    if (acked) {
        ESP_LOGI(TAG, "fetch exit acknowledged");
    } else {
        /* 超时：任务真卡在 HTTP read 等安全点，递增 epoch 让它醒来后
           走 stale 分支自我淘汰（不碰全局状态），新任务用新 epoch 重建。 */
        ESP_LOGW(TAG, "fetch exit ack timeout; isolate stale task via epoch++");
        s_epoch++;
    }

    /* 3. 兜底回收：若任务退出前未清干净 client（如它在 fetch_once 外被中止），
       这里补一次。世代过期的旧任务醒来只会 vTaskDelete 自己，不会碰这里。 */
    if (s_fetch_client != NULL) {
        esp_http_client_cleanup(s_fetch_client);
        s_fetch_client = NULL;
    }
    /* 4. 清缓冲，保证切回播放从头开始。mutex/space 保留不删：
       世代过期的旧任务仍可能短暂存在，删掉同步对象会让它醒来时崩溃。 */
    s_head = 0;
    s_tail = 0;
    s_len = 0;
    s_local_len = 0;
    s_play_bytes = 0;
    resample_reset();
    s_http_bytes = 0;
    s_http_reads = 0;
    ESP_LOGI(TAG, "fetch stopped, buffers cleared");
}

void audio_sink_start(void)
{
    /* 幂等：若已有任务在跑，先请它协作退出，再从干净状态重建。 */
    if (s_fetch_task_h != NULL) {
        audio_sink_stop();
    }
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutex();
    }
    if (s_space == NULL) {
        s_space = xSemaphoreCreateBinary();   /* ring 满时生产者等这里，消费者取数后 give */
    }
    if (s_exited == NULL) {
        s_exited = xSemaphoreCreateBinary();
    } else {
        /* 清空上一轮残留的退出信号，避免本次 stop() 误判为"任务已退出"。
           binary sem 会记住 give 状态，不清理会导致下次 take 立即返回。 */
        xSemaphoreTake(s_exited, 0);
    }
    s_enabled = true;
    s_stop_req = false;
    /* 创建新任务前递增 epoch：若上一轮 stop() 超时留下了卡死任务（stale），
       它携带旧 epoch，醒来发现不等会自我淘汰、不碰全局状态；
       新任务用新 epoch 正常运行。正常 stop 不递增（见 audio_sink_stop）。 */
    s_epoch++;
#if APP_AUDIO_FROM_FLASH
    /* 优先级低于 BT/A2DP 任务，避免抢占导致蓝牙供数抖动。 */
    xTaskCreate(flash_fetch_task, "flash_fetch", 3584, (void *)(uintptr_t)s_epoch, 5, &s_fetch_task_h);
#else
#if APP_USE_OPUS
    /* V3.6 错峰：不立即创建 fetch 任务（大栈+HTTP 会挤占 BT 建链所需 heap），
       改为一次性 timer 延迟触发；BT 先用完整 heap 完成 A2DP/AVRCP 建链。
       stop 时 s_stop_req=true，回调会自行放弃创建，不会留下野任务。 */
    s_fetch_task_h = NULL;   /* 明确：等待建链期内无 fetch 任务 */
    if (s_boot_timer == NULL) {
        const esp_timer_create_args_t ta = {
            .callback = opus_boot_cb,
            .name = "opus_boot",
        };
        ESP_ERROR_CHECK(esp_timer_create(&ta, &s_boot_timer));
    }
    s_boot_start_us = esp_timer_get_time();
    esp_timer_stop(s_boot_timer);   /* 幂等：重入时重新计时 */
    ESP_ERROR_CHECK(esp_timer_start_periodic(s_boot_timer, APP_OPUS_BOOT_POLL_MS * 1000));
    ESP_LOGI(TAG, "opus boot: polling BT link every %d ms (timeout %d ms)",
             APP_OPUS_BOOT_POLL_MS, APP_OPUS_BOOT_TIMEOUT_MS);
#else
    xTaskCreate(fetch_task, "audio_fetch", 4608, (void *)(uintptr_t)s_epoch, 12, &s_fetch_task_h);
#endif
#endif
    ESP_LOGI(TAG, "fetch task created (epoch=%" PRIu32 ")", s_epoch);
}
