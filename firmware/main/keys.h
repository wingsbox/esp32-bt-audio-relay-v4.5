#ifndef KEYS_H
#define KEYS_H

/* 按键定义（内部上拉，按下为低电平）：
   GPIO12：切换 播放/录音 模式（短按）
   GPIO13：播放模式 = 上一首（短按）；录音模式 = 自锁录音开关
   GPIO14：播放模式 = 进入耳机设置页（短按，原下一首取消）；录音模式忽略
   耳机设置页内：GPIO12 上移 / GPIO13 下移 / GPIO14 确认选中耳机。
   三个键均有 80ms 稳定消抖，短按只在按下沿触发一次。 */
void keys_start(void);

#endif
