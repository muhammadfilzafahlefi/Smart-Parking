/*
 * =================================================================================
 * SMART PARKING SYSTEM – ESP32 IOT FIRMWARE (PRODUCTION READY)
 * Executive Precision meets IoT Telemetry
 *
 * Hardware:
 * - ESP32 Development Board (NodeMCU / DevKit v1)
 * - 2x HC-SR04 slot sensors:
 *     Slot A01: TRIG 32, ECHO 34
 *     Slot A02: TRIG 33, ECHO 35
 * - 2x active-low digital proximity sensors, one per slot:
 *     Slot A01: GPIO 25; Slot A02: GPIO 26
 * - 4x4 matrix keypad: rows 13, 14, 16, 17; columns 18, 19, 21, 22
 * - Gate servo: GPIO 27; piezo buzzer: GPIO 23
 *
 * Fitur & Integrasi:
 * 1. ESP32 menyediakan REST API lokal pada port 80. Browser dashboard membaca
 *    telemetry langsung melalui Wi-Fi yang sama; backend client nonaktif.
 * 2. Dua sensor ultrasonik mendeteksi okupansi slot berdasarkan jarak dalam cm.
 * 3. Tiap slot memakai satu proximity sensor untuk membantu mengklasifikasikan
 *    objek dari sensor ultrasonik sebagai kendaraan atau manusia.
 * 4. Kode keypad enam digit hanya dapat digunakan sekali untuk membuka gerbang.
 * 5. Pola Nada Buzzer Audio Feedback (Web Audio API Matching):
 *    - Deteksi Kendaraan Masuk (Short Beep 1800 Hz)
 *    - Alarm Pelanggaran (Alert Warning 3x 2400 Hz)
 *    - Konfirmasi Validasi (Ascending Chime 1200 -> 1800 Hz)
 * =================================================================================
 */

#include <ArduinoJson.h>
#include <ESP32Servo.h>
#include <HTTPClient.h>
#include <Keypad.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include "secrets.h"

// =================================================================================
// 1. KONFIGURASI WIFI & JARINGAN
// =================================================================================
const char *WIFI_SSID = SMART_PARKING_WIFI_SSID;
const char *WIFI_PASSWORD = SMART_PARKING_WIFI_PASSWORD;

// Kode identitas perangkat (selaras dengan DATABASE_SCHEMA.md)
const char *DEVICE_CODE = "ESP32_PARKING_01";
const char *FIRMWARE_VER = "v1.4.0-PROD";

// Backend integration is disabled for same-browser / direct-ESP32 mode.
const bool ENABLE_BACKEND_CLIENT = false;
const char *SERVER_URL = SMART_PARKING_SERVER_URL;
const char *SENSOR_ENDPOINT = "/api/iot/sensor-update";
const char *HEARTBEAT_ENDPOINT = "/api/iot/device-heartbeat";
const char *API_KEY = SMART_PARKING_IOT_API_KEY;

// =================================================================================
// 3. KONFIGURASI PIN HARDWARE
// =================================================================================
const int SLOT_SENSOR_COUNT = 2;
const int triggerPins[SLOT_SENSOR_COUNT] = {32, 33};
const int echoPins[SLOT_SENSOR_COUNT] = {34, 35};
const char *slotCodes[SLOT_SENSOR_COUNT] = {"A01", "A02"};
const int proximityPins[SLOT_SENSOR_COUNT] = {25, 26};
const int proximityActiveState = LOW;
const int buzzerPin = 23;
const int servoPin = 27;
const int GATE_CLOSED_ANGLE = 0;
const int GATE_OPEN_ANGLE = 90;
const unsigned long GATE_OPEN_DURATION_MS = 5000;
const int MAX_GATE_CODES = 10;
const int MAX_DISTANCE_CM = 400;

// Slot is occupied when an overhead sensor detects a car within this distance.
int sensorThreshold = 80;

// Filter readings to prevent status changes from single-sample noise.
const int DEBOUNCE_SAMPLES = 4;
const unsigned long DEBOUNCE_INTERVAL_MS = 100;
const unsigned long ULTRASONIC_TIMEOUT_US = 25000;

// Interval waktu pengiriman berkala
const unsigned long SENSOR_REPORT_INTERVAL_MS = 3000;   // 3 detik
const unsigned long HEARTBEAT_INTERVAL_MS = 30000;      // 30 detik
const unsigned long WIFI_RECONNECT_INTERVAL_MS = 10000; // 10 detik

// =================================================================================
// 4. VARIABEL STATUS RUNTIME
// =================================================================================
int distanceCm[SLOT_SENSOR_COUNT] = {-1, -1};
bool isOccupied[SLOT_SENSOR_COUNT] = {false, false};
int sampleCount[SLOT_SENSOR_COUNT] = {0, 0};

enum SlotObjectType { OBJECT_NONE, OBJECT_PERSON, OBJECT_VEHICLE };
SlotObjectType slotObjectType[SLOT_SENSOR_COUNT] = {OBJECT_NONE, OBJECT_NONE};
SlotObjectType candidateObjectType[SLOT_SENSOR_COUNT] = {OBJECT_NONE,
                                                          OBJECT_NONE};

unsigned long lastSensorReportTime = 0;
unsigned long lastHeartbeatTime = 0;
unsigned long lastWiFiCheckTime = 0;
unsigned long lastDebounceTime = 0;

// Status non-blocking buzzer
enum BuzzerMode { BUZZER_IDLE, BUZZER_BEEP, BUZZER_ALERT, BUZZER_CHIME };
BuzzerMode currentBuzzerMode = BUZZER_IDLE;
unsigned long buzzerTimer = 0;
int buzzerStep = 0;

// Inisialisasi WebServer pada Port 80
WebServer server(80);
bool webServerStarted = false;
Preferences thresholdPreferences;
bool thresholdPreferencesReady = false;

struct GateCode {
  char value[7];
};

GateCode gateCodes[MAX_GATE_CODES] = {};
char keypadInput[7] = "";
size_t keypadInputLength = 0;
Servo gateServo;
bool gateIsOpen = false;
unsigned long gateOpenedAt = 0;

const byte KEYPAD_ROWS = 4;
const byte KEYPAD_COLS = 4;
char keypadKeys[KEYPAD_ROWS][KEYPAD_COLS] = {
    {'1', '2', '3', 'A'},
    {'4', '5', '6', 'B'},
    {'7', '8', '9', 'C'},
    {'*', '0', '#', 'D'}};
byte keypadRowPins[KEYPAD_ROWS] = {13, 14, 16, 17};
byte keypadColPins[KEYPAD_COLS] = {18, 19, 21, 22};
Keypad gateKeypad =
    Keypad(makeKeymap(keypadKeys), keypadRowPins, keypadColPins,
           KEYPAD_ROWS, KEYPAD_COLS);

// =================================================================================
// 5. HELPER KONTROL AUDIO BUZZER
// =================================================================================
void startBuzzer(BuzzerMode mode) {
  currentBuzzerMode = mode;
  buzzerTimer = millis();
  buzzerStep = 0;
}

void triggerBeep() { startBuzzer(BUZZER_BEEP); }

void triggerAlert() { startBuzzer(BUZZER_ALERT); }

void triggerSuccess() { startBuzzer(BUZZER_CHIME); }

void updateBuzzerRoutine() {
  unsigned long now = millis();

  switch (currentBuzzerMode) {
  case BUZZER_BEEP: // Short beep 1800Hz (150ms)
    if (buzzerStep == 0) {
      tone(buzzerPin, 1800);
      buzzerStep = 1;
      buzzerTimer = now;
    } else if (buzzerStep == 1 && now - buzzerTimer >= 150) {
      noTone(buzzerPin);
      digitalWrite(buzzerPin, LOW);
      currentBuzzerMode = BUZZER_IDLE;
    }
    break;

  case BUZZER_ALERT: // Warning: 3x 2400Hz pulses (80ms on, 60ms off)
    if (buzzerStep % 2 == 0) {
      tone(buzzerPin, 2400);
      buzzerTimer = now;
      buzzerStep++;
    } else {
      if (now - buzzerTimer >= 80) {
        noTone(buzzerPin);
        digitalWrite(buzzerPin, LOW);
        buzzerTimer = now;
        buzzerStep++;
        if (buzzerStep >= 6) {
          currentBuzzerMode = BUZZER_IDLE;
        }
      }
    }
    break;

  case BUZZER_CHIME: // Ascending confirmation chime (1200Hz -> 1800Hz)
    if (buzzerStep == 0) {
      tone(buzzerPin, 1200);
      buzzerTimer = now;
      buzzerStep = 1;
    } else if (buzzerStep == 1 && now - buzzerTimer >= 120) {
      tone(buzzerPin, 1800);
      buzzerTimer = now;
      buzzerStep = 2;
    } else if (buzzerStep == 2 && now - buzzerTimer >= 180) {
      noTone(buzzerPin);
      digitalWrite(buzzerPin, LOW);
      currentBuzzerMode = BUZZER_IDLE;
    }
    break;

  case BUZZER_IDLE:
  default:
    noTone(buzzerPin);
    digitalWrite(buzzerPin, LOW);
    break;
  }
}

// =================================================================================
// 6. PEMBACAAN SENSOR SLOT DAN INPUT KEYPAD
// =================================================================================
int readUltrasonicDistanceCm(int sensorIndex) {
  digitalWrite(triggerPins[sensorIndex], LOW);
  delayMicroseconds(2);
  digitalWrite(triggerPins[sensorIndex], HIGH);
  delayMicroseconds(10);
  digitalWrite(triggerPins[sensorIndex], LOW);

  const unsigned long echoDuration =
      pulseIn(echoPins[sensorIndex], HIGH, ULTRASONIC_TIMEOUT_US);
  if (echoDuration == 0) {
    return -1;
  }

  const int measuredDistance = static_cast<int>(echoDuration / 58UL);
  return measuredDistance > 0 && measuredDistance <= MAX_DISTANCE_CM
             ? measuredDistance
             : -1;
}

bool readUltrasonicSensors() {
  unsigned long now = millis();
  if (now - lastDebounceTime < DEBOUNCE_INTERVAL_MS) {
    return false;
  }
  lastDebounceTime = now;

  bool hasChanged = false;

  for (int i = 0; i < SLOT_SENSOR_COUNT; i++) {
    const int reading = readUltrasonicDistanceCm(i);
    distanceCm[i] = reading;
    if (reading < 0) {
      continue;
    }

    const bool objectDetected = reading <= sensorThreshold;
    const bool proximityTriggered =
        digitalRead(proximityPins[i]) == proximityActiveState;
    const SlotObjectType readingObjectType =
        !objectDetected
            ? OBJECT_NONE
            : proximityTriggered ? OBJECT_VEHICLE : OBJECT_PERSON;

    if (readingObjectType == candidateObjectType[i]) {
      if (sampleCount[i] < DEBOUNCE_SAMPLES) {
        sampleCount[i]++;
      }
    } else {
      candidateObjectType[i] = readingObjectType;
      sampleCount[i] = 1;
    }

    if (sampleCount[i] >= DEBOUNCE_SAMPLES) {
      if (candidateObjectType[i] != slotObjectType[i]) {
        const bool wasOccupied = isOccupied[i];
        slotObjectType[i] = candidateObjectType[i];
        if (slotObjectType[i] == OBJECT_VEHICLE) {
          isOccupied[i] = true;
        } else if (slotObjectType[i] == OBJECT_NONE) {
          isOccupied[i] = false;
        }
        hasChanged = true;

        Serial.printf(
            "[SENSOR CHANGE] Slot %s: %s, %s (Jarak: %d cm)\n",
            slotCodes[i], isOccupied[i] ? "TERISI" : "KOSONG",
            slotObjectType[i] == OBJECT_VEHICLE
                ? "MOBIL"
                : slotObjectType[i] == OBJECT_PERSON ? "MANUSIA" : "TIDAK ADA OBJEK",
            reading);

        if (!wasOccupied && isOccupied[i]) {
          triggerBeep();
        }
      }
    }
  }

  return hasChanged;
}

const char *slotObjectTypeName(SlotObjectType objectType) {
  switch (objectType) {
  case OBJECT_PERSON:
    return "person";
  case OBJECT_VEHICLE:
    return "vehicle";
  case OBJECT_NONE:
  default:
    return "none";
  }
}

int findGateCode(const char *code) {
  for (int i = 0; i < MAX_GATE_CODES; i++) {
    if (gateCodes[i].value[0] != '\0' &&
        strcmp(gateCodes[i].value, code) == 0) {
      return i;
    }
  }
  return -1;
}

void clearKeypadInput() {
  keypadInputLength = 0;
  keypadInput[0] = '\0';
}

void attemptGateCode() {
  keypadInput[keypadInputLength] = '\0';
  if (keypadInputLength != 6) {
    Serial.println("[GERBANG] Masukkan kode 6 digit lalu tekan #.");
    triggerAlert();
    clearKeypadInput();
    return;
  }

  const int codeIndex = findGateCode(keypadInput);
  if (codeIndex < 0) {
    Serial.println("[GERBANG] Kode salah atau sudah pernah digunakan.");
    triggerAlert();
    clearKeypadInput();
    return;
  }

  char preferenceKey[8];
  snprintf(preferenceKey, sizeof(preferenceKey), "gate%d", codeIndex);
  if (!thresholdPreferencesReady ||
      !thresholdPreferences.remove(preferenceKey)) {
    Serial.println("[GERBANG] Gagal menghapus kode sekali pakai; gerbang tetap tertutup.");
    triggerAlert();
    clearKeypadInput();
    return;
  }

  gateCodes[codeIndex].value[0] = '\0';
  gateServo.write(GATE_OPEN_ANGLE);
  gateIsOpen = true;
  gateOpenedAt = millis();
  Serial.println("[GERBANG] Kode valid, gerbang dibuka selama 5 detik.");
  triggerSuccess();
  clearKeypadInput();
}

void updateKeypad() {
  const char key = gateKeypad.getKey();
  if (key == NO_KEY) {
    return;
  }

  if (key == '*') {
    clearKeypadInput();
    Serial.println("[KEYPAD] Input dihapus.");
    return;
  }
  if (key == '#') {
    attemptGateCode();
    return;
  }
  if (key >= '0' && key <= '9' && keypadInputLength < 6) {
    keypadInput[keypadInputLength++] = key;
    keypadInput[keypadInputLength] = '\0';
  }
}

void updateGateServo() {
  if (gateIsOpen && millis() - gateOpenedAt >= GATE_OPEN_DURATION_MS) {
    gateServo.write(GATE_CLOSED_ANGLE);
    gateIsOpen = false;
    Serial.println("[GERBANG] Gerbang ditutup kembali.");
  }
}

// =================================================================================
// 7. WEBSERVER ENDPOINTS (CORS READY UNTUK WEBSITE FRONTEND)
// =================================================================================
bool isPrivateLanFrontendOrigin(const String &origin) {
  if (!origin.startsWith("http://")) {
    return false;
  }

  String hostPort = origin.substring(7);
  if (!hostPort.endsWith(":3000")) {
    return false;
  }
  hostPort.remove(hostPort.length() - 5);

  int octets[4] = {0, 0, 0, 0};
  int start = 0;
  for (int i = 0; i < 4; i++) {
    const int separator = hostPort.indexOf('.', start);
    const int end = (i == 3) ? hostPort.length() : separator;
    if ((i < 3 && separator < 0) || end <= start || end - start > 3) {
      return false;
    }

    String part = hostPort.substring(start, end);
    for (unsigned int j = 0; j < part.length(); j++) {
      if (part[j] < '0' || part[j] > '9') {
        return false;
      }
    }

    octets[i] = part.toInt();
    if (octets[i] > 255) {
      return false;
    }
    start = end + 1;
  }
  if (start != hostPort.length() + 1) {
    return false;
  }

  return octets[0] == 10 ||
         (octets[0] == 172 && octets[1] >= 16 && octets[1] <= 31) ||
         (octets[0] == 192 && octets[1] == 168);
}

void sendCORSHeaders() {
  const String origin = server.header("Origin");
  const bool isLocalhostOrigin =
      origin == "http://127.0.0.1:3000" || origin == "http://localhost:3000";
  if (isLocalhostOrigin || isPrivateLanFrontendOrigin(origin)) {
    server.sendHeader("Access-Control-Allow-Origin", origin);
    server.sendHeader("Access-Control-Allow-Private-Network", "true");
  }
  server.sendHeader("Vary", "Origin");
  server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
  server.sendHeader("Access-Control-Max-Age", "600");
}

void handleOptions() {
  sendCORSHeaders();
  server.send(204);
}

// GET /api/status - Mengembalikan jarak dan klasifikasi objek per slot
void handleGetStatus() {
  sendCORSHeaders();

  StaticJsonDocument<1024> doc;
  doc["device_code"] = DEVICE_CODE;
  doc["ip_address"] = WiFi.localIP().toString();
  doc["status"] = "online";
  doc["firmware_version"] = FIRMWARE_VER;
  doc["uptime_seconds"] = millis() / 1000;
  doc["threshold_cm"] = sensorThreshold;
  doc["rssi"] = WiFi.RSSI();

  JsonArray slots = doc.createNestedArray("slots");
  for (int i = 0; i < SLOT_SENSOR_COUNT; i++) {
    JsonObject slot = slots.createNestedObject();
    slot["slot_code"] = slotCodes[i];
    slot["sensor_value"] = distanceCm[i];
    slot["distance_cm"] = distanceCm[i];
    slot["is_occupied"] = isOccupied[i];
    slot["physical_status"] = isOccupied[i] ? "occupied" : "empty";
    slot["object_type"] = slotObjectTypeName(slotObjectType[i]);
  }

  String jsonResponse;
  serializeJson(doc, jsonResponse);
  server.send(200, "application/json", jsonResponse);
}

// POST /api/buzzer - Memicu suara buzzer dari Website
void handlePostBuzzer() {
  sendCORSHeaders();

  if (server.hasArg("plain")) {
    String body = server.arg("plain");
    StaticJsonDocument<256> doc;
    DeserializationError error = deserializeJson(doc, body);

    if (!error) {
      const char *toneType = doc["tone"] | "beep";
      if (strcmp(toneType, "alert") == 0) {
        triggerAlert();
      } else if (strcmp(toneType, "success") == 0) {
        triggerSuccess();
      } else {
        triggerBeep();
      }
      server.send(200, "application/json",
                  "{\"status\":\"success\",\"message\":\"Buzzer triggered\"}");
      return;
    }
  }

  triggerBeep();
  server.send(
      200, "application/json",
      "{\"status\":\"success\",\"message\":\"Default beep triggered\"}");
}

// POST /api/gate/code - Menambahkan kode keypad sekali pakai dari Website
void handlePostGateCode() {
  sendCORSHeaders();

  StaticJsonDocument<192> doc;
  const DeserializationError error =
      deserializeJson(doc, server.arg("plain"));
  JsonVariantConst codeValue = doc["code"];
  if (error || !codeValue.is<const char *>()) {
    server.send(400, "application/json",
                "{\"status\":\"error\",\"message\":\"Code must contain six digits\"}");
    return;
  }

  const char *code = codeValue.as<const char *>();
  if (strlen(code) != 6) {
    server.send(400, "application/json",
                "{\"status\":\"error\",\"message\":\"Code must contain six digits\"}");
    return;
  }
  for (int i = 0; i < 6; i++) {
    if (code[i] < '0' || code[i] > '9') {
      server.send(400, "application/json",
                  "{\"status\":\"error\",\"message\":\"Code must contain six digits\"}");
      return;
    }
  }

  if (!thresholdPreferencesReady) {
    server.send(500, "application/json",
                "{\"status\":\"error\",\"message\":\"Persistent storage is unavailable\"}");
    return;
  }
  if (findGateCode(code) >= 0) {
    server.send(409, "application/json",
                "{\"status\":\"error\",\"message\":\"Code is already registered\"}");
    return;
  }

  int freeIndex = -1;
  for (int i = 0; i < MAX_GATE_CODES; i++) {
    if (gateCodes[i].value[0] == '\0') {
      freeIndex = i;
      break;
    }
  }
  if (freeIndex < 0) {
    server.send(503, "application/json",
                "{\"status\":\"error\",\"message\":\"Gate code storage is full\"}");
    return;
  }

  char preferenceKey[8];
  snprintf(preferenceKey, sizeof(preferenceKey), "gate%d", freeIndex);
  if (thresholdPreferences.putString(preferenceKey, code) != 6) {
    server.send(500, "application/json",
                "{\"status\":\"error\",\"message\":\"Could not save gate code\"}");
    return;
  }
  strlcpy(gateCodes[freeIndex].value, code, sizeof(gateCodes[freeIndex].value));
  server.send(200, "application/json",
              "{\"status\":\"success\",\"message\":\"Gate code registered\"}");
}

// POST /api/threshold - Kalibrasi jarak deteksi slot dalam sentimeter
void handlePostThreshold() {
  sendCORSHeaders();

  StaticJsonDocument<256> doc;
  const DeserializationError error =
      deserializeJson(doc, server.arg("plain"));
  JsonVariant thresholdValue = doc["threshold"];
  if (error || !thresholdValue.is<int>()) {
    server.send(400, "application/json",
                "{\"status\":\"error\",\"message\":\"Threshold must be an integer from 5 to 400 cm\"}");
    return;
  }

  const int requestedThreshold = thresholdValue.as<int>();
  if (requestedThreshold < 5 || requestedThreshold > MAX_DISTANCE_CM) {
    server.send(400, "application/json",
                "{\"status\":\"error\",\"message\":\"Threshold must be an integer from 5 to 400 cm\"}");
    return;
  }
  if (!thresholdPreferencesReady ||
      thresholdPreferences.putInt("threshold", requestedThreshold) !=
          sizeof(requestedThreshold)) {
    server.send(500, "application/json",
                "{\"status\":\"error\",\"message\":\"Could not save threshold\"}");
    return;
  }

  sensorThreshold = requestedThreshold;
  for (int i = 0; i < SLOT_SENSOR_COUNT; i++) {
    sampleCount[i] = 0;
  }
  Serial.printf("[CONFIG] Jarak deteksi slot diubah menjadi: %d cm\n",
                sensorThreshold);
  server.send(200, "application/json",
              "{\"status\":\"success\",\"threshold\":" +
                  String(sensorThreshold) + "}");
}

// GET / - Halaman Diagnostik Web Sederhana ESP32
void handleRoot() {
  sendCORSHeaders();
  String html =
      "<!DOCTYPE html><html><head><meta charset='UTF-8'><meta name='viewport' "
      "content='width=device-width,initial-scale=1.0'>";
  html += "<title>ESP32 Smart Parking Node</title>";
  html += "<style>body{font-family:sans-serif;background:#FAF8F5;color:#192A24;"
          "padding:20px;max-width:600px;margin:auto;}";
  html += ".card{background:#fff;border:1px solid "
          "#E6E3D8;border-radius:16px;padding:20px;margin-bottom:16px;box-"
          "shadow:0 4px 12px rgba(0,0,0,0.05);}";
  html += ".grid{display:grid;grid-template-columns:1fr 1fr;gap:12px;}";
  html += ".slot{padding:12px;border-radius:12px;text-align:center;font-weight:"
          "bold;}";
  html += ".empty{background:#FEF2F2;color:#DC2626;border:1px solid #EF4444;}";
  html +=
      ".occupied{background:#F0FDF4;color:#16A34A;border:1px solid #22C55E;}";
  html += "</style></head><body>";
  html += "<h2>🚗 ESP32 Smart Parking Node</h2>";
  html += "<div class='card'><p><strong>Device:</strong> " +
          String(DEVICE_CODE) + "</p>";
  html += "<p><strong>IP:</strong> " + WiFi.localIP().toString() + "</p>";
  html += "<p><strong>Jarak deteksi:</strong> " + String(sensorThreshold) +
          " cm</p>";
  html += "</div>";
  html += "<h3>Status Slot Real-Time</h3><div class='grid'>";

  for (int i = 0; i < SLOT_SENSOR_COUNT; i++) {
    html += "<div class='slot " + String(isOccupied[i] ? "occupied" : "empty") +
            "'>";
    html += "<div>" + String(slotCodes[i]) + "</div>";
    html += "<div>" + String(isOccupied[i] ? "TERISI" : "KOSONG") + "</div>";
    html += "<small>Objek: " + String(slotObjectTypeName(slotObjectType[i])) +
            "</small>";
    const String distanceLabel = distanceCm[i] < 0
                                     ? "Tidak ada echo"
                                     : String(distanceCm[i]) + " cm";
    html += "<small>" + distanceLabel + "</small></div>";
  }
  html += "</div><p style='text-align:center;margin-top:20px;'><a "
          "href='/api/status'>Lihat JSON REST API</a></p></body></html>";
  server.send(200, "text/html", html);
}

void setupWebServer() {
  if (webServerStarted) {
    return;
  }

  const char *requestHeaders[] = {"Origin"};
  server.collectHeaders(requestHeaders, 1);
  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/status", HTTP_GET, handleGetStatus);
  server.on("/api/status", HTTP_OPTIONS, handleOptions);
  server.on("/api/buzzer", HTTP_POST, handlePostBuzzer);
  server.on("/api/buzzer", HTTP_OPTIONS, handleOptions);
  server.on("/api/gate/code", HTTP_POST, handlePostGateCode);
  server.on("/api/gate/code", HTTP_OPTIONS, handleOptions);
  server.on("/api/threshold", HTTP_POST, handlePostThreshold);
  server.on("/api/threshold", HTTP_OPTIONS, handleOptions);
  server.begin();
  webServerStarted = true;
  Serial.println("[HTTP] Local WebServer REST API aktif pada port 80!");
}

// =================================================================================
// 8. PENGIRIMAN DATA KE SERVER BACKEND (CLIENT MODE)
// =================================================================================
bool postJsonToBackend(const char *endpoint, const String &payload) {
  if (WiFi.status() != WL_CONNECTED)
    return false;

  HTTPClient http;
  String fullURL = String(SERVER_URL) + endpoint;
  http.begin(fullURL);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-API-KEY", API_KEY);
  http.setTimeout(2500); // 2.5s timeout agar tidak blocking loop

  int code = http.POST(payload);
  if (code > 0) {
    Serial.printf("[BACKEND] POST %s -> HTTP %d\n", endpoint, code);
  } else {
    Serial.printf("[BACKEND ERR] POST %s gagal (Pastikan Laravel serve aktif "
                  "di %s): %s\n",
                  endpoint, SERVER_URL, http.errorToString(code).c_str());
  }
  http.end();
  return (code >= 200 && code < 300);
}

void sendBackendSensorUpdate() {
  if (!ENABLE_BACKEND_CLIENT)
    return;

  StaticJsonDocument<768> doc;
  doc["device_id"] = DEVICE_CODE;
  doc["device_code"] = DEVICE_CODE;
  JsonArray slots = doc.createNestedArray("slots");
  for (int i = 0; i < SLOT_SENSOR_COUNT; i++) {
    JsonObject slot = slots.createNestedObject();
    slot["slot_code"] = slotCodes[i];
    slot["sensor_value"] = distanceCm[i];
    slot["is_occupied"] = isOccupied[i];
    slot["status"] = isOccupied[i] ? "occupied" : "empty";
    slot["physical_status"] = isOccupied[i] ? "occupied" : "empty";
  }

  String payload;
  serializeJson(doc, payload);
  postJsonToBackend(SENSOR_ENDPOINT, payload);
}

void sendBackendHeartbeat() {
  if (!ENABLE_BACKEND_CLIENT)
    return;

  StaticJsonDocument<256> doc;
  doc["device_id"] = DEVICE_CODE;
  doc["device_code"] = DEVICE_CODE;
  doc["status"] = "online";
  doc["ip_address"] = WiFi.localIP().toString();

  String payload;
  serializeJson(doc, payload);
  postJsonToBackend(HEARTBEAT_ENDPOINT, payload);
}

// =================================================================================
// 9. SETUP & INITIALIZATION
// =================================================================================
void setup() {
  Serial.begin(115200);
  delay(500);

  Serial.println();
  Serial.println("=================================================");
  Serial.println("   SMART PARKING SYSTEM – ESP32 IOT FIRMWARE    ");
  Serial.println("   Executive Precision meets IoT Telemetry       ");
  Serial.println("=================================================");

  thresholdPreferencesReady = thresholdPreferences.begin("smartpark", false);
  if (thresholdPreferencesReady) {
    const int savedThreshold = thresholdPreferences.getInt("threshold", sensorThreshold);
    if (savedThreshold >= 5 && savedThreshold <= MAX_DISTANCE_CM) {
      sensorThreshold = savedThreshold;
    }
    Serial.printf("[CONFIG] Jarak deteksi slot: %d cm\n", sensorThreshold);

    for (int i = 0; i < MAX_GATE_CODES; i++) {
      char preferenceKey[8];
      snprintf(preferenceKey, sizeof(preferenceKey), "gate%d", i);
      const String savedCode =
          thresholdPreferences.getString(preferenceKey, "");
      if (savedCode.length() == 6) {
        bool validCode = true;
        for (unsigned int digit = 0; digit < savedCode.length(); digit++) {
          if (savedCode[digit] < '0' || savedCode[digit] > '9') {
            validCode = false;
            break;
          }
        }
        if (validCode) {
          strlcpy(gateCodes[i].value, savedCode.c_str(),
                  sizeof(gateCodes[i].value));
        }
      }
    }
  } else {
    Serial.println("[CONFIG] NVS tidak tersedia; threshold default digunakan.");
  }

  for (int i = 0; i < SLOT_SENSOR_COUNT; i++) {
    pinMode(triggerPins[i], OUTPUT);
    pinMode(echoPins[i], INPUT);
    pinMode(proximityPins[i], INPUT_PULLUP);
    digitalWrite(triggerPins[i], LOW);
    distanceCm[i] = readUltrasonicDistanceCm(i);
    const bool objectDetected =
        distanceCm[i] > 0 && distanceCm[i] <= sensorThreshold;
    const bool proximityTriggered =
        digitalRead(proximityPins[i]) == proximityActiveState;
    slotObjectType[i] = !objectDetected
                            ? OBJECT_NONE
                            : proximityTriggered ? OBJECT_VEHICLE
                                                 : OBJECT_PERSON;
    candidateObjectType[i] = slotObjectType[i];
    isOccupied[i] = slotObjectType[i] == OBJECT_VEHICLE;
    sampleCount[i] = DEBOUNCE_SAMPLES;
  }

  gateServo.setPeriodHertz(50);
  gateServo.attach(servoPin, 500, 2400);
  gateServo.write(GATE_CLOSED_ANGLE);

  pinMode(buzzerPin, OUTPUT);
  digitalWrite(buzzerPin, LOW);

  // Sambungkan ke WiFi
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.printf("[WIFI] Menghubungkan ke %s", WIFI_SSID);

  unsigned long startWait = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startWait < 12000) {
    delay(400);
    Serial.print(".");
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\n[WIFI] Berhasil terhubung!");
    Serial.print("[WIFI] Alamat IP ESP32: ");
    Serial.println(WiFi.localIP());
    Serial.println("[WIFI] Masukkan alamat IP ini pada dashboard website untuk "
                   "live monitoring.");

    // Aktifkan local WebServer
    setupWebServer();

    // Bunyikan chime sukses terhubung
    triggerSuccess();
  } else {
    Serial.println(
        "\n[WIFI] Gagal terhubung ke WiFi. Berjalan dalam mode offline.");
  }

  // Tampilkan status awal
  Serial.println("\n===== STATUS AWAL SLOT PARKIR =====");
  for (int i = 0; i < SLOT_SENSOR_COUNT; i++) {
    Serial.printf("  Slot %s: %s (Jarak: %d cm)\n", slotCodes[i],
                  isOccupied[i] ? "TERISI" : "KOSONG", distanceCm[i]);
  }
  Serial.println("[KEYPAD] Masukkan 6 digit kode lalu tekan #; * untuk hapus.");
  Serial.println("=====================================\n");
}

// =================================================================================
// 10. MAIN LOOP
// =================================================================================
void loop() {
  unsigned long now = millis();

  // Layani request HTTP dari Website Frontend jika WiFi terhubung
  if (WiFi.status() == WL_CONNECTED) {
    if (!webServerStarted) {
      setupWebServer();
      triggerSuccess();
      Serial.println("[WIFI] Terhubung kembali; HTTP server ESP32 aktif.");
    }
    server.handleClient();
  } else {
    // Reconnect otomatis jika koneksi terputus
    if (now - lastWiFiCheckTime >= WIFI_RECONNECT_INTERVAL_MS) {
      lastWiFiCheckTime = now;
      WiFi.reconnect();
    }
  }

  // 1. Baca sensor slot dan klasifikasi objek di gerbang.
  const bool changed = readUltrasonicSensors();
  updateKeypad();
  updateGateServo();

  // 2. Jika status berubah atau interval tercapai, laporkan data
  if (changed) {
    sendBackendSensorUpdate();
    lastSensorReportTime = now;
  } else if (now - lastSensorReportTime >= SENSOR_REPORT_INTERVAL_MS) {
    lastSensorReportTime = now;
    sendBackendSensorUpdate();
  }

  // 3. Heartbeat berkala setiap 30 detik
  if (now - lastHeartbeatTime >= HEARTBEAT_INTERVAL_MS) {
    lastHeartbeatTime = now;
    sendBackendHeartbeat();
  }

  // 4. Update rutinitas buzzer (non-blocking)
  updateBuzzerRoutine();

  delay(2);
}
