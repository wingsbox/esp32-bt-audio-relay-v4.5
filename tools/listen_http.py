import serial, time, re
s = serial.Serial('COM5', 115200, timeout=1)
end = time.time() + 90
path = 'http_read_diag2.log'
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
        if len(stats) >= 25:
            break
s.close()
print('=== stats:', len(stats), flush=True)
for x in stats[-8:]:
    h = int(re.search(r'http=(\d+)', x).group(1))
    r = int(re.search(r'reads=(\d+)', x).group(1))
    print(f'http={h}B reads={r} → 每次read≈{h//r if r else 0}B', flush=True)
