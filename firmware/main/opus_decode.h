/* Opus 解码器薄封装：输入单帧 Opus 包（服务端已剥离 Ogg 并加 u16 长度前缀），
   输出 48kHz/双声道/16位小端 PCM。基于乐鑫 esp_audio_codec 的直接解码 API。 */
#ifndef OPUS_DECODE_H
#define OPUS_DECODE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define OPUS_DEC_RATE      48000
#define OPUS_DEC_CHANNELS  2
/* 20ms 帧 @48k/双声道/16bit：960*2*2 = 3840 字节。
   留 4096 余量。注意此缓冲为静态分配，过大会撑爆 ESP32 的 DRAM bss。 */
#define OPUS_PCM_FRAME_MAX 4096

/* 创建解码器实例，成功返回句柄指针（void*），失败返回 NULL。
   同时一次性从堆分配解码输出缓冲（避免静态大数组撑爆 DRAM bss）。 */
void *opus_dec_create(void);

/* 取得堆分配的输出缓冲（OPUS_PCM_FRAME_MAX 字节），仅在 create 成功后有效。 */
uint8_t *opus_dec_get_pcm_buf(void);

/* 解一帧：in/in_len 为单个 Opus 包；out 至少 OPUS_PCM_FRAME_MAX 字节。
   返回实际输出 PCM 字节数，<=0 表示失败。 */
int opus_dec_frame(void *h, const uint8_t *in, int in_len, uint8_t *out);

/* 复位解码状态（切歌时调用，避免跨曲预测残留）。 */
void opus_dec_reset(void *h);

/* 销毁解码器。 */
void opus_dec_destroy(void *h);

#endif
