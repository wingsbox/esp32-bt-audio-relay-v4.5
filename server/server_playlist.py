"""WAV 轮播 HTTP 服务（ESP32 A2DP 音频源）。

- GET /audio.wav : 按顺序从 music/ 取下一首，转换成 12 kHz/16bit/单声道 WAV 返回（V3.5 原始链路）。
- GET /audio.opus: 同一首转成 Opus 48kbps/双声道，封装为 [u16 长度][包] 裸流返回（V3.6 低流量真立体声链路）。
                   Ogg 容器在服务端剥离，设备端零解析直接逐包解码。
                   ESP32 播完会重新请求，从而自然切到下一首。
- GET /control?cmd=prev|next|index&idx=N : 上一首/下一首/跳到指定曲目。
                   ESP32 按键切歌时调用，服务端只改索引；当前正在下载的一首
                   由 ESP32 侧主动丢弃并重新拉流。
- GET /health    : 返回当前曲目列表与轮播索引。
- GET /list      : 返回曲目列表 JSON。
- GET /audio.pcm : 【新增】48kHz/双声道/16bit 裸 PCM（无头），供 ESP32-S3 有线 I2S 功放直放；
                  与原有 /audio.opus(蓝牙) /audio.wav(12k) 并存，切歌同样走 /control。

转换结果缓存在 music_cache/，避免每次请求重复转码。
只依赖 Python 标准库 + 外部 ffmpeg。
"""

import json
import os
import subprocess
import threading
import time
import socket
import struct
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parent
MUSIC_DIR = ROOT / "music"
CACHE_DIR = ROOT / "music_cache"
REC_DIR = ROOT / "rec"
FFMPEG = r"C:\Program Files\ffmpeg\bin\ffmpeg.exe"
TARGET_RATE = 12000
TARGET_CH = 1
OPUS_BITRATE = 48000        # Opus 48 kbps 双声道：实测约 7.7 KB/s，音质优于 ADPCM
OPUS_CH = 2

# --- 新增：48kHz/双声道/16bit 裸 PCM 端点（供 ESP32-S3 有线功放直放）---
# 不改动上面任何原有链路（/audio.opus 蓝牙、/audio.wav 12k）。
PCM_RATE = 48000
PCM_CH = 2

# UDP 原始 PCM 流：绕开 WiFi+BT 共存下 TCP 每约 30s 一次的 300~500ms 重传停顿。
# 设备向 UDP_REG_PORT 发 REG，服务端记住来源地址后向其推 12k/16bit/mono 裸 PCM。
UDP_STREAM_PORT = 8124     # 保留：设备也可绑定此端口（当前用临时端口）
UDP_REG_PORT = 8125
UDP_PAYLOAD = 1024         # 每包 512 个采样 ≈ 42.7ms
UDP_PACE = 0.040           # 1024B/40ms = 25.6KB/s > 24KB/s 源速率

# 48kHz/双声道 UDP 推流（给 ESP32-S3 有线 I2S 功放，绕开 TCP 重传停顿）：
# 每包 19200B = 100ms 音频（48k*2ch*2B*0.1s），前置 4B 大端序号。
# 设备按序号排序 + 丢包补静音 + 抖动缓冲，偶发丢包不至于卡顿。
UDP48_REG_PORT = 8126      # 设备向此端口发 REG:vol 注册
# 包大小权衡：太小(1400B)虽无分片但 137pps 设备 recv 跟不上、丢包碎片化；
# 太大(19200B)拆 13 片丢片率高。取 4096B：拆 3 片局域网可控，47pps 设备游刃有余。
UDP48_PAYLOAD = 4096       # 每包裸 PCM 字节数（21.3ms @48k/2ch/16bit）
UDP48_PACE = 4096 / 192000.0  # 恒定 192KB/s 实时速率（约 47 包/秒）
UDP48_HDR = 4              # 序号头字节数（大端 u32）

_index_lock = threading.Lock()
_play_index = 0


def source_tracks():
    """按文件名排序返回 music/ 下的 WAV 列表。"""
    return sorted(MUSIC_DIR.glob("*.wav"))


def ensure_converted(src: Path) -> Path:
    """把源 WAV 转成 16 kHz/单声道/16bit，返回缓存文件路径。"""
    CACHE_DIR.mkdir(exist_ok=True)
    dst = CACHE_DIR / (src.stem + "_12k.wav")
    if dst.exists() and dst.stat().st_size > 44:
        return dst
    tmp = CACHE_DIR / (src.stem + "_12k.tmp.wav")
    cmd = [
        FFMPEG, "-hide_banner", "-loglevel", "error", "-y",
        "-i", str(src),
        "-ar", str(TARGET_RATE), "-ac", str(TARGET_CH), "-c:a", "pcm_s16le",
        "-map_metadata", "-1", "-fflags", "+bitexact", "-flags:a", "+bitexact",
        str(tmp),
    ]
    subprocess.run(cmd, check=True)
    os.replace(tmp, dst)
    print("[convert] %s -> %s (%d bytes)" % (src.name, dst.name, dst.stat().st_size))
    return dst


def _ogg_opus_packets(ogg: bytes):
    """从 Ogg Opus 容器中提取音频包，丢弃 OpusHead/OpusTags 头包。
    返回裸 Opus 包列表（每包即一帧，通常 20ms）。"""
    packets = []
    pos = 0
    n = len(ogg)
    while pos + 27 <= n and ogg[pos:pos + 4] == b'OggS':
        nseg = ogg[pos + 26]
        segs = ogg[pos + 27:pos + 27 + nseg]
        seg_total = sum(segs)
        data = ogg[pos + 27 + nseg:pos + 27 + nseg + seg_total]
        cur = bytearray()
        for s in segs:
            cur += data[:s]
            data = data[s:]
            if s < 255:               # lacing <255 表示包结束
                packets.append(bytes(cur))
                cur = bytearray()
        pos = pos + 27 + nseg + seg_total
    # 前两个包固定是 OpusHead(0x01) 与 OpusTags，跳过
    return [p for p in packets if not (p.startswith(b'OpusHead') or p.startswith(b'OpusTags'))]


def ensure_converted_opus(src: Path) -> Path:
    """把源 WAV 转成 Opus 48kbps/双声道，剥离 Ogg 容器，封成
    [u16 LE 长度][包数据] 裸流缓存。返回缓存路径。"""
    CACHE_DIR.mkdir(exist_ok=True)
    dst = CACHE_DIR / (src.stem + "_48k2c.opkt")
    if dst.exists() and dst.stat().st_size > 4:
        return dst
    tmp_ogg = CACHE_DIR / (src.stem + "_opus.tmp.ogg")
    cmd = [
        FFMPEG, "-hide_banner", "-loglevel", "error", "-y",
        "-i", str(src),
        "-ac", str(OPUS_CH), "-c:a", "libopus", "-b:a", "%dk" % (OPUS_BITRATE // 1000),
        str(tmp_ogg),
    ]
    subprocess.run(cmd, check=True)
    ogg = tmp_ogg.read_bytes()
    pkts = _ogg_opus_packets(ogg)
    tmp_dst = CACHE_DIR / (src.stem + "_48k2c.tmp.opkt")
    with open(tmp_dst, "wb") as f:
        for p in pkts:
            if len(p) > 65535:
                continue
            f.write(struct.pack("<H", len(p)))
            f.write(p)
    os.replace(tmp_dst, dst)
    try:
        tmp_ogg.unlink()
    except OSError:
        pass
    print("[convert-opus] %s -> %s (%d bytes, %d packets)" % (src.name, dst.name, dst.stat().st_size, len(pkts)))
    return dst


def ensure_converted_pcm(src: Path) -> Path:
    """新增：转 48kHz/双声道/16bit 裸 PCM（无 WAV 头），供设备 I2S 直放。"""
    CACHE_DIR.mkdir(exist_ok=True)
    dst = CACHE_DIR / (src.stem + "_48k2c.pcm")
    if dst.exists() and dst.stat().st_size > 1024:
        return dst
    tmp = CACHE_DIR / (src.stem + "_48k2c.tmp.pcm")
    cmd = [
        FFMPEG, "-hide_banner", "-loglevel", "error", "-y",
        "-i", str(src),
        "-ar", str(PCM_RATE), "-ac", str(PCM_CH), "-c:a", "pcm_s16le",
        "-f", "s16le",
        str(tmp),
    ]
    subprocess.run(cmd, check=True)
    os.replace(tmp, dst)
    print("[convert-pcm] %s -> %s (%d bytes)" % (src.name, dst.name, dst.stat().st_size))
    return dst


def ensure_converted_pcm_mono(src: Path) -> Path:
    """新增：转 48kHz/单声道/16bit 裸 PCM，供单喇叭功放直放（数据量减半）。
    用 ffmpeg -ac 1 做正确下混，比手工平均双声道更干净。"""
    CACHE_DIR.mkdir(exist_ok=True)
    dst = CACHE_DIR / (src.stem + "_48k1c.pcm")
    if dst.exists() and dst.stat().st_size > 1024:
        return dst
    tmp = CACHE_DIR / (src.stem + "_48k1c.tmp.pcm")
    cmd = [
        FFMPEG, "-hide_banner", "-loglevel", "error", "-y",
        "-i", str(src),
        "-ar", str(PCM_RATE), "-ac", "1", "-c:a", "pcm_s16le",
        "-f", "s16le",
        str(tmp),
    ]
    subprocess.run(cmd, check=True)
    os.replace(tmp, dst)
    print("[convert-pcm-mono] %s -> %s (%d bytes)" % (src.name, dst.name, dst.stat().st_size))
    return dst


def ensure_converted_pcm24(src: Path) -> Path:
    """新增：转 24kHz/单声道/16bit 裸 PCM。设备端零解码直灌 I2S。
    数据率 48KB/s（与 μ-law 相同），但 16bit 精度远高于 8bit μ-law，
    且免去设备端逐字节解码（MicroPython 逐采样循环占 GIL 拖垮播放线程）。"""
    CACHE_DIR.mkdir(exist_ok=True)
    dst = CACHE_DIR / (src.stem + "_24k1c.pcm")
    if dst.exists() and dst.stat().st_size > 1024:
        return dst
    tmp = CACHE_DIR / (src.stem + "_24k1c.tmp.pcm")
    cmd = [
        FFMPEG, "-hide_banner", "-loglevel", "error", "-y",
        "-i", str(src),
        "-ar", "24000", "-ac", "1", "-c:a", "pcm_s16le",
        "-f", "s16le",
        str(tmp),
    ]
    subprocess.run(cmd, check=True)
    os.replace(tmp, dst)
    print("[convert-pcm24] %s -> %s (%d bytes)" % (src.name, dst.name, dst.stat().st_size))
    return dst


PCM_PEAK_LIMIT = 30000  # 16bit 满幅 32767，留 ~8% 头部：MAX98357A 硬件增益偏高，
                        # 满幅输入会过驱破音；超限则整首等比回退，不逐点硬削波。


def gain_pcm(cached: Path, vol: int) -> bytes:
    """对 48k/2ch/16bit 裸 PCM 施加软件音量 + 峰值保护（numpy 整块，毫秒级）。
    设备端 MicroPython 逐采样循环在这块板上要 90 秒/块，故增益放服务端。
    缓存名带 _g2 后缀：算法已变（浮点增益+限峰），避免命中旧的无保护缓存。"""
    if vol <= 0:
        return bytes(cached.stat().st_size)
    import numpy as np
    CACHE_DIR.mkdir(exist_ok=True)
    dst = CACHE_DIR / (cached.stem + "_v%02d_g2.pcm" % vol)
    if dst.exists() and dst.stat().st_size == cached.stat().st_size:
        return dst.read_bytes()
    src = np.frombuffer(cached.read_bytes(), dtype="<i2")
    out = src.astype(np.float32) * (vol / 100.0)
    peak = float(np.max(np.abs(out))) if out.size else 0.0
    if peak > PCM_PEAK_LIMIT:
        out *= (PCM_PEAK_LIMIT / peak)
        print("[gain-pcm] peak %.0f > %d, scaled by %.3f" %
              (peak, PCM_PEAK_LIMIT, PCM_PEAK_LIMIT / peak))
    out = np.clip(out, -32768, 32767).astype("<i2")
    data = out.tobytes()
    tmp = CACHE_DIR / (dst.name + ".tmp")
    tmp.write_bytes(data)
    os.replace(tmp, dst)
    print("[gain-pcm] %s vol=%d%% -> %s" % (cached.name, vol, dst.name))
    return data


def next_track_pcm():
    """新增：取当前索引那首的 48k/双声道裸 PCM，返回 (显示名, 路径)。"""
    tracks = source_tracks()
    if not tracks:
        return None, None
    global _play_index
    with _index_lock:
        src = tracks[_play_index % len(tracks)]
    return src.name, ensure_converted_pcm(src)


def next_track_pcm_mono():
    """新增：取当前索引那首的 48k/单声道裸 PCM，返回 (显示名, 路径)。"""
    tracks = source_tracks()
    if not tracks:
        return None, None
    global _play_index
    with _index_lock:
        src = tracks[_play_index % len(tracks)]
    return src.name, ensure_converted_pcm_mono(src)


def next_track_pcm24():
    """新增：取当前索引那首的 24k/单声道裸 PCM，返回 (显示名, 路径)。"""
    tracks = source_tracks()
    if not tracks:
        return None, None
    global _play_index
    with _index_lock:
        src = tracks[_play_index % len(tracks)]
    return src.name, ensure_converted_pcm24(src)


def gain_ulaw(mono_cached: Path, vol: int) -> bytes:
    """新增：对 48k/mono/16bit 线性 PCM 施加音量+限峰后编码成 G.711 μ-law（8bit）。
    数据量再减半：96KB/s -> 48KB/s。编码交给 ffmpeg 的 pcm_mulaw（成熟实现），
    音量/限峰复用与 gain_pcm 相同的 numpy 算法。按 (stem,vol) 缓存。"""
    import numpy as np
    CACHE_DIR.mkdir(exist_ok=True)
    dst = CACHE_DIR / (mono_cached.stem + "_v%02d_g2.ulaw" % vol)
    if dst.exists() and dst.stat().st_size > 1024:
        return dst.read_bytes()
    if vol <= 0:
        data = bytes(mono_cached.stat().st_size // 2)
        tmp = CACHE_DIR / (dst.name + ".tmp")
        tmp.write_bytes(data)
        os.replace(tmp, dst)
        return data
    src = np.frombuffer(mono_cached.read_bytes(), dtype="<i2")
    out = src.astype(np.float32) * (vol / 100.0)
    peak = float(np.max(np.abs(out))) if out.size else 0.0
    if peak > PCM_PEAK_LIMIT:
        out *= (PCM_PEAK_LIMIT / peak)
        print("[gain-ulaw] peak %.0f > %d, scaled by %.3f" %
              (peak, PCM_PEAK_LIMIT, PCM_PEAK_LIMIT / peak))
    lin = np.clip(out, -32768, 32767).astype("<i2").tobytes()
    lin_path = CACHE_DIR / (dst.name + ".lin.tmp")
    lin_path.write_bytes(lin)
    tmp = CACHE_DIR / (dst.name + ".tmp")
    cmd = [
        FFMPEG, "-hide_banner", "-loglevel", "error", "-y",
        "-f", "s16le", "-ar", str(PCM_RATE), "-ac", "1",
        "-i", str(lin_path),
        "-c:a", "pcm_mulaw", "-f", "mulaw", str(tmp),
    ]
    try:
        subprocess.run(cmd, check=True)
        os.replace(tmp, dst)
        print("[gain-ulaw] %s vol=%d%% -> %s (%d bytes)" %
              (mono_cached.name, vol, dst.name, dst.stat().st_size))
        return dst.read_bytes()
    finally:
        try:
            os.remove(lin_path)
        except OSError:
            pass


def next_track(opus=False):
    """取当前索引对应的已转换缓存文件，返回 (显示名, 路径)。

    索引不再随请求自增：播放推进/切歌统一由 /control 显式驱动，
    这样上一首/下一首与连续切歌的语义都明确、可累计。 """
    tracks = source_tracks()
    if not tracks:
        return None, None
    global _play_index
    with _index_lock:
        src = tracks[_play_index % len(tracks)]
    cached = ensure_converted_opus(src) if opus else ensure_converted(src)
    return src.name, cached


def wav_data_offset(wav: bytes) -> int:
    """跳过 RIFF/WAVE chunk 找到 data 负载起点；异常时退化为 44。"""
    if len(wav) < 12 or wav[:4] != b'RIFF' or wav[8:12] != b'WAVE':
        return 44
    pos = 12
    while pos + 8 <= len(wav):
        cid = wav[pos:pos + 4]
        size = struct.unpack('<I', wav[pos + 4:pos + 8])[0]
        if cid == b'data':
            return pos + 8
        pos += 8 + size + (size & 1)
    return 44


def udp_stream_worker():
    """UDP 原始 PCM 推流线程。收到设备 REG 后开始发送；/control 改索引后自动切曲。"""
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(('0.0.0.0', UDP_REG_PORT))
    sock.setblocking(False)   # 不能阻塞等 REG，否则每包都要等 0.5s，速率掉到 2 包/秒
    peer = None
    cur_index = None
    pcm = b''
    pos = 0
    seq = 0
    next_t = time.perf_counter()
    # 绝对时间调度：每包严格对齐 next_t，落后就立即补发（可连续多发追赶），
    # 绝不因 sleep 精度或偶发卡顿而永久降速。实测旧逻辑会随运行时间从 26KB/s
    # 衰减到 10KB/s，导致设备 ring 周期性抽空、播放越来越卡。
    stat_t = time.perf_counter()
    stat_n = 0
    idx = None

    while True:
        # 1) 尽量清空 REG（可能有多个）；非阻塞无数据是正常的，不能跳过发包。
        while True:
            try:
                data, addr = sock.recvfrom(64)
                if data.startswith(b'REG') and addr != peer:
                    print('[udp] register from %s:%d' % (addr[0], addr[1]), flush=True)
                    peer = addr
                    cur_index = None   # 重新注册后从当前曲目开头开始
            except (BlockingIOError, socket.timeout):
                break
            except OSError:
                break

        if peer is None:
            time.sleep(0.02)
            continue

        # 2) 曲目切换/播完：只在切曲时读一次文件，不在每包循环里扫描目录。
        if idx != cur_index or pos >= len(pcm):
            tracks = source_tracks()
            if not tracks:
                time.sleep(0.2)
                continue
            with _index_lock:
                idx = _play_index % len(tracks)
            name, cached = next_track()
            if cached is None:
                time.sleep(0.2)
                continue
            wav = cached.read_bytes()
            pcm = wav[wav_data_offset(wav):]
            pos = 0
            cur_index = idx
            seq = 0
            print('[udp] stream %s (%d bytes)' % (name, len(pcm)), flush=True)

        # 3) 发一包。
        chunk = pcm[pos:pos + UDP_PAYLOAD]
        sock.sendto(struct.pack('>I', seq) + chunk, peer)
        seq = (seq + 1) & 0xFFFFFFFF
        pos += len(chunk)
        stat_n += 1

        # 4) 每秒打印实际发包速率，便于核对恒定 25 包/秒。
        now = time.perf_counter()
        if now - stat_t >= 1.0:
            print('[udp] rate %d pkt/s (%d B/s)' % (stat_n, stat_n * UDP_PAYLOAD), flush=True)
            stat_t = now
            stat_n = 0

        # 5) 绝对节拍：对齐到下一个 40ms 网格。落后超过 5 个包则重新对齐，
        #    避免长时间落后时疯狂补发；正常情况下保证恒定 25 包/秒。
        next_t += UDP_PACE
        now = time.perf_counter()
        if next_t < now - UDP_PACE * 5:
            next_t = now + UDP_PACE
        delay = next_t - now
        if delay > 0:
            time.sleep(delay)


def udp48_stream_worker():
    """48kHz/双声道/16bit PCM 的 UDP 推流线程（供 ESP32-S3 有线功放）。

    与旧的 12k/mono udp_stream_worker 完全独立：不同注册端口、不同载荷、复用
    gain_pcm 施加设备音量。UDP 无 TCP 重传停顿，彻底消除 WiFi+BT 共存时的
    300~500ms 卡顿。包格式：[4B 大端 seq][19200B PCM]，恒定 100ms/包。

    设备发 REG 或 REG:<vol> 注册；服务端记住来源地址后按实时节拍推流。
    /control?cmd=next 改 _play_index 后自动切曲（复用同一索引锁）。
    """
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(('0.0.0.0', UDP48_REG_PORT))
    sock.setblocking(False)
    peer = None
    vol = 100
    cur_index = None
    pcm = b''
    pos = 0
    seq = 0
    next_t = time.perf_counter()
    stat_t = time.perf_counter()
    stat_n = 0
    idx = None

    while True:
        # 1) 清空注册包（非阻塞，无数据是常态）
        while True:
            try:
                data, addr = sock.recvfrom(64)
                if data.startswith(b'REG'):
                    # REG:<vol> 可选带音量；解析失败沿用上次值
                    v = vol
                    if b':' in data:
                        try:
                            v = int(data.split(b':', 1)[1])
                            v = max(0, min(100, v))
                        except ValueError:
                            pass
                    if v != vol or addr != peer:
                        print('[udp48] register %s:%d vol=%d' % (addr[0], addr[1], v), flush=True)
                    vol = v
                    if addr != peer or cur_index is None:
                        peer = addr
                        cur_index = None   # 重新注册 -> 从当前曲目开头重推
            except (BlockingIOError, socket.timeout, OSError):
                break

        if peer is None:
            time.sleep(0.02)
            continue

        # 2) 切曲/播完：只在切曲时读盘，不在每包循环里扫描目录
        if idx != cur_index or pos >= len(pcm):
            tracks = source_tracks()
            if not tracks:
                time.sleep(0.2)
                continue
            with _index_lock:
                idx = _play_index % len(tracks)
            name, cached = next_track_pcm()
            if cached is None:
                time.sleep(0.2)
                continue
            pcm = gain_pcm(cached, vol)     # 音量在服务端施加（设备端零开销直通）
            pos = 0
            seq = 0
            cur_index = idx
            print('[udp48] stream %s (%d bytes, vol=%d)' % (name, len(pcm), vol), flush=True)
            # 发一个特殊包头包(seq=0xFFFFFFFF)告知曲目名，供设备显示
            try:
                meta = b'\xff\xff\xff\xff' + name.encode('utf-8')[:200]
                sock.sendto(meta, peer)
            except OSError:
                pass

        # 3) 发一包数据
        chunk = pcm[pos:pos + UDP48_PAYLOAD]
        if len(chunk) < UDP48_PAYLOAD:              # 尾包补静音到整块
            chunk = chunk + bytes(UDP48_PAYLOAD - len(chunk))
        sock.sendto(struct.pack('>I', seq) + chunk, peer)
        seq = (seq + 1) & 0xFFFFFFFF
        pos += UDP48_PAYLOAD
        stat_n += 1

        now = time.perf_counter()
        if now - stat_t >= 1.0:
            print('[udp48] rate %d pkt/s (%d KB/s)' %
                  (stat_n, stat_n * UDP48_PAYLOAD // 1024), flush=True)
            stat_t = now
            stat_n = 0

        # 4) 绝对节拍对齐，恒定 10 包/秒
        next_t += UDP48_PACE
        now = time.perf_counter()
        if next_t < now - UDP48_PACE * 5:
            next_t = now + UDP48_PACE
        delay = next_t - now
        if delay > 0:
            time.sleep(delay)


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        print("[http] " + fmt % args)

    def _send_json(self, status, payload):
        body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _read_body(self, length):
        """按 Content-Length 读取请求体，返回 bytes。"""
        buf = bytearray()
        remaining = length
        while remaining > 0:
            chunk = self.rfile.read(min(8192, remaining))
            if not chunk:
                break
            buf.extend(chunk)
            remaining -= len(chunk)
        return bytes(buf)

    def do_POST(self):
        """接收 ESP32 上传的录音。

        - /upload        : 单段完整 WAV（旧接口，兼容保留）
        - /upload_stream : 分段流式上传，边录边发，支持任意时长
            头: X-Rec-Id(一次录音唯一), X-Rec-Seq(段序号), X-Rec-Final(1=最后一段),
                X-Sample-Rate(采样率, 仅 final 段需要), X-Name(文件名前缀)
            body: 纯 PCM data（无 WAV 头）。服务端第一段建临时文件写 PCM，
                  后续追加；收到 final 段后加 44 字节 WAV 头并改名落盘。
        """
        try:
            length = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            self._send_json(400, {"error": "bad Content-Length"})
            return
        if length < 0 or length > 64 * 1024 * 1024:
            self._send_json(400, {"error": "bad length"})
            return

        if self.path == "/upload":
            if length <= 0:
                self._send_json(400, {"error": "bad length"})
                return
            REC_DIR.mkdir(exist_ok=True)
            ts = __import__("time").strftime("%Y%m%d_%H%M%S")
            name = self.headers.get("X-Name", "rec").replace("/", "_").replace("\\", "_")
            out = REC_DIR / ("%s_%s.wav" % (ts, name))
            data = self._read_body(length)
            out.write_bytes(data)
            print("[upload] %s (%d bytes)" % (out.name, out.stat().st_size))
            self._send_json(200, {"status": "ok", "file": out.name, "bytes": length})
            return

        if self.path == "/upload_stream":
            rec_id = "".join(c for c in self.headers.get("X-Rec-Id", "x")
                             if c.isalnum() or c in "-_")[:40]
            final = self.headers.get("X-Rec-Final", "0") == "1"
            try:
                rate = int(self.headers.get("X-Sample-Rate", "8000"))
            except ValueError:
                rate = 8000
            REC_DIR.mkdir(exist_ok=True)
            tmp = REC_DIR / (".%s.pcm" % rec_id)
            # 第一段用 ab（不存在则建），后续追加；空 body 的 final 段也OK
            with tmp.open("ab") as f:
                if length > 0:
                    f.write(self._read_body(length))
            if not final:
                self._send_json(200, {"status": "ok", "seg": "append", "bytes": length})
                return
            # 最后一段：加 WAV 头 -> 正式文件
            pcm = tmp.read_bytes()
            pcm_bytes = len(pcm)
            hdr = bytearray(44)
            hdr[0:4] = b"RIFF"
            riff = 36 + pcm_bytes
            hdr[4:8] = riff.to_bytes(4, "little")
            hdr[8:12] = b"WAVE"
            hdr[12:16] = b"fmt "
            hdr[16:20] = (16).to_bytes(4, "little")
            hdr[20:22] = (1).to_bytes(2, "little")      # PCM
            hdr[22:24] = (1).to_bytes(2, "little")      # mono
            hdr[24:28] = rate.to_bytes(4, "little")
            br = rate * 1 * 16 // 8
            hdr[28:32] = br.to_bytes(4, "little")
            hdr[32:34] = (2).to_bytes(2, "little")      # block align
            hdr[34:36] = (16).to_bytes(2, "little")
            hdr[36:40] = b"data"
            hdr[40:44] = pcm_bytes.to_bytes(4, "little")
            name = self.headers.get("X-Name", "headset_mic").replace("/", "_").replace("\\", "_")
            ts = __import__("time").strftime("%Y%m%d_%H%M%S")
            out = REC_DIR / ("%s_%s.wav" % (ts, name))
            out.write_bytes(bytes(hdr) + pcm)
            tmp.unlink(missing_ok=True)
            print("[upload_stream] %s (%d bytes pcm, rate=%d, %.2fs)" %
                  (out.name, pcm_bytes, rate, pcm_bytes / 2 / rate))
            self._send_json(200, {"status": "ok", "file": out.name,
                                  "bytes": pcm_bytes, "rate": rate})
            return

        self._send_json(404, {"error": "not found"})

    def do_GET(self):
        global _play_index
        if self.path == "/health":
            tracks = source_tracks()
            self._send_json(200, {
                "status": "ok",
                "tracks": [p.name for p in tracks],
                "index": _play_index % max(1, len(tracks)),
                "next_index": _play_index % max(1, len(tracks)),
                "target_rate": TARGET_RATE,
            })
            return
        if self.path.startswith("/control"):
            from urllib.parse import urlparse, parse_qs
            qs = parse_qs(urlparse(self.path).query)
            cmd = qs.get("cmd", ["next"])[0]
            tracks = source_tracks()
            n = len(tracks)
            with _index_lock:
                if cmd == "prev":
                    _play_index -= 1
                elif cmd == "index":
                    try:
                        _play_index = int(qs.get("idx", ["0"])[0])
                    except ValueError:
                        pass
                else:  # next（默认）
                    _play_index += 1
                if n:
                    _play_index %= n
                cur = _play_index
            name = tracks[cur].name if n else None
            print("[control] cmd=%s -> index=%d (%s)" % (cmd, cur, name))
            self._send_json(200, {"status": "ok", "index": cur, "name": name})
            return
        if self.path == "/list":
            self._send_json(200, {"tracks": [p.name for p in source_tracks()]})
            return
        # --- 新增端点：/audio24 24kHz/单声道/16bit 裸 PCM（设备端零解码，抗卡顿）---
        is_a24 = self.path == "/audio24" or self.path.startswith("/audio24?")
        if is_a24:
            qs = {}
            if "?" in self.path:
                from urllib.parse import urlparse, parse_qs
                qs = parse_qs(urlparse(self.path).query)
                if qs.get("cmd", [""])[0] == "next":
                    tracks = source_tracks()
                    with _index_lock:
                        if tracks:
                            _play_index = (_play_index + 1) % len(tracks)
            name, cached = next_track_pcm24()
            if cached is None:
                self._send_json(404, {"error": "music dir empty"})
                return
            try:
                vol = int(qs.get("vol", ["100"])[0])
            except ValueError:
                vol = 100
            vol = max(0, min(100, vol))
            data = gain_pcm(cached, vol)
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(len(data)))
            self.send_header("X-Track", name.encode("utf-8").decode("latin-1", "replace"))
            self.send_header("X-Rate", "24000")
            self.send_header("X-Channels", "1")
            self.send_header("X-Vol", str(vol))
            self.end_headers()
            self.wfile.write(data)
            print("[play] %s (pcm 24k/mono 16bit)" % name)
            return
        # --- 新增端点：/audio.ulaw 48kHz/单声道/8bit G.711 μ-law（数据量降到 1/4）---
        is_ulaw = self.path == "/audio.ulaw" or self.path.startswith("/audio.ulaw?")
        if is_ulaw:
            qs = {}
            if "?" in self.path:
                from urllib.parse import urlparse, parse_qs
                qs = parse_qs(urlparse(self.path).query)
                if qs.get("cmd", [""])[0] == "next":
                    tracks = source_tracks()
                    with _index_lock:
                        if tracks:
                            _play_index = (_play_index + 1) % len(tracks)
            name, cached = next_track_pcm_mono()
            if cached is None:
                self._send_json(404, {"error": "music dir empty"})
                return
            try:
                vol = int(qs.get("vol", ["100"])[0])
            except ValueError:
                vol = 100
            vol = max(0, min(100, vol))
            data = gain_ulaw(cached, vol)
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(len(data)))
            self.send_header("X-Track", name.encode("utf-8").decode("latin-1", "replace"))
            self.send_header("X-Rate", str(PCM_RATE))
            self.send_header("X-Channels", "1")
            self.send_header("X-Codec", "ulaw")
            self.send_header("X-Vol", str(vol))
            self.end_headers()
            self.wfile.write(data)
            print("[play] %s (ulaw 48k/mono 8bit)" % name)
            return
        # --- 新增端点：/audio.mono 48kHz/单声道/16bit 裸 PCM（数据量减半，抗卡顿）---
        is_mono = self.path == "/audio.mono" or self.path.startswith("/audio.mono?")
        if is_mono:
            qs = {}
            if "?" in self.path:
                from urllib.parse import urlparse, parse_qs
                qs = parse_qs(urlparse(self.path).query)
                if qs.get("cmd", [""])[0] == "next":
                    tracks = source_tracks()
                    with _index_lock:
                        if tracks:
                            _play_index = (_play_index + 1) % len(tracks)
            name, cached = next_track_pcm_mono()
            if cached is None:
                self._send_json(404, {"error": "music dir empty"})
                return
            try:
                vol = int(qs.get("vol", ["100"])[0])
            except ValueError:
                vol = 100
            vol = max(0, min(100, vol))
            data = gain_pcm(cached, vol)
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(len(data)))
            self.send_header("X-Track", name.encode("utf-8").decode("latin-1", "replace"))
            self.send_header("X-Rate", str(PCM_RATE))
            self.send_header("X-Channels", "1")
            self.send_header("X-Vol", str(vol))
            self.end_headers()
            self.wfile.write(data)
            print("[play] %s (pcm 48k/mono)" % name)
            return
        # --- 新增端点：/audio.pcm 48kHz/双声道/16bit 裸 PCM（不动原有链路）---
        is_pcm = self.path == "/audio.pcm" or self.path.startswith("/audio.pcm?")
        if is_pcm:
            qs = {}
            if "?" in self.path:
                from urllib.parse import urlparse, parse_qs
                qs = parse_qs(urlparse(self.path).query)
                if qs.get("cmd", [""])[0] == "next":
                    tracks = source_tracks()
                    with _index_lock:
                        if tracks:
                            _play_index = (_play_index + 1) % len(tracks)
            name, cached = next_track_pcm()
            if cached is None:
                self._send_json(404, {"error": "music dir empty"})
                return
            try:
                vol = int(qs.get("vol", ["100"])[0])
            except ValueError:
                vol = 100
            vol = max(0, min(100, vol))
            data = gain_pcm(cached, vol)
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(len(data)))
            self.send_header("X-Track", name.encode("utf-8").decode("latin-1", "replace"))
            self.send_header("X-Rate", str(PCM_RATE))
            self.send_header("X-Channels", str(PCM_CH))
            self.send_header("X-Vol", str(vol))
            self.end_headers()
            self.wfile.write(data)
            print("[play] %s (pcm 48k/2ch)" % name)
            return
        # --- 原有端点：/audio.opus 与 /audio.wav（保持原样）---
        is_opus = self.path == "/audio.opus" or self.path.startswith("/audio.opus?")
        is_wav = self.path == "/audio.wav" or self.path.startswith("/audio.wav?")
        if not (is_opus or is_wav):
            self._send_json(404, {"error": "not found"})
            return

        # ?cmd=next: 在同一条 GET 里先推进索引再返回音频，省掉设备端
        # 另发一次 /control POST 的往返（切曲时空档会直接听成停顿）。
        if "?" in self.path:
            from urllib.parse import urlparse, parse_qs
            qs = parse_qs(urlparse(self.path).query)
            if qs.get("cmd", [""])[0] == "next":
                tracks = source_tracks()
                with _index_lock:
                    if tracks:
                        _play_index = (_play_index + 1) % len(tracks)
                print("[play] auto-advance -> index=%d" % _play_index)

        name, cached = next_track(opus=is_opus)
        if cached is None:
            self._send_json(404, {"error": "music dir empty"})
            return

        data = cached.read_bytes()
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream" if is_opus else "audio/wav")
        self.send_header("Content-Length", str(len(data)))
        self.send_header("X-Track", name.encode("utf-8").decode("latin-1", "replace"))
        self.end_headers()
        # 一次性发送整首（V2.0 黄金版行为）。之前加的 pacing sleep 让
        # 一首歌要 19 秒才发完，设备分步 read 超时 abort 后反复重连，
        # 最终连接耗尽（Failed to open a new connection: 32774）。去掉。
        self.wfile.write(data)
        print("[play] %s (%s)" % (name, "opus" if is_opus else "wav"))


def main():
    CACHE_DIR.mkdir(exist_ok=True)
    if not source_tracks():
        print("WARNING: music/ 下没有 WAV 文件")
    # TCP HTTP 拉流（原有 Opus/WAV/PCM 端点，全部保留）
    # 同时启动 48k/2ch UDP 推流线程（新链路，绕开 TCP 重传卡顿）。
    threading.Thread(target=udp48_stream_worker, daemon=True, name="udp48").start()
    print("udp48 stream on UDP 8126 (REG -> 19200B/100ms packets)")
    server = ThreadingHTTPServer(("192.168.31.77", 8123), Handler)
    print("playlist server on http://192.168.31.77:8123/audio.wav")
    print("music dir:", MUSIC_DIR)
    print("cache dir:", CACHE_DIR)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        server.server_close()


if __name__ == "__main__":
    main()
