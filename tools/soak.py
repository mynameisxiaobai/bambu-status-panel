#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
M5 稳定性测试记录仪
====================================================
挂在串口上连续记录 N 小时（默认 72），把设备自己吐的心跳变成能画图的 CSV。

用法：
    python tools/soak.py --port COM3                 # 默认 72 小时
    python tools/soak.py --port COM3 --hours 0.05    # 跑 3 分钟试一下
    python tools/soak.py --port COM3 --no-reset      # 不按复位，接着设备当前状态记

产出（都在 --out 目录，默认 .tmp/soak/）：
    soak-YYYYmmdd-HHMM.log   原始串口文本，每行带墙上时钟，单文件超 8MB 自动另起
    alive.csv                每次心跳一行（heap / min / 掉线数 / 状态）
    boot.csv                 每次启动一行（复位原因 + 启动计数）
    draw.csv                 每帧绘制耗时
    status.txt               最近一次的人读快照，随时 cat 一下就知道现场情况

为什么要单独写一个而不是直接 python -m serial.tools.miniterm > log：
  1) 板子重启/拔线时 COM 口会消失，miniterm 直接退出，72 小时记录就断在这儿了。
     这里会无限重连，断了也留一行标记。
  2) 日志是二进制和文本混着的（F 命令会吐 150KB 画布），要按行切并容忍坏字节。
  3) 我们要的是趋势数据，不是一堆文本，所以边收边落 CSV。

注意：起跑时默认会给板子一个复位脉冲，让计时从干净状态开始。
     想接着当前运行状态记就加 --no-reset。
"""

import argparse
import codecs
import csv
import os
import re
import sys
import time
from datetime import datetime

try:
    import serial
except ImportError:
    sys.exit("缺少 pyserial：pip install pyserial")

# ---- 固件打印格式（src/main.cpp / src/bambu_mqtt.cpp 里对应） ----------------
# [alive] 42s wifi=1 mqtt=1 reports=13 age=202ms heap=225KB min=210KB wdrop=0 mdrop=0 boot=1 state=3
ALIVE_RE = re.compile(
    r"\[alive\]\s+(\d+)s\s+wifi=(\d)\s+mqtt=(\d)\s+reports=(\d+)\s+age=(\S+)"
    r"\s+heap=(\d+)KB(?:\s+min=(\d+)KB)?(?:\s+wdrop=(\d+))?(?:\s+mdrop=(\d+))?"
    r"(?:\s+boot=(\d+))?\s+state=(-?\d+)"
)
# [boot] reason=1 (POWERON) count=1 heap0=225KB
BOOT_RE = re.compile(r"\[boot\]\s+reason=(\d+)\s+\((\w+)\)\s+count=(\d+)")
# [draw] 50 ms
DRAW_RE = re.compile(r"\[draw\]\s+(\d+)\s*ms")

ALIVE_HDR = ["time", "uptime_s", "wifi", "mqtt", "reports", "age_ms",
             "heap_kb", "min_kb", "wdrop", "mdrop", "boot", "state"]
BOOT_HDR = ["time", "reason_id", "reason", "boot_count"]
DRAW_HDR = ["time", "ms"]

ROTATE_BYTES = 8 * 1024 * 1024


class Recorder:
    def __init__(self, out_dir):
        self.dir = out_dir
        os.makedirs(out_dir, exist_ok=True)
        self.stamp = datetime.now().strftime("%Y%m%d-%H%M")
        self.log_idx = 1
        self.log_fp = None
        self.bytes_in_file = 0
        self._open_log()

        self.alive_n = 0
        self.boot_n = 0
        self.last = {}          # 最近一次心跳的字段，给 status.txt 用
        self.started = datetime.now()
        self.t0 = time.time()

        # 一个 Recorder 就是一次新测试，CSV 必须从空表头开始。
        # 原来靠"文件是否存在"判断是否写表头：复用 --out 目录重跑时，
        # 旧数据还在 → 不写表头 → 两次测试的数据被 append 到一起，
        # 或者上次异常留下 0 字节文件 → 永远没表头 → soak_report 直接崩。
        # 现在显式删除重建，不再依赖调用者记得 rm。
        for name in ("boot.csv", "alive.csv", "draw.csv"):
            p = os.path.join(out_dir, name)
            if os.path.exists(p):
                os.remove(p)
        self._csv("boot.csv", BOOT_HDR)
        self._csv("alive.csv", ALIVE_HDR)
        self._csv("draw.csv", DRAW_HDR)

    # ---- 文件 ----
    def _open_log(self):
        name = "soak-%s.log" % self.stamp
        if self.log_idx > 1:
            name = "soak-%s-%d.log" % (self.stamp, self.log_idx)
        self.log_path = os.path.join(self.dir, name)
        self.log_fp = open(self.log_path, "a", encoding="utf-8", errors="replace")
        self.bytes_in_file = self.log_fp.tell()

    def _csv(self, name, header, row=None):
        path = os.path.join(self.dir, name)
        new = not os.path.exists(path)
        with open(path, "a", encoding="utf-8", newline="") as f:
            w = csv.writer(f)
            if new:
                w.writerow(header)
            if row:
                w.writerow(row)

    def log(self, text, stamp=True):
        prefix = ""
        if stamp:
            prefix = datetime.now().strftime("[%Y-%m-%d %H:%M:%S] ")
        line = prefix + text + "\n"
        self.log_fp.write(line)
        self.log_fp.flush()
        self.bytes_in_file += len(line.encode("utf-8", "replace"))
        if self.bytes_in_file > ROTATE_BYTES:
            self.log_fp.close()
            self.log_idx += 1
            self._open_log()

    # ---- 解析 ----
    def feed(self, line):
        self.log(line)

        m = BOOT_RE.search(line)
        if m:
            self.boot_n += 1
            self._csv("boot.csv", BOOT_HDR,
                      [datetime.now().strftime("%Y-%m-%d %H:%M:%S"),
                       m.group(1), m.group(2), m.group(3)])
            return

        m = ALIVE_RE.search(line)
        if m:
            age = m.group(5)
            age_ms = age[:-2] if age.endswith("ms") else ""
            row = [datetime.now().strftime("%Y-%m-%d %H:%M:%S")] + [
                m.group(1), m.group(2), m.group(3), m.group(4), age_ms,
                m.group(6), m.group(7) or "", m.group(8) or "",
                m.group(9) or "", m.group(10) or "", m.group(11),
            ]
            self._csv("alive.csv", ALIVE_HDR, row)
            self.alive_n += 1
            self.last = dict(zip(ALIVE_HDR, row))
            return

        m = DRAW_RE.search(line)
        if m:
            self._csv("draw.csv", DRAW_HDR,
                      [datetime.now().strftime("%Y-%m-%d %H:%M:%S"), m.group(1)])

    def status(self, port, note=""):
        el = time.time() - self.t0
        d, h = int(el // 86400), int(el % 86400 // 3600)
        mi = int(el % 3600 // 60)
        L = self.last
        txt = [
            "soak 状态  %s" % datetime.now().strftime("%Y-%m-%d %H:%M:%S"),
            "串口       %s %s" % (port, note),
            "已运行     %dd %dh %dm" % (d, h, mi),
            "心跳行数   %d   (启动次数 %d)" % (self.alive_n, self.boot_n),
        ]
        if L:
            txt += [
                "设备 uptime %ss" % L["uptime_s"],
                "WiFi/MQTT  %s/%s   报文 %s   age %s" %
                (L["wifi"], L["mqtt"], L["reports"], L["age_ms"] or "--"),
                "heap       %sKB   min %sKB" % (L["heap_kb"], L["min_kb"] or "?"),
                "掉线       wifi %s / mqtt %s" % (L["wdrop"] or "?", L["mdrop"] or "?"),
                "状态码     %s" % L["state"],
            ]
        elif el < 5:
            # 起跑头 5 秒还没心跳是正常的（心跳 2 秒一次 + 重启连 WiFi/MQTT），
            # 别用"检查板子"吓人，等过了 5 秒再说。
            txt.append("刚启动，等第一条心跳（约 2 秒）...")
        else:
            txt.append("超过 5 秒没心跳 —— 检查板子是否在跑、COM 口对不对")
        with open(os.path.join(self.dir, "status.txt"), "w", encoding="utf-8") as f:
            f.write("\n".join(txt) + "\n")
        return " | ".join(txt[3:5] + txt[5:7]) if L else txt[3]

    def close(self):
        try:
            self.log_fp.close()
        except Exception:
            pass


def open_serial(port, baud, reset=False, timeout=0.5):
    """打开串口，可选给一个复位脉冲。

    坑 #27：`serial.Serial(port, baud)` 是"构造即打开"，open() 落地 DTR/RTS 电平时
    那一下毛刺已经打到板子上了 —— 可能复位它，甚至把 GPIO0 拉低送进下载模式
    （dump_frame.py 踩过一次，屏直接黑）。所以必须：
        空构造 → 先把 dtr/rts 置成"不复位" → 再 open()
    """
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = baud
    ser.timeout = timeout
    ser.dtr = False          # 不拉 GPIO0（True 会进下载模式）
    ser.rts = False          # 不拉 EN
    ser.open()
    if reset:
        # 关 DTR + 拉 RTS 是这颗板子上电复位的触发方式（dump_frame.py 同款）
        ser.dtr = False
        ser.rts = True
        time.sleep(0.15)
        ser.rts = False
    ser.reset_input_buffer()
    return ser


def run(port, rec, args, deadline):
    """一直读，直到到点或被 Ctrl+C。返回 False 表示到点了。"""
    ser = None
    dec = codecs.getincrementaldecoder("utf-8")("replace")
    buf = ""
    last_status = 0
    last_print = 0
    note = ""

    while True:
        if deadline and time.time() > deadline:
            return False

        # ---- 打开/重开串口 ----
        if ser is None:
            try:
                ser = open_serial(port, args.baud, reset=not args.no_reset)
                dec.reset()
                buf = ""
                note = "已连接 %s" % datetime.now().strftime("%H:%M:%S")
                rec.log("[soak] 串口 %s 已打开 @%d" % (port, args.baud))
            except (serial.SerialException, OSError) as e:
                rec.log("[soak] 打开 %s 失败：%s（2 秒后重试）" % (port, e))
                time.sleep(2)
                continue

        # ---- 读 ----
        try:
            chunk = ser.read(4096)
        except (serial.SerialException, OSError) as e:
            rec.log("[soak] 串口读失败：%s（2 秒后重连）" % e)
            try:
                ser.close()
            except Exception:
                pass
            ser = None
            note = "断开"
            time.sleep(2)
            continue

        if chunk:
            buf += dec.decode(chunk)
            while "\n" in buf:
                line, buf = buf.split("\n", 1)
                line = line.rstrip("\r")
                # F 命令吐的二进制会混进来，只留下看起来像日志的行
                if line and (line[:1].isprintable() or line[:1] == "["):
                    rec.feed(line)

        # status.txt 30 秒刷一次（随时 cat 都是新的）；
        # 屏幕输出 10 分钟一次——72 小时按 30 秒打就是近万行，把后台日志撑爆。
        if time.time() - last_status > 30:
            last_status = time.time()
            s = rec.status(port, note)
            # 首次打印要等到真收到心跳之后。原来 last_print=0 会让启动
            # 瞬间就打一行"心跳行数 0"，看着像设备没起来，其实只是空状态。
            if rec.alive_n > 0 and (last_print == 0 or time.time() - last_print > 600):
                last_print = time.time()
                print(s, flush=True)


def main():
    ap = argparse.ArgumentParser(description="M5 稳定性测试记录仪")
    ap.add_argument("--port", default="COM3")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--out", default=".tmp/soak")
    ap.add_argument("--hours", type=float, default=72.0, help="0 = 一直跑")
    ap.add_argument("--no-reset", action="store_true", help="不按复位，接着当前状态记")
    ap.add_argument("--reset-chip", action="store_true",
                    help="起跑前清空芯片里的离线记录（固件串口 Z），避免试跑残留混进报告")
    args = ap.parse_args()

    if args.reset_chip:
        # 坑 #27 第三次复发：serial.Serial(port, baud) 构造即打开，open() 落地
        # 引脚电平的那一下会复位板子 —— 等我们 write(b"Z") 时设备正在启动，
        # Z 直接丢在串口缓冲里，芯片旧记录一条没清，报告里混进上一轮的重启。
        # 必须"空构造 → 设电平 → open"，而且发完要读回显确认（固件清空成功会
        # 吐 `[SOAK] 记录已清空，重新起跑 ...`）。
        try:
            _s = open_serial(args.port, args.baud, reset=False, timeout=1)
            time.sleep(0.2)
            _s.reset_input_buffer()
            _s.write(b"Z")
            _s.flush()
            time.sleep(0.8)
            resp = _s.read(4096).decode("utf-8", "replace")
            _s.close()
            ok = next((l.strip() for l in resp.splitlines() if "记录已清空" in l), None)
            if ok:
                print("已清空芯片里的离线记录（设备已确认）：%s" % ok)
            else:
                print("已发 Z，但没收到清空确认 —— 芯片里可能还有旧记录，"
                      "先手动发一次 Z 或按一下复位再重试。回显：%r" % resp[-120:])
        except (serial.SerialException, OSError) as e:
            print("清空芯片记录失败（不影响串口记录）：%s" % e)

    rec = Recorder(args.out)
    deadline = time.time() + args.hours * 3600 if args.hours > 0 else 0

    print("记录中 → %s" % os.path.abspath(args.out))
    print("时长 %.1f 小时，Ctrl+C 可提前结束" % args.hours)
    rec.log("[soak] ===== 本次测试开始 %s =====" %
            datetime.now().strftime("%Y-%m-%d %H:%M:%S"))
    rec.log("[soak] 端口 %s @%d 时长 %.1fh 复位脉冲 %s" %
            (args.port, args.baud, args.hours, "否" if args.no_reset else "是"))

    try:
        done = run(args.port, rec, args, deadline)
        rec.log("[soak] ===== 到时结束 =====" if done is False else "[soak] 结束")
    except KeyboardInterrupt:
        rec.log("[soak] ===== 手动中断 =====")
        print("\n已停止。")
    finally:
        rec.status(args.port, "已结束")
        rec.close()
    print("结果目录：%s" % os.path.abspath(args.out))


if __name__ == "__main__":
    main()
