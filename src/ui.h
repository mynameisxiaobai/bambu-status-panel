/**
 * ui.h —— 屏幕绘制层
 *
 * 对外只有四个函数，main.cpp 不直接调用 tft.xxx。
 * 屏幕文字：TFT_eSPI 内置字体只有 ASCII，中文要另烧 vlw 字库（见设计文档 §9.2），
 *          所以 M2 全部用英文标签，字库做好后只改本文件里的字符串常量。
 */
#pragma once
#include <TFT_eSPI.h>
#include "model.h"

namespace ui {

// 初始化：绑定 tft 对象、建离屏画布、清屏
void begin(TFT_eSPI *t);

// 当前实际绘制目标（离屏画布；分配失败时就是面板本身）。
// 中文字库必须绑定它，否则字会直接画到面板上、又被下一次推图覆盖。
TFT_eSPI *canvas();

// 通知渲染层「换页了」：下一帧整屏清底再画。
// 主状态页平时是分区覆盖（省时且不闪），但覆盖不了 AMS / 诊断页画下的
// 卡片底色和横线，切回来会重叠 —— 所以切页时必须整屏清一次。
void pageSwitch();

// 主状态页（含 FINISH / FAILED 变体）。全屏分区重绘，不闪。
void render(const PrinterState &s);

// AMS 页：8 个槽位，2 行 × 4 列
void renderAms(const PrinterState &s);

// 告警详情页：长按状态栏进入。
// 有 HMS 码时给四段码 + 级别 + 处理提示；没有就老实说"当前无告警"。
void renderHms(const PrinterState &s);

// 未配置提示页（NVS 没参数、占位符没改时显示）
void drawNotConfigured();

// 配网引导页（M7）：告诉用户连哪个热点、密码多少、浏览器打开哪个地址。
// clients = 已连上热点的手机数，用来把"等着人连"和"人已连上"区分开 ——
// 用户看到"等待手机连接"会去翻 WiFi 列表，看到"已连接"才会去开浏览器。
void drawPortal(const char *apSsid, const char *apPass, uint8_t clients,
                bool staOK, const char *staIp);

// 硬件自检页（串口 s 切换，排障用）
void drawSelfTest(bool touchReady);

// 显示诊断页（串口 y 切换）。
// 用户说"看不清"时用：把①16px 中文 ②26/48px 数字 ③16 级灰阶 ④1px/4px 棋盘
// 同时摆在一屏上，一眼判断是【字太小】【对比度/背光不够】还是【屏本身】。
void renderProbe();

// 网络诊断页（串口 n 切换，M1 那张面板保留下来）
void drawDiag(const PrinterState &s, const char *ip, const char *sn,
              const char *printer, uint32_t reports, uint32_t lastSize,
              uint32_t heapKB);

// ---- M4：按钮操作反馈 ----
// 点完按钮到打印机真正变状态之间有空窗，这段时间状态栏顶一条反馈。
// 到期后自动失效（不是清屏），调一次 render 就会恢复显示报文里的 note。
void setAction(const char *text, bool ok, uint32_t ms = 2000);
bool actionActive();

// ---- 配网按钮的二次确认态 ----
// 未连接打印机时，主状态页左下角按钮变成「配网」，点两次才真重启进配网。
void setPortalArmed(bool armed);
bool portalArmed();

// ---- 夜间亮度（M4.6） ----
// 0 正常 / 1 较暗 / 2 很暗。整套配色按比例压暗，**背光本身不变**。
// 想真调背光得改硬件占 GPIO4，见设计文档 §2。
void setBrightness(uint8_t level);
uint8_t brightness();

// ---- 屏驱动休眠 ----
// 只关 ILI9341 的显示与面板驱动，不关背光（LED 仍接 3V3，暗处会漏光）。
// 亮：SLPOUT，等 120ms，再 DISPON。灭：DISPOFF，再 SLPIN。
// 不碰离屏画布，唤醒后由调用方置脏、把上一帧重新推上去。
void setPanelOn(bool on);

// "停止"的二次确认态：true 时按钮变成实心红的「确认停止」
void setStopArmed(bool armed);
bool stopArmed();

// ---- 排版自检 ----
// 返回离屏画布首地址 + 尺寸，用于串口整帧导出（tools/dump_frame.py）。
// 改完布局又看不到屏的时候，把这一帧还原成 PNG 逐像素核对，比拍照靠谱。
// 没有离屏画布（分配失败）时返回 nullptr。
const uint16_t *frameBuffer(int &w, int &h);

}  // namespace ui
