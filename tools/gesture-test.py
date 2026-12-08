#!/usr/bin/env python3
"""guest 输入手势的量化验证（不看截图、用 PSNR 判"画面是否真的响应了手势"）。

用法：
    ./tools/gesture-test.py [serial] [pkg] [activity] [mode]
    mode = tap | swipe | wheel | key | back

原理：
  1. 连上设备端服务，OPEN 一块虚拟屏并启动 App；
  2. 攒一段 H.264 流，取"手势前"的最后一帧解成 PNG(A)；
  3. 发手势命令（走的是和 PC 客户端完全相同的 TOUCH/MOUSE/KEY 通道）；
  4. 再攒一段流，取"手势后"的最后一帧解成 PNG(B)；
  5. 用 ffmpeg 的 psnr 滤镜比较 A/B：PSNR 越低说明画面变化越大 = 手势生效。
     静止页不动时 PSNR=inf，内容滚了/翻页了会掉到 10~25dB。
"""
import os
import socket
import struct
import subprocess
import sys
import time

SERIAL = sys.argv[1] if len(sys.argv) > 1 else None
PKG = sys.argv[2] if len(sys.argv) > 2 else "com.android.settings"
ACT = sys.argv[3] if len(sys.argv) > 3 else ".Settings"
MODE = sys.argv[4] if len(sys.argv) > 4 else "swipe"
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOKEN = open(os.path.join(ROOT, "build/token.txt")).read().strip()
PORT = 12799
DEV_PORT = 27100
WIN = 91            # 与客户端的 winId 空间错开，避免串流
W, H, DPI = 720, 1280, 120


def sh(cmd, timeout=60):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)


def shb(cmd, timeout=120):
    """二进制版（image2pipe 出 PNG 字节流，不能用 text=True）"""
    return subprocess.run(cmd, capture_output=True, timeout=timeout)


def recv_all(s, n):
    buf = b""
    while len(buf) < n:
        c = s.recv(n - len(buf))
        if not c:
            raise ConnectionError("连接断开")
        buf += c
    return buf


class Link:
    def __init__(self):
        self.vid = self._conn("vid")
        time.sleep(0.15)
        self.ctl = self._conn("ctl")
        self.buf = bytearray()

    def _conn(self, role):
        s = socket.create_connection(("127.0.0.1", PORT), timeout=6)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        s.sendall(f"TOKEN {TOKEN}\nROLE {role}\n".encode())
        return s

    def send(self, line):
        """只发不等回复（TOUCH/MOUSE/KEY 本来就不回，等回复会把注入耗时算成 4 秒超时）"""
        self.ctl.sendall(line.encode() + b"\n")

    def cmd(self, line):
        self.ctl.sendall(line.encode() + b"\n")
        self.ctl.settimeout(4.0)
        try:
            return self.ctl.recv(4096).decode(errors="replace").strip()
        except socket.timeout:
            return "(no reply)"

    def pump(self, seconds):
        """收 seconds 秒的帧，追加到 self.buf（保持从 IDR 开始的完整可解码流）。"""
        end = time.time() + seconds
        self.vid.settimeout(0.5)
        n = 0
        while time.time() < end:
            try:
                hdr = recv_all(self.vid, 21)
            except socket.timeout:
                continue
            except Exception as e:
                print("  收帧异常:", e)
                break
            tag, win, flags, pts, ln = struct.unpack(">BIIqI", hdr)
            payload = recv_all(self.vid, ln)
            if win != WIN:
                continue
            self.buf += payload
            n += 1
        return n


def decode_last(tag, upto_bytes):
    """把 buf[:upto_bytes] 解出来，取最后一帧存 PNG。"""
    path = f"/tmp/gt_{tag}.h264"
    with open(path, "wb") as f:
        f.write(bytes(upto_bytes))
    png = f"/tmp/gt_{tag}.png"
    r = shb(["ffmpeg", "-y", "-loglevel", "error", "-i", path, "-vsync", "0",
             "-f", "image2pipe", "-vcodec", "png", "-"])
    if r.returncode != 0:
        print("  ffmpeg 解码失败:", r.stderr.decode(errors="replace")[-300:])
        return None
    # image2pipe 里最后一个 PNG 就是最后一帧：按签名切出来
    data = r.stdout
    sigs = [i for i in range(len(data) - 8) if data[i:i + 8] == b"\x89PNG\r\n\x1a\n"]
    if not sigs:
        return None
    with open(png, "wb") as f:
        f.write(data[sigs[-1]:])
    return png


def psnr(a, b):
    r = sh(["ffmpeg", "-loglevel", "info", "-i", a, "-i", b, "-lavfi", "psnr", "-f", "null", "-"])
    out = r.stderr
    for line in out.splitlines():
        if "average:" in line:
            try:
                txt = line.split("average:")[1].strip()
                return float(txt.split()[0].rstrip(")")) if txt.lower() != "inf" else float("inf")
            except Exception:
                pass
    return None


def main():
    global SERIAL
    if not SERIAL:
        out = sh(["adb", "devices"]).stdout
        for line in out.splitlines()[1:]:
            p = line.split()
            if len(p) >= 2 and p[1] == "device":
                SERIAL = p[0]
                break
    print(f"# gesture-test serial={SERIAL} pkg={PKG}/{ACT} mode={MODE}")

    sh(["adb", "-s", SERIAL, "forward", "--remove", f"tcp:{PORT}"])
    r = sh(["adb", "-s", SERIAL, "forward", f"tcp:{PORT}", f"tcp:{DEV_PORT}"])
    if r.returncode:
        print("forward 失败:", r.stderr.strip())
        return 1

    lk = Link()
    print("ctl:", lk.cmd(f"OPEN {WIN} {W} {H} {DPI} {PKG} {ACT} 0"))
    n0 = lk.pump(2.0)
    print(f"  基线帧数={n0} 流长={len(lk.buf)}B")
    if n0 < 2:
        print("FAIL reason=no_frames")
        return 2

    cut = len(lk.buf)
    a = decode_last("before", lk.buf[:cut])
    if not a:
        print("FAIL reason=decode_before")
        return 2

    t0 = time.time()
    if MODE == "tap":
        lk.send(f"TOUCH {WIN} 0 {W//2} {int(H*0.35)} 0 0")
        time.sleep(0.08)
        lk.send(f"TOUCH {WIN} 2 {W//2} {int(H*0.35)} 0 0")
    elif MODE == "swipe":
        x, y1, y2 = W // 2, int(H * 0.75), int(H * 0.25)
        lk.send(f"TOUCH {WIN} 0 {x} {y1} 0 0")
        steps = 12
        for i in range(1, steps + 1):
            y = y1 + (y2 - y1) * i // steps
            lk.send(f"TOUCH {WIN} 1 {x} {y} 0 0")
            time.sleep(0.012)
        lk.send(f"TOUCH {WIN} 2 {x} {y2} 0 0")
    elif MODE == "wheel":
        lk.send(f"MOUSE {WIN} 4 {W//2} {H//2} 0 0 -3 0")
    elif MODE == "back":
        lk.send(f"KEY {WIN} 0 4 0")
        lk.send(f"KEY {WIN} 1 4 0")
    elif MODE == "none":    # 对照组：什么都不做
        pass
    elif MODE == "key":     # 方向下键
        lk.send(f"KEY {WIN} 0 20 0")
        lk.send(f"KEY {WIN} 1 20 0")
    inject_ms = int((time.time() - t0) * 1000)

    n1 = lk.pump(1.6)
    b = decode_last("after", bytes(lk.buf))
    if not b:
        print("FAIL reason=decode_after")
        return 2

    p = psnr(a, b)
    changed = p is not None and p != float("inf") and p < 35.0
    print(f"kind={MODE} frames_after={n1} inject_cost={inject_ms}ms psnr={p}")
    print(f"verdict ok={str(changed).lower()} reason={'no_visual_change' if not changed else 'content_changed'}")
    lk.cmd(f"STOP {WIN}")
    return 0 if changed else 3


if __name__ == "__main__":
    sys.exit(main())
