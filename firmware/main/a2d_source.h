#ifndef A2D_SOURCE_H
#define A2D_SOURCE_H

#include <stdbool.h>
#include "esp_bt_defs.h"

/* 初始化 A2DP Source（profile 常驻），用 NVS 记忆的 BDA 或默认值连接耳机。 */
void a2d_source_start(void);

/* 断开连接（profile 保持常驻，不 deinit），供 HFP 录音让出资源。 */
void a2d_source_stop(void);

/* V3.1：切模式时只挂起/恢复 A2DP 音频流，保持 ACL 链路不断。 */
void a2d_source_pause(void);
void a2d_source_resume(void);

/* V3.5 耳机设置：扫描前暂停连接定时器并断开当前链路，让出射频做 inquiry。 */
void a2d_source_suspend_for_scan(void);

/* V3.5 耳机设置：设置目标耳机地址并存入 NVS，下次开机自动连接。
   返回 true 表示 BDA 有效（非全 0）。 */
bool a2d_source_set_bda(const esp_bd_addr_t bda);

/* 供状态显示读取：是否已连上耳机、是否正在推流。 */
bool a2d_source_connected(void);
bool a2d_source_streaming(void);

/* 供 OLED 设置页显示当前目标耳机地址（前 3 字节十六进制）。 */
void a2d_source_get_bda(esp_bd_addr_t out_bda);

#endif
