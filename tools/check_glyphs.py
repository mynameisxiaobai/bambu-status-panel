#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
静态检查：src/ 里所有会显示到屏上的字符串，每个非 ASCII 字符是否都在字库里。

为什么需要：
    字库是 GB2312 全集，但源码是 UTF-8。写出一个 GB2312 没有的字（生僻字、
    全角符号、emoji），屏上就是一个空心方框，而且只有跑到那个分支才看得见 ——
    失败页、告警页这类低频页面最容易漏。
    这个脚本把问题提前到编译前，不用烧板子。

用法：
    python tools/check_glyphs.py
退出码 0 = 全部有字形；1 = 有缺字（并列出文件、行号、字符）。
"""
import glob
import os
import re
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.join(ROOT, "data", "cjk20.bin")

# 只扫会显示到屏上的调用：txt / txtCenter / txtRight / drawClipped / snprintf 的字面量。
# 注释和 printf 的调试文本不用管（它们只走串口，不点阵渲染）。
SRC_GLOBS = ["src/*.cpp"]


def load_codes():
    with open(BIN, "rb") as f:
        magic, n = struct.unpack("<II", f.read(8))
        if magic != 0x324B4A43:
            sys.exit(f"字库 magic 不对：{magic:#x}")
        return set(struct.unpack(f"<{n}H", f.read(n * 2)))


def main():
    if not os.path.exists(BIN):
        sys.exit(f"找不到 {BIN}，先跑 tools/gen_cjk_font.py")

    codes = load_codes()
    print(f"字库 {len(codes)} 个码点")

    # 去掉注释，避免把注释里的中文当成显示文本
    block_comment = re.compile(r"/\*.*?\*/", re.S)
    line_comment = re.compile(r"//[^\n]*")

    problems = []
    total_chars = 0

    for pattern in SRC_GLOBS:
        for path in sorted(glob.glob(os.path.join(ROOT, pattern))):
            src = open(path, encoding="utf-8").read()
            stripped = line_comment.sub("", block_comment.sub("", src))
            for ln, line in enumerate(stripped.splitlines(), 1):
                # 串口日志只走 UART，不经过点阵字库，缺字也无所谓
                if "Serial." in line:
                    continue
                for lit in re.findall(r'"([^"\\]*(?:\\.[^"\\]*)*)"', line):
                    for ch in lit:
                        cp = ord(ch)
                        if cp < 0x20 or cp < 0x80:
                            continue
                        total_chars += 1
                        if cp not in codes:
                            problems.append((os.path.relpath(path, ROOT), ln, ch, cp))

    print(f"扫到 {total_chars} 个非 ASCII 显示字符")
    if not problems:
        print("全部有字形 ✓")
        return 0

    print(f"\n缺 {len(problems)} 处：")
    seen = set()
    for path, ln, ch, cp in problems:
        key = (path, ln, cp)
        if key in seen:
            continue
        seen.add(key)
        print(f"  {path}:{ln}  {ch!r}  U+{cp:04X}")
    print("\n补法：把字符换成 GB2312 里的等价字符，或在 gen_cjk_font.py 的 ALIAS 里加映射")
    return 1


if __name__ == "__main__":
    sys.exit(main())
