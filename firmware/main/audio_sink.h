#ifndef AUDIO_SINK_H
#define AUDIO_SINK_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* A2DP Source 的数据回调从这里取 PCM。
   buf: 目标缓冲；len: 需要的字节数；返回实际填充字节数。
   本协议要求 44.1kHz / 双声道 / 16 位。 */
int32_t audio_sink_read_pcm(uint8_t *buf, int32_t len);

/* 环形缓冲是否已达到可开始播放的预填充阈值。 */
bool audio_sink_ready(void);

/* 设置当前音频来源地址，返回 0 表示成功。 */
int audio_sink_set_url(const char *url);

/* 请求切歌：delta = -1 上一首 / +1 下一首。
   只置标志，由 fetch 任务串行处理 HTTP /control 与重新拉流，
   按键任务不发起网络请求（避免栈溢出）。可连续调用，delta 会累加。 */
void audio_sink_change_track(int delta);

/* 启用/暂停抓取任务。进入录音模式时暂停，避免无效下载占用带宽。 */
void audio_sink_set_enabled(bool enabled);

/* 停止抓取任务（任务级重启）：强杀卡死的 fetch 任务、回收 HTTP 资源、
   清空缓冲。切到录音模式时调用；切回播放用 audio_sink_start() 重建，
   从头拉流，全程不重启整机、不断 WiFi/BT 链路。 */
void audio_sink_stop(void);

/* 供状态显示读取的运行快照（非高精度，读时可能正在更新）。 */
typedef struct {
    uint32_t underrun;      /* 累计补静音字节 */
    uint32_t ring_len;      /* 当前 ring 占用字节 */
    uint32_t http_bytes;    /* 累计 HTTP 下载字节 */
    int      src_rate;      /* 解码得到的源采样率 */
    int      src_channels;  /* 源声道数 */
    bool     passthrough;   /* 是否 44.1k/2ch 直通 */
    uint32_t play_sec;      /* 当前曲目已播放秒数（按 A2DP 实际吐出的有效音频计） */
} audio_sink_status_t;
void audio_sink_get_status(audio_sink_status_t *st);

/* 启动抓取任务。 */
void audio_sink_start(void);

#endif
