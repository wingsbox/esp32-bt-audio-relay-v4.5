#ifndef OLED_DISPLAY_H
#define OLED_DISPLAY_H

/* 初始化 I2C0 上的 SSD1306 128x64 OLED，并启动 2Hz 状态刷新任务。
   引脚：SDA=GPIO22, SCL=GPIO23, 地址 0x3C。
   若屏幕未接或初始化失败，只打日志，不影响音频主链路。 */
void oled_display_start(void);

/* 在 OLED 最后一行临时显示英文提示（如模式切换等待）。
   msg=NULL 或空串表示恢复正常状态行；至少保留约 1.2s 便于看到。 */
void oled_display_set_status(const char *msg);

/* 在 OLED 最后一行显示提示并保持指定毫秒数后自动恢复（如切歌显示 PREV/NEXT 3 秒）。
   到时由 OLED 任务自行清除，无需再调用 set_status(NULL)。 */
void oled_display_set_status_ms(const char *msg, int ms);

#endif
