/**
 * ============================================================
 *  wifi_portal.h —— M7 配网门户
 * ------------------------------------------------------------
 *  板子自己开一个热点（X2D-Screen-xxxx / 12345678），手机连上去
 *  打开 192.168.4.1 就能填 5 个参数，存进 NVS 后自动重启。
 *
 *  为什么不用 SmartConfig / 蓝牙配网：
 *    那两个方案手机侧要装 App 或走厂商私有协议，家里人换个 WiFi
 *    得先教会他们用某个 App。开热点 + 网页是唯一"什么都不用装"的路。
 *
 *  三个入口：
 *    ① 开机没配置          —— setup() 里自然进
 *    ② 串口 w              —— 存标志 + 重启，下一轮进配网
 *    ③ 开机 90 秒连不上 WiFi —— main loop 里自动转（只在"一次都没连上"时）
 * ============================================================
 */
#pragma once
#include <Arduino.h>

// AppConfig 定义在这里。注意不能写成 `const struct AppConfig *`：
// 那句会在这个命名空间里新声明一个 portal::AppConfig，跟全局的那个是两种类型，
// 调用处传 &gCfg 会报"无法转换"。
#include "config.h"

namespace portal {

// 起热点 + 网页服务。
// trySta = true 且 sta 有配置时，会先试着连上原来的 WiFi（AP+STA 共存）：
//   · 手机连热点照样能配网；
//   · 局域网里的电脑也能用 http://<设备IP>/ 打开同一个页面（改参数不用换网）；
//   · 顺便知道"原来的 WiFi 还通不通"，屏幕上能提前暴露问题。
bool begin(bool trySta, const AppConfig *sta);

// 主循环里调：处理 DNS 劫持与 HTTP 请求（内部会阻塞在处理器里，最长约 20 秒）
void loop();

bool active();

const char *apSsid();
const char *apPass();

// 连上热点的手机数。用来在屏幕上区分"等着人连"和"人已经连上了"
uint8_t clientCount();

// /test 期间临时连的家庭 WiFi 状态
bool staOK();
IPAddress staIP();

// ---------- 强制进配网的标志（存 NVS，重启后仍生效） ----------
// 串口 w 用它：本意是"下次开机进配网"，实现上直接紧接着重启。
void requestOnNextBoot();
bool forceRequested();
// 读一次并清掉 —— setup() 里用，保证只生效一次（否则会永远卡在配网）
bool takeForceFlag();

}  // namespace portal
