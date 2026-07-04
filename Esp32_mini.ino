#include <WiFi.h>
#include <WebServer.h>
#include "esp_eap_client.h"
#include <Preferences.h> 
#include <Firebase_ESP_Client.h>
#include <addons/TokenHelper.h>

#define API_KEY "AIzaSyCMf873ebj9q5q5ts5vxHXYz_lUwYKtc7I"
#define PROJECT_ID "ionizer-ta"
#define DATABASE_URL "ionizer-ta-default-rtdb.asia-southeast1.firebasedatabase.app"
#define PWM_PIN 27

volatile int pwmFreq = 200;
const int pwmResolution = 10;
float targetVolt = 0;
volatile int pwmValue = 0;
volatile bool isSystemOn = false; 

FirebaseData fbdo;
FirebaseAuth auth;
FirebaseConfig config;
Preferences preferences;

WebServer server(80);

String wifi_ssid;
String eap_identity;
String eap_password;
int wifi_mode = 0; 

unsigned long lastCheckTime = 0;
String lastCommandTime = "";
unsigned long lastWifiReconnectAttempt = 0;

// ==========================================
// HARDWARE TIMER (PERBAIKAN ERROR V3.X)
// ==========================================
hw_timer_t * timer = NULL;
portMUX_TYPE timerMux = portMUX_INITIALIZER_UNLOCKED;
volatile int softPwmCounter = 0;

void IRAM_ATTR onTimer() {
  portENTER_CRITICAL_ISR(&timerMux);
  if (pwmFreq < 10 && isSystemOn) {
    softPwmCounter++;
    int period_ms = 1000 / pwmFreq; 
    int onTime_ms = (period_ms * pwmValue) / 1023;
    
    if (pwmValue == 0) {
      digitalWrite(PWM_PIN, LOW);
    } else if (pwmValue >= 1023) {
      digitalWrite(PWM_PIN, HIGH);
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

const char* htmlSetup = R"rawliteral(
<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width, initial-scale=1'>
<title>Ionizer Setup</title>
<style>body{font-family:sans-serif;padding:20px;background:#0f111a;color:#fff;} input,select{width:100%;padding:10px;margin:10px 0;border-radius:5px;border:none;box-sizing:border-box;} button{width:100%;padding:15px;background:#30cfd0;border:none;border-radius:5px;font-weight:bold;cursor:pointer;margin-top:10px;}</style>
</head><body><h2>WiFi Setup</h2><form action='/save' method='POST'>
<label>Mode WiFi:</label>
<select name='mode'><option value='2'>Biasa (Personal)</option><option value='1'>Kampus (Enterprise)</option></select><br><br>
<label>SSID (Nama WiFi):</label><input type='text' name='ssid' required>
<label>Username/NIM (Khusus Kampus):</label><input type='text' name='identity'>
<label>Password:</label><input type='password' name='password'>
<button type='submit'>SIMPAN & RESTART</button></form></body></html>
)rawliteral";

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

void webLog(String message) {
  Serial.println(message);
  if (WiFi.status() == WL_CONNECTED) {
    Firebase.RTDB.setString(&fbdo, "/research_cloud/latest_log", message);
  }
}

void updatePWM() {
  portENTER_CRITICAL(&timerMux);
  ledcDetach(PWM_PIN); 

  if (pwmFreq >= 10) {
    ledcAttach(PWM_PIN, pwmFreq, pwmResolution);
    if (isSystemOn) {
      ledcWrite(PWM_PIN, pwmValue);
    } else {
      ledcWrite(PWM_PIN, 0);
    }
  } else {
    pinMode(PWM_PIN, OUTPUT);
    if (!isSystemOn) {
      digitalWrite(PWM_PIN, LOW);
      softPwmCounter = 0;
    }
  }
  portEXIT_CRITICAL(&timerMux);
}

void updateStatusToWeb() {
  if (WiFi.status() != WL_CONNECTED) return;
  
  FirebaseJson json;
  json.set("targetVolt", targetVolt);
  json.set("pwmFreq", pwmFreq);
  json.set("pwmValue", pwmValue);
  
  double currentDuty = isSystemOn ? ((pwmValue * 100.0) / 1023.0) : 0.0;
  json.set("dutyCycle", currentDuty);
  json.set("powerStatus", isSystemOn ? "ON" : "OFF");
  
  String documentPath = "/research_cloud/esp32_status";
  Firebase.RTDB.setJSON(&fbdo, documentPath.c_str(), &json);
}

String readSerialInput(String prompt) {
  Serial.print(prompt);
  while (!Serial.available()) { delay(10); }
  String input = Serial.readStringUntil('\n');
  input.trim(); 
  return input;
}

void setup() {
  Serial.begin(115200);

  // [PERBAIKAN ERROR TIMER V3] 
  timer = timerBegin(1000000);             // Resolusi 1MHz
  timerAttachInterrupt(timer, &onTimer);   
  timerAlarm(timer, 1000, true, 0);        // Alarm 1ms

  updatePWM(); 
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
      eap_password = readSerialInput("2. Masukkan Password WiFi: "); Serial.println("********");
      eap_identity = ""; 
    }
    
    preferences.putInt("mode", wifi_mode);
    preferences.putString("ssid", wifi_ssid);
    preferences.putString("identity", eap_identity);
    preferences.putString("password", eap_password);
    Serial.println("\n[!] Konfigurasi WiFi Tersimpan.");
  }

  Serial.println("\nMenghubungkan ke: " + wifi_ssid);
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

  int attempts = 0;
  bool connected = false;
  while (WiFi.status() != WL_CONNECTED && attempts < 30) {
    delay(500);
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
    Serial.println("=> Silakan hubungkan HP Anda ke WiFi: IONIZER-SETUP (Password: 12345678)");
    Serial.println("=> Lalu buka browser dan ketik: 192.168.4.1");
    
    WiFi.mode(WIFI_AP);
    WiFi.softAP("IONIZER-SETUP", "12345678");
    
    server.on("/", handleRoot);
    server.on("/save", HTTP_POST, handleSave);
    server.begin();
    
    while (true) {
      server.handleClient();
      delay(2);
    }
  }

  config.api_key = API_KEY;
  config.database_url = DATABASE_URL; 
  config.signer.test_mode = true; 

  fbdo.setBSSLBufferSize(2048, 512);
  fbdo.setResponseSize(1024);

  Firebase.begin(&config, &auth);
  Firebase.reconnectWiFi(true);
  
  webLog("[SYSTEM] ESP32 Ready. Menunggu perintah dari Ionizer Control Panel...");
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) {
    if (millis() - lastWifiReconnectAttempt > 5000) {
      lastWifiReconnectAttempt = millis();
      Serial.println("Koneksi terputus! Menyambung ulang...");
      WiFi.disconnect(); 
      if (wifi_mode == 1) {
        WiFi.begin(wifi_ssid.c_str());
      } else {
        WiFi.begin(wifi_ssid.c_str(), eap_password.c_str());
      }
    }
  }

  if (millis() - lastCheckTime > 1500 && Firebase.ready()) {
    lastCheckTime = millis();
    String documentPath = "/research_cloud/esp32_command";
    
    if (Firebase.RTDB.getJSON(&fbdo, documentPath.c_str())) {
      FirebaseJson payload = fbdo.to<FirebaseJson>();
      FirebaseJsonData cmdData, valData, timeData;
      
      payload.get(cmdData, "cmd");
      payload.get(valData, "value");
      payload.get(timeData, "timestamp");

      String currentCmdTime = "0";
      if (timeData.success) { currentCmdTime = String(timeData.doubleValue, 0); }
      
      double valAngka = 0;
      if (valData.success) { valAngka = valData.doubleValue; }

      if (currentCmdTime != lastCommandTime && currentCmdTime != "0") {
        lastCommandTime = currentCmdTime;
        String cmd = cmdData.stringValue;
        
        webLog("[ COMMAND WEB ] : " + cmd);
        char logBuffer[100]; 

        if (cmd == "V") {
          float volt = valAngka;
          volt = constrain(volt, 0.0, 12.0); 
          float correctedVolt = volt - 0.1;  
          if (correctedVolt < 0) correctedVolt = 0;
          
          pwmValue = (correctedVolt / 12.0) * 1023;
          pwmValue = constrain(pwmValue, 0, 1023);
          targetVolt = volt;
          
          updatePWM(); 
          snprintf(logBuffer, sizeof(logBuffer), "=> Voltage diset ke %.2f V (PWM: %d)", targetVolt, pwmValue);
          webLog(String(logBuffer));
          updateStatusToWeb();
        } 
        else if (cmd == "F") {
          int newFreq = valAngka; 
          if (newFreq >= 1 && newFreq <= 50000) {
            pwmFreq = newFreq;
            updatePWM();
            snprintf(logBuffer, sizeof(logBuffer), "=> Frekuensi diset ke %d Hz", pwmFreq);
            webLog(String(logBuffer));
            updateStatusToWeb();
          } else {
            webLog("=> ERROR: Frekuensi di luar batas (Minimal 1Hz)");
          }
        } 
        else if (cmd == "P") {
          int newPwm = valAngka; 
          newPwm = constrain(newPwm, 0, 1023); 
          pwmValue = newPwm;
          targetVolt = (pwmValue / 1023.0) * 12.0;

          updatePWM();
          snprintf(logBuffer, sizeof(logBuffer), "=> Direct PWM diset ke %d (~%.2f V)", pwmValue, targetVolt);
          webLog(String(logBuffer));
          updateStatusToWeb();
        }
        else if (cmd == "ON") {
          isSystemOn = true;
          updatePWM(); 
          webLog("=> MAIN POWER Dinyalakan");
          updateStatusToWeb();
        }
        else if (cmd == "OFF") {
          isSystemOn = false;
          updatePWM(); 
          webLog("=> MAIN POWER Dimatikan");
          updateStatusToWeb();
        }
        else if (cmd == "S") {
          webLog("=> Meminta sinkronisasi status manual...");
          updateStatusToWeb();
        }
        else if (cmd == "W") {
          webLog("=> MERESET WIFI & RESTART...");
          
          // [PERBAIKAN BOOTLOOP] Hapus node perintah "W" dari Firebase sepenuhnya
          Firebase.RTDB.deleteNode(&fbdo, "/research_cloud/esp32_command");
          
          // Tunggu 3 detik agar penghapusan benar-benar terkirim ke server
          delay(3000); 
          
          preferences.begin("wifi_config", false);
          preferences.clear();
          preferences.end();
          ESP.restart();
        }
      }
    }
  }
}