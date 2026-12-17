# ESP32 蓝牙音频中继站 / ESP32 Bluetooth Audio Relay

> 中英文双语说明 · Bilingual documentation · **V4.5 — Opus 立体声稳定版**

基于 **ESP32-WROOM-32D** 的蓝牙音频中继系统:从 HTTP 服务器拉取音频流,经 **A2DP Source** 推送到蓝牙耳机/音箱;同时支持 **HFP AG** 接听麦克风,录音后经 HTTP 上传。配备 OLED 显示屏、三键控制和耳机配对记忆。V4.5 采用 **Opus 压缩**,实现 44.1kHz 双声道真立体声,HTTP 流量较 WAV 降低约 73%。

A Bluetooth audio relay built on **ESP32-WROOM-32D**: streams audio from an HTTP server to Bluetooth headphones via **A2DP Source**, and captures headset microphone audio via **HFP AG** for HTTP upload. It features an OLED display, three-button control, and headset pairing memory. V4.5 uses **Opus compression** for true 44.1kHz stereo, cutting HTTP bandwidth by ~73% versus WAV.

---

## 功能特性 / Features

| 功能 Feature | 说明 Description |
|---|---|
| HTTP 音频拉流 / Streaming | TCP 长连接分块读取,协作式退出(不硬杀任务)/ Chunked TCP reads, cooperative task exit |
| A2DP Source | 音频推送至蓝牙耳机/JBL / Push audio to BT headphones |
| HFP AG + SCO | 耳机麦克风录音,mSBC/CVSD / Headset mic capture |
| 录音上传 / Upload | 录音经 HTTP POST 上传服务器 / Recordings posted to server |
| Opus 立体声 / Stereo | 48kHz 解码 → 44.1kHz 双声道重采样 / 48kHz decode → 44.1kHz stereo resample |
| OLED 显示 / Display | 黄蓝双色,IP/播放时间/WAIT/PREV/NEXT / Dual-color, IP/time/status |
| 三键控制 / Keys | GPIO12 模式 / GPIO13 上一首·录音 / GPIO14 下一首·耳机设置 |
| 耳机设置页 / Setup | GPIO14 扫描待配对耳机,OLED 列表选择,NVS 记忆 / Scan & select headset, NVS memory |
| 不断链切换 / Seamless | 播放/录音切换仅 A2DP SUSPEND/resume,不重建 ACL / No ACL reconnect on switch |
| 汉字过滤 / ASCII filter | 设备名只显示英文/数字 / Device names filtered to ASCII |

---

## 硬件 / Hardware

> 硬件接线示意图 / Hardware wiring diagram:
>
> ![ESP32 蓝牙音频中继接线图](images/project-wiring-diagram.svg)

- **MCU**: ESP32-WROOM-32D (双核 Xtensa LX6, 520KB SRAM, **无 PSRAM / no PSRAM**)
- **OLED**: SSD1306 128×64, I2C0 (SDA=GPIO22, SCL=GPIO23), 地址 0x3C
- **按键 Keys**: GPIO12 (MODE), GPIO13 (PREV/REC), GPIO14 (NEXT/SETUP)
- **音频 Audio**: A2DP Source → 耳机; HFP AG → 麦克风
- **网络 Network**: WiFi STA 2.4GHz + ESP-NOW

---

## 软件架构 / Architecture

```
[HTTP Server] --Opus/TCP--> [ESP32]
                              |
             +----------------+----------------+
             |                                 |
       Opus 解码(48k/stereo)            HFP AG / SCO 录音
             |                                 |
       重采样 44.1kHz 双声道               HTTP POST 上传
             |                                 |
        环形缓冲 ring                     [HTTP Server]
             |
       A2DP Source (SBC) --> [蓝牙耳机]

控制面: OLED + 三键 + 耳机设置页(NVS 存 BDA)
Control: OLED + 3 keys + headset setup (BDA in NVS)
```

**关键设计 / Key design decisions:**

1. **协作式退出**: fetch 任务用 `s_stop_req`/`s_epoch` 世代隔离自行清理退出,绝不强制杀任务、不软重启。
   *Fetch task self-terminates via stop flags and epoch isolation — never hard-killed, no soft reboot.*
2. **错峰启动**: Opus 解码器(~26KB)与任务栈延后到 BT 建链后创建,避开建链期 heap 峰值。
   *Decoder and task stack are created only after BT link is up, avoiding heap peak during pairing.*
3. **内存中性**: 加栈(12K→16K)时同步缩减 ring,总 heap 不变;A2DP 帧缓冲 768B + 队列 18 抗碎片。
   *Memory-neutral: ring shrinks as stack grows; A2DP buffer 768B + queue 18 resist fragmentation.*
4. **栈水位监控**: stats 日志输出 `stk_hwm`,实时掌握栈余量(正常约 1148~1260)。
   *Stack watermark `stk_hwm` in stats logs for live headroom monitoring.*

---

## 目录结构 / Repository Layout

```
├── firmware/                   # ESP-IDF 工程 / ESP-IDF project
│   ├── main/                   # 应用源码 / application source (.c/.h)
│   ├── patches/                # IDF 组件补丁 / IDF component patches
│   ├── idf_patches/            # 全局补丁备份 / global patch backup
│   ├── CMakeLists.txt
│   ├── sdkconfig / sdkconfig.defaults
│   └── partitions.csv
├── server/                     # Python HTTP 音频服务端 / audio server
│   ├── server.py
│   └── server_playlist.py
├── tools/                      # 串口抓包脚本 / serial capture tools
├── binaries/                   # 预编译固件(可直接烧录)/ prebuilt firmware
│   ├── bootloader.bin
│   ├── partition-table.bin
│   └── bt_audio_relay.bin
└── README.md
```

---

## 编译与烧录 / Build & Flash

**环境 Environment**: ESP-IDF **v5.4.5**, Python 3.12 (`D:\.espressif\python_env\idf5.4_py3.12_env`), IDF 路径 `D:\esp-idf`。

```powershell
$env:IDF_TOOLS_PATH = "D:\.espressif"
$env:IDF_PATH = "D:\esp-idf"
Set-Location "D:\esp-idf"; . .\export.ps1
Set-Location <firmware 目录>
idf.py build
idf.py -p COM5 flash monitor
```

**IDF 补丁 / Patch**: 依赖对 Bluedroid A2DP Source 的补丁(`firmware/patches/btc_a2dp_source.c`),需覆盖回:
`D:\esp-idf\components\bt\host\bluedroid\btc\profile\std\a2dp\btc_a2dp_source.c`
> 帧缓冲 4096→768、队列 27→18,解决长跑后 BT 堆碎片丢帧。
> *Reduces frame buffer and queue depth to fix long-run BT heap fragmentation.*

**直接烧录 / Flash prebuilt**: 用 `binaries/` 下三个 bin,偏移分别为 `0x1000` / `0x8000` / `0x10000`。
*Flash the three bins in `binaries/` at offsets 0x1000 / 0x8000 / 0x10000.*

**配置 / Config**: 烧录前在 `main/app_config.h` 确认 WiFi SSID/密码、音频 URL、耳机 BDA(NVS 亦可在设置页重选)。
*Before flashing, confirm WiFi SSID/password, audio URL, headset BDA in `main/app_config.h`.*

---

## 版本历史 / Version History

| 版本 | 说明 Description |
|---|---|
| V2.0 | TCP 稳定版基线 / Stable TCP baseline |
| V3.0 | OLED 时间/WAIT/PREV/NEXT,切歌缓冲 / status & buffering |
| V3.5 | 耳机设置页、NVS 记忆、汉字过滤 / Headset setup, NVS, ASCII filter |
| **V4.5** | Opus 立体声 + 堆/栈/碎片三项稳定性修复 / Opus stereo + heap/stack/fragmentation fixes |

姊妹仓库 `esp32-bt-audio-relay-v3.5` 为 WAV 稳定版。
*Sibling repo `esp32-bt-audio-relay-v3.5` holds the stable WAV version.*

---

## 已知限制 / Known Limitations

- 建链瞬间 AVRCP/SDP 有一次 4KB malloc 失败(`largest_block≈3584<4096`),一次性,不影响播放流畅度。
  *One-off 4KB malloc failure at link setup; does not affect playback.*
- 耳机被手机占用时 ESP32 每 12s 重连,期间 `opus boot` 等待。
  *If headset is occupied by a phone, ESP32 retries every 12s.*

---

## 许可 / License

个人学习项目,音乐文件版权归原作者所有,未包含在仓库中。
*Personal learning project. Music files not included; copyright belongs to owners.*
