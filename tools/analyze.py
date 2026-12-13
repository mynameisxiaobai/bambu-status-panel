#!/usr/bin/env python3
"""
打印中报文分析 v2 —— 区分「状态快照」与「指令回执」

Bambu 的 device/{SN}/report 主题混着三类消息：
  1. 状态快照   {"print":{"gcode_state":...}}   约 8.6KB，每秒一条
  2. 指令回执   {"print":{"command":"gcode_line",...}}  100~300B，事件触发
  3. 系统回执   {"system":{"command":"ledctrl",...}}

用法：
    python tools/analyze.py            # 概览
    python tools/analyze.py -v         # 带温度曲线
"""

import glob
import json
import os
import sys

DUMP = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "dump")

WATCH = [
    ("gcode_state",                "状态"),
    ("mc_print_stage",             "阶段码"),
    ("job.cur_stage.state",        "job阶段"),
    ("mc_percent",                 "进度%"),
    ("mc_remaining_time",          "剩余分"),
    ("remain_time",                "remain"),
    ("layer_num",                  "层"),
    ("total_layer_num",            "总层"),
    ("3D.layer_num",               "3D层"),
    ("subtask_name",               "文件名"),
    ("nozzle_temper",              "喷1℃"),
    ("nozzle_target_temper",       "喷1目标"),
    ("bed_temper",                 "热床℃"),
    ("bed_target_temper",          "热床目标"),
    ("device.extruder.info[0].temp", "ex0打包"),
    ("device.extruder.info[1].temp", "ex1打包"),
    ("device.ctc.info.temp",       "腔温℃"),
    ("wifi_signal",                "打印WiFi"),
    ("print_error",                "错误码"),
    ("gcode_file_prepare_percent", "文件就绪%"),
]

# 这些字段是 int32 位打包：低 16 位 = 当前温度，高 16 位 = 目标温度
PACKED = {"ex0打包", "ex1打包"}


def unpack_temp(v):
    """int32 打包温度 -> '当前/目标'"""
    if not isinstance(v, int):
        return v
    return f"{v & 0xFFFF}/{v >> 16}"


def dig(obj, path):
    cur = obj
    for seg in path.split("."):
        if cur is None:
            return None
        if "[" in seg:
            name, idx = seg.split("[")
            cur = cur.get(name) if isinstance(cur, dict) else None
            if isinstance(cur, list) and len(cur) > int(idx.rstrip("]")):
                cur = cur[int(idx.rstrip("]"))]
            else:
                return None
        else:
            cur = cur.get(seg) if isinstance(cur, dict) else None
    return cur


def main():
    verbose = "-v" in sys.argv
    # 可选参数：子目录名，如 analyze.py round1
    sub = [a for a in sys.argv[1:] if not a.startswith("-")]
    base = os.path.join(DUMP, sub[0]) if sub else DUMP
    files = sorted(glob.glob(os.path.join(base, "report-*.json")))
    if not files:
        sys.exit(f"{base} 里没有 report-*.json")

    snaps, receipts = [], []
    for f in files:
        try:
            with open(f, "r", encoding="utf-8", errors="replace") as fh:
                data = json.load(fh)
        except Exception:
            continue
        p = data.get("print") or {}
        name = os.path.basename(f)
        if "gcode_state" in p or "mc_percent" in p:
            snaps.append((name, p))
        else:
            cmd = p.get("command") or (data.get("system") or {}).get("command") or "?"
            receipts.append((name, cmd, p.get("result", (data.get("system") or {}).get("result", ""))))

    print(f"\n报文总数 {len(files)}  →  状态快照 {len(snaps)} 条，指令回执 {len(receipts)} 条")

    if receipts:
        print("\n=== 指令回执（解析时必须跳过，否则界面会闪空）===")
        agg = {}
        for _, cmd, res in receipts:
            agg[f"{cmd} / {res}"] = agg.get(f"{cmd} / {res}", 0) + 1
        for k, v in sorted(agg.items(), key=lambda x: -x[1]):
            print(f"  {v:>3} 次   {k}")

    if not snaps:
        sys.exit("没有状态快照")

    # ---- 关键字段时间序列（只打变化点）----
    print("\n=== 关键字段变化（基于快照）===")
    for path, label in WATCH:
        seq = [(n, dig(p, path)) for n, p in snaps]
        if label in PACKED:
            seq = [(n, unpack_temp(v)) for n, v in seq]
        vals = [v for _, v in seq]
        if len(set(map(str, vals))) <= 1:
            print(f"  {label:<10} 恒为 {vals[0]!r}")
            continue
        print(f"\n  {label}（{path}）:")
        prev = object()
        for n, v in seq:
            if v != prev:
                print(f"    {n:<18} {v!r}")
                prev = v

    # ---- 温度曲线 ----
    if verbose:
        print("\n=== 温度曲线（喷1 / 喷1目标 / 热床 / ex0 / ex1 / 腔温）===")
        print("  （ex0/ex1 为解包后的 当前/目标）")
        step = max(1, len(snaps) // 20)
        for n, p in snaps[::step]:
            print(f"  {n:<18}"
                  f"{dig(p,'nozzle_temper')!s:>7}"
                  f"{dig(p,'nozzle_target_temper')!s:>7}"
                  f"{dig(p,'bed_temper')!s:>7}"
                  f"{unpack_temp(dig(p,'device.extruder.info[0].temp'))!s:>12}"
                  f"{unpack_temp(dig(p,'device.extruder.info[1].temp'))!s:>12}"
                  f"{dig(p,'device.ctc.info.temp')!s:>6}"
                  f"   层 {dig(p,'layer_num')}/{dig(p,'total_layer_num')}"
                  f"  {dig(p,'mc_percent')}%")


if __name__ == "__main__":
    main()
