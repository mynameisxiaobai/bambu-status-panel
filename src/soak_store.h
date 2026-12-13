#pragma once
#include <Arduino.h>

// ============================================================
//  M5 离线记录：把稳定性测试指标写进芯片 Flash
// ------------------------------------------------------------
//  串口每 2 秒打一条 [alive]，但电脑关机就没人收、数据永久丢。
//  这里在 LittleFS 里追加一份 30 秒粒度的快照，电脑开机后用
//  串口 D 命令整文件取回，tools/soak_dump.py 还原成 CSV。
//
//  文件格式（纯文本，便于肉眼核对）：
//    B,<boot_count>,<reason_id>,<uptime_s>      每次启动一行
//    S,<uptime>,<wifi>,<mqtt>,<reports>,<age_ms>,
//      <heap_kb>,<min_kb>,<wdrop>,<mdrop>,<boot>,<state>   每 30 秒一行
// ============================================================
namespace soakStore {

// 挂分区、追加启动行。失败不致命，只是没有离线记录。
bool begin(uint32_t bootCount, uint8_t resetReason);

// 从 2 秒心跳里抽样；内部按 30 秒节流。
void sample(uint32_t uptimeS, int wifi, int mqtt, uint32_t reports,
            uint32_t ageMs, uint32_t heapKb, uint32_t minKb,
            uint32_t wdrop, uint32_t mdrop, uint32_t bootCount, int state);

// 清空旧记录并重建（串口 Z），正式起跑前用一次。
void reset();

// 整文件导出到串口，工具端按 ---SOAK_BEGIN n--- / ---SOAK_END--- 取。
void dumpToSerial();

// 人读状态，串口排查用。
const char *status();

}  // namespace soakStore
