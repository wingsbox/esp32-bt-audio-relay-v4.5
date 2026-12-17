#ifndef APP_MODE_H
#define APP_MODE_H

#include <stdbool.h>
#include <stdint.h>

/* 系统工作模式：播放(A2DP) 与 录音(HFP AG) 互斥。 */
typedef enum {
    APP_MODE_PLAY = 0,
    APP_MODE_RECORD = 1,
} app_mode_t;

/* 录音子状态。 */
typedef enum {
    REC_IDLE = 0,       /* 录音模式空闲，等待 GPIO13 按下 */
    RECORDING,          /* 正在录音 */
    UPLOADING,          /* 录音结束，正在上传 */
} rec_state_t;

/* 初始化模式状态（默认进入 PLAY）。 */
void app_mode_init(void);

/* 开机目标模式：从 NVS 读取（软重启方案）；未写入过默认 PLAY。
   返回 true 表示读到了有效值。 */
bool app_mode_boot_read(app_mode_t *out_mode);

/* 保存下次开机的目标模式到 NVS。 */
void app_mode_boot_save(app_mode_t mode);

app_mode_t app_mode_get(void);
rec_state_t app_rec_state_get(void);

/* 切换播放/录音模式（由 GPIO12 触发）。内部完成 profile 互斥切换。 */
void app_mode_toggle(void);

/* 开机直接进入 RECORD 模式（HFP only，不启动 A2DP）。 */
void app_mode_start_record(void);

/* 播放模式下切歌：delta=-1 上一首 / +1 下一首。仅在 PLAY 模式有效。 */
void app_mode_track_change(int delta);

/* GPIO13 录音键：自锁开关语义，按一下翻转（开始录音 / 停止并上传）。
   仅在 RECORD 模式有效。撞门控/SCO 未就绪时记住意图，就绪后自动开始。 */
void app_rec_toggle(void);

/* 底层录音控制（供自动测试调用）。 */
void app_rec_press(void);
void app_rec_release(void);

/* V3.3: 由按键任务周期性轮询。若用户已按下录音键但当时处于初始化门控期
   或 SCO 尚未连上，则在就绪后自动开始录音，避免按下那一下被丢弃。 */
void app_rec_poll_pending(void);

#endif
