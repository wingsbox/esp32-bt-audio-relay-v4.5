#ifndef HEADSET_SETUP_H
#define HEADSET_SETUP_H

#include <stdbool.h>

/* 耳机设置页状态机（V3.5）：
   - 播放模式下按 GPIO14 进入：暂停 A2DP 让出射频，开始 BR/EDR inquiry；
   - OLED 从第 3 行起显示发现设备列表，GPIO12 上移 / GPIO13 下移游标；
   - 再按 GPIO14 确认：保存选中 BDA 到 NVS、连接该耳机、回播放页。 */
typedef enum {
    HS_IDLE = 0,      /* 无设置页 */
    HS_SCANNING,      /* 设置页，扫描中 */
    HS_SELECT,        /* 设置页，可上下选择 */
} hs_state_t;

/* 进入设置页（仅 PLAY 模式有效）。返回是否成功进入。 */
bool headset_setup_enter(void);

/* 设置页内移动游标：delta=-1 上移 / +1 下移。仅 HS_SCANNING/HS_SELECT 有效。 */
void headset_setup_move(int delta);

/* 设置页内确认当前游标设备：保存 BDA、连接、退出回播放页。 */
void headset_setup_confirm(void);

/* 当前是否在设置页（keys/OLED 据此分流按键与画面）。 */
bool headset_setup_active(void);

hs_state_t headset_setup_state(void);
int  headset_setup_cursor(void);

#endif
