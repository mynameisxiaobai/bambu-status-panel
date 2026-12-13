/**
 * ui.cpp —— 320×240 手绘界面（v3：中文 20px）
 *
 * 分区坐标全部写死，对齐设计文档 §5.2 与 docs/ui-mockup-v3.html：
 *
 *   y=0    ┌──────────────────────────────┐
 *          │ ● 打印中 · 2h15m      ! ▂▄▆█  │  28  状态栏
 *   y=28   ├──────────────────────────────┤
 *          │ Benchy_0.2mm_PLA.gcode  ▪ PLA │  26  文件名
 *   y=54   ├──────────┬───────────────────┤
 *          │          │ 剩余               │
 *          │   ╭──╮   │ 1:27              │  48px 大字与标签同一行
 *          │   │63│   │                   │  （通栏进度条已删）
 *          │   ╰──╯   │ 已用 1:12   38/60 │  126
 *   y=148  ├──────────────────────────────┤
 *          │ 喷1  喷2  热床  腔温          │  54  温度卡（4×72）
 *   y=202  ├──────────────────────────────┤
 *          │ [暂停]  [停止]   [耗材]        │  30  按钮行
 *   y=238  └──────────────────────────────┘
 *
 * 字体约定（这是 v3 最容易踩错的地方）：
 *   F_CN  = 2  中文 20px 点阵，ASCII 走同一字库的半角 10×20 格
 *   F_SM  = 3  TFT 内置 Font2 = 16px，只用于确需小一号的纯数字
 *   其它     = 直接就是 TFT_eSPI 的字体号（1/4/6），只能排 ASCII
 *
 * 刷新策略（§9.1）：
 *   全部绘制都进 **离屏画布**（TFT_eSprite 320×240×16bpp，PSRAM 150KB），
 *   画完一次 pushSprite 推上屏。屏幕上不会出现"先清成背景再重画"的中间帧，
 *   所以哪怕每个分区都用 fillScreen 清，也一点不闪。
 *   直画面板的旧方案（只清分区、不做 fillScreen）留作画布分配失败时的兜底。
 */
#include "ui.h"

#include <Arduino.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "cjk.h"

namespace {

TFT_eSPI    *g      = nullptr;   // 当前绘制目标：优先离屏画布，其次面板
TFT_eSPI    *gPanel = nullptr;   // 真实面板（推图用）
TFT_eSprite *gSpr   = nullptr;   // 320×240×16bpp 离屏画布（PSRAM 150KB）
bool gSprOK = false;
int  gNumDy = 20;                // Font6 数字墨迹中心距格子顶的偏移，开机实测
bool gFullClear = true;          // 下一帧是否整屏清底（换页后 / 开机首帧）

// ---------------- 字号 ----------------
constexpr uint8_t F_CN  = 2;   // 中文 20px 点阵（含 ASCII 半角）
constexpr uint8_t F_SM  = 3;   // 16px ASCII（映射到 TFT 内置 Font2）
constexpr uint8_t F_XS  = 1;   // 8px ASCII
constexpr uint8_t F_MID = 4;   // 26px ASCII
constexpr uint8_t F_BIG = 6;   // 48px ASCII

// ---------------- 按钮操作反馈（M4） ----------------
// 点完按钮到打印机状态真正变化之间有几百毫秒空窗，这段时间屏上必须有反应，
// 否则用户以为没点上、会连着按好几次（"停止"按两次就麻烦了）。
// 做法：状态栏的说明位临时顶一条反馈，2 秒后自动还给报文里的 note。
static char     gAct[28]   = "";
static bool     gActOK     = true;
static uint32_t gActUntil  = 0;   // millis 时间点
static bool     gStopArmed = false;  // "停止"按钮的二次确认状态
static bool     gPortalArmed = false; // "配网"按钮的二次确认状态（未连接时出现）

static inline bool actLive() {
  // millis 会回绕，用有符号差判断"还没到期"
  return gAct[0] && (int32_t)(millis() - gActUntil) < 0;
}

// ---------------- 配色（§5.1） ----------------
static constexpr uint16_t RGB(uint8_t r, uint8_t gr, uint8_t b) {
  return (uint16_t)(((r & 0xF8) << 8) | ((gr & 0xFC) << 3) | (b >> 3));
}

// 下面是**基准色**（白天全亮时用的值）。真正绘制读的是后面那组可变量，
// 它们会按"夜间亮度"整体缩放 —— 见 setBrightness()。
// v4 按效果图改浅色主题：浅灰蓝底 + 白卡 + 深灰黑字 + 绿进度。
// 之前 v3 是深空灰底 + 白字，用户实测觉得"总看不清"，按浅色效果图重做。
// 主文字不用纯黑（#1F2933 深蓝灰），纯黑在亮底上会发晕。
const uint16_t B_BG     = RGB(0xEE, 0xF2, 0xF7);  // 屏幕底色：浅灰蓝
const uint16_t B_CARD   = RGB(0xFF, 0xFF, 0xFF);  // 卡片：纯白
const uint16_t B_LINE   = RGB(0xD5, 0xDC, 0xE5);  // 描边：浅灰
const uint16_t B_FG     = RGB(0x1F, 0x29, 0x33);  // 主文字：深蓝灰
const uint16_t B_DIM    = RGB(0x7B, 0x87, 0x94);  // 次文字：中灰
const uint16_t B_GREEN  = RGB(0x22, 0xC5, 0x5E);  // 进度绿（效果图翠绿）
const uint16_t B_BLUE   = RGB(0x3B, 0x82, 0xF6);  // 暂停蓝
const uint16_t B_RED    = RGB(0xEF, 0x44, 0x44);  // 停止红
const uint16_t B_ORANGE = RGB(0xF5, 0x9E, 0x0B);  // 警告橙
const uint16_t B_DGREEN = RGB(0x16, 0xA3, 0x4A);  // 深绿：预热阶段
// 轨道色：环里"还没走完的那段"，浅灰但要比描边深一档才看得见
const uint16_t B_TRACK  = RGB(0xC8, 0xD1, 0xDC);

// 两个 RGB565 颜色按权重混合（wa = a 的权重 0..255）。
// 浅色主题的按钮底色就是"白卡里掺一点强调色"：暂停→浅蓝、停止→浅粉、继续→浅绿，
// 用一个函数从 col 推出来，调用处不用为每个按钮单列一个浅底色常量。
uint16_t mix565(uint16_t a, uint16_t b, uint8_t wa) {
  uint16_t ar = (a >> 11) & 0x1F, ag = (a >> 5) & 0x3F, ab = a & 0x1F;
  uint16_t br = (b >> 11) & 0x1F, bg = (b >> 5) & 0x3F, bb = b & 0x1F;
  uint8_t wb = (uint8_t)(255 - wa);
  return (uint16_t)((((ar * wa + br * wb) / 255) << 11) |
                    (((ag * wa + bg * wb) / 255) << 5) |
                     ((ab * wa + bb * wb) / 255));
}

// 实际使用色（随亮度变化）。非 const 是有意的：切档时整组重算。
uint16_t C_BG     = B_BG;
uint16_t C_CARD   = B_CARD;
uint16_t C_LINE   = B_LINE;
uint16_t C_FG     = B_FG;
uint16_t C_DIM    = B_DIM;
uint16_t C_GREEN  = B_GREEN;
uint16_t C_BLUE   = B_BLUE;
uint16_t C_RED    = B_RED;
uint16_t C_ORANGE = B_ORANGE;
uint16_t C_DGREEN = B_DGREEN;
uint16_t C_TRACK  = B_TRACK;

// ---------------- 夜间亮度 ----------------
// 只能是"压暗画面内容"，压不暗背光本身 —— 背光是直接吃 3V3 的，
// 想真调光得动 GPIO4（要加三极管，见设计文档 §2）。
// 好在刺眼的是大片亮色（白字、绿环、卡片），整体乘个系数观感差别很明显。
static uint8_t gBright = 0;                          // 0 正常 / 1 较暗 / 2 很暗
static const float BR_K[3] = {1.00f, 0.60f, 0.38f};

// RGB565 三个通道分别乘系数。
// 不能把 uint16 整体右移当"变暗"——红蓝只有 5 位、绿有 6 位，会串色。
uint16_t dim565(uint16_t c, float k) {
  uint16_t r = (uint16_t)(((c >> 11) & 0x1F) * k + 0.5f);
  uint16_t g6 = (uint16_t)(((c >> 5) & 0x3F) * k + 0.5f);
  uint16_t b = (uint16_t)((c & 0x1F) * k + 0.5f);
  return (uint16_t)((r << 11) | (g6 << 5) | b);
}

void applyBright() {
  const float k = BR_K[gBright > 2 ? 2 : gBright];
  C_BG     = dim565(B_BG, k);
  C_CARD   = dim565(B_CARD, k);
  C_LINE   = dim565(B_LINE, k);
  C_FG     = dim565(B_FG, k);
  C_DIM    = dim565(B_DIM, k);
  C_GREEN  = dim565(B_GREEN, k);
  C_BLUE   = dim565(B_BLUE, k);
  C_RED    = dim565(B_RED, k);
  C_ORANGE = dim565(B_ORANGE, k);
  C_DGREEN = dim565(B_DGREEN, k);
  C_TRACK  = dim565(B_TRACK, k);
}

// ---------------- 分区（像素） ----------------
constexpr int SCR_W  = 320;
constexpr int SCR_H  = 240;

constexpr int ST_H   = 28;    // 状态栏（20px 字要 28 才不顶边）

constexpr int FILE_Y = 28;
constexpr int FILE_H = 26;

// 环：外径 45 → 左边到 x=13，右边 103。整体比 v2 小一号，
// 因为 20px 的右栏文字需要更多横向空间（X 从 112 挪到 116）。
constexpr int RING_CX = 58;
constexpr int RING_CY = 100;
constexpr int RING_R  = 45;
constexpr int RING_IR = 36;   // 内径 72：48px 的 "99"（54×34）四角半径 32 < 34，装得下

constexpr int COL_X  = 116;   // 右侧时长栏起点
constexpr int COL_R  = 312;   // 右边界（右边留 8px）

constexpr int TEMP_Y = 148;
constexpr int TEMP_H = 54;
constexpr int TEMP_W = 72;
constexpr int TEMP_GAP = 6;
constexpr int TEMP_X0 = 8;

constexpr int BTN_Y  = 208;
constexpr int BTN_H  = 30;
constexpr int BTN_W  = 96;
constexpr int BTN_X0 = 8;
constexpr int BTN_GAP = 8;

// ---------------- 文本助手 ----------------
void txt(int x, int y, const char *s, uint16_t fg, uint16_t bg, uint8_t font) {
  if (font == F_CN) {
    cjk::drawString(x, y, s, fg, bg);
    return;
  }
  g->setTextFont(font == F_SM ? 2 : font);   // F_SM 只是"16px ASCII"的别名
  g->setTextColor(fg, bg);
  g->setTextDatum(TL_DATUM);
  g->drawString(s, x, y);
}

void txtCenter(int cx, int cy, const char *s, uint16_t fg, uint16_t bg,
               uint8_t font) {
  if (font == F_CN) {
    int w = cjk::textWidth(s);
    cjk::drawString(cx - w / 2, cy - cjk::LINE_HEIGHT / 2, s, fg, bg);
    return;
  }
  g->setTextFont(font == F_SM ? 2 : font);
  g->setTextColor(fg, bg);
  g->setTextDatum(MC_DATUM);
  g->drawString(s, cx, cy);
}

void txtRight(int rx, int y, const char *s, uint16_t fg, uint16_t bg,
              uint8_t font) {
  if (font == F_CN) {
    int w = cjk::textWidth(s);
    cjk::drawString(rx - w, y, s, fg, bg);
    return;
  }
  g->setTextFont(font == F_SM ? 2 : font);
  g->setTextColor(fg, bg);
  g->setTextDatum(TR_DATUM);
  g->drawString(s, rx, y);
}

// 超宽截断。中文按整字截断（不会切出半个 UTF-8 序列），末尾补 ".."
void drawClipped(int x, int y, int maxW, const char *src, uint16_t fg,
                 uint16_t bg, uint8_t font) {
  if (maxW <= 0) return;

  if (font == F_CN) {
    if (cjk::textWidth(src) <= maxW) {
      cjk::drawString(x, y, src, fg, bg);
      return;
    }
    // 留出 ".." 两个半角位再截
    int w = cjk::textWidth(src, maxW - cjk::HALF_WIDTH * 2);
    cjk::drawString(x, y, src, fg, bg, w);
    cjk::drawString(x + w, y, "..", fg, bg);
    return;
  }

  char buf[48];
  size_t n = 0;
  for (const char *p = src; *p && n < sizeof(buf) - 1; ++p)
    buf[n++] = ((uint8_t)*p < 0x80) ? *p : '?';
  buf[n] = '\0';

  g->setTextFont(font == F_SM ? 2 : font);
  if ((int)g->textWidth(buf, font == F_SM ? 2 : font) <= maxW) {
    txt(x, y, buf, fg, bg, font);
    return;
  }
  while (n > 4 && (int)g->textWidth(buf, font == F_SM ? 2 : font) > maxW)
    buf[--n] = '\0';
  if (n >= 4) {
    buf[n - 2] = '.';
    buf[n - 1] = '.';
  }
  txt(x, y, buf, fg, bg, font);
}

// ---------------- 进度环 ----------------
// 不再用 drawArc：它的角度约定（0=6点、递增方向）和"末端白点"各算一套坐标，
// 一旦符号推错就会出现"弧往右长、点往左跑"。这里改成把环带上的每个像素
// 预先算出百分比位置（0=12点、顺时针递增），每帧只做一次比较：
//   p 像素位置 < 当前百分比 → 进度色，否则轨道色
// 弧的方向、端点、白点全部由同一个约定推导，物理上不可能对不上。
struct RingPx {
  uint8_t x, y, p;   // 屏幕坐标 + 该像素在圆周上的百分比位置（0..99）
};
RingPx gRing[2800];
int    gRingN = 0;

void buildRing() {
  if (gRingN) return;
  const int cap = (int)(sizeof(gRing) / sizeof(gRing[0]));
  const int r2  = RING_R * RING_R;
  const int ir2 = (RING_IR - 1) * (RING_IR - 1);
  int n = 0;
  for (int dy = -RING_R; dy <= RING_R; dy++) {
    for (int dx = -RING_R; dx <= RING_R; dx++) {
      int d2 = dx * dx + dy * dy;
      if (d2 > r2 || d2 < ir2) continue;
      if (n >= cap) { gRingN = n; return; }
      // 0 = 12 点，顺时针递增（屏幕坐标 y 向下，所以用 atan2(dx, -dy)）
      float a = atan2f((float)dx, (float)-dy) * 57.29578f;
      if (a < 0) a += 360.0f;
      int pc = (int)(a * 100.0f / 360.0f + 0.5f);
      if (pc > 99) pc = 99;
      gRing[n].x = (uint8_t)(RING_CX + dx);
      gRing[n].y = (uint8_t)(RING_CY + dy);
      gRing[n].p = (uint8_t)pc;
      n++;
    }
  }
  gRingN = n;
  Serial.printf("[ui] 环形像素表 %d 点（上限 %d）\n", gRingN, cap);
}

void ringProgress(int p, uint16_t col) {
  buildRing();

  for (int i = 0; i < gRingN; i++) {
    const RingPx &r = gRing[i];
    g->drawPixel(r.x, r.y, (r.p < p) ? col : C_TRACK);
  }
  // p>=100 时不画末端白点：满环的"头"正好落在 12 点，白点会在环顶啃出一个
  // 亮缺口，看着像渲染错位。白点只在"弧还没走完"时才有意义。
  if (p <= 0 || p >= 100) return;

  // 末端点：和上面同一个约定（0=12点、顺时针）。深色主题时这里画白点做高亮；
  // 浅色主题下白点看不见（白卡底），改用进度色本身，跟环体连成一体。
  float rad = (float)p * 3.6f * 0.01745329f;
  int rr = (RING_R + RING_IR) / 2;
  int ex = RING_CX + (int)lroundf(sinf(rad) * rr);
  int ey = RING_CY - (int)lroundf(cosf(rad) * rr);
  g->fillCircle(ex, ey, 3, col);
}

// Font6 的 48px 格子里，数字墨迹并不居中（下方留了基线空间），
// 直接把"格子"居中会让数字看起来偏下。开屏时把 "0" 画进画布量一次墨迹行范围，
// 之后所有环心数字都用这个偏移，改字号也不用重算。
int measureNumDy() {
  if (!gSprOK || !gSpr) return 20;
  g->fillRect(0, 0, 44, 60, C_BG);
  g->setTextFont(6);
  g->setTextColor(C_FG);
  g->setTextDatum(TL_DATUM);
  g->drawString("0", 4, 4);

  const uint16_t bgSw = (uint16_t)((C_BG >> 8) | (C_BG << 8));  // 画布内是字节序已翻转
  uint16_t *buf = (uint16_t *)gSpr->getPointer();
  int top = -1, bot = -1;
  for (int y = 4; y < 56; y++) {
    bool hit = false;
    for (int x = 4; x < 40; x++) {
      if (buf[y * SCR_W + x] != bgSw) { hit = true; break; }
    }
    if (hit) { if (top < 0) top = y; bot = y; }
  }
  g->fillRect(0, 0, 44, 60, C_BG);
  if (top < 0) return 20;
  return (top + bot) / 2 - 4;
}

void drawCheck(int cx, int cy, uint16_t col) {
  for (int o = -2; o <= 2; o++) {
    g->drawLine(cx - 15, cy + o, cx - 4, cy + 13 + o, col);
    g->drawLine(cx - 4, cy + 13 + o, cx + 17, cy - 13 + o, col);
  }
}

void drawCross(int cx, int cy, uint16_t col) {
  for (int o = -2; o <= 2; o++) {
    g->drawLine(cx - 13, cy - 13 + o, cx + 13, cy + 13 + o, col);
    g->drawLine(cx - 13, cy + 13 + o, cx + 13, cy - 13 + o, col);
  }
}

// ---------------- 状态映射 ----------------
uint16_t stateColor(PState s, bool online) {
  if (!online) return C_DIM;
  switch (s) {
    case PState::RUNNING:       return C_GREEN;
    case PState::PREPARE:       return C_DGREEN;
    case PState::PAUSE_USER:    return C_BLUE;
    case PState::PAUSE_MACHINE: return C_ORANGE;
    case PState::FINISH:        return C_GREEN;
    case PState::FAILED:        return C_RED;
    default:                    return C_DIM;
  }
}

const char *stateWord(PState s) {
  switch (s) {
    case PState::RUNNING:       return "打印中";
    case PState::PREPARE:       return "预热中";
    case PState::PAUSE_USER:    return "已暂停";
    case PState::PAUSE_MACHINE: return "机器自停";
    case PState::FINISH:        return "已完成";
    case PState::FAILED:        return "打印失败";
    default:                    return "空闲";
  }
}

// 环心用的短词：圆内有效宽度只有 56px，放不下「机器自停」这种 4 字词
const char *stateWordShort(PState s) {
  switch (s) {
    case PState::PAUSE_USER:    return "暂停";
    case PState::PAUSE_MACHINE: return "自停";
    case PState::FINISH:        return "完成";
    case PState::FAILED:        return "失败";
    default:                    return "空闲";
  }
}

// ---------------- 各分区 ----------------
// 信号格：4 格贴着右边，最高的那格右边缘到 312
void drawSignal(uint8_t bars, bool online) {
  for (int i = 0; i < 4; i++) {
    int h = 5 + i * 7 / 2;          // 5 / 8 / 12 / 15
    int x = SCR_W - 30 + i * 6;
    bool on = online && (i < (int)bars);
    g->fillRect(x, 22 - h, 4, h, on ? C_GREEN : C_LINE);
  }
}

void drawStatusBar(const PrinterState &s, const char *title) {
  g->fillRect(0, 0, SCR_W, ST_H, C_CARD);
  g->drawFastHLine(0, ST_H - 1, SCR_W, C_LINE);

  uint16_t col = stateColor(s.state, s.connected);
  g->fillCircle(15, 14, 5, col);

  // 状态词 + 一句话原因，拼成手机通知栏那样的一整句：
  //   ● 机器自停 · 缺料 · 检查 AMS
  // 离线时状态词要说清楚是"连不上"，不能继续显示"空闲 / 打印中"——
  // 打印机断电后报文就停了，屏上那个状态是最后一次看到的，不是现在的。
  const char *word = title ? title
                           : (s.connected ? stateWord(s.state) : "未连接");
  txt(28, 5, word, s.connected ? C_FG : C_DIM, C_CARD, F_CN);

  if (!title) {
    // 刚点过按钮：反馈压在 note 后面（"已发送 / 失败 / 无响应"），
    // 否则显示报文里带的原因（"点继续恢复" / "HMS 告警"）。
    // 失败态的说明在底部通栏条里已经写全了，状态栏再挂一遍就是啰嗦。
    const bool act = actLive();
    const char *note = act ? gAct : s.note;
    if (note[0] && s.state != PState::FAILED) {
      int used = cjk::textWidth(word) + 8;
      char nb[48];
      snprintf(nb, sizeof(nb), "· %s", note);
      // 右边留给 HMS 感叹号（261..279）和信号格（290..312）
      drawClipped(28 + used, 5, 258 - (28 + used), nb,
                  act ? (gActOK ? C_GREEN : C_ORANGE) : col, C_CARD, F_CN);
    }
  }

  // HMS 感叹号放在信号格左边（信号格占了 290..312）
  if (s.hms) {
    const int cx = 272;
    g->fillCircle(cx, 14, 9, C_ORANGE);
    txtCenter(cx, 14, "!", C_CARD, C_ORANGE, F_CN);
  }
  drawSignal(s.wifiBars, s.connected);
}

void drawFileRow(const PrinterState &s) {
  g->fillRect(0, FILE_Y, SCR_W, FILE_H, C_BG);

  bool job = (s.state != PState::IDLE);
  const char *name = job ? s.file : "无进行中的任务";
  uint16_t c = job ? C_FG : C_DIM;

  // 右侧留给耗材（色块 11 + 间距 5 + 类型文字）
  int matW = 0;
  if (job && s.matSet) matW = cjk::textWidth(s.matName) + 20;

  drawClipped(10, FILE_Y + 3, SCR_W - 10 - matW - 10, name, c, C_BG, F_CN);

  if (job && s.matSet) {
    int tw = cjk::textWidth(s.matName);
    int tx = SCR_W - 10 - tw;
    txtRight(SCR_W - 10, FILE_Y + 3, s.matName, C_DIM, C_BG, F_CN);
    g->fillRect(tx - 16, FILE_Y + 6, 11, 11, s.matColor);
    g->drawRect(tx - 16, FILE_Y + 6, 11, 11, C_LINE);
  }
}

// 时长格式：统一成 h:mm，给 48px 大字和 26px 中字共用
// 报文里没有耗时字段，0 就是"还没数到"，显示 -- 而不是 0:00
void fmtDur(char *buf, size_t n, uint16_t minutes) {
  if (minutes == 0) {
    snprintf(buf, n, "--");
  } else {
    snprintf(buf, n, "%u:%02u", minutes / 60, minutes % 60);
  }
}

void drawRingArea(const PrinterState &s) {
  uint16_t col = stateColor(s.state, s.connected);

  // 只清环的外接方框（94×94 ≈ 17KB，约 4ms），不动整屏
  g->fillRect(RING_CX - RING_R - 2, RING_CY - RING_R - 2,
              (RING_R + 2) * 2, (RING_R + 2) * 2, C_BG);

  ringProgress(s.percent, col);

  // 环心：清到内壁前一档（ir-2）：清太大会啃掉环，清太小会留下上一帧的勾/叉残影
  g->fillCircle(RING_CX, RING_CY, RING_IR - 2, C_BG);
  char buf[16];
  switch (s.state) {
    case PState::FINISH:
      drawCheck(RING_CX, RING_CY, col);
      break;
    case PState::FAILED:
      drawCross(RING_CX, RING_CY, col);
      break;
    case PState::RUNNING:
    case PState::PREPARE:
    case PState::PAUSE_USER:
    case PState::PAUSE_MACHINE: {
      // 环心百分比：数字 48px（Font6）独占环心，后面不带 %。
      // 内径 72，"99" 占 54×34，四角半径 32 < 内壁 34，刚好塞得下；
      // 一旦背景不透明，字符框就会把环啃掉一块 —— 所以必须用透明绘制。
      char num[8];
      snprintf(num, sizeof(num), "%u", s.percent);
      int nw = g->textWidth(num, 6);

      if (nw > RING_IR * 2 - 8) {          // 三位数（100）装不下，退回 26px 整串
        snprintf(buf, sizeof(buf), "%u%%", s.percent);
        txtCenter(RING_CX, RING_CY, buf, col, C_BG, F_MID);
        break;
      }

      // 暂停时用蓝色：跟状态栏的"已暂停"呼应，一眼看出弧是冻住的
      uint16_t nc = (s.state == PState::PAUSE_USER ||
                     s.state == PState::PAUSE_MACHINE) ? col : C_FG;
      g->setTextFont(6);
      g->setTextColor(nc);                 // 只传前景 → 透明底，不刷字符框背景
      g->setTextDatum(TL_DATUM);
      // gNumDy = 墨迹中心到格子顶的距离，用它反推 y，数字在环里才是真居中
      g->drawString(num, RING_CX - nw / 2, RING_CY - gNumDy);
      break;
    }
    default:
      txtCenter(RING_CX, RING_CY, stateWordShort(s.state), C_DIM, C_BG, F_CN);
      break;
  }

  // ==================== 右栏（x 116..312，y 56..146）====================
  // 20px 字比原来高一档，必须整块清底，否则上一状态的长串会留残影
  g->fillRect(COL_X, 56, SCR_W - COL_X, 92, C_BG);

  const bool fin = (s.state == PState::FINISH);
  const bool failed = (s.state == PState::FAILED);
  const bool idle = (s.state == PState::IDLE);

  // 第 1 行：标签。v3 把标签和 48px 大字排到**同一行**。
  // 去掉了通栏进度条后，右栏纵向空间变宽裕，这一组整体往下挪、
  // 更居中更醒目（原来标签 y=70 / 大字中心 y=80，现在标签 y=78 / 大字中心 y=90）。
  // 完成/失败时"剩余"没有意义（一个已到站、一个已终止），改成看实际用时。
  const char *label = fin ? "用时" : failed ? "已用" : idle ? "上次" : "剩余";
  txt(COL_X, 78, label, C_DIM, C_BG, F_CN);

  // 第 2 行：48px 大字（TFT 内置 Font6），在标签右侧的剩余空间里居中
  fmtDur(buf, sizeof(buf), (fin || failed) ? s.elapsedMin : s.remainMin);
  int tw = g->textWidth(buf, 6);
  int x0 = COL_X + cjk::textWidth(label) + 12;
  int tx = x0 + (COL_R - x0 - tw) / 2;
  if (tx < x0) tx = x0;

  bool bright = (fin || failed || s.state == PState::RUNNING ||
                 s.state == PState::PREPARE);
  g->setTextFont(6);
  g->setTextColor(bright ? C_FG : C_DIM, C_BG);
  g->setTextDatum(TL_DATUM);
  // 墨迹中心落在 y=90：标签（20px，y=78 起）的视觉中线也是 88，两者大体齐平
  g->drawString(buf, tx, 90 - gNumDy);

  // 第 3 行（原进度条已删除）：完成/失败只报层数（上面的"用时"已经把时间说完了，
  // 再说一遍是重复）；其余状态左"已用"右层数，两段一起排，避免右边那串把左边挤出去
  if (idle) {
    txt(COL_X, 126, "等待新任务", C_DIM, C_BG, F_CN);
  } else if (fin || failed) {
    txt(COL_X, 126, "层数", C_DIM, C_BG, F_CN);
    if (s.layers) {
      snprintf(buf, sizeof(buf), "%u/%u", s.layer, s.layers);
      txtRight(COL_R, 126, buf, C_FG, C_BG, F_CN);
    }
  } else {
    char el[12];
    fmtDur(el, sizeof(el), s.elapsedMin);
    char l[32];
    snprintf(l, sizeof(l), "已用 %s", el);
    txt(COL_X, 126, l, C_DIM, C_BG, F_CN);

    if (s.layers) {
      snprintf(buf, sizeof(buf), "%u/%u", s.layer, s.layers);
      txtRight(COL_R, 126, buf, C_FG, C_BG, F_CN);
    }
  }
}

void drawTempBar(const PrinterState &s) {
  char v[12];

  for (int i = 0; i < 4; i++) {
    int x = TEMP_X0 + i * (TEMP_W + TEMP_GAP);
    g->fillSmoothRoundRect(x, TEMP_Y, TEMP_W, TEMP_H, 8, C_CARD, C_BG);
    // 轮廓不在这里画：数字的白底会溢出到下沿，描边统一放到数字之后（循环末尾）

    const char *label = "";
    float cur = 0, tgt = 0;
    bool standby = false;

    if (i < 2) {
      label = (i == 0) ? "喷1" : "喷2";
      cur = s.noz[i];
      tgt = s.nozTgt[i];
      standby = (tgt < 26.0f);
    } else if (i == 2) {
      label = "热床";
      cur = s.bed;
      tgt = s.bedTgt;
      standby = (tgt < 26.0f);
    } else {
      label = "腔温";
      cur = (s.chamber < 0) ? 0 : (float)s.chamber;
      tgt = -1;  // 腔温不显示目标
      standby = (s.chamber < 0);
    }

    // 两行：标签 20px 在上（y+4，墨迹 152..170），数值 26px 在下（y+29，墨迹 176..195）。
    // 数值不能再往上提：Font4 的墨迹比绘制点高 1px，写 y+23 时正好压住标签的底行。
    // 卡片 72px 宽只够塞 2 字标签 + 3 位数字，所以目标温度不写数字 ——
    // 改成数值颜色表态：橙色=正在加热，白色=已到位，灰色=这个喷嘴待机。
    txt(x + 7, TEMP_Y + 4, label, C_DIM, C_CARD, F_CN);

    if (s.chamber < 0 && i == 3) {
      txt(x + 7, TEMP_Y + 29, "--", C_DIM, C_CARD, F_MID);
    } else {
      snprintf(v, sizeof(v), "%d", (int)lroundf(cur));
      uint16_t vc;
      if (standby) {
        vc = C_DIM;
      } else if (tgt > 25.5f && cur < tgt - 3.0f) {
        vc = C_ORANGE;   // 还在烧
      } else {
        vc = C_FG;       // 到温了
      }
      txt(x + 7, TEMP_Y + 29, v, vc, C_CARD, F_MID);
    }

    // Font4 的字符格是 26 行，从 y+29（第 177 行）起算会占到第 202 行，
    // 而卡片底边框在第 201 行 —— 数字的白底会把底边框连两个下圆角一起刷掉，
    // 看着就像数字"顶穿"了卡片。数字必须最后画，画完清掉溢出卡片的那一行，
    // 再把圆角轮廓补回来（描边本就该在最上层）。
    g->fillRect(x, TEMP_Y + TEMP_H, TEMP_W, 2, C_BG);
    g->drawRoundRect(x, TEMP_Y, TEMP_W, TEMP_H, 8, C_LINE);
  }
}

// 宽度可调的按钮。HMS 页底部只有两个按钮，套三槽布局会歪
void drawBtnAt(int x, int w, const char *label, uint16_t col, bool filled = false) {
  int tw = cjk::textWidth(label);
  int ty = BTN_Y + (BTN_H - cjk::LINE_HEIGHT) / 2;
  if (filled) {
    // 确认态：实心彩底 + 反白字，一眼看出跟平时不一样
    g->fillSmoothRoundRect(x, BTN_Y, w, BTN_H, 8, col, C_BG);
    txt(x + (w - tw) / 2, ty, label, C_CARD, col, F_CN);
    return;
  }
  // 效果图：浅彩底 + 彩字 + 同色淡描边（暂停=浅蓝、停止=浅粉、耗材=浅灰）
  // 浅底从 col 与白卡按 1:5 混出来，col 本身作描边和文字，不必单列三种底色
  uint16_t pale = mix565(col, C_CARD, 46);
  g->fillSmoothRoundRect(x, BTN_Y, w, BTN_H, 8, pale, C_BG);
  g->drawRoundRect(x, BTN_Y, w, BTN_H, 8, mix565(col, C_CARD, 150));
  txt(x + (w - tw) / 2, ty, label, col, pale, F_CN);
}

// filled = true 时画成实心（用于"停止"的二次确认态，必须一眼看出跟平时不一样）
void drawButton(int slot, const char *label, uint16_t col, bool filled = false) {
  int x = BTN_X0 + slot * (BTN_W + BTN_GAP);
  drawBtnAt(x, BTN_W, label, col, filled);
}

void drawButtonsFor(const PrinterState &s) {
  // 先清整行，避免上一状态的按钮残留
  g->fillRect(0, BTN_Y, SCR_W, BTN_H, C_BG);

  // 未连接打印机（含"WiFi 正常但打印机 IP 变了"）—— 暂停/停止/清除此时
  // 都发不出去，把这个位置让给真正能解决问题的入口：一键进配网改 IP。
  // 开机那条"90 秒连不上 WiFi 自动配网"只在 WiFi 一次都没连上时触发，
  // IP 变了的情况正好卡在中间，必须给个手动出口。
  if (!s.connected) {
    const char *label = gPortalArmed ? "确认配网" : "配网";
    drawButton(0, label, C_ORANGE, gPortalArmed);
    drawButton(2, "耗材", C_DIM);
    return;
  }

  // "停止"是不可逆的（当前打印直接作废），所以要点两次：第一次只是把
  // 按钮变成实心红的「确认停止」，4 秒内再点才真发指令。
  const char *stopLabel = gStopArmed ? "确认停止" : "停止";

  switch (s.state) {
    case PState::RUNNING:
      drawButton(0, "暂停", C_BLUE);
      drawButton(1, stopLabel, C_RED, gStopArmed);
      drawButton(2, "耗材", C_DIM);
      break;
    case PState::PAUSE_USER:
    case PState::PAUSE_MACHINE:
      drawButton(0, "继续", C_GREEN);
      drawButton(1, stopLabel, C_RED, gStopArmed);
      drawButton(2, "耗材", C_DIM);
      break;
    case PState::PREPARE:
      drawButton(1, stopLabel, C_RED, gStopArmed);
      drawButton(2, "耗材", C_DIM);
      break;
    case PState::FAILED:
      // 「详情」原来是个空壳（没有详情页），换成真能用的「清除」：
      // 发 clean_print_error，把红色 HMS 清掉、状态回 IDLE。
      drawButton(0, "清除", C_ORANGE);
      drawButton(2, "耗材", C_DIM);
      break;
    default:  // IDLE
      drawButton(2, "耗材", C_DIM);
      break;
  }
}

// FINISH / FAILED：没有按钮，底部换成一句话状态
void drawBottomLine(const PrinterState &s) {
  uint16_t col = (s.state == PState::FAILED) ? C_RED
                 : s.hms                   ? C_ORANGE
                                           : C_GREEN;
  g->fillSmoothRoundRect(8, BTN_Y, SCR_W - 16, BTN_H, 8, C_CARD, C_BG);
  g->drawRoundRect(8, BTN_Y, SCR_W - 16, BTN_H, 8, C_LINE);
  g->fillCircle(24, BTN_Y + 15, 5, col);

  char buf[64];
  if (s.state == PState::FAILED) {
    // 优先显示 HMS 码：拼成 0500-0200-0001-0007 这种四段式，
    // 用户拿这串去拓竹 Wiki / 客服 一搜就有排查步骤。
    if (s.hmsCode) {
      snprintf(buf, sizeof(buf), "失败 · %04X-%04X-%04X-%04X",
               (unsigned)(s.hmsAttr >> 16), (unsigned)(s.hmsAttr & 0xFFFFu),
               (unsigned)(s.hmsCode >> 16), (unsigned)(s.hmsCode & 0xFFFFu));
    } else if (s.failReason) {
      snprintf(buf, sizeof(buf), "失败 · 原因码 %lu", (unsigned long)s.failReason);
    } else {
      snprintf(buf, sizeof(buf), "失败 · 长按看告警");
    }
  } else if (s.hms) {
    snprintf(buf, sizeof(buf), "完成 · %u 条异常", s.hmsCount);
  } else {
    snprintf(buf, sizeof(buf), "完成 · 可取出模型");
  }
  drawClipped(38, BTN_Y + (BTN_H - cjk::LINE_HEIGHT) / 2,
              SCR_W - 38 - 10, buf, col, C_CARD, F_CN);
}

// 整屏清底。
// 【不能直接用 g->fillScreen()】TFT_eSprite 的 _width 是构造时从 TFT_eSPI 默认值
// （TFT_WIDTH = 240）拷来的，而本屏旋转后是 320 宽。fillScreen 内部用的是 _width，
// 结果只清左边 240 列，右边 80 列永远留着上一帧 —— 表现就是"AMS 页右侧串出
// 主界面的进度条和按钮"、诊断页右边残影。这里显式按 320×240 清。
void clearAll(uint16_t c) {
  if (gSprOK && gSpr) gSpr->fillRect(0, 0, SCR_W, SCR_H, c);
  else                gPanel->fillRect(0, 0, SCR_W, SCR_H, c);
}

// 把整块画布一次性推上屏。因为所有绘制都发生在离屏缓冲里，
// 屏幕上永远不会出现"清空到背景 → 再重画"的中间帧 —— 这就是不闪的根本原因。
void flush() {
  if (gSprOK && gSpr) gSpr->pushSprite(0, 0);
  // 任何一帧推上屏之后，画面上就不会再有上一页的残留了，
  // 所以"待整屏清底"的标记在这里统一复位（主状态页也走这里）
  gFullClear = false;
}

}  // namespace

// ============================================================
//  对外接口
// ============================================================

void ui::begin(TFT_eSPI *t) {
  gPanel = t;
  gSpr   = new TFT_eSprite(t);
  if (gSpr) {
    gSpr->setColorDepth(16);
    if (gSpr->createSprite(SCR_W, SCR_H)) {
      gSprOK = true;
      g = gSpr;
      cjk::setSurface(gSpr);      // 中文字库也要往这块画布上画
    } else {
      delete gSpr;
      gSpr = nullptr;
    }
  }
  if (!gSprOK) {
    g = t;
    cjk::setSurface(nullptr);
    Serial.println("[ui] 离屏画布分配失败，退回直画面板（会有轻微闪动）");
  }
  clearAll(C_BG);

  if (gSprOK) {
    gNumDy = measureNumDy();
    Serial.printf("[ui] 离屏画布 320x240x16 就绪，Font6 居中偏移 %d\n", gNumDy);
    gSpr->pushSprite(0, 0);
  }
}

void ui::pageSwitch() { gFullClear = true; }

// ---- 夜间亮度 ----
// level: 0 正常 / 1 较暗 / 2 很暗。
// 只重算颜色表，不碰画布；下一帧由 gFullClear 触发整屏清底，
// 否则新旧两套色在卡片缝里会拼出一条"接缝"。
void ui::setBrightness(uint8_t level) {
  gBright = level > 2 ? 2 : level;
  applyBright();
  gFullClear = true;
}

uint8_t ui::brightness() { return gBright; }

// 背光直连 3V3，这里关不掉灯。只让控制器停止往面板送像素并进入休眠，
// 省的是面板驱动电流和主循环里的 SPI 推屏，不是那 60~80mA 的背光。
void ui::setPanelOn(bool on) {
  if (!gPanel) return;
  if (on) {
    gPanel->writecommand(ILI9341_SLPOUT);
    delay(120);
    gPanel->writecommand(ILI9341_DISPON);
  } else {
    gPanel->writecommand(ILI9341_DISPOFF);
    delay(20);
    gPanel->writecommand(ILI9341_SLPIN);
    delay(120);
  }
}

// ---- M4：按钮操作反馈 ----
void ui::setAction(const char *text, bool ok, uint32_t ms) {
  snprintf(gAct, sizeof(gAct), "%s", text ? text : "");
  gActOK    = ok;
  gActUntil = millis() + ms;
}

bool ui::actionActive() { return actLive(); }

void ui::setStopArmed(bool armed) { gStopArmed = armed; }

bool ui::stopArmed() { return gStopArmed; }

void ui::setPortalArmed(bool armed) { gPortalArmed = armed; }

bool ui::portalArmed() { return gPortalArmed; }

TFT_eSPI *ui::canvas() { return g ? g : gPanel; }

const uint16_t *ui::frameBuffer(int &w, int &h) {
  w = SCR_W;
  h = SCR_H;
  if (!gSprOK || !gSpr) return nullptr;
  return (const uint16_t *)gSpr->getPointer();
}

void ui::render(const PrinterState &s) {
  if (!g) return;

  // 换页后的第一帧整屏清一次：AMS / 诊断页画的卡片底色比 C_BG 亮，
  // 主状态页靠"各分区用自己底色覆盖自己"是盖不掉的，会在卡片缝里透出来。
  // 清底发生在离屏画布上，屏幕上看不到中间帧，不会闪。
  if (gFullClear) {
    clearAll(C_BG);   // 标记由 flush() 统一复位
  }

  drawStatusBar(s, nullptr);
  drawFileRow(s);
  drawRingArea(s);
  drawTempBar(s);
  // 未连接时一律画按钮行（左下角 = 配网），即使状态还停在 FINISH / FAILED。
  // 断线时那两个状态是"冻结的最后一帧"，下面那条完成/失败提示没有意义。
  if (s.connected && (s.state == PState::FINISH || s.state == PState::FAILED)) {
    drawBottomLine(s);
  } else {
    drawButtonsFor(s);
  }
  flush();
}

void ui::renderAms(const PrinterState &s) {
  if (!g) return;

  // AMS 页是整页换页，必须整体清一次 —— 不清的话主状态页的环、温度条、按钮
  // 会从卡片缝里露出来（之前"耗材界面显示错误"就是这个）
  clearAll(C_BG);

  drawStatusBar(s, "AMS");

  // 2 行 × 4 列：卡片 74×80，间距 4
  const int cw = 74, ch = 80, gap = 4;
  for (int i = 0; i < 8; i++) {
    int col = i % 4, row = i / 4;
    int x = 6 + col * (cw + gap);
    int y = 32 + row * (ch + gap);
    const AmsSlot &slot = s.ams[i];
    // 当前槽位（tray_now）加亮边：一眼看出正在用哪卷
    bool active = slot.present && s.amsActive == i + 1;

    g->fillSmoothRoundRect(x, y, cw, ch, 8, C_CARD, C_BG);
    g->drawRoundRect(x, y, cw, ch, 8, active ? C_BLUE : C_LINE);

    char idx[4];
    snprintf(idx, sizeof(idx), "%d", i + 1);
    txt(x + 6, y + 2, idx, active ? C_BLUE : C_DIM, C_CARD, F_SM);

    if (!slot.present) {
      txt(x + 6, y + 30, "空槽", C_DIM, C_CARD, F_CN);
      continue;
    }

    // 料卷颜色块
    g->fillSmoothRoundRect(x + 6, y + 19, cw - 12, 20, 6, slot.color, C_CARD);
    g->drawRoundRect(x + 6, y + 19, cw - 12, 20, 6, C_LINE);

    txt(x + 6, y + 42, slot.type, C_FG, C_CARD, F_CN);

    char rm[8];
    // 真实数据里 remain 常年是 -1（第三方料卷 / 没走 RFID），
    // 这时候显示 -- 比显示 0% 诚实
    if (slot.remainValid) snprintf(rm, sizeof(rm), "%u%%", slot.remain);
    else                  snprintf(rm, sizeof(rm), "--");
    txt(x + 6, y + 63, rm, C_DIM, C_CARD, F_SM);
  }

  g->drawFastHLine(0, 202, SCR_W, C_LINE);
  // 7 个汉字 = 140px，居中 x = (320-140)/2 = 90
  txtCenter(SCR_W / 2, 218, "点击任意处返回", C_DIM, C_BG, F_CN);
  flush();
}

// ============================================================
//  告警详情页（长按状态栏进入）
// ============================================================
//   y=0   ● 告警 1 条            !  ▂▄▆█   28
//         ┌────────────────────────────┐
//         │    0500-0500-0001-0007     │        Font4 26px
//         │      温度系统 · 停机级      │        20px
//         ├────────────────────────────┤
//         │ 这类告警会让机器停止工作，   │  卡片
//         │ 清除后才能开始新任务。      │
//         │ 码可在拓竹 Wiki 搜到处理步骤 │
//   y=208 └──[返回]──────[清除告警]─────┘
//
// 为什么值得单独做一页：失败页底部只能塞一行，19 个字符的码在
// 320px 宽度里挤得看不清；而且用户真正需要的是"这码什么意思、
// 该搜什么"，那必须给几行文字说明。
void ui::renderHms(const PrinterState &s) {
  if (!g) return;

  // 无条件整页清底（跟 AMS 页一致）。这一页的内容会"有无之间"切换：
  // 清完告警后 hms 变空，码和说明卡都得从屏上消失 —— 靠各分区自己覆盖是
  // 盖不干净的（无码分支不画卡片），会留下上一帧的四段码。
  // 清底发生在离屏画布上，屏幕看不到中间帧；这一页刷新频率也就 1~3 秒一次。
  clearAll(C_BG);

  char title[24];
  if (s.hmsCount) snprintf(title, sizeof(title), "告警 %u 条", (unsigned)s.hmsCount);
  else            snprintf(title, sizeof(title), "告警详情");
  drawStatusBar(s, title);

  // 有码才算"有东西可看"：hms 数组非空但码为 0（字段缺失）时按无码处理，
  // 免得页面上出现 0000-0000-0000-0000 这种假码
  const bool has = s.hms && s.hmsCode != 0;

  if (!has) {
    txtCenter(SCR_W / 2, 74, "当前无告警", C_FG, C_BG, F_CN);
    txt(20, 106, "打印机没有上报 HMS 错误码。", C_DIM, C_BG, F_CN);
    txt(20, 132, "若有异常，请查看原机屏", C_DIM, C_BG, F_CN);
    txt(20, 158, "或 Bambu Studio。", C_DIM, C_BG, F_CN);

    if (s.failReason) {
      char b[40];
      snprintf(b, sizeof(b), "失败原因 %lu", (unsigned long)s.failReason);
      txtCenter(SCR_W / 2, 192, b, C_ORANGE, C_BG, F_CN);
    }
  } else {
    // ---- 四段码：attr 高16 / attr 低16 / code 高16 / code 低16 ----
    char code[24];
    snprintf(code, sizeof(code), "%04X-%04X-%04X-%04X",
             (unsigned)(s.hmsAttr >> 16), (unsigned)(s.hmsAttr & 0xFFFFu),
             (unsigned)(s.hmsCode >> 16), (unsigned)(s.hmsCode & 0xFFFFu));

    // 19 个字符：Font4 装得下就用大的，装不下退回 20px
    uint8_t f = F_MID;
    if ((int)g->textWidth(code, 4) > SCR_W - 16) f = F_CN;
    txtCenter(SCR_W / 2, 50, code, C_ORANGE, C_BG, f);

    // 第三段 = 严重级别（拓竹公开的分级）
    const uint16_t lvl = (uint16_t)(s.hmsCode >> 16);
    const char *lvlTxt = nullptr;
    switch (lvl) {
      case 0x0001: lvlTxt = "停机级"; break;
      case 0x0002: lvlTxt = "严重";   break;
      case 0x0003: lvlTxt = "一般";   break;
      case 0x0004: lvlTxt = "提示";   break;
      default:     break;
    }

    // 第一段 = 模块。目前**只确认过 0500 = 温度系统**，其余一律不回显猜测，
    // 宁可只显示级别，也不要把用户引到错误的排查方向上。
    const uint16_t mod = (uint16_t)(s.hmsAttr >> 16);
    const char *modTxt = (mod == 0x0500) ? "温度系统" : nullptr;

    char line[48];
    if (modTxt && lvlTxt) snprintf(line, sizeof(line), "%s · %s", modTxt, lvlTxt);
    else if (modTxt)      snprintf(line, sizeof(line), "%s", modTxt);
    else if (lvlTxt)      snprintf(line, sizeof(line), "%s级告警", lvlTxt);
    else                  snprintf(line, sizeof(line), "模块 %04X", (unsigned)mod);

    uint16_t lc = (lvl == 0x0001) ? C_RED : (lvl == 0x0002) ? C_ORANGE : C_FG;
    txtCenter(SCR_W / 2, 82, line, lc, C_BG, F_CN);

    // ---- 说明卡 ----
    // 卡片 98..176，三行 20px 文字间距 24：行顶 103/127/151，
    // 墨迹落在 104..171，上下各留 5px —— 写 106 时最后一行会贴到卡片下沿
    g->fillSmoothRoundRect(8, 98, SCR_W - 16, 78, 8, C_CARD, C_BG);
    if (lvl == 0x0001) {
      txt(20, 103, "这类告警会让机器停止工作，", C_FG, C_CARD, F_CN);
      txt(20, 127, "清除后才能开始新任务。",     C_FG, C_CARD, F_CN);
    } else {
      txt(20, 103, "这类告警不一定会中断打印，", C_FG, C_CARD, F_CN);
      txt(20, 127, "可以留意后续变化。",         C_FG, C_CARD, F_CN);
    }
    txt(20, 151, "码可在拓竹 Wiki 搜到步骤", C_DIM, C_CARD, F_CN);

    // ---- 失败原因码（FAILED 时才有意义）----
    if (s.failReason) {
      char b[40];
      snprintf(b, sizeof(b), "失败原因 %lu", (unsigned long)s.failReason);
      txt(8, 180, b, C_DIM, C_BG, F_CN);
    }
  }

  // ---- 底部按钮 ----
  // 失败态或还有告警时才给「清除告警」，否则只留返回 ——
  // 没有告警可清的时候摆个清除按钮，按下去只会得到一句"指令被拒绝"
  const bool canClear = s.hms || s.state == PState::FAILED;
  g->fillRect(0, BTN_Y - 6, SCR_W, SCR_H - BTN_Y + 6, C_BG);
  g->drawFastHLine(0, BTN_Y - 6, SCR_W, C_LINE);
  if (canClear) {
    drawBtnAt(8, 148, "返回", C_DIM);
    drawBtnAt(164, 148, "清除告警", C_ORANGE);
  } else {
    drawBtnAt(86, 148, "返回", C_DIM);
  }
  flush();
}

void ui::drawNotConfigured() {
  if (!g) return;
  clearAll(C_BG);
  g->fillRect(0, 0, SCR_W, 30, C_CARD);
  txt(8, 5, "尚未配置", C_ORANGE, C_CARD, F_CN);

  txt(8, 46, "请填写 src/config.h：", C_FG, C_BG, F_CN);
  txt(24, 80, "WiFi 名称 / 密码", C_DIM, C_BG, F_CN);
  txt(24, 108, "打印机 IP / 序列号", C_DIM, C_BG, F_CN);
  txt(24, 136, "访问码（8 位）", C_DIM, C_BG, F_CN);
  txt(8, 176, "填完重新上传即可", C_DIM, C_BG, F_CN);
  flush();
}

// ---------------- 配网引导页（M7） ----------------
// 这一页是整个配网流程里唯一的"说明书"，而用户此刻手上只有手机，
// 屏上必须把三个信息一次说全：连哪个热点、密码多少、浏览器开哪个地址。
// 字号用 20px（和小屏其它页一致）：这页是凑近了照着操作的，糊了就没法用。
//
// 布局（320×240）：
//   y=0    配网模式                                   已连接/等待
//   y=36   ① 手机连接这个 WiFi
//   y=62      X2D-Screen-xxxx        ← 热点名，最关键，单独一行
//   y=90      密码 12345678
//   y=120  ② 浏览器打开
//   y=146      192.168.4.1           ← 蓝色，和链接一个观感
//   y=178   状态行（等待/已连上，绿色）
//   y=206   提示：配好后会自动重启
void ui::drawPortal(const char *apSsid, const char *apPass, uint8_t clients,
                    bool staOK, const char *staIp) {
  if (!g) return;
  clearAll(C_BG);

  g->fillRect(0, 0, SCR_W, ST_H, C_CARD);
  txt(8, 5, "配网模式", C_BLUE, C_CARD, F_CN);
  txtRight(SCR_W - 8, 5, clients ? "手机已连" : "热点已开",
           clients ? C_GREEN : C_DIM, C_CARD, F_CN);
  g->drawFastHLine(0, ST_H, SCR_W, C_LINE);

  char buf[48];

  txt(10, 36, "1 手机连接这个 WiFi", C_DIM, C_BG, F_CN);
  txt(24, 62, apSsid, C_FG, C_BG, F_CN);

  snprintf(buf, sizeof(buf), "密码 %s", apPass);
  txt(24, 90, buf, C_FG, C_BG, F_CN);

  txt(10, 120, "2 浏览器打开", C_DIM, C_BG, F_CN);
  txt(24, 146, "192.168.4.1", C_BLUE, C_BG, F_CN);

  // 状态行：手机连没连上是用户最容易卡住的地方 —— 连上了却不知道要开浏览器，
  // 或者没连上就一直在刷浏览器。这句话直接告诉他下一步做什么。
  if (clients > 0) {
    txt(10, 178, "手机已连接 · 打开网页即可", C_GREEN, C_BG, F_CN);
  } else if (staOK && staIp && staIp[0]) {
    // 板子已经连上原来的 WiFi：局域网里的电脑也能开配网页（热点连不上时的后路）。
    // 用次要色 —— 这是备选路径，不是"已经配好了"，别让它比主流程更抢眼。
    snprintf(buf, sizeof(buf), "局域网 %s", staIp);
    txt(10, 178, buf, C_DIM, C_BG, F_CN);
  } else {
    txt(10, 178, "等待手机连接热点", C_DIM, C_BG, F_CN);
  }

  txt(10, 206, "配好会自动重启", C_DIM, C_BG, F_CN);
  flush();
}

// ---------------- 显示诊断页（M4.7） ----------------
// 用户反馈"看不清"时，靠嘴描述没用，得让屏自己说话。
// 一屏摆四组样本，各自对应一种病因：
//   ① 20px 中文   —— 生产界面的实际字号，糊=字太小
//   ② 26/48px 数字 —— 大字清楚而中文糊，基本可以确诊"字号问题"
//   ③ 16 级灰阶    —— 相邻两格分不清，是背光/gamma/视角，不是软件
//   ④ 1px 棋盘      —— 糊成一片灰，是保护膜没撕或斜看反色（TN 屏）
void ui::renderProbe() {
  if (!g) return;
  clearAll(C_BG);

  txt(6, 2, "显示诊断", C_FG, C_BG, F_CN);
  txtRight(SCR_W - 6, 2, "y exit", C_DIM, C_BG, F_CN);
  g->drawFastHLine(0, 26, SCR_W, C_LINE);

  // ① 中文 20px：跟主界面完全同字号，觉得"字糊"主要看这行
  txt(6, 30, "剩余 2:15 · 层 1/6 · PLA", C_FG, C_BG, F_CN);

  // ② 数字：26px 和 44px 各来一份，跟上面那行中文对比。
  //    两者**基线对齐**（墨迹底部同为 y=92）：数字按顶对齐会在大小不同的
  //    两组之间产生错位感，看起来像没排好。
  txt(6, 74, "2:15", C_FG, C_BG, F_MID);   // 墨迹 76..92
  txt(96, 56, "2:15", C_FG, C_BG, F_BIG);  // 墨迹 57..92

  // ③ 16 级灰阶：从纯黑到纯白。正常屏能数出 14 级以上；
  //    暗端三四格全糊成黑 = 背光偏弱或视角不对，跟代码没关系。
  for (int i = 0; i < 16; i++) {
    uint8_t v = (uint8_t)(i * 255 / 15);
    g->fillRect(16 + i * 18, 112, 17, 24, g->color565(v, v, v));
  }

  // ④ 锐度三组：1px 棋盘 / 4px 棋盘 / 1px 竖线。
  //    1px 那组能看见方格 = 像素 1:1 且边缘干净；糊成均匀灰 = 有东西在"软化"画面。
  for (int yy = 0; yy < 44; yy++)
    for (int xx = 0; xx < 64; xx++)
      if (((xx + yy) & 1) == 0) g->drawPixel(16 + xx, 144 + yy, C_FG);

  for (int yy = 0; yy < 11; yy++)
    for (int xx = 0; xx < 16; xx++)
      if (((xx + yy) & 1) == 0)
        g->fillRect(88 + xx * 4, 144 + yy * 4, 4, 4, C_FG);

  for (int i = 0; i < 5; i++)
    g->drawFastVLine(164 + i * 5, 144, 44, C_FG);

  for (int i = 0; i < 6; i++)
    g->drawFastHLine(196, 144 + i * 8, 108, C_FG);

  // ⑤ 结论提示：把"看到什么代表什么"直接印在屏上，不用回来翻文档
  txt(6, 194, "灰阶分不清=背光弱/视角偏", C_DIM, C_BG, F_CN);
  txt(6, 216, "棋盘糊成灰=膜没撕/反色", C_DIM, C_BG, F_CN);

  flush();
}

void ui::drawSelfTest(bool touchReady) {
  if (!g) return;
  clearAll(C_BG);

  g->fillRect(0, 0, SCR_W, 30, RGB(10, 24, 70));
  txt(8, 5, "屏幕自检 320x240", TFT_WHITE, RGB(10, 24, 70), F_CN);

  const uint16_t bars[6] = {TFT_RED,  TFT_GREEN,   TFT_BLUE,
                            TFT_CYAN, TFT_MAGENTA, TFT_YELLOW};
  const int bw = SCR_W / 6;
  for (int i = 0; i < 6; i++) g->fillRect(i * bw, 30, bw, 30, bars[i]);

  g->fillRect(0, 60, SCR_W, 112, TFT_BLACK);
  for (int x = 0; x < SCR_W; x += 20)
    g->drawFastVLine(x, 60, 112, RGB(30, 46, 30));
  for (int y = 60; y < 172; y += 20)
    g->drawFastHLine(0, y, SCR_W, RGB(30, 46, 30));
  g->drawRect(0, 60, SCR_W, 112, TFT_WHITE);
  g->drawCircle(SCR_W / 2, 116, 42, TFT_CYAN);
  g->drawLine(0, 60, SCR_W - 1, 171, RGB(0, 150, 90));
  g->drawLine(0, 171, SCR_W - 1, 60, RGB(0, 150, 90));

  g->fillRect(0, 172, SCR_W, SCR_H - 172, TFT_BLACK);
  char buf[48];
  // 【坑】含中文的行绝不能传 F_XS / F_SM —— 内置字模只有 ASCII，汉字整段被吞掉。
  // 这里原来是 F_XS，"字库 7448 字 / 20px" 在屏上显示成 "    7448    / 20px"。
  // 第 1 行纯 ASCII（33 字符 × 8px = 264，16px Font2 排得下），后两行走 20px 点阵。
  snprintf(buf, sizeof(buf), "PSRAM:%uK Flash:%uM Heap:%uK",
           ESP.getPsramSize() / 1024, ESP.getFlashChipSize() / 1048576,
           ESP.getFreeHeap() / 1024);
  txt(4, 173, buf, TFT_LIGHTGREY, TFT_BLACK, F_SM);
  snprintf(buf, sizeof(buf), "字库 %lu 字 / 20px", (unsigned long)cjk::glyphCount());
  txt(4, 192, buf, TFT_LIGHTGREY, TFT_BLACK, F_CN);
  txt(4, 216, touchReady ? "触摸：已校准" : "触摸：未校准",
      touchReady ? TFT_GREEN : TFT_ORANGE, TFT_BLACK, F_CN);
  flush();
}

void ui::drawDiag(const PrinterState &s, const char *ip, const char *sn,
                  const char *printer, uint32_t reports, uint32_t lastSize,
                  uint32_t heapKB) {
  if (!g) return;
  clearAll(C_BG);

  drawStatusBar(s, "网络诊断");

  char buf[64];
  // 20px 字号下两列排不开（一行只能 16 字），改成"标签 + 值"单行式
  snprintf(buf, sizeof(buf), "WiFi %s", ip);
  txt(8, 38, buf, C_FG, C_BG, F_CN);
  snprintf(buf, sizeof(buf), "SN   %s", sn);
  txt(8, 64, buf, C_FG, C_BG, F_CN);
  snprintf(buf, sizeof(buf), "打印 %s", printer);
  txt(8, 90, buf, C_FG, C_BG, F_CN);

  snprintf(buf, sizeof(buf), "报文 %lu 条 · %lu B",
           (unsigned long)reports, (unsigned long)lastSize);
  txt(8, 116, buf, C_BLUE, C_BG, F_CN);
  snprintf(buf, sizeof(buf), "内存 %lu KB", (unsigned long)heapKB);
  txt(8, 142, buf, C_FG, C_BG, F_CN);

  g->drawFastHLine(0, 168, SCR_W, C_LINE);
  txt(8, 176, "1-7 切状态  a 耗材  s 自检", C_DIM, C_BG, F_CN);
  txt(8, 202, "r 重绘  p 重发  v 报文开关", C_DIM, C_BG, F_CN);
  flush();
}
