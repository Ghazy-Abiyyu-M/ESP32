#include <WiFi.h>
#include <WebServer.h>
#include "esp_eap_client.h"
#include <Preferences.h>
#include <Firebase_ESP_Client.h>
#include <addons/TokenHelper.h>
#include <ArduinoOTA.h>
#include <ESPmDNS.h>

#define OTA_HOSTNAME "ionizer-esp32"
#define OTA_PASSWORD "ionizer12345" 

volatile bool otaInProgress = false; 

#define API_KEY "AIzaSyCMf873ebj9q5q5ts5vxHXYz_lUwYKtc7I"
#define PROJECT_ID "ionizer-ta"
#define DATABASE_URL "ionizer-ta-default-rtdb.asia-southeast1.firebasedatabase.app"
#define PWM_PIN 27
#define SWITCH_PIN 26

volatile int pwmFreq = 200;
const int pwmResolution = 10;
float targetVolt = 0;
volatile int pwmValue = 0;
volatile bool isSystemOn = false;
bool isManualMode = false;

volatile int period_ms = 5;
volatile int onTime_ms = 0;
FirebaseData fbdoStream;
FirebaseData fbdoStatus;
FirebaseAuth auth;
FirebaseConfig config;
Preferences preferences;

WebServer server(80);

String wifi_ssid;
String eap_identity;
String eap_password;
int wifi_mode = 0;

double lastCommandTime = 0;
unsigned long lastWifiReconnectAttempt = 0;
unsigned long lastCommandMillis = 0; 
unsigned long lastStreamRetryMillis = 0;

hw_timer_t * timer = NULL;
portMUX_TYPE timerMux = portMUX_INITIALIZER_UNLOCKED;
volatile int softPwmCounter = 0;
int lastAttachedFreq = -1; 
unsigned long lastBounceMillis = 0;
bool lastRawSwitchState = false;
const unsigned long DEBOUNCE_DELAY = 50;

void IRAM_ATTR onTimer() {
  portENTER_CRITICAL_ISR(&timerMux);
  if (pwmFreq < 10 && isSystemOn) {
    softPwmCounter++;
    if (pwmValue == 0) {
      digitalWrite(PWM_PIN, LOW);
      if (softPwmCounter >= period_ms) softPwmCounter = 0;
    } else if (pwmValue >= 1023) {
      digitalWrite(PWM_PIN, HIGH);
      if (softPwmCounter >= period_ms) softPwmCounter = 0;
    } else {
      if (softPwmCounter <= onTime_ms) {
        digitalWrite(PWM_PIN, HIGH);
      } else if (softPwmCounter <= period_ms) {
        digitalWrite(PWM_PIN, LOW);
      } else {
        softPwmCounter = 0;
      }
    }
  } else if (pwmFreq < 10 && !isSystemOn) {
    digitalWrite(PWM_PIN, LOW);
    softPwmCounter = 0;
  }
  portEXIT_CRITICAL_ISR(&timerMux);
}

const char* htmlSetup = R"rawliteral(<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width, initial-scale=1'><title>Ionizer Setup</title><style>body{font-family:sans-serif;padding:20px;background:#0f111a;color:#fff;} input,select{width:100%;padding:10px;margin:10px 0;border-radius:5px;border:none;box-sizing:border-box;} button{width:100%;padding:15px;background:#30cfd0;border:none;border-radius:5px;font-weight:bold;cursor:pointer;margin-top:10px;}</style></head><body><h2>WiFi Setup</h2><form action='/save' method='POST'><label>Mode WiFi:</label><select name='mode'><option value='2'>Biasa (Personal)</option><option value='1'>Kampus (Enterprise)</option></select><br><br><label>SSID (Nama WiFi):</label><input type='text' name='ssid' required><label>Username/NIM (Khusus Kampus):</label><input type='text' name='identity'><label>Password:</label><input type='password' name='password'><button type='submit'>SIMPAN & RESTART</button></form></body></html>)rawliteral";

void handleRoot() {
  server.send(200, "text/html", htmlSetup);
}

void handleSave() {
  if (server.hasArg("mode") && server.hasArg("ssid")) {
    preferences.begin("wifi_config", false);
    preferences.putInt("mode", server.arg("mode").toInt());
    preferences.putString("ssid", server.arg("ssid"));
    preferences.putString("identity", server.arg("identity"));
    preferences.putString("password", server.arg("password"));
    preferences.end();
    server.send(200, "text/html", "<body style='background:#0f111a;color:#fff;text-align:center;padding:50px;'><h2>Tersimpan!</h2><p>Sistem merestart, silakan tutup halaman ini.</p></body>");
    delay(2000);
    ESP.restart();
  } else {
    server.send(400, "text/plain", "Data Tidak Lengkap!");
  }
}
void updatePWM() {
  portENTER_CRITICAL(&timerMux);
  if (pwmFreq > 0) {
    period_ms = 1000 / pwmFreq;
    onTime_ms = (period_ms * pwmValue) / 1023;
  }
  portEXIT_CRITICAL(&timerMux);

  if (pwmFreq >= 10) {
    if (lastAttachedFreq != pwmFreq) {
      ledcDetach(PWM_PIN);
      ledcAttach(PWM_PIN, pwmFreq, pwmResolution);
      lastAttachedFreq = pwmFreq;
    }
    ledcWrite(PWM_PIN, isSystemOn ? pwmValue : 0);
  } else {
    if (lastAttachedFreq != -1) {
      ledcDetach(PWM_PIN);
      lastAttachedFreq = -1;
    }
    pinMode(PWM_PIN, OUTPUT);
    if (!isSystemOn) {
      digitalWrite(PWM_PIN, LOW);
      portENTER_CRITICAL(&timerMux);
      softPwmCounter = 0;
      portEXIT_CRITICAL(&timerMux);
    }
  }
}

void updateStatusToWeb() {
  if (WiFi.status() != WL_CONNECTED || !Firebase.ready()) return;
  FirebaseJson json;
  json.set("targetVolt", targetVolt);
  json.set("pwmFreq", pwmFreq);
  json.set("pwmValue", pwmValue);
  json.set("dutyCycle", isSystemOn ? ((pwmValue * 100.0f) / 1023.0f) : 0.0f);
  json.set("powerStatus", isSystemOn ? "ON" : "OFF");
  Firebase.RTDB.setJSON(&fbdoStatus, "/research_cloud/esp32_status", &json);
}
void webLogAndStatus(const String& message, bool includeStatus) {
  Serial.println(message);
  if (WiFi.status() != WL_CONNECTED || !Firebase.ready()) return;

  if (includeStatus) {
    FirebaseJson json;
    json.set("latest_log", message);
    json.set("esp32_status/targetVolt", targetVolt);
    json.set("esp32_status/pwmFreq", pwmFreq);
    json.set("esp32_status/pwmValue", pwmValue);
    json.set("esp32_status/dutyCycle", isSystemOn ? ((pwmValue * 100.0f) / 1023.0f) : 0.0f);
    json.set("esp32_status/powerStatus", isSystemOn ? "ON" : "OFF");
    Firebase.RTDB.updateNode(&fbdoStatus, "/research_cloud", &json);
  } else {
    Firebase.RTDB.setString(&fbdoStatus, "/research_cloud/latest_log", message);
  }
}

void webLog(const String& message) {
  webLogAndStatus(message, false);
}
void checkManualSwitch() {
  bool rawSwitchState = (digitalRead(SWITCH_PIN) == LOW);

  if (rawSwitchState != lastRawSwitchState) {
    lastBounceMillis = millis();
    lastRawSwitchState = rawSwitchState;
  }

  if ((millis() - lastBounceMillis) > DEBOUNCE_DELAY) {
    if (rawSwitchState != isManualMode) {
      isManualMode = rawSwitchState;
      if (isManualMode) {
        targetVolt = 12.0f;
        pwmFreq = 200;
        pwmValue = constrain((int)(((12.0f - 0.1f) / 12.0f) * 1023), 0, 1023);
        isSystemOn = true;
        updatePWM();
        Serial.println("[MODE] MANUAL (12V) - OFFLINE");
      } else {
        isSystemOn = false;
        targetVolt = 0.0f;
        pwmValue = 0;
        updatePWM();
        Serial.println("[MODE] CONTROL (WiFi)");
      }
      if (WiFi.status() == WL_CONNECTED && Firebase.ready()) {
        webLogAndStatus(isManualMode ? "[MODE] Beralih ke MANUAL OFFLINE" : "[MODE] Beralih ke CONTROL WIFI", true);
      }
    }
  }
}

String readSerialInput(const char* prompt) {
  Serial.print(prompt);
  while (!Serial.available()) {
    checkManualSwitch();
    delay(10);
  }
  String input = Serial.readStringUntil('\n');
  input.trim();
  return input;
}
void connectWiFi() {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_STA);
  if (wifi_mode == 1 && wifi_ssid != "") {
    esp_eap_client_set_identity((uint8_t *)eap_identity.c_str(), eap_identity.length());
    esp_eap_client_set_username((uint8_t *)eap_identity.c_str(), eap_identity.length());
    esp_eap_client_set_password((uint8_t *)eap_password.c_str(), eap_password.length());
    esp_wifi_sta_enterprise_enable();
    WiFi.begin(wifi_ssid.c_str());
  } else if (wifi_ssid != "") {
    esp_wifi_sta_enterprise_disable();
    WiFi.begin(wifi_ssid.c_str(), eap_password.c_str());
  } else {
    WiFi.begin("kosong", "kosong");
  }
}
void setupOTA() {
  ArduinoOTA.setHostname(OTA_HOSTNAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);

  ArduinoOTA.onStart([]() {
    String type = (ArduinoOTA.getCommand() == U_FLASH) ? "sketch" : "filesystem";
    otaInProgress = true; 
    isSystemOn = false;
    updatePWM();
    Serial.println("[OTA] Mulai update: " + type);
    if (WiFi.status() == WL_CONNECTED) {
      webLog("[OTA] Update firmware dimulai. Sistem dimatikan sementara.");
    }
  });

  ArduinoOTA.onEnd([]() {
    otaInProgress = false;
    Serial.println("\n[OTA] Update selesai. Restarting...");
  });

  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    static unsigned long lastPrint = 0;
    if (millis() - lastPrint > 1000) { 
      lastPrint = millis();
      Serial.printf("[OTA] Progress: %u%%\n", (progress / (total / 100)));
    }
  });

  ArduinoOTA.onError([](ota_error_t error) {
    otaInProgress = false; 
    Serial.printf("[OTA] Error[%u]: ", error);
    if (error == OTA_AUTH_ERROR) Serial.println("Auth Failed");
    else if (error == OTA_BEGIN_ERROR) Serial.println("Begin Failed");
    else if (error == OTA_CONNECT_ERROR) Serial.println("Connect Failed");
    else if (error == OTA_RECEIVE_ERROR) Serial.println("Receive Failed");
    else if (error == OTA_END_ERROR) Serial.println("End Failed");
  });

  ArduinoOTA.begin();
  Serial.println("[OTA] Siap menerima update. Hostname: " + String(OTA_HOSTNAME));
}
void processCommand(String cmd, float valAngka) {
  char logBuffer[100];
  webLog("[ COMMAND WEB ] : " + cmd);

  if (cmd == "S") {
    webLog("=> Meminta sinkronisasi status manual...");
    updateStatusToWeb();
  }
  else if (cmd == "W") {
    webLog("=> MERESET WIFI & RESTART...");
    Firebase.RTDB.deleteNode(&fbdoStatus, "/research_cloud/esp32_command");
    delay(3000);
    preferences.begin("wifi_config", false);
    preferences.clear();
    preferences.end();
    ESP.restart();
  }
  else if (cmd == "V") {
    float volt = constrain(valAngka, 0.0f, 12.0f);
    float correctedVolt = volt - 0.1f;
    if (correctedVolt < 0) correctedVolt = 0;
    pwmValue = constrain((int)((correctedVolt / 12.0f) * 1023), 0, 1023);
    targetVolt = volt;
    updatePWM();
    snprintf(logBuffer, sizeof(logBuffer), "=> Voltage diset ke %.3f V (PWM: %d)", targetVolt, pwmValue);
    webLogAndStatus(String(logBuffer), true);
  }
  else if (cmd == "F") {
    int newFreq = (int)valAngka;
    if (newFreq >= 1 && newFreq <= 50000) {
      pwmFreq = newFreq;
      updatePWM();
      snprintf(logBuffer, sizeof(logBuffer), "=> Frekuensi diset ke %d Hz", pwmFreq);
      webLogAndStatus(String(logBuffer), true);
    }
  }
  else if (cmd == "P") {
    pwmValue = constrain((int)valAngka, 0, 1023);
    targetVolt = (pwmValue / 1023.0f) * 12.0f;
    updatePWM();
    snprintf(logBuffer, sizeof(logBuffer), "=> Direct PWM diset ke %d (~%.3f V)", pwmValue, targetVolt);
    webLogAndStatus(String(logBuffer), true);
  }
  else if (cmd == "ON") {
    isSystemOn = true;
    updatePWM();
    webLogAndStatus("=> MAIN POWER Dinyalakan", true);
  }
  else if (cmd == "OFF") {
    isSystemOn = false;
    updatePWM();
    webLogAndStatus("=> MAIN POWER Dimatikan", true);
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(SWITCH_PIN, INPUT_PULLUP);
  lastRawSwitchState = (digitalRead(SWITCH_PIN) == LOW);

  timer = timerBegin(1000000);
  timerAttachInterrupt(timer, &onTimer);
  timerAlarm(timer, 1000, true, 0);
  updatePWM();
  checkManualSwitch();

  preferences.begin("wifi_config", false);
  wifi_ssid = preferences.getString("ssid", "");
  eap_identity = preferences.getString("identity", "");
  eap_password = preferences.getString("password", "");
  wifi_mode = preferences.getInt("mode", 0);

  Serial.println("\n=================================");
  Serial.println("Ketik 'Y' lalu Enter dalam 5 detik jika ingin MENGUBAH Jaringan WiFi.");
  Serial.println("=================================");

  long startTime = millis();
  bool changeWiFi = false;

  while (millis() - startTime < 5000) {
    checkManualSwitch();
    if (Serial.available()) {
      String response = Serial.readStringUntil('\n');
      response.trim();
      if (response.equalsIgnoreCase("Y")) {
        changeWiFi = true;
        break;
      }
    }
  }

  if (changeWiFi) {
    Serial.println("\n--- PILIH JENIS JARINGAN WIFI ---");
    Serial.println("[1] WiFi Kampus (WPA2-Enterprise / Butuh NIM)");
    Serial.println("[2] WiFi Biasa (Tethering HP / Router Rumah)");
    String modeInput = readSerialInput("Pilih (1/2): ");

    if (modeInput == "1") {
      wifi_mode = 1;
      Serial.println("\n--- SETUP WIFI KAMPUS ---");
      wifi_ssid = readSerialInput("1. Masukkan SSID Kampus: "); Serial.println(wifi_ssid);
      eap_identity = readSerialInput("2. Masukkan NIM/Username: "); Serial.println(eap_identity);
      eap_password = readSerialInput("3. Masukkan Password: "); Serial.println("********");
    } else {
      wifi_mode = 2;
      Serial.println("\n--- SETUP WIFI BIASA ---");
      wifi_ssid = readSerialInput("1. Masukkan SSID WiFi: "); Serial.println(wifi_ssid);
      eap_password = readSerialInput("2. Masukkan Password WiFi: ");
      Serial.println("********");
      eap_identity = "";
    }

    preferences.putInt("mode", wifi_mode);
    preferences.putString("ssid", wifi_ssid);
    preferences.putString("identity", eap_identity);
    preferences.putString("password", eap_password);
    Serial.println("\n[!] Konfigurasi WiFi Tersimpan.");
  }

  Serial.println("\nMenghubungkan ke: " + wifi_ssid);
  connectWiFi();

  int attempts = 0;
  bool connected = false;
  while (WiFi.status() != WL_CONNECTED && attempts < 30) {
    for (int i = 0; i < 25; i++) {
      checkManualSwitch();
      delay(20);
    }
    Serial.print(".");
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    connected = true;
    Serial.println("\nWi-Fi Terhubung! IP Address: " + WiFi.localIP().toString());
  }

  if (!connected) {
    Serial.println("\n\n[!] Gagal terhubung ke WiFi!");
    Serial.println("[!] Membuka Mode Access Point...");
    WiFi.mode(WIFI_AP);
    WiFi.softAP("IONIZER-SETUP", "12345678");
    server.on("/", handleRoot);
    server.on("/save", HTTP_POST, handleSave);
    server.begin();
    while (true) {
      server.handleClient();
      checkManualSwitch();
      yield();
    }
  }

  setupOTA(); 

  config.api_key = API_KEY;
  config.database_url = DATABASE_URL;
  config.signer.test_mode = true;

  fbdoStatus.setBSSLBufferSize(2048, 512);
  fbdoStatus.setResponseSize(1024);
  fbdoStream.setBSSLBufferSize(2048, 512);
  fbdoStream.setResponseSize(1024);

  Firebase.begin(&config, &auth);
  Firebase.reconnectWiFi(true);
  if (!Firebase.RTDB.beginStream(&fbdoStream, "/research_cloud/esp32_command")) {
    Serial.printf("[ERROR] Gagal membuka Stream: %s\n", fbdoStream.errorReason().c_str());
  }

  webLog("[SYSTEM] ESP32 Ready (Streaming Mode). Menunggu perintah...");
  lastCommandMillis = millis();
}

void loop() {
  checkManualSwitch();
  ArduinoOTA.handle();

  if (WiFi.status() != WL_CONNECTED) {
    if (millis() - lastWifiReconnectAttempt > 5000) {
      lastWifiReconnectAttempt = millis();
      connectWiFi(); 
    }
  }
  if (!otaInProgress && !isManualMode && Firebase.ready()) {
    if (!Firebase.RTDB.readStream(&fbdoStream)) {
      Serial.printf("Stream error: %s\n", fbdoStream.errorReason().c_str());
    }
    if (!fbdoStream.httpConnected() && (millis() - lastStreamRetryMillis > 5000)) {
      lastStreamRetryMillis = millis();
      Serial.println("[STREAM] Mencoba membuka ulang koneksi stream...");
      Firebase.RTDB.beginStream(&fbdoStream, "/research_cloud/esp32_command");
    }

    if (fbdoStream.streamAvailable()) {
      if (fbdoStream.dataType() == "json") {
        FirebaseJson *json = fbdoStream.jsonObjectPtr();
        FirebaseJsonData cmdData, valData, timeData;

        json->get(cmdData, "cmd");
        json->get(valData, "value");
        json->get(timeData, "timestamp");

        double currentCmdTime = timeData.success ? timeData.doubleValue : 0;

        if (currentCmdTime != lastCommandTime && currentCmdTime != 0) {
          lastCommandTime = currentCmdTime;
          lastCommandMillis = millis(); // Reset Watchdog Timer

          if (cmdData.success && valData.success) {
            processCommand(cmdData.stringValue, valData.doubleValue);
          }
        }
      }
    }
  }
  if (!isManualMode && isSystemOn && (millis() - lastCommandMillis > 3600000)) { // 1 Jam
    isSystemOn = false;
    updatePWM();
    webLog("[SAFETY] Auto-Cutoff Beraksi! Sistem menyala > 1 Jam tanpa perintah baru. Diputus demi keamanan.");
    updateStatusToWeb();
  }
}
