#ifndef HFP_AG_H
#define HFP_AG_H

#include <stdbool.h>

/* 初始化 HFP AG（相当于手机），建立 SLC 与 SCO，从耳机麦克风收语音。 */
void hfp_ag_start(void);

/* 停止并 deinit HFP AG，释放资源供 A2DP 使用。 */
void hfp_ag_stop(void);

/* SCO 音频链路是否已建立。 */
bool hfp_ag_audio_connected(void);

#endif
