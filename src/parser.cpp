/**
 * parser.cpp —— 报文 → PrinterState（M3 数据绑定）
 *
 * 报文实测规模：8.6 KB / 448 个字段，每秒推一次。
 * 全量解析会白吃 CPU 和堆，所以**必须用 filter 只取需要的字段**，
 * 其余在解析阶段就丢掉，落进文档的只有 ~50 个值。
 *
 * 字段来源全部来自 dump/ 下的真实样本，不是猜的：
 *   dump/m1-idle-pushall.json  空闲
 *   dump/m1-printing.json      打印中 88%
 *   dump/m1-finish.json        完成
 */
#include "parser.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

namespace parser {
namespace {

// ------------------------------------------------------------
//  filter：只保留本文件真正会读的字段
// ------------------------------------------------------------
const char *kFilterJson = R"JSON({
  "print": {
    "gcode_state": true,
    "command": true,
    "result": true,
    "sequence_id": true,
    "mc_percent": true,
    "mc_remaining_time": true,
    "layer_num": true,
    "total_layer_num": true,
    "subtask_name": true,
    "file": true,
    "nozzle_temper": true,
    "nozzle_target_temper": true,
    "bed_temper": true,
    "bed_target_temper": true,
    "print_error": true,
    "fail_reason": true,
    "mc_print_stage": true,
    "hms": [ { "attr": true, "code": true } ],
    "device": {
      "extruder": { "info": [ { "temp": true }, { "temp": true } ] },
      "ctc": { "info": { "temp": true } }
    },
    "ams": {
      "tray_now": true,
      "ams": [
        { "tray": [ { "tray_type": true, "tray_color": true, "remain": true },
                    { "tray_type": true, "tray_color": true, "remain": true },
                    { "tray_type": true, "tray_color": true, "remain": true },
                    { "tray_type": true, "tray_color": true, "remain": true } ] },
        { "tray": [ { "tray_type": true, "tray_color": true, "remain": true },
                    { "tray_type": true, "tray_color": true, "remain": true },
                    { "tray_type": true, "tray_color": true, "remain": true },
                    { "tray_type": true, "tray_color": true, "remain": true } ] }
      ]
    }
  }
})JSON";

// filter 本身也是一个 JsonDocument，要按节点数给够内存：
// 这份 filter 有 45 个左右的节点，1024 会 NoMemory（踩过），4096 才稳。
DynamicJsonDocument gFilter(4096);
DynamicJsonDocument gDoc(4096);
bool gFilterOK = false;

// ------------------------------------------------------------
//  跨报文状态
// ------------------------------------------------------------
struct Ctx {
  uint32_t elapsedMs    = 0;      // 本任务累计运行毫秒（含暂停，暂停也是占着机器）
  bool     timing       = false;  // 现在是否在累计
  uint16_t lastLayer    = 0;      // 层数单调过滤
  uint32_t lastTickAt   = 0;
  uint32_t lastReportAt = 0;
  uint32_t reportN      = 0;
};
Ctx c;

// 最近一条指令回执（M4）。只有一份，因为同一时刻只会有一个按钮在等结果。
CmdResult gCmdRes;

// ------------------------------------------------------------
//  小工具
// ------------------------------------------------------------

// 膜拜一下这个字段：device.extruder.info[n].temp 不是温度，是「目标<<16 | 当前」。
//   14418139 = 0x00DC002B → 目标 220、当前 219
//   27       = 0x0000001B → 目标 0、当前 27（待机）
// 幸好待机时高位是 0，同一个公式能兼容两种情况。
void unpackTemp(int32_t v, float &cur, float &tgt) {
  if (v <= 0) { cur = 0; tgt = 0; return; }
  cur = (float)(v & 0xFFFF);
  tgt = (float)((v >> 16) & 0xFFFF);
  if (cur > 350) cur = 0;   // 解包错位时别把 6000 度画到屏上
  if (tgt > 350) tgt = 0;
}

// "F4A925FF"（RRGGBBAA）→ RGB565
uint16_t hex565(const char *s) {
  if (!s || strlen(s) < 6) return 0;
  auto hv = [](char ch) -> int {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return 0;
  };
  uint8_t r = (uint8_t)(hv(s[0]) * 16 + hv(s[1]));
  uint8_t g = (uint8_t)(hv(s[2]) * 16 + hv(s[3]));
  uint8_t b = (uint8_t)(hv(s[4]) * 16 + hv(s[5]));
  return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

// AMS：一台 AMS 固定 4 槽，最多认 2 台（界面就是 8 格）
// 传进来的是 print.ams 这个节点（不是 print）
void applyAms(JsonVariant ams, PrinterState &st) {
  for (int i = 0; i < 8; i++) st.ams[i] = AmsSlot();
  st.amsCount = 0;
  st.matSet = false;

  // 当前使用的槽：字符串 "0" / 数字 255（255 = 没在用）
  int nowIdx = -1;
  JsonVariant nv = ams["tray_now"];
  if (nv.is<const char *>()) nowIdx = atoi(nv.as<const char *>());
  else if (nv.is<int>()) nowIdx = nv.as<int>();
  if (nowIdx < 0 || nowIdx >= 250) nowIdx = -1;
  // 存成 1 基（0 表示没在用），UI 直接拿去比槽号
  st.amsActive = (nowIdx >= 0 && nowIdx < 8) ? (uint8_t)(nowIdx + 1) : 0;

  JsonArray units = ams["ams"];
  if (!units.isNull()) {
    int idx = 0;
    for (JsonObject u : units) {
      if (idx >= 8) break;
      JsonArray trays = u["tray"];
      for (int j = 0; j < 4 && idx < 8; j++) {
        JsonObject t = trays[j].as<JsonObject>();
        AmsSlot &slot = st.ams[idx];
        const char *ty = t.isNull() ? "" : (t["tray_type"] | "");
        if (ty[0]) {
          slot.present = true;
          slot.color = hex565(t["tray_color"] | "");
          snprintf(slot.type, sizeof(slot.type), "%s", ty);
          int rem = t["remain"] | -1;
          if (rem >= 0) {
            slot.remain = (uint8_t)(rem > 100 ? 100 : rem);
            slot.remainValid = true;
          }
        }
        idx++;
      }
    }
    st.amsCount = (uint8_t)idx;
  }

  // 文件名行右侧的「当前耗材」：优先 tray_now，取不到再退回第一个有料的槽
  int pick = (nowIdx >= 0 && nowIdx < 8 && st.ams[nowIdx].present) ? nowIdx : -1;
  if (pick < 0) {
    for (int i = 0; i < 8; i++) {
      if (st.ams[i].present) { pick = i; break; }
    }
  }
  if (pick >= 0) {
    st.matSet = true;
    st.matColor = st.ams[pick].color;
    snprintf(st.matName, sizeof(st.matName), "%s", st.ams[pick].type);
  }
}

}  // namespace

// ============================================================
//  对外接口
// ============================================================

// filter 只在第一次用到时构建一次。
// 早期把构建写在 reset() 里，一旦失败会被每帧重建，顺手把计时状态也清零，
// 表现为"已用时间永远 0:00、报文计数永远 #1"——两个症状同一个根因。
static void ensureFilter() {
  static bool tried = false;
  if (tried) return;
  tried = true;

  gFilter.clear();
  DeserializationError e = deserializeJson(gFilter, kFilterJson);
  gFilterOK = (e == DeserializationError::Ok);
  if (gFilterOK) {
    Serial.printf("[P] 字段过滤器已就绪（%u B 文档）\n", (unsigned)gFilter.capacity());
  } else {
    Serial.printf("[P] 字段过滤器构建失败: %s —— 报文将无法解析，需加大 gFilter\n",
                  e.c_str());
  }
}

void reset() {
  c = Ctx();
  c.lastTickAt = millis();
  gCmdRes = CmdResult();
}

bool consume(const char *json, uint32_t len, PrinterState &st) {
  ensureFilter();
  if (!json || len < 2 || !gFilterOK) return false;

  gDoc.clear();
  DeserializationError err = deserializeJson(
      gDoc, json, len, DeserializationOption::Filter(gFilter));
  if (err) {
    Serial.printf("[P] 解析失败: %s（%u B）\n", err.c_str(), len);
    return false;
  }

  JsonVariant p = gDoc["print"];
  if (p.isNull()) return false;

  // ---- 指令回执（M4）----
  // 状态快照里也有 command（值是 push_status），但从来没有 result，
  // 所以「有 result」就是区分"回执"和"状态推送"最省事的判据。
  // 注意 system 下的回执（比如 ledctrl）不在这棵树里，自然被忽略。
  JsonVariant resv = p["result"];
  if (!resv.isNull()) {
    const char *rs = resv.as<const char *>();
    if (rs) {
      gCmdRes.ok   = !strcmp(rs, "success");
      gCmdRes.atMs = millis();
      gCmdRes.seq  = strtoul(p["sequence_id"] | "0", nullptr, 10);
      snprintf(gCmdRes.name, sizeof(gCmdRes.name), "%s", p["command"] | "");
      Serial.printf("[CMD] 回执 %s #%lu -> %s\n", gCmdRes.name,
                    (unsigned long)gCmdRes.seq, rs);
    }
  }

  // 关键判断：report 主题混着两类消息。
  // 指令回执（100~200 B）没有 gcode_state，不能当状态快照处理。
  JsonVariant gsv = p["gcode_state"];
  if (gsv.isNull()) return false;
  const char *gs = gsv.as<const char *>();
  if (!gs) return false;

  c.lastReportAt = millis();
  c.reportN++;

  // ---- 告警 ----
  // 实测结构（2026-11-30 FAILED 抓包）：
  //   [{"attr":83887360,"code":65543,"ts_boot":23916772,"ts_unix":"20261130220923"}]
  // attr/code 各 32 位，按 16 位切成四段就是 Wiki 上的码：
  //   0x05000200 + 0x00010007 -> "0500-0200-0001-0007"
  JsonArray hms = p["hms"];
  st.hms = !hms.isNull() && hms.size() > 0;
  st.hmsCount = st.hms ? (uint8_t)(hms.size() > 99 ? 99 : hms.size()) : 0;
  st.hmsAttr = st.hms ? (uint32_t)(hms[0]["attr"] | 0u) : 0;
  st.hmsCode = st.hms ? (uint32_t)(hms[0]["code"] | 0u) : 0;

  int perr = p["print_error"] | 0;

  // fail_reason 实测是**字符串** "0"，不是数字（2026-11-30 抓包确认）。
  // 所以不能写 p["fail_reason"] | 0 —— ArduinoJson 类型不匹配会直接取默认值，
  // 结果永远是 0，判据形同虚设。这里按字符串比，数字形式也兜一手。
  JsonVariant frv = p["fail_reason"];
  bool frBad = false;
  if (frv.is<const char *>()) {
    const char *s = frv.as<const char *>();
    frBad = s && s[0] && strcmp(s, "0") != 0;
  } else if (frv.is<int>()) {
    frBad = frv.as<int>() != 0;
  }

  // 再留一份数字形式，失败页要显示（"0" 也照存，读的时候看是不是 0）
  st.failReason = 0;
  if (frv.is<const char *>()) {
    const char *s = frv.as<const char *>();
    if (s) st.failReason = strtoul(s, nullptr, 10);
  } else if (frv.is<unsigned long>()) {
    st.failReason = frv.as<unsigned long>();
  }

  // ---- 暂停归因 ----
  // 2026-11-30 实测（dump/pause-20261130-2139，手动暂停于 51%）：
  //   用户暂停那一帧 hms=[]、print_error=0、fail_reason="0"、
  //   mc_print_sub_stage=0，**字段集合与 RUNNING 帧一模一样**，
  //   唯一的区别是 gcode_state=RUNNING→PAUSE、mc_print_stage=2→3。
  // 也就是说报文里没有"谁按的暂停"这个信号，只能反过来推定：
  //   有任何告警痕迹  -> 机器自停
  //   一点痕迹都没有  -> 按用户暂停（乐观假设）
  // 取舍：宁可把"自停但没上报告警"显示成普通已暂停（不误导），
  //       也不要把用户手动暂停喊成"机器自停"（吓人）。
  const bool halt = st.hms || perr > 0 || frBad;

  // ---- 状态 ----
  PState prev = st.state;               // 旧状态 = 迁移判断的依据
  // 下面这几个也留一份旧值：打印机空闲时每秒推的内容一模一样，
  // 没有变化就不该重绘（一帧 47ms，白推等于白烧 SPI 带宽）
  const uint8_t  oldPct = st.percent;
  const uint16_t oldRem = st.remainMin;
  const uint16_t oldLay = st.layer;
  const bool     oldHms = st.hms;
  const float    oldNoz = st.noz[0];
  const float    oldBed = st.bed;
  const int16_t  oldCh  = st.chamber;

  PState ns = prev;   // 未知字符串保持原状态，别把界面闪成空闲
  if (!strcmp(gs, "RUNNING"))      ns = PState::RUNNING;
  else if (!strcmp(gs, "PREPARE")) ns = PState::PREPARE;
  else if (!strcmp(gs, "PAUSE"))   ns = halt ? PState::PAUSE_MACHINE
                                             : PState::PAUSE_USER;
  else if (!strcmp(gs, "FINISH"))  ns = PState::FINISH;
  else if (!strcmp(gs, "FAILED"))  ns = PState::FAILED;
  else if (!strcmp(gs, "IDLE"))    ns = PState::IDLE;

  // 新任务起点：从"没任务"的状态进入"有任务"的状态，计时归零
  bool wasIdle = (prev == PState::IDLE || prev == PState::FINISH || prev == PState::FAILED);
  bool isActive = (ns == PState::RUNNING || ns == PState::PREPARE ||
                   ns == PState::PAUSE_USER || ns == PState::PAUSE_MACHINE);
  if (wasIdle && isActive) {
    c.elapsedMs = 0;
    c.lastLayer = 0;
  }

  st.state = ns;

  // ---- 进度 ----
  int pct = p["mc_percent"] | -1;
  if (pct >= 0) st.percent = (uint8_t)(pct > 100 ? 100 : pct);

  // mc_remaining_time 单位是**分钟**（不是秒）
  int rem = p["mc_remaining_time"] | -1;
  if (rem >= 0) st.remainMin = (uint16_t)rem;

  // ---- 层数：layer_num 是 0-based 的"当前层索引"且会跳变，只做单调过滤 ----
  // 界面要显示的是"第几层"（1-based），所以这里 +1 转成层号，再封顶到总层数：
  //   打印中第 0 层 → 显示 1；第 5 层 → 显示 6；完成时 layer_num 归到 total(=6)，
  //   若再 +1 会显示 7，所以封顶到 total 兜底。
  int tl = p["total_layer_num"] | -1;
  if (tl > 0) st.layers = (uint16_t)tl;
  int ln = p["layer_num"] | -1;
  if (ln >= 0) {
    if (ln >= (int)c.lastLayer) c.lastLayer = (uint16_t)ln;
    uint32_t cur = (uint32_t)c.lastLayer + 1;   // 0-based 索引 → 1-based 层号
    if (st.layers && cur > st.layers) cur = st.layers;
    st.layer = (uint16_t)cur;
  }

  // ---- 文件名：subtask_name 是给人看的，file 是 /data/Metadata/plate_1.gcode ----
  const char *sub = p["subtask_name"] | "";
  if (sub[0]) {
    snprintf(st.file, sizeof(st.file), "%s", sub);
  } else {
    const char *f = p["file"] | "";
    const char *base = strrchr(f, '/');
    snprintf(st.file, sizeof(st.file), "%s", base ? base + 1 : f);
  }

  // ---- 温度 ----
  // 【2026-12-01 实测定案】device.extruder.info[] 的数组索引与物理喷嘴编号**相反**：
  //   info[0]（id=0）= 物理"喷2"，info[1]（id=1）= 物理"喷1"。
  // 证据：真实打印中喷1（左）加热到 220，而顶层 nozzle_temper 恒与 info[1] 同步
  // （220 在 info[1]），info[0] 是待机喷嘴。旧代码写 ext[0]→noz[0]（喷1格）、
  // ext[1]→noz[1]（喷2格），正好把两个喷嘴对调，表现为"喷2格显示喷1的温度"。
  // 正确做法：按 id 字段归位到相反的槽位（id 0 → 喷2 即 noz[1]，id 1 → 喷1 即 noz[0]），
  // 这样即便数组顺序变化也不受影响。
  JsonArray ext = p["device"]["extruder"]["info"].as<JsonArray>();
  bool gotNoz = false;
  if (!ext.isNull()) {
    for (JsonVariant e : ext) {
      int id = e["id"] | -1;
      if (id == 0 || id == 1) {
        // id 与物理喷嘴相反：id 0 = 喷2，id 1 = 喷1
        int slot = (id == 0) ? 1 : 0;
        unpackTemp(e["temp"] | 0, st.noz[slot], st.nozTgt[slot]);
        gotNoz = true;
      }
    }
  }
  if (!gotNoz) {
    // 没有 info[] 数组（老固件/单喷头）就退回顶层字段，只能拿到主喷嘴。
    // 顶层 nozzle_temper 反映的是主喷嘴（= 喷1），放进 noz[0]。
    st.noz[0]    = p["nozzle_temper"] | 0.0f;
    st.nozTgt[0] = p["nozzle_target_temper"] | 0.0f;
    st.noz[1] = 0;
    st.nozTgt[1] = 0;
  }
  st.bed    = p["bed_temper"] | 0.0f;
  st.bedTgt = p["bed_target_temper"] | 0.0f;

  // 腔温是普通整数，**不是**位打包（31 就是 31 度）
  JsonVariant ctc = p["device"]["ctc"]["info"]["temp"];
  st.chamber = ctc.isNull() ? -1 : (int16_t)ctc.as<int>();

  st.activeNoz = (st.nozTgt[1] > 5 && st.nozTgt[1] > st.nozTgt[0]) ? 2 : 1;

  applyAms(p["ams"], st);

  // ---- 一句话说明（拼在状态词后面）----
  st.note[0] = 0;
  switch (ns) {
    case PState::PAUSE_USER:
      // 实测报文区分不了"手动暂停"和"自停但没推告警"，所以别断言是谁按的。
      // 换成操作提示：两种情况用户要做的事恰好都是这一个。
      snprintf(st.note, sizeof(st.note), "点继续恢复");
      break;
    case PState::PAUSE_MACHINE:
      // 进到这一支说明 hms / print_error / fail_reason 至少有一个非空
      if (st.hms)             snprintf(st.note, sizeof(st.note), "HMS 告警");
      else if (perr > 0)      snprintf(st.note, sizeof(st.note), "错误 %d", perr);
      else                    snprintf(st.note, sizeof(st.note), "中止码异常");
      break;
    case PState::FAILED:
      if (perr > 0) snprintf(st.note, sizeof(st.note), "错误 %d", perr);
      break;
    case PState::RUNNING:
      // 实测：100% 之后状态仍是 RUNNING，还要再等约 1 分钟才 FINISH。
      // 不解释的话，用户会以为屏卡死了。
      if (st.percent >= 100) snprintf(st.note, sizeof(st.note), "收尾中");
      break;
    default:
      break;
  }

  // ---- 计时 ----
  c.timing = (ns == PState::RUNNING || ns == PState::PAUSE_USER ||
              ns == PState::PAUSE_MACHINE);
  st.elapsedMin = (uint16_t)(c.elapsedMs / 60000);
  st.connected = true;

  if ((c.reportN % 30) == 1) {
    Serial.printf("[P] #%lu %s pct=%u L%u/%u noz=%.0f/%.0f bed=%.0f ch=%d ams=%u\n",
                  (unsigned long)c.reportN, gs, st.percent, st.layer, st.layers,
                  st.noz[0], st.noz[1], st.bed, (int)st.chamber, st.amsCount);
  }

  // 有实际变化才让调用方重绘。第一条永远算"变了"，
  // 否则开机后如果打印机正好空闲，屏幕会一直停在"连接中"。
  bool changed = (st.state != prev) || (st.percent != oldPct) ||
                 (st.remainMin != oldRem) || (st.layer != oldLay) ||
                 (st.hms != oldHms) || (st.chamber != oldCh) ||
                 fabsf(st.noz[0] - oldNoz) >= 1.0f ||
                 fabsf(st.bed - oldBed) >= 1.0f;
  if (c.reportN == 1) changed = true;
  return changed;
}

void tick(PrinterState &st) {
  uint32_t now = millis();
  uint32_t dt = now - c.lastTickAt;
  c.lastTickAt = now;

  if (c.timing) {
    // dt 突然很大说明中间被别的事阻塞过，这种一次跳几十秒的账不要记
    if (dt > 0 && dt < 3000) c.elapsedMs += dt;
    st.elapsedMin = (uint16_t)(c.elapsedMs / 60000);
  }
}

const CmdResult &lastCmdResult() { return gCmdRes; }

}  // namespace parser
