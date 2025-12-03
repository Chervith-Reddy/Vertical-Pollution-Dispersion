// ================================================================
// === ESP32 Air Quality Monitor with Firebase, ThingSpeak, SD, RTC
// === Sensors: PM2.5, PM10, Temperature (AHT10), Humidity (AHT10),
// === CO2 (MQ135), NO2 (MICS-2714), CO (MQ7)
// === WiFi auto-reconnect + offline SD logging + periodic NTP->RTC sync
// === FIXED: Accurate IST Timestamp (NTP-based)
// === NEW: Telegram alerts for WiFi disconnection
// === NEW: Offline time estimation using millis during WiFi loss
// ================================================================

#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <SPI.h>
#include <SD.h>
#include <RTClib.h>
#include <WiFiUdp.h>
#include <NTPClient.h>
#include <WiFiClientSecure.h>
#include <UniversalTelegramBot.h>

// ================== PIN DEFINITIONS ==================
#define SDS_RX 16
#define SDS_TX 17
#define MQ135_PIN 35
#define MQ7_AO_PIN 32
#define MQ7_DO_PIN 25
#define NO2_PIN 34
#define SD_CS_PIN 5
#define AHT10_ADDR 0x38

// ================== OBJECTS ==================
HardwareSerial sdsSerial(1);
RTC_DS3231 rtc;
WiFiUDP ntpUDP;
NTPClient timeClient(ntpUDP, "pool.ntp.org", 19800, 60000); // IST offset

// ================== TELEGRAM CONFIG ==================
#define TELEGRAM_BOT_TOKEN "7979591701:AAG8xy1DMnsWSsH-rWe9SZ7aki5L91RiddQ"
#define TELEGRAM_CHAT_ID "7979640426"
WiFiClientSecure secureClient;
UniversalTelegramBot bot(TELEGRAM_BOT_TOKEN, secureClient);

// ================== WIFI & FIREBASE CONFIG ==================
const char* ssid = "JioFi_20F9F39";
const char* password = "f8jjyxsjjt";
const char* firebaseHost = "pollution-monitoring-2bbe1-default-rtdb.asia-southeast1.firebasedatabase.app";
const char* firebaseAuth = "YWFidkzqJc91Ed1p4I4gUAKMwpuQy3S8R0dGbqjV";

// ================== THINGSPEAK CONFIG ==================
const char* thingspeakApiKey = "Q1U68K1YF365EFY1";
const char* thingspeakServer = "api.thingspeak.com";
const unsigned long THINGSPEAK_INTERVAL = 20000;

// ================== GAS SENSOR CALIBRATION ==================
#define MQ135_RL 10.0
#define MQ135_R0 76.63
#define MQ135_PARA_A 116.6020682
#define MQ135_PARA_B -2.769034857

#define MQ7_RL 10.0
#define MQ7_R0 10.0
#define MQ7_PARA_A 99.042
#define MQ7_PARA_B -1.518

const float MICS_VADC_REF = 3.3;
const int MICS_ADC_RES = 4095;
const float MICS_RLOAD = 10000.0;
const float MICS_VCC = 5.0;
float MICS_R0 = 15000.0;
const float MICS_A_NO2 = 0.25;
const float MICS_B_NO2 = -1.2;

// ================== MQ7 HEATING ==================
unsigned long mq7HeatingStart = 0;
bool mq7IsHeating = true;
#define MQ7_HEAT_TIME 60000
#define MQ7_MEASURE_TIME 90000

// ================== TIMING ==================
unsigned long lastFirebaseUpload = 0;
unsigned long lastSDWrite = 0;
unsigned long lastThingSpeakUpload = 0;
unsigned long lastSDCheck = 0;
const unsigned long FIREBASE_INTERVAL = 5000;
const unsigned long SD_INTERVAL = 10000;
const unsigned long SD_CHECK_INTERVAL = 5000;
const unsigned long NTP_SYNC_INTERVAL = 6UL * 60UL * 60UL * 1000UL;
unsigned long lastNtpSync = 0;
int prevWiFiStatus = WL_DISCONNECTED;

// ================== TELEGRAM TIMING ==================
unsigned long wifiDisconnectedTime = 0;
bool telegramAlertSent = false;
const unsigned long WIFI_DISCONNECT_ALERT_THRESHOLD = 2UL * 60UL * 1000UL; // 2 minutes

String currentLogFile = "";
bool rtcAvailable = false;
bool sdAvailable = false;
bool sdWasAvailable = false;

// For periodic NTP updates
unsigned long lastTimeClientUpdate = 0;
const unsigned long TIMECLIENT_UPDATE_INTERVAL = 30000;

// ================== SENSOR VARIABLES ==================
int pm25 = 0, pm10 = 0;
float temperature = 0.0, humidity = 0.0;
float co2_ppm = 0.0, no2_ppm = 0.0, co_ppm = 0.0;

// ================== OFFLINE TIME TRACKING ==================
unsigned long lastMillisTimestamp = 0;
DateTime lastValidDateTime;

// ================================================================
void sendTelegramAlert(String message) {
  Serial.println("📱 Sending Telegram alert...");
  if (bot.sendMessage(TELEGRAM_CHAT_ID, message, "")) {
    Serial.println("✅ Telegram alert sent successfully!");
  } else {
    Serial.println("❌ Failed to send Telegram alert.");
  }
}

// ================================================================
void setup() {
  Serial.begin(115200);
  delay(2000);
  Serial.println("\n=== ESP32 Air Quality Monitoring System ===");

  secureClient.setInsecure();
  Wire.begin(18, 19);
  delay(500);

  int rtcAttempts = 0;
  while (rtcAttempts < 3) {
    if (rtc.begin()) {
      rtcAvailable = true;
      Serial.println("✅ RTC found and initialized!");
      break;
    }
    Serial.printf("❌ RTC initialization attempt %d failed\n", rtcAttempts + 1);
    delay(500);
    rtcAttempts++;
  }
  
  if (!rtcAvailable) {
    Serial.println("❌ RTC not found! Continuing without RTC...");
  } else {
    if (rtc.lostPower()) {
      Serial.println("⚠️ RTC lost power - setting default time");
      rtc.adjust(DateTime(2024, 1, 1, 0, 0, 0));
    }
    DateTime now = rtc.now();
    lastValidDateTime = now;
    lastMillisTimestamp = millis();
    Serial.printf("📅 RTC Time: %04d-%02d-%02d %02d:%02d:%02d\n", now.year(), now.month(), now.day(), now.hour(), now.minute(), now.second());
  }

  connectWiFi();

  timeClient.begin();
  if (WiFi.status() == WL_CONNECTED) {
    if (syncNTPtoRTC()) {
      lastNtpSync = millis();
    }
  }

  Wire1.begin(22, 23);
  Wire1.beginTransmission(AHT10_ADDR);
  Wire1.write(0xE1); Wire1.write(0x08); Wire1.write(0x00);
  if (Wire1.endTransmission() == 0) Serial.println("✅ AHT10 initialized");
  else Serial.println("⚠️ AHT10 initialization failed");

  SPI.begin(14, 13, 12, 27);
  checkAndInitSD();

  sdsSerial.begin(9600, SERIAL_8N1, SDS_RX, SDS_TX);
  Serial.println("✅ SDS011 initialized");

  pinMode(MQ7_DO_PIN, INPUT);
  mq7HeatingStart = millis();

  prevWiFiStatus = WiFi.status();
  Serial.println("\n✅ Setup complete\n");
}

// ================================================================
void loop() {
  unsigned long nowMillis = millis();

  // ---------- WiFi Reconnect + Telegram Alert ----------
  if (WiFi.status() != WL_CONNECTED) {
    if (wifiDisconnectedTime == 0) wifiDisconnectedTime = nowMillis;
    if (!telegramAlertSent && (nowMillis - wifiDisconnectedTime >= WIFI_DISCONNECT_ALERT_THRESHOLD)) {
      connectWiFi();
      if (WiFi.status() != WL_CONNECTED) {
        sendTelegramAlert("🚨 ALERT! WiFi disconnected >2 min. Trying reconnect...");
        telegramAlertSent = true;
      }
    }
    connectWiFi();
  } else {
    if (wifiDisconnectedTime != 0) {
      if (telegramAlertSent) sendTelegramAlert("✅ WiFi reconnected successfully!");
      wifiDisconnectedTime = 0;
      telegramAlertSent = false;
    }
  }

  // ---------- Time updates ----------
  if (WiFi.status() == WL_CONNECTED && millis() - lastTimeClientUpdate >= TIMECLIENT_UPDATE_INTERVAL) {
    timeClient.update();
    lastTimeClientUpdate = millis();
  }

  if (WiFi.status() == WL_CONNECTED && rtcAvailable && nowMillis - lastNtpSync >= NTP_SYNC_INTERVAL) {
    syncNTPtoRTC();
    lastNtpSync = nowMillis;
  }

  if (nowMillis - lastSDCheck >= SD_CHECK_INTERVAL) {
    checkAndInitSD();
    lastSDCheck = nowMillis;
  }

  // ---------- MQ7 cycle ----------
  if (mq7IsHeating && (nowMillis - mq7HeatingStart >= MQ7_HEAT_TIME)) {
    mq7IsHeating = false;
    Serial.println("✅ MQ7 heating done → measuring CO");
  }
  if (!mq7IsHeating && (nowMillis - mq7HeatingStart >= MQ7_MEASURE_TIME)) {
    mq7IsHeating = true;
    mq7HeatingStart = nowMillis;
    Serial.println("♻️ MQ7 restarting heating cycle");
  }

  readSDS011(&pm25, &pm10);
  readAHT10(&temperature, &humidity);
  co2_ppm = readMQ135_PPM();
  no2_ppm = readNO2_PPM();
  if (!mq7IsHeating) co_ppm = readMQ7_PPM();
  else co_ppm = 0.0;

  printSensorData();

  if (nowMillis - lastFirebaseUpload >= FIREBASE_INTERVAL) {
    sendToFirebase();
    lastFirebaseUpload = nowMillis;
  }

  if (nowMillis - lastThingSpeakUpload >= THINGSPEAK_INTERVAL) {
    sendToThingSpeak();
    lastThingSpeakUpload = nowMillis;
  }

  if (sdAvailable && nowMillis - lastSDWrite >= SD_INTERVAL) {
    logDataToSD();
    lastSDWrite = nowMillis;
  }

  delay(5000);
}

// ================================================================
// ---- FIXED + ENHANCED: Accurate or Estimated Timestamp ----
String getTimestampString() {
  DateTime currentTime;

  bool validRTC = rtcAvailable && rtc.now().year() >= 2023;
  bool validNTP = (WiFi.status() == WL_CONNECTED && timeClient.isTimeSet());

  if (validNTP) {
    unsigned long epoch = timeClient.getEpochTime();
    currentTime = DateTime(epoch);
  } else if (validRTC) {
    currentTime = rtc.now();
  } else {
    // Estimate using last valid + millis offset
    unsigned long delta = millis() - lastMillisTimestamp;
    currentTime = lastValidDateTime + TimeSpan(delta / 1000);
  }

  // Update reference for future estimation
  lastValidDateTime = currentTime;
  lastMillisTimestamp = millis();

  char buf[32];
  sprintf(buf, "%04d-%02d-%02d %02d:%02d:%02d",
          currentTime.year(), currentTime.month(), currentTime.day(),
          currentTime.hour(), currentTime.minute(), currentTime.second());
  return String(buf);
}

// ================================================================
void checkAndInitSD() {
  bool sdPresent = SD.begin(SD_CS_PIN);
  sdWasAvailable = sdAvailable;
  sdAvailable = sdPresent;

  if (sdAvailable && !sdWasAvailable) {
    Serial.println("✅ SD card detected!");
    createNewLogFile();
  } else if (!sdAvailable && sdWasAvailable) {
    Serial.println("⚠️ SD card removed");
    currentLogFile = "";
  }
}

// ================================================================
bool syncNTPtoRTC() {
  if (WiFi.status() != WL_CONNECTED) return false;
  Serial.print("⏳ Syncing NTP to RTC...");
  unsigned long start = millis();
  while (!timeClient.update() && millis() - start < 10000) {
    delay(500);
    Serial.print(".");
  }

  if (!timeClient.isTimeSet()) {
    Serial.println("❌ NTP sync failed");
    return false;
  }

  unsigned long epoch = timeClient.getEpochTime();
  if (epoch < 1704067200UL) return false;

  if (rtcAvailable) {
    rtc.adjust(DateTime(epoch));
    Serial.println("✅ NTP->RTC synced");
    lastValidDateTime = DateTime(epoch);
    lastMillisTimestamp = millis();
  }
  return true;
}

// ================================================================
void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;

  Serial.print("Connecting to WiFi ");
  WiFi.disconnect(true);
  delay(200);
  WiFi.begin(ssid, password);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    Serial.print(".");
    delay(500);
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\n✅ WiFi connected");
    Serial.print("IP: "); Serial.println(WiFi.localIP());
    if (rtcAvailable) syncNTPtoRTC();
  } else {
    Serial.println("\n❌ WiFi failed");
  }
}

// ================================================================
void createNewLogFile() {
  String name = "/air_log.txt";
  int i = 1;
  while (SD.exists(name)) name = "/air_log_" + String(i++) + ".txt";
  currentLogFile = name;
  File f = SD.open(name, FILE_WRITE);
  if (f) {
    f.println("Date,Time,PM2.5,PM10,CO2,NO2,CO,Temp,Humid");
    f.close();
    Serial.println("📁 Log file: " + name);
  }
}

// ================================================================
void logDataToSD() {
  if (!sdAvailable || currentLogFile == "") return;
  File f = SD.open(currentLogFile, FILE_APPEND);
  if (!f) return;
  String ts = getTimestampString();
  f.printf("%s,%d,%d,%.2f,%.6f,%.2f,%.2f,%.2f\n",
           ts.c_str(), pm25, pm10, co2_ppm, no2_ppm, co_ppm, temperature, humidity);
  f.close();
  Serial.println("💾 SD logged: " + ts);
}

// ================================================================
void sendToFirebase() {
  if (WiFi.status() != WL_CONNECTED) return;
  String timestamp = getTimestampString();
  StaticJsonDocument<512> j;
  j["pm25"] = pm25;
  j["pm10"] = pm10;
  j["temperature"] = temperature;
  j["humidity"] = humidity;
  j["co2"] = co2_ppm;
  j["no2"] = no2_ppm;
  j["co"] = co_ppm;
  j["timestamp"] = timestamp;
  j["sd_available"] = sdAvailable;

  String payload;
  serializeJson(j, payload);
  HTTPClient h;
  String url = "https://" + String(firebaseHost) + "/sensor_data/live.json?auth=" + firebaseAuth;
  h.begin(url);
  h.addHeader("Content-Type", "application/json");
  int code = h.PUT(payload);
  h.end();
  Serial.printf("📡 Firebase: %d\n", code);
}

// ================================================================
void sendToThingSpeak() {
  if (WiFi.status() != WL_CONNECTED) return;
  HTTPClient h;
  String url = "https://" + String(thingspeakServer) + "/update?api_key=" + thingspeakApiKey +
               "&field1=" + String(pm25) + "&field2=" + String(pm10) +
               "&field3=" + String(co2_ppm) + "&field4=" + String(co_ppm) +
               "&field5=" + String(temperature) + "&field6=" + String(humidity) +
               "&field7=" + String(no2_ppm);
  h.begin(url);
  int code = h.GET();
  h.end();
  Serial.printf("🌍 ThingSpeak: %d\n", code);
}

// ================================================================
bool readSDS011(int* out_pm25, int* out_pm10) {
  unsigned long start = millis();
  while (sdsSerial.available() < 10 && millis() - start < 2000) delay(10);
  if (sdsSerial.available() >= 10 && sdsSerial.read() == 0xAA) {
    uint8_t buf[9];
    sdsSerial.readBytes(buf, 9);
    if (buf[0] == 0xC0 && buf[8] == 0xAB) {
      uint8_t chk = 0;
      for (int i = 1; i < 7; i++) chk += buf[i];
      if (chk == buf[7]) {
        *out_pm25 = (buf[2] * 256 + buf[1]) / 10;
        *out_pm10 = (buf[4] * 256 + buf[3]) / 10;
        return true;
      }
    }
  }
  *out_pm25 = -1; *out_pm10 = -1;
  while (sdsSerial.available()) sdsSerial.read();
  return false;
}

// ================================================================
void readAHT10(float* t, float* h) {
  Wire1.beginTransmission(AHT10_ADDR);
  Wire1.write(0xAC); Wire1.write(0x33); Wire1.write(0x00);
  if (Wire1.endTransmission() != 0) return;
  delay(80);
  Wire1.requestFrom(AHT10_ADDR, 6);
  if (Wire1.available() < 6) return;
  uint8_t d[6];
  for (int i = 0; i < 6; i++) d[i] = Wire1.read();
  uint32_t hum_raw = ((uint32_t)(d[1] << 16 | d[2] << 8 | d[3])) >> 4;
  uint32_t temp_raw = ((uint32_t)((d[3] & 0x0F) << 16 | d[4] << 8 | d[5]));
  *h = hum_raw * 100.0 / 1048576.0;
  *t = temp_raw * 200.0 / 1048576.0 - 50.0;
}

// ================================================================
float readMQ135_PPM() {
  int adc = analogRead(MQ135_PIN);
  float v = adc * 3.3 / 4095.0;
  float rs = (3.3 * MQ135_RL / v) - MQ135_RL;
  float ratio = rs / MQ135_R0;
  return MQ135_PARA_A * pow(ratio, MQ135_PARA_B);
}

// ================================================================
float readMQ7_PPM() {
  int adc = analogRead(MQ7_AO_PIN);
  float v = adc * 3.3 / 4095.0;
  float rs = (3.3 * MQ7_RL / v) - MQ7_RL;
  float ratio = rs / MQ7_R0;
  return MQ7_PARA_A * pow(ratio, MQ7_PARA_B);
}

// ================================================================
float readNO2_PPM() {
  int adc = analogRead(NO2_PIN);
  float v = (adc * MICS_VADC_REF) / MICS_ADC_RES;
  float rs = (MICS_VCC * MICS_RLOAD / v) - MICS_RLOAD;
  float ratio = rs / MICS_R0;
  return MICS_A_NO2 * pow(ratio, MICS_B_NO2);
}

// ================================================================
void printSensorData() {
  String ts = getTimestampString();
  Serial.println("\n==== Sensor Data @ " + ts + " ====");
  Serial.printf("PM2.5=%d µg/m³, PM10=%d µg/m³\n", pm25, pm10);
  Serial.printf("Temp=%.2f°C, Hum=%.2f%%\n", temperature, humidity);
  Serial.printf("CO2=%.2f ppm, NO2=%.6f ppm, CO=%.2f ppm\n", co2_ppm, no2_ppm, co_ppm);
  Serial.println("=====================================");
}
