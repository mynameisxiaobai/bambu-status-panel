#!/usr/bin/env python3
"""
PAUSE 抓包 —— 把"暂停"这一刻的完整报文抓下来，顺便和暂停前一帧做字段 diff

为什么要专门写一个脚本：
    PAUSE 有两条完全不同的路径——"你自己按的暂停"和"机器自停（缺料/堵料/
    掉温）"。两者在屏上的配色、文案、按钮组合都不一样，但固件现在只能靠
    "hms 非空 或 print_error > 0" 去猜。猜的依据得从真实报文里拿。

    而 PAUSE 是个"瞬间状态"：你按下的那几秒才会出现，等打印完再回头抓
    是没有的。所以必须提前把工具架好，打印到一半按一下就行。

怎么用：
    1) 先烧录带 k 命令的固件（M3 及以后）
    2) 插好 USB，确认串口号（设备管理器里 CH343 那个，通常是 COM3）
    3) 开一个终端跑：
           python tools/capture_pause.py COM3
       脚本会自己打开"跳变抓包"、拉一次基线，然后一直等到你按暂停
    4) 去打印机上打个模型，打到一半手动暂停（机器屏或 Bambu Studio 都行）
    5) 看到脚本打印 "PAUSE" 就可以 Ctrl+C 收工，结果在 dump/pause-<时间>/

    也可以事后重放一段已经存下来的日志（不需要串口）：
           python tools/capture_pause.py --replay dump/serial.log

产出（目录 dump/pause-YYYYmmdd-HHMM/）：
    001-IDLE-IDLE.json       每条抓到的原始报文，文件名带状态跳变
    summary.md               时间线 + 字段 diff + 初步判断，可读版

串口协议（固件 dumpCapture 打的头）：
    ---BEGIN_CAP <字节数> <from状态> <to状态> <开机毫秒>---
    {完整报文}
    ---END_REPORT---
"""

import argparse
import hashlib
import json
import os
import re
import sys
import time
from datetime import datetime

# 固件打的两种头：k 模式的 CAP，和 v 模式的 REPORT（重放旧日志时用得上）
CAP_RE = re.compile(rb"---BEGIN_CAP (\d+) (\S+) (\S+) (\d+)---")
REP_RE = re.compile(rb"---BEGIN_REPORT (\d+)---")
END_TAG = b"---END_REPORT---"

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# 判断"机器自停"时优先看的字段。顺序有意义：hms 最权威，print_error 次之
SUSPECT_KEYS = [
    "hms", "print_error", "fail_reason", "mc_print_sub_stage",
    "mc_print_stage", "gcode_state", "pause_reason", "print_gcode_action",
    "print_type", "subtask_name", "spd_lvl", "stg_cur", "mc_print_error_code",
    "xcam", "s_obj", "nozzle_temper", "bed_temper", "chamber_temper",
]


# ============================================================
#  解析工具
# ============================================================

def flatten(obj, prefix=""):
    """把嵌套 JSON 压成 {路径: 值}，diff 时才能一眼看出是哪一层变了"""
    out = {}
    if isinstance(obj, dict):
        for k, v in obj.items():
            out.update(flatten(v, f"{prefix}.{k}" if prefix else k))
    elif isinstance(obj, list):
        for i, v in enumerate(obj):
            out.update(flatten(v, f"{prefix}[{i}]"))
    else:
        out[prefix] = obj
    return out


def is_empty(v):
    """
    判"这个字段有没有信息量"。

    坑：报文里同一个语义的字段类型并不统一 —— 实测
    `print_error = 0`（int）而 `fail_reason = "0"`（**字符串**）。
    只写 `if v == 0` 会把 "0" 当成有效值，误判成"机器自停"。
    """
    if v is None or v is False or v == "" or v == [] or v == {}:
        return True
    if isinstance(v, (int, float)) and v == 0:
        return True
    if isinstance(v, str) and v.strip().lower() in ("0", "0.0", "false", "null", "none", "-"):
        return True
    return False


def brief(doc):
    """时间线上显示的一行摘要"""
    p = doc.get("print") or {}
    layer = "{}/{}".format(p.get("layer_num", "?"), p.get("total_layer_num", "?"))
    hms = p.get("hms")
    return {
        "state": p.get("gcode_state", "-"),
        "pct": p.get("mc_percent", "-"),
        "layer": layer,
        "stage": p.get("mc_print_stage", "-"),
        "sub": p.get("mc_print_sub_stage", "-"),
        "err": p.get("print_error", "-"),
        "hms": len(hms) if isinstance(hms, list) else (0 if is_empty(hms) else "?"),
        "ams": (p.get("ams") or {}).get("tray_now", "-"),
    }


def fmt_brief(b):
    return "%-9s %5s%%  L%-9s stage=%-3s sub=%-4s err=%-10s hms=%s" % (
        b["state"], b["pct"], b["layer"], b["stage"], b["sub"], b["err"], b["hms"])


def diff_fields(old_doc, new_doc, limit=40):
    """两帧之间真正变了的字段。新增的非空字段排在最前面——那才是信号"""
    a = flatten(old_doc)
    b = flatten(new_doc)
    added, changed = [], []
    for k, v in b.items():
        if k not in a:
            if not is_empty(v):
                added.append((k, None, v))
        elif a[k] != v:
            changed.append((k, a[k], v))
    added.sort(key=lambda t: 0 if any(s in t[0] for s in SUSPECT_KEYS) else 1)
    changed.sort(key=lambda t: 0 if any(s in t[0] for s in SUSPECT_KEYS) else 1)
    return added + changed[:limit]


def short(v, n=60):
    s = json.dumps(v, ensure_ascii=False) if not isinstance(v, str) else v
    return s if len(s) <= n else s[:n] + "…"


def verdict(doc, prev):
    """
    初步判断是"用户暂停"还是"机器自停"。
    这是**推断**，真正的结论要拿抓下来的报文人工核对一遍再写进文档。
    """
    p = doc.get("print") or {}
    hms = p.get("hms")
    err = p.get("print_error")
    fail = p.get("fail_reason")
    reasons = []
    if isinstance(hms, list) and len(hms) > 0:
        reasons.append(f"hms 非空（{len(hms)} 条）")
    elif not is_empty(hms):
        reasons.append("hms 有值")
    if not is_empty(err):
        reasons.append(f"print_error={err}")
    if not is_empty(fail):
        reasons.append(f"fail_reason={fail!r}")
    if reasons:
        return "机器自停（有告警证据：{}）".format("、".join(reasons))
    if prev is not None:
        pb = brief(prev)
        nb = brief(doc)
        if pb["state"] == "RUNNING" and nb["state"] == "PAUSE":
            return ("用户暂停（hms 空、print_error=0，且是从 RUNNING 直接进 PAUSE 的）")
    return "暂无法判断（hms/print_error 都是空，但也没抓到 RUNNING→PAUSE 的跳变）"


# ============================================================
#  抓包主体
# ============================================================

class Recorder:
    def __init__(self, out_dir):
        self.out_dir = out_dir
        os.makedirs(out_dir, exist_ok=True)
        self.n = 0
        self.rows = []       # (序号, 时刻, from, to, brief)
        self.items = []      # (文件名, doc, from, to)
        self.last_nonpause = None
        self.seen_hash = {}

    def save(self, doc, frm, to, t_ms):
        self.n += 1
        # 文件名只能用 ASCII 安全字符：重放老日志时状态是 "?"，
        # Windows 不允许文件名带 ?，会直接 OSError 22
        frm_s = "rep" if frm == "?" else re.sub(r"[^A-Za-z0-9_-]", "_", frm)
        to_s = "rep" if to == "?" else re.sub(r"[^A-Za-z0-9_-]", "_", to)
        name = "{:03d}-{}-{}.json".format(self.n, frm_s, to_s)
        path = os.path.join(self.out_dir, name)
        with open(path, "w", encoding="utf-8") as f:
            json.dump(doc, f, ensure_ascii=False, indent=1)

        b = brief(doc)
        self.rows.append((self.n, t_ms, frm, to, b))
        self.items.append((name, doc, frm, to))

        h = hashlib.md5(json.dumps(doc, sort_keys=True).encode()).hexdigest()[:8]
        dup = self.seen_hash.get(h)
        self.seen_hash[h] = name

        line = "[{}/{:03d}] {:<6}->{:<13} {}".format(
            datetime.now().strftime("%H:%M:%S"), self.n, frm, to, fmt_brief(b))
        if dup:
            line += "  (= {} 内容相同)".format(dup)
        print(line, flush=True)

        # PAUSE 帧立刻做 diff，现场就能看出是哪个字段在说话
        if "PAUSE" in to and self.last_nonpause is not None:
            diffs = diff_fields(self.last_nonpause, doc)
            print("        ↳ 与暂停前最后一帧相比，变化的字段 {} 个：".format(len(diffs)), flush=True)
            for k, ov, nv in diffs[:12]:
                print("          {:<38} {} → {}".format(k, short(ov, 24), short(nv, 40)), flush=True)
            print("        ↳ 初步判断：{}".format(verdict(doc, self.last_nonpause)), flush=True)

        if "PAUSE" not in to:
            self.last_nonpause = doc
        return name

    def write_summary(self, extra=""):
        path = os.path.join(self.out_dir, "summary.md")
        with open(path, "w", encoding="utf-8") as f:
            f.write("# PAUSE 抓包结果\n\n")
            f.write("生成时间：{}\n\n".format(datetime.now().strftime("%Y-%m-%d %H:%M:%S")))
            if extra:
                f.write(extra + "\n\n")

            f.write("## 时间线\n\n")
            f.write("| # | 秒 | 跳变 | gcode_state | 进度 | 层 | stage | sub | print_error | hms |\n")
            f.write("|---|---|---|---|---|---|---|---|---|---|\n")
            for n, t_ms, frm, to, b in self.rows:
                f.write("| {} | {:.0f} | {} → {} | {} | {}% | {} | {} | {} | {} | {} |\n".format(
                    n, (t_ms or 0) / 1000.0, frm, to, b["state"], b["pct"],
                    b["layer"], b["stage"], b["sub"], b["err"], b["hms"]))

            pause = [(nm, d, frm, to) for nm, d, frm, to in self.items if "PAUSE" in to]
            if not pause:
                f.write("\n## 没有抓到 PAUSE\n\n"
                        "可能的原因：\n\n"
                        "1. 这一次没按暂停（最常见）\n"
                        "2. 按了但状态没变——`gcode_state` 没变成 `PAUSE`，"
                        "说明打印机不接受暂停指令（比如任务刚结束）\n"
                        "3. 抓包没开：串口发 `k` 应该回 `[CMD] 跳变抓包: 开`\n")
            else:
                name, doc, frm, to = pause[0]
                p = doc.get("print") or {}
                f.write("\n## 第一帧 PAUSE：{} → {}\n\n".format(frm, to))
                f.write("原始报文：`{}`\n\n".format(name))
                f.write("| 字段 | 值 |\n|---|---|\n")
                for k in SUSPECT_KEYS:
                    if k in p:
                        f.write("| `print.{}` | `{}` |\n".format(k, short(p[k], 200)))
                f.write("\n### 与暂停前最后一帧的差异\n\n")
                diffs = diff_fields(self.last_nonpause or {}, doc, limit=200)
                if diffs:
                    f.write("| 字段 | 暂停前 | 暂停后 |\n|---|---|---|\n")
                    for k, ov, nv in diffs:
                        f.write("| `{}` | `{}` | `{}` |\n".format(k, short(ov, 40), short(nv, 40)))
                else:
                    f.write("（无差异——说明暂停信号不在这些字段里，"
                            "需要看 `hms` 之外的专有字段）\n")
                f.write("\n### 结论（脚本推断，需人工确认）\n\n")
                f.write("{}\n".format(verdict(doc, self.last_nonpause)))

            f.write("\n## 下一步\n\n"
                    "- 如果 `hms` 非空：把 `hms[0]` 的结构贴进设计文档 §4，"
                    "`parser.cpp` 里就能把告警码翻成人话\n"
                    "- 如果 `print_error` 非 0：记下这个值，它是「机器自停」最可靠的判据\n"
                    "- 如果两者都空：说明用户暂停和机器自停**报文里没有区别**，"
                    "得换思路（比如靠 `mc_print_sub_stage` 或干脆不区分）\n")
        print("\n[summary] -> {}".format(path), flush=True)


def handle_block(rec, doc, frm, to, t_ms):
    rec.save(doc, frm, to, t_ms)


def feed(rec, buf, verbose_warn=True):
    """从字节缓冲里把完整的抓包块抠出来，返回剩余缓冲"""
    while True:
        m = CAP_RE.search(buf)
        m2 = REP_RE.search(buf)
        if m and (not m2 or m.start() <= m2.start()):
            hdr_end, is_cap = m.end(), True
            m_use = m
        elif m2:
            hdr_end, is_cap = m2.end(), False
            m_use = m2
        else:
            if len(buf) > 65536:      # 防止没抓到头时缓冲无限涨
                del buf[:-16384]
            return buf

        e = buf.find(END_TAG, hdr_end)
        if e < 0:
            return buf            # 报文还没收完

        raw = bytes(buf[hdr_end:e]).strip(b"\r\n")
        if is_cap:
            frm = m_use.group(2).decode("ascii", "replace")
            to = m_use.group(3).decode("ascii", "replace")
            t_ms = int(m_use.group(4))
        else:
            frm, to, t_ms = "?", "?", 0

        # 报文前面零散的调试行回显一下，方便对照
        head = bytes(buf[:m_use.start()]).decode("utf-8", "replace")
        for ln in head.splitlines():
            ln = ln.strip()
            if ln:
                print("  " + ln, flush=True)

        try:
            doc = json.loads(raw.decode("utf-8", "replace"))
        except Exception as ex:
            if verbose_warn:
                print("  [warn] 这条不是合法 JSON（{}），跳过；前 80 字节：{}".format(
                    ex, raw[:80]), flush=True)
            doc = None

        if doc is not None:
            handle_block(rec, doc, frm, to, t_ms)

        buf = buf[e + len(END_TAG):]


def enable_capture(ser):
    """
    发 k 打开抓包，并**确认回显**。k 是 toggle，如果上一次没关掉，
    第一次按下去反而是关闭，所以要重试到看见"开"为止。
    """
    for attempt in range(3):
        ser.write(b"k")
        ser.flush()
        time.sleep(0.7)
        resp = ser.read(8192).decode("utf-8", "replace")
        for ln in resp.splitlines():
            if ln.strip():
                print("  " + ln.strip(), flush=True)
        if "跳变抓包: 开" in resp:
            return True
        print("  （第 {} 次没确认到开启，再按一次）".format(attempt + 1), flush=True)
    return False


def run_live(rec, port, minutes, baud):
    try:
        import serial
    except ImportError:
        sys.exit("缺少 pyserial：python -m pip install pyserial")

    ser = serial.Serial(port, baud, timeout=0.2)
    print("[open] {} {} 8N1".format(port, baud), flush=True)

    # 坑：pyserial 打开端口时默认把 DTR/RTS 都拉高，CH343 上这等于把 EN
    # 拉低——板子被按在复位态，串口一个字节都读不到（表现为"打开了但没输出"）。
    # 先释放 DTR，再用 RTS 打一个 150ms 的复位脉冲，就是 Arduino 的自动复位时序。
    try:
        ser.dtr = False
        ser.rts = True
        time.sleep(0.15)
        ser.rts = False
    except Exception as ex:
        print("[warn] 手动复位失败（{}），直接读".format(ex), flush=True)

    print("[wait] 等板子启动…", flush=True)
    t0 = time.time()
    ready = False
    while time.time() - t0 < 15:
        chunk = ser.read(4096)
        if chunk:
            txt = chunk.decode("utf-8", "replace")
            if "监控屏" in txt or "[alive]" in txt:
                ready = True
                break
    print("[ok] 板子已启动" if ready else "[warn] 15 秒没等到启动日志，继续", flush=True)
    time.sleep(2.0)          # 让启动日志吐完，否则会和后面命令的回显抢缓冲区
    ser.reset_input_buffer()

    if not enable_capture(ser):
        print("[warn] 没能确认抓包已开。检查：固件是 M3 之后带 k 命令的吗？"
              "串口是不是被 VSCode 串口监视器占着？", flush=True)
    ser.write(b"p")      # 基线
    ser.flush()
    print("[go] 抓包已开，去打印机上打个模型，打到一半按暂停。Ctrl+C 结束。", flush=True)

    t_end = time.time() + minutes * 60 if minutes > 0 else 1e18
    buf = bytearray()
    hit = False
    try:
        while time.time() < t_end:
            chunk = ser.read(4096)
            if not chunk:
                continue
            txt = chunk.decode("utf-8", "replace")
            # 板子中途被复位（插拔 USB、看门狗）会把"抓包开"这个标志清掉，
            # 而这时往往正是你在打打印机旁边忙的时候——所以看到启动横幅就自动重开。
            if "监控屏 ·" in txt or "ESP-ROM:esp32s3" in txt:
                print("\n[rearm] 板子好像复位了，重新打开抓包…", flush=True)
                time.sleep(3.0)
                if enable_capture(ser):
                    ser.write(b"p")
                    ser.flush()
            buf.extend(chunk)
            buf = feed(rec, buf)
            if not hit and any("PAUSE" in to for _, _, _, to in rec.items):
                hit = True
                print("\n[hit] 抓到 PAUSE 了。建议再等 10 秒让后续报文补上来，"
                      "然后 Ctrl+C。\n", flush=True)
    except KeyboardInterrupt:
        print("\n[stop] 手动中断", flush=True)
    finally:
        # 收工要把抓包关掉：留着的话板子会一直往串口灌报文，
        # 8.6 KB 一条、115200 下要写 0.75 秒，没人读就白白卡 loop
        try:
            ser.write(b"k")
            ser.flush()
            time.sleep(0.3)
            tail = ser.read(4096).decode("utf-8", "replace")
            if "跳变抓包: 关" in tail:
                print("[close] 抓包已关闭", flush=True)
        except Exception:
            pass
        ser.close()
    return "串口：{} @ {}，抓了 {:.0f} 分钟".format(port, baud, minutes)


def run_replay(rec, path):
    print("[replay] {}".format(path), flush=True)
    with open(path, "rb") as f:
        buf = bytearray(f.read())
    feed(rec, buf)
    return "重放：`{}`".format(os.path.basename(path))


def main():
    ap = argparse.ArgumentParser(
        description="抓 PAUSE 报文并做字段 diff",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="例：python tools/capture_pause.py COM3 --minutes 20\n"
               "    python tools/capture_pause.py --replay dump/serial.log")
    ap.add_argument("port", nargs="?", default="COM3", help="串口，默认 COM3")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--minutes", type=float, default=30,
                    help="最多等多少分钟，0 = 一直等（默认 30）")
    ap.add_argument("--replay", metavar="LOG",
                    help="不解串口，直接重放一份带 BEGIN_CAP 的日志")
    ap.add_argument("--out", help="输出目录，默认 dump/pause-<时间>")
    args = ap.parse_args()

    out_dir = args.out or os.path.join(
        ROOT, "dump", "pause-" + datetime.now().strftime("%Y%m%d-%H%M"))
    rec = Recorder(out_dir)

    if args.replay:
        extra = run_replay(rec, args.replay)
    else:
        extra = run_live(rec, args.port, args.minutes, args.baud)

    rec.write_summary(extra)

    print("\n==== 结果 ====")
    print("目录：{}".format(out_dir))
    print("抓到 {} 条".format(rec.n))
    states = [to for _, _, _, to in rec.items]
    print("状态序列：{}".format(" → ".join(states) if states else "（空）"))
    if not states:
        print("一条都没抓到 —— 先确认板子里是带 k 命令的固件，"
              "再确认串口没被 VSCode 的监视器占着。")
    sys.exit(0 if rec.n else 2)


if __name__ == "__main__":
    main()
