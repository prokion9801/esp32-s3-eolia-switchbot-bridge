#include <WiFi.h>
#include <WiFiUdp.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <NimBLEDevice.h>
#include <esp_task_wdt.h>
#include <math.h>
#include <time.h>
#include "secrets.h"

// ==========================================
// 1. 機器・プロトコル定数
// ==========================================
const IPAddress EOLIA_IP(EOLIA_IP_ADDR);
const IPAddress ECHONET_MCAST_IP(224, 0, 23, 0);
const uint16_t  ECHONET_PORT = 3610;

// ウォッチドッグタイムアウト（秒）
const uint32_t WDT_TIMEOUT_SEC = 30;

// BLEハートビート再送間隔（35分：GAS側30分重複排除を確実に超える間隔）
const unsigned long BLE_HEARTBEAT_INTERVAL_MS = 35UL * 60UL * 1000UL;

// BLE送信失敗時のクールダウン待機（60秒：HTTP 403等の連続連打防止）
const unsigned long BLE_FAIL_COOLDOWN_MS = 60UL * 1000UL;

// 手動エオリア全取得（MANUAL_GET）の応答待機タイムアウト（ミリ秒）
const unsigned long EOLIA_MANUAL_GET_TIMEOUT_MS = 3000UL;

// ==========================================
// 2. BLE（NimBLE）関連変数
// ==========================================
NimBLEScan* pBLEScan;

portMUX_TYPE dataMux = portMUX_INITIALIZER_UNLOCKED;
uint8_t latestMfgData[32];
size_t latestMfgLen = 0;
int latestBleRssi = 0;
bool hasNewPacket = false;

int lastTempTenths = -9999; // 0.1℃単位整数（例: 22.5℃ -> 225）
int lastHumidity   = -1;    // 1%単位整数
unsigned long lastBleSentMs = 0;
unsigned long lastBleFailMs = 0;

// 最新受信済みBLE値（GAS送信成否に関わらずデコード成功時に更新：手動BLE再送用）
bool hasLatestRxBle = false;
int latestRxTempTenths = -9999;
int latestRxHumidity   = -1;

// ==========================================
// 3. ECHONET Lite（UDP 3610）関連変数
// ==========================================
WiFiUDP udp;
uint16_t tidCounter = 1;

struct EoliaState {
  bool valid = false;
  uint8_t epc80 = 0xFF; // 動作状態 (0x30:ON, 0x31:OFF)
  uint8_t epcB0 = 0xFF; // 運転モード (0x41:自動, 0x42:冷房, 0x43:暖房, 0x44:除湿, 0x45:送風)
  uint8_t epcB3 = 0xFD; // 設定温度 (1℃整数, 0xFD:無効)
  int8_t  epcBB = -128; // 室内温度 (符号付き1℃整数)
  uint8_t epcA0 = 0xFF; // 風量 (0x41:自動/しずか, 0x32..0x36:風量1..4)
  uint8_t epcA1 = 0xFF; // 風向自動 (0x41:自動, 0x42:非自動, 0x43:上下自動)
  uint8_t epcA4 = 0xFF; // 風向上下 (0x41:上, 0x44:上中, 0x43:中央, 0x45:下中, 0x42:下)
} eolia;

enum BbSyncState {
  BB_IDLE = 0,
  BB_WAIT_DELAY,
  BB_WAIT_RESPONSE
};
BbSyncState bbSyncState = BB_IDLE;
unsigned long bbStateTimestampMs = 0;

// Wi-Fi再接続管理用
unsigned long lastWifiCheckMs = 0;
bool wifiWasConnected = false;

// ==========================================
// 3.5 Webステータス表示用キャッシュ（LAN内確認用）
// ==========================================
WebServer server(80);

struct LastSentEolia {
  bool hasData = false;
  bool gasOk = false;
  unsigned long sentMs = 0;
  char timeStr[24]  = "未送信";
  char event[16]    = "-";
  char power[8]     = "-";
  char mode[16]     = "-";
  char setTemp[16]  = "-";
  char roomTemp[16] = "-";
  char diffTemp[16] = "-";
  char fan[24]      = "-";
  char swing[48]    = "-";
} lastSentEolia;

struct LastSentBle {
  bool hasData = false;
  bool gasOk = false;
  unsigned long sentMs = 0;
  char timeStr[24] = "未送信";
  char kind[16]    = "-";
  float tempC      = 0.0f;
  int humidity     = 0;
  float absH       = 0.0f;
} lastSentBle;

void formatCurrentTimeStr(char* outBuf, size_t bufSize) {
  time_t nowSec = time(nullptr);
  if (nowSec > 1700000000) {
    struct tm tmInfo;
    localtime_r(&nowSec, &tmInfo);
    snprintf(outBuf, bufSize, "%04d/%02d/%02d %02d:%02d:%02d",
             tmInfo.tm_year + 1900,
             tmInfo.tm_mon + 1,
             tmInfo.tm_mday,
             tmInfo.tm_hour,
             tmInfo.tm_min,
             tmInfo.tm_sec);
  } else {
    snprintf(outBuf, bufSize, "NTP未同期");
  }
}

void formatElapsedStr(bool hasData, unsigned long targetMs, char* outBuf, size_t bufSize) {
  if (!hasData) {
    snprintf(outBuf, bufSize, "-");
    return;
  }
  unsigned long diffSec = (unsigned long)(millis() - targetMs) / 1000UL;
  if (diffSec < 60) {
    snprintf(outBuf, bufSize, "%lu秒前", diffSec);
  } else if (diffSec < 3600) {
    snprintf(outBuf, bufSize, "%lu分%lu秒前", diffSec / 60UL, diffSec % 60UL);
  } else {
    snprintf(outBuf, bufSize, "%lu時間%lu分前", diffSec / 3600UL, (diffSec % 3600UL) / 60UL);
  }
}

char lastActionMsg[160] = "なし";

void setLastActionMsg(const char* msg) {
  char ts[24];
  formatCurrentTimeStr(ts, sizeof(ts));
  snprintf(lastActionMsg, sizeof(lastActionMsg), "%s %s", ts, msg);
}

void redirectToRoot() {
  server.sendHeader("Location", "/", true);
  server.sendHeader("Cache-Control", "no-store");
  server.send(303, "text/plain", "See Other");
}

void handleRoot() {
  char nowStr[24];
  char eoliaElapsed[32];
  char bleElapsed[32];
  formatCurrentTimeStr(nowStr, sizeof(nowStr));
  formatElapsedStr(lastSentEolia.hasData, lastSentEolia.sentMs, eoliaElapsed, sizeof(eoliaElapsed));
  formatElapsedStr(lastSentBle.hasData, lastSentBle.sentMs, bleElapsed, sizeof(bleElapsed));

  char bleTempStr[16] = "-";
  char bleHumStr[16]  = "-";
  char bleAbsStr[16]  = "-";
  if (lastSentBle.hasData) {
    snprintf(bleTempStr, sizeof(bleTempStr), "%.1f ℃", lastSentBle.tempC);
    snprintf(bleHumStr, sizeof(bleHumStr), "%d %%", lastSentBle.humidity);
    snprintf(bleAbsStr, sizeof(bleAbsStr), "%.2f g/m³", lastSentBle.absH);
  }

  const char* eoliaGasStatus = !lastSentEolia.hasData ? "-" : (lastSentEolia.gasOk ? "成功" : "失敗");
  const char* bleGasStatus   = !lastSentBle.hasData   ? "-" : (lastSentBle.gasOk   ? "成功" : "失敗");

  static char html[6144];
  int htmlLen = snprintf(html, sizeof(html),
    "<!DOCTYPE html><html lang=\"ja\"><head>"
    "<meta charset=\"UTF-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>ESP32-S3 監視ステータス</title>"
    "<style>"
    "body{font-family:sans-serif;background:#f4f6f8;color:#222;margin:0;padding:14px;}"
    ".wrap{max-width:640px;margin:0 auto;}"
    ".top{display:flex;justify-content:space-between;align-items:center;margin-bottom:12px;gap:8px;}"
    "h1{font-size:18px;margin:0;}"
    ".btn{background:#1a73e8;color:#fff;border:none;border-radius:6px;padding:9px 14px;font-size:14px;cursor:pointer;text-decoration:none;}"
    ".btn:active{background:#1557b0;}"
    ".btn:disabled{opacity:0.55;cursor:wait;}"
    ".btn2{background:#0f766e;}"
    ".btn2:active{background:#115e59;}"
    ".actions{display:flex;gap:8px;margin-bottom:10px;flex-wrap:wrap;}"
    ".actions form{margin:0;flex:1;min-width:160px;}"
    ".actions .btn{width:100%%;}"
    ".msg{background:#e8f0fe;border-left:4px solid #1a73e8;border-radius:6px;padding:8px 10px;margin-bottom:12px;font-size:13px;}"
    ".card{background:#fff;border-radius:10px;padding:14px;margin-bottom:14px;box-shadow:0 1px 4px rgba(0,0,0,0.08);}"
    "h2{font-size:15px;margin:0 0 10px;padding-bottom:6px;border-bottom:1px solid #e5e7eb;}"
    "table{width:100%%;border-collapse:collapse;font-size:14px;}"
    "th,td{padding:7px 4px;border-bottom:1px solid #f0f0f0;text-align:left;}"
    "th{width:42%%;color:#555;font-weight:normal;}"
    "td{font-weight:bold;}"
    ".sub{font-size:12px;color:#666;font-weight:normal;}"
    ".foot{font-size:12px;color:#666;text-align:right;}"
    "</style></head><body><div class=\"wrap\">"
    "<div class=\"top\"><h1>ESP32-S3 監視ステータス</h1>"
    "<a class=\"btn\" href=\"/\">更新</a></div>"
    "<div class=\"actions\">"
    "<form method=\"post\" action=\"/eolia-sync\" onsubmit=\"this.querySelector('button').disabled=true;\">"
    "<button class=\"btn\" type=\"submit\">エオリア全取得＆送信</button></form>"
    "<form method=\"post\" action=\"/ble-send\" onsubmit=\"this.querySelector('button').disabled=true;\">"
    "<button class=\"btn btn2\" type=\"submit\">BLE再送</button></form>"
    "</div>"
    "<div class=\"msg\">操作結果: %s</div>"
    "<div class=\"card\"><h2>最後に送信したエオリアのデータ</h2><table>"
    "<tr><th>時刻</th><td>%s <span class=\"sub\">(%s / GAS:%s)</span></td></tr>"
    "<tr><th>イベント</th><td>%s</td></tr>"
    "<tr><th>電源</th><td>%s</td></tr>"
    "<tr><th>運転モード</th><td>%s</td></tr>"
    "<tr><th>設定温度</th><td>%s</td></tr>"
    "<tr><th>室温 (0xBB)</th><td>%s</td></tr>"
    "<tr><th>SwitchBot室温との乖離</th><td>%s</td></tr>"
    "<tr><th>風量</th><td>%s</td></tr>"
    "<tr><th>風向</th><td>%s</td></tr>"
    "</table></div>"
    "<div class=\"card\"><h2>最後に送信したSwitchBotのデータ</h2><table>"
    "<tr><th>時刻</th><td>%s <span class=\"sub\">(%s / %s / GAS:%s)</span></td></tr>"
    "<tr><th>温度</th><td>%s</td></tr>"
    "<tr><th>相対湿度</th><td>%s</td></tr>"
    "<tr><th>絶対湿度</th><td>%s</td></tr>"
    "</table></div>"
    "<div class=\"foot\">現在時刻: %s | Wi-Fi: %ddBm | 稼働: %lu分</div>"
    "</div></body></html>",
    lastActionMsg,
    lastSentEolia.timeStr, eoliaElapsed, eoliaGasStatus,
    lastSentEolia.event,
    lastSentEolia.power,
    lastSentEolia.mode,
    lastSentEolia.setTemp,
    lastSentEolia.roomTemp,
    lastSentEolia.diffTemp,
    lastSentEolia.fan,
    lastSentEolia.swing,
    lastSentBle.timeStr, bleElapsed, lastSentBle.kind, bleGasStatus,
    bleTempStr,
    bleHumStr,
    bleAbsStr,
    nowStr, WiFi.RSSI(), millis() / 60000UL
  );

  if (htmlLen < 0 || htmlLen >= (int)sizeof(html)) {
    Serial.printf("[WEB] WARN: html buffer truncated (%d/%u bytes)\n", htmlLen, (unsigned)sizeof(html));
  }
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "text/html; charset=utf-8", html);
}

// ==========================================
// 4. GAS HTTPS POST 送信処理
// ==========================================
bool postJsonToGas(const String& jsonPayload, const char* logTag) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.printf("[GAS:%s] SKIP (Wi-Fi disconnected)\n", logTag);
    return false;
  }

  for (int attempt = 1; attempt <= 2; attempt++) {
    esp_task_wdt_reset();

    WiFiClientSecure client;
    client.setInsecure(); // ルート証明書期限切れによる長期運用停止を防止
    client.setTimeout(15);

    HTTPClient http;
    // GASはdoPost()実行完了後にHTTP 302を返すため、リダイレクト先を追跡せず302を成功とする
    http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
    http.setTimeout(15000);

    if (!http.begin(client, GAS_WEBHOOK_URL)) {
      Serial.printf("[GAS:%s] http.begin failed (attempt %d)\n", logTag, attempt);
      delay(1000);
      continue;
    }

    http.addHeader("Content-Type", "application/json");
    int httpCode = http.POST(jsonPayload);
    esp_task_wdt_reset();

    if (httpCode == 200 || httpCode == 302) {
      http.end();
      Serial.printf("[GAS:%s] OK (HTTP %d)\n", logTag, httpCode);
      return true;
    } else if (httpCode > 0) {
      Serial.printf("[GAS:%s] WARN (HTTP %d, attempt %d)\n", logTag, httpCode, attempt);
      http.end();
    } else {
      Serial.printf("[GAS:%s] ERR (%s, attempt %d)\n",
                    logTag, http.errorToString(httpCode).c_str(), attempt);
      http.end();
    }

    if (attempt < 2) {
      delay(1000);
    }
  }
  return false;
}

bool sendBleToGas(float tempC, int humidity, float absH) {
  char payload[320];
  snprintf(payload, sizeof(payload),
           "{\"source\":\"esp32_ble\",\"token\":\"%s\",\"context\":{"
           "\"deviceMac\":\"%s\",\"temperature\":%.1f,\"humidity\":%d,\"absHumidity\":%.2f}}",
           BLE_AUTH_TOKEN,
           SWITCHBOT_HUB2_MAC,
           tempC,
           humidity,
           absH);
  return postJsonToGas(String(payload), "BLE");
}

// ==========================================
// 5. BLEデコード・絶対湿度計算
// ==========================================
float calcAbsoluteHumidity(float tempC, float rh) {
  float es = 6.1078f * powf(10.0f, (7.5f * tempC) / (tempC + 237.3f));
  float e  = es * (rh / 100.0f);
  return (216.7f * e) / (tempC + 273.15f);
}

bool decodeHub2MfgData(const uint8_t* data, size_t len, int& tempTenths, int& humidity) {
  if (len < 18) return false;
  if (data[0] != 0x69 || data[1] != 0x09) return false;

  int decPart = data[15] & 0x0F;
  int intPart = data[16] & 0x7F;
  int sign    = (data[16] & 0x80) ? 1 : -1;
  int humVal  = data[17] & 0x7F;

  tempTenths = sign * (intPart * 10 + decPart);
  humidity   = humVal;
  return true;
}

class MyScanCallbacks : public NimBLEScanCallbacks {
  void onResult(const NimBLEAdvertisedDevice* advertisedDevice) override {
    std::string addr = advertisedDevice->getAddress().toString();
    for (auto& c : addr) c = tolower(c);

    if (addr == SWITCHBOT_HUB2_MAC && advertisedDevice->haveManufacturerData()) {
      std::string mfg = advertisedDevice->getManufacturerData();
      size_t copyLen = (mfg.length() < sizeof(latestMfgData)) ? mfg.length() : sizeof(latestMfgData);

      portENTER_CRITICAL(&dataMux);
      memcpy(latestMfgData, mfg.data(), copyLen);
      latestMfgLen = copyLen;
      latestBleRssi = advertisedDevice->getRSSI();
      hasNewPacket = true;
      portEXIT_CRITICAL(&dataMux);
    }
  }
};

// ==========================================
// 6. ECHONET Lite 電文送信・解析・ログ・GAS通知
// ==========================================
const char* modeToStr(uint8_t b0) {
  switch (b0) {
    case 0x41: return "自動";
    case 0x42: return "冷房";
    case 0x43: return "暖房";
    case 0x44: return "除湿";
    case 0x45: return "送風";
    default:   return "不明";
  }
}

const char* fanToStr(uint8_t a0) {
  switch (a0) {
    case 0x41: return "自動/しずか";
    case 0x32: return "風量1";
    case 0x33: return "風量2";
    case 0x34: return "風量3";
    case 0x36: return "風量4";
    default:   return "不明";
  }
}

const char* swingAutoToStr(uint8_t a1) {
  switch (a1) {
    case 0x41: return "自動";
    case 0x42: return "非自動";
    case 0x43: return "上下自動";
    default:   return "不明";
  }
}

const char* vaneVertToStr(uint8_t a4) {
  switch (a4) {
    case 0x41: return "上(水平)";
    case 0x44: return "上中";
    case 0x43: return "中央";
    case 0x45: return "下中";
    case 0x42: return "下";
    default:   return "不明";
  }
}

bool reportEoliaStatus(const char* tag) {
  const char* powerStr = (eolia.epc80 == 0x30) ? "ON" : ((eolia.epc80 == 0x31) ? "OFF" : "???");

  char setTempStr[16];
  if (eolia.epcB3 == 0xFD || eolia.epcB3 == 0xFF) {
    snprintf(setTempStr, sizeof(setTempStr), "--");
  } else {
    snprintf(setTempStr, sizeof(setTempStr), "%d℃", eolia.epcB3);
  }

  char roomTempStr[16];
  if (eolia.epcBB == -128) {
    snprintf(roomTempStr, sizeof(roomTempStr), "--");
  } else {
    snprintf(roomTempStr, sizeof(roomTempStr), "%d℃", eolia.epcBB);
  }

  char diffValStr[16];
  char diffLogStr[28];
  if (eolia.epcBB != -128 && lastTempTenths != -9999) {
    float diff = (float)eolia.epcBB - (lastTempTenths / 10.0f);
    snprintf(diffValStr, sizeof(diffValStr), "%+.1f℃", diff);
    snprintf(diffLogStr, sizeof(diffLogStr), " | 乖離=%s", diffValStr);
  } else {
    snprintf(diffValStr, sizeof(diffValStr), "--");
    diffLogStr[0] = '\0';
  }

  char swingStr[48];
  snprintf(swingStr, sizeof(swingStr), "%s/%s", swingAutoToStr(eolia.epcA1), vaneVertToStr(eolia.epcA4));

  // シリアル出力
  Serial.printf("[EOLIA:%s] %-3s | モード=%s | 設定=%s | 室温(0xBB)=%s%s | 風量=%s | 風向=%s\n",
                tag,
                powerStr,
                modeToStr(eolia.epcB0),
                setTempStr,
                roomTempStr,
                diffLogStr,
                fanToStr(eolia.epcA0),
                swingStr);

  // GASへ通知（INIT_GET / INF+BB / INF_NO_BB すべて送信）
  char payload[512];
  snprintf(payload, sizeof(payload),
           "{\"source\":\"esp32_eolia\",\"token\":\"%s\",\"context\":{"
           "\"event\":\"%s\",\"power\":\"%s\",\"mode\":\"%s\",\"setTemp\":\"%s\","
           "\"roomTemp\":\"%s\",\"diffTemp\":\"%s\",\"fan\":\"%s\",\"swing\":\"%s\"}}",
           BLE_AUTH_TOKEN,
           tag,
           powerStr,
           modeToStr(eolia.epcB0),
           setTempStr,
           roomTempStr,
           diffValStr,
           fanToStr(eolia.epcA0),
           swingStr);
  bool gasOk = postJsonToGas(String(payload), "EOLIA");

  // Web表示用キャッシュ更新（送信成否に関わらず最新データで更新）
  lastSentEolia.hasData = true;
  lastSentEolia.gasOk   = gasOk;
  lastSentEolia.sentMs  = millis();
  formatCurrentTimeStr(lastSentEolia.timeStr, sizeof(lastSentEolia.timeStr));
  snprintf(lastSentEolia.event,    sizeof(lastSentEolia.event),    "%s", tag);
  snprintf(lastSentEolia.power,    sizeof(lastSentEolia.power),    "%s", powerStr);
  snprintf(lastSentEolia.mode,     sizeof(lastSentEolia.mode),     "%s", modeToStr(eolia.epcB0));
  snprintf(lastSentEolia.setTemp,  sizeof(lastSentEolia.setTemp),  "%s", setTempStr);
  snprintf(lastSentEolia.roomTemp, sizeof(lastSentEolia.roomTemp), "%s", roomTempStr);
  snprintf(lastSentEolia.diffTemp, sizeof(lastSentEolia.diffTemp), "%s", diffValStr);
  snprintf(lastSentEolia.fan,      sizeof(lastSentEolia.fan),      "%s", fanToStr(eolia.epcA0));
  snprintf(lastSentEolia.swing,    sizeof(lastSentEolia.swing),    "%s", swingStr);
  return gasOk;
}

uint16_t sendEchonetGet(const uint8_t* epcs, uint8_t opc) {
  uint8_t pkt[64];
  int idx = 0;

  pkt[idx++] = 0x10;
  pkt[idx++] = 0x81;

  uint16_t tid = tidCounter++;
  pkt[idx++] = (tid >> 8) & 0xFF;
  pkt[idx++] = tid & 0xFF;

  pkt[idx++] = 0x05;
  pkt[idx++] = 0xFF;
  pkt[idx++] = 0x01;

  pkt[idx++] = 0x01;
  pkt[idx++] = 0x30;
  pkt[idx++] = 0x01;

  pkt[idx++] = 0x62;
  pkt[idx++] = opc;

  for (uint8_t i = 0; i < opc; i++) {
    pkt[idx++] = epcs[i];
    pkt[idx++] = 0x00;
  }

  udp.beginPacket(EOLIA_IP, ECHONET_PORT);
  udp.write(pkt, idx);
  udp.endPacket();
  return tid;
}

uint16_t requestEoliaFull7() {
  const uint8_t epcs[7] = {0x80, 0xB0, 0xB3, 0xBB, 0xA0, 0xA1, 0xA4};
  return sendEchonetGet(epcs, 7);
}

void requestEoliaRoomTempOnly() {
  const uint8_t epc[1] = {0xBB};
  sendEchonetGet(epc, 1);
}

void startEchonetUdp() {
  udp.stop();
  if (udp.beginMulticast(ECHONET_MCAST_IP, ECHONET_PORT)) {
    Serial.println("[NET] ECHONET Lite UDP 3610 & Multicast (224.0.23.0) Ready!");
  } else {
    Serial.println("[WARN] Multicast begin failed, fallback to unicast UDP 3610");
    udp.begin(ECHONET_PORT);
  }
}

bool applyEchonetProps(const uint8_t* buf, int len, uint8_t opc, bool& gotBb) {
  bool triggerChanged = false;
  gotBb = false;
  int pos = 12;

  for (uint8_t i = 0; i < opc; i++) {
    if (pos + 2 > len) break;
    uint8_t epc = buf[pos++];
    uint8_t pdc = buf[pos++];
    if (pos + pdc > len) break;

    if (pdc == 1) {
      uint8_t val = buf[pos];
      switch (epc) {
        case 0x80:
          if (eolia.epc80 != val) { eolia.epc80 = val; triggerChanged = true; }
          break;
        case 0xB0:
          if (eolia.epcB0 != val) { eolia.epcB0 = val; triggerChanged = true; }
          break;
        case 0xB3:
          if (eolia.epcB3 != val) { eolia.epcB3 = val; triggerChanged = true; }
          break;
        case 0xA0:
          if (eolia.epcA0 != val) { eolia.epcA0 = val; triggerChanged = true; }
          break;
        case 0xA1:
          if (eolia.epcA1 != val) { eolia.epcA1 = val; triggerChanged = true; }
          break;
        case 0xA4:
          if (eolia.epcA4 != val) { eolia.epcA4 = val; triggerChanged = true; }
          break;
        case 0xBB:
          eolia.epcBB = (int8_t)val;
          gotBb = true;
          break;
      }
    }
    pos += pdc;
  }
  return triggerChanged;
}

void handleEchonetPacket() {
  int packetSize = udp.parsePacket();
  if (packetSize <= 0) return;

  IPAddress remoteIp = udp.remoteIP();
  uint8_t buf[256];
  int len = udp.read(buf, sizeof(buf));

  if (remoteIp != EOLIA_IP) return;
  if (len < 12) return;
  if (buf[0] != 0x10 || buf[1] != 0x81) return;

  uint8_t esv = buf[10];
  uint8_t opc = buf[11];

  if (esv != 0x72 && esv != 0x73) return;

  bool gotBb = false;
  bool triggerChanged = applyEchonetProps(buf, len, opc, gotBb);

  if (esv == 0x72) {
    eolia.valid = true;
    if (opc >= 6) {
      reportEoliaStatus("INIT_GET");
    } else if (gotBb) {
      bbSyncState = BB_IDLE;
      reportEoliaStatus("INF+BB");
    }
  } else if (esv == 0x73) {
    if (triggerChanged || !eolia.valid) {
      eolia.valid = true;
      bbSyncState = BB_WAIT_DELAY;
      bbStateTimestampMs = millis();
    }
  }
}

void processEoliaBbSync() {
  unsigned long now = millis();
  if (bbSyncState == BB_WAIT_DELAY) {
    if (now - bbStateTimestampMs >= 100) {
      requestEoliaRoomTempOnly();
      bbSyncState = BB_WAIT_RESPONSE;
      bbStateTimestampMs = now;
    }
  } else if (bbSyncState == BB_WAIT_RESPONSE) {
    if (now - bbStateTimestampMs >= 1500) {
      bbSyncState = BB_IDLE;
      reportEoliaStatus("INF_NO_BB");
    }
  }
}

// ==========================================
// 6.5 Web手動操作ハンドラ（POST -> 303 PRG）
// ==========================================
void handleEoliaSync() {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[EOLIA:MANUAL_GET] SKIP (Wi-Fi disconnected)");
    setLastActionMsg("エオリア全取得失敗（Wi-Fi未接続）");
    redirectToRoot();
    return;
  }

  esp_task_wdt_reset();
  uint16_t targetTid = requestEoliaFull7();
  unsigned long startMs = millis();
  bool gotManualRes = false;

  while ((unsigned long)(millis() - startMs) < EOLIA_MANUAL_GET_TIMEOUT_MS) {
    esp_task_wdt_reset();
    int packetSize = udp.parsePacket();
    if (packetSize > 0) {
      IPAddress remoteIp = udp.remoteIP();
      uint8_t buf[256];
      int len = udp.read(buf, sizeof(buf));
      if (remoteIp == EOLIA_IP && len >= 12 && buf[0] == 0x10 && buf[1] == 0x81) {
        uint16_t rxTid = ((uint16_t)buf[2] << 8) | buf[3];
        uint8_t esv = buf[10];
        uint8_t opc = buf[11];

        if (esv == 0x72 && rxTid == targetTid && opc >= 6) {
          bool gotBb = false;
          applyEchonetProps(buf, len, opc, gotBb);
          eolia.valid = true;
          bbSyncState = BB_IDLE;
          gotManualRes = true;
          break;
        } else if (esv == 0x73) {
          // 待機中に届いた自発INFは取り違えず、タイムアウト時の補完予約のみ行う
          bool gotBb = false;
          bool triggerChanged = applyEchonetProps(buf, len, opc, gotBb);
          if (triggerChanged || !eolia.valid) {
            eolia.valid = true;
            bbSyncState = BB_WAIT_DELAY;
            bbStateTimestampMs = millis();
          }
        }
      }
    } else {
      delay(10);
    }
  }

  if (gotManualRes) {
    bool gasOk = reportEoliaStatus("MANUAL_GET");
    setLastActionMsg(gasOk ? "エオリア全取得OK / GAS送信OK" : "エオリア全取得OK / GAS送信失敗");
  } else {
    Serial.println("[EOLIA:MANUAL_GET] WARN (Get timeout)");
    setLastActionMsg("エオリアGetタイムアウト");
  }
  redirectToRoot();
}

void handleBleSend() {
  if (!hasLatestRxBle) {
    Serial.println("[BLE:MANUAL] SKIP (No BLE data received yet)");
    setLastActionMsg("BLE未受信のためスキップ");
    redirectToRoot();
    return;
  }

  esp_task_wdt_reset();
  unsigned long now = millis();
  float tempC = latestRxTempTenths / 10.0f;
  float absH  = calcAbsoluteHumidity(tempC, (float)latestRxHumidity);

  Serial.printf("[BLE:MANUAL] Temp=%.1f C | Hum=%d %% | AbsHum=%.2f g/m3 | WiFi_RSSI=%ddBm\n",
                tempC, latestRxHumidity, absH, WiFi.RSSI());

  // 手動再送時は BLE_FAIL_COOLDOWN_MS をバイパスして即送信
  bool bleGasOk = sendBleToGas(tempC, latestRxHumidity, absH);

  // Web表示用キャッシュ更新（送信成否に関わらず最新データで更新）
  lastSentBle.hasData  = true;
  lastSentBle.gasOk    = bleGasOk;
  lastSentBle.sentMs   = now;
  formatCurrentTimeStr(lastSentBle.timeStr, sizeof(lastSentBle.timeStr));
  snprintf(lastSentBle.kind, sizeof(lastSentBle.kind), "MANUAL");
  lastSentBle.tempC    = tempC;
  lastSentBle.humidity = latestRxHumidity;
  lastSentBle.absH     = absH;

  if (bleGasOk) {
    lastTempTenths = latestRxTempTenths;
    lastHumidity   = latestRxHumidity;
    lastBleSentMs  = now;
    lastBleFailMs  = 0;
    setLastActionMsg("BLE再送OK");
  } else {
    lastBleFailMs  = now;
    setLastActionMsg("BLE再送失敗（GASエラー）");
  }
  redirectToRoot();
}

// ==========================================
// 7. Wi-Fi接続・監視
// ==========================================
void ensureWifiConnected() {
  unsigned long now = millis();
  if (now - lastWifiCheckMs < 5000) return;
  lastWifiCheckMs = now;

  wl_status_t st = WiFi.status();
  if (st == WL_CONNECTED) {
    if (!wifiWasConnected) {
      wifiWasConnected = true;
      Serial.printf("[NET] Wi-Fi Reconnected! IP=%s | RSSI=%ddBm\n",
                    WiFi.localIP().toString().c_str(), WiFi.RSSI());
      startEchonetUdp();
      requestEoliaFull7();
    }
  } else {
    if (wifiWasConnected) {
      wifiWasConnected = false;
      Serial.println("[WARN] Wi-Fi Disconnected! Reconnecting...");
    }
    if (st == WL_DISCONNECTED || st == WL_CONNECTION_LOST || st == WL_NO_SSID_AVAIL) {
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    }
  }
}

// ==========================================
// 8. setup / loop
// ==========================================
void setup() {
  Serial.begin(115200);
  delay(1000);

  Serial.println();
  Serial.println("=== ESP32-S3 SwitchBot BLE + Eolia ECHONET Lite Bridge (v4.3: Web Status + NTP) ===");

  // 1. ハードウェアウォッチドッグ設定（既定初期化済みの場合はreconfigureで上書き）
  esp_task_wdt_config_t wdtConfig = {
    .timeout_ms = WDT_TIMEOUT_SEC * 1000,
    .idle_core_mask = 0,
    .trigger_panic = true
  };
  if (esp_task_wdt_reconfigure(&wdtConfig) != ESP_OK) {
    esp_task_wdt_init(&wdtConfig);
  }
  esp_task_wdt_add(NULL);

  // 2. Wi-Fi初期接続
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting Wi-Fi");
  while (WiFi.status() != WL_CONNECTED) {
    esp_task_wdt_reset();
    delay(500);
    Serial.print(".");
  }
  wifiWasConnected = true;
  Serial.println();
  Serial.printf("[NET] Wi-Fi Connected! IP=%s | MAC=%s | RSSI=%ddBm\n",
                WiFi.localIP().toString().c_str(),
                WiFi.macAddress().c_str(),
                WiFi.RSSI());

  // 2.5 NTP時刻同期（JST = UTC+9）＆ LAN内Webサーバ開始
  configTime(9 * 3600, 0, "ntp.nict.jp", "pool.ntp.org");
  server.on("/", HTTP_GET, handleRoot);
  server.on("/eolia-sync", HTTP_POST, handleEoliaSync);
  server.on("/ble-send", HTTP_POST, handleBleSend);
  server.begin();
  Serial.printf("[NET] HTTP Status Server Ready: http://%s/\n", WiFi.localIP().toString().c_str());

  // 3. ECHONET Lite UDP 3610 開始
  startEchonetUdp();

  // 4. NimBLEパッシブスキャン初期化（Wi-Fi共存設定）
  NimBLEDevice::init("");
  pBLEScan = NimBLEDevice::getScan();
  pBLEScan->setScanCallbacks(new MyScanCallbacks(), true);
  pBLEScan->setActiveScan(false);
  pBLEScan->setInterval(160); // 100ms
  pBLEScan->setWindow(80);    // 50ms

  // 5. 起動直後にエオリアへ確定7項目 Get を送信
  delay(300);
  requestEoliaFull7();
}

void loop() {
  esp_task_wdt_reset();

  // 1. Wi-Fi切断監視・自動復帰 & LAN内HTTPリクエスト処理
  ensureWifiConnected();
  server.handleClient();

  // 2. BLE短周期スキャン（300ms）
  pBLEScan->getResults(300, false);
  pBLEScan->clearResults();

  // 3. ECHONET Lite 受信および 0xBB 補完ステート進行
  if (WiFi.status() == WL_CONNECTED) {
    handleEchonetPacket();
    processEoliaBbSync();
  }

  // 4. BLE温湿度パケット処理・変化検知・ハートビート再送・GAS送信
  uint8_t buf[32];
  size_t len = 0;
  int rssi = 0;
  bool gotPacket = false;

  portENTER_CRITICAL(&dataMux);
  if (hasNewPacket) {
    memcpy(buf, latestMfgData, latestMfgLen);
    len = latestMfgLen;
    rssi = latestBleRssi;
    hasNewPacket = false;
    gotPacket = true;
  }
  portEXIT_CRITICAL(&dataMux);

  if (gotPacket) {
    int tempTenths = 0;
    int humidity   = 0;
    if (decodeHub2MfgData(buf, len, tempTenths, humidity)) {
      hasLatestRxBle     = true;
      latestRxTempTenths = tempTenths;
      latestRxHumidity   = humidity;
      unsigned long now = millis();
      bool isChanged   = (tempTenths != lastTempTenths || humidity != lastHumidity);
      bool isHeartbeat = (!isChanged && lastTempTenths != -9999 &&
                          (unsigned long)(now - lastBleSentMs) >= BLE_HEARTBEAT_INTERVAL_MS);
      bool inCooldown  = (lastBleFailMs != 0 &&
                          (unsigned long)(now - lastBleFailMs) < BLE_FAIL_COOLDOWN_MS);

      if ((isChanged || isHeartbeat) && !inCooldown) {
        float tempC = tempTenths / 10.0f;
        float absH  = calcAbsoluteHumidity(tempC, (float)humidity);
        const char* kindStr = isChanged ? "CHANGE" : "HEARTBEAT";

        Serial.printf("[BLE:%s] Temp=%.1f C | Hum=%d %% | AbsHum=%.2f g/m3 | BLE_RSSI=%ddBm | WiFi_RSSI=%ddBm\n",
                      kindStr,
                      tempC, humidity, absH, rssi, WiFi.RSSI());

        bool bleGasOk = sendBleToGas(tempC, humidity, absH);

        // Web表示用キャッシュ更新（送信成否に関わらず最新データで更新）
        lastSentBle.hasData  = true;
        lastSentBle.gasOk    = bleGasOk;
        lastSentBle.sentMs   = now;
        formatCurrentTimeStr(lastSentBle.timeStr, sizeof(lastSentBle.timeStr));
        snprintf(lastSentBle.kind, sizeof(lastSentBle.kind), "%s", kindStr);
        lastSentBle.tempC    = tempC;
        lastSentBle.humidity = humidity;
        lastSentBle.absH     = absH;

        if (bleGasOk) {
          lastTempTenths = tempTenths;
          lastHumidity   = humidity;
          lastBleSentMs  = now;
          lastBleFailMs  = 0;
        } else {
          lastBleFailMs  = now;
        }
      }
    }
  }
}
