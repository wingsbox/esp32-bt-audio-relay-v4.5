"""用于 ESP32 音频收发测试的本地 HTTP 服务。

GET  /audio.wav  下载测试音频（16 kHz、16 位、单声道 WAV）
POST /upload     接收原始 PCM 字节流并保存为 received.wav
GET  /health     返回服务状态

本脚本只使用 Python 标准库。启动时若 audio.wav 不存在，会自动生成一段正弦波测试音频。
"""

import argparse
import json
import math
import struct
import wave
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

SAMPLE_RATE = 16000
SAMPLE_WIDTH = 2
CHANNELS = 1
DURATION_SECONDS = 10


def generate_test_wav(path):
    """生成一段 440 Hz 正弦波 WAV，用于设备端播放测试。"""
    with wave.open(str(path), "wb") as output:
        output.setnchannels(CHANNELS)
        output.setsampwidth(SAMPLE_WIDTH)
        output.setframerate(SAMPLE_RATE)
        frames = bytearray()
        total = SAMPLE_RATE * DURATION_SECONDS
        for index in range(total):
            value = int(8000 * math.sin(2 * math.pi * 440 * index / SAMPLE_RATE))
            frames.extend(struct.pack("<h", value))
        output.writeframes(bytes(frames))
    return path


class Handler(BaseHTTPRequestHandler):
    """把 GET 与 POST 映射到测试音频文件与上传目录。"""

    root = Path(".")

    def log_message(self, fmt, *args):
        print("[http] " + fmt % args)

    def _send_json(self, status, payload):
        body = json.dumps(payload).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        """提供测试音频下载与健康检查。"""
        if self.path == "/health":
            self._send_json(200, {"status": "ok", "audio": "audio.wav"})
            return
        if self.path != "/audio.wav":
            self._send_json(404, {"error": "not found"})
            return

        target = self.root / "audio.wav"
        if not target.exists():
            self._send_json(404, {"error": "audio.wav missing"})
            return
        data = target.read_bytes()
        self.send_response(200)
        self.send_header("Content-Type", "audio/wav")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_POST(self):
        """接收原始 PCM 字节流，并写成带 WAV 头的文件。"""
        if self.path != "/upload":
            self._send_json(404, {"error": "not found"})
            return
        try:
            length = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            self._send_json(400, {"error": "bad Content-Length"})
            return

        target = self.root / "received.wav"
        with wave.open(str(target), "wb") as output:
            output.setnchannels(CHANNELS)
            output.setsampwidth(SAMPLE_WIDTH)
            output.setframerate(SAMPLE_RATE)
            remaining = length
            while remaining > 0:
                block = self.rfile.read(min(4096, remaining))
                if not block:
                    break
                output.writeframesraw(block)
                remaining -= len(block)

        self._send_json(200, {"status": "ok", "received_bytes": length - remaining, "file": str(target)})


def main():
    """解析参数，准备测试音频，然后启动 HTTP 服务。"""
    parser = argparse.ArgumentParser(description="WAV audio test server for ESP32")
    parser.add_argument("--host", default="192.168.31.77", help="bind address")
    parser.add_argument("--port", type=int, default=8123, help="bind port")
    parser.add_argument("--dir", default=str(Path(__file__).resolve().parent), help="audio storage directory")
    args = parser.parse_args()

    root = Path(args.dir)
    root.mkdir(parents=True, exist_ok=True)
    if not (root / "audio.wav").exists():
        generate_test_wav(root / "audio.wav")

    Handler.root = root
    server = ThreadingHTTPServer((args.host, args.port), Handler)
    print("serving directory:", root)
    print("GET  http://%s:%d/audio.wav" % (args.host, args.port))
    print("POST http://%s:%d/upload" % (args.host, args.port))
    print("GET  http://%s:%d/health" % (args.host, args.port))
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        server.server_close()


if __name__ == "__main__":
    main()
