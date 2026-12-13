/**
 * model.h —— 界面渲染用的数据模型
 *
 * 为什么单独抽一层：
 *   M2 阶段数据全是假的（mock），M3 要换成真实 MQTT 字段。
 *   如果渲染函数直接读 MQTT 字段，M2 写完 M3 要全改一遍。
 *   中间加这一层之后，M3 只需要写一个 "报告 -> PrinterState" 的转换函数，
 *   渲染代码一行不用动。
 */
#pragma once
#include <stdint.h>

enum class PState : uint8_t {
  IDLE,          // 空闲
  PREPARE,       // 预热 / 准备
  RUNNING,       // 打印中
  PAUSE_USER,    // 用户主动暂停（安静等待）
  PAUSE_MACHINE, // 机器自停（缺料/缠料/腔温异常，要喊救命）
  FINISH,        // 完成
  FAILED         // 失败
};

struct AmsSlot {
  bool     present = false;
  uint16_t color   = 0x0000;  // RGB565
  char     type[10] = "";
  uint8_t  remain  = 0;       // %
  // 打印机经常报 remain = -1（第三方料卷 / 没走 RFID），此时不能显示 0%
  bool     remainValid = false;
};

struct PrinterState {
  PState  state     = PState::IDLE;
  bool    connected = false;  // MQTT 在线
  bool    hms       = false;  // 有 HMS 告警码
  uint8_t hmsCount  = 0;
  // hms[0] 的原始码（M4 实测结构：{"attr":0x05000200,"code":0x00010007,...}）
  // 拼成 "0500-0200-0001-0007" 就是拓竹 Wiki 上的码，可直接搜。
  uint32_t hmsAttr  = 0;
  uint32_t hmsCode  = 0;
  // fail_reason 报文里是**字符串**（"0" / "50348044"），失败时非 0
  uint32_t failReason = 0;
  uint8_t wifiBars  = 0;      // 0..4

  // ---- 任务 ----
  char     file[40]   = "";
  uint8_t  percent    = 0;
  uint16_t remainMin  = 0;    // mc_remaining_time（分钟）
  uint16_t elapsedMin = 0;    // ESP32 自己计时（报文里没有耗时字段）
  uint16_t layer      = 0;      // 当前层号（1-based，parser 已把 0-based 的 layer_num 转好并封顶）
  uint16_t layers     = 0;

  // ---- 温度 ----
  float   noz[2]    = {0, 0};
  float   nozTgt[2] = {0, 0};
  float   bed       = 0;
  float   bedTgt    = 0;
  int16_t chamber   = -1;     // -1 = 无数据
  uint8_t activeNoz = 1;      // 1 或 2

  // ---- 一句话说明（暂停原因、错误摘要等）----
  // 显示在状态栏、拼在状态词后面：「● 机器自停 · 缺料 · 检查 AMS」
  // 主区那一行让给时长，所以这里要短，超过 10 个汉字会被截断
  char note[34] = "";

  // ---- 当前耗材（文件名行右侧的色块 + 类型）----
  bool     matSet   = false;
  uint16_t matColor = 0x0000;   // RGB565
  char     matName[8] = "";     // "PLA" / "PETG"，最多 7 字符

  // ---- AMS ----
  AmsSlot ams[8];
  uint8_t amsCount = 0;
  // 当前正在出料的槽位：0 = 没在用，1..8 = 槽号（= tray_now + 1）。
  // AMS 页用它给那一格加蓝边，一眼看出是哪卷在走料。
  uint8_t amsActive = 0;
};
