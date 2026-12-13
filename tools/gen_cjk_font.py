#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
生成 ESP32 用的 20px 中文点阵字库（4bpp 抗锯齿），ASCII 一并收进去。

字符集 = GB2312 全集（符号区 + 一级汉字 3755 + 二级汉字 3008）+ ASCII 0x20..0x7E
排序   = 按 Unicode 码点升序（避免在固件里做 UTF-16 -> GB2312 转换）

为什么 ASCII 也要进来：
    TFT_eSPI 内置的 Font2 是 16px，中文字库放到 20px 后，同一行里
    "剩余 1:27" 的汉字和数字会一个高一个矮，看起来像两个字体拼的。
    SimHei 的 ASCII 在 20px 下**等宽 10px**（正好半个汉字），
    所以直接钉成 10×20 的半角格，跟汉字天然对齐。

输出文件布局（小端）：
    offset 0        : uint32 magic  'CJK2' = 0x324B4A43
    offset 4        : uint32 count  N
    offset 8        : uint16 code[N]           Unicode 码点，升序
    offset 8+2N     : uint8  bmp[N*230]        每字 20x23，4bpp，高nibble=左像素
    offset 8+2N+230N: uint8  asc[95*115]       0x20..0x7E 每字 10x23，4bpp

为什么是 4bpp：
    TFT_eSPI 的 pushImage(..., bpp8=false, cmap) 是唯一支持自定义调色板的分支，
    可以按 前景/背景 实时生成 16 级灰阶，实现抗锯齿。8bpp 走 RGB332 固定色会偏色。

用法：
    python tools/gen_cjk_font.py                # 输出 data/cjk20.bin
    python tools/gen_cjk_font.py --preview      # 额外输出预览 PNG
"""
import os
import sys
import struct

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:
    sys.exit("需要 Pillow: python -m pip install pillow")

# ---------------------------------------------------------------- 配置
FONT_PATH = r"C:\Windows\Fonts\simhei.ttf"   # 黑体：屏幕点阵下笔画最实
FONT_SIZE = 20

# 格子高度 23 而不是 20：
#   字体按 ascender 基线渲染后，实测汉字墨迹纵向跨 1..21 行，ASCII 的 g/_ 到 21、
#   全角ｇ到 22。20 行会切掉下缘。23 是"刚好装得下且不浪费"的值。
#   （早期版本用 anchor="lt" —— 那是按**每个字自己的墨迹盒顶端**对齐，
#    结果横杠、下划线、引号这些矮字被顶到行首，整行看起来是乱码。）
GW, GH = 20, 23          # 汉字格
AW, AH = 10, 23          # ASCII 半角格（SimHei 20px 下 ASCII 等宽 10px）
GBYTES = GW * GH // 2    # 230 字节
ABYTES = AW * AH // 2    # 115 字节
INK_TOP = 1              # 典型墨迹顶部相对格子顶的偏移，固件里同名常量要一致
ASC_LO, ASC_HI = 0x20, 0x7E
ASC_N = ASC_HI - ASC_LO + 1

# 码点替换表：值写"用哪个字符去渲染"。
# GB2312 里有些符号解出来的码点，SimHei 根本没有字形（渲染成豆腐块）：
#   A1A4 → U+30FB（片假名中点）、• U+2022 都是豆腐；真正的中点是 U+00B7。
# 反过来 U+2014（破折号）字体有字形，但 GB2312 只给了 U+2015。
# 所以这里按"能画出来"重新指向，别让屏上出现空心方框。
ALIAS = {
    0x00B7: "\u00b7",   # · 真正的中点
    0x30FB: "\u00b7",   # 片假名中点 → 借用中点字形（否则是豆腐）
    0x2022: "\u00b7",   # • 项目符号 → 同上
    0x2014: "\u2014",   # — 破折号（字体有自己的字形）
}

MAGIC = 0x324B4A43       # 'CJK2'

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_BIN = os.path.join(ROOT, "data", "cjk20.bin")
OUT_PNG = os.path.join(ROOT, "docs", "img", "cjk20-preview.png")


def gb2312_charset():
    """收集 GB2312 全部可解码字符（符号区 + 一级 + 二级汉字）。"""
    chars = []
    # 符号区 0xA1A1-0xA9FE，一级汉字 0xB0A1-0xD7FE，二级汉字 0xD8A1-0xF7FE
    for hi in range(0xA1, 0xF8):
        for lo in range(0xA1, 0xFF):
            try:
                ch = bytes((hi, lo)).decode("gb2312")
            except UnicodeDecodeError:
                continue
            chars.append(ch)
    return chars


def render_glyph(font, ch, w, h):
    """把一个字渲染成 w×h 的 4bpp 位图（高位 nibble = 左像素）。"""
    img = Image.new("L", (w, h), 0)
    d = ImageDraw.Draw(img)
    # 默认 anchor（= ascender 基线左上）：所有字共用一条基线，
    # 数字、横杠、下划线、引号才会落在该在的高度上。
    # 千万不要用 anchor="lt" —— 那是按每个字自己的墨迹盒对齐。
    d.text((0, 0), ch, font=font, fill=255)

    px = img.load()
    out = bytearray(w * h // 2)
    for y in range(h):
        for x in range(0, w, 2):
            a = px[x, y] * 15 // 255          # 左像素 -> 高 nibble
            b = px[x + 1, y] * 15 // 255      # 右像素 -> 低 nibble
            out[y * (w // 2) + x // 2] = (a << 4) | b
    return bytes(out)


def main():
    if not os.path.exists(FONT_PATH):
        sys.exit(f"找不到字体：{FONT_PATH}")

    font = ImageFont.truetype(FONT_PATH, FONT_SIZE)

    # ---- ASCII 宽度自检：全部必须 ≤ 10px，否则半角格会切掉笔画 ----
    widths = {round(font.getlength(chr(c))) for c in range(ASC_LO, ASC_HI + 1)}
    if max(widths) > AW:
        sys.exit(f"ASCII 宽度超出 {AW}px：{sorted(widths)}，需调整 AW")

    chars = gb2312_charset()
    print(f"字符集：{len(chars)} 个字符")

    items = dict({ord(c): c for c in chars})

    # 按替换表改写码点 -> 字符（允许覆盖，覆盖掉字形缺失的那些）
    for dst, ch in ALIAS.items():
        if dst in items:
            print(f"  改指 {dst:#06x}: {items[dst]!r} -> {ch!r}")
        items[dst] = ch

    items = sorted(items.items())
    n = len(items)
    print(f"去重后：{n} 个码点")

    # 豆腐块检测：拿私用区码点渲染一次当模板，凡是和它一模一样的都是缺字
    tofu = render_glyph(font, "\ue000", GW, GH)
    tofu_cps = []

    codes = bytearray()
    bitmaps = bytearray()
    for i, (cp, ch) in enumerate(items):
        codes += struct.pack("<H", cp)
        g = render_glyph(font, ch, GW, GH)
        if g == tofu:
            tofu_cps.append(cp)
        bitmaps += g
        if (i + 1) % 1000 == 0:
            print(f"  渲染汉字 {i + 1}/{n}")

    print(f"  渲染 ASCII {ASC_N} 个")
    ascii_bmp = bytearray()
    for cp in range(ASC_LO, ASC_HI + 1):
        ascii_bmp += render_glyph(font, chr(cp), AW, AH)

    os.makedirs(os.path.dirname(OUT_BIN), exist_ok=True)
    with open(OUT_BIN, "wb") as f:
        f.write(struct.pack("<II", MAGIC, n))
        f.write(codes)
        f.write(bitmaps)
        f.write(ascii_bmp)

    # 豆腐块统计：37 个制表符 + 少数符号在 SimHei 里没有字形，属正常；
    # 但如果这个数字突然变大，说明源码/字库里有没预料到的字。
    if tofu_cps:
        print(f"  无字形（豆腐块）{len(tofu_cps)} 个：" +
              ", ".join(f"U+{c:04X}" for c in tofu_cps[:12]) +
              (" …" if len(tofu_cps) > 12 else ""))

    size = os.path.getsize(OUT_BIN)
    print(f"已写入 {OUT_BIN}")
    print(f"  索引表 {n * 2 / 1024:.1f} KB + 汉字位图 {n * GBYTES / 1024:.1f} KB "
          f"+ ASCII {ASC_N * ABYTES / 1024:.1f} KB")
    print(f"  合计 {size / 1024:.0f} KB ({size / 1048576:.2f} MB)")

    if "--preview" in sys.argv:
        make_preview()


def make_preview():
    """把常用字符拼成一张放大预览图，用来肉眼检查字形质量。"""
    sample = "打印机状态喷嘴热床腔温进度剩余时间层完成失败暂停恢复停止"
    sample += "耗材余量温度准备中已取消错误网络连接请检查设备"
    sample += " PLA 92% 1:27 0500"

    scale = 5
    cols = 20
    pad = 2
    cw = GW * scale + pad
    chh = GH * scale + pad

    # 直接从已生成数据里读，保证预览 == 固件里的实际位图
    with open(OUT_BIN, "rb") as f:
        magic, n = struct.unpack("<II", f.read(8))
        codes = struct.unpack(f"<{n}H", f.read(n * 2))
        bmp = f.read(n * GBYTES)
        asc = f.read(ASC_N * ABYTES)

    code_idx = {c: i for i, c in enumerate(codes)}
    rows = (len(sample) + cols - 1) // cols
    img = Image.new("RGB", (cols * cw + pad, rows * chh + pad), (21, 25, 31))
    d = ImageDraw.Draw(img)

    for k, ch in enumerate(sample):
        cp = ord(ch)
        cx = pad + (k % cols) * cw
        cy = pad + (k // cols) * chh

        if ASC_LO <= cp <= ASC_HI:
            base = (cp - ASC_LO) * ABYTES
            gw, gh, src, stride = AW, AH, asc, AW // 2
        else:
            i = code_idx.get(cp)
            if i is None:
                continue
            base = i * GBYTES
            gw, gh, src, stride = GW, GH, bmp, GW // 2

        for y in range(gh):
            for x in range(gw):
                byte = src[base + y * stride + x // 2]
                v = (byte >> 4) if x % 2 == 0 else (byte & 0x0F)
                if v == 0:
                    continue
                # 绿色前景（模拟屏上的强调色）
                col = (241 * v // 15, 244 * v // 15, 248 * v // 15)
                d.rectangle(
                    [cx + x * scale, cy + y * scale,
                     cx + x * scale + scale - 1, cy + y * scale + scale - 1],
                    fill=col,
                )

    os.makedirs(os.path.dirname(OUT_PNG), exist_ok=True)
    img.save(OUT_PNG)
    print(f"预览图：{OUT_PNG}")


if __name__ == "__main__":
    main()
