/**
 * ============================================================
 *  ESP32-S3 N16R8 + ILI9341 + 拓竹 X2D  ──  M3 阶段固件
 * ------------------------------------------------------------
 *  M1 确认字段 → M2 画界面 → M3 把真实报文接进界面。
 *
 *  M3 的边界：只做「报文 → PrinterState」。渲染层不动，
 *  所以 ui.cpp 一行没改，界面和服务端脱钩这件事是当初分层换来的。
 *
 *  数据源默认是**真实**的（gMock = false）。想看界面动画时
 *  串口发 m 切到模拟数据，再发一次切回来。
 *
 *  串口指令（115200）：
 *    1..7  切模拟状态：1空闲 2预热 3打印中 4暂停 5自停 6完成 7失败
 *    m     模拟数据 / 真实数据 切换
 *    j     打印当前数据模型（核对字段用）
 *    a     AMS 页        n  网络诊断页      s  自检页
 *    r     重绘          p  重发 pushall    v  报文 dump 开关
 *    k     跳变抓包（状态一变 dump 整条报文，PAUSE 分析用）
 *    i     打印配置      c  重新校准触摸
 *    F     整帧 PNG 数据源导出（配 tools/dump_frame.py）
 *    D     离线稳定性记录导出（配 tools/soak_dump.py，电脑关机期间靠它补数据）
 *    Z     清空芯片里的离线记录（起跑前用一次）
 *    w     重启进配网模式（手机连 X2D-Screen-xxxx 打开 192.168.4.1）
 *    C     清空配网页存进 NVS 的配置，退回 config.h 的硬编码值
 *    o     立刻灭屏 / 点亮（空闲验收用；开始打印会再次点亮）
 * ============================================================
 */
#include <Arduino.h>
#include <esp_system.h>
#include <TFT_eSPI.h>
#include <Preferences.h>

#include "config.h"
#include "bambu_mqtt.h"
#include "cjk.h"
#include "model.h"
#include "parser.h"
#include "ui.h"
#include "soak_store.h"
#include "wifi_portal.h"

#ifndef ENABLE_TOUCH
#define ENABLE_TOUCH 1
#endif

#define SCR_W 320
#define SCR_H 240

// 按钮行几何，和 ui.cpp 保持一致（触摸命中用）
static constexpr int BTN_Y   = 208;
static constexpr int BTN_H   = 30;
static constexpr int BTN_W   = 96;
static constexpr int BTN_X0  = 8;
static constexpr int BTN_GAP = 8;

TFT_eSPI    tft = TFT_eSPI();
Preferences prefs;
AppConfig   gCfg;

uint16_t calData[5] = {300, 3600, 300, 3600, 7};
bool     touchReady = false;
bool     gReady     = false;   // 配置齐全、MQTT 已启动
bool     gVerbose   = false;   // 报文自动 dump（M2 默认关，省串口带宽）

// ---------------- 跳变抓包（串口 k）----------------
// 用途：只抓"状态发生变化"的那几条完整报文，用来离线分析 PAUSE 这类
// 罕见状态里到底有哪些字段。开着 v（逐条 dump）抓 5 分钟会灌出 2 MB 串口
// 数据，而且 115200 下每条 8.6 KB 要 0.75 秒，会把 loop 卡成狗。
// 这里改成：状态一变就抓 1 条，再跟 3 条（PAUSE 后 print_error / hms
// 往往晚一两秒才补上，只抓跳变那一帧会漏）。
static bool     gCapture     = false;  // 跳变抓包开关
static bool     gCapBaseDone = false;  // 开抓后是否已存过基线（第一条）
static uint8_t  gCapFollow   = 0;      // 跳变之后还要再跟抓几条
static PState   gCapPrev     = PState::IDLE;

// ---------------- M5：复位归因 ----------------
// 72 小时连续跑最怕的是"静默重启"：屏看着正常，但 uptime 从 0 重新数，
// 事后翻日志只知道重启过、不知道为什么。ESP32 的复位原因（掉电、硬件看门狗、
// 内核 panic、软件重启）是能在启动瞬间问出来的，不问就永远丢了。
//
// 启动计数原来放 RTC 内存：软复位/看门狗复位都不会清，只有彻底断电才归零。
// 但实测恰恰是"彻底断电"最常见（电脑关机 -> USB 断电），一断电 RTC 域一起清，
// 每次冷启动 count 都回到 1，"累计启动"这个指标等于失效。
// 改存 NVS：断电、烧录、看门狗都不丢，只有擦整片 flash 才归零。
RTC_DATA_ATTR static uint32_t sBootCount = 0;

static const char *resetReasonStr(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:   return "POWERON";    // 冷启动
    case ESP_RST_EXT:       return "EXT";        // 外部复位脚 / EN 键
    case ESP_RST_SW:        return "SW";         // esp_restart()
    case ESP_RST_PANIC:     return "PANIC";      // 异常/断言，看 backtrace
    case ESP_RST_INT_WDT:   return "INT_WDT";    // 中断看门狗
    case ESP_RST_TASK_WDT:  return "TASK_WDT";   // 任务看门狗（loop 卡死）
    case ESP_RST_WDT:       return "WDT";        // 其它看门狗
    case ESP_RST_BROWNOUT:  return "BROWNOUT";   // 供电跌落 —— 线材/电源问题
    case ESP_RST_SDIO:      return "SDIO";
    default:                return "UNKNOWN";
  }
}

// ---------------- 页面 / 数据源 ----------------
enum class Page : uint8_t { Main, Ams, Diag, SelfTest, Hms, Probe };
static Page     gPage    = Page::Main;
// M3 起默认走真实数据：开机就是打印机的实际状态。
// 想看界面动画时串口发 m 切到模拟数据，再发一次切回来。
static bool     gMock    = false;  // true = 模拟数据
static uint8_t  gMockIdx = 2;      // 模拟播放的起点（打印中）
static PrinterState gSt;           // 当前渲染用的状态
static bool     gDirty   = true;
// AMS 页内容指纹。AMS 页一帧要整屏清 76800 像素 + 8 张卡片 + 整屏 SPI 推送
// （约 45ms），而料卷信息十几分钟才变一次，2 秒一轮纯属白刷。
// 改成"进入必画一次，之后指纹变了才画"：换料 / 换卷 / 余量跳动照样立刻反映，
// 静态时一帧都不多画。不能用"只在进入时画"——多色打印自动换料那一下
// tray_now 会变，正好是盯着这页看的时刻。
static uint32_t gAmsSig  = 0;

// ---- 完成页 5 分钟自动回待机 ----
// 打印完了没人管，屏不该一直占着"已完成"和那条绿色横线。
// 注意：不改 gSt.state —— 那是打印机的真实状态，改了会让按钮逻辑按错误的
// 前置条件发指令。这里只在**渲染**时换一份待机视图的副本，温度 / WiFi / AMS
// 仍是实时值，看起来就是正常的待机页。
static constexpr uint32_t FINISH_HOLD_MS = 5UL * 60 * 1000;
static uint32_t gFinishAt = 0;      // 进入完成页的时刻，0 = 当前不在完成页
static bool     gIdleAfter = false; // true = 完成页已超时，按待机渲染

// ---- 灭屏待机 ----
// 不做深睡眠：WiFi/MQTT 必须留着，才能在开始打印时自己亮回来。
// 背光仍接 3V3，这里只让 ILI9341 休眠并停掉推屏。
static constexpr uint32_t IDLE_BLANK_MS    = 30UL * 60 * 1000;
static constexpr uint32_t OFFLINE_BLANK_MS = 60UL * 1000;
static bool     gPanelAsleep  = false;
static uint32_t gIdleSince    = 0;  // 进入“无任务”的时刻，0 = 还没开始计
static uint32_t gOfflineSince = 0;  // 打印机持续离线的起点，0 = 当前不算离线

static const PrinterState &idleView(const PrinterState &s) {
  static PrinterState v;
  v = s;
  v.state      = PState::IDLE;
  v.percent    = 0;
  v.file[0]    = '\0';
  v.layer      = 0;
  v.layers     = 0;
  v.elapsedMin = 0;
  v.remainMin  = 0;
  v.hms        = false;
  v.hmsCount   = 0;
  v.note[0]    = '\0';
  return v;
}

// ---------------- M4：按钮指令 ----------------
// 按钮点下去不是"publish 成功就完事"：broker 收下 ≠ 打印机执行。
// 所以发完先挂一个 pending，等两件事之一：
//   ① report 回来的 result 回执（parser 记着，按 sequence_id 配对）
//   ② 状态真的变了（证据更硬，有时候比回执还早到）
// 5 秒都没等到就报"无响应" —— 不能让用户对着屏猜到底按下没有。
struct CmdPending {
  bool     on   = false;
  uint32_t seq  = 0;
  uint32_t atMs = 0;
  PState   from = PState::IDLE;   // 发送时的状态，变了就算生效
  char     name[16] = "";
};
static CmdPending gCmd;
static uint32_t   gStopArmAt = 0;   // 停止按钮武装时刻，0 = 未武装
static uint32_t   gPortalArmAt = 0; // 配网按钮武装时刻，0 = 未武装
static bool       sActWas    = false;  // 上一轮的 actionActive，用于检测到期

#define CMD_TIMEOUT_MS 5000
#define STOP_ARM_MS    4000
#define PORTAL_ARM_MS  5000

// ============================================================
//  模拟数据
// ============================================================

static void mockFill(uint8_t idx, float pct) {
  memset(&gSt, 0, sizeof(gSt));
  gSt.connected = true;
  gSt.wifiBars  = 4;
  gSt.percent   = (uint8_t)pct;
  gSt.layers    = 176;
  gSt.chamber   = 34;
  strcpy(gSt.file, "TEST10CORRECT.3mf");

  // 一条 2 小时 12 分、176 层的任务，按百分比折算
  gSt.elapsedMin = (uint16_t)(pct * 1.32f);
  gSt.remainMin  = (uint16_t)((100 - pct) * 1.32f);
  gSt.layer      = (uint16_t)(pct * 1.76f);
  if (gSt.layer > gSt.layers) gSt.layer = gSt.layers;

  switch (idx) {
    case 0:  // IDLE
      gSt.state = PState::IDLE;
      gSt.percent = 0;
      gSt.remainMin = 0;
      gSt.elapsedMin = 0;
      gSt.layer = 0;
      gSt.layers = 0;
      gSt.file[0] = 0;
      gSt.noz[0] = 27; gSt.noz[1] = 27;
      gSt.bed = 26;
      gSt.chamber = 26;
      break;

    case 1:  // PREPARE（预热中，环显示加热进度）
      gSt.state = PState::PREPARE;
      gSt.percent = 62;
      gSt.remainMin = 0;      // 预热阶段报文里没有剩余时间，显示 --
      gSt.elapsedMin = 0;
      gSt.noz[0] = 180; gSt.nozTgt[0] = 220;
      gSt.noz[1] = 45;  gSt.nozTgt[1] = 25;
      gSt.bed = 55; gSt.bedTgt = 60;
      strcpy(gSt.note, "加热中");
      break;

    case 2:  // RUNNING
      gSt.state = PState::RUNNING;
      gSt.noz[0] = 219 + (pct / 50.0f); gSt.nozTgt[0] = 220;
      gSt.noz[1] = 76;  gSt.nozTgt[1] = 25;     // 副喷嘴待机
      gSt.bed = 60; gSt.bedTgt = 60;
      gSt.note[0] = 0;                          // 运行中状态栏不附加说明
      break;

    case 3:  // PAUSE_USER
      gSt.state = PState::PAUSE_USER;
      gSt.noz[0] = 219; gSt.nozTgt[0] = 220;
      gSt.noz[1] = 74;  gSt.nozTgt[1] = 25;
      gSt.bed = 60; gSt.bedTgt = 60;
      strcpy(gSt.note, "由你暂停");
      break;

    case 4:  // PAUSE_MACHINE
      gSt.state = PState::PAUSE_MACHINE;
      gSt.noz[0] = 218; gSt.nozTgt[0] = 220;
      gSt.noz[1] = 73;  gSt.nozTgt[1] = 25;
      gSt.bed = 60; gSt.bedTgt = 60;
      gSt.hms = true; gSt.hmsCount = 1;
      strcpy(gSt.note, "缺料 · 检查 AMS");
      break;

    case 5:  // FINISH
      gSt.state = PState::FINISH;
      gSt.percent = 100;
      gSt.layer = gSt.layers;
      gSt.elapsedMin = 92;
      gSt.remainMin = 0;
      gSt.noz[0] = 39; gSt.noz[1] = 34;
      gSt.bed = 36;
      gSt.chamber = 31;
      strcpy(gSt.note, "");
      break;

    case 6:  // FAILED
      gSt.state = PState::FAILED;
      gSt.percent = 61;
      gSt.noz[0] = 42; gSt.noz[1] = 30;
      gSt.bed = 44;
      gSt.hms = true; gSt.hmsCount = 2;
      // 用 2026-11-30 真机抓到的码，模拟也要覆盖"有码"的排版分支
      gSt.hmsAttr = 0x05000200;
      gSt.hmsCode = 0x00010007;
      gSt.failReason = 50348044;
      strcpy(gSt.note, "0300-8010 热端异常");
      break;
  }

  // AMS 8 槽（模拟 5 个有料）
  struct { uint16_t c; const char *t; uint8_t r; } m[8] = {
      {0xF800, "PLA", 68}, {0x07E0, "PLA", 22}, {0x001F, "PETG", 91},
      {0xFD20, "ABS", 45}, {0xFFFF, "PLA", 12}, {0, "", 0},
      {0, "", 0},          {0, "", 0}};
  for (int i = 0; i < 8; i++) {
    gSt.ams[i].present     = (m[i].r > 0);
    gSt.ams[i].color       = m[i].c;
    gSt.ams[i].remain      = m[i].r;
    gSt.ams[i].remainValid = (m[i].r > 0);
    if (m[i].t[0]) snprintf(gSt.ams[i].type, sizeof(gSt.ams[i].type), "%s", m[i].t);
  }
  gSt.amsCount = 5;

  // 文件名行右侧的"当前耗材"：取第一个有料的槽
  // （M3 应该按 ams.tray_now 取真正在用的那一槽，mock 阶段取第一个够了）
  gSt.matSet = false;
  for (int i = 0; i < 8; i++) {
    if (gSt.ams[i].present) {
      gSt.matSet   = true;
      gSt.matColor = gSt.ams[i].color;
      snprintf(gSt.matName, sizeof(gSt.matName), "%s", gSt.ams[i].type);
      break;
    }
  }
}

// 真实数据的"链路状态"部分（温度/进度/AMS 这些由 parser 填）。
// 每次 tick 调一次，保证圆点和信号格跟得上 WiFi 的实时变化。
static void realRefresh() {
  const bool    wasConn = gSt.connected;
  const uint8_t wasBars = gSt.wifiBars;

  gSt.connected = bambu::mqttOK() && bambu::lastReportAgeMs() < 15000;
  int r = bambu::rssi();
  gSt.wifiBars = (r > -55) ? 4 : (r > -65) ? 3 : (r > -75) ? 2 : (r ? 1 : 0);

  // 断线 / 恢复、信号格变化都不是报文驱动的 —— 打印机一关机报文就停了，
  // parser::consume 再也不会返回 true，屏会永远停在最后一次在线画面
  //（RUNNING 断电 = 冻在"打印中 78%"，看着像死机）。这里按边沿补一次重绘。
  if (wasConn != gSt.connected || wasBars != gSt.wifiBars) {
    if (gPage == Page::Main) gDirty = true;
  }

  // 连回打印机后配网按钮消失，武装态也跟着撤掉，避免残留到下次断线误触发
  if (gSt.connected && gPortalArmAt) {
    gPortalArmAt = 0;
    ui::setPortalArmed(false);
    gDirty = true;
  }
}

// ============================================================
//  绘制调度
// ============================================================

// AMS 页内容指纹（FNV-1a）。只覆盖真正画在屏上的字段：
// present / 颜色 / 料型 / 余量 / 余量是否有效，外加"当前用哪卷"的 amsActive。
static uint32_t amsSignature(const PrinterState &s) {
  uint32_t h = 2166136261u;
  auto mix = [&h](uint32_t v) { h = (h ^ v) * 16777619u; };
  mix(s.amsActive);
  for (int i = 0; i < 8; i++) {
    const AmsSlot &a = s.ams[i];
    mix(a.present ? 1u : 0u);
    mix(a.color);
    mix(a.remain);
    mix(a.remainValid ? 1u : 0u);
    for (const char *p = a.type; *p; p++) mix((uint8_t)*p);
  }
  return h;
}

static void redraw() {
  if (!gReady) return;

  // 页面变化时通知渲染层下一帧整屏清底。主状态页平时是分区覆盖，
  // 盖不掉 AMS / 诊断页留下的卡片底色和横线，切回来就会重叠。
  static Page lastPage = Page::Main;
  if (gPage != lastPage) {
    lastPage = gPage;
    ui::pageSwitch();
  }

  uint32_t t0 = millis();
  switch (gPage) {
    case Page::Main:
      ui::render(gIdleAfter ? idleView(gSt) : gSt);
      break;
    case Page::Ams:
      ui::renderAms(gSt);
      gAmsSig = amsSignature(gSt);   // 画完记下指纹，之后同内容不再重画
      break;
    case Page::Diag: {
      char ip[20], pr[28];
      snprintf(ip, sizeof(ip), "%s", bambu::wifiOK()
                                          ? bambu::localIP().toString().c_str()
                                          : "not connected");
      snprintf(pr, sizeof(pr), "%s:%d", gCfg.ip, MQTT_PORT);
      ui::drawDiag(gSt, ip, gCfg.sn, pr, bambu::reportCount(),
                   bambu::lastReportSize(), ESP.getFreeHeap() / 1024);
      break;
    }
    case Page::SelfTest:
      ui::drawSelfTest(touchReady);
      break;
    case Page::Hms:
      ui::renderHms(gSt);
      break;
    case Page::Probe:
      ui::renderProbe();
      break;
  }
  gDirty = false;

  static uint8_t dbg = 0;
  if (dbg < 4) {                     // 头几帧报一次耗时，确认推图没把 loop 拖死
    dbg++;
    Serial.printf("[draw] %lu ms\n", (unsigned long)(millis() - t0));
  }
}

// ============================================================
//  M4：按钮指令（暂停 / 继续 / 停止）
// ============================================================

// 把指令发出去，并挂上 pending
static void doSend(bambu::PrintCmd c) {
  const char *nm = bambu::cmdName(c);

  // 不能只看 mqttOK()：打印机断电后 TCP 半开，PubSubClient 要等 keepAlive(30s)
  // 心跳失败才认掉线。这段"假在线"窗口里 publish 会写进半开 socket 并返回成功，
  // 用户看到「已发送…」，5 秒后再变「无响应」。用报文年龄一起判，直接说清楚。
  if (!bambu::mqttOK() || bambu::lastReportAgeMs() > 15000) {
    ui::setAction("未连接打印机", false);
    gDirty = true;
    Serial.printf("[btn] %s 未发送：链路已断（mqtt=%d age=%lu）\n", nm,
                  bambu::mqttOK() ? 1 : 0,
                  (unsigned long)bambu::lastReportAgeMs());
    return;
  }

  if (!bambu::sendCommand(c)) {
    ui::setAction("发送失败", false);
    gDirty = true;
    return;
  }

  gCmd.on   = true;
  gCmd.seq  = bambu::lastSeq();
  gCmd.atMs = millis();
  gCmd.from = gSt.state;
  snprintf(gCmd.name, sizeof(gCmd.name), "%s", nm);

  // 1.5 秒的临时反馈；真正确认之后会被 cmdDone 覆盖成结果
  ui::setAction("已发送…", true, 1500);
  gDirty = true;
}

// 停止是不可逆的（当前打印直接作废），必须点两次
static void armOrStop() {
  if (gStopArmAt && millis() - gStopArmAt <= STOP_ARM_MS) {
    gStopArmAt = 0;
    ui::setStopArmed(false);
    doSend(bambu::PrintCmd::Stop);
    return;
  }
  gStopArmAt = millis();
  ui::setStopArmed(true);
  ui::setAction("再按一次停止", false, STOP_ARM_MS);
  gDirty = true;
  Serial.println("[btn] 停止待确认（4 秒内再点一次才发）");
}

// 配网按钮：未连接打印机时左下角出现，点两次才真重启。
// 必须重启不能热切换 —— 跟串口 w 同理：MQTT/TLS 还占着内存，
// 直接 softAP 极易内存不足。存 NVS 标志后由 setup() 统一进配网。
static void armOrPortal() {
  if (gPortalArmAt && millis() - gPortalArmAt <= PORTAL_ARM_MS) {
    gPortalArmAt = 0;
    ui::setPortalArmed(false);
    ui::setAction("重启进配网…", true, 3000);
    gDirty = true;
    Serial.println("[btn] 配网已确认 -> 存标志并重启");
    portal::requestOnNextBoot();
    delay(300);
    ESP.restart();
    return;
  }
  gPortalArmAt = millis();
  ui::setPortalArmed(true);
  ui::setAction("再按一次配网", false, PORTAL_ARM_MS);
  gDirty = true;
  Serial.println("[btn] 配网待确认（5 秒内再点一次才重启）");
}

static void cmdDone(bool ok, const char *msg) {
  Serial.printf("[btn] %s -> %s\n", gCmd.name, msg);
  gCmd.on = false;
  ui::setAction(msg, ok, 2200);
  gDirty = true;
}

// 每轮 loop 调：处理回执 / 状态变化 / 超时 / 反馈到期后的还原
static void pollCmd() {
  // 停止按钮的武装态 4 秒没人理就自动解除，免得下次误点直接停
  if (gStopArmAt && millis() - gStopArmAt > STOP_ARM_MS) {
    gStopArmAt = 0;
    ui::setStopArmed(false);
    gDirty = true;
  }
  // 配网武装态 5 秒没人理就自动解除，免得下次误点直接把设备重启进配网
  if (gPortalArmAt && millis() - gPortalArmAt > PORTAL_ARM_MS) {
    gPortalArmAt = 0;
    ui::setPortalArmed(false);
    gDirty = true;
  }

  // 反馈到期：状态栏要从"已暂停"之类还原成报文里的 note，得重绘一次
  bool actNow = ui::actionActive();
  if (sActWas && !actNow) gDirty = true;
  sActWas = actNow;

  if (!gCmd.on) return;

  // ① 状态真的变了 —— 最硬的证据，不用等回执
  if (gSt.state != gCmd.from) {
    if      (!strcmp(gCmd.name, "pause"))  cmdDone(true, "已暂停");
    else if (!strcmp(gCmd.name, "resume")) cmdDone(true, "已继续");
    else                                   cmdDone(true, "已停止");
    return;
  }

  // ② 指令回执（按 sequence_id 配对，防止把上一条的回执当成本条的）
  const parser::CmdResult &r = parser::lastCmdResult();
  if (r.atMs >= gCmd.atMs && r.seq == gCmd.seq) {
    cmdDone(r.ok, r.ok ? "已执行" : "指令被拒绝");
    return;
  }

  // ③ 超时
  if (millis() - gCmd.atMs > CMD_TIMEOUT_MS) cmdDone(false, "指令无响应");
}

// ============================================================
//  灭屏待机
// ============================================================

// 在线时这些状态要给人看，不进 30 分钟倒计时。
// 打印机掉线时 connected 为 false，这条不再拦住“关机灭屏”。
static bool keepsLit(const PrinterState &s) {
  if (!s.connected) return false;
  if (s.hms) return true;
  switch (s.state) {
    case PState::PREPARE:
    case PState::RUNNING:
    case PState::PAUSE_USER:
    case PState::PAUSE_MACHINE:
    case PState::FAILED:
      return true;
    default:
      return false;
  }
}

static void panelSleep(const char *why) {
  if (gPanelAsleep) return;
  ui::setPanelOn(false);
  gPanelAsleep = true;
  Serial.printf("[scr] sleep %s\n", why);
}

static void panelWake(const char *why) {
  if (!gPanelAsleep) return;
  ui::setPanelOn(true);
  gPanelAsleep = false;
  gDirty = true;
  Serial.printf("[scr] wake %s\n", why);
}

// 点亮或亮着时有触摸：空闲 30 分钟重算。
// 打印机仍关机时，离线 1 分钟也重算，好让人临时看一眼“未连接”。
static void armLookTimer() {
  const uint32_t now = millis();
  gIdleSince = now;
  if (!gMock && bambu::wifiOK() && !gSt.connected) gOfflineSince = now;
  else gOfflineSince = 0;
}

static void pollBlank() {
  const uint32_t now = millis();
  // 模拟数据把 connected 填真，只走空闲/完成那条，不把“模拟”当成打印机关机。
  const bool printerOff = !gMock && bambu::wifiOK() && !gSt.connected;

  if (keepsLit(gSt)) {
    gIdleSince = 0;
    gOfflineSince = 0;
    panelWake("job");
    return;
  }

  if (printerOff) {
    if (gOfflineSince == 0) gOfflineSince = now;
    gIdleSince = 0;
    if (!gPanelAsleep && (uint32_t)(now - gOfflineSince) >= OFFLINE_BLANK_MS) {
      panelSleep("offline");
    }
    return;
  }

  // 在线空闲/完成，或本机 WiFi 还没连上（不按“打印机关机”灭，90 秒进配网那条不动）。
  gOfflineSince = 0;
  if (gIdleSince == 0) gIdleSince = now;
  if (!gPanelAsleep && (uint32_t)(now - gIdleSince) >= IDLE_BLANK_MS) {
    panelSleep("idle");
  }
}

// ============================================================
//  触摸
// ============================================================

#if ENABLE_TOUCH
static bool calValid() {
  return (calData[4] <= 3) && (calData[1] > 200) && (calData[3] > 200);
}

static void loadCalibration() {
  prefs.begin("touch", true);
  bool ok = (prefs.getBytesLength("cal") == sizeof(calData));
  if (ok) prefs.getBytes("cal", calData, sizeof(calData));
  prefs.end();

  ok = ok && calValid();
  touchReady = ok;
  if (ok) {
    tft.setTouch(calData);
    Serial.printf("[2] 已加载校准: %u,%u %u,%u rot=%u\n",
                  calData[0], calData[1], calData[2], calData[3], calData[4]);
  } else {
    Serial.println("[2] 无有效校准数据 —— 发 c 校准触摸");
  }
}

static void runCalibration() {
  tft.fillScreen(TFT_BLACK);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.setTextFont(2);
  tft.setCursor(8, 8);
  tft.print("Tap the arrows");
  Serial.println("[校准] 用笔尖点四个箭头正中心...");

  tft.calibrateTouch(calData, TFT_MAGENTA, TFT_BLACK, 15);

  prefs.begin("touch", false);
  prefs.putBytes("cal", calData, sizeof(calData));
  prefs.end();

  tft.setTouch(calData);
  touchReady = true;
  Serial.printf("[校准] 完成: %u,%u %u,%u rot=%u\n",
                calData[0], calData[1], calData[2], calData[3], calData[4]);
}

// 返回按钮序号（0/1/2），没点中返回 -1
static int hitButton(int x, int y) {
  if (y < BTN_Y - 4 || y > BTN_Y + BTN_H + 4) return -1;
  for (int i = 0; i < 3; i++) {
    int bx = BTN_X0 + i * (BTN_W + BTN_GAP);
    if (x >= bx - 2 && x <= bx + BTN_W + 2) return i;
  }
  return -1;
}

// 触摸：所有动作统一在"抬手"那一刻判决 —— 按下时无法区分"点一下"和"划一下"，
// 若按下就执行按钮，从「暂停」上划过去会真的把打印停了。
// （历史坑：早期每轮 loop 只要手指还在屏上就重判一次按钮，按着「耗材」会在主状态页
//   和 AMS 页之间疯狂来回切，屏一直在闪。那是逻辑问题，不是显示问题。）
//
// 三种手势：
//   · 短点（抬手时位移 < 40px）        → 普通点击：按钮 / 返回上一页
//   · 长按 0.7 秒（从顶部按下）        → 进告警详情页
//   · 横向划动 ≥ 40px 且明显大于纵向  → 切页：左划进 AMS，右划回主状态
//
// 长按与划动都以"按下坐标"为起点算，手指轻微挪动不会中途失效；
// 划动一旦成立就吞掉这次按下，不再触发按钮。
static constexpr int      TOP_ZONE_H = 54;    // 状态栏 28 + 文件名行 26，手势判定区
static constexpr uint32_t LONG_MS    = 700;   // 长按阈值
static constexpr int      SWIPE_MIN  = 40;    // 横向划动阈值（px）

// ============================================================
//  夜间亮度（三档，存在 NVS 里，断电不丢）
// ============================================================
// 说明：这只是把画面配色压暗，**背光本身不会变**（背光是直接吃 3V3 的）。
// 想真调背光要动 GPIO4 加三极管，见设计文档 §2。
static const char *const BR_NAME[3] = {"亮度 正常", "亮度 较暗", "亮度 很暗"};

static void cycleBrightness() {
  uint8_t b = (uint8_t)((ui::brightness() + 1) % 3);
  ui::setBrightness(b);

  prefs.begin("sys", false);
  prefs.putUChar("bright", b);
  prefs.end();

  ui::setAction(BR_NAME[b], true, 1500);
  gDirty = true;
  Serial.printf("[btn] 亮度 -> %u (%s)\n", (unsigned)b, BR_NAME[b]);
}

// 点击（非划动）落点处理：按下时把页面和坐标存下来，抬手时再按当时的页面判。
// 这样页面在按住期间变了也不会串味。
static void handleTap(Page page, uint16_t x, uint16_t y) {
  if (page == Page::Hms) {
    // 右下角 = 清除告警（只有真能清的时候才发），其余任意位置返回
    const bool canClear = gSt.hms || gSt.state == PState::FAILED;
    if (canClear && y >= BTN_Y - 6 && x >= 160) {
      doSend(bambu::PrintCmd::ClearError);
    }
    gPage  = Page::Main;
    gDirty = true;
    return;
  }

  if (page == Page::Ams) {           // AMS 页点任意位置返回
    gPage  = Page::Main;
    gDirty = true;
    return;
  }
  if (page != Page::Main) return;    // 诊断/自检页不响应

  // 未连接：按钮行被换成「配网 / 耗材」，其余按钮此时发不出去，点了也不该有反应。
  // 这段必须放在 FINISH / FAILED 特判之前 —— 断线时那两个状态是冻结的最后一帧，
  // 不能让它们挡住配网这个唯一能解决问题的入口。
  if (!gSt.connected) {
    int b = hitButton(x, y);
    if (b == 0) {
      armOrPortal();
    } else if (b == 2) {
      gPage  = Page::Ams;
      gDirty = true;
    }
    return;
  }

  // 完成页（含 5 分钟后的待机视图）没有按钮，点任意位置回主状态页
  if (gSt.state == PState::FINISH) {
    gPage  = Page::Main;
    gDirty = true;
    return;
  }

  int b = hitButton(x, y);
  if (b < 0) return;

  if (b == 2) {
    gPage  = Page::Ams;
    gDirty = true;
    return;
  }

  // 失败页只留了「清除」一个真按钮：发 clean_print_error 把红色 HMS 清掉
  if (gSt.state == PState::FAILED) {
    if (b == 0) doSend(bambu::PrintCmd::ClearError);
    return;
  }

  // 同一个 slot 在不同状态下含义不同，必须和 ui.cpp 的 drawButtonsFor 对齐：
  //   RUNNING   0=暂停  1=停止
  //   PAUSE     0=继续  1=停止
  //   PREPARE           1=停止
  switch (gSt.state) {
    case PState::RUNNING:
      if      (b == 0) doSend(bambu::PrintCmd::Pause);
      else if (b == 1) armOrStop();
      break;
    case PState::PAUSE_USER:
    case PState::PAUSE_MACHINE:
      if      (b == 0) doSend(bambu::PrintCmd::Resume);
      else if (b == 1) armOrStop();
      break;
    case PState::PREPARE:
      if (b == 1) armOrStop();
      break;
    default:   // IDLE 等没有 0/1 号按钮的状态，点了也不该有反应
      break;
  }
}

static void handleTouch() {
  static bool     sDown     = false;   // 本次按下是否还在手上
  static uint32_t sUpAt     = 0;       // 抬起时刻，用于抖动过滤
  static uint32_t sDownAt   = 0;       // 按下时刻，长按计时
  static uint16_t sDownX    = 0;       // 按下点（长按/划动都以它为起点）
  static uint16_t sDownY    = 0;
  static int16_t  sDxPeak   = 0;       // 按住期间横向峰值位移（带符号）
  static int16_t  sDyPeak   = 0;       // 纵向峰值位移（取绝对值最大的那次）
  static bool     sLongDone = false;   // 这次按下已经触发过长按
  static bool     sTopTap   = false;   // 这次按下是"点在主状态页顶部"
  static bool     sSwallow  = false;   // 这次按下只用来点亮，抬手不算按钮
  static Page     sDownPage = Page::Main;  // 按下时在哪一页

  uint16_t x = 0, y = 0;
  if (!touchReady) return;

  bool down = tft.getTouch(&x, &y, 500);

  // 灭屏期间任意点按只负责点亮。按下那一下就亮，抬手时不再进按钮，
  // 避免从灭屏状态误发出暂停。手指还按着时也不累计划动。
  if (gPanelAsleep) {
    if (down && !sDown) {
      sSwallow  = true;
      sDown     = true;
      sDownAt   = millis();
      sLongDone = true;
      sTopTap   = false;
      sDxPeak   = 0;
      sDyPeak   = 0;
      armLookTimer();
      panelWake("touch");
    } else if (!down) {
      sDown = false;
    }
    return;
  }

  // ---------------- 抬手：这里才做真正的判决 ----------------
  if (!down) {
    if (!sDown) return;
    sDown = false;
    sUpAt = millis();
    if (sSwallow) {
      sSwallow = false;
      sTopTap  = false;
      return;
    }

    const int ax = (sDxPeak < 0) ? -sDxPeak : sDxPeak;
    const int ay = (sDyPeak < 0) ? -sDyPeak : sDyPeak;
    const bool swipe = (ax >= SWIPE_MIN && ax > ay);

    if (swipe) {
      // 只在主状态页 ⇄ AMS 页之间划；其它页不参与手势
      if (sDownPage == Page::Main && sDxPeak < 0) {
        gPage  = Page::Ams;      // 左划 → 进耗材页
        gDirty = true;
      } else if (sDownPage == Page::Ams && sDxPeak > 0) {
        gPage  = Page::Main;     // 右划 → 回主状态页
        gDirty = true;
      }
      Serial.printf("[touch] 划动 dx=%d dy=%d (page=%u) -> page=%d\n",
                    sDxPeak, sDyPeak, (unsigned)sDownPage, (int)gPage);
    } else if (sTopTap && !sLongDone) {
      // 短点状态栏 = 切亮度。只有"按下时就在主状态页顶部、且没按住超过 0.7 秒"
      // 才算数 —— 否则从 AMS 页返回的那一下会连带把亮度也切了。
      cycleBrightness();
    } else if (!sLongDone) {
      handleTap(sDownPage, sDownX, sDownY);
    }
    sTopTap = false;
    return;
  }

  // ---------------- 手指仍在屏上：只累计位移 + 判长按 ----------------
  if (sDown) {
    const int16_t dx = (int16_t)x - (int16_t)sDownX;
    const int16_t dy = (int16_t)y - (int16_t)sDownY;
    if ((dx < 0 ? -dx : dx) > (sDxPeak < 0 ? -sDxPeak : sDxPeak)) sDxPeak = dx;
    if ((dy < 0 ? -dy : dy) > (sDyPeak < 0 ? -sDyPeak : sDyPeak)) sDyPeak = dy;

    if (!sLongDone && sDownY < TOP_ZONE_H && millis() - sDownAt >= LONG_MS) {
      sLongDone = true;
      if (gPage == Page::Main) {
        gPage  = Page::Hms;
        gDirty = true;
        Serial.printf("[touch] 长按状态栏 -> 告警详情 (hms=%d code=%08lX)\n",
                      gSt.hms ? 1 : 0, (unsigned long)gSt.hmsCode);
      }
    }
    return;
  }
  if (millis() - sUpAt < 150) return;       // 抬起后 150ms 内的抖动不算新按下
  // ---------------- 新按下：只记录起点，动作全部留到抬手 ----------------
  // 亮着的时候有触摸就重算灭屏计时，避免盯着耗材页被灭掉。
  armLookTimer();
  sDown     = true;
  sDownAt   = millis();
  sDownX    = x;
  sDownY    = y;
  sDxPeak   = 0;
  sDyPeak   = 0;
  sDownPage = gPage;
  sLongDone = false;
  sTopTap   = (gPage == Page::Main && y < TOP_ZONE_H);

  Serial.printf("[touch] x=%3u y=%3u  page=%d\n", x, y, (int)gPage);
}
#endif

// ============================================================
//  跳变抓包
// ============================================================

// 状态名用 ASCII，方便 PC 端脚本直接当 token 解析
static const char *stateName(PState s) {
  switch (s) {
    case PState::IDLE:          return "IDLE";
    case PState::PREPARE:       return "PREPARE";
    case PState::RUNNING:       return "RUNNING";
    case PState::PAUSE_USER:    return "PAUSE_USER";
    case PState::PAUSE_MACHINE: return "PAUSE_MACHINE";
    case PState::FINISH:        return "FINISH";
    case PState::FAILED:        return "FAILED";
  }
  return "?";
}

// 格式：---BEGIN_CAP <len> <from> <to> <t_ms>---
//      {完整报文}
//      ---END_REPORT---
// 结束标记故意复用 REPORT 的，PC 端现有解析代码不用改。
static void dumpCapture(const char *json, uint32_t len, PState from, PState to) {
  Serial.printf("\n---BEGIN_CAP %lu %s %s %lu---\n",
                (unsigned long)len, stateName(from), stateName(to),
                (unsigned long)millis());
  Serial.write((const uint8_t *)json, len);
  Serial.printf("\n---END_REPORT---\n");
  Serial.flush();
}

// ============================================================
//  串口
// ============================================================

static void handleSerial() {
  while (Serial.available()) {
    char c = Serial.read();
    switch (c) {
      case '1': case '2': case '3': case '4':
      case '5': case '6': case '7': {
        gMockIdx = c - '1';
        gMock = true;
        gPage = Page::Main;
        // 打印中/暂停给一个中间进度，其余状态给 100
        mockFill(gMockIdx, (gMockIdx >= 1 && gMockIdx <= 4) ? 42 : 100);
        gDirty = true;
        Serial.printf("[CMD] 模拟状态 %d\n", gMockIdx);
        break;
      }
      case 'm':
        gMock = !gMock;
        if (gMock) {
          mockFill(gMockIdx, 42);
        } else {
          // 切到真实数据：清掉模拟残留，并主动拉一次全量，
          // 不然要等到打印机下一次推送才有画面
          memset(&gSt, 0, sizeof(gSt));
          parser::reset();
          gSt.state = PState::IDLE;
          snprintf(gSt.note, sizeof(gSt.note), "等报文");
          bambu::requestPushAll();
        }
        Serial.printf("[CMD] 数据源: %s\n", gMock ? "模拟" : "真实");
        gDirty = true;
        break;
      case 'a':
        gPage = (gPage == Page::Ams) ? Page::Main : Page::Ams;
        gDirty = true;
        Serial.printf("[CMD] 页面 %s\n", gPage == Page::Ams ? "AMS" : "主状态");
        break;
      case 'n':
        gPage = (gPage == Page::Diag) ? Page::Main : Page::Diag;
        gDirty = true;
        Serial.printf("[CMD] 页面 %s\n", gPage == Page::Diag ? "网络诊断" : "主状态");
        break;
      case 's':
        gPage = (gPage == Page::SelfTest) ? Page::Main : Page::SelfTest;
        gDirty = true;
        Serial.printf("[CMD] 页面 %s\n", gPage == Page::SelfTest ? "自检" : "主状态");
        break;
      case 'h':
        gPage = (gPage == Page::Hms) ? Page::Main : Page::Hms;
        gDirty = true;
        Serial.printf("[CMD] 页面 %s\n", gPage == Page::Hms ? "告警详情" : "主状态");
        break;
      case 'b':
        cycleBrightness();
        break;
      case 'y':
        gPage = (gPage == Page::Probe) ? Page::Main : Page::Probe;
        gDirty = true;
        Serial.printf("[CMD] 页面 %s\n", gPage == Page::Probe ? "显示诊断" : "主状态");
        break;
      case 'r':
        Serial.println("[CMD] redraw");
        gDirty = true;
        break;
      case 'o':
        // 验收用：不用干等 30 分钟。计时拨到“已到期”，下一轮不会因为
        // 还没满 30 分钟把屏马上点亮。正在打印 / 暂停 / 失败时 pollBlank
        // 仍会因为 keepsLit 再点亮。
        if (gPanelAsleep) {
          armLookTimer();
          panelWake("serial");
        } else {
          gIdleSince = millis() - IDLE_BLANK_MS;
          if (!gMock && bambu::wifiOK() && !gSt.connected) {
            gOfflineSince = millis() - OFFLINE_BLANK_MS;
          } else {
            gOfflineSince = 0;
          }
          panelSleep("serial");
        }
        break;
      case 'Z':
        // 清空芯片里的离线记录，正式起跑前敲一次
        soakStore::reset();
        break;
      case 'D':
        // 离线稳定性记录：LittleFS 里每 30 秒一条，电脑关机期间也不丢。
        // 400 KB 左右，115200 下约 35 秒，期间主循环阻塞 —— 测试结束后再用。
        soakStore::dumpToSerial();
        break;
      case 'F': {
        // 整帧导出：把离屏画布原样吐到串口，PC 端 tools/dump_frame.py 还原成 PNG。
        // 改完布局又看不到屏时靠它逐像素核对。153600 B / 115200 ≈ 13 秒，
        // 这期间主循环是阻塞的 —— 调试用，别在打印关键节点上敲。
        int fw = 0, fh = 0;
        const uint16_t *fb = ui::frameBuffer(fw, fh);
        if (!fb) {
          Serial.println("[CMD] 没有离屏画布，导不出");
          break;
        }
        Serial.printf("---FRAME %d %d %d---\n", fw, fh, fw * fh * 2);
        Serial.flush();
        Serial.write((const uint8_t *)fb, (size_t)fw * fh * 2);
        Serial.flush();
        Serial.println();
        Serial.println("[CMD] frame done");
        break;
      }
      case 'p':
        Serial.println("[CMD] pushall");
        bambu::requestPushAll();
        break;
      case 'd': {
        uint32_t n = 0;
        const char *j = bambu::lastReport(n);
        if (j) {
          Serial.printf("\n---BEGIN_REPORT %lu---\n", (unsigned long)n);
          Serial.write((const uint8_t *)j, n);
          Serial.printf("\n---END_REPORT---\n");
        } else {
          Serial.println("[CMD] 还没有收到任何报文");
        }
        break;
      }
      case 'i':
        bambu::printConfig();
        break;
      // ---- M7 配网 ----
      // w = 重启进配网（存 NVS 标志后立刻重启；不重启的话 MQTT/TLS 还占着内存，
      //     热切换 AP 模式极易内存不足）。屏幕会显示热点名和密码。
      case 'w':
        Serial.println("[CMD] 重启进入配网模式…");
        portal::requestOnNextBoot();
        delay(300);
        ESP.restart();
        break;
      // C = 清空配网页存进 NVS 的配置，退回 config.h 的硬编码值。
      // 大写，和 c（重新校准触摸）区分开。
      case 'C':
        configClear();
        Serial.println("[CMD] 已清空 NVS 配置 —— 下次启动回退到 src/config.h");
        break;
      // 把当前模型全量打到串口：接真实数据后核对字段用。
      // 屏上只显示摘要，细节（两个喷嘴、AMS 每个槽）从这里看。
      case 'j': {
        static const char *SN[] = {"空闲", "预热", "打印中", "用户暂停",
                                   "机器自停", "完成", "失败"};
        int si = (int)gSt.state;
        Serial.printf("\n---- PrinterState (%s) ----\n",
                      si >= 0 && si < 7 ? SN[si] : "?");
        Serial.printf("连接=%d 信号=%u/4 告警=%d(%u) 当前喷嘴=%u\n",
                      gSt.connected ? 1 : 0, gSt.wifiBars,
                      gSt.hms ? 1 : 0, gSt.hmsCount, gSt.activeNoz);
        Serial.printf("文件=%s  pct=%u 剩余=%umin 已用=%umin 层=%u/%u\n",
                      gSt.file[0] ? gSt.file : "-", gSt.percent,
                      gSt.remainMin, gSt.elapsedMin, gSt.layer, gSt.layers);
        Serial.printf("喷1=%.1f/%.1f  喷2=%.1f/%.1f  热床=%.1f/%.1f  腔温=%d\n",
                      gSt.noz[0], gSt.nozTgt[0], gSt.noz[1], gSt.nozTgt[1],
                      gSt.bed, gSt.bedTgt, (int)gSt.chamber);
        Serial.printf("耗材=%s 说明=[%s] 槽位=%u\n",
                      gSt.matSet ? gSt.matName : "-", gSt.note, gSt.amsCount);
        // HMS 码按 16 位切成四段，就是 Wiki 上能搜到的那串
        if (gSt.hms)
          Serial.printf("HMS      : %04X-%04X-%04X-%04X（共 %u 条）\n",
                        (unsigned)(gSt.hmsAttr >> 16), (unsigned)(gSt.hmsAttr & 0xFFFFu),
                        (unsigned)(gSt.hmsCode >> 16), (unsigned)(gSt.hmsCode & 0xFFFFu),
                        gSt.hmsCount);
        if (gSt.failReason)
          Serial.printf("失败原因 : %lu\n", (unsigned long)gSt.failReason);
        for (int i = 0; i < 8; i++) {
          if (!gSt.ams[i].present) continue;
          Serial.printf("  AMS%d  %s  #%04X  余量 %s\n", i + 1, gSt.ams[i].type,
                        gSt.ams[i].color,
                        gSt.ams[i].remainValid ? "有" : "未知");
        }
        Serial.println("-------------------------");
        break;
      }
      case 'v':
        gVerbose = !gVerbose;
        Serial.printf("[CMD] 报文自动 dump: %s\n", gVerbose ? "开" : "关");
        break;
      // 跳变抓包：只在状态变化时 dump 完整报文，PAUSE 报文就靠它
      case 'k':
        gCapture = !gCapture;
        gCapBaseDone = false;
        gCapFollow   = 0;
        gCapPrev     = gSt.state;
        if (gCapture) {
          Serial.println("[CMD] 跳变抓包: 开（状态一变就 dump 整条报文，之后跟 3 条）");
          Serial.println("[CAP] 等待状态变化…先发 p 拉一次基线，或直接开始打印");
          bambu::requestPushAll();
        } else {
          Serial.println("[CMD] 跳变抓包: 关");
        }
        break;
      case 'c':
#if ENABLE_TOUCH
        runCalibration();
        gPage = Page::Main;
        gDirty = true;
#else
        Serial.println("[CMD] 触摸功能已编译关闭（ENABLE_TOUCH=0）");
#endif
        break;

      // ---- M4：指令（和按钮走同一套逻辑，方便不点屏也能测）----
      case 'P': doSend(bambu::PrintCmd::Pause);  break;
      case 'R': doSend(bambu::PrintCmd::Resume); break;
      case 'T': armOrStop();                     break;  // 连按两次才真停
      case 'X': doSend(bambu::PrintCmd::Stop);   break;  // 直接停，绕过确认
      default:
        break;
    }
  }
}

// ============================================================
//  M7：配网页的重绘
// ============================================================
// 每秒刷一次就够：这一页只有"手机连没连上"会变，而 WiFi 的连接/断开
// 是秒级事件。刷太快纯浪费 SPI，刷太慢用户会以为屏幕卡死。
static void drawPortalScreen() {
  char ip[20] = "";
  if (portal::staOK()) snprintf(ip, sizeof(ip), "%s", portal::staIP().toString().c_str());
  ui::drawPortal(portal::apSsid(), portal::apPass(), portal::clientCount(),
                 portal::staOK(), ip);
}

// ============================================================
//  主流程
// ============================================================

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\n=== ESP32-S3 X2D 监控屏 · M5 (稳定性) ===");

  // 复位归因：先报这个，后面所有日志都靠它区分"连续跑"和"偷偷重启了"
  {
    esp_reset_reason_t rr = esp_reset_reason();
    {
      Preferences p;
      if (p.begin("diag", false)) {
        sBootCount = p.getUInt("boot_n", 0) + 1;
        p.putUInt("boot_n", sBootCount);
        p.end();
      } else {
        sBootCount++;          // NVS 打不开就退回 RTC 计数（至少还能看出重启过）
      }
    }
    Serial.printf("[boot] reason=%d (%s) count=%u heap0=%uKB\n",
                  (int)rr, resetReasonStr(rr), sBootCount, ESP.getFreeHeap() / 1024);
    // 按复位原因落一条 B 行。电脑没开机时这段也能留下来，
    // 事后导出就能分清"连续跑满 72h"和"中途偷偷重启过"。
    soakStore::begin(sBootCount, (uint8_t)rr);
  }

  Serial.printf("PSRAM %u KB / Flash %u MB / Free heap %u KB\n",
                ESP.getPsramSize() / 1024,
                ESP.getFlashChipSize() / 1048576,
                ESP.getFreeHeap() / 1024);

  tft.init();
  tft.setRotation(1);

  // 顺序很重要：先建离屏画布，再把字库绑到画布上。
  // 绑错对象（绑到 tft）中文会被直接画到面板，然后被下一次推图盖掉，
  // 表现就是"中文一闪就没"。
  ui::begin(&tft);
  if (!cjk::begin(ui::canvas())) {
    Serial.println("[0] 中文字库加载失败！检查 data/cjk20.bin 和 embed_files 配置");
  } else {
    Serial.printf("[0] 中文字库 OK，%lu 字\n", (unsigned long)cjk::glyphCount());
  }
  Serial.println("[1] tft.init() OK");

  // ---- 恢复上次选的亮度档位 ----
  // 必须放在 ui::begin 之后：begin 里已经用默认色画过一帧，
  // 这里改配色表 + 标记整屏重绘，下一帧就会用新的暗色。
  {
    prefs.begin("sys", true);
    uint8_t br = prefs.getUChar("bright", 0);
    prefs.end();
    ui::setBrightness(br);
    Serial.printf("[1] 亮度档位 %u（%s）\n", (unsigned)br,
                  br < 3 ? BR_NAME[br] : "?");
  }

#if ENABLE_TOUCH
  loadCalibration();
#endif

  // ---- 取配置 ----
  // M7 起有两条进配网的路：串口 w 存的"下次进配网"标志，或者压根没有可用配置。
  // 标志读完就清，否则一旦进过配网就会永远卡在配网里出不来。
  bool forcePortal = portal::takeForceFlag();
  bool haveCfg     = configGet(gCfg);

  if (forcePortal || !haveCfg) {
    Serial.printf("[配置] %s\n",
                  forcePortal ? "收到强制配网标志（串口 w）"
                              : "没有可用配置，直接进配网模式");
    if (!portal::begin(haveCfg, haveCfg ? &gCfg : nullptr)) {
      Serial.println("[配置] 热点没起来 —— 只能回去填 src/config.h 重烧");
      ui::drawNotConfigured();
      return;
    }
    drawPortalScreen();
    return;               // 不启动 MQTT，主循环由 portal::loop() 接管
  }

  {
    AppConfig probe;
    Serial.printf("[配置] 来源：%s（WiFi=%s IP=%s）\n",
                  configLoad(probe) ? "NVS 配网页" : "config.h 硬编码",
                  gCfg.ssid, gCfg.ip);
  }

  // 先画一帧，保证屏上立刻有东西。
  // M3 起默认是真实数据源，此刻还没收到报文，所以显示"空闲 · 连接中"，
  // 等第一条报文到了会被 parser 覆盖掉。
  parser::reset();
  memset(&gSt, 0, sizeof(gSt));
  gSt.state = PState::IDLE;
  snprintf(gSt.note, sizeof(gSt.note), "连接中");
  realRefresh();
  ui::render(gSt);
  Serial.println("[3] 主状态页已绘制（等第一条真实报文）");

  gReady = bambu::begin(gCfg);
  bambu::printConfig();
  Serial.println(gReady ? "[4] MQTT 启动，等待握手"
                        : "[4] MQTT 启动失败，看上面错误");
  Serial.println("    串口 1..7 切模拟状态，m 切模拟/真实，a AMS，n 网络，s 自检，h 告警，b 亮度，y 显示诊断");
  Serial.println("         j 打印当前数据模型（接真实数据后核对字段用）");
  Serial.println("         k 跳变抓包（状态一变就 dump 整条报文，PAUSE 分析用）");
  Serial.println("         P 暂停 / R 继续 / T 停止（需连按两次）/ X 直接停止");
  Serial.println("         o 立刻灭屏或点亮（空闲验收用）");
}

void loop() {
  // 配网模式下整个主循环让给 HTTPServer：这时候还没有打印机要连，
  // 心跳 / 报文 / 触摸全都不该跑（跑了也会把页面响应拖慢）。
  if (portal::active()) {
    // 配网模式下串口只留两个有用的键：
    //   C 清掉 NVS 配置（重启后回退 config.h）
    //   F 整帧导出 —— 配网页是新页面，得能用逐像素核对的方式来验收排版
    while (Serial.available()) {
      char c = Serial.read();
      if (c == 'C') {
        configClear();
        Serial.println("[CMD] 已清空 NVS 配置（重启后回退到 src/config.h）");
      } else if (c == 'F') {
        int fw = 0, fh = 0;
        const uint16_t *fb = ui::frameBuffer(fw, fh);
        if (!fb) {
          Serial.println("[CMD] 没有离屏画布，导不出");
          continue;
        }
        Serial.printf("---FRAME %d %d %d---\n", fw, fh, fw * fh * 2);
        Serial.flush();
        Serial.write((const uint8_t *)fb, (size_t)fw * fh * 2);
        Serial.flush();
        Serial.println();
        Serial.println("[CMD] frame done");
      }
    }
    portal::loop();
    static uint32_t lastP = 0;
    if (millis() - lastP > 1000) {
      lastP = millis();
      drawPortalScreen();
    }
    delay(2);
    return;
  }

  handleSerial();

  if (!gReady) {
    delay(50);
    return;
  }

  bambu::loop();

  // ---- WiFi 一次都没连上：自动转配网 ----
  // 只在"开机到现在从来没连上过"时才做。连上过又掉线不在此列 —— 那多半是
  // 路由器抖动或打印机休眠，重连就好；重启反而会打断正在显示的任务，
  // 还会让 72 小时稳定性测试凭空多出一段。
  if (!gMock && !bambu::wifiEverOK() && millis() > 90000) {
    Serial.println("[配置] 开机 90 秒 WiFi 仍未连上，重启进配网模式");
    portal::requestOnNextBoot();
    delay(300);
    ESP.restart();
  }

  // ---- 报文：M3 起在这里做字段绑定 ----
  const char *json = nullptr;
  uint32_t len = 0;
  if (bambu::pollReport(json, len)) {
    if (gVerbose) {
      Serial.printf("\n---BEGIN_REPORT %lu---\n", (unsigned long)len);
      Serial.write((const uint8_t *)json, len);
      Serial.printf("\n---END_REPORT---\n");
    }
    // 模拟模式下报文照收（用来观察链路），但不写进模型
    if (!gMock && parser::consume(json, len, gSt)) {
      if (gPage == Page::Main) gDirty = true;
    }

    // ---- 跳变抓包：必须在 releaseReport 之前，json 还指着 PSRAM 里那块 ----
    if (gCapture && !gMock) {
      PState now = gSt.state;
      if (!gCapBaseDone) {
        // 基线：开抓后的第一条，PC 端拿它当 diff 的参照
        gCapBaseDone = true;
        dumpCapture(json, len, now, now);
        gCapPrev = now;
      } else if (now != gCapPrev) {
        dumpCapture(json, len, gCapPrev, now);
        gCapPrev  = now;
        gCapFollow = 3;          // 跳变这一帧之后最容易漏字段，再跟 3 条
      } else if (gCapFollow > 0) {
        dumpCapture(json, len, now, now);
        gCapFollow--;
      }
    }

    bambu::releaseReport();
    if (gPage == Page::Diag) gDirty = true;
    // 告警页跟着报文走：清完错误状态变了，页面得立刻反映出来
    if (gPage == Page::Hms) gDirty = true;
  }

  if (!gMock) {
    parser::tick(gSt);      // 累计已用时间、维护数据新鲜度
    realRefresh();
  }

  // ---- 完成页停留 5 分钟自动回待机 ----
  // 用"进入完成页的时刻"计时，而不是用百分比/层的状态去推，重启后从 0 重算也没关系
  if (gSt.state == PState::FINISH) {
    if (gFinishAt == 0) gFinishAt = millis();
    if (!gIdleAfter && millis() - gFinishAt >= FINISH_HOLD_MS) {
      gIdleAfter = true;
      if (gPage == Page::Main) gDirty = true;
      Serial.println("[UI] 完成页已停留 5 分钟，回到待机");
    }
  } else if (gFinishAt || gIdleAfter) {
    // 开始新任务 / 转失败 / 被清掉 —— 立刻恢复真实状态，别让待机视图粘住
    gFinishAt  = 0;
    gIdleAfter = false;
    if (gPage == Page::Main) gDirty = true;
  }

  // ---- 模拟数据自动播放：预热 → 打印 → 完成 → 8 秒后重新开始 ----
  // 这样不用操作就能看到环形进度、状态切换、完成页三种表现
  static uint32_t lastMock = 0;
  static uint32_t finishAt = 0;
  if (gMock && millis() - lastMock > 900) {
    lastMock = millis();

    if (gMockIdx == 5) {                       // 完成页停留 8 秒
      if (finishAt == 0) finishAt = millis();
      if (millis() - finishAt > 8000) {
        finishAt = 0;
        gMockIdx = 2;
        mockFill(2, 0);
        if (gPage == Page::Main) gDirty = true;
      }
    } else {
      finishAt = 0;
      if (gMockIdx == 1 || gMockIdx == 2) {
        float pct = (float)gSt.percent + 1.0f;
        if (pct >= 100) {
          if (gMockIdx == 1) {   // 预热完成 → 开始打印
            gMockIdx = 2;
            pct = 0;
          } else {               // 打印完成 → 完成页
            gMockIdx = 5;
          }
        }
        mockFill(gMockIdx, pct);
        // 只有主状态页跟着数据重绘。AMS / 诊断 / 自检页是静态或低频页，
        // 不该被每秒一次的进度更新带着整页重刷
        if (gPage == Page::Main) gDirty = true;
      }
    }
  }

  // 指令确认 / 超时 / 停止按钮解除武装 —— 要在渲染之前跑，
  // 它产出的 gDirty 才能在同一帧体现出来
  pollCmd();

  // 灭屏判定放在报文 / 模拟状态都更新完之后。睡着时下面的 redraw 会跳过，
  // MQTT 和心跳仍在本函数后半段继续跑。
  pollBlank();

#if ENABLE_TOUCH
  handleTouch();
#endif

  if (gDirty && !gPanelAsleep) {
    static uint32_t lastDraw = 0;
    if (millis() - lastDraw >= 40) {   // 连续多条指令合并成一帧，别一帧一帧地推
      lastDraw = millis();
      redraw();
    }
  }

  // ---- 心跳 ----
  static uint32_t lastBeat = 0;
  if (millis() - lastBeat > 2000) {
    lastBeat = millis();
    uint32_t age = bambu::lastReportAgeMs();
    char ageBuf[12];
    if (age == 0xFFFFFFFFu) snprintf(ageBuf, sizeof(ageBuf), "--");
    else                    snprintf(ageBuf, sizeof(ageBuf), "%lums", (unsigned long)age);

    // M5 起这行是稳定性测试的主数据源，tools/soak.py 按下面的格式解析，
    // 改字段名/顺序要同步改脚本（脚本对缺字段是宽容的，但改名会丢列）。
    //   heap   当前空闲堆（KB）
    //   min    开机以来最低空闲堆（KB）—— 内存泄漏在 min 上比在 heap 上更早暴露
    //   drops  WiFi / MQTT 累计掉线次数
    // scr 加在 state 后面：soak.py 的正则不要求行尾，多这一段不会拆掉已有列。
    Serial.printf("[alive] %lus wifi=%d mqtt=%d reports=%lu age=%s "
                  "heap=%uKB min=%uKB wdrop=%lu mdrop=%lu boot=%u state=%d scr=%d\n",
                  millis() / 1000, bambu::wifiOK() ? 1 : 0,
                  bambu::mqttOK() ? 1 : 0,
                  (unsigned long)bambu::reportCount(), ageBuf,
                  ESP.getFreeHeap() / 1024,
                  ESP.getMinFreeHeap() / 1024,
                  (unsigned long)bambu::wifiDrops(),
                  (unsigned long)bambu::mqttDrops(),
                  sBootCount, (int)gSt.state, gPanelAsleep ? 0 : 1);

    // 同一份指标再写一份到芯片 Flash，30 秒粒度。电脑在线时两条链路并行，
    // 电脑关机期间这份就是唯一数据源，开机后敲 D 整文件取回。
    soakStore::sample(millis() / 1000, bambu::wifiOK() ? 1 : 0,
                      bambu::mqttOK() ? 1 : 0,
                      bambu::reportCount(), age,
                      ESP.getFreeHeap() / 1024, ESP.getMinFreeHeap() / 1024,
                      bambu::wifiDrops(), bambu::mqttDrops(),
                      sBootCount, (int)gSt.state);
    if (gPage == Page::Diag) gDirty = true;
    // AMS 页不再无条件 2 秒重画：比对指纹，只有料卷信息真的变了才画。
    // 静态时零重绘；换卷 / 余量跳变 / 自动换料切槽都能立刻反映。
    if (gPage == Page::Ams) {
      uint32_t sig = amsSignature(gSt);
      if (sig != gAmsSig) { gAmsSig = sig; gDirty = true; }
    }
  }
}
