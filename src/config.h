/**
 * ============================================================
 *  config.h  ——  全部需要你手改的参数都在这个文件里
 * ------------------------------------------------------------
 *  M1 阶段（现在）：TEST_MODE = 1，直接用下面硬编码的参数。
 *  M2 之后      ：TEST_MODE = 0，改从配网页保存的 NVS 里读。
 *
 *  改完保存 -> VSCode 底部状态栏点 → 上传，就生效了。
 * ============================================================
 */
#pragma once
#include <Arduino.h>
#include <Preferences.h>

// ============================================================
//  ① 测试模式开关（你要的那个 bool）
// ------------------------------------------------------------
//  1 = 用本文件里的硬编码参数，跳过配网页。调试 MQTT 时用这个。
//  0 = 从 NVS 读配网页保存的参数。配网模块做好之前选 0 会提示"未配置"。
//
//  也可以在 platformio.ini 的 build_flags 里加一行 -DTEST_MODE=0 覆盖，
//  这样不改源码就能切换。
// ============================================================
#ifndef TEST_MODE
#define TEST_MODE 1
#endif


// ============================================================
//  ② 下面 5 行是要你改的，全部改成 ASCII，别留中文
// ============================================================

// 你家 WiFi 的名字和密码。
// 【注意】ESP32 只认 2.4G，5G 连不上，而且不会报"频段不对"，只会一直超时。
#define WIFI_SSID     "YOUR_WIFI_SSID"
#define WIFI_PASS     "YOUR_WIFI_PASS"

// 打印机在局域网里的 IP（机器屏幕 -> 设置 -> 网络 里能看到）
// 【注意】只填 IP，不要带 http:// 也不要带端口
#define PRINTER_IP    "192.168.1.100"

// 打印机序列号（15 位左右，字母数字混合，机器设置里能抄到）
// 【注意】S/N 里的 O 和 0、I 和 1 最容易抄错，抄完对一遍
#define PRINTER_SN    "YOUR_PRINTER_SN"

// 局域网访问码（8 位，机器屏幕 -> 设置 -> 网络 -> 局域网访问码）
// 【前提】必须先把"局域网模式"打开，不开这个码是连不上的
#define PRINTER_CODE  "YOUR_8_DIGIT_CODE"


// ============================================================
//  ③ 下面是协议常量，一般不用动
// ============================================================
#define MQTT_PORT     8883        // 拓竹固定 TLS 端口，不是 1883
#define MQTT_USER     "bblp"      // 拓竹固定用户名，不是你的账号


// ============================================================
//  ④ 配置结构体（TEST_MODE 和配网页共用同一份，省得写两套）
// ============================================================
struct AppConfig {
  char ssid[33];   // WiFi 名，最长 32
  char pass[65];   // WiFi 密码，最长 64
  char ip[40];     // 打印机地址，留点余量好支持主机名
  char sn[24];     // 序列号
  char code[16];   // 访问码

  // 五项都非空才算配置完整
  bool valid() const {
    return ssid[0] && pass[0] && ip[0] && sn[0] && code[0];
  }

  // 占位符没改的话，直接判定为"还没填"，避免傻连一个不存在的 WiFi
  bool placeholder() const {
    return strstr(ssid, "YOUR_") || strstr(sn, "YOUR_");
  }
};

// 安全拷贝，保证以 \0 结尾（strncpy 不补 \0 是老坑）
static inline void cfgCopy(char *dst, size_t n, const char *src) {
  strncpy(dst, src, n - 1);
  dst[n - 1] = '\0';
}


// ---------------- NVS 读写（给配网页和 TEST_MODE=0 用） ----------------

static inline bool configLoad(AppConfig &c) {
  Preferences p;
  if (!p.begin("appcfg", true)) return false;
  bool ok = (p.getBytesLength("cfg") == sizeof(AppConfig));
  if (ok) p.getBytes("cfg", &c, sizeof(AppConfig));
  p.end();
  return ok && c.valid();
}

static inline bool configSave(const AppConfig &c) {
  Preferences p;
  if (!p.begin("appcfg", false)) return false;
  bool ok = (p.putBytes("cfg", &c, sizeof(AppConfig)) == sizeof(AppConfig));
  p.end();
  return ok;
}

static inline void configClear() {
  Preferences p;
  if (p.begin("appcfg", false)) {
    p.clear();
    p.end();
  }
}


// ---------------- 硬编码参数 -> 结构体 ----------------

static inline void configFromMacros(AppConfig &c) {
  memset(&c, 0, sizeof(c));
  cfgCopy(c.ssid, sizeof(c.ssid), WIFI_SSID);
  cfgCopy(c.pass, sizeof(c.pass), WIFI_PASS);
  cfgCopy(c.ip,   sizeof(c.ip),   PRINTER_IP);
  cfgCopy(c.sn,   sizeof(c.sn),   PRINTER_SN);
  cfgCopy(c.code, sizeof(c.code), PRINTER_CODE);
}


// ---------------- 统一入口：按 TEST_MODE 取配置 ----------------

// 返回 false 表示没有可用配置（需要引导用户去配网）
//
// TEST_MODE=1 的语义（M7 起改过一次）：
//   原来 = 只用本文件的硬编码值，配网页存了也不认；
//   现在 = **配网页存过的优先，没有才用硬编码**。
//   这样真机上既能用手机改参数，又留着一份能跑通的兜底 —— 配网页填错
//   导致连不上时，串口敲 C 清掉 NVS 就退回 config.h 的值，不用重烧。
static inline bool configGet(AppConfig &c) {
#if TEST_MODE
  if (configLoad(c) && !c.placeholder()) return true;
  configFromMacros(c);
  return c.valid() && !c.placeholder();
#else
  return configLoad(c) && !c.placeholder();
#endif
}
