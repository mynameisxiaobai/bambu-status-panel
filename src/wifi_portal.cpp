/**
 * ============================================================
 *  wifi_portal.cpp —— M7 配网门户实现
 * ------------------------------------------------------------
 *  拓扑（为什么不早点用 SmartConfig）：
 *
 *     手机 ──WiFi──> [ESP32 热点 192.168.4.1] ──STA──> 家里路由器 ──> 打印机
 *                          ↑ 网页就长在这里面
 *
 *  三个必须踩准的点：
 *   1) 热点和"连家里 WiFi"要**共存**（WIFI_AP_STA）。只开 AP 的话板子进不了
 *      局域网，「测试连接」根本敲不到打印机 —— 那是配网页最重要的一步。
 *   2) 连 STA 之前不能先把 AP 起来再切信道。AP 默认 1 信道，路由器多半在 6/11，
 *      STA 一连上 IDF 会把 AP 一起搬过去，手机会掉线。所以先连 STA、再 softAP
 *      （此时 AP 直接起在 STA 的信道上）。
 *   3) 「测试」和「保存」都可能阻塞十几秒，期间 WebServer 停在处理器里，
 *      DNSServer 也不转 —— 可以接受，但别在处理器里再干别的事。
 * ============================================================
 */
#include "wifi_portal.h"

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <Preferences.h>

#include "web_page.h"

namespace portal {
namespace {

constexpr uint16_t HTTP_PORT  = 80;
constexpr const char *AP_PASS = "12345678";
constexpr const char *NVS_NS  = "appcfg";
constexpr const char *NVS_KEY = "wifi_force";

// 连 STA 的等待上限。路由器正常 2~5 秒，密码错时会一直转，别让人等太久。
constexpr uint32_t STA_WAIT_MS = 6000;
// /test 里的等待上限（比开机那次宽松：用户已经在等结果了，多等几秒比误报好）
constexpr uint32_t STA_TEST_MS = 18000;

WebServer sWeb(HTTP_PORT);
DNSServer sDns;

bool sActive = false;
char sSsid[33] = {0};
char sStaIp[20] = {0};
bool sStaOK = false;

// 三个 NVS 标志函数（forceRequested / requestOnNextBoot / takeForceFlag）
// 是对外接口，定义在文件末尾的公开段里，不放在这个匿名命名空间里 ——
// 放进来就是内部链接，链接时 main.cpp 会报 undefined reference。

// ---------------- 小工具 ----------------

void sendJson(int code, const JsonDocument &d) {
  String out;
  serializeJson(d, out);
  sWeb.sendHeader("Cache-Control", "no-store");
  sWeb.send(code, "application/json; charset=utf-8", out);
}

// 从表单里取一个字段并去掉首尾空白（手机上长按粘贴很容易带上空格/换行）
String argTrim(const char *name) {
  String s = sWeb.arg(name);
  s.trim();
  return s;
}

// ---------------- 路由：首页 ----------------

void handleRoot() {
  sWeb.send_P(200, "text/html; charset=utf-8", PAGE_HTML);
}

// ---------------- 路由：回填当前配置 ----------------
// 故意**不回传密码**。配网页跑在一个开放式的热点上，旁边的人只要能连上来
// 就能打开这个页面；把 WiFi 密码明文回传等于随手把家里密码贴出去。
// 密码留空 = 保存时沿用旧的，这个语义写在输入框的 placeholder 里。
void handleInfo() {
  StaticJsonDocument<320> d;
  d["ap"] = sSsid;

  // NVS 里没存过时，把 config.h 的硬编码值当成"默认值"填进去。
  // 不然第一次打开配网页是五个空框，用户得照着打印机的屏幕一个个抄 ——
  // 而这些值本来就在固件里，白白让人重打一遍没有意义。
  AppConfig c;
  bool fromNvs = configLoad(c);
  bool have    = fromNvs;
  if (!have) {
#if TEST_MODE
    configFromMacros(c);       // 拿硬编码当默认值，省掉用户重抄一遍
    have = c.valid();
#endif
  }
  d["saved"] = fromNvs;        // 只有真存进 NVS 才算"已保存"：密码留空能不能沿用看它
  if (have) {
    d["ssid"] = c.ssid;
    d["ip"]   = c.ip;
    d["sn"]   = c.sn;
    d["code"] = c.code;
  }
  sendJson(200, d);
}

// ---------------- 路由：扫描附近 WiFi ----------------
// ESP32 只认 2.4G（信道 1~13）。扫到 5G 也连不上，列出来只会让人点错，
// 所以这里直接滤掉：5G 信道号是 36 起步，用信道号判断比看频段字段可靠。
void handleScan() {
  // 每信道最多 120ms：默认的 300ms 扫 13 个信道要 9 秒多，手机那边一直转圈。
  // 120ms 实测 2 秒出头就够把楼里的网络都找出来（主动扫，不被动监听）。
  int n = WiFi.scanNetworks(false, true, false, 120);   // 同步扫、含隐藏 SSID

  DynamicJsonDocument doc(3072);
  JsonArray arr = doc.to<JsonArray>();

  for (int i = 0; i < n; i++) {
    String ssid = WiFi.SSID(i);
    int ch = WiFi.channel(i);
    if (!ssid.length() || ch > 13) continue;

    // 同一个 SSID 可能有多个 AP（mesh / 双频同名），只留第一次见到的
    bool dup = false;
    for (JsonVariant v : arr) {
      if (v["ssid"].as<String>() == ssid) { dup = true; break; }
    }
    if (dup) continue;

    JsonObject o = arr.createNestedObject();
    o["ssid"] = ssid;
    o["rssi"] = WiFi.RSSI(i);
  }
  WiFi.scanDelete();

  sendJson(200, doc);
}

// ---------------- 路由：测试连接 ----------------
// 这一步是整个配网页最有价值的地方：它把"配错了要重启才知道"变成"当场知道"。
// 分三段，每段对应一种错法，报错信息直接说人话：
//   ① 连 WiFi  —— 密码错 / 5G
//   ② 探 8883  —— IP 错 / 打印机没开机 / 不在同一个网
//   ③ TLS 登录 —— 访问码错 / 没开局域网模式
void handleTest() {
  String ssid = argTrim("ssid");
  String pass = sWeb.arg("pass");     // 密码不能 trim：首尾空格有可能是真的
  String ip   = argTrim("ip");
  String sn   = argTrim("sn");
  String code = argTrim("code");

  StaticJsonDocument<256> d;
  d["ok"] = false;

  if (!ssid.length()) { d["msg"] = "WiFi 名称是空的";        return sendJson(200, d); }
  if (!ip.length())   { d["msg"] = "打印机 IP 是空的";       return sendJson(200, d); }
  if (!code.length()) { d["msg"] = "访问码是空的";           return sendJson(200, d); }
  if (!sn.length())   { d["msg"] = "序列号是空的";           return sendJson(200, d); }

  IPAddress addr;
  if (!addr.fromString(ip)) {
    d["msg"] = "打印机 IP 格式不对，应该像 192.168.1.42（不要带 http:// 和端口）";
    return sendJson(200, d);
  }

  // ---- ① WiFi ----
  // 密码留空时用 NVS 里存的那份（用户可能只想改 IP，不想重打密码）
  if (!pass.length()) {
    AppConfig old;
    if (configLoad(old) && String(old.ssid) == ssid) pass = old.pass;
  }

  if (WiFi.SSID() != ssid || WiFi.status() != WL_CONNECTED) {
    WiFi.mode(WIFI_AP_STA);           // 热点不能掉，否则手机这边页面就断了
    WiFi.begin(ssid.c_str(), pass.c_str());
    uint32_t t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < STA_TEST_MS) {
      delay(100);
    }
  }
  if (WiFi.status() != WL_CONNECTED) {
    d["msg"] = "连不上这个 WiFi —— 密码错？还是 5G 频段（只支持 2.4G）";
    return sendJson(200, d);
  }
  sStaOK = true;
  snprintf(sStaIp, sizeof(sStaIp), "%s", WiFi.localIP().toString().c_str());

  // ---- ② 端口 ----
  WiFiClient probe;
  bool open = probe.connect(addr, MQTT_PORT, 3000);
  probe.stop();
  if (!open) {
    d["msg"] = "WiFi 通了，但打印机 8883 没响应 —— IP 错 / 打印机没开机 / 不在同一个网";
    return sendJson(200, d);
  }

  // ---- ③ TLS + MQTT 登录 ----
  // 超时压得比主连接短：页面在等，宁可早点失败也别让人盯着转圈。
  WiFiClientSecure tls;
  tls.setInsecure();                  // 拓竹自签证书，CN 跟 IP 对不上
  tls.setTimeout(4);
  tls.setHandshakeTimeout(6);

  PubSubClient pc(tls);
  pc.setServer(addr, MQTT_PORT);
  pc.setSocketTimeout(5);

  bool ok = pc.connect("esp32s3-x2d-cfgtest", MQTT_USER, code.c_str());
  int rc = pc.state();
  if (ok) pc.disconnect();
  tls.stop();

  if (ok) {
    d["ok"]  = true;
    d["msg"] = "已连接 · 打印机在线，访问码正确";
    return sendJson(200, d);
  }

  switch (rc) {
    case 4:
      d["msg"] = "访问码不对（打印机说用户名或密码错）";
      break;
    case 5:
      d["msg"] = "未授权 —— 访问码不对，或者打印机没开『局域网模式』";
      break;
    case -2:
      d["msg"] = "TLS 握手失败 —— 端口通但不是这台打印机，或固件版本不兼容";
      break;
    case 2:
      d["msg"] = "打印机拒绝了这个 client id（可能同时有别的客户端在连）";
      break;
    default:
      d["msg"] = String("打印机连上了但登录失败（rc=") + rc + "）";
      break;
  }
  sendJson(200, d);
}

// ---------------- 路由：保存 ----------------
void handleSave() {
  String ssid = argTrim("ssid");
  String pass = sWeb.arg("pass");
  String ip   = argTrim("ip");
  String sn   = argTrim("sn");
  String code = argTrim("code");

  StaticJsonDocument<256> d;

  AppConfig old;
  bool hasOld = configLoad(old);

  AppConfig c;
  memset(&c, 0, sizeof(c));
  cfgCopy(c.ssid, sizeof(c.ssid), ssid.c_str());
  cfgCopy(c.pass, sizeof(c.pass), pass.length() ? pass.c_str()
                                                : (hasOld ? old.pass : ""));
  cfgCopy(c.ip,   sizeof(c.ip),   ip.c_str());
  cfgCopy(c.sn,   sizeof(c.sn),   sn.c_str());
  cfgCopy(c.code, sizeof(c.code), code.c_str());

  if (!c.valid()) {
    d["ok"]  = false;
    d["msg"] = "还有空没填（WiFi 名 / 密码 / IP / 序列号 / 访问码）";
    return sendJson(200, d);
  }

  if (!configSave(c)) {
    d["ok"]  = false;
    d["msg"] = "写入 Flash 失败，再试一次（Flash 可能坏了）";
    return sendJson(200, d);
  }

  Serial.printf("[PORTAL] 已保存：WiFi=%s IP=%s SN=%s，准备重启\n",
                c.ssid, c.ip, c.sn);

  d["ok"]  = true;
  d["msg"] = "配置已保存，正在重启…";
  sendJson(200, d);

  // 留 1.5 秒让响应真的发出去再重启。立刻 ESP.restart() 会让浏览器
  // 报"连接被重置"，用户以为没保存成功，然后重来一遍。
  sWeb.client().flush();
  delay(1500);
  ESP.restart();
}

// ---------------- 无害请求 ----------------
void handleFavicon() { sWeb.send(204, "text/plain", ""); }

// 未匹配的路径一律跳回首页 —— 这是"强制门户"（captive portal）的关键：
// 手机连上热点后会自动探一个固定地址（iOS 探 captive.apple.com，
// Android 探 connectivitycheck.gstatic.com），我们把它们全指到配网页，
// 系统就会自动弹出"登录"窗口，用户连浏览器都不用开。
void handleNotFound() {
  sWeb.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
  sWeb.send(302, "text/plain", "");
}

}  // namespace

// ============================================================
//  公开接口
// ============================================================

// ---------------- NVS 强制标志 ----------------

bool forceRequested() {
  Preferences p;
  if (!p.begin(NVS_NS, true)) return false;
  bool f = p.getBool(NVS_KEY, false);
  p.end();
  return f;
}

void requestOnNextBoot() {
  Preferences p;
  if (p.begin(NVS_NS, false)) {
    p.putBool(NVS_KEY, true);
    p.end();
  }
}

bool takeForceFlag() {
  Preferences p;
  if (!p.begin(NVS_NS, false)) return false;
  bool f = p.getBool(NVS_KEY, false);
  if (f) p.remove(NVS_KEY);   // 只生效一次，否则会永远停在配网页
  p.end();
  return f;
}

// ---------------- 启动 --------------------

bool begin(bool trySta, const AppConfig *sta) {
  if (sActive) return true;

  WiFi.persistent(false);     // 别把每次 begin 的 SSID 写进 NVS，省 Flash 寿命
  WiFi.setSleep(false);

  // 热点名带 MAC 后两字节：一个屋子里有两块屏时不会撞名
  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
  snprintf(sSsid, sizeof(sSsid), "X2D-Screen-%02X%02X", mac[4], mac[5]);

  // ---- 先连 STA（如果本来就有配置）----
  // 顺序不能反：AP 起在 1 信道，STA 一连上 IDF 会把 AP 搬到路由器的信道，
  // 手机这时候会掉线一次。先连 STA、再 softAP，AP 就直接起在正确信道上。
  if (trySta && sta && sta->valid()) {
    Serial.printf("[PORTAL] 先试连原 WiFi \"%s\" ...\n", sta->ssid);
    WiFi.mode(WIFI_AP_STA);
    WiFi.begin(sta->ssid, sta->pass);
    uint32_t t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < STA_WAIT_MS) {
      delay(100);
    }
    if (WiFi.status() == WL_CONNECTED) {
      sStaOK = true;
      snprintf(sStaIp, sizeof(sStaIp), "%s", WiFi.localIP().toString().c_str());
      Serial.printf("[PORTAL] 原 WiFi 还在，局域网地址 %s（电脑也能开配网页）\n",
                    sStaIp);
    } else {
      Serial.println("[PORTAL] 原 WiFi 连不上（一会儿用新参数再试）");
    }
  } else {
    WiFi.mode(WIFI_AP);
  }

  // ---- 起热点 ----
  bool apOK = WiFi.softAP(sSsid, AP_PASS, 1, 0, 4);
  if (!apOK) {
    Serial.println("[PORTAL] 热点启动失败");
    return false;
  }

  sDns.start(53, "*", WiFi.softAPIP());   // 所有域名都解析到板子自己

  sWeb.on("/", handleRoot);
  sWeb.on("/info", HTTP_GET, handleInfo);
  sWeb.on("/scan", HTTP_GET, handleScan);
  sWeb.on("/test", HTTP_POST, handleTest);
  sWeb.on("/save", HTTP_POST, handleSave);
  sWeb.on("/favicon.ico", HTTP_GET, handleFavicon);
  sWeb.onNotFound(handleNotFound);
  sWeb.begin();

  sActive = true;

  Serial.println("---- 配网模式 ----");
  Serial.printf("热点   : %s\n", sSsid);
  Serial.printf("密码   : %s\n", AP_PASS);
  Serial.printf("网页   : http://%s/\n", WiFi.softAPIP().toString().c_str());
  if (sStaOK) Serial.printf("局域网 : http://%s/\n", sStaIp);
  Serial.println("填完点「保存并重启」；串口 Z 无关、C 清空配置");
  Serial.println("------------------");
  return true;
}

void loop() {
  if (!sActive) return;
  sDns.processNextRequest();
  sWeb.handleClient();
}

bool active() { return sActive; }

const char *apSsid() { return sSsid; }
const char *apPass() { return AP_PASS; }

uint8_t clientCount() { return (uint8_t)WiFi.softAPgetStationNum(); }

bool staOK() { return sStaOK && WiFi.status() == WL_CONNECTED; }

IPAddress staIP() { return WiFi.localIP(); }

}  // namespace portal
