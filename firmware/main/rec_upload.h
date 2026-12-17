#ifndef REC_UPLOAD_H
#define REC_UPLOAD_H

#include <stdint.h>
#include <stdbool.h>

/* 初始化录音控制结构（轻量，不占大块堆）。 */
void rec_upload_init(void);

/* 进入录音模式时分配 32KB 数据缓冲；离开时释放，
   避免播放模式常驻占用导致蓝牙栈堆耗尽。 */
void rec_upload_alloc(void);
void rec_upload_free(void);

/* 开始一段录音：清空缓冲，进入录制态。 */
void rec_upload_begin(void);

/* HFP SCO 收到一帧语音数据时调用（可能在 BT 任务上下文，须轻量）。 */
void rec_upload_feed(const uint8_t *buf, uint32_t len);

/* 结束录音并上传，返回 0 表示成功。会阻塞一段时间做 HTTP POST。 */
int rec_upload_finish_and_post(void);

/* 当前已收字节数（用于显示与诊断）。 */
uint32_t rec_upload_bytes(void);

#endif
