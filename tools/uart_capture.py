import serial, sys, time, io

PORT = 'COM5'
BAUD = 115200
OUT = sys.argv[1] if len(sys.argv) > 1 else r'D:\0.ESP32-WROOM-32D\idf-project\monitor_realtime.log'

ser = serial.Serial(PORT, BAUD, timeout=0.2)
f = io.open(OUT, 'a', encoding='utf-8', errors='replace', buffering=1)
t0 = time.time()
f.write('\n=== capture start %s ===\n' % time.strftime('%Y-%m-%d %H:%M:%S'))
print('capturing', PORT, '->', OUT, flush=True)
try:
    while True:
        line = ser.readline()
        if line:
            text = line.decode('utf-8', 'replace').rstrip('\r\n')
            wall = time.strftime('%H:%M:%S')
            f.write('[%s] %s\n' % (wall, text))
except KeyboardInterrupt:
    pass
finally:
    f.write('=== capture end %s ===\n' % time.strftime('%Y-%m-%d %H:%M:%S'))
    f.close()
    ser.close()
