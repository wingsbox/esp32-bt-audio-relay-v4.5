import serial, time, re
s = serial.Serial('COM5', 115200, timeout=1)
end = time.time() + 180
path = 'flowctrl_verify.log'
conn = False
stats = []
played = False
with open(path, 'w', encoding='utf-8', errors='replace') as f:
    while time.time() < end:
        line = s.readline()
        if line:
            t = line.decode('utf-8', 'replace').rstrip()
            f.write(t + '\n')
            if 'connection state=2' in t and not conn:
                conn = True; print('>>> JBL 连上', flush=True)
            if 'audio state=1' in t and not played:
                played = True; print('>>> 开始播放', flush=True)
            if 'connection state=0' in t and conn:
                conn = False; print('>>> 断开', flush=True)
            if 'audio_fetch: stats' in t:
                stats.append(t); print(t, flush=True)
        if len(stats) >= 20:
            break
s.close()
print('=== stats:', len(stats), flush=True)
if len(stats) >= 4:
    u = [int(re.search(r'underrun=(\d+)', x).group(1)) for x in stats]
    d = [u[i] - u[i-1] for i in range(1, len(u))]
    print('欠载增量:', d[:10], flush=True)
    steady = d[2:]
    print('稳态欠载率: %.1f%%' % (sum(steady)/len(steady)/256000*100), flush=True)
