#!/usr/bin/env python3
"""androdesk-server 冒烟测试（写 C++ 解码器之前先验通链路）。

流程：adb forward → 连 ctl/vid 两条连接 → OPEN 一个 App 到虚拟屏 →
收 5 秒 H.264 帧 → 存成 annexb → 交给 ffmpeg 解一帧出 PNG。

用法： ./tools/probe-server.sh 或 python3 tools/probe-server.py [serial] [pkg] [activity]
"""
import socket
import struct
import subprocess
import sys
import time
import os

SERIAL = sys.argv[1] if len(sys.argv) > 1 else None
PKG = sys.argv[2] if len(sys.argv) > 2 else "com.android.settings"
ACT = sys.argv[3] if len(sys.argv) > 3 else ".Settings"
DUR = float(sys.argv[4]) if len(sys.argv) > 4 else 5.0
WIN = 1
LOCAL_PORT = 12700
DEV_PORT = 27100
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOKEN = open(os.path.join(ROOT, "build/token.txt")).read().strip()


def adb(*args):
    cmd = ["adb"] + (["-s", SERIAL] if SERIAL else []) + list(args)
    return subprocess.run(cmd, capture_output=True, text=True).stdout


def main():
    global SERIAL
    if not SERIAL:
        out = subprocess.run(["adb", "devices"], capture_output=True, text=True).stdout
        for line in out.splitlines()[1:]:
            p = line.split()
            if len(p) >= 2 and p[1] == "device":
                SERIAL = p[0]
                break
    print(f"device={SERIAL} pkg={PKG}/{ACT}")

    adb("forward", "--remove", f"tcp:{LOCAL_PORT}")
    r = subprocess.run(["adb", "-s", SERIAL, "forward", f"tcp:{LOCAL_PORT}",
                        f"tcp:{DEV_PORT}"], capture_output=True, text=True)
    if r.returncode:
        print("forward 失败:", r.stderr.strip() or r.stdout.strip())
        return 1

    def conn():
        s = socket.create_connection(("127.0.0.1", LOCAL_PORT), timeout=5)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        s.sendall(f"TOKEN {TOKEN}\n".encode())
        s.sendall(b"ROLE vid\n")
        return s

    vid = conn()          # 先连视频（服务端只留一个 vid 槽位，后连的会覆盖）
    time.sleep(0.2)

    ctl = socket.create_connection(("127.0.0.1", LOCAL_PORT), timeout=8)
    ctl.sendall(f"TOKEN {TOKEN}\nROLE ctl\n".encode())
    print("ctl hello:", ctl.recv(256).decode(errors="replace").strip())

    t_open = time.time()
    ctl.sendall(f"OPEN {WIN} 720 1280 120 {PKG} {ACT} 0\n".encode())
    print("OPEN resp:", ctl.recv(512).decode(errors="replace").strip(),
          f"(+{int((time.time()-t_open)*1000)}ms)")

    # 收帧
    frames = []
    csd = b""
    annexb = b""
    deadline = time.time() + DUR
    vid.settimeout(1.0)
    while time.time() < deadline:
        try:
            hdr = recv_all(vid, 21)
        except socket.timeout:
            continue
        except Exception as e:
            print("收帧异常:", e)
            break
        tag, win, flags, pts, ln = struct.unpack(">BIIqI", hdr)
        if tag != ord("V"):
            print("帧头不是 V:", tag)
            break
        payload = recv_all(vid, ln)
        if win != WIN:
            continue
        kind = "CSD" if flags == 2 else ("IDR" if flags == 1 else "P")
        dt = time.time() - t_open
        print(f"frame {len(frames):4d} {kind:3s} {ln:7d}B pts={pts:8d}us +{dt*1000:7.1f}ms")
        if kind == "CSD":
            csd = payload
            annexb += payload
        else:
            annexb += payload
        frames.append((kind, ln, time.time() - t_open))
        if len(frames) >= 300:
            break

    print(f"\n共 {len(frames)} 帧，csd={len(csd)}B，总 {len(annexb)}B")
    keys = sum(1 for f in frames if f[0] in ("IDR", "CSD"))
    print(f"关键帧/CSD={keys} 平均帧大小={sum(f[1] for f in frames)//max(1,len(frames))}B")

    out = "/tmp/androdesk_stream.h264"
    with open(out, "wb") as f:
        f.write(annexb)
    print("已保存", out)

    if frames:
        span = max(0.001, frames[-1][2] - frames[0][2]) if len(frames) > 1 else 1
        print(f"实测帧率={len(frames)/span:.1f}fps 平均码率={len(annexb)*8/1024/span:.0f}kbps")
        for name, ss in (("first", 0.0), ("mid", span * 0.6)):
            png = f"/tmp/androdesk_{name}.png"
            cmd = ["ffmpeg", "-y", "-loglevel", "error"]
            if ss > 0:
                cmd += ["-ss", f"{ss:.2f}"]
            cmd += ["-i", out, "-frames:v", "1", png]
            r = subprocess.run(cmd, capture_output=True, text=True)
            print(f"ffmpeg 解码 {name}:", ("OK -> " + png) if r.returncode == 0 else "失败 " + r.stderr.strip())
    return 0


def recv_all(s, n):
    buf = b""
    while len(buf) < n:
        c = s.recv(n - len(buf))
        if not c:
            raise ConnectionError("连接断开")
        buf += c
    return buf


if __name__ == "__main__":
    sys.exit(main())
