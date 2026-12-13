#include "soak_store.h"

#include <LittleFS.h>

// ============================================================
//  为什么是 LittleFS 而不是 NVS / 直接写 nvs 分区
// ------------------------------------------------------------
//  default_16MB.csv 自带 0x360000（3.375 MB）的 spiffs 分区，不用改分区表。
//  NVS 默认只有 20 KB，装不下 8640 条；而且 NVS 是 KV，不适合追加日志。
//  LittleFS 支持原地追加 + 掉电一致性，每条 flush 一次，断电最多丢最后一行。
// ============================================================

namespace soakStore {

static constexpr const char *PATH        = "/soak.log";
static constexpr uint32_t     SAMPLE_MS  = 30000;     // 30 秒一条
static constexpr size_t       MAX_BYTES  = 1500000;   // 上限，约 9 万条 / 75 天

static bool     sReady   = false;
static bool     sFull    = false;
static uint32_t sNextAt  = 0;
static uint32_t sSamples = 0;
static uint32_t sBytes   = 0;
static uint32_t sBoot    = 0;
static uint8_t  sReason  = 0;
static char     sStatus[112] = "未初始化";

static void refreshStatus() {
  snprintf(sStatus, sizeof(sStatus),
           "littlefs=%s rows=%u bytes=%u limit=%u %s",
           sReady ? "OK" : "FAIL", (unsigned)sSamples, (unsigned)sBytes,
           (unsigned)MAX_BYTES, sFull ? "FULL(停止写入)" : "写入中");
}

bool begin(uint32_t bootCount, uint8_t resetReason) {
  sBoot   = bootCount;
  sReason = resetReason;
  // 分区名显式给 "spiffs"：默认分区表 subtype 是 spiffs，
  // esp_littlefs 按 label 找分区，名字对上就不会挂错到别的分区。
  if (!LittleFS.begin(true, "/littlefs", 10, "spiffs")) {
    snprintf(sStatus, sizeof(sStatus), "LittleFS 挂载失败（离线记录不可用）");
    Serial.println("[SOAK] LittleFS 挂载失败，离线记录不可用");
    return false;
  }

  // 重启后接着写，不清空：这样导出的是一个完整 72 小时的连续序列。
  // 顺手数一遍已有 S 行，让 D 命令能报出总条数。
  File r = LittleFS.open(PATH, "r");
  if (r && r.size()) {
    sBytes = r.size();
    char line[128];
    while (r.available()) {
      int n = r.readBytesUntil('\n', line, sizeof(line) - 1);
      if (n <= 0) continue;
      line[n] = '\0';
      if (line[0] == 'S' && line[1] == ',') sSamples++;
    }
  }
  if (r) r.close();
  sFull = (sBytes >= MAX_BYTES);

  File a = LittleFS.open(PATH, "a");
  if (!a) {
    snprintf(sStatus, sizeof(sStatus), "无法打开 %s 追加", PATH);
    Serial.printf("[SOAK] 无法打开 %s 追加\n", PATH);
    return false;
  }
  // 和 S 行一样用秒 —— 早先这里写 millis() 毫秒，PC 端倒推时间会算出负跨度
  a.printf("B,%u,%u,%lu\n", (unsigned)bootCount, (unsigned)resetReason,
           (unsigned long)(millis() / 1000));
  a.flush();
  sBytes = a.size();
  a.close();

  sReady  = true;
  sNextAt = 0;              // 第一条紧跟第一次心跳写，方便烧完立刻验证
  refreshStatus();
  Serial.printf("[SOAK] 离线记录已就绪 %s\n", sStatus);
  return true;
}

void sample(uint32_t uptimeS, int wifi, int mqtt, uint32_t reports,
            uint32_t ageMs, uint32_t heapKb, uint32_t minKb,
            uint32_t wdrop, uint32_t mdrop, uint32_t bootCount, int state) {
  if (!sReady || sFull) return;
  uint32_t now = millis();
  if (now < sNextAt) return;
  sNextAt = now + SAMPLE_MS;

  File f = LittleFS.open(PATH, "a");
  if (!f) {
    sReady = false;
    snprintf(sStatus, sizeof(sStatus), "写入失败，离线记录已停用");
    return;
  }
  f.printf("S,%lu,%d,%d,%lu,%lu,%u,%u,%lu,%lu,%u,%d\n",
           (unsigned long)uptimeS, wifi, mqtt, (unsigned long)reports,
           (unsigned long)ageMs, (unsigned)heapKb, (unsigned)minKb,
           (unsigned long)wdrop, (unsigned long)mdrop,
           (unsigned)bootCount, state);
  f.flush();                // 掉电最多丢最后一行
  sBytes = f.size();
  f.close();
  sSamples++;

  if (sBytes >= MAX_BYTES) {
    sFull = true;
    Serial.println("[SOAK] 离线记录达到上限，停止写入（已有数据仍可导出）");
  }
  refreshStatus();
}

// 正式起跑前清掉旧记录（串口 Z）。不清的话试跑残留会混进 72 小时报告。
void reset() {
  if (!sReady) {
    Serial.println("[SOAK] LittleFS 未挂载，无法清空");
    return;
  }
  LittleFS.remove(PATH);
  sSamples = 0;
  sBytes   = 0;
  sFull    = false;
  File a = LittleFS.open(PATH, "a");
  if (!a) {
    sReady = false;
    snprintf(sStatus, sizeof(sStatus), "清空后无法重建记录文件");
    Serial.println("[SOAK] 清空失败");
    return;
  }
  a.printf("B,%u,%u,%lu\n", (unsigned)sBoot, (unsigned)sReason,
           (unsigned long)(millis() / 1000));
  a.flush();
  sBytes = a.size();
  a.close();
  sNextAt = 0;
  refreshStatus();
  Serial.printf("[SOAK] 记录已清空，重新起跑 %s\n", sStatus);
}

void dumpToSerial() {
  if (!sReady) {
    Serial.printf("[SOAK] 离线记录不可用：%s\n", sStatus);
    return;
  }
  File f = LittleFS.open(PATH, "r");
  if (!f) {
    Serial.println("[SOAK] 打不开记录文件");
    return;
  }
  uint32_t total = f.size();
  Serial.printf("---SOAK_BEGIN %u---\n", total);
  Serial.flush();

  uint8_t buf[128];
  while (f.available()) {
    int n = f.read(buf, sizeof(buf));
    if (n > 0) Serial.write(buf, (size_t)n);
  }
  Serial.flush();
  f.close();

  Serial.println();
  Serial.printf("---SOAK_END---\n[SOAK] 导出完成 %u 字节 / %u 条快照\n",
                total, (unsigned)sSamples);
}

const char *status() {
  return sStatus;
}

}  // namespace soakStore
