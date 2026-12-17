#ifndef APP_CONFIG_H
#define APP_CONFIG_H

/* 所有可修改参数集中在此文件。 */

/* WiFi STA，用于从 http 地址抓取音频 */
#define APP_WIFI_SSID        "IYIQ.CT"
#define APP_WIFI_PASSWORD    "53328f3be2"

/* 默认音频地址；运行时可由 ESP-NOW 消息覆盖 */
#define APP_AUDIO_URL        "http://192.168.31.77:8123/audio.wav"

/* 目标耳机 BR/EDR 地址。留空时进入发现模式，需自行填入。
   注意：这不是前面 BLE 扫描看到的随机地址。 */
#define APP_HEADSET_BDA      {0xc8, 0x2b, 0x6b, 0xe1, 0xb7, 0xbb}
#define APP_HEADSET_NAME     "JBL"

/* HFP AG 与 A2DP Source 同时连同一耳机时会争抢 SCO 音频上下文，
   实测触发 btc_hf_ag.c:279 断言崩溃。默认关闭以优先保证 A2DP 播放。 */
#define APP_ENABLE_HFP       0

/* 1=开机直接进入 HFP 录音模式（不启动 A2DP），仅用于调试耳机麦链路。
   0=开机进入播放(A2DP)模式，GPIO12 短按切换播放/录音。正常使用设 0。 */
#define APP_START_IN_RECORD  0

/* 1=启动时清除所有经典蓝牙配对记录，强制重新配对（仅调试用，
   用于排除旧链路密钥失效导致的 SDP/L2CAP 0x22 超时）。
   0=保留 NVS 中的配对记录，开机自动回连已配对耳机，无需每次重新配对。 */
#define APP_CLEAR_BT_BOND   0

/* 1=只做经典蓝牙 inquiry 扫描，不启动 A2DP/HFP/HTTP，用于核对耳机真实地址。 */
#define APP_SCAN_ONLY      0

/* V3.6 Opus 48kbps 立体声链路：
   1=/audio.opus（长度前缀裸包流），48k 双声道解码后重采样到 44.1k 推 A2DP；
   0=V3.5 的 12k 单声道 WAV 链路。回退改 0 重烧即可，服务端两种格式都支持。 */
#define APP_USE_OPUS 1

/* V3.6 错峰：Opus 解码器(26KB)+12KB 栈+HTTP 与 BT 建链争抢 DRAM。
   boot timer 每 2 秒检查，A2DP 连上后才启动 Opus 拉流，让 BT 先用完整 heap 建链。
   超时兜底设很长（300s）：BT 连不上=没耳机，安静等待，绝不强启动（防 malloc 死循环）。 */
#define APP_OPUS_BOOT_POLL_MS 2000
#define APP_OPUS_BOOT_TIMEOUT_MS 300000

/* Opus 模式的默认音频 URL（APP_AUDIO_URL 可被 ESP-NOW 运行时覆盖，这里仅上电默认）。
   在 audio_fetch.c 中按 APP_USE_OPUS 选择。 */

/* 数据源对照实验：1=从 flash 内嵌 PCM 循环播放（绕过 HTTP/WiFi），
   0=正常 HTTP 拉流。用于定位断续根因在网络供给端还是 A2DP 发送端。 */
#define APP_AUDIO_FROM_FLASH 0

/* 调试开关：1=开机后自动切换一次模式（约 20s 切录音、25s 切回播放），
   用于无人值守验证 V3.1 切换链路不断；验证完必须改回 0。日常使用保持 0。 */
#define APP_AUTO_SWITCH_TEST 0

/* 调试开关：1=开机后自动跑一遍耳机设置页流程（进设置→扫描→上下→确认→回播放），
   用于无人值守验证 V3.5 设置状态机；验证完必须改回 0。日常使用保持 0。 */
#define APP_SETUP_TEST 0

/* 一次性调试：1=开机清掉自动测试写入的目标 BDA，恢复默认耳机。用完改回 0。 */
#define APP_CLEAR_TEST_BDA 0

/* 经典蓝牙 inquiry 扫描。BR/EDR 的 inquiry 与发起连接不能并发：
   持续扫描会占住射频，导致 A2DP 连接 5 秒后 LMP 响应超时(0x22)。
   目标耳机地址已知时保持 0；只有需要发现新设备时才改为 1。 */
#define APP_ENABLE_BT_SCAN 0

/* 单射频共存偏好：1=蓝牙优先(A2DP 稳但压 WiFi 吞吐)，
   2=WiFi 优先(利于 HTTP 供给)，0=默认平衡。用于对照测试吞吐瓶颈。 */
#define APP_COEX_PREFERENCE 2

/* 目标名称匹配到的 COD Rendering 位判断由示例逻辑完成。 */

/* 按键（按键接 GPIO 到 GND，内部上拉，按下为低）：
   GPIO12 MODE 切播放/录音(短按)；GPIO13 播放=上一首/录音=自锁录音开关；
   GPIO14 播放=进入耳机设置页(短按；原下一首功能取消)。
   耳机设置页内：GPIO12 上移 / GPIO13 下移 / GPIO14 确认选中耳机。
   注意 GPIO12 是 strapping 脚(MTDI)：上电/复位瞬间不要按住，否则影响启动。
   OLED 已占 I2C SDA=22/SCL=23。 */
#define APP_KEY_MODE_GPIO   12
#define APP_KEY_REC_GPIO    13
#define APP_KEY_NEXT_GPIO   14

/* 播放列表切歌控制地址（切歌按键时 GET /control?cmd=prev|next）。 */
#define APP_PLAYLIST_CONTROL_URL "http://192.168.31.77:8123/control"

/* 录音上传目标。语音经 HFP AG SCO 收取，封装为 WAV 后 POST 到此地址。 */
#define APP_UPLOAD_URL       "http://192.168.31.77:8123/upload"
#define APP_UPLOAD_STREAM_URL "http://192.168.31.77:8123/upload_stream"

#endif
