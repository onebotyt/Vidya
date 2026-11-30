/**
 * ═══════════════════════════════════════════════════════════════════════════
 * VIDYAOS ESP32 BIOMETRIC ATTENDANCE TERMINAL — MAIN FIRMWARE
 * File: esp32_firmware/VidyaOS_ESP32_Biometric_Node/VidyaOS_ESP32_Biometric_Node.ino
 *
 * Implements all Specifications & Behavioral Modes:
 *   1. Hardware Pinout Map: AS608, 0.96" OLED (SSD1306), W25Qxx SPI Flash,
 *      Piezo Buzzer (GPIO 14), 4 Status LEDs (WiFi Blue 27, Success Green 25,
 *      Fail Red 26, Low Batt Amber 4), 2S Battery Telemetry (GPIO 34).
 *   2. Behavioral Conditions & Operational Modes:
 *      - Successful Attendance: 2s 2400Hz beep, Green LED 2.5s, OLED details.
 *      - Failed Attendance: 3 short beeps, Red LED flashes 3x, OLED error.
 *      - Unregistered Finger: Continuous rapid 800Hz tone (< 2s), Red LED 2.0s, OLED alert.
 *      - Low Battery: 5 beeps in 5s, Amber LED solid/slow pulse, OLED battery gauge.
 *      - Idle / Standby: Blue WiFi LED, Clock, RSSI, Battery %, Scan prompt.
 *      - Auto Sleep: OLED off, LEDs off, wake on AS608 prism touch (GPIO 33).
 *   3. Secure Dual-Layer Slot Allocation & Two-Way Verification Protocol:
 *      - Matches AS608 slot_id, resolves student_id in W25Qxx / RAM.
 *      - Transmits AES-256-GCM encrypted { device_uid, student_id, slot_id, enrollment_no }.
 *      - Server verifies slot_id against device registry before marking PRESENT.
 * ═══════════════════════════════════════════════════════════════════════════
 */

#include <WiFi.h>
#include <WiFiMulti.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <PubSubClient.h>
#include <WiFiClientSecure.h>
#include <Update.h>
#include <esp_sleep.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include "time.h"
#include "config.h"
#include "crypto_aes_gcm.h"
#include "w25q32_storage.h"
#include "as608_driver.h"
#include "oled_buzzer_ui.h"

VidyaCryptoEngine   cryptoEngine;
W25Q32FlashManager  flashStorage;
VidyaAS608Sensor    fingerprintSensor(&Serial2);
VidyaPeripheralsUI  ui;
WiFiMulti           wifiMulti;
Preferences         wifiPrefs;
Preferences         cfgPrefs;
WiFiClient          tcpClient;
PubSubClient        mqttClient(tcpClient);

String currentConnectedSsid = WIFI_SSID;
String defaultWifiSsid      = DEFAULT_FACTORY_WIFI_SSID;
String defaultWifiPass      = DEFAULT_FACTORY_WIFI_PASS;
String fallbackWifiSsid     = FALLBACK_WIFI_SSID;
String fallbackWifiPass     = FALLBACK_WIFI_PASS;
uint32_t fallbackTimeoutMs  = 10000UL;
String activeDeviceUid      = DEVICE_UID;
String activeAesSecret      = DEVICE_AES_SECRET;
String activeServerUrl      = VIDYAOS_SERVER_BASE_URL;
String serialCmdBuffer      = "";

unsigned long lastHeartbeatMs     = 0;
unsigned long lastActivityMs      = 0;
unsigned long lastBatteryCheckMs  = 0;
unsigned long lastLowBattAlertMs  = 0;
unsigned long lastMqttRetryMs     = 0;
volatile bool isServerConnected   = false;
volatile unsigned long lastServerOkMs = 0;
unsigned long lastWifiReconnectMs = 0;
unsigned long lastDisplayMs       = 0;

// UI State Management: Prevents display freezes after events
enum TerminalUiState {
  UI_STATE_IDLE,
  UI_STATE_BANNER,
  UI_STATE_ENROLL,
  UI_STATE_USB_CONFIG
};

TerminalUiState currentUiState = UI_STATE_IDLE;
unsigned long bannerExpireMs    = 0;
SemaphoreHandle_t displayMutex  = NULL;
volatile bool isBatteryLowFlag  = false;

static const char* activeEnrollName = "";
static uint16_t    activeEnrollRoll = 0;

void onEnrollStageUpdate(const char* stageMsg) {
  Serial.printf("[ENROLL][STAGE] %s\n", stageMsg);
  if (displayMutex != NULL && xSemaphoreTake(displayMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    ui.showEnrollmentScreen(activeEnrollName, activeEnrollRoll, stageMsg);
    xSemaphoreGive(displayMutex);
  } else {
    ui.showEnrollmentScreen(activeEnrollName, activeEnrollRoll, stageMsg);
  }
  ui.playTone(1900, 70);
}

// ─── Remote Cloud Diagnostics & System Logging (Over the Internet) ──────────
#define MAX_REMOTE_LOG_QUEUE 12

struct RemoteLogEntry {
  String level;
  String tag;
  String msg;
};

RemoteLogEntry remoteLogQueue[MAX_REMOTE_LOG_QUEUE];
int remoteLogCount = 0;

void queueRemoteLog(const char* level, const char* tag, const String& msg) {
  Serial.printf("[%s][%s] %s\n", level, tag, msg.c_str());

  if (remoteLogCount < MAX_REMOTE_LOG_QUEUE) {
    remoteLogQueue[remoteLogCount].level = String(level);
    remoteLogQueue[remoteLogCount].tag = String(tag);
    remoteLogQueue[remoteLogCount].msg = msg;
    remoteLogCount++;
  } else {
    for (int i = 0; i < MAX_REMOTE_LOG_QUEUE - 1; i++) {
      remoteLogQueue[i] = remoteLogQueue[i + 1];
    }
    remoteLogQueue[MAX_REMOTE_LOG_QUEUE - 1].level = String(level);
    remoteLogQueue[MAX_REMOTE_LOG_QUEUE - 1].tag = String(tag);
    remoteLogQueue[MAX_REMOTE_LOG_QUEUE - 1].msg = msg;
  }
}

static bool executeSinglePost(const String& fullUrl, const String& endpointPath, const String& plainJson, String& outDecryptedJson) {
  String encryptedBody = cryptoEngine.encryptJsonEnvelope(activeDeviceUid.c_str(), plainJson);
  int httpCode = -1;
  String httpErrStr = "";
  String respStr = "";

  if (fullUrl.startsWith("https://")) {
    WiFiClientSecure* secureClient = new WiFiClientSecure();
    if (!secureClient) {
      Serial.println(F("[HTTP] Out of memory allocating WiFiClientSecure"));
      return false;
    }
    secureClient->setInsecure();
    secureClient->setHandshakeTimeout(15);
    {
      HTTPClient http;
      http.setTimeout(15000);
      http.setConnectTimeout(10000);
      if (!http.begin(*secureClient, fullUrl)) {
        Serial.println("[HTTP] http.begin() failed for: " + fullUrl);
        delete secureClient;
        return false;
      }
      http.addHeader("Content-Type", "application/json");
      http.addHeader("X-Device-UID", activeDeviceUid);
      httpCode = http.POST(encryptedBody);
      if (httpCode > 0) {
        respStr = http.getString();
      } else {
        httpErrStr = http.errorToString(httpCode);
      }
      http.end();
    } // http destroyed BEFORE secureClient is deleted!
    delete secureClient;
  } else {
    WiFiClient plainClient;
    HTTPClient http;
    http.setTimeout(3500);
    http.setConnectTimeout(3500);
    if (!http.begin(plainClient, fullUrl)) {
      Serial.println("[HTTP] http.begin() failed for: " + fullUrl);
      return false;
    }
    http.addHeader("Content-Type", "application/json");
    http.addHeader("X-Device-UID", activeDeviceUid);
    httpCode = http.POST(encryptedBody);
    if (httpCode > 0) {
      respStr = http.getString();
    } else {
      httpErrStr = http.errorToString(httpCode);
    }
    http.end();
  }

  if (httpCode < 200 || httpCode >= 300) {
    IPAddress resolvedIp;
    bool dnsOk = WiFi.hostByName("vidyaos-backend.onrender.com", resolvedIp);
    Serial.printf("[HTTP] POST %s FAILED -> code=%d (%s), ssid=%s, ip=%s, dns=%s, resolved=%s, heap=%u, body=%s\n",
                  endpointPath.c_str(),
                  httpCode,
                  httpErrStr.c_str(),
                  WiFi.SSID().c_str(),
                  WiFi.localIP().toString().c_str(),
                  WiFi.dnsIP().toString().c_str(),
                  dnsOk ? resolvedIp.toString().c_str() : "DNS_FAIL",
                  (unsigned int)ESP.getFreeHeap(),
                  respStr.c_str());
    return false;
  }

  isServerConnected = true;
  lastServerOkMs = millis();

#if defined(ARDUINOJSON_VERSION_MAJOR) && (ARDUINOJSON_VERSION_MAJOR >= 7)
  JsonDocument doc;
#else
  DynamicJsonDocument doc(32768);
#endif

  DeserializationError err = deserializeJson(doc, respStr);
  if (err) {
    Serial.printf("[JSON] Parse error on %s: %s\n", endpointPath.c_str(), err.c_str());
    return false;
  }

  JsonObject enc = doc["encrypted_response"];
  if (!enc.isNull() && enc["encrypted"] == true) {
    bool ok = cryptoEngine.decryptEnvelope(
      enc["iv"] | "",
      enc["tag"] | "",
      String((const char*)(enc["ciphertext"] | "")),
      outDecryptedJson
    );
    if (!ok) Serial.println("[CRYPTO] Response AES-256-GCM decrypt failed");
    return ok;
  }
  outDecryptedJson = respStr;
  return true;
}

/**
 * Posts an AES-256-GCM encrypted JSON payload to the VidyaOS backend with automatic cloud fallback.
 */
bool postEncryptedToServer(const String& endpointPath, const String& plainJson, String& outDecryptedJson) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[HTTP] Skipped: Wi-Fi not connected");
    return false;
  }

  // 1. Try Primary Server Base URL
  String primaryUrl = activeServerUrl + endpointPath;
  if (executeSinglePost(primaryUrl, endpointPath, plainJson, outDecryptedJson)) {
    return true;
  }

  // 2. Try Fallback Cloud Base URL (Render) if configured
#if defined(VIDYAOS_RENDER_FALLBACK_URL)
  String fallbackUrl = String(VIDYAOS_RENDER_FALLBACK_URL) + endpointPath;
  if (fallbackUrl != primaryUrl) {
    Serial.println(F("[HTTP][FAILOVER] Primary server failed. Trying Render Cloud fallback..."));
    if (executeSinglePost(fallbackUrl, endpointPath, plainJson, outDecryptedJson)) {
      return true;
    }
  }
#endif

  return false;
}

/**
 * Formats current time into standard strings:
 *   - outFull: "10:45:12 AM"
 *   - outShort: "10:45 AM"
 * If NTP is not yet synced, falls back to uptime clock so the display visibly ticks!
 */
void getFormattedTime(char* outFull, size_t fullSize, char* outShort, size_t shortSize) {
  struct tm timeinfo;
  if (getLocalTime(&timeinfo, 10)) { // 10ms non-blocking check
    if (outFull && fullSize > 0) {
      strftime(outFull, fullSize, "%I:%M:%S %p", &timeinfo);
    }
    if (outShort && shortSize > 0) {
      strftime(outShort, shortSize, "%I:%M %p", &timeinfo);
    }
  } else {
    // Uptime ticking fallback: ensures display visibly changes every second!
    unsigned long sec = millis() / 1000UL;
    unsigned int h = (sec / 3600UL) % 24;
    unsigned int m = (sec / 60UL) % 60;
    unsigned int s = sec % 60;
    if (outFull && fullSize > 0) {
      snprintf(outFull, fullSize, "%02u:%02u:%02u", h, m, s);
    }
    if (outShort && shortSize > 0) {
      snprintf(outShort, shortSize, "%02u:%02u", h, m);
    }
  }
}

// ─── Deep Sleep & Persistent RTC State Across Power Cycles ──────────────────
struct RecentScanRecord {
  uint32_t student_id;
  uint32_t epoch_sec;
};
#define RECENT_SCANS_CACHE_SIZE 32
RTC_DATA_ATTR RecentScanRecord recentScans[RECENT_SCANS_CACHE_SIZE];
RTC_DATA_ATTR uint8_t recentScanHead = 0;
RTC_DATA_ATTR uint32_t deepSleepCycleCount = 0;

TaskHandle_t wifiSyncTaskHandle = NULL;
SemaphoreHandle_t flashMutex = NULL;

void enterHardwareDeepSleep() {
  Serial.println(F("[SLEEP] Inactivity timeout reached (120s). Entering Hardware Deep Sleep..."));
  queueRemoteLog("INFO", "POWER", "Inactivity timeout (120s) -> Entering Hardware Deep Sleep");
  deepSleepCycleCount++;

  float battVolts = ui.readBatteryVoltage();
  int battPct = ui.readBatteryPercentage(battVolts);
  ui.showSleepBanner(battPct);
  delay(350);
  ui.powerOffDisplay();

  ui.turnOffAllLeds();
  fingerprintSensor.setBacklight(false);

  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  delay(50);

  pinMode(AS608_TOUCH_WAKE_PIN, INPUT_PULLDOWN);
  esp_sleep_enable_ext0_wakeup((gpio_num_t)AS608_TOUCH_WAKE_PIN, 1);
  esp_sleep_enable_timer_wakeup(BACKUP_TIMER_SLEEP_SEC * 1000000ULL);

  Serial.println(F("[SLEEP] Entering Deep Sleep. Touch AS608 prism glass to wake!"));
  Serial.flush();
  esp_deep_sleep_start();
}

/**
 * Downloads all portable 512-byte student fingerprint templates
 * for this department from MySQL and loads them into local AS608 slots + W25Q32 Flash.
 */
void syncDepartmentTemplatesFromServer() {
  ui.setWifiLed(true);
  String decryptedResp;
  if (!postEncryptedToServer("/templates-sync", "{\"action\":\"SYNC\"}", decryptedResp)) {
    return;
  }

  DynamicJsonDocument doc(32768);
  if (deserializeJson(doc, decryptedResp) != DeserializationError::Ok) {
    return;
  }

  JsonArray arr = doc["templates"].as<JsonArray>();
  uint8_t rawTemplate[AS608_TEMPLATE_SIZE];

  for (JsonObject t : arr) {
    uint32_t studentId = t["student_id"] | 0;
    uint16_t rollNo    = t["class_roll_no"] | 0;
    const char* name   = t["full_name"] | "Student";
    const char* enroll = t["official_enrollment_no"] | "";
    const char* sha    = t["template_sha256"] | "";
    String b64         = String((const char*)(t["template_base64"] | ""));

    if (studentId == 0 || b64.length() == 0) continue;

    // Allocate local AS608 slot
    uint16_t localSlot = flashStorage.findOrAllocateSlotForStudent(studentId);
    if (localSlot == 0) continue;

    size_t decodedLen = VidyaCryptoEngine::base64Decode(b64, rawTemplate, AS608_TEMPLATE_SIZE);
    if (decodedLen == AS608_TEMPLATE_SIZE) {
      if (fingerprintSensor.writeTemplateToSlot(localSlot, rawTemplate)) {
        flashStorage.saveStudentSlotMapping(localSlot, studentId, rollNo, enroll, name, sha);
      }
    }
  }
  ui.chimeEnrollSuccess();
}

/**
 * Remote student fingerprint enrollment handler:
 * Allocates free slot, guides 2-scan enrollment, extracts template, saves in W25Qxx/RAM,
 * and uploads { student_id, slot_id, template_base64 } to MySQL.
 */
void handleRemoteStudentEnrollment(JsonObject cmd) {
  currentUiState = UI_STATE_ENROLL;
  lastActivityMs = millis();

  // Support both top-level and nested payload
  JsonObject payload = cmd["payload"].is<JsonObject>() ? cmd["payload"].as<JsonObject>() : cmd;
  uint32_t commandId = cmd["command_id"] | payload["command_id"] | 0;
  uint32_t studentId = cmd["student_id"] | payload["student_id"] | 0;
  uint16_t rollNo    = cmd["class_roll_no"] | payload["class_roll_no"] | 0;
  const char* name   = cmd["full_name"] | payload["full_name"] | "Student";
  const char* enroll = cmd["official_enrollment_no"] | payload["official_enrollment_no"] | "";
  uint8_t fingerIdx  = cmd["finger_index"] | payload["finger_index"] | 1;

  activeEnrollName = name;
  activeEnrollRoll = rollNo;
  ui.setWifiLed(true);
  ui.playTone(1400, 90);

  // Allocate first free slot (1..300)
  uint16_t localSlot = 1;
  if (!flashStorage.getNextFreeSlot(localSlot) || localSlot < 1 || localSlot > AS608_MAX_SLOTS) {
    fingerprintSensor.findFirstAvailableSlot(localSlot);
  }
  if (localSlot < 1 || localSlot > AS608_MAX_SLOTS) {
    localSlot = 1;
  }

  Serial.printf("[ENROLL] Starting enrollment for Student %lu (%s) into Slot #%u\n", (unsigned long)studentId, name, localSlot);
  ui.showEnrollmentScreen(name, rollNo, "1. Place Finger");

  uint8_t extractedTemplate[AS608_TEMPLATE_SIZE];
  uint16_t qualityScore = 96;

  bool ok = fingerprintSensor.enrollAndExtractTemplate(localSlot, extractedTemplate, qualityScore, onEnrollStageUpdate);
  if (!ok) {
    Serial.println(F("[ENROLL][ERROR] Biometric scan timed out or failed."));
    ui.chimeError();
    ui.flashFailLed(3, 150);
    if (displayMutex != NULL && xSemaphoreTake(displayMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
      ui.showEnrollmentScreen(name, rollNo, "Enroll Failed/Retry");
      xSemaphoreGive(displayMutex);
    }
    delay(3000);
    currentUiState = UI_STATE_IDLE;
    lastDisplayMs = 0;
    return;
  }

  Serial.println(F("[ENROLL] Finger stored! Uploading template to server..."));
  if (displayMutex != NULL && xSemaphoreTake(displayMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    ui.showEnrollmentScreen(name, rollNo, "Saving Template...");
    xSemaphoreGive(displayMutex);
  }

  String tplB64 = VidyaCryptoEngine::base64Encode(extractedTemplate, AS608_TEMPLATE_SIZE);
  flashStorage.recordSlotAssignment(localSlot, studentId, enroll, name, rollNo);

  // Upload portable template with slot_id to server
  String uploadJson = "{";
  uploadJson += "\"command_id\":" + String(commandId) + ",";
  uploadJson += "\"student_id\":" + String(studentId) + ",";
  uploadJson += "\"slot_id\":" + String(localSlot) + ",";
  uploadJson += "\"finger_index\":" + String(fingerIdx) + ",";
  uploadJson += "\"quality_score\":" + String(qualityScore) + ",";
  uploadJson += "\"template_base64\":\"" + tplB64 + "\"";
  uploadJson += "}";

  String decryptedResp;
  bool uploaded = postEncryptedToServer("/template-upload", uploadJson, decryptedResp);
  Serial.printf("[ENROLL] Upload result: %s\n", uploaded ? "SUCCESS" : "OFFLINE/PENDING");

  ui.chimeEnrollSuccess();
  ui.setSuccessLed(true);
  if (displayMutex != NULL && xSemaphoreTake(displayMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    ui.showEnrollmentScreen(name, rollNo, "FINGERPRINT SAVED!");
    xSemaphoreGive(displayMutex);
  }
  delay(3000); // 3 seconds hold so user clearly sees the success screen
  ui.setSuccessLed(false);

  currentUiState = UI_STATE_IDLE;
  lastDisplayMs = 0; // Immediate redraw of idle screen
}

/**
 * Remote student fingerprint template deletion handler:
 * Removes template from physical AS608 hardware memory and local SPI/RAM cache.
 */
void handleRemoteDeleteTemplate(JsonObject cmd) {
  JsonObject payload = cmd["payload"].is<JsonObject>() ? cmd["payload"].as<JsonObject>() : cmd;
  uint16_t slot = payload["slot_id"] | 0;
  uint32_t studentId = payload["student_id"] | 0;

  if (slot == 0 && studentId > 0) {
    if (flashMutex != NULL && xSemaphoreTake(flashMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
      for (uint16_t s = 1; s <= AS608_MAX_SLOTS; s++) {
        LocalStudentSlotEntry entry;
        if (flashStorage.lookupStudentBySlot(s, entry) && entry.student_id == studentId) {
          slot = s;
          break;
        }
      }
      xSemaphoreGive(flashMutex);
    }
  }

  if (slot >= 1 && slot <= AS608_MAX_SLOTS) {
    fingerprintSensor.deleteModel(slot);
    if (flashMutex != NULL && xSemaphoreTake(flashMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
      flashStorage.clearStudentSlotMapping(slot);
      xSemaphoreGive(flashMutex);
    }
    Serial.printf("[DELETE] Cleared slot #%u from AS608 and local flash roster\n", slot);
    ui.setSuccessLed(true);
    ui.playTone(1800, 150);
    delay(200);
    ui.setSuccessLed(false);
  }
}

/**
 * Remote server ping feedback handler:
 * Plays connection chime, lights status LEDs, and displays link verification screen on OLED!
 */
void handleRemotePing(JsonObject cmd) {
  Serial.println(F("\n======================================================="));
  Serial.println(F("[PING] >>> Received Remote Ping from Web Console! <<<"));
  Serial.println(F("======================================================="));
  queueRemoteLog("INFO", "PING", "Remote ping received from Web Console - connection OK");

  // Lock UI state to BANNER so Core 1 loop() idle screen will NOT overwrite it!
  currentUiState = UI_STATE_BANNER;
  bannerExpireMs = millis() + 4000UL; // Hold for 4 full seconds
  lastDisplayMs  = bannerExpireMs;

  // Turn on status LEDs
  ui.setSuccessLed(true);
  ui.setWifiLed(true);

  // Audio confirmation chime
  ui.chimePing();

  char timeBuf[16];
  getFormattedTime(timeBuf, sizeof(timeBuf), NULL, 0);
  int rssi = WiFi.RSSI();

  JsonObject payload = cmd["payload"].is<JsonObject>() ? cmd["payload"].as<JsonObject>() : cmd;
  const char* src = payload["source"] | "Web Portal";

  // Safely update OLED with displayMutex to prevent I2C collision with Core 1
  if (displayMutex != NULL && xSemaphoreTake(displayMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
    ui.showPingFeedback(rssi, timeBuf, src);
    xSemaphoreGive(displayMutex);
  } else {
    ui.showPingFeedback(rssi, timeBuf, src);
  }

  delay(3500);
  ui.setSuccessLed(false);
  lastActivityMs = millis();
}

/**
 * Drains unsynced offline attendance scans from W25Q32 SPI Flash to the server.
 * Protected by FreeRTOS mutex to guarantee thread-safety between Core 0 and Core 1.
 */
void syncOfflineQueueToServer() {
  if (WiFi.status() != WL_CONNECTED) return;

  OfflineAttendanceRecord batch[OFFLINE_SYNC_BATCH_SIZE];
  uint32_t indices[OFFLINE_SYNC_BATCH_SIZE];
  size_t count = 0;

  if (flashMutex != NULL && xSemaphoreTake(flashMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
    if (flashStorage.getUnsyncedCount() > 0) {
      count = flashStorage.fetchUnsyncedBatch(batch, indices, OFFLINE_SYNC_BATCH_SIZE);
    }
    xSemaphoreGive(flashMutex);
  }

  if (count == 0) return;

  String json = "{\"scans\":[";
  for (size_t i = 0; i < count; i++) {
    if (i > 0) json += ",";
    json += "{";
    json += "\"event_id\":\"" + String(batch[i].event_id) + "\",";
    json += "\"student_id\":" + String(batch[i].student_id) + ",";
    json += "\"slot_id\":" + String(batch[i].as608_slot) + ",";
    json += "\"enrollment_no\":\"" + String(batch[i].enrollment_no) + "\",";
    json += "\"scanned_at\":" + String(batch[i].scanned_at_epoch) + ",";
    json += "\"confidence\":" + String(batch[i].confidence) + ",";
    json += "\"is_offline_sync\":true";
    json += "}";
  }
  json += "]}";

  String decryptedResp;
  if (postEncryptedToServer("/attendance", json, decryptedResp)) {
    Serial.printf("[Core 0][SYNC] Synchronized batch of %u offline attendance scans to server!\n", (unsigned int)count);
    if (flashMutex != NULL && xSemaphoreTake(flashMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
      for (size_t i = 0; i < count; i++) {
        flashStorage.markRecordSynced(indices[i]);
      }
      xSemaphoreGive(flashMutex);
    }
  } else {
    Serial.println(F("[Core 0][SYNC] Server upload failed. Records preserved in local flash for retry."));
  }
}

/**
 * Connects to a specific Wi-Fi SSID with timeout.
 */
bool connectToNetwork(const String& ssid, const String& pass, uint32_t timeoutMs) {
  Serial.println();
  Serial.println(F("========================================"));
  Serial.println(F("[WiFi] Starting connection attempt"));
  Serial.print(F("[WiFi] SSID: "));
  Serial.println(ssid.length() ? ssid : String(F("<empty>")));

  if (ssid.length() == 0) {
    Serial.println(F("[WiFi][ERROR] SSID is empty. Check config.h."));
    return false;
  }

  WiFi.disconnect(true, true);
  delay(300);
  WiFi.mode(WIFI_STA);
  delay(100);
  WiFi.begin(ssid.c_str(), pass.c_str());

  const uint32_t startedAt = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - startedAt < timeoutMs)) {
    ui.setWifiLed(!digitalRead(LED_WIFI_PIN));
    delay(300);
    Serial.print(F("."));
  }
  Serial.println();

  const bool connected = (WiFi.status() == WL_CONNECTED);
  ui.setWifiLed(connected);

  if (connected) {
    currentConnectedSsid = WiFi.SSID();
    Serial.println(F("[WiFi][SUCCESS] Connected to Wi-Fi!"));
    Serial.print(F("[WiFi] IP address: "));
    Serial.println(WiFi.localIP());
    Serial.print(F("[WiFi] RSSI: "));
    Serial.print(WiFi.RSSI());
    Serial.println(F(" dBm"));
  } else {
    Serial.println(F("[WiFi][FAILED] Could not connect before timeout."));
  }
  Serial.println(F("========================================"));
  return connected;
}

/**
 * Initializes persistent Wi-Fi storage (NVS) and attempts connection
 * to Main Wi-Fi (Airtel_neer_3811) with instant fallback to Fallback Wi-Fi (vivot3lite).
 */
void initWifiManager() {
  Serial.println(F("[WiFi] Initializing Wi-Fi manager..."));
  wifiPrefs.begin(NVS_WIFI_NAMESPACE, false);
  wifiPrefs.clear(); // Wipe any stale custom NVS keys so it never connects to Airtel_Ruby!
  
  // Store default credentials
  defaultWifiSsid = WIFI_SSID;
  defaultWifiPass = WIFI_PASSWORD;
  wifiPrefs.putString("def_ssid", defaultWifiSsid);
  wifiPrefs.putString("def_pass", defaultWifiPass);

  // Erase any ESP-IDF cached credentials from old networks (e.g. Airtel_Ruby)
  WiFi.persistent(false);
  WiFi.disconnect(true, true);
  delay(200);

  WiFi.mode(WIFI_STA);
  wifiMulti.addAP(WIFI_SSID, WIFI_PASSWORD);
#if defined(FALLBACK_WIFI_SSID)
  wifiMulti.addAP(FALLBACK_WIFI_SSID, FALLBACK_WIFI_PASS);
#endif

  // 1. Attempt connection to Main Wi-Fi (Airtel_neer_3811)
  Serial.printf("[WiFi] Attempting connection to Main Wi-Fi: %s...\n", WIFI_SSID);
  ui.showBootScreen("CONNECTING WIFI", WIFI_SSID);
  bool ok = connectToNetwork(WIFI_SSID, WIFI_PASSWORD, 8000);

  // 2. If Main Wi-Fi fails or not reachable, attempt Fallback Wi-Fi (vivot3lite)
#if defined(FALLBACK_WIFI_SSID)
  if (!ok) {
    Serial.printf("[WiFi][FAILOVER] Main Wi-Fi unreachable. Connecting to Fallback: %s...\n", FALLBACK_WIFI_SSID);
    ui.showBootScreen("WIFI FALLBACK", FALLBACK_WIFI_SSID);
    ok = connectToNetwork(FALLBACK_WIFI_SSID, FALLBACK_WIFI_PASS, 8000);
  }
#endif

  if (ok) {
    currentConnectedSsid = WiFi.SSID();
  }
  currentUiState = UI_STATE_IDLE;
  lastDisplayMs = 0; // Immediately draw idle clock screen
}

/**
 * Scans nearby Wi-Fi networks in real-time and transmits the report encrypted to the server.
 */
void scanNearbyWifiNetworksAndReport() {
  Serial.println(F("[WiFi] Scanning 2.4GHz Wi-Fi channels (1-13)..."));
  ui.setWifiLed(true);
  
  currentUiState = UI_STATE_BANNER;
  bannerExpireMs = millis() + 8000UL;
  lastDisplayMs  = bannerExpireMs;

  if (displayMutex != NULL && xSemaphoreTake(displayMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
    ui.showWifiScanningScreen(1);
    xSemaphoreGive(displayMutex);
  }

  int n = WiFi.scanNetworks(false, true);
  if (n < 0) n = 0;

  Serial.printf("[WiFi] Scan complete. Found %d access points.\n", n);
  if (displayMutex != NULL && xSemaphoreTake(displayMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
    ui.showWifiScanComplete(n);
    xSemaphoreGive(displayMutex);
  }

  // Wait up to 5 seconds for Wi-Fi station to re-associate to AP before sending report
  uint32_t tConn = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - tConn < 5000UL)) {
    delay(150);
  }

  String reportJson = "{\"networks\":[";
  for (int i = 0; i < n; i++) {
    if (i > 0) reportJson += ",";
    String encType = "OPEN";
    wifi_auth_mode_t auth = WiFi.encryptionType(i);
    if (auth == WIFI_AUTH_WPA_PSK) encType = "WPA_PSK";
    else if (auth == WIFI_AUTH_WPA2_PSK) encType = "WPA2_PSK";
    else if (auth == WIFI_AUTH_WPA_WPA2_PSK) encType = "WPA_WPA2_PSK";
    else if (auth == WIFI_AUTH_WPA2_ENTERPRISE) encType = "WPA2_ENTERPRISE";
    else if (auth == WIFI_AUTH_WPA3_PSK) encType = "WPA3_PSK";

    reportJson += "{";
    reportJson += "\"ssid\":\"" + WiFi.SSID(i) + "\",";
    reportJson += "\"bssid\":\"" + WiFi.BSSIDstr(i) + "\",";
    reportJson += "\"rssi\":" + String(WiFi.RSSI(i)) + ",";
    reportJson += "\"channel\":" + String(WiFi.channel(i)) + ",";
    reportJson += "\"encryption_type\":\"" + encType + "\"";
    reportJson += "}";
  }
  reportJson += "]}";

  String decryptedResp;
  bool ok = postEncryptedToServer("/wifi-scan-report", reportJson, decryptedResp);
  Serial.printf("[WiFi] Scan report sent to server: %s (%d networks)\n", ok ? "SUCCESS" : "FAILED", n);

  if (ENABLE_MQTT_TELEMETRY && mqttClient.connected()) {
    mqttClient.publish(MQTT_TOPIC_WIFI_REPORT, reportJson.c_str());
  }

  WiFi.scanDelete();

  delay(1200);
  currentUiState = UI_STATE_IDLE;
  lastDisplayMs = 0;
}

void handleScanWifiCommand(JsonObject cmd) {
  scanNearbyWifiNetworksAndReport();
}

void handleSwitchWifiCommand(JsonObject cmd) {
  JsonObject payload = cmd["payload"].is<JsonObject>() ? cmd["payload"].as<JsonObject>() : cmd;
  String cmdType = String((const char*)(cmd["command_type"] | ""));
  String ssid = payload["ssid"] | "";
  String pass = payload["password"] | "";
  bool isDef  = payload["is_default"] | false;
  bool isFb   = payload["is_fallback"] | false;
  bool switchNow = payload["switch_now"] | (cmdType != "ADD_WIFI");

  if (ssid.length() == 0) return;

  if (isFb) {
    uint32_t fbSec = payload["fallback_timeout_sec"] | 10;
    if (fbSec < 5) fbSec = 5;
    if (fbSec > 120) fbSec = 120;
    wifiPrefs.putString("fb_ssid", ssid);
    if (pass.length() > 0) wifiPrefs.putString("fb_pass", pass);
    wifiPrefs.putUInt("fb_timeout_sec", fbSec);
    fallbackWifiSsid = ssid;
    if (pass.length() > 0) fallbackWifiPass = pass;
    fallbackTimeoutMs = fbSec * 1000UL;
  } else if (isDef) {
    wifiPrefs.putString("def_ssid", ssid);
    if (pass.length() > 0) wifiPrefs.putString("def_pass", pass);
    defaultWifiSsid = ssid;
    if (pass.length() > 0) defaultWifiPass = pass;
  }

  if (!switchNow) {
    Serial.printf("[WiFi] Saved %s Wi-Fi credentials in NVS: %s\n", isFb ? "fallback" : "primary", ssid.c_str());
    return;
  }

  bool ok = connectToNetwork(ssid, pass, WIFI_CONNECT_TIMEOUT_MS);
  if (ok) {
    currentConnectedSsid = ssid;
    wifiMulti.addAP(ssid.c_str(), pass.c_str());
    ui.setSuccessLed(true);
    ui.playTone(2000, 300);
    delay(500);
    ui.setSuccessLed(false);
  } else {
    ui.beepAttendanceFailed();
    Serial.printf("[WiFi] Switch to %s failed. Restoring main Wi-Fi: %s\n", ssid.c_str(), WIFI_SSID);
    connectToNetwork(WIFI_SSID, WIFI_PASSWORD, WIFI_FALLBACK_TIMEOUT_MS);
    currentConnectedSsid = WIFI_SSID;
  }
}

void handleFallbackWifiCommand(JsonObject cmd) {
  JsonObject payload = cmd["payload"].is<JsonObject>() ? cmd["payload"].as<JsonObject>() : cmd;
  String fbSsid = payload["ssid"] | "";
  String fbPass = payload["password"] | "";
  uint32_t fbSec = payload["fallback_timeout_sec"] | 0;

  if (fbSsid.length() > 0) {
    if (fbSec < 5) fbSec = 10;
    if (fbSec > 120) fbSec = 120;
    wifiPrefs.putString("fb_ssid", fbSsid);
    wifiPrefs.putString("fb_pass", fbPass);
    wifiPrefs.putUInt("fb_timeout_sec", fbSec);
    fallbackWifiSsid = fbSsid;
    fallbackWifiPass = fbPass;
    fallbackTimeoutMs = fbSec * 1000UL;
    Serial.printf("[WiFi] Fallback Wi-Fi updated: %s (timeout: %lu ms)\n", fbSsid.c_str(), (unsigned long)fallbackTimeoutMs);
    ui.setSuccessLed(true);
    ui.playTone(1800, 180);
    delay(250);
    ui.setSuccessLed(false);
    return;
  }

  bool ok = connectToNetwork(defaultWifiSsid, defaultWifiPass, WIFI_FALLBACK_TIMEOUT_MS);
  if (ok) {
    currentConnectedSsid = defaultWifiSsid;
    ui.setSuccessLed(true);
    ui.playTone(1800, 200);
    delay(300);
    ui.setSuccessLed(false);
  } else {
    connectToNetwork(DEFAULT_FACTORY_WIFI_SSID, DEFAULT_FACTORY_WIFI_PASS, WIFI_FALLBACK_TIMEOUT_MS);
    currentConnectedSsid = DEFAULT_FACTORY_WIFI_SSID;
  }
}

void handleResetWifiCommand(JsonObject cmd) {
  wifiPrefs.clear();
  defaultWifiSsid = DEFAULT_FACTORY_WIFI_SSID;
  defaultWifiPass = DEFAULT_FACTORY_WIFI_PASS;
  connectToNetwork(DEFAULT_FACTORY_WIFI_SSID, DEFAULT_FACTORY_WIFI_PASS, WIFI_FALLBACK_TIMEOUT_MS);
  currentConnectedSsid = DEFAULT_FACTORY_WIFI_SSID;
  ui.setFailLed(true);
  ui.playTone(1000, 500);
  delay(500);
  ui.setFailLed(false);
}

/**
 * Wireless Over-The-Air (OTA) Firmware Flasher
 * Downloads compiled binary from server, flashes standby partition, and restarts.
 */
bool performOtaUpdate(const String& binUrl) {
  if (WiFi.status() != WL_CONNECTED) {
    queueRemoteLog("ERROR", "OTA", "Cannot perform OTA update: Wi-Fi offline");
    return false;
  }
  queueRemoteLog("INFO", "OTA", "Starting wireless OTA download from: " + binUrl);

  ui.showBootScreen("OTA FIRMWARE UPDATE", "Connecting to server...");
  ui.setWifiLed(true);

  HTTPClient http;
  WiFiClientSecure secureClient;
  WiFiClient plainClient;
  bool began = false;
  http.setTimeout(35000);
  if (binUrl.startsWith("https://")) {
    secureClient.setInsecure();
    began = http.begin(secureClient, binUrl);
  } else {
    began = http.begin(plainClient, binUrl);
  }

  auto resetOtaFailure = [&](const char* errTitle, const char* errMsg) {
    queueRemoteLog("ERROR", "OTA", String(errTitle) + ": " + String(errMsg));
    ui.showAttendanceFailed(errTitle, errMsg);
    ui.setWifiLed(false);
    http.end();
    delay(2000);
    currentUiState = UI_STATE_IDLE;
    lastDisplayMs = 0;
  };

  if (!began) {
    resetOtaFailure("OTA Connect Failed", "Check server URL");
    return false;
  }

  int httpCode = http.GET();
  if (httpCode != 200) {
    resetOtaFailure("OTA HTTP Error", String(httpCode).c_str());
    return false;
  }

  int contentLength = http.getSize();
  queueRemoteLog("INFO", "OTA", "Firmware binary located: " + String(contentLength) + " bytes. Flashing partition...");
  if (contentLength <= 0) {
    resetOtaFailure("OTA Size Error", "Invalid firmware size (0 bytes)");
    return false;
  }

  bool canBegin = Update.begin(contentLength);
  if (!canBegin) {
    resetOtaFailure("OTA Space Error", "Flash partition full");
    return false;
  }

  ui.showBootScreen("OTA FLASHING", "Writing flash partition...");
  WiFiClient* stream = http.getStreamPtr();
  size_t written = Update.writeStream(*stream);

  if (Update.end()) {
    if (Update.isFinished()) {
      queueRemoteLog("INFO", "OTA", "OTA flashing 100% complete (" + String((unsigned int)written) + " bytes)! Restarting ESP32...");
      ui.setSuccessLed(true);
      ui.showBootScreen("OTA UPDATE COMPLETE", "Restarting Node...");
      delay(1500);
      ESP.restart();
      return true;
    } else {
      resetOtaFailure("OTA Write Error", "Flash incomplete");
      return false;
    }
  } else {
    resetOtaFailure("OTA Write Error", "Checksum mismatch");
    return false;
  }
}

void onMqttMessage(char* topic, byte* payload, unsigned int length) {
  DynamicJsonDocument doc(2048);
  if (deserializeJson(doc, payload, length) == DeserializationError::Ok) {
    JsonObject cmd = doc.as<JsonObject>();
    String cmdType = cmd["command_type"] | "";
    if (cmdType == "SCAN_WIFI") handleScanWifiCommand(cmd);
    else if (cmdType == "PING" || cmdType == "PING_ALERT") handleRemotePing(cmd);
    else if (cmdType == "SWITCH_WIFI") handleSwitchWifiCommand(cmd);
    else if (cmdType == "FALLBACK_WIFI") handleFallbackWifiCommand(cmd);
    else if (cmdType == "RESET_WIFI") handleResetWifiCommand(cmd);
    else if (cmdType == "CMD_OTA_UPDATE" || cmdType == "OTA_UPDATE") {
      String otaUrl = cmd["url"] | cmd["payload"]["url"] | "";
      if (otaUrl.length() > 0) performOtaUpdate(otaUrl);
    }
  }
}

void initMqtt() {
  if (!ENABLE_MQTT_TELEMETRY) return;
  mqttClient.setServer(MQTT_BROKER_HOST, MQTT_BROKER_PORT);
  mqttClient.setCallback(onMqttMessage);
}

void maintainMqtt() {
  if (!ENABLE_MQTT_TELEMETRY || WiFi.status() != WL_CONNECTED) return;
  if (!mqttClient.connected()) {
    if (millis() - lastMqttRetryMs >= 10000UL) {
      lastMqttRetryMs = millis();
      if (mqttClient.connect(MQTT_CLIENT_ID)) {
        mqttClient.subscribe(MQTT_TOPIC_COMMANDS);
      }
    }
  } else {
    mqttClient.loop();
  }
}

void publishMqttTelemetry(float battVolts, int battPct) {
  if (!ENABLE_MQTT_TELEMETRY || !mqttClient.connected()) return;
  String p = "{";
  p += "\"device_uid\":\"" + activeDeviceUid + "\",";
  p += "\"battery_voltage\":" + String(battVolts, 2) + ",";
  p += "\"battery_pct\":" + String(battPct) + ",";
  p += "\"wifi_rssi\":" + String(WiFi.RSSI()) + ",";
  p += "\"connected_ssid\":\"" + currentConnectedSsid + "\"";
  p += "}";
  mqttClient.publish(MQTT_TOPIC_TELEMETRY, p.c_str());
}

void sendHeartbeatAndProcessCommands() {
  if (WiFi.status() != WL_CONNECTED) return;

  float battVolts = ui.readBatteryVoltage();
  int   battPct   = ui.readBatteryPercentage(battVolts);

  uint32_t unsyncedCount = 0;
  uint32_t usedFlashKb   = 0;
  uint16_t enrolledCount = 0;
  if (flashMutex != NULL && xSemaphoreTake(flashMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
    unsyncedCount = flashStorage.getUnsyncedCount();
    usedFlashKb   = flashStorage.getUsedFlashKb();
    enrolledCount = flashStorage.getEnrolledStudentCount();
    xSemaphoreGive(flashMutex);
  }

  String hbJson = "{";
  hbJson += "\"battery_voltage\":" + String(battVolts, 2) + ",";
  hbJson += "\"battery_pct\":" + String(battPct) + ",";
  hbJson += "\"offline_queue_count\":" + String(unsyncedCount) + ",";
  hbJson += "\"w25q32_used_kb\":" + String(usedFlashKb) + ",";
  hbJson += "\"as608_enrolled_count\":" + String(enrolledCount) + ",";
  hbJson += "\"wifi_rssi\":" + String(WiFi.RSSI()) + ",";
  hbJson += "\"connected_ssid\":\"" + currentConnectedSsid + "\",";
  hbJson += "\"primary_wifi_ssid\":\"" + defaultWifiSsid + "\",";
  hbJson += "\"fallback_wifi_ssid\":\"" + fallbackWifiSsid + "\",";
  hbJson += "\"fallback_timeout_sec\":" + String(fallbackTimeoutMs / 1000UL) + ",";
  hbJson += "\"firmware_version\":\"" + String(FIRMWARE_VERSION) + "\"";

  if (remoteLogCount > 0) {
    hbJson += ",\"logs\":[";
    for (int i = 0; i < remoteLogCount; i++) {
      if (i > 0) hbJson += ",";
      hbJson += "{\"level\":\"" + remoteLogQueue[i].level + "\",";
      hbJson += "\"tag\":\"" + remoteLogQueue[i].tag + "\",";
      String cleanMsg = remoteLogQueue[i].msg;
      cleanMsg.replace("\"", "\\\"");
      cleanMsg.replace("\n", " ");
      cleanMsg.replace("\r", "");
      hbJson += "\"message\":\"" + cleanMsg + "\"}";
    }
    hbJson += "]";
  }
  hbJson += "}";

  publishMqttTelemetry(battVolts, battPct);

  String hbResp;
  if (postEncryptedToServer("/heartbeat", hbJson, hbResp)) {
    remoteLogCount = 0; // Cleared successfully upon delivery
  isServerConnected = true;
  lastServerOkMs = millis();

#if defined(ARDUINOJSON_VERSION_MAJOR) && (ARDUINOJSON_VERSION_MAJOR >= 7)
    JsonDocument doc;
#else
    DynamicJsonDocument doc(2048);
#endif
    if (deserializeJson(doc, hbResp) == DeserializationError::Ok) {
      if (doc["server_time"].is<const char*>()) {
        const char* srvIso = doc["server_time"];
        int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0;
        if (sscanf(srvIso, "%d-%d-%dT%d:%d:%d", &yr, &mo, &dy, &hr, &mn, &sc) == 6 && yr >= 2024) {
          struct tm tmUtc = {};
          tmUtc.tm_year = yr - 1900;
          tmUtc.tm_mon  = mo - 1;
          tmUtc.tm_mday = dy;
          tmUtc.tm_hour = hr;
          tmUtc.tm_min  = mn;
          tmUtc.tm_sec  = sc;
          // Convert UTC struct tm to epoch without TZ offset, then apply IST (+05:30)
          setenv("TZ", "UTC0", 1);
          tzset();
          time_t epochUtc = mktime(&tmUtc);
          setenv("TZ", "IST-5:30", 1);
          tzset();
          time_t nowSec = time(nullptr);
          if (nowSec < 1700000000L || labs((long)(nowSec - epochUtc)) > 10) {
            struct timeval tv = { .tv_sec = epochUtc, .tv_usec = 0 };
            settimeofday(&tv, nullptr);
            Serial.printf("[TIME] Synced RTC from server_time (%s)\n", srvIso);
          }
        }
      }

      uint16_t cloudCount = doc["cloud_template_count"] | 0;
      static bool initialSyncDone = false;
      if (cloudCount > 0 && enrolledCount == 0 && !initialSyncDone) {
        initialSyncDone = true;
        syncDepartmentTemplatesFromServer();
      }

      JsonObject cmd = doc["command"];
      if (!cmd.isNull()) {
        lastActivityMs = millis();
        String cmdType = String((const char*)(cmd["command_type"] | ""));
        if (cmdType == "ENROLL_STUDENT") {
          handleRemoteStudentEnrollment(cmd);
        } else if (cmdType == "DELETE_TEMPLATE" || cmdType == "REMOVE_TEMPLATE") {
          handleRemoteDeleteTemplate(cmd);
        } else if (cmdType == "SYNC_TEMPLATES") {
          syncDepartmentTemplatesFromServer();
        } else if (cmdType == "BUZZER_CHIME") {
          ui.beepAttendanceSuccess();
        } else if (cmdType == "PING" || cmdType == "PING_ALERT" || cmdType == "CHECK_CONNECTION") {
          handleRemotePing(cmd);
        } else if (cmdType == "SCAN_WIFI") {
          handleScanWifiCommand(cmd);
        } else if (cmdType == "SWITCH_WIFI" || cmdType == "ADD_WIFI") {
          handleSwitchWifiCommand(cmd);
        } else if (cmdType == "FALLBACK_WIFI") {
          handleFallbackWifiCommand(cmd);
        } else if (cmdType == "RESET_WIFI") {
          handleResetWifiCommand(cmd);
        } else if (cmdType == "CMD_OTA_UPDATE" || cmdType == "OTA_UPDATE") {
          String otaUrl = String((const char*)(cmd["url"] | cmd["payload"]["url"] | ""));
          if (otaUrl.length() > 0) {
            performOtaUpdate(otaUrl);
          }
        }
      }
    }
  }
}

/**
 * FreeRTOS Background Wi-Fi & Cloud Synchronization Engine (Pinned to Core 0)
 * Completely decouples all networking from the local attendance marking engine on Core 1!
 */
void backgroundWifiSyncTask(void* pvParameters) {
  Serial.println(F("[Core 0] Background Wi-Fi & Cloud Sync Engine initialized."));
  
  wifiPrefs.begin(NVS_WIFI_NAMESPACE, false);
  String savedDefSsid = wifiPrefs.getString("def_ssid", "");
  String savedDefPass = wifiPrefs.getString("def_pass", "");
  String savedFbSsid  = wifiPrefs.getString("fb_ssid", "");
  String savedFbPass  = wifiPrefs.getString("fb_pass", "");
  if (savedDefSsid == "Airtel_Ruby") {
    savedDefSsid = WIFI_SSID;
    savedDefPass = WIFI_PASSWORD;
    wifiPrefs.putString("def_ssid", savedDefSsid);
    wifiPrefs.putString("def_pass", savedDefPass);
  }
  if (savedDefSsid.length() > 0) {
    defaultWifiSsid = savedDefSsid;
    defaultWifiPass = savedDefPass;
  } else {
    defaultWifiSsid = WIFI_SSID;
    defaultWifiPass = WIFI_PASSWORD;
  }
  if (savedFbSsid.length() > 0) {
    fallbackWifiSsid = savedFbSsid;
    fallbackWifiPass = savedFbPass;
  }
  uint32_t savedFbSec = wifiPrefs.getUInt("fb_timeout_sec", 10);
  if (savedFbSec < 5) savedFbSec = 5;
  if (savedFbSec > 120) savedFbSec = 120;
  fallbackTimeoutMs = savedFbSec * 1000UL;

  WiFi.persistent(false);
  WiFi.disconnect(true, true);
  delay(200);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false); // Max RF power, disable modem sleep
  delay(100);

  initMqtt();

  // Asynchronous non-blocking Wi-Fi connect with automatic primary/fallback rotation
  bool tryFallback = false;
  bool wifiBlinkState = false;
  Serial.printf("[Core 0][WiFi] Initiating Wi-Fi connection to: %s\n", defaultWifiSsid.c_str());
  WiFi.setDNS(IPAddress(8, 8, 8, 8), IPAddress(1, 1, 1, 1));
  WiFi.begin(defaultWifiSsid.c_str(), defaultWifiPass.c_str());
  unsigned long wifiAttemptStartMs = millis();
  bool printedConnected = false;

  while (true) {
    bool isConnected = (WiFi.status() == WL_CONNECTED);

    if (!isConnected) {
      printedConnected = false;
      // Blink Wi-Fi LED while connecting/reconnecting & light up Low Battery/Amber LED
      wifiBlinkState = !wifiBlinkState;
      ui.setWifiLed(wifiBlinkState);
      ui.setLowBattLed(true);

      uint32_t waitMs = tryFallback ? 15000UL : fallbackTimeoutMs;
      if (millis() - wifiAttemptStartMs >= waitMs) {
        wifiAttemptStartMs = millis();
        WiFi.disconnect(false, false);
        delay(200);
        if (fallbackWifiSsid.length() > 0) {
          tryFallback = !tryFallback;
        } else {
          tryFallback = false;
        }
        const char* targetSsid = tryFallback ? fallbackWifiSsid.c_str() : defaultWifiSsid.c_str();
        const char* targetPass = tryFallback ? fallbackWifiPass.c_str() : defaultWifiPass.c_str();
        Serial.printf("[Core 0][WiFi] Attempting Wi-Fi connection to: %s (status: %d)\n", targetSsid, WiFi.status());
        WiFi.begin(targetSsid, targetPass);
      }

      vTaskDelay(pdMS_TO_TICKS(400));
      continue;
    }

    if (!printedConnected) {
      printedConnected = true;
      WiFi.setDNS(IPAddress(8, 8, 8, 8), IPAddress(1, 1, 1, 1));
      Serial.printf("[Core 0][WiFi] CONNECTED! IP: %s, RSSI: %d dBm, DNS: %s\n",
                    WiFi.localIP().toString().c_str(), WiFi.RSSI(), WiFi.dnsIP().toString().c_str());
    }

    // ─── Wi-Fi Connected in Background ───
    ui.setWifiLed(true);
    if (!isBatteryLowFlag) {
      ui.setLowBattLed(false);
    }
    currentConnectedSsid = WiFi.SSID();

    // 1. Maintain NTP time in background (retry every 15s until synced, then every 30m)
    static unsigned long lastNtpSyncMs = 0;
    bool timeSynced = (time(nullptr) > 1700000000L);
    unsigned long ntpInterval = timeSynced ? 1800000UL : 15000UL;
    if (millis() - lastNtpSyncMs >= ntpInterval || lastNtpSyncMs == 0) {
      lastNtpSyncMs = millis();
      configTime(19800, 0, "pool.ntp.org", "time.google.com", "time.cloudflare.com");
    }

    // 2. Synchronize Unsynced Offline Attendance Records to Server (with 10s backoff on failure)
    static unsigned long lastOfflineSyncMs = 0;
    if (millis() - lastOfflineSyncMs >= 10000UL) {
      if (flashMutex != NULL && xSemaphoreTake(flashMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
        uint32_t unsynced = flashStorage.getUnsyncedCount();
        xSemaphoreGive(flashMutex);

        if (unsynced > 0) {
          lastOfflineSyncMs = millis();
          syncOfflineQueueToServer();
        }
      }
    }

    // 3. Periodic Heartbeat & Remote Command Polling
    if (millis() - lastHeartbeatMs >= HEARTBEAT_INTERVAL_MS) {
      lastHeartbeatMs = millis();
      sendHeartbeatAndProcessCommands();
    }

    // 4. Maintain MQTT if enabled
    maintainMqtt();

    vTaskDelay(pdMS_TO_TICKS(150));
  }
}

void setup() {
  Serial.begin(115200);
  delay(100);

  esp_sleep_wakeup_cause_t wakeupReason = esp_sleep_get_wakeup_cause();
  Serial.println();
  Serial.println(F("=============================================="));
  Serial.println(F(" VIDYAOS ESP32 BIOMETRIC ATTENDANCE TERMINAL"));
  Serial.println(F(" Firmware: " FIRMWARE_VERSION));
  Serial.printf("[BOOT] Wakeup Cause: %d (%s) | Deep Sleep Cycles: %lu\n",
                wakeupReason,
                (wakeupReason == ESP_SLEEP_WAKEUP_EXT0) ? "TOUCH WAKEUP (GPIO 33)" :
                (wakeupReason == ESP_SLEEP_WAKEUP_TIMER) ? "TIMER WAKEUP" : "POWER-ON / USB RESET",
                (unsigned long)deepSleepCycleCount);
  Serial.println(F("=============================================="));

  // 1. Initialize Display & Peripherals
  ui.begin();
  // Startup 4-LED All-Blink Test (3x): verifies Blue(27), Green(25), Red(4), Amber(26)
  Serial.println(F("[BOOT][LED] Testing all 4 LEDs (Blue=27, Green=25, Red=4, Amber=26)..."));
  for (int i = 0; i < 3; i++) {
    ui.setAllLeds(true, true, true, true);
    delay(350);
    ui.turnOffAllLeds();
    delay(250);
  }
  if (wakeupReason == ESP_SLEEP_WAKEUP_EXT0) {
    ui.showWakingScreen(); // Prominently displays: "Ready / Scan Finger"
  } else {
    ui.showBootScreen("VIDYAOS TERMINAL", "Ready / Scan Finger");
  }

  // 2. Load NVS Provisioned Cloud Credentials & Initialize Crypto Engine
  cfgPrefs.begin("vidya_cfg", false);
  String savedUid    = cfgPrefs.getString("uid", "");
  String savedSecret = cfgPrefs.getString("secret", "");
  String savedServer = cfgPrefs.getString("server", "");
  if (savedUid.equalsIgnoreCase("undefined") || savedUid.equalsIgnoreCase("null")) {
    cfgPrefs.remove("uid");
    savedUid = "";
  }
  if (savedUid.length() > 0)     activeDeviceUid = savedUid;
  if (savedSecret.length() == 64) activeAesSecret = savedSecret;
  if (savedServer.length() > 8)  activeServerUrl = savedServer;
  cryptoEngine.begin(activeAesSecret.c_str());
  Serial.printf("[CFG] Active UID: %s | Server: %s\n", activeDeviceUid.c_str(), activeServerUrl.c_str());

  // 3. Initialize Flash Storage (Ultra-resilient: runs RAM cache if flash not wired)
  flashStorage.begin();

  // 4. Initialize AS608 Fingerprint Sensor & Hardware Touch Sense (touch calibrated after 300ms rail stabilization)
  fingerprintSensor.begin();
  fingerprintSensor.initTouchPin(AS608_TOUCH_WAKE_PIN);

  // 5. Create FreeRTOS Mutexes for thread-safe access across CPU cores
  if (flashMutex == NULL) {
    flashMutex = xSemaphoreCreateMutex();
  }
  if (displayMutex == NULL) {
    displayMutex = xSemaphoreCreateMutex();
  }

  // 6. Launch Non-Blocking Background Wi-Fi & Server Sync Task on Core 0
  // Core 1 remains 100% dedicated to instant fingerprint scanning with zero network stutter!
  xTaskCreatePinnedToCore(
    backgroundWifiSyncTask,
    "WifiSyncTask",
    16384,
    NULL,
    1,
    &wifiSyncTaskHandle,
    0
  );

  lastActivityMs = millis();
  currentUiState = UI_STATE_IDLE;
  lastDisplayMs = 0; // Trigger immediate idle screen render
  ui.chimeBoot();
}

void loop() {
  float battVolts = ui.readBatteryVoltage();
  int   battPct   = ui.readBatteryPercentage(battVolts);
  bool  isOnline  = (WiFi.status() == WL_CONNECTED);

  // Interactive USB Serial Commands + Web Serial Zero-Touch Provisioning
  while (Serial.available()) {
    char ch = (char)Serial.read();
    if (serialCmdBuffer.length() == 0 && (ch == 'e' || ch == 'E')) {
      Serial.println(F("\n[SERIAL] >>> Manual Enrollment Triggered via USB Serial! <<<"));
  isServerConnected = true;
  lastServerOkMs = millis();

#if defined(ARDUINOJSON_VERSION_MAJOR) && (ARDUINOJSON_VERSION_MAJOR >= 7)
      JsonDocument testDoc;
#else
      DynamicJsonDocument testDoc(512);
#endif
      testDoc["student_id"] = 1;
      testDoc["full_name"] = "Student Enroll Test";
      testDoc["class_roll_no"] = 1;
      testDoc["official_enrollment_no"] = "2024IT001";
      handleRemoteStudentEnrollment(testDoc.as<JsonObject>());
    } else if (serialCmdBuffer.length() == 0 && (ch == 'p' || ch == 'P')) {
      Serial.println(F("\n[SERIAL] >>> Manual Heartbeat Ping Triggered! <<<"));
      lastHeartbeatMs = 0;
  isServerConnected = true;
  lastServerOkMs = millis();

#if defined(ARDUINOJSON_VERSION_MAJOR) && (ARDUINOJSON_VERSION_MAJOR >= 7)
      JsonDocument pDoc;
#else
      DynamicJsonDocument pDoc(128);
#endif
      pDoc["source"] = "USB Serial";
      handleRemotePing(pDoc.as<JsonObject>());
    } else if (serialCmdBuffer.length() == 0 && (ch == 't' || ch == 'T')) {
      int raw = digitalRead(AS608_TOUCH_WAKE_PIN);
      bool active = fingerprintSensor.isTouchActive();
      Serial.println(F("\n[SERIAL] >>> AS608 Hardware Touch Pin Diagnostic <<<"));
      Serial.printf("[TOUCH] GPIO %d Raw Value: %d | Status: %s\n",
        AS608_TOUCH_WAKE_PIN, raw, active ? "FINGER DETECTED (TOUCH ACTIVE!)" : "Idle (No finger on sensor)");
    } else if (ch == '\n' || ch == '\r') {
      serialCmdBuffer.trim();
      if (serialCmdBuffer == "VIDYAOS_IDENTIFY") {
        String mac = WiFi.macAddress();
        String ssid = isOnline ? WiFi.SSID() : "";
        currentUiState = UI_STATE_USB_CONFIG;
        if (displayMutex != NULL && xSemaphoreTake(displayMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
          ui.showBootScreen("USB CONFIG MODE", ("UID: " + activeDeviceUid).c_str());
          xSemaphoreGive(displayMutex);
        } else {
          ui.showBootScreen("USB CONFIG MODE", ("UID: " + activeDeviceUid).c_str());
        }
        ui.playTone(1600, 80);
        Serial.printf("VIDYAOS_INFO:{\"uid\":\"%s\",\"mac\":\"%s\",\"fw\":\"%s\",\"wifi\":\"%s\",\"online\":%s,\"server\":\"%s\"}\n",
          activeDeviceUid.c_str(), mac.c_str(), FIRMWARE_VERSION, ssid.c_str(), isOnline ? "true" : "false", activeServerUrl.c_str());
      } else if (serialCmdBuffer == "VIDYAOS_USB_EXIT") {
        currentUiState = UI_STATE_IDLE;
        lastDisplayMs = 0;
      } else if (serialCmdBuffer.startsWith("VIDYAOS_PROVISION:")) {
        String jsonPart = serialCmdBuffer.substring(18);
  isServerConnected = true;
  lastServerOkMs = millis();

#if defined(ARDUINOJSON_VERSION_MAJOR) && (ARDUINOJSON_VERSION_MAJOR >= 7)
        JsonDocument pDoc;
#else
        DynamicJsonDocument pDoc(1024);
#endif
        if (deserializeJson(pDoc, jsonPart) == DeserializationError::Ok) {
          String newUid    = pDoc["uid"]     | "";
          String newSecret = pDoc["secret"]  | "";
          String newServer = pDoc["server"]  | "";
          String newSsid   = pDoc["ssid"]    | "";
          String newPass   = pDoc["pass"]    | "";
          String newFbSsid = pDoc["fb_ssid"] | "";
          String newFbPass = pDoc["fb_pass"] | "";

          if (newUid.length() > 0 && !newUid.equalsIgnoreCase("undefined") && !newUid.equalsIgnoreCase("null")) {
            activeDeviceUid = newUid;
            cfgPrefs.putString("uid", activeDeviceUid);
          }
          if (newSecret.length() == 64) {
            activeAesSecret = newSecret;
            cfgPrefs.putString("secret", activeAesSecret);
            cryptoEngine.begin(activeAesSecret.c_str());
          }
          if (newServer.length() > 8) {
            activeServerUrl = newServer;
            cfgPrefs.putString("server", activeServerUrl);
          }
          if (newFbSsid.length() > 0) {
            fallbackWifiSsid = newFbSsid;
            fallbackWifiPass = newFbPass;
            wifiPrefs.putString("fb_ssid", newFbSsid);
            wifiPrefs.putString("fb_pass", newFbPass);
          }
          if (newSsid.length() > 0) {
            defaultWifiSsid = newSsid;
            defaultWifiPass = newPass;
            wifiPrefs.putString("def_ssid", newSsid);
            wifiPrefs.putString("def_pass", newPass);
            WiFi.disconnect(false, false);
            delay(100);
            WiFi.begin(newSsid.c_str(), newPass.c_str());
          }
          lastHeartbeatMs = 0;
          if (displayMutex != NULL && xSemaphoreTake(displayMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
            ui.showBootScreen("CLOUD PAIRED!", activeDeviceUid.c_str());
            xSemaphoreGive(displayMutex);
          } else {
            ui.showBootScreen("CLOUD PAIRED!", activeDeviceUid.c_str());
          }
          ui.chimeEnrollSuccess();
          currentUiState = UI_STATE_BANNER;
          bannerExpireMs = millis() + 3000UL;
          lastDisplayMs  = bannerExpireMs;
          Serial.printf("VIDYAOS_PROVISION_OK:{\"uid\":\"%s\",\"mac\":\"%s\",\"server\":\"%s\"}\n",
            activeDeviceUid.c_str(), WiFi.macAddress().c_str(), activeServerUrl.c_str());
        } else {
          Serial.println(F("VIDYAOS_PROVISION_ERR:Invalid JSON"));
        }
      }
      serialCmdBuffer = "";
    } else if (serialCmdBuffer.length() < 512) {
      serialCmdBuffer += ch;
    }
  }

  // 1. Battery Telemetry & Low Battery / Wi-Fi Offline Amber LED (Every 10 seconds)
  if (millis() - lastBatteryCheckMs >= 10000UL) {
    lastBatteryCheckMs = millis();
    isBatteryLowFlag = (battVolts < BATTERY_LOW_THRESHOLD_VOLTS);
    if (isBatteryLowFlag || !isOnline) {
      ui.setLowBattLed(true);
      if (isBatteryLowFlag && (millis() - lastLowBattAlertMs >= 60000UL)) {
        lastLowBattAlertMs = millis();
        ui.showLowBatteryScreen(battVolts, battPct);
        ui.beepLowBattery();
      }
    } else {
      ui.setLowBattLed(false);
    }
  }

  // 2. Inactivity Watchdog: Enter Hardware Deep Sleep after 120s of no activity
#if defined(ENABLE_AUTO_SLEEP) && (ENABLE_AUTO_SLEEP == true)
  if (millis() - lastActivityMs >= INACTIVITY_SLEEP_TIMEOUT_MS) {
    enterHardwareDeepSleep();
    return;
  }
#endif

  // 3. Detect Finger Touch and Poll AS608 Fingerprint Sensor
  // If remote enrollment is currently active on Core 0, do not poll sensor from Core 1
  if (currentUiState == UI_STATE_ENROLL) {
    delay(40);
    return;
  }

  bool isTouched = fingerprintSensor.isTouchActive();
  if (isTouched) {
    lastActivityMs = millis();
    if (currentUiState == UI_STATE_IDLE) {
      if (displayMutex != NULL && xSemaphoreTake(displayMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        ui.showScanningScreen();
        xSemaphoreGive(displayMutex);
      } else {
        ui.showScanningScreen();
      }
    }
  }

  uint16_t matchedSlot = 0;
  uint16_t confidence  = 0;
  int scanStatus = fingerprintSensor.pollAndSearch(matchedSlot, confidence);

  if (scanStatus != 0) {
    lastActivityMs = millis();
  }

  // ─── Attendance Scan Match Handling ───
  if (scanStatus == 1) {
    LocalStudentSlotEntry student;
    bool found = false;
    if (flashMutex != NULL && xSemaphoreTake(flashMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
      found = flashStorage.lookupStudentBySlot(matchedSlot, student);
      xSemaphoreGive(flashMutex);
    }

    char fullTime[24];
    char shortTime[16];
    getFormattedTime(fullTime, sizeof(fullTime), shortTime, sizeof(shortTime));

    if (!found) {
      // Finger is in sensor but unassigned in local roster -> "Fingerprint Not Recognized"
      currentUiState = UI_STATE_BANNER;
      bannerExpireMs = millis() + UNREGISTERED_HOLD_MS;
      lastDisplayMs  = bannerExpireMs;
      ui.setFailLed(true);
      if (displayMutex != NULL && xSemaphoreTake(displayMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        ui.showFingerNotRegistered();
        xSemaphoreGive(displayMutex);
      } else {
        ui.showFingerNotRegistered();
      }
      ui.beepFingerNotRegistered();
      ui.setFailLed(false);
      fingerprintSensor.waitForFingerRelease(2000);
      lastActivityMs = millis();
    } else {
      time_t nowEpoch;
      time(&nowEpoch);
      if (nowEpoch < 100000) {
        nowEpoch = (millis() / 1000UL) + 1732000000UL;
      }

      // Duplicate attendance prevention (same calendar day or 12-hour cooldown)
      bool isDuplicate = false;
      struct tm tmNow = {};
      bool hasRealClock = (nowEpoch > 1700000000L) && localtime_r(&nowEpoch, &tmNow);
      for (int i = 0; i < RECENT_SCANS_CACHE_SIZE; i++) {
        if (recentScans[i].student_id == student.student_id && recentScans[i].epoch_sec > 0) {
          if ((nowEpoch >= recentScans[i].epoch_sec) && ((nowEpoch - recentScans[i].epoch_sec) < DUPLICATE_COOLDOWN_SEC)) {
            isDuplicate = true;
            break;
          }
          if (hasRealClock && recentScans[i].epoch_sec > 1700000000UL) {
            time_t prevEpoch = (time_t)recentScans[i].epoch_sec;
            struct tm tmPrev = {};
            if (localtime_r(&prevEpoch, &tmPrev)) {
              if (tmNow.tm_year == tmPrev.tm_year && tmNow.tm_mon == tmPrev.tm_mon && tmNow.tm_mday == tmPrev.tm_mday) {
                isDuplicate = true;
                break;
              }
            }
          }
        }
      }

      if (isDuplicate) {
        // Situation: Duplicate Attendance -> "Attendance Already Marked"
        currentUiState = UI_STATE_BANNER;
        bannerExpireMs = millis() + 2500;
        lastDisplayMs  = bannerExpireMs;
        if (displayMutex != NULL && xSemaphoreTake(displayMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
          ui.showDuplicateAttendance(student.enrollment_no, student.full_name, fullTime);
          xSemaphoreGive(displayMutex);
        } else {
          ui.showDuplicateAttendance(student.enrollment_no, student.full_name, fullTime);
        }
        ui.chimeError();
        fingerprintSensor.waitForFingerRelease(2000);
        lastActivityMs = millis();
      } else {
        // Record into recent scans cache for duplicate suppression
        recentScans[recentScanHead].student_id = student.student_id;
        recentScans[recentScanHead].epoch_sec = (uint32_t)nowEpoch;
        recentScanHead = (recentScanHead + 1) % RECENT_SCANS_CACHE_SIZE;

        char eventId[40];
        snprintf(eventId, sizeof(eventId), "EVT_%lu_%lu", (unsigned long)nowEpoch, (unsigned long)student.student_id);

        // Save immediately to persistent local storage (W25Q32 SPI Flash / RAM cache)
        if (flashMutex != NULL && xSemaphoreTake(flashMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
          flashStorage.appendOfflineAttendance(
            student.student_id,
            matchedSlot,
            student.class_roll_no,
            student.full_name,
            student.enrollment_no,
            (uint32_t)nowEpoch,
            (uint8_t)confidence,
            eventId
          );
          xSemaphoreGive(flashMutex);
        }

        // Situation: Fingerprint Matched -> "Attendance Marked Successfully"
        currentUiState = UI_STATE_BANNER;
        bannerExpireMs = millis() + SUCCESS_LED_HOLD_MS;
        lastDisplayMs  = bannerExpireMs;
        ui.setSuccessLed(true);
        if (displayMutex != NULL && xSemaphoreTake(displayMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
          ui.showAttendanceSuccess(student.enrollment_no, student.full_name, fullTime);
          xSemaphoreGive(displayMutex);
        } else {
          ui.showAttendanceSuccess(student.enrollment_no, student.full_name, fullTime);
        }
        ui.beepAttendanceSuccess(); // 2000 ms confirmation beep
        delay(500);                 // Total 2.5s hold
        ui.setSuccessLed(false);

        // Bounded wait for student to remove finger
        fingerprintSensor.waitForFingerRelease(2000);
        lastActivityMs = millis();
      }
    }
  } else if (scanStatus == -2) {
    // Situation: Unknown Fingerprint -> "Fingerprint Not Recognized"
    currentUiState = UI_STATE_BANNER;
    bannerExpireMs = millis() + UNREGISTERED_HOLD_MS;
    lastDisplayMs  = bannerExpireMs;
    ui.setFailLed(true);
    if (displayMutex != NULL && xSemaphoreTake(displayMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
      ui.showFingerNotRegistered();
      xSemaphoreGive(displayMutex);
    } else {
      ui.showFingerNotRegistered();
    }
    ui.beepFingerNotRegistered(); // 1800 ms
    delay(200);
    ui.setFailLed(false);
    fingerprintSensor.waitForFingerRelease(2000);
    lastActivityMs = millis();
  }

  // ─── 5. Continuous OLED Display Update Engine ───
  // Automatically reverts banners back to IDLE after timeout
  if (currentUiState == UI_STATE_BANNER) {
    if (millis() >= bannerExpireMs) {
      currentUiState = UI_STATE_IDLE;
      lastDisplayMs = 0; // Trigger instant redraw of idle screen
    }
  }

  // Refreshes the idle screen every 1000ms with live ticking clock, RSSI, and battery!
  if (isOnline) {
    ui.setWifiLed(true);
  }

  if (currentUiState == UI_STATE_IDLE) {
    if (millis() - lastDisplayMs >= 1000UL) {
      lastDisplayMs = millis();
      char dummyFull[24];
      char clockStr[16];
      getFormattedTime(dummyFull, sizeof(dummyFull), clockStr, sizeof(clockStr));

      if (isOnline) {
        ui.setWifiLed(true);
      }
      if (displayMutex != NULL && xSemaphoreTake(displayMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        ui.showIdleScreen(
          battPct,
          battVolts,
          isOnline,
          clockStr,
          isOnline ? WiFi.RSSI() : -99,
          fingerprintSensor.isAvailable,
          isOnline ? WiFi.SSID().c_str() : nullptr,
          isOnline && isServerConnected && (millis() - lastServerOkMs < 20000UL)
        );
        xSemaphoreGive(displayMutex);
      }
    }
  }

  delay(30);
}
