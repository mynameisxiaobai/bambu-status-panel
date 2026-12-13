#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
M5 稳定性测试 · 报告生成
====================================================
读 soak.py 落下的 CSV，出一份能直接贴进文档的结论 + 一张趋势图。

用法：
    python tools/soak_report.py                 # 读 .tmp/soak/
    python tools/soak_report.py --dir .tmp/soak --png docs/img/soak.png

判断标准（M5 的验收线）：
    · 连续运行 ≥ 72 小时，启动次数 == 1（除了起跑时那一次复位）
    · heap 回归斜率 |slope| < 0.2 KB/小时，且 min 没有台阶式下跌
    · 心跳最大间隔 < 10 秒（超过说明主循环被卡住过）
    · WiFi / MQTT 掉线次数 = 0（人为拔网线的时段除外）
"""

import argparse
import csv
import os
import sys
from datetime import datetime

try:
    from PIL import Image, ImageDraw
except ImportError:
    Image = None


def load(dirpath, name):
    path = os.path.join(dirpath, name)
    if not os.path.exists(path):
        return []
    with open(path, encoding="utf-8", newline="") as f:
        rows = list(csv.DictReader(f))
    for r in rows:
        try:
            r["_t"] = datetime.strptime(r["time"], "%Y-%m-%d %H:%M:%S")
        except Exception:
            r["_t"] = None
    return [r for r in rows if r["_t"]]


def num(v):
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


def slope_per_hour(rows, key):
    """最小二乘斜率。堆内存泄漏在曲线上是缓慢下滑，肉眼看不出来，只能算。"""
    pts = [(r["_t"].timestamp(), num(r[key])) for r in rows]
    pts = [(x, y) for x, y in pts if y is not None]
    if len(pts) < 3:
        return None
    n = len(pts)
    mx = sum(p[0] for p in pts) / n
    my = sum(p[1] for p in pts) / n
    den = sum((p[0] - mx) ** 2 for p in pts)
    if den == 0:
        return None
    return sum((p[0] - mx) * (p[1] - my) for p in pts) / den * 3600.0


def fmt_hms(sec):
    sec = int(sec)
    return "%dh %02dm" % (sec // 3600, sec % 3600 // 60)


def draw_chart(alive, boots, out_png):
    if not Image or not alive:
        return False
    W, H = 1180, 664
    ML, MR, MT = 72, 28, 36
    im = Image.new("RGB", (W, H), (255, 255, 255))
    d = ImageDraw.Draw(im)

    t0 = alive[0]["_t"].timestamp()
    t1 = alive[-1]["_t"].timestamp()
    span = max(t1 - t0, 1)

    def X(t):
        return ML + (t - t0) / span * (W - ML - MR)

    # ---- 面板 A：堆内存 ----
    a_top, a_bot = MT + 10, 360
    vals = [num(r["heap_kb"]) for r in alive if num(r["heap_kb"]) is not None]
    mins = [num(r["min_kb"]) for r in alive if num(r["min_kb"]) is not None]
    allv = vals + mins
    if not allv:
        return False
    lo, hi = min(allv), max(allv)
    pad = max(4, (hi - lo) * 0.15)
    lo, hi = lo - pad, hi + pad

    def YA(v):
        return a_bot - (v - lo) / (hi - lo) * (a_bot - a_top)

    for i in range(5):
        y = a_top + (a_bot - a_top) * i / 4
        v = hi - (hi - lo) * i / 4
        d.line([(ML, y), (W - MR, y)], fill=(228, 232, 238))
        d.text((8, y - 5), "%d KB" % v, fill=(110, 120, 132))
    d.text((ML, MT - 22), "free heap (blue = current, orange = min since boot)",
           fill=(40, 46, 56))

    # ---- 面板 B：累计报文数 ----
    b_top, b_bot = 420, 596
    reps = [num(r["reports"]) for r in alive if num(r["reports"]) is not None]
    rmax = max(reps) if reps else 1
    rmax = max(rmax, 1)

    def YB(v):
        return b_bot - v / rmax * (b_bot - b_top)

    for i in range(3):
        y = b_top + (b_bot - b_top) * i / 2
        v = rmax - rmax * i / 2
        d.line([(ML, y), (W - MR, y)], fill=(228, 232, 238))
        d.text((8, y - 5), "%d" % v, fill=(110, 120, 132))
    d.text((ML, b_top - 22), "messages received (flat = no data from printer)",
           fill=(40, 46, 56))

    # ---- 数据线 ----
    def plot(rows, key, ya, color, width=1):
        pts = []
        for r in rows:
            v = num(r[key])
            if v is None:
                continue
            pts.append((X(r["_t"].timestamp()), ya(v)))
        if len(pts) > 1:
            d.line(pts, fill=color, width=width, joint="curve")

    plot(alive, "heap_kb", YA, (40, 105, 190), 1)
    if mins:
        plot(alive, "min_kb", YA, (230, 140, 40), 2)
    plot(alive, "reports", YB, (30, 150, 100), 2)

    # ---- 重启标记 ----
    for b in boots:
        t = b["_t"].timestamp()
        if t0 <= t <= t1:
            x = X(t)
            for y in range(MT, b_bot, 6):
                d.line([(x, y), (x, y + 3)], fill=(220, 60, 60))

    # ---- 时间轴 ----
    # 标签按"至少隔 92px 才放一个"筛选：短时段（试跑几分钟）下 5 个刻度会叠字，
    # 72 小时的正式图每格 14 小时，全都放得下。
    last_x = -999
    for i in range(5):
        t = t0 + span * i / 4
        x = X(t)
        d.line([(x, MT), (x, b_bot)], fill=(242, 244, 248))
        if x - last_x >= 92 or i == 4:
            lbl = datetime.fromtimestamp(t).strftime("%m-%d %H:%M")
            d.text((min(x - 28, W - MR - 56), b_bot + 10), lbl, fill=(110, 120, 132))
            last_x = x

    d.text((ML, H - 16), "M5 soak test · %s → %s · %d samples" %
           (alive[0]["_t"].strftime("%m-%d %H:%M"),
            alive[-1]["_t"].strftime("%m-%d %H:%M"), len(alive)),
           fill=(90, 98, 110))

    im.save(out_png)
    return True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dir", default=".tmp/soak")
    ap.add_argument("--png", default=None, help="输出趋势图路径")
    ap.add_argument("--md", default=None, help="输出 Markdown 摘要路径")
    args = ap.parse_args()

    if not os.path.isdir(args.dir):
        sys.exit("找不到目录 %s —— 先跑 tools/soak.py" % args.dir)

    alive = load(args.dir, "alive.csv")
    boots = load(args.dir, "boot.csv")
    draws = load(args.dir, "draw.csv")
    if not alive:
        sys.exit("alive.csv 里没有数据")

    dur = alive[-1]["_t"].timestamp() - alive[0]["_t"].timestamp()
    # 采样节奏不一样：串口记录器是 2 秒一条，芯片离线记录是 30 秒一条。
    # 断档阈值按实际节奏自适应（取中位间隔的 3 倍，最少 10 秒），
    # 否则拿 10 秒去卡 30 秒的离线数据，会把每一条都判成断档。
    steps = sorted(b["_t"].timestamp() - a["_t"].timestamp()
                   for a, b in zip(alive, alive[1:]))
    base = steps[len(steps) // 2] if steps else 0.0
    gap_thr = max(10.0, base * 3)
    gaps = []
    for a, b in zip(alive, alive[1:]):
        g = b["_t"].timestamp() - a["_t"].timestamp()
        if g > gap_thr:
            gaps.append((a["_t"], b["_t"], g))
    max_gap = max((b["_t"].timestamp() - a["_t"].timestamp()
                   for a, b in zip(alive, alive[1:])), default=0.0)

    # 预热期不算斜率：开机头 10 分钟 TLS 缓冲、JSON 文档、字体缓存陆续分配，
    # heap 会先降后升，把这段算进去会得出"在涨"的假结论。
    warm = alive[0]["_t"].timestamp() + 600
    body = [r for r in alive if r["_t"].timestamp() >= warm]

    heap_first = num(alive[0]["heap_kb"])
    heap_last = num(alive[-1]["heap_kb"])
    heap_min = min(num(r["heap_kb"]) for r in alive if num(r["heap_kb"]) is not None)
    mink_min = min((num(r["min_kb"]) for r in alive if num(r["min_kb"]) is not None),
                   default=None)
    sl_all = slope_per_hour(body, "heap_kb") if len(body) > 10 else None
    # 最近 24 小时单独算一次：整段斜率会被中段的偶发事件抹平
    cut = alive[-1]["_t"].timestamp() - 24 * 3600
    tail = [r for r in alive if r["_t"].timestamp() >= cut]
    sl_tail = slope_per_hour(tail, "heap_kb") if len(tail) > 10 else None

    wdrop = max((num(r["wdrop"]) or 0) for r in alive)
    mdrop = max((num(r["mdrop"]) or 0) for r in alive)
    # 串口 Z 清空时固件会补写一行 B（uptime 已经是几百上千秒），那不是重启，
    # 导出时被标成 CLEAR(Z)。混进来会让"启动次数"永远比真实值多 1 ——
    # 真实起跑（--reset-chip）恰好是"先清空、再复位"，必然踩到。
    real_boots = [b for b in boots if (b.get("reason") or "").strip() != "CLEAR(Z)"]
    boots_n = len(real_boots)
    age_max = max((num(r["age_ms"]) or 0) for r in alive) / 1000.0

    draw_avg = None
    if draws:
        ds = [num(r["ms"]) for r in draws if num(r["ms"]) is not None]
        if ds:
            draw_avg = (sum(ds) / len(ds), max(ds), len(ds))

    L = []
    L.append("## M5 稳定性测试结果\n")
    L.append("| 项目 | 结果 | 判据 | 判定 |")
    L.append("|---|---|---|---|")
    L.append("| 连续运行 | **%s** | ≥ 72h | %s |" %
             (fmt_hms(dur), "✅" if dur >= 71.5 * 3600 else "⏳ 未满"))
    L.append("| 启动次数 | **%d** | 1（起跑那次复位） | %s |" %
             (boots_n, "✅" if boots_n <= 1 else "❌ 有重启"))
    L.append("| heap 首尾 | %d → %d KB | — | — |" % (heap_first, heap_last))
    if sl_all is None:
        L.append("| heap 全程斜率 | 预热期数据不足 | \\|slope\\| < 0.2 | ⏳ |")
    else:
        L.append("| heap 全程斜率 | **%+.2f KB/h** | \\|slope\\| < 0.2 | %s |" %
                 (sl_all, "✅" if abs(sl_all) < 0.2 else "❌"))
    if sl_tail is not None and dur > 30 * 3600:
        L.append("| heap 近 24h 斜率 | %+.2f KB/h | \\|slope\\| < 0.2 | %s |" %
                 (sl_tail, "✅" if abs(sl_tail) < 0.2 else "❌"))
    L.append("| heap 最低 | %d KB%s | 不触底 | %s |" %
             (heap_min, "" if mink_min is None else "（min 记录 %d KB）" % mink_min,
              "✅" if heap_min > 60 else "❌"))
    L.append("| 心跳最大间隔 | %.1f s | < %.0fs | %s |" %
             (max_gap, gap_thr, "✅" if max_gap < gap_thr else "⚠️ 有卡顿"))
    L.append("| WiFi 掉线 | **%d 次** | 0 | %s |" % (wdrop, "✅" if wdrop == 0 else "⚠️"))
    L.append("| MQTT 掉线 | **%d 次** | 0 | %s |" % (mdrop, "✅" if mdrop == 0 else "⚠️"))
    L.append("| 报文最大 age | %.1f s | 打印中应 < 5s | 信息 |" % age_max)
    if draw_avg:
        L.append("| 单帧绘制 | 均 %.1f ms / 峰 %d ms（%d 帧） | 波动应稳定 | 信息 |" %
                 (draw_avg[0], draw_avg[1], draw_avg[2]))
    L.append("")

    if gaps:
        L.append("### 心跳中断（> %.0f 秒，按时间排序）\n" % gap_thr)
        L.append("| 起 | 止 | 断档 |")
        L.append("|---|---|---|")
        for a, b, g in gaps[:20]:
            L.append("| %s | %s | %.0f s |" % (a.strftime("%m-%d %H:%M:%S"),
                                               b.strftime("%m-%d %H:%M:%S"), g))
        if len(gaps) > 20:
            L.append("\n> 共 %d 处，只列前 20。" % len(gaps))
        L.append("")

    if boots:
        L.append("### 重启记录\n")
        L.append("| 时间 | 复位原因 | 累计启动 |")
        L.append("|---|---|---|")
        for b in boots:
            L.append("| %s | `%s` | %s |" % (b["time"], b["reason"], b["boot_count"]))
        L.append("")

    out = "\n".join(L)
    print(out)
    if args.md:
        with open(args.md, "w", encoding="utf-8") as f:
            f.write(out + "\n")
        print("\n已写入 %s" % args.md)
    if args.png:
        ok = draw_chart(alive, boots, args.png)
        print("趋势图 %s" % ("已保存 " + args.png if ok else "跳过（没装 PIL 或没数据）"))


if __name__ == "__main__":
    main()
