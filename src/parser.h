/**
 * ============================================================
 *  parser.h  ——  M3 数据绑定层
 * ------------------------------------------------------------
 *  职责：把一条打印机报文（device/{SN}/report）转成 PrinterState。
 *
 *  为什么单独一层而不是写在 main.cpp 里：
 *    解析里带着**跨报文的状态**——已用时间要自己累计、层数要单调过滤、
 *    100% 之后还要等一分钟才算完成。这些状态有生命周期，
 *    放 main 里会变成一堆散落的 static 变量。收在一个模块里好改好测。
 *
 *  这条线守住以后，ui.cpp 一行都不用动：
 *    报文 --parser--> PrinterState --ui--> 屏幕
 * ============================================================
 */
#pragma once
#include <stdint.h>

#include "model.h"

namespace parser {

// 清空跨报文状态（切换到模拟数据、或重新开始时调用）
void reset();

// 解析并应用一条报文。
//   返回 true  = 这是状态快照，PrinterState 已更新，界面该重绘
//   返回 false = 这是指令回执 / 格式不对，什么都没改（不必重绘）
bool consume(const char *json, uint32_t len, PrinterState &st);

// 必须高频调用（主循环里每次都调）：
// 累计已用时间、维护"数据是否新鲜"。
void tick(PrinterState &st);

// ---- 指令回执（M4）----
// report 主题里混着指令执行结果，形如：
//   {"print":{"command":"pause","result":"success","sequence_id":"12"}}
// 它没有 gcode_state，所以 consume() 会返回 false（不重绘），
// 但字段本身有用：按钮点下去到底成不成，得靠这个确认。
struct CmdResult {
  uint32_t seq  = 0;      // 对应 bambu::lastSeq()，用来配对
  bool     ok   = false;
  uint32_t atMs = 0;      // 收到时刻，0 = 从没收到过
  char     name[20] = ""; // "pause" / "resume" / ...
};
const CmdResult &lastCmdResult();

}  // namespace parser
