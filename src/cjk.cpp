#include "cjk.h"

// board_build.embed_files = data/cjk20.bin
// linker 生成这三个符号（路径里的 / 和 . 全部替换成 _）
extern const uint8_t _binary_data_cjk20_bin_start[];
extern const uint8_t _binary_data_cjk20_bin_end[];

namespace cjk {
namespace {

constexpr int GW = 20;                // 汉字格宽
constexpr int GH = 23;                // 汉字格高（20px 字 + 下缘留白，见 gen_cjk_font.py）
constexpr int GBYTES = GW * GH / 2;   // 4bpp -> 230 字节

constexpr int AW = 10;                // ASCII 半角格宽
constexpr int AH = 23;
constexpr int ABYTES = AW * AH / 2;   // 115 字节
constexpr int ASC_LO = 0x20;
constexpr int ASC_N  = 0x7E - 0x20 + 1;

constexpr uint32_t MAGIC = 0x324B4A43;  // 'CJK2'

TFT_eSPI *sTft = nullptr;
TFT_eSprite *sSpr = nullptr;        // 非空 = 往离屏画布画
uint32_t sCount = 0;
const uint16_t *sCodes = nullptr;   // 码点索引表，升序
const uint8_t  *sBmp = nullptr;     // 汉字位图区
const uint8_t  *sAsc = nullptr;     // ASCII 位图区（0x20 起，每字 100 字节）

// 4bpp 调色板：按 前景/背景 实时插值出 16 级灰阶
uint16_t sCmap[16];
uint16_t sFg = 0, sBg = 0;
bool sCmapValid = false;

inline uint32_t rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

inline uint16_t rd16(const uint8_t *p) {
  return (uint16_t)(p[0] | (p[1] << 8));
}

void buildCmap(uint16_t fg, uint16_t bg) {
  if (sCmapValid && fg == sFg && bg == sBg) return;
  sFg = fg;
  sBg = bg;
  sCmapValid = true;

  int fr = (fg >> 11) & 0x1F, fgc = (fg >> 5) & 0x3F, fb = fg & 0x1F;
  int br = (bg >> 11) & 0x1F, bgc = (bg >> 5) & 0x3F, bb = bg & 0x1F;

  for (int i = 0; i < 16; i++) {
    int r = br + (fr - br) * i / 15;
    int g = bgc + (fgc - bgc) * i / 15;
    int b = bb + (fb - bb) * i / 15;
    r = r < 0 ? 0 : (r > 31 ? 31 : r);
    g = g < 0 ? 0 : (g > 63 ? 63 : g);
    b = b < 0 ? 0 : (b > 31 ? 31 : b);
    sCmap[i] = (uint16_t)((r << 11) | (g << 5) | b);
  }
}

// 二分查找码点 -> 位图序号，找不到返回 -1
int findGlyph(uint16_t cp) {
  int lo = 0, hi = (int)sCount - 1;
  while (lo <= hi) {
    int mid = (lo + hi) >> 1;
    uint16_t v = rd16((const uint8_t *)&sCodes[mid]);
    if (v == cp) return mid;
    if (v < cp) lo = mid + 1;
    else hi = mid - 1;
  }
  return -1;
}

// UTF-8 解码，返回下一个字符位置。> U+FFFF 的（emoji 等）统一成 0xFFFD
const char *utf8Next(const char *p, uint16_t &cp) {
  uint8_t c = (uint8_t)*p;
  if (c < 0x80) {
    cp = c;
    return p + 1;
  }
  if ((c & 0xE0) == 0xC0) {
    cp = (uint16_t)(((c & 0x1F) << 6) | ((uint8_t)p[1] & 0x3F));
    return p + 2;
  }
  if ((c & 0xF0) == 0xE0) {
    cp = (uint16_t)(((c & 0x0F) << 12) | (((uint8_t)p[1] & 0x3F) << 6) |
                    ((uint8_t)p[2] & 0x3F));
    return p + 3;
  }
  if ((c & 0xF8) == 0xF0) {
    cp = 0xFFFD;
    return p + 4;
  }
  cp = 0xFFFD;
  return p + 1;
}

// 把一个 4bpp 位图格贴到画布/面板上。w 必须是偶数（4bpp 两像素一字节）
void blit(int x, int y, const uint8_t *bmp, int w, int h) {
  // pushImage 的 4bpp 分支假设 dx/dy 是原图内坐标，
  // 越界时它的行指针会算错（花屏），所以越界整字跳过
  if (x < 0 || y < 0 || x + w > sTft->width() || y + h > sTft->height()) return;

  // 离屏画布：TFT_eSprite 没有"4bpp + 调色板"的 pushImage 重载，
  // 直接用基类版本会把像素推到面板上。这里逐像素写进画布缓冲。
  if (sSpr) {
    const int stride = w / 2;
    for (int j = 0; j < h; j++) {
      const uint8_t *row = bmp + j * stride;
      for (int i = 0; i < w; i++) {
        uint8_t b = row[i >> 1];
        uint8_t v = (i & 1) ? (uint8_t)(b & 0x0F) : (uint8_t)(b >> 4);
        sSpr->drawPixel(x + i, y + j, sCmap[v]);
      }
    }
    return;
  }

  sTft->pushImage(x, y, w, h, bmp, false, sCmap);
}

}  // namespace

bool begin(TFT_eSPI *t) {
  sTft = t;
  const uint8_t *p = _binary_data_cjk20_bin_start;

  if (rd32(p) != MAGIC) return false;
  sCount = rd32(p + 4);
  if (sCount == 0 || sCount > 20000) return false;

  sCodes = (const uint16_t *)(p + 8);
  sBmp   = p + 8 + sCount * 2;
  sAsc   = sBmp + (uint32_t)sCount * GBYTES;

  uint32_t expect = 8 + sCount * 2 + sCount * GBYTES + ASC_N * ABYTES;
  if ((uint32_t)(_binary_data_cjk20_bin_end - _binary_data_cjk20_bin_start) != expect) {
    return false;   // 文件被截断，宁可不显示也别越界读
  }
  return true;
}

uint32_t glyphCount() { return sCount; }

void setSurface(TFT_eSprite *s) { sSpr = s; }

bool hasGlyph(uint16_t cp) {
  if (cp >= ASC_LO && cp <= 0x7E) return true;
  return findGlyph(cp) >= 0;
}

int charWidth(uint16_t cp) {
  if (cp >= ASC_LO && cp <= 0x7E) return AW;
  return GW;
}

int drawChar(int x, int y, uint16_t cp, uint16_t fg, uint16_t bg) {
  if (!sTft) return 0;

  buildCmap(fg, bg);

  // y 传的是"视觉顶端"，字库里墨迹比格子顶低 INK_TOP 行，这里补回来
  const int iy = y - INK_TOP;

  // ---- ASCII：半角 10×23 格 ----
  if (cp >= ASC_LO && cp <= 0x7E) {
    blit(x, iy, sAsc + (uint32_t)(cp - ASC_LO) * ABYTES, AW, AH);
    return AW;
  }

  // ---- 中文 ----
  int idx = findGlyph(cp);
  if (idx < 0) {
    // 缺字：画空心方框。比画 '?' 好认 —— 一眼看出是字库没有，不是编码错误
    sTft->drawRect(x + 2, y + 2, GW - 4, LINE_HEIGHT - 4, fg);
    return GW;
  }

  blit(x, iy, sBmp + (uint32_t)idx * GBYTES, GW, GH);
  return GW;
}

int drawString(int x, int y, const char *utf8, uint16_t fg, uint16_t bg, int maxW) {
  if (!utf8) return 0;
  int cx = x;
  const char *p = utf8;

  while (*p) {
    uint16_t cp;
    p = utf8Next(p, cp);
    int w = charWidth(cp);
    if (maxW > 0 && (cx - x) + w > maxW) break;
    drawChar(cx, y, cp, fg, bg);
    cx += w;
  }
  return cx - x;
}

int textWidth(const char *utf8, int maxW) {
  if (!utf8) return 0;
  int w = 0;
  const char *p = utf8;
  while (*p) {
    uint16_t cp;
    p = utf8Next(p, cp);
    int cw = charWidth(cp);
    if (maxW > 0 && w + cw > maxW) break;
    w += cw;
  }
  return w;
}

}  // namespace cjk
