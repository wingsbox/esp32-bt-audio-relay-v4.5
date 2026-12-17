/* Opus 解码器实现：直接调用 esp_audio_codec 的 esp_opus_dec_* API，
   不注册到通用框架，减少内存与调用开销。 */
#include <string.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_audio_types.h"
#include "esp_opus_dec.h"
#include "opus_decode.h"

static const char *TAG = "opus_dec";
static uint8_t *s_pcm_buf = NULL;   /* 解码输出缓冲，堆分配一次常驻 */

uint8_t *opus_dec_get_pcm_buf(void)
{
    return s_pcm_buf;
}

void *opus_dec_create(void)
{
    esp_opus_dec_cfg_t cfg = {
        .sample_rate    = ESP_AUDIO_SAMPLE_RATE_48K,
        .channel        = ESP_AUDIO_DUAL,
        .frame_duration = ESP_OPUS_DEC_FRAME_DURATION_20_MS,
        .self_delimited = false,
        .enable_plc     = true,
    };
    if (s_pcm_buf == NULL) {
        s_pcm_buf = (uint8_t *)heap_caps_malloc(OPUS_PCM_FRAME_MAX, MALLOC_CAP_8BIT);
        if (s_pcm_buf == NULL) {
            ESP_LOGE(TAG, "pcm buffer malloc failed");
            return NULL;
        }
    }
    unsigned free_before = (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    void *handle = NULL;
    esp_audio_err_t err = esp_opus_dec_open(&cfg, sizeof(cfg), &handle);
    if (err != ESP_AUDIO_ERR_OK || handle == NULL) {
        ESP_LOGE(TAG, "opus_dec_open failed: %d", err);
        return NULL;
    }
    unsigned free_after = (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    ESP_LOGI(TAG, "opus decoder ready (48k/stereo/20ms): dec_heap=%u free=%u largest=%u",
             free_before - free_after, free_after,
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return handle;
}

int opus_dec_frame(void *h, const uint8_t *in, int in_len, uint8_t *out)
{
    if (h == NULL || in == NULL || out == NULL || in_len <= 0) {
        return 0;
    }
    esp_audio_dec_in_raw_t raw = {
        .buffer = (uint8_t *)in,
        .len = (uint32_t)in_len,
        .consumed = 0,
        .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
    };
    esp_audio_dec_out_frame_t frame = {
        .buffer = out,
        .len = OPUS_PCM_FRAME_MAX,
        .needed_size = 0,
        .decoded_size = 0,
    };
    esp_audio_dec_info_t info;
    memset(&info, 0, sizeof(info));
    esp_audio_err_t err = esp_opus_dec_decode(h, &raw, &frame, &info);
    if (err != ESP_AUDIO_ERR_OK) {
        ESP_LOGW(TAG, "decode err=%d in_len=%d consumed=%u decoded=%u",
                 err, in_len, (unsigned)raw.consumed, (unsigned)frame.decoded_size);
        return 0;
    }
    return (int)frame.decoded_size;
}

void opus_dec_reset(void *h)
{
    if (h != NULL) {
        esp_opus_dec_reset(h);
    }
}

void opus_dec_destroy(void *h)
{
    if (h != NULL) {
        esp_opus_dec_close(h);
    }
}
