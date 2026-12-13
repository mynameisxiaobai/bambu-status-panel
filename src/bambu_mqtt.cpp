#include "bambu_mqtt.h"

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>

namespace bambu {
namespace {

// ---------------- 常量 ----------------
constexpr size_t MQTT_BUF_PRIMARY  = 20480;  // 单条报文上限，pushall 响应可能十几 KB
constexpr size_t MQTT_BUF_FALLBACK = 8192;   // 内存不够时退到 8KB（会丢大报文，但至少能连）
constexpr size_t REPORT_CAP        = 24576;  // PSRAM 里留给"最近一条报文"的空间

// ---------------- 全局状态 ----------------
AppConfig      gCfg;
WiFiClientSecure tls;
PubSubClient   mqtt(tls);

char gTopicReport[64];
char gTopicRequest[64];
char gClientId[40];

char    *gReport     = nullptr;   // PSRAM 缓冲
uint32_t gReportLen  = 0;
bool     gReportBusy = false;     // true = 主循环还没取走，新报文先丢
bool     gReportNew  = false;

uint32_t gCount    = 0;
uint32_t gLastSize = 0;
uint32_t gLastAt   = 0;

uint32_t gSeq         = 0;
uint32_t gLastMqttTry = 0;
uint32_t gWifiTryAt   = 0;
bool     gWifiWasOK   = false;
bool     gBufBig      = false;

// M5 掉线计数：72 小时里"掉过几次、恢复花了多久"是稳定性最直接的证据。
// 光看 heap 平稳说明不了问题 —— 每 5 秒重连一次但屏照常显示，也算不合格。
uint32_t gWifiDrops = 0;
uint32_t gMqttDrops = 0;
bool     gMqttWasOK = false;
bool     gWifiEverOK = false;   // 开机以来连上过没有（配网判决用）

// ---- 打印机没开机时的重连节奏 ----
// 原来失败后固定 5 秒重试一次，但一次失败的 TLS 连接本身就要阻塞：
//   select 等 TCP 建链 timeout=10s（ssl_client.cpp 里 select 的上限就是 _timeout）
//   + 握手最多 15s
// 而 gLastMqttTry 是在 connect **之前**记的 —— 等这 25 秒阻塞结束，5 秒窗口
// 早就过期了，于是下一轮 loop 立刻再连。表现就是屏幕不动、心跳断、触摸失灵，
// 看着像死锁，其实是"活锁式的连续阻塞"。
// 现在两条一起改：① 先 1.5 秒裸 TCP 探端口，探不到根本不进 TLS；
// ② 失败后指数退避（5→10→20→30 秒封顶），连上立刻复位。
uint32_t gBackoffMs = 5000;
uint32_t gFailRun   = 0;
constexpr uint32_t BACKOFF_MAX = 30000;

// ---------------- MQTT 返回值翻译 ----------------
// 这张表是排障的核心：rc=-2 和 rc=4/5 完全是两种问题，
// 前者是网络不通，后者是访问码错。分不清就会白折腾。
const char *rcText(int rc) {
  switch (rc) {
    case -4: return "超时 —— IP 不通、打印机没开机，或不在同一个网段";
    case -3: return "连接丢失 —— 网络抖动或打印机把连接踢了";
    case -2: return "TCP/TLS 握手失败 —— 8883 端口不通，或不是这台机器";
    case -1: return "未连接";
    case  1: return "协议版本不被接受";
    case  2: return "client id 被拒绝（可能重名）";
    case  3: return "服务不可用";
    case  4: return "用户名或访问码错误";
    case  5: return "未授权 —— 访问码不对，或者没开『局域网模式』";
    default: return "未知错误";
  }
}

// ---------------- 收报文（在 MQTT 上下文里，只做拷贝） ----------------
void onMessage(char *topic, uint8_t *payload, unsigned int len) {
  if (!gReport) return;

  if (gReportBusy) {
    // 上一条还没被主循环取走。M1 阶段优先保住第一条（pushall 的全量响应），
    // 丢弃后续增量，避免把关键报文覆盖掉。
    Serial.printf("[MQTT] 丢弃 %u B（上一条尚未取走）\n", len);
    return;
  }

  if (len >= REPORT_CAP) {
    Serial.printf("[MQTT] 报文 %u B 超过缓冲 %u，已截断\n",
                  len, (unsigned)(REPORT_CAP - 1));
    len = REPORT_CAP - 1;
  }

  memcpy(gReport, payload, len);
  gReport[len] = '\0';

  gReportLen  = len;
  gReportBusy = true;
  gReportNew  = true;
  gLastSize   = len;
  gLastAt     = millis();
  gCount++;
}

// ---------------- 连 MQTT ----------------
// 打印机断电时最贵的不是"连不上"，而是"连不上还死等"。
// 先用裸 TCP 探一下 8883 端口：主机不在，1.5 秒就返回，省掉 10s 建链 + 15s 握手。
// 端口通了再进 TLS —— 端口通但握手失败（打印机刚上电还没起服务）也只是慢一次。
bool portAlive() {
  WiFiClient probe;
  bool ok = probe.connect(gCfg.ip, MQTT_PORT, 1500);
  probe.stop();
  return ok;
}

bool tryConnect() {
  if (!portAlive()) {
    Serial.printf("[MQTT] %s:%d 无响应（打印机没开机 / 网络不通？）\n",
                  gCfg.ip, MQTT_PORT);
    return false;
  }

  Serial.printf("[MQTT] 连接 %s:%d ...\n", gCfg.ip, MQTT_PORT);

  // 进 TLS 期间收紧超时：正常时 10s/15s 是为了容忍慢报文，但重连时宁可早点
  // 失败交回主循环。连完（成功或失败）都恢复成宽松值。
  tls.setTimeout(4000);
  tls.setHandshakeTimeout(6000);

  uint32_t t0 = millis();
  bool ok = mqtt.connect(gClientId, MQTT_USER, gCfg.code);
  uint32_t dt = millis() - t0;

  tls.setTimeout(10000);
  tls.setHandshakeTimeout(15000);

  if (!ok) {
    int rc = mqtt.state();
    Serial.printf("[MQTT] 失败 rc=%d （%s），耗时 %lu ms\n", rc, rcText(rc), dt);
    return false;
  }

  Serial.printf("[MQTT] 已连接，耗时 %lu ms，client_id=%s\n", dt, gClientId);

  if (!mqtt.subscribe(gTopicReport, 0)) {
    Serial.printf("[MQTT] 订阅失败：%s\n", gTopicReport);
  } else {
    Serial.printf("[MQTT] 已订阅 %s\n", gTopicReport);
  }

  // 连上先拉一次全量，否则只能等打印机自己推送变化量
  requestPushAll();
  return true;
}

}  // namespace

// ============================================================
//  公开接口
// ============================================================

bool begin(const AppConfig &cfg) {
  gCfg = cfg;

  if (!gCfg.valid()) {
    Serial.println("[MQTT] 配置不完整，放弃连接");
    return false;
  }

  snprintf(gTopicReport,  sizeof(gTopicReport),  "device/%s/report",  gCfg.sn);
  snprintf(gTopicRequest, sizeof(gTopicRequest), "device/%s/request", gCfg.sn);

  // client_id 用「固定前缀 + WiFi MAC 后 3 字节」：
  //   同一块板子每次重启 ID 相同 -> broker 会清掉旧会话，不留僵尸连接；
  //   不同板子自动区分 -> 两台屏接同一台打印机时不会互相踢。
  // 纯随机 ID 是错的：每重启一次就在 broker 上留一个废弃会话。
  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(gClientId, sizeof(gClientId), "esp32s3-x2d-%02X%02X%02X",
           mac[3], mac[4], mac[5]);

  // 报文缓冲放 PSRAM，不占内部 RAM（TLS 握手本身也要几十 KB）
  gReport = (char *)ps_malloc(REPORT_CAP);
  if (!gReport) {
    Serial.println("[MQTT] PSRAM 分配失败 —— 检查 memory_type = qio_opi");
    return false;
  }

  // 拓竹用自签证书，CN 跟 IP 对不上，没法做正常校验。
  // 局域网内可接受；真要在公网用，得把打印机证书导出来做 pin。
  tls.setInsecure();
  tls.setTimeout(10);
  tls.setHandshakeTimeout(15);

  mqtt.setServer(gCfg.ip, MQTT_PORT);
  gBufBig = mqtt.setBufferSize(MQTT_BUF_PRIMARY);
  if (!gBufBig) {
    Serial.printf("[MQTT] %u 字节缓冲分配失败，退到 %u\n",
                  (unsigned)MQTT_BUF_PRIMARY, (unsigned)MQTT_BUF_FALLBACK);
    gBufBig = mqtt.setBufferSize(MQTT_BUF_FALLBACK);
  }
  mqtt.setKeepAlive(30);
  mqtt.setSocketTimeout(10);
  mqtt.setCallback(onMessage);

  Serial.printf("[MQTT] 缓冲 %s，主题 %s\n",
                gBufBig ? "20480B" : "8192B（大报文会被截断）", gTopicReport);

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);   // 关省电，否则心跳抖动容易被判超时掉线
  WiFi.begin(gCfg.ssid, gCfg.pass);
  gWifiTryAt = millis();

  // 让首次 MQTT 尝试不需要等满 5 秒重试窗口：
  // 把上次尝试时间往前拨，WiFi 一连上就立刻握手，省掉 5 秒空转。
  gLastMqttTry = millis() - 6000;

  Serial.printf("[WiFi] 开始连接 \"%s\" ...\n", gCfg.ssid);
  return true;
}

void loop() {
  // ---------- 1. WiFi ----------
  if (WiFi.status() != WL_CONNECTED) {
    if (gWifiWasOK) {
      gWifiWasOK = false;
      gWifiDrops++;
      Serial.printf("[WiFi] 连接断开，进入重连（累计 %lu 次）\n", (unsigned long)gWifiDrops);
    }
    // 15 秒还没连上就重新发起一次，避免卡死在某个中间状态
    if (millis() - gWifiTryAt > 15000) {
      gWifiTryAt = millis();
      Serial.printf("[WiFi] 重试 \"%s\"（检查是不是 5G 频段）\n", gCfg.ssid);
      WiFi.disconnect();
      WiFi.begin(gCfg.ssid, gCfg.pass);
    }
    return;
  }

  if (!gWifiWasOK) {
    gWifiWasOK = true;
    gWifiEverOK = true;
    Serial.printf("[WiFi] 已连接  IP=%s  网关=%s  RSSI=%d dBm\n",
                  WiFi.localIP().toString().c_str(),
                  WiFi.gatewayIP().toString().c_str(),
                  WiFi.RSSI());
    // 重连上也立刻恢复 MQTT，不干等 5 秒
    gLastMqttTry = millis() - 6000;
  }

  // ---------- 2. MQTT ----------
  // 掉线检测放在重连之前：连上/断开都是边沿事件，这里数一次就不会重复计。
  if (mqtt.connected()) {
    gMqttWasOK = true;
  } else if (gMqttWasOK) {
    gMqttWasOK = false;
    gMqttDrops++;
    Serial.printf("[MQTT] 连接断开（累计 %lu 次），开始重连\n", (unsigned long)gMqttDrops);
  }

  if (!mqtt.connected()) {
    if (millis() - gLastMqttTry < gBackoffMs) return;

    bool ok = tryConnect();
    // 间隔从"这次尝试结束"开始算，而不是开始之前 —— 否则一次长阻塞就把
    // 等待窗口耗光，下一轮 loop 会立刻再连，退避形同虚设。
    gLastMqttTry = millis();

    if (ok) {
      gBackoffMs = 5000;
      gFailRun   = 0;
    } else {
      gFailRun++;
      gBackoffMs = (gBackoffMs * 2 > BACKOFF_MAX) ? BACKOFF_MAX : gBackoffMs * 2;
      // 每 10 次打一行就够，打印机整夜关着也不至于把串口刷满
      if (gFailRun == 1 || gFailRun % 10 == 0) {
        Serial.printf("[MQTT] 连续失败 %lu 次，下次 %.0f 秒后再试\n",
                      (unsigned long)gFailRun, gBackoffMs / 1000.0f);
      }
    }
    return;
  }

  // ---------- 3. 收包 + 心跳 ----------
  mqtt.loop();
}

bool wifiOK()  { return WiFi.status() == WL_CONNECTED; }
bool wifiEverOK() { return gWifiEverOK; }
bool mqttOK()  { return mqtt.connected(); }
IPAddress localIP() { return WiFi.localIP(); }
int rssi()     { return wifiOK() ? WiFi.RSSI() : 0; }

uint32_t reportCount()    { return gCount; }
uint32_t lastReportSize() { return gLastSize; }
uint32_t wifiDrops()      { return gWifiDrops; }
uint32_t mqttDrops()      { return gMqttDrops; }
uint32_t lastReportAgeMs() {
  return (gCount == 0) ? 0xFFFFFFFFu : (millis() - gLastAt);
}

bool pollReport(const char *&json, uint32_t &len) {
  if (!gReportNew) return false;
  gReportNew = false;
  json = gReport;
  len  = gReportLen;
  return true;
}

void releaseReport() {
  gReportBusy = false;
}

const char *lastReport(uint32_t &len) {
  len = gReportLen;
  return gReportLen ? gReport : nullptr;
}

void requestPushAll() {
  if (!mqtt.connected()) {
    Serial.println("[MQTT] 未连接，pushall 未发送");
    return;
  }
  char buf[128];
  // sequence_id 用字符串，且每次递增。同一个 ID 发两次打印机会当没收到。
  snprintf(buf, sizeof(buf),
           "{\"pushing\":{\"sequence_id\":\"%lu\",\"command\":\"pushall\"}}",
           (unsigned long)++gSeq);

  bool ok = mqtt.publish(gTopicRequest, buf, false);
  Serial.printf("[MQTT] pushall #%lu -> %s\n", (unsigned long)gSeq, ok ? "已发送" : "发送失败");
}

// ------------------------------------------------------------------
//  打印控制指令（M4）
// ------------------------------------------------------------------
// 拓竹的指令都发到 device/<SN>/request，形如：
//   {"print":{"sequence_id":"12","command":"pause"}}
// 三个要点：
//   1) sequence_id 必须是**字符串**且每次递增，重复的 ID 机器会当没收到；
//   2) command 用全小写，pause / resume / stop / clean_print_error；
//   3) publish 成功只说明 broker 收下了，机器执行结果要看 report 回执。
static const char *cmdToStr(PrintCmd c) {
  switch (c) {
    case PrintCmd::Pause:      return "pause";
    case PrintCmd::Resume:     return "resume";
    case PrintCmd::Stop:       return "stop";
    case PrintCmd::ClearError: return "clean_print_error";
  }
  return "";
}

const char *cmdName(PrintCmd c) { return cmdToStr(c); }

uint32_t lastSeq() { return gSeq; }

bool sendCommand(PrintCmd c) {
  if (!mqtt.connected()) {
    Serial.printf("[MQTT] 未连接，%s 未发送\n", cmdToStr(c));
    return false;
  }
  char buf[128];
  uint32_t seq = ++gSeq;
  snprintf(buf, sizeof(buf),
           "{\"print\":{\"sequence_id\":\"%lu\",\"command\":\"%s\"}}",
           (unsigned long)seq, cmdToStr(c));

  bool ok = mqtt.publish(gTopicRequest, buf, false);
  Serial.printf("[MQTT] %s #%lu -> %s\n", cmdToStr(c), (unsigned long)seq,
                ok ? "已发送" : "发送失败");
  return ok;
}

void printConfig() {
  Serial.println("---- 当前配置 ----");
  Serial.printf("测试模式 : %s\n", TEST_MODE ? "开（用代码里的硬编码参数）" : "关（用 NVS 里配网的参数）");
  Serial.printf("WiFi     : %s\n", gCfg.ssid);
  Serial.printf("WiFi 密码: %s\n", gCfg.pass[0] ? "******（已填）" : "（空）");
  Serial.printf("打印机 IP: %s:%d\n", gCfg.ip, MQTT_PORT);
  Serial.printf("序列号   : %s\n", gCfg.sn);
  Serial.printf("访问码   : %s\n", gCfg.code[0] ? "********（已填）" : "（空）");
  Serial.printf("订阅主题 : %s\n", gTopicReport);
  Serial.println("------------------");
}

}  // namespace bambu
