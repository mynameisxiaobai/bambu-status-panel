/**
 * ============================================================
 *  bambu_mqtt.h  ——  拓竹打印机 MQTT 客户端（M1 阶段）
 * ------------------------------------------------------------
 *  只做三件事：
 *    1) 连 WiFi（掉线自动重连，非阻塞）
 *    2) 连打印机 MQTT over TLS:8883（掉线自动重连，5 秒一次）
 *    3) 把收到的原始报文暂存到 PSRAM，交给主循环去 dump
 *
 *  为什么报文要暂存而不是在回调里直接打印：
 *    回调跑在 MQTT 的上下文里，一条 pushall 响应十几 KB，
 *    115200 波特率打印完要 1.4 秒。在这个回调里卡住太久，
 *    心跳发不出去就会被打印机踢下线。所以回调只做 memcpy，
 *    打印的事交给主循环。
 * ============================================================
 */
#pragma once
#include <Arduino.h>
#include <IPAddress.h>
#include "config.h"

namespace bambu {

// 初始化：分配缓冲、配 TLS、发起 WiFi 连接。参数非法时返回 false。
bool begin(const AppConfig &cfg);

// 必须高频调用（主循环里每次都调），内部维护所有状态机
void loop();

// ---- 状态查询（给屏幕用） ----
bool      wifiOK();
// 开机以来有没有成功连上过一次 WiFi。
// 用来区分"压根连不上（该进配网）"和"连上了又掉（重连就行）"——
// 这两种在 WiFi.status() 上长得一模一样，但处置方式完全相反。
bool      wifiEverOK();
bool      mqttOK();
IPAddress localIP();
int       rssi();               // dBm，没连上返回 0
uint32_t  reportCount();        // 累计收到的报文条数
uint32_t  lastReportSize();     // 最后一条报文的字节数
uint32_t  lastReportAgeMs();    // 距离最后一条报文多久了
uint32_t  wifiDrops();          // 本次开机以来 WiFi 掉线次数（M5 稳定性用）
uint32_t  mqttDrops();          // 本次开机以来 MQTT 掉线次数

// ---- 报文读取 ----
// 有新报文时返回 true，json/len 指向 PSRAM 里的缓冲。
// 【注意】指针在下一次收到报文前有效，别长期持有。
// 取走后必须调 releaseReport()，否则后续报文会被丢弃。
bool pollReport(const char *&json, uint32_t &len);
void releaseReport();

// 不管有没有被取走，直接拿到缓冲区里"最近一条"的内容（重放用）
const char *lastReport(uint32_t &len);

// ---- 主动指令 ----
void requestPushAll();          // 发 pushall，把打印机当前状态全取回来

// 打印控制指令（M4）。
// 返回 true 只代表"成功发到了 broker"，**不代表打印机已执行** ——
// 执行结果会从 report 主题回一条 {"print":{...,"command":"pause",
// "result":"success","sequence_id":"N"}}，由 parser 那边取。
enum class PrintCmd : uint8_t { Pause, Resume, Stop, ClearError };
bool        sendCommand(PrintCmd c);
const char *cmdName(PrintCmd c);   // "pause" / "resume" / "stop" / "clean_print_error"
uint32_t    lastSeq();             // 最近一次发出的 sequence_id（对回执用）

// ---- 调试 ----
void printConfig();             // 把配置打到串口（密码打码）

}  // namespace bambu
