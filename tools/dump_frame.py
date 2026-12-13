#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
把屏上正在显示的那一帧从串口导出来，还原成 PNG。

为什么需要它：
    改布局时如果只能"烧进去、抬头看屏、再描述一遍"，一轮要几分钟，
    而且重叠 1~2px 这种事肉眼根本说不清。固件的 'F' 命令会把离屏画布
    （320×240×16bpp）原样吐出来，这里还原成图片，逐像素核对。

用法：
    python tools/dump_frame.py COM3                 # 主状态页
    python tools/dump_frame.py COM3 --page a        # 先按 a 进 AMS 页再导
    python tools/dump_frame.py COM3 --page y --scale 3

注意：
    · 串口一打开会复位板子（DTR/RTS 时序），所以脚本会等启动完成再说
    · 导出 153600 B，115200 下约 13 秒，期间板子是阻塞的
"""
import argparse
import os
import struct
import sys
import time

try:
    import serial
except ImportError:
    sys.exit("需要 pyserial: python -m pip install pyserial")

try:
    from PIL import Image
except ImportError:
    sys.exit("需要 Pillow: python -m pip install pillow")

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def open_port(port, reset=True):
    # 必须"先构造、置好电平、再 open"。
    # 写成 serial.Serial(port, 115200) 是在构造那一刻就把口打开了，
    # 此时 DTR/RTS 还是默认的有效电平 —— 板子会先被按一次复位，
    # 等我们下面赋值时已经晚了（配网模式会因此直接退出，拍到的就不是那一页）。
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = 115200
    ser.timeout = 0.2
    ser.dtr = False
    ser.rts = False
    ser.open()
    if reset:
        ser.rts = True
        time.sleep(0.15)
    ser.rts = False
    return ser


def read_until(ser, marker, budget=30.0):
    """读到 marker 为止（含二进制安全：按行切，marker 只出现在文本行里）"""
    buf = b""
    t0 = time.time()
    while time.time() - t0 < budget:
        chunk = ser.read(4096)
        if chunk:
            buf += chunk
            if marker in buf:
                return buf
        else:
            time.sleep(0.01)
    return buf


def rgb565_to_rgb(v):
    r = (v >> 11) & 0x1F
    g = (v >> 5) & 0x3F
    b = v & 0x1F
    return (r * 255 // 31, g * 255 // 63, b * 255 // 31)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("port")
    ap.add_argument("--keys", default="",
                    help="导出前先依次按这些键，逗号分隔，如 m,6,h")
    ap.add_argument("--page", default=None, help="（旧参数）等同 --keys")
    ap.add_argument("--scale", type=int, default=2)
    ap.add_argument("--out", default=None)
    ap.add_argument("--wait", type=float, default=10.0, help="等启动+首帧的秒数")
    ap.add_argument("--no-reset", action="store_true",
                    help="不按复位，直接导当前这一帧。配网模式必须用它 —— "
                         "配网是按复位会退出配网的，一复位就拍不到了")
    args = ap.parse_args()

    ser = open_port(args.port, reset=not args.no_reset)
    if args.no_reset:
        time.sleep(0.5)
        # 坑：pyserial 在 open() 落地引脚电平时会先写成"置位"，DTR=低(
        # GPIO0 被拉低)+RTS 脉冲这一下正好是下载模式组合，设备会停在
        # `waiting for download` 里，导出来的是全屏空白。这里探测一次，
        # 中招就补一个"只拉 EN、不碰 GPIO0"的复位脉冲把它拉回固件。
        peek = ser.read(2048)
        if b"waiting for download" in peek or b"DOWNLOAD" in peek:
            print("板子被开串口的动作带进了下载模式，补一次复位…")
            ser.dtr = False          # GPIO0 保持高
            ser.rts = True           # 拉低 EN
            time.sleep(0.15)
            ser.rts = False
            time.sleep(3.0)          # 等固件起来
    else:
        print(f"等 {args.wait:.0f}s 让板子启动…")
        time.sleep(args.wait)
    ser.reset_input_buffer()

    seq = args.keys or args.page or ""
    for k in [c.strip() for c in seq.split(",") if c.strip()]:
        ser.write(k.encode())
        time.sleep(0.9)
        ser.reset_input_buffer()

    ser.write(b"F")

    # 找报头（文本行），后面紧跟原始像素
    head = read_until(ser, b"---FRAME", 8.0)
    idx = head.find(b"---FRAME")
    if idx < 0:
        print("没收到报头，原始输出：")
        print(head[-400:].decode("utf-8", "replace"))
        ser.close()
        sys.exit(1)

    # 报头本身可能还没读完整，继续补到换行为止
    while b"\n" not in head[idx:]:
        chunk = ser.read(256)
        if not chunk:
            break
        head += chunk

    line_end = head.find(b"\n", idx)
    header = head[idx:line_end].decode("ascii", "replace").strip("-").split()
    # 形如: FRAME 320 240 153600
    w, h, n = int(header[1]), int(header[2]), int(header[3])
    print(f"收到报头 {w}×{h}，{n} 字节")

    data = head[line_end + 1:]
    t0 = time.time()
    while len(data) < n and time.time() - t0 < 40:
        data += ser.read(n - len(data))
    ser.close()

    if len(data) < n:
        print(f"数据不完整：{len(data)}/{n} 字节")
        sys.exit(1)

    # 画布里的颜色是**字节序已翻转**的（为了 DMA 推屏），先判断要不要换回来
    words = struct.unpack(f"<{w * h}H", data[:n])
    bg565 = ((0x15 & 0xF8) << 8) | ((0x19 & 0xFC) << 3) | (0x1F >> 3)
    p0 = words[0]
    swapped = p0 != bg565
    print(f"像素(0,0)=0x{p0:04X} 期望背景 0x{bg565:04X} → {'需换字节序' if swapped else '无需换'}")

    img = Image.new("RGB", (w, h))
    px = img.load()
    for y in range(h):
        row = y * w
        for x in range(w):
            v = words[row + x]
            if swapped:
                v = ((v & 0xFF) << 8) | (v >> 8)
            px[x, y] = rgb565_to_rgb(v)

    if args.scale > 1:
        img = img.resize((w * args.scale, h * args.scale), Image.NEAREST)

    out = args.out or os.path.join(ROOT, "docs", "img", "frame.png")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    img.save(out)
    print(f"已保存 {out}")


if __name__ == "__main__":
    main()
