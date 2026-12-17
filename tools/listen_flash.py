import serial, time, re, sys

PORT = 'COM5'
LOG = 'D:/0.ESP32-WROOM-32D/idf-project/flash_confirm4.log'

# 等待串口空闲（用户可能正在关闭 Thonny）
s = None
deadline = time.time() + 180
while time.time() < deadline:
    try:
        s = serial.Serial(PORT, 115200, timeout=1)
        print('>>> COM5 已空闲，开始监听', flush=True)
        break
    except Exception:
        time.sleep(2)
if s is None:
    print('!!! COM5 180 秒内一直被占用，放弃', flush=True)
    sys.exit(1)

# 硬复位：只拉 RTS 脉冲，不进下载模式
s.setRTS(True); time.sleep(0.15); s.setRTS(False)

end = time.time() + 150
conn = False
playing = False
stats = []
cnt = {'no buffer': 0, 'malloc failed': 0, 'conn2': 0, 'audio1': 0, 'WDT': 0}
with open(LOG, 'w', encoding='utf-8', errors='replace') as f:
    while time.time() < end:
        line = s.readline()
        if line:
            t = line.decode('utf-8', 'replace').rstrip()
            f.write(t + '\n')
            if 'connection state=2' in t and not conn:
                conn = True; cnt['conn2'] += 1; print('>>> JBL 连上', flush=True)
            if 'audio state=1' in t and not playing:
                playing = True; cnt['audio1'] += 1; print('>>> 开始播放', flush=True)
            if 'connection state=0' in t and conn:
                conn = False; print('>>> 断开', flush=True)
            if playing and 'audio_fetch: stats' in t:
                stats.append(t); print(t, flush=True)
            if 'no buffer' in t: cnt['no buffer'] += 1
            if 'malloc failed' in t: cnt['malloc failed'] += 1
            if 'task_wdt' in t: cnt['WDT'] += 1
        if len(stats) >= 25:
            break
s.close()
print('=== 结果 ===', cnt, 'stats:', len(stats), flush=True)
if len(stats) >= 4:
    u = [int(re.search(r'underrun=(\d+)', x).group(1)) for x in stats]
    d = [u[i] - u[i - 1] for i in range(1, len(u))]
    print('欠载增量样本:', d[:15], flush=True)
    steady = d[3:]
    rate = sum(steady) / len(steady) / 256000 * 100
    print('稳态平均欠载率: %.1f%%' % rate, flush=True)
