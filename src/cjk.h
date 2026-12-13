// ============================================================
// cjk.h —— 20px 中文点阵字体绘制（ASCII 走同一套点阵）
//
// 字库来源：tools/gen_cjk_font.py 生成的 data/cjk20.bin
//   · GB2312 全集 7445 字（符号 + 一级汉字 + 二级汉字），20×23 格（20px 字）
//   · ASCII 0x20..0x7E 共 95 个，10×23 半角格（SimHei 20px 下等宽 10px）
//   · 统一 4bpp（16 级灰度），按 Unicode 码点升序，全部按 ascender 基线渲染
//   · 通过 board_build.embed_files 直接链进 .rodata，1.66MB
//
// 为什么 ASCII 也从字库来：
//   TFT_eSPI 内置 Font2 是 16px。中文字放大到 20px 后，同一行里
//   "剩余 1:27" 会变成汉字 20px、数字 16px，看着像两个字体拼起来的。
//   把 ASCII 按半角 10×20 收进同一字库，行内字号和基线天然一致。
//
// 为什么不用 TFT_eSPI 的 vlw 字体：
//   vlw 要靠 Processing 的 Smooth Font Creator 手工生成，字库换一个字都得
//   重开工具；而且 7445 字一次塞进 vlw，工具会卡死。自己生成可脚本化。
// ============================================================
#pragma once
#include <Arduino.h>
#include <TFT_eSPI.h>

namespace cjk {

// 绑定显示对象并校验字库头。返回 false = 字库没链进来或 magic 不对
bool begin(TFT_eSPI *t);

// 切成离屏画布绘制。TFT_eSPI 的 pushImage 不是虚函数，
// 直接拿 TFT_eSPI* 指向 sprite 会把像素推到面板上（画布仍是空的），
// 所以这里单独记一个 sprite 指针，中文走逐像素写入。
void setSurface(TFT_eSprite *s);

// 字库里的总字数（串口自检用）
uint32_t glyphCount();

// 该码点是否有字形（ASCII 恒为 true）
bool hasGlyph(uint16_t cp);

// 单字宽度：ASCII 固定 10，中文固定 20
int charWidth(uint16_t cp);

// 画一个字符，返回实际宽度。
// 传进来的 y 是**视觉顶端**（典型汉字的墨迹上沿），不是位图格子的上沿 ——
// 内部会减去 INK_TOP。这样排版代码不需要关心字体内部的基线留白。
int drawChar(int x, int y, uint16_t cp, uint16_t fg, uint16_t bg);

// 画 UTF-8 字符串。maxW > 0 时超出就截断（不会画半个字），返回实际宽度
int drawString(int x, int y, const char *utf8, uint16_t fg, uint16_t bg, int maxW = 0);

// 只算宽度不画（排版预算用），maxW 语义同上
int textWidth(const char *utf8, int maxW = 0);

// 视觉行高：排版只按这个算（常见汉字的墨迹高度）。
// 位图格子实际是 23 行 —— 多出来的 3 行留给下划线、g 的尾巴和全角ｇ，
// 排版时不该为它们预留空白。
constexpr int LINE_HEIGHT = 20;

// 典型墨迹顶部相对格子顶的偏移（tools/gen_cjk_font.py 里的 INK_TOP，必须一致）
constexpr int INK_TOP = 1;

// 半角字符宽度（排版里经常要留一个字宽）
constexpr int HALF_WIDTH = 10;

}  // namespace cjk
