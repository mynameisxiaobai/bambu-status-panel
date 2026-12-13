#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
M5 稳定性测试 · 芯片离线记录导出
====================================================
电脑关机时串口没人收，设备会把 30 秒粒度的快照持续写进 Flash。
开机后（先停掉 soak.py，串口只能一个进程占）敲这条命令把记录取回来：

    python tools/soak_dump.py --port COM3
    python tools/soak_report.py --dir .tmp/soak-offline \
        --png docs/img/soak-offline.png --md docs/img/soak-offline.md

固件侧对应 src/soak_store.cpp 的串口 D 命令：
    ---SOAK_BEGIN <字节数>---\n<文本>\n---SOAK_END---\n

时间戳怎么来：芯片没有 RTC，记录里只有 uptime。用导出时刻倒推 ——
最后一条快照的 uptime 对应"导出前 0~30 秒"，整条曲线的时间轴足够准。
"""

import argparse
import csv
import os
import re
import sys
import time
from datetime import datetime, timedelta

try:
    import serial
except ImportError:
    sys.exit("缺少 pyserial：pip install pyserial")

ALIVE_HDR = ["time", "uptime_s", "wifi", "mqtt", "reports", "age_ms",
             "heap_kb", "min_kb", "wdrop", "mdrop", "boot", "state"]
BOOT_HDR  = ["time", "reason_id", "reason", "boot_count"]
DRAW_HDR  = ["time", "ms"]

REASON = {0: "OTHER", 1: "POWERON", 2: "EXT", 3: "SW", 4: "PANIC",
          5: "INT_WDT", 6: "TASK_WDT", 7: "WDT", 8: "BROWNOUT", 9: "SDIO"}

BEGIN_RE = re.compile(rb"---SOAK_BEGIN (\d+)---\r?\n")


def fetch(port, baud, timeout):
    """发 D，收整文件。返回原始字节。"""
    # 打开串口时 pyserial 默认会拉 DTR/RTS，这颗板子把它当复位信号 ——
    # 只是来取数据，不能把被试设备重启了（一重启就多一条 B 行、多切一段，
    # 正在累计的 uptime 也归零）。关键是电平要在 open() **之前**就置好：
    # 先 open 再 setDTR(False) 没用，复位脉冲在 open 那一刻已经打出去了。
    ser = serial.Serial()
    ser.port     = port
    ser.baudrate = baud
    ser.timeout  = 1.0
    ser.dtr      = False
    ser.rts      = False
    try:
        ser.open()
    except (serial.SerialException, OSError) as e:
        sys.exit("串口 %s 打不开：%s\n（是不是 soak.py 还占着？先 Ctrl+C 停掉）" % (port, e))

    try:
        time.sleep(0.05)

        ser.reset_input_buffer()
        ser.write(b"D")
        ser.flush()

        deadline = time.time() + timeout
        buf = b""
        m = None
        print("已发 D，等待设备导出（约 400 KB / 35 秒）...", flush=True)
        while time.time() < deadline:
            chunk = ser.read(4096)
            if not chunk:
                continue
            buf += chunk
            m = BEGIN_RE.search(buf)
            if m:
                break
        if not m:
            sys.exit("没收到 ---SOAK_BEGIN---：确认固件已烧录、串口波特率 %d" % baud)

        total = int(m.group(1))
        payload = buf[m.end():]
        # 尾部还要留够 "---SOAK_END---" + 统计行，避免漏读最后一块
        need = total + 256
        while len(payload) < need and time.time() < deadline:
            chunk = ser.read(4096)
            if chunk:
                payload += chunk
        if len(payload) < total:
            sys.exit("数据只收到 %d / %d 字节，超时了" % (len(payload), total))

        print("收到 %d 字节" % total)
        return payload[:total]
    finally:
        ser.close()


def parse(raw, out_dir, export_at):
    text = raw.decode("utf-8", "replace")
    samples, boots = [], []
    cur_boot = None          # 当前样本属于哪一条 B 行（重启前写的）
    for line in text.splitlines():
        p = line.strip().split(",")
        if len(p) >= 2 and p[0] == "B":
            # B,<boot_count>,<reason_id>,<uptime_s>
            boots.append({
                "boot": int(p[1]), "reason_id": int(p[2]),
                "uptime": int(p[3]) if len(p) > 3 else 0,
            })
            cur_boot = len(boots) - 1
        elif len(p) == 12 and p[0] == "S":
            # S,<uptime>,<wifi>,<mqtt>,<reports>,<age_ms>,<heap_kb>,
            #   <min_kb>,<wdrop>,<mdrop>,<boot>,<state>
            samples.append({
                "uptime": int(p[1]), "wifi": int(p[2]), "mqtt": int(p[3]),
                "reports": int(p[4]), "age_ms": int(p[5]),
                "heap_kb": int(p[6]), "min_kb": int(p[7]),
                "wdrop": int(p[8]), "mdrop": int(p[9]),
                "boot": int(p[10]), "state": int(p[11]),
                "boot_idx": cur_boot,
            })

    if not samples:
        sys.exit("记录里没有 S 行 —— 设备可能刚烧完还没到第一次心跳")

    # 每次重启 millis() 归零，文件里的 uptime 不是单调的。切段的依据是
    # "上一个样本和这个样本不是同一条 B 行"，比单看 uptime 回退更可靠：
    # 连续复位（重启后还没来得及写样本又重启）只会在 B 行里体现，uptime 看不出来。
    segments = []
    cur = []
    for s in samples:
        if cur and (s["boot_idx"] != cur[0]["boot_idx"]
                    or s["uptime"] < cur[-1]["uptime"]):
            segments.append(cur)
            cur = []
        cur.append(s)
    if cur:
        segments.append(cur)

    # 从最新一段往前倒推墙上时间：最新段锚在导出时刻，
    # 更早段的末尾紧贴在下一段的起点（重启瞬间）之前。
    #
    # 注意：设备断电期间 millis() 不走，段与段之间的断电间隙是**无法恢复**的。
    # 这里只能把段首尾相接，所以多段记录的墙钟时间会整体偏早，
    # 真正可信的是"在线时长"（各段跨度之和）和段内的相对走势。
    export0 = export_at
    for seg in reversed(segments):
        anchor = seg[-1]["uptime"]
        for s in seg:
            s["time"] = export_at - timedelta(seconds=anchor - s["uptime"])
        export_at = seg[0]["time"] - timedelta(seconds=1)

    # 每段的重启时刻：用该段自己那条 B 行回推，不能拿 B 行的序号去索引段
    # （重启次数可能多于段数，之前就是这么把几条 B 行挤到同一秒的）
    used = set()
    for seg in segments:
        bi = seg[0]["boot_idx"]
        if bi is None:
            continue
        used.add(bi)
        b = boots[bi]
        b["time"] = seg[0]["time"] - timedelta(seconds=seg[0]["uptime"] - b["uptime"])
    # 没有样本跟随的 B 行：可能是"Z 清空"留下的标记（uptime 远大于 0），也可能是
    # 连续复位。按文件顺序挂到它后面最近那一段之前，别扔到最后当"最新一次启动"。
    tail = segments[-1][-1]["time"] if segments else export_at
    # uptime 明显大于 0 → 这不是一次真实启动，是串口 Z 清空时补写的那行 B。
    # 必须对所有 B 行都判（原先只在"没有样本跟随"的分支里判，只有一个段时
    # 那行 B 正好被段用掉，于是被标成 POWERON，报告里多算一次启动）。
    for b in boots:
        if b["uptime"] > 5:
            b["clear"] = True
    for i, b in enumerate(boots):
        if i in used:
            continue
        nxt = None
        for seg in segments:
            bi = seg[0]["boot_idx"]
            if bi is not None and bi > i:
                nxt = seg
                break
        if nxt is not None:
            b["time"] = nxt[0]["time"] - timedelta(seconds=2)
        else:
            tail = tail + timedelta(seconds=1)
            b["time"] = tail

    os.makedirs(out_dir, exist_ok=True)

    with open(os.path.join(out_dir, "alive.csv"), "w", encoding="utf-8", newline="") as f:
        w = csv.writer(f)
        w.writerow(ALIVE_HDR)
        for s in samples:
            age = "" if s["age_ms"] == 0xFFFFFFFF else str(s["age_ms"])
            w.writerow([s["time"].strftime("%Y-%m-%d %H:%M:%S"), s["uptime"],
                        s["wifi"], s["mqtt"], s["reports"], age,
                        s["heap_kb"], s["min_kb"], s["wdrop"], s["mdrop"],
                        s["boot"], s["state"]])

    with open(os.path.join(out_dir, "boot.csv"), "w", encoding="utf-8", newline="") as f:
        w = csv.writer(f)
        w.writerow(BOOT_HDR)
        for b in sorted(boots, key=lambda x: x["time"]):
            reason = "CLEAR(Z)" if b.get("clear") else REASON.get(b["reason_id"], "UNKNOWN")
            w.writerow([b["time"].strftime("%Y-%m-%d %H:%M:%S"), b["reason_id"],
                        reason, b["boot"]])

    with open(os.path.join(out_dir, "draw.csv"), "w", encoding="utf-8", newline="") as f:
        csv.writer(f).writerow(DRAW_HDR)

    with open(os.path.join(out_dir, "soak-chip.log"), "w", encoding="utf-8") as f:
        f.write(text)

    # 重启间隙不在 uptime 里，累计各段的跨度才是设备真正在跑的时长
    dur = sum(seg[-1]["uptime"] - seg[0]["uptime"] for seg in segments)
    line = ("离线记录 %d 条 / %d 次启动 / %d 段 / 累计在线 %dh%02dm / %d 字节" %
            (len(samples), len(boots), len(segments),
             dur // 3600, dur % 3600 // 60, len(raw)))
    with open(os.path.join(out_dir, "status.txt"), "w", encoding="utf-8") as f:
        f.write("导出时刻 %s\n%s\n" % (export0.strftime("%Y-%m-%d %H:%M:%S"), line))
        if len(segments) > 1:
            f.write("注意：共 %d 段，段间是设备断电间隙（断电时 millis 不走，无法恢复），\n"
                    "      CSV 里的墙钟时间是把各段首尾相接倒推出来的，会整体偏早；\n"
                    "      可信的是\"累计在线 %dh%02dm\"和各段内的相对走势。\n"
                    % (len(segments), dur // 3600, dur % 3600 // 60))
    print(line)
    return len(samples), len(boots)


def main():
    ap = argparse.ArgumentParser(description="导出 ESP32 芯片里的离线稳定性记录")
    ap.add_argument("--port", default="COM3")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--out", default=".tmp/soak-offline")
    ap.add_argument("--timeout", type=float, default=180, help="导出超时秒数")
    args = ap.parse_args()

    raw = fetch(args.port, args.baud, args.timeout)
    parse(raw, args.out, datetime.now())
    print("结果目录：%s" % os.path.abspath(args.out))
    print("接着跑：python tools/soak_report.py --dir %s" % args.out)


if __name__ == "__main__":
    main()
