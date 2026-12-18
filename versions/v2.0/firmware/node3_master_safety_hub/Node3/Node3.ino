// =============================================================================
// EVE 3D & ESP-NOW — v2.0: Node 3 (Master Gateway & Fire/Gas/Tamper Safety Hub)
// Board: ESP32 30-Pin DOIT DevKit V1
// Hardware on Node 3:
// - OLED #3 (I2C Wire): SDA=D21, SCL=D22 (Dedicated bus, 100kHz)
// - ITG/MPU (I2C Wire1): SDA=D25, SCL=D26 (Isolated secondary I2C, auto-detect)
// - MQ-2 Gas: AO=D34 (VIN 5V) | Flame: DO=D35 (3V3, Active-LOW)
// - RGB LED #3: R=D18, G=D19, B=D23 | Active Buzzer #3: D27
// - Built-in BOOT Button: D0 | Onboard RX LED: D2
// Controls:
// - Short Press BOOT: Cycle 8 OLED Pages (1/8..8/8)
// - Long Press BOOT (>1.2s): Re-calibrate MQ-2 Gas Baseline & Reset IMU
// =============================================================================

#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// Hardware Pin Definitions on Node 3 (Master)
#define BOOT_BTN_PIN    0
#define STATUS_LED_PIN  2
#define OLED_SDA_PIN    21
#define OLED_SCL_PIN    22
#define MPU_SDA_PIN     25
#define MPU_SCL_PIN     26
#define BUZZER_PIN      27
#define MQ2_PIN         34
#define FLAME_PIN       35
#define LED_R_PIN       18
#define LED_G_PIN       19
#define LED_B_PIN       23

// Safety Thresholds & Timing Constants
#define GAS_RISE_SENSITIVITY  600   // ADC rise above clean-air baseline
#define GAS_HYSTERESIS        150   // Margin to clear gas alert cleanly
#define MOTION_DELTA_THRESH   3500  // ITG/MPU shake sensitivity threshold
#define FLAME_ACTIVE_STATE    LOW   // Flame DO outputs LOW when fire detected
#define LONG_PRESS_MS         1200  // Hold BOOT > 1.2s to re-calibrate MQ-2
#define TOTAL_PAGES           8

// Lock OLED I2C bus at 100kHz
Adafruit_SSD1306 display(128, 64, &Wire, -1, 100000UL, 100000UL);
bool oled_ok = false;

// Unified ESP-NOW Packet Structure (52 bytes — identical across Node 1, 2, 3)
typedef struct struct_message {
  uint8_t node_id;        // 1 = Environment & Safety, 2 = Access & Interaction
  uint8_t event_type;     // 0 = Periodic Heartbeat, 1 = Priority Alert / Event
  float temperature;      // DHT11 Temperature (C) from Node 1
  float humidity;         // DHT11 Humidity (%) from Node 1
  int gas_level;          // MQ-2 Gas Level (Merged locally from Node 3)
  bool flame_detected;    // Flame Sensor (Merged locally from Node 3)
  int soil_moisture;      // Soil Moisture (%) from Node 1
  bool motion_tamper;     // ITG/MPU Vibration Alert (Merged locally from Node 3)
  bool fan_state;         // Cooling Fan Relay State from Node 1
  char rfid_uid[20];      // Scanned RFID UID / Command Tag from Node 2
  bool access_granted;    // Gate Access Result from Node 2
  float distance_cm;      // Ultrasonic Distance (cm) from Node 2
  bool door_open;         // IR Beam Status from Node 2
  bool touch_pressed;     // TTP223 EVE Voice Briefing Trigger from Node 2
  uint32_t ir_code;       // IR Remote Hex Code from Node 2
} struct_message;

// Thread-safe ESP-NOW RX buffers
portMUX_TYPE rxMux = portMUX_INITIALIZER_UNLOCKED;
struct_message node1RxBuf;
struct_message node2RxBuf;
volatile bool node1Pending = false;
volatile bool node2Pending = false;

struct_message node1Latest;
struct_message node2Latest;

uint32_t node1RxCount = 0;
uint32_t node2RxCount = 0;
unsigned long node1LastSeen = 0;
unsigned long node2LastSeen = 0;
unsigned long ledTurnOffAt = 0;
unsigned long alertBannerUntil = 0;
unsigned long node2AlertLedUntil = 0;
char latestAlertText[22] = "ALL SYSTEMS NOMINAL";

// Local Node 3 Sensor States (MQ-2, Flame, ITG/MPU)
int smoothedGas = 1500;
int gasBaseline = 1500;
int gasAlertThreshold = 2100;
bool gasAlarmActive = false;
bool localFlame = false;
bool localTamper = false;

bool mpu_ok = false;
bool isLegacyITG3200 = false;
uint8_t mpu_addr = 0x68;
uint8_t mpuWhoAmI = 0x00;
int16_t cur_x = 0, cur_y = 0, cur_z = 0;
int16_t prev_x = 0, prev_y = 0, prev_z = 0;
long last_delta = 0;
bool first_mpu_read = true;
unsigned long tamperHoldUntil = 0;
unsigned long lastMpuRetry = 0;

// UI & Timing State
int currentPage = 0;
bool lastBtnState = HIGH;
unsigned long btnPressStart = 0;
bool longPressHandled = false;
unsigned long lastOledRefresh = 0;
unsigned long lastLocalAlertSent = 0;
unsigned long lastStandaloneHeartbeat = 0;
unsigned long lastBuzzToggle = 0;
bool buzzState = false;

String masterMacStr = "";

// Set RGB #3 indicator LED
void setRGB(bool r, bool g, bool b) {
  digitalWrite(LED_R_PIN, r ? HIGH : LOW);
  digitalWrite(LED_G_PIN, g ? HIGH : LOW);
  digitalWrite(LED_B_PIN, b ? HIGH : LOW);
}

// Read hardware STA MAC address
String getMasterMacAddress() {
  uint8_t baseMac[6];
  esp_wifi_get_mac(WIFI_IF_STA, baseMac);
  char macBuf[18];
  snprintf(macBuf, sizeof(macBuf), "%02X:%02X:%02X:%02X:%02X:%02X",
           baseMac[0], baseMac[1], baseMac[2],
           baseMac[3], baseMac[4], baseMac[5]);
  return String(macBuf);
}

// Helper to read a single register from ITG/MPU on isolated Wire1
bool mpuReadReg8(uint8_t addr, uint8_t reg, uint8_t &val) {
  Wire1.beginTransmission(addr);
  Wire1.write(reg);
  if (Wire1.endTransmission(false) != 0) return false;
  if (Wire1.requestFrom(addr, (uint8_t)1, (uint8_t)true) < 1) return false;
  val = Wire1.read();
  return true;
}

// Auto-detect and wake ITG/MPU (MPU6050 / MPU6500 / MPU9250 / ITG3200) on Wire1
void wakeMPU() {
  uint8_t addrs[2] = {0x68, 0x69};
  for (int i = 0; i < 2; i++) {
    Wire1.beginTransmission(addrs[i]);
    if (Wire1.endTransmission() == 0) {
      mpu_addr = addrs[i];
      uint8_t reg75 = 0x00;
      uint8_t reg00 = 0x00;
      bool ok75 = mpuReadReg8(mpu_addr, 0x75, reg75);
      bool ok00 = mpuReadReg8(mpu_addr, 0x00, reg00);

      if (ok75 && reg75 != 0x00 && reg75 != 0xFF) {
        isLegacyITG3200 = false;
        mpuWhoAmI = reg75;
        Wire1.beginTransmission(mpu_addr);
        Wire1.write(0x6B);
        Wire1.write(0x00);
        Wire1.endTransmission(true);
      } else if (ok00 && ((reg00 & 0x7E) == 0x68)) {
        isLegacyITG3200 = true;
        mpuWhoAmI = reg00;
        Wire1.beginTransmission(mpu_addr);
        Wire1.write(0x3E);
        Wire1.write(0x00);
        Wire1.endTransmission(true);
      } else {
        isLegacyITG3200 = false;
        mpuWhoAmI = reg75;
        Wire1.beginTransmission(mpu_addr);
        Wire1.write(0x6B);
        Wire1.write(0x00);
        Wire1.endTransmission(true);
      }

      mpu_ok = true;
      first_mpu_read = true;
      return;
    }
  }
  mpu_ok = false;
}

// Read 3-axis delta from ITG/MPU on Wire1 to detect shake/tamper
bool readMPUMotion() {
  if (!mpu_ok) {
    if (millis() - lastMpuRetry > 1000) {
      lastMpuRetry = millis();
      wakeMPU();
    }
    if (!mpu_ok) return false;
  }

  uint8_t startReg = isLegacyITG3200 ? 0x1D : 0x3B;
  Wire1.beginTransmission(mpu_addr);
  Wire1.write(startReg);
  if (Wire1.endTransmission(false) != 0) {
    mpu_ok = false;
    return false;
  }

  uint8_t count = Wire1.requestFrom(mpu_addr, (uint8_t)6, (uint8_t)true);
  if (count < 6) {
    mpu_ok = false;
    return false;
  }

  cur_x = (Wire1.read() << 8) | Wire1.read();
  cur_y = (Wire1.read() << 8) | Wire1.read();
  cur_z = (Wire1.read() << 8) | Wire1.read();

  if (first_mpu_read) {
    prev_x = cur_x; prev_y = cur_y; prev_z = cur_z;
    first_mpu_read = false;
    return false;
  }

  last_delta = abs(cur_x - prev_x) + abs(cur_y - prev_y) + abs(cur_z - prev_z);
  prev_x = cur_x; prev_y = cur_y; prev_z = cur_z;

  if (last_delta > MOTION_DELTA_THRESH) {
    tamperHoldUntil = millis() + 3000;
  }
  return (millis() < tamperHoldUntil);
}

// Exponential moving average filter for MQ-2 gas sensor on D34
int readSmoothGas() {
  long sum = 0;
  for (int i = 0; i < 8; i++) {
    sum += analogRead(MQ2_PIN);
  }
  int currentRaw = sum / 8;
  smoothedGas = (smoothedGas * 7 + currentRaw * 3) / 10;
  return smoothedGas;
}

// Calibrate clean-air baseline for MQ-2 sensor
void calibrateGasBaseline() {
  long sum = 0;
  for (int i = 0; i < 20; i++) {
    sum += analogRead(MQ2_PIN);
    delay(5);
  }
  gasBaseline = sum / 20;
  smoothedGas = gasBaseline;
  gasAlertThreshold = constrain(gasBaseline + GAS_RISE_SENSITIVITY, 300, 3950);
  gasAlarmActive = false;
}

// Forward packet as single-line JSON over USB Serial to EVE on Ubuntu (called ONLY from loop)
void sendJsonToSerial(const struct_message &pkt) {
  Serial.print(F("{\"node_id\":"));
  Serial.print(pkt.node_id);
  Serial.print(F(",\"event_type\":"));
  Serial.print(pkt.event_type);
  Serial.print(F(",\"temp\":"));
  Serial.print(pkt.temperature, 1);
  Serial.print(F(",\"hum\":"));
  Serial.print(pkt.humidity, 1);
  Serial.print(F(",\"gas\":"));
  Serial.print(pkt.gas_level);
  Serial.print(F(",\"flame\":"));
  Serial.print(pkt.flame_detected ? "true" : "false");
  Serial.print(F(",\"soil\":"));
  Serial.print(pkt.soil_moisture);
  Serial.print(F(",\"tamper\":"));
  Serial.print(pkt.motion_tamper ? "true" : "false");
  Serial.print(F(",\"fan\":"));
  Serial.print(pkt.fan_state ? "true" : "false");
  Serial.print(F(",\"rfid\":\""));
  Serial.print(pkt.rfid_uid);
  Serial.print(F("\",\"access\":"));
  Serial.print(pkt.access_granted ? "true" : "false");
  Serial.print(F(",\"dist_cm\":"));
  Serial.print(pkt.distance_cm, 1);
  Serial.print(F(",\"door_open\":"));
  Serial.print(pkt.door_open ? "true" : "false");
  Serial.print(F(",\"touch\":"));
  Serial.print(pkt.touch_pressed ? "true" : "false");
  Serial.print(F(",\"ir_code\":"));
  Serial.print(pkt.ir_code);
  Serial.println(F("}"));
}

// Build merged Node 1 + Node 3 local safety telemetry packet for Ubuntu
struct_message buildMergedEnvPacket(uint8_t evtType) {
  struct_message merged = node1Latest;
  merged.node_id = 1;
  merged.event_type = evtType;
  merged.gas_level = smoothedGas;
  merged.flame_detected = localFlame;
  merged.motion_tamper = localTamper;
  strcpy(merged.rfid_uid, "NONE");
  return merged;
}

// Update alert banner text from Node 2 or Node 3/Node 1 alerts
void updateAlertBanner(const struct_message &pkt) {
  if (pkt.node_id == 1) {
    if (pkt.flame_detected) {
      strcpy(latestAlertText, "N3: FIRE DETECTED!");
      alertBannerUntil = millis() + 4000;
    } else if (gasAlarmActive) {
      strcpy(latestAlertText, "N3: HIGH GAS ALERT!");
      alertBannerUntil = millis() + 4000;
    } else if (pkt.motion_tamper) {
      strcpy(latestAlertText, "N3: SHAKE ALERT!");
      alertBannerUntil = millis() + 3500;
    } else if (pkt.temperature >= 26.0f && pkt.event_type == 1) {
      strcpy(latestAlertText, "N1: HIGH TEMP ALERT");
      alertBannerUntil = millis() + 3500;
    }
  } else if (pkt.node_id == 2 && pkt.event_type == 1) {
    if (strcmp(pkt.rfid_uid, "EVE-REPORT") == 0 || pkt.touch_pressed) {
      strcpy(latestAlertText, "N2: EVE AI BRIEFING");
      alertBannerUntil = millis() + 3500;
    } else if (strncmp(pkt.rfid_uid, "DENY:", 5) == 0) {
      strcpy(latestAlertText, "N2: ACCESS DENIED!");
      alertBannerUntil = millis() + 4000;
      node2AlertLedUntil = millis() + 3000;
    } else if (strcmp(pkt.rfid_uid, "IR-BREACH") == 0) {
      strcpy(latestAlertText, "N2: IR GATE BREACH!");
      alertBannerUntil = millis() + 4000;
      node2AlertLedUntil = millis() + 3000;
    } else if (strcmp(pkt.rfid_uid, "LOCKDOWN") == 0) {
      strcpy(latestAlertText, "N2: LOCKDOWN ACTIVE");
      alertBannerUntil = millis() + 4000;
      node2AlertLedUntil = millis() + 3000;
    } else if (pkt.access_granted) {
      strcpy(latestAlertText, "N2: WELCOME CREATOR");
      alertBannerUntil = millis() + 3500;
    }
  }
}

// Fast, thread-safe ESP-NOW Receive Callback (never calls Serial directly)
#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
void OnDataRecv(const esp_now_recv_info_t *recv_info, const uint8_t *incomingData, int len) {
#else
void OnDataRecv(const uint8_t *mac, const uint8_t *incomingData, int len) {
#endif
  if (len == sizeof(struct_message)) {
    struct_message tmp;
    memcpy(&tmp, incomingData, sizeof(tmp));

    portENTER_CRITICAL_ISR(&rxMux);
    if (tmp.node_id == 1) {
      memcpy(&node1RxBuf, &tmp, sizeof(struct_message));
      node1Pending = true;
    } else if (tmp.node_id == 2) {
      memcpy(&node2RxBuf, &tmp, sizeof(struct_message));
      node2Pending = true;
    }
    portEXIT_CRITICAL_ISR(&rxMux);
  }
}

// Startup Splash Screen on OLED #3
void showBootSplash() {
  if (!oled_ok) return;

  for (int step = 0; step <= 100; step += 25) {
    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE);

    // Top Yellow Zone (Y: 0..14)
    display.setTextSize(1);
    display.setCursor(10, 3);
    display.print(F("EVE AI NETWORK v2.0"));
    display.drawLine(0, 14, 127, 14, SSD1306_WHITE);

    // Bottom Blue Zone (Y: 18..63)
    display.drawRoundRect(0, 18, 128, 46, 4, SSD1306_WHITE);
    display.setTextSize(2);
    display.setCursor(16, 23);
    display.print(F("MASTER #3"));

    display.setTextSize(1);
    display.setCursor(8, 42);
    display.print(F("HUB & SAFETY UNIT"));

    display.drawRect(14, 53, 100, 6, SSD1306_WHITE);
    display.fillRect(14, 53, step, 6, SSD1306_WHITE);

    display.display();
    delay(240);
  }
  delay(180);
}

// Draw Page Header inside top Yellow Zone (Y: 0..14)
void drawHeader(const char* title, int pageNum) {
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(2, 3);
  display.print(title);

  display.setCursor(98, 3);
  display.print(F("["));
  display.print(pageNum);
  display.print(F("/"));
  display.print(TOTAL_PAGES);
  display.print(F("]"));

  display.drawLine(0, 14, 127, 14, SSD1306_WHITE);
}

// Draw horizontal progress bar
void drawBar(int x, int y, int w, int h, int pct) {
  pct = constrain(pct, 0, 100);
  display.drawRect(x, y, w, h, SSD1306_WHITE);
  int fillW = ((w - 4) * pct) / 100;
  if (fillW > 0) {
    display.fillRect(x + 2, y + 2, fillW, h - 4, SSD1306_WHITE);
  }
}

// Render OLED #3 pages (1/8..8/8)
void updateOLED() {
  if (!oled_ok) return;

  bool n1Online = (node1RxCount > 0 && (millis() - node1LastSeen < 8000));
  bool n2Online = (node2RxCount > 0 && (millis() - node2LastSeen < 8000));
  bool localDanger = (localFlame || gasAlarmActive || localTamper);

  display.clearDisplay();

  // ---------------- Page [1/8]: Master Network Overview ----------------
  if (currentPage == 0) {
    drawHeader("EVE MASTER HUB", 1);

    display.setTextSize(1);
    display.setCursor(0, 18);
    display.print(F("N1 ENV: "));
    display.print(n1Online ? F("ON (") : F("WAIT("));
    display.print(node1RxCount);
    display.print(F(")"));

    display.setCursor(0, 29);
    display.print(F("N2 ACC: "));
    display.print(n2Online ? F("ON (") : F("WAIT("));
    display.print(node2RxCount);
    display.print(F(")"));

    if (millis() < alertBannerUntil || localDanger) {
      display.fillRoundRect(0, 41, 128, 21, 3, SSD1306_WHITE);
      display.setTextColor(SSD1306_BLACK);
      display.setCursor(6, 48);
      display.print(latestAlertText);
      display.setTextColor(SSD1306_WHITE);
    } else {
      display.drawRoundRect(0, 41, 128, 21, 3, SSD1306_WHITE);
      display.setCursor(6, 48);
      display.print(F("EVE SERIAL: ACTIVE"));
    }
  }

  // ---------------- Page [2/8]: Dedicated MQ-2 Gas Sensor ----------------
  else if (currentPage == 1) {
    drawHeader("MQ2 GAS SENSOR", 2);

    display.setTextSize(2);
    display.setCursor(2, 20);
    display.print(smoothedGas);

    display.setTextSize(1);
    if (gasAlarmActive) {
      display.fillRoundRect(74, 19, 54, 18, 3, SSD1306_WHITE);
      display.setTextColor(SSD1306_BLACK);
      display.setCursor(83, 24);
      display.print(F("ALARM"));
      display.setTextColor(SSD1306_WHITE);
    } else {
      display.drawRoundRect(74, 19, 54, 18, 3, SSD1306_WHITE);
      display.setCursor(83, 24);
      display.print(F("NORMAL"));
    }

    int gasPct = map(constrain(smoothedGas, 0, 4095), 0, 4095, 0, 100);
    drawBar(0, 41, 128, 8, gasPct);

    display.setCursor(0, 54);
    display.print(F("BASE:"));
    display.print(gasBaseline);
    display.setCursor(68, 54);
    display.print(F("LIM:"));
    display.print(gasAlertThreshold);
  }

  // ---------------- Page [3/8]: Dedicated Flame Detector ----------------
  else if (currentPage == 2) {
    drawHeader("FLAME DETECTOR", 3);

    display.setTextSize(2);
    display.setCursor(2, 20);
    display.print(localFlame ? F("FIRE") : F("CLEAR"));

    display.setTextSize(1);
    if (localFlame) {
      display.fillRoundRect(0, 42, 128, 20, 3, SSD1306_WHITE);
      display.setTextColor(SSD1306_BLACK);
      display.setCursor(18, 48);
      display.print(F("FIRE DETECTED"));
      display.setTextColor(SSD1306_WHITE);
    } else {
      display.drawRoundRect(0, 42, 128, 20, 3, SSD1306_WHITE);
      display.setCursor(12, 48);
      display.print(F("IR SPECTRUM SAFE"));
    }
  }

  // ---------------- Page [4/8]: Dedicated ITG/MPU Motion ----------------
  else if (currentPage == 3) {
    drawHeader("ITG/MPU MOTION", 4);

    display.setTextSize(2);
    display.setCursor(2, 20);
    if (!mpu_ok) {
      display.print(F("IMU ERR"));
    } else if (localTamper) {
      display.print(F("SHAKE"));
    } else {
      display.print(F("STABLE"));
    }

    int vibPct = map(constrain(last_delta, 0, 6000), 0, 6000, 0, 100);
    drawBar(0, 41, 128, 8, vibPct);

    display.setTextSize(1);
    display.setCursor(0, 54);
    display.print(mpu_ok ? F("IMU:ONLINE") : F("IMU:CHECK"));
    display.setCursor(70, 54);
    display.print(F("MOV:"));
    display.print(last_delta);
  }

  // ---------------- Page [5/8]: Node 1 Live Mirror ----------------
  else if (currentPage == 4) {
    drawHeader("NODE-1 ENV LIVE", 5);

    display.setTextSize(1);
    display.setCursor(0, 19);
    display.print(F("TMP:"));
    display.print(node1Latest.temperature, 1);
    display.print(F("C  HUM:"));
    display.print(node1Latest.humidity, 0);
    display.print(F("%"));

    display.setCursor(0, 31);
    display.print(F("SOIL:"));
    display.print(node1Latest.soil_moisture);
    display.print(F("%"));
    display.setCursor(68, 31);
    display.print(node1Latest.soil_moisture > 30 ? F("MOIST") : F("DRY!"));

    display.setCursor(0, 43);
    display.print(F("FAN:"));
    display.print(node1Latest.fan_state ? F("ON") : F("OFF"));
    display.setCursor(68, 43);
    display.print(n1Online ? F("LINK:OK") : F("LINK:WAIT"));

    display.setCursor(0, 55);
    display.print(F("RX PKTS: "));
    display.print(node1RxCount);
  }

  // ---------------- Page [6/8]: Node 2 Live Mirror ----------------
  else if (currentPage == 5) {
    drawHeader("NODE-2 ACC LIVE", 6);

    display.setTextSize(1);
    display.setCursor(0, 19);
    display.print(F("TAG: "));
    display.print(node2Latest.rfid_uid);

    display.setCursor(0, 31);
    display.print(F("GATE:"));
    display.print(node2Latest.access_granted ? F("OPEN") : F("LOCK"));
    display.setCursor(68, 31);
    display.print(F("DST:"));
    display.print(node2Latest.distance_cm, 0);
    display.print(F("cm"));

    display.setCursor(0, 43);
    display.print(F("BEAM:"));
    display.print(node2Latest.door_open ? F("TRIG") : F("CLR"));
    display.setCursor(68, 43);
    display.print(F("EVE:"));
    display.print(node2Latest.touch_pressed ? F("CALL") : F("IDLE"));

    display.setCursor(0, 55);
    display.print(F("IR:0x"));
    display.print(node2Latest.ir_code, HEX);
  }

  // ---------------- Page [7/8]: Node 3 Local Safety Summary ----------------
  else if (currentPage == 6) {
    drawHeader("N3 SAFETY HUB", 7);

    display.setTextSize(1);
    display.setCursor(0, 19);
    display.print(F("GAS:"));
    display.print(smoothedGas);
    display.setCursor(66, 19);
    display.print(gasAlarmActive ? F("ALRT!") : F("LIM:"));
    if (!gasAlarmActive) display.print(gasAlertThreshold);

    display.setCursor(0, 31);
    display.print(F("FIRE: "));
    display.print(localFlame ? F("FIRE DETECTED!") : F("CLEAR"));

    display.setCursor(0, 43);
    display.print(F("IMU:"));
    if (!mpu_ok) {
      display.print(F("ERR"));
    } else {
      display.print(localTamper ? F("SHAKE") : F("OK"));
    }
    display.setCursor(66, 43);
    display.print(F("MOV:"));
    display.print(last_delta);

    display.drawLine(0, 52, 127, 52, SSD1306_WHITE);
    display.setCursor(0, 55);
    display.print(localDanger ? F("STATUS: DANGER!") : F("STATUS: SAFE"));
  }

  // ---------------- Page [8/8]: Master MAC, IMU ID & Event Log ----------------
  else if (currentPage == 7) {
    drawHeader("MASTER INFO", 8);

    display.setTextSize(1);
    display.setCursor(0, 19);
    display.print(F("MAC:"));
    display.print(masterMacStr);

    display.setCursor(0, 31);
    display.print(F("IMU:"));
    if (!mpu_ok) {
      display.print(F("NOT FOUND"));
    } else {
      display.print(isLegacyITG3200 ? F("ITG") : F("MPU"));
      display.print(F(" 0x"));
      display.print(mpuWhoAmI, HEX);
      display.print(F(" @0x"));
      display.print(mpu_addr, HEX);
    }

    display.drawRoundRect(0, 42, 128, 20, 3, SSD1306_WHITE);
    display.setCursor(4, 48);
    display.print(latestAlertText);
  }

  display.display();
}

// BOOT Button: Short press = next page | Long press (>1.2s) = recalibrate MQ-2 & IMU
void checkBootButton() {
  bool reading = digitalRead(BOOT_BTN_PIN);

  if (lastBtnState == HIGH && reading == LOW) {
    btnPressStart = millis();
    longPressHandled = false;
  }

  if (reading == LOW && !longPressHandled && (millis() - btnPressStart >= LONG_PRESS_MS)) {
    longPressHandled = true;
    calibrateGasBaseline();
    first_mpu_read = true;
    tamperHoldUntil = 0;
    strcpy(latestAlertText, "N3: SENSORS ZEROED");
    alertBannerUntil = millis() + 2500;
    digitalWrite(BUZZER_PIN, HIGH);
    delay(90);
    digitalWrite(BUZZER_PIN, LOW);
    updateOLED();
  }

  if (lastBtnState == LOW && reading == HIGH) {
    if (!longPressHandled && (millis() - btnPressStart > 40)) {
      currentPage = (currentPage + 1) % TOTAL_PAGES;
      updateOLED();
    }
  }

  lastBtnState = reading;
}

void setup() {
  Serial.begin(115200);
  delay(200);

  memset(&node1Latest, 0, sizeof(node1Latest));
  memset(&node2Latest, 0, sizeof(node2Latest));
  strcpy(node1Latest.rfid_uid, "NONE");
  strcpy(node2Latest.rfid_uid, "NONE");

  pinMode(BOOT_BTN_PIN, INPUT_PULLUP);
  pinMode(STATUS_LED_PIN, OUTPUT);
  pinMode(FLAME_PIN, INPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(LED_R_PIN, OUTPUT);
  pinMode(LED_G_PIN, OUTPUT);
  pinMode(LED_B_PIN, OUTPUT);

  digitalWrite(STATUS_LED_PIN, LOW);
  digitalWrite(BUZZER_PIN, LOW);
  setRGB(false, false, true);

  // Bus 0 (Wire): Dedicated OLED #3 on D21/D22
  Wire.begin(OLED_SDA_PIN, OLED_SCL_PIN, 100000UL);
  Wire.setTimeOut(50);
  if (display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    oled_ok = true;
  }

  // Bus 1 (Wire1): Isolated ITG/MPU on D25/D26
  Wire1.begin(MPU_SDA_PIN, MPU_SCL_PIN, 100000UL);
  Wire1.setTimeOut(50);
  wakeMPU();

  calibrateGasBaseline();
  showBootSplash();

  // Initialize Wi-Fi Station mode for ESP-NOW reception
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  masterMacStr = getMasterMacAddress();

  if (esp_now_init() == ESP_OK) {
    esp_now_register_recv_cb(OnDataRecv);
  }

  // Emit one clean JSON boot status line with detected IMU info
  Serial.print(F("{\"node_id\":3,\"event\":\"boot\",\"mac\":\""));
  Serial.print(masterMacStr);
  Serial.print(F("\",\"imu_ok\":"));
  Serial.print(mpu_ok ? "true" : "false");
  Serial.print(F(",\"imu_type\":\""));
  Serial.print(!mpu_ok ? "NONE" : (isLegacyITG3200 ? "ITG3200" : "MPU"));
  Serial.print(F("\",\"imu_id\":\"0x"));
  Serial.print(mpuWhoAmI, HEX);
  Serial.print(F("\",\"gas_lim\":"));
  Serial.print(gasAlertThreshold);
  Serial.println(F("}"));

  updateOLED();
}

void loop() {
  checkBootButton();
  bool needOledUpdate = false;

  // 1) Read local Node 3 safety sensors (MQ-2, Flame, ITG/MPU)
  readSmoothGas();
  if (smoothedGas >= gasAlertThreshold) {
    gasAlarmActive = true;
  } else if (smoothedGas < (gasAlertThreshold - GAS_HYSTERESIS)) {
    gasAlarmActive = false;
  }

  bool prevFlame = localFlame;
  localFlame = (digitalRead(FLAME_PIN) == FLAME_ACTIVE_STATE);

  bool prevTamper = localTamper;
  localTamper = readMPUMotion();

  bool localEmergency = (localFlame || gasAlarmActive || localTamper);

  // 2) Safely process incoming ESP-NOW packets from Node 1 & Node 2
  bool hasN1 = false;
  bool hasN2 = false;
  struct_message n1Copy;
  struct_message n2Copy;

  portENTER_CRITICAL(&rxMux);
  if (node1Pending) {
    memcpy(&n1Copy, &node1RxBuf, sizeof(struct_message));
    node1Pending = false;
    hasN1 = true;
  }
  if (node2Pending) {
    memcpy(&n2Copy, &node2RxBuf, sizeof(struct_message));
    node2Pending = false;
    hasN2 = true;
  }
  portEXIT_CRITICAL(&rxMux);

  if (hasN1) {
    memcpy(&node1Latest, &n1Copy, sizeof(struct_message));
    node1RxCount++;
    node1LastSeen = millis();

    // Merge Node 3 local gas/flame/tamper into Node 1 JSON stream
    uint8_t evt = (localEmergency || n1Copy.event_type == 1) ? 1 : 0;
    struct_message merged = buildMergedEnvPacket(evt);
    updateAlertBanner(merged);
    sendJsonToSerial(merged);

    digitalWrite(STATUS_LED_PIN, HIGH);
    ledTurnOffAt = millis() + 40;
    needOledUpdate = true;
  }

  if (hasN2) {
    memcpy(&node2Latest, &n2Copy, sizeof(struct_message));
    node2RxCount++;
    node2LastSeen = millis();

    updateAlertBanner(n2Copy);
    sendJsonToSerial(n2Copy);

    digitalWrite(STATUS_LED_PIN, HIGH);
    ledTurnOffAt = millis() + 40;
    needOledUpdate = true;
  }

  // 3) Local Emergency Handling (Immediate JSON + Red LED + Pulsed Buzzer)
  if (localEmergency) {
    setRGB(true, false, false);

    // Non-blocking buzzer pulse (120ms ON / 120ms OFF)
    if (millis() - lastBuzzToggle > 120) {
      lastBuzzToggle = millis();
      buzzState = !buzzState;
      digitalWrite(BUZZER_PIN, buzzState ? HIGH : LOW);
    }

    if (localFlame != prevFlame || localTamper != prevTamper || (millis() - lastLocalAlertSent > 800)) {
      lastLocalAlertSent = millis();
      struct_message alertPkt = buildMergedEnvPacket(1);
      updateAlertBanner(alertPkt);
      sendJsonToSerial(alertPkt);
      needOledUpdate = true;
    }
  } else {
    buzzState = false;
    digitalWrite(BUZZER_PIN, LOW);

    if (millis() < node2AlertLedUntil) {
      setRGB(true, false, true);   // Purple LED briefly on Node 2 security alert
    } else {
      setRGB(false, true, false);  // Green LED = All Safe
    }

    // If Node 1 is offline, still stream Node 3 local sensors every 1.5s
    if ((millis() - node1LastSeen > 2500) && (millis() - lastStandaloneHeartbeat > 1500)) {
      lastStandaloneHeartbeat = millis();
      struct_message hb = buildMergedEnvPacket(0);
      sendJsonToSerial(hb);
    }
  }

  // Turn off onboard RX LED flash
  if (ledTurnOffAt > 0 && millis() > ledTurnOffAt) {
    ledTurnOffAt = 0;
    digitalWrite(STATUS_LED_PIN, LOW);
  }

  // Refresh OLED faster on local sensor pages (2, 3, 4, 7)
  unsigned long refreshInterval = (currentPage == 1 || currentPage == 2 || currentPage == 3 || currentPage == 6) ? 250 : 1000;
  if (needOledUpdate || localFlame != prevFlame || localTamper != prevTamper ||
      (millis() - lastOledRefresh > refreshInterval)) {
    lastOledRefresh = millis();
    updateOLED();
  }

  delay(20);
}