// =============================================================================
// EVE 3D & ESP-NOW — Phase 2: Node 1 (Environment & Safety Unit)
// Board: ESP32 30-Pin DOIT DevKit V1
// Features:
// - Boot Splash Screen ("EVE AI NETWORK v1.0 - NODE #1")
// - 6 Telemetry Pages via built-in BOOT button (5 individual sensors + 1 Summary)
// - Non-blocking anti-hang DHT11 driver on GPIO 4 (with official library backup)
// - Active-LOW Relay control with 31.0C threshold & 4-second anti-chatter hold
// =============================================================================

#include <WiFi.h>
#include <esp_now.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <DHT.h>

// Copy eve_config.example.h to eve_config.h and fill in local values.
#if __has_include("eve_config.h")
#include "eve_config.h"
#else
#define EVE_MASTER_MAC {0x00,0x00,0x00,0x00,0x00,0x00}
#endif

#define THIS_NODE_ID 1

// Hardware Pin Definitions
#define BOOT_BTN_PIN    0
#define DHTPIN          4
#define DHTTYPE         DHT11
#define SOIL_PIN        32
#define MQ2_PIN         34
#define FLAME_PIN       35
#define RELAY_FAN_PIN   26
#define BUZZER_PIN      25
#define LED_R_PIN       18
#define LED_G_PIN       19
#define LED_B_PIN       23

// Safety Thresholds & Timing Constants
#define TEMP_FAN_THRESHOLD    31.0  // Fan turns ON automatically at 31.0 C
#define GAS_RISE_SENSITIVITY  600   // ADC rise above baseline to trigger gas alarm
#define GAS_HYSTERESIS        150   // Hysteresis margin to prevent rapid relay clicking
#define FAN_MIN_HOLD_MS       4000  // Minimum fan run duration (4 seconds)
#define MOTION_DELTA_THRESH   3500  // MPU6050 motion sensitivity threshold
#define FLAME_ACTIVE_STATE    LOW   // Flame sensor outputs LOW when fire is detected
#define TOTAL_PAGES           6     // 5 sensor pages + 1 summary page

// Relay Polarity (Active-LOW: LOW = ON, HIGH = OFF)
#define RELAY_ON              LOW
#define RELAY_OFF             HIGH

// Lock I2C bus clock at 100kHz to prevent OLED corruption
Adafruit_SSD1306 display(128, 64, &Wire, -1, 100000UL, 100000UL);
DHT dht(DHTPIN, DHTTYPE);
portMUX_TYPE dhtMux = portMUX_INITIALIZER_UNLOCKED;

bool oled_ok = false;
bool mpu_ok = false;
bool dht_ok = false;
uint8_t mpu_addr = 0x68;

int16_t cur_ax = 0, cur_ay = 0, cur_az = 0;
int16_t prev_ax = 0, prev_ay = 0, prev_az = 0;
long last_delta = 0;
bool first_mpu_read = true;
unsigned long tamperHoldUntil = 0;

int smoothedGas = 1500;
int gasBaseline = 1500;
int gasAlertThreshold = 2100;
unsigned long fanHoldUntil = 0;

int currentPage = 0;
bool lastBtnState = HIGH;
unsigned long btnPressStart = 0;
bool longPressHandled = false;

// Master Gateway (Node 3) MAC Address
uint8_t masterAddress[] = EVE_MASTER_MAC;

// Unified ESP-NOW Telemetry Packet Structure (must match Master & Node 2)
typedef struct struct_message {
  uint8_t node_id;
  uint8_t event_type;
  float temperature;
  float humidity;
  int gas_level;
  bool flame_detected;
  int soil_moisture;
  bool motion_tamper;
  bool fan_state;
  char rfid_uid[20];
  bool access_granted;
  float distance_cm;
  bool door_open;
  bool touch_pressed;
  uint32_t ir_code;
} struct_message;

struct_message myData;
esp_now_peer_info_t peerInfo;

unsigned long lastHeartbeat = 0;
unsigned long lastAlertSent = 0;
unsigned long lastFastOledUpdate = 0;
float lastTemp = 25.0;
float lastHum = 50.0;
int rawSoil = 4095;

// Set Relay state safely
void setRelayState(bool active) {
  pinMode(RELAY_FAN_PIN, OUTPUT);
  digitalWrite(RELAY_FAN_PIN, active ? RELAY_ON : RELAY_OFF);
}

// Set RGB status indicator LED
void setRGB(bool r, bool g, bool b) {
  digitalWrite(LED_R_PIN, r ? HIGH : LOW);
  digitalWrite(LED_G_PIN, g ? HIGH : LOW);
  digitalWrite(LED_B_PIN, b ? HIGH : LOW);
}

// Wait for a pin to reach a target state within timeoutUs microseconds
int waitPinState(uint8_t pin, uint8_t state, uint32_t timeoutUs) {
  uint32_t start = micros();
  while (digitalRead(pin) != state) {
    if ((micros() - start) > timeoutUs) return -1;
  }
  return (int)(micros() - start);
}

// Fast, non-hanging hardware reader for DHT11 on GPIO 4
bool readDHT11Fast(uint8_t pin, float &outTemp, float &outHum) {
  uint8_t data[5] = {0, 0, 0, 0, 0};

  // Pull line LOW for 18ms to request data from DHT11
  pinMode(pin, OUTPUT);
  digitalWrite(pin, LOW);
  delay(18);

  portENTER_CRITICAL(&dhtMux);
  digitalWrite(pin, HIGH);
  delayMicroseconds(30);
  pinMode(pin, INPUT_PULLUP);

  if (waitPinState(pin, LOW, 100) < 0) { portEXIT_CRITICAL(&dhtMux); return false; }
  if (waitPinState(pin, HIGH, 100) < 0) { portEXIT_CRITICAL(&dhtMux); return false; }
  if (waitPinState(pin, LOW, 100) < 0) { portEXIT_CRITICAL(&dhtMux); return false; }

  for (int i = 0; i < 40; i++) {
    if (waitPinState(pin, HIGH, 90) < 0) { portEXIT_CRITICAL(&dhtMux); return false; }
    uint32_t tHigh = micros();
    if (waitPinState(pin, LOW, 100) < 0) { portEXIT_CRITICAL(&dhtMux); return false; }
    uint32_t highDur = micros() - tHigh;

    data[i / 8] <<= 1;
    if (highDur > 40) {
      data[i / 8] |= 1;
    }
  }
  portEXIT_CRITICAL(&dhtMux);

  // Keep line pulled HIGH after transaction so DHT11 state machine never hangs
  pinMode(pin, INPUT_PULLUP);

  uint8_t sum = (data[0] + data[1] + data[2] + data[3]) & 0xFF;
  if (sum == data[4] && data[0] >= 10 && data[0] <= 95 && data[2] >= 5 && data[2] <= 55) {
    outHum = (float)data[0];
    outTemp = (float)data[2] + (data[3] < 10 ? data[3] * 0.1f : 0.0f);
    return true;
  }
  return false;
}

// Update temperature & humidity without blocking or freezing
void updateClimateReadings() {
  float t = 0, h = 0;

  // Primary: fast microsecond pulse reader on D4
  if (readDHT11Fast(DHTPIN, t, h)) {
    lastTemp = t;
    lastHum = h;
    dht_ok = true;
    return;
  }

  // Fallback: standard DHT library read (force = true)
  t = dht.readTemperature(false, true);
  h = dht.readHumidity(true);
  pinMode(DHTPIN, INPUT_PULLUP);
  if (!isnan(t) && !isnan(h) && t >= 5.0f && t <= 55.0f) {
    lastTemp = t;
    lastHum = h;
    dht_ok = true;
  }
}

// Exponential moving average filter for MQ-2 gas sensor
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
}

// Wake up MPU6050 accelerometer over I2C
void wakeMPU() {
  uint8_t addrs[2] = {0x68, 0x69};
  for (int i = 0; i < 2; i++) {
    Wire.beginTransmission(addrs[i]);
    if (Wire.endTransmission() == 0) {
      mpu_addr = addrs[i];
      Wire.beginTransmission(mpu_addr);
      Wire.write(0x6B);
      Wire.write(0x00);
      Wire.endTransmission(true);
      mpu_ok = true;
      return;
    }
  }
  mpu_ok = false;
}

// Read 3-axis acceleration delta to detect motion/vibration
bool readMPUMotion() {
  wakeMPU();
  if (!mpu_ok) return false;

  Wire.beginTransmission(mpu_addr);
  Wire.write(0x3B);
  if (Wire.endTransmission(false) != 0) {
    mpu_ok = false;
    return false;
  }

  uint8_t count = Wire.requestFrom(mpu_addr, (uint8_t)6, (uint8_t)true);
  if (count < 6) {
    mpu_ok = false;
    return false;
  }

  cur_ax = (Wire.read() << 8) | Wire.read();
  cur_ay = (Wire.read() << 8) | Wire.read();
  cur_az = (Wire.read() << 8) | Wire.read();

  if (first_mpu_read) {
    prev_ax = cur_ax; prev_ay = cur_ay; prev_az = cur_az;
    first_mpu_read = false;
    return false;
  }

  last_delta = abs(cur_ax - prev_ax) + abs(cur_ay - prev_ay) + abs(cur_az - prev_az);
  prev_ax = cur_ax; prev_ay = cur_ay; prev_az = cur_az;

  if (last_delta > MOTION_DELTA_THRESH) {
    tamperHoldUntil = millis() + 3000;
  }
  return (millis() < tamperHoldUntil);
}

// Render startup splash screen for EVE Node 1
void showBootSplash() {
  if (!oled_ok) return;

  setRelayState(false);

  for (int step = 0; step <= 100; step += 25) {
    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE);

    // Top Yellow Zone (Y: 0..14)
    display.setTextSize(1);
    display.setCursor(10, 3);
    display.print(F("EVE AI NETWORK v1.0"));
    display.drawLine(0, 14, 127, 14, SSD1306_WHITE);

    // Bottom Blue Zone (Y: 18..63)
    display.drawRoundRect(0, 18, 128, 46, 4, SSD1306_WHITE);
    display.setTextSize(2);
    display.setCursor(22, 23);
    display.print(F("NODE #1"));

    display.setTextSize(1);
    display.setCursor(14, 42);
    display.print(F("ENV & SAFETY UNIT"));

    display.drawRect(14, 53, 100, 6, SSD1306_WHITE);
    display.fillRect(14, 53, step, 6, SSD1306_WHITE);

    display.display();
    delay(280);
  }
  delay(250);
}

// Draw page header strictly inside the top Yellow Zone (Y: 0..14)
void drawHeader(const char* title, int pageNum) {
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(2, 3);
  display.print(title);

  display.setCursor(98, 3);
  display.print(F("["));
  display.print(pageNum);
  display.print(F("/6]"));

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

// Render current telemetry page on OLED display
void updateOLED() {
  if (!oled_ok) return;

  display.clearDisplay();

  // ---------------- Page [1/6]: Climate Sensor (DHT11) ----------------
  if (currentPage == 0) {
    drawHeader("DHT11 CLIMATE", 1);

    display.setTextSize(2);
    display.setCursor(2, 20);
    display.print(myData.temperature, 1);
    display.print(F("C"));

    display.setTextSize(1);
    display.drawRoundRect(82, 19, 46, 18, 3, SSD1306_WHITE);
    display.setCursor(88, 24);
    display.print(F("H:"));
    display.print(myData.humidity, 0);
    display.print(F("%"));

    int tempPct = map((long)(myData.temperature * 10), 150, 450, 0, 100);
    drawBar(0, 41, 128, 8, tempPct);

    display.setCursor(0, 54);
    display.print(F("LIM:31C"));
    display.setCursor(68, 54);
    display.print(F("FAN:"));
    display.print(myData.fan_state ? F("ON") : F("OFF"));
  }

  // ---------------- Page [2/6]: Motion & Seismic Sensor (MPU6050) ----------------
  else if (currentPage == 1) {
    drawHeader("MPU6050 MOTION", 2);

    display.setTextSize(2);
    display.setCursor(2, 20);
    if (!mpu_ok) {
      display.print(F("IMU ERR"));
    } else if (myData.motion_tamper) {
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

  // ---------------- Page [3/6]: Soil Moisture Sensor ----------------
  else if (currentPage == 2) {
    drawHeader("SOIL MOISTURE", 3);

    display.setTextSize(2);
    display.setCursor(2, 20);
    display.print(myData.soil_moisture);
    display.print(F(" %"));

    display.setTextSize(1);
    display.drawRoundRect(76, 19, 52, 18, 3, SSD1306_WHITE);
    display.setCursor(84, 24);
    display.print(myData.soil_moisture > 30 ? F("MOIST") : F("DRY"));

    drawBar(0, 41, 128, 8, myData.soil_moisture);

    display.setCursor(0, 54);
    if (myData.soil_moisture <= 30) {
      display.print(F("NEEDS WATER NOW"));
    } else {
      display.print(F("IRRIGATION OK"));
    }
  }

  // ---------------- Page [4/6]: Flame Detector ----------------
  else if (currentPage == 3) {
    drawHeader("FLAME DETECTOR", 4);

    display.setTextSize(2);
    display.setCursor(2, 20);
    if (myData.flame_detected) {
      display.print(F("FIRE"));
    } else {
      display.print(F("CLEAR"));
    }

    display.setTextSize(1);
    if (myData.flame_detected) {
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

  // ---------------- Page [5/6]: Gas & Exhaust Fan ----------------
  else if (currentPage == 4) {
    drawHeader("MQ2 GAS & FAN", 5);

    display.setTextSize(2);
    display.setCursor(2, 20);
    display.print(myData.gas_level);

    display.setTextSize(1);
    if (myData.gas_level >= gasAlertThreshold) {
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

    int gasPct = map(constrain(myData.gas_level, 0, 4095), 0, 4095, 0, 100);
    drawBar(0, 41, 128, 8, gasPct);

    display.setCursor(0, 54);
    display.print(F("LIM:"));
    display.print(gasAlertThreshold);
    display.setCursor(68, 54);
    display.print(F("FAN:"));
    display.print(myData.fan_state ? F("ON") : F("OFF"));
  }

  // ---------------- Page [6/6]: Full System Summary ----------------
  else if (currentPage == 5) {
    drawHeader("NODE-1 SUMMARY", 6);

    display.setTextSize(1);
    // Row 1 (Y = 20): Temp & Humidity
    display.setCursor(0, 20);
    display.print(F("T:"));
    display.print(myData.temperature, 1);
    display.print(F("C"));
    display.setCursor(66, 20);
    display.print(F("H:"));
    display.print(myData.humidity, 0);
    display.print(F("%"));

    // Row 2 (Y = 31): Gas & Soil
    display.setCursor(0, 31);
    display.print(F("GAS:"));
    display.print(myData.gas_level);
    display.setCursor(66, 31);
    display.print(F("SOIL:"));
    display.print(myData.soil_moisture);
    display.print(F("%"));

    // Row 3 (Y = 42): Fire & Motion
    display.setCursor(0, 42);
    display.print(F("FIRE:"));
    display.print(myData.flame_detected ? F("YES") : F("NO"));
    display.setCursor(66, 42);
    display.print(F("MOT:"));
    display.print(myData.motion_tamper ? F("SHAKE") : F("OK"));

    // Row 4 (Y = 54): Overall Status & Fan
    display.drawLine(0, 51, 127, 51, SSD1306_WHITE);
    display.setCursor(0, 55);
    bool anyAlert = (myData.flame_detected || myData.gas_level >= gasAlertThreshold || myData.motion_tamper);
    display.print(anyAlert ? F("ST:ALERT") : F("ST:SAFE"));
    display.setCursor(66, 55);
    display.print(F("FAN:"));
    display.print(myData.fan_state ? F("ON") : F("OFF"));
  }

  display.display();
}

// Handle BOOT button short press (page switch) and long press (gas zero + fan test)
void checkBootButton() {
  bool reading = digitalRead(BOOT_BTN_PIN);

  if (lastBtnState == HIGH && reading == LOW) {
    btnPressStart = millis();
    longPressHandled = false;
  }

  // Long press (1.2s): re-calibrate gas baseline and test fan for 3 seconds
  if (reading == LOW && !longPressHandled && (millis() - btnPressStart > 1200)) {
    longPressHandled = true;
    calibrateGasBaseline();
    fanHoldUntil = millis() + 3000;
    digitalWrite(BUZZER_PIN, HIGH);
    delay(100);
    digitalWrite(BUZZER_PIN, LOW);
    updateOLED();
  }

  // Short press: cycle through pages 1/6 to 6/6
  if (lastBtnState == LOW && reading == HIGH) {
    if (!longPressHandled && (millis() - btnPressStart > 40)) {
      currentPage = (currentPage + 1) % TOTAL_PAGES;
      updateOLED();
    }
  }

  lastBtnState = reading;
}

// Transmit telemetry packet to Master Gateway via ESP-NOW
void sendPacket(uint8_t evtType) {
  myData.node_id = THIS_NODE_ID;
  myData.event_type = evtType;
  strcpy(myData.rfid_uid, "NONE");
  esp_now_send(masterAddress, (uint8_t *) &myData, sizeof(myData));
}

void setup() {
  setRelayState(false);
  Serial.begin(115200);
  delay(200);

  pinMode(BOOT_BTN_PIN, INPUT_PULLUP);
  pinMode(FLAME_PIN, INPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(LED_R_PIN, OUTPUT);
  pinMode(LED_G_PIN, OUTPUT);
  pinMode(LED_B_PIN, OUTPUT);

  digitalWrite(BUZZER_PIN, LOW);
  setRGB(false, false, true);

  Wire.begin(21, 22, 100000UL);
  if (display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    oled_ok = true;
  }

  dht.begin();
  pinMode(DHTPIN, INPUT_PULLUP);

  wakeMPU();
  calibrateGasBaseline();
  updateClimateReadings();

  showBootSplash();

  myData.temperature = lastTemp;
  myData.humidity = lastHum;

  WiFi.mode(WIFI_STA);
  if (esp_now_init() == ESP_OK) {
    memset(&peerInfo, 0, sizeof(peerInfo));
    memcpy(peerInfo.peer_addr, masterAddress, 6);
    peerInfo.channel = 0;
    peerInfo.encrypt = false;
    esp_now_add_peer(&peerInfo);
  }

  updateOLED();
}

void loop() {
  checkBootButton();

  // Read analog and digital sensors
  myData.gas_level = readSmoothGas();

  rawSoil = analogRead(SOIL_PIN);
  myData.soil_moisture = map(constrain(rawSoil, 1200, 4095), 4095, 1200, 0, 100);

  bool prevFlame = myData.flame_detected;
  myData.flame_detected = (digitalRead(FLAME_PIN) == FLAME_ACTIVE_STATE);

  bool prevTamper = myData.motion_tamper;
  myData.motion_tamper = readMPUMotion();

  // Read DHT11 every 1.5 seconds and refresh screen immediately if changed
  static unsigned long lastDhtRead = 0;
  if (millis() - lastDhtRead > 1500) {
    lastDhtRead = millis();
    float prevT = lastTemp;
    float prevH = lastHum;
    updateClimateReadings();
    myData.temperature = lastTemp;
    myData.humidity = lastHum;
    if ((lastTemp != prevT || lastHum != prevH) && (currentPage == 0 || currentPage == 5)) {
      updateOLED();
    }
  }
  myData.temperature = lastTemp;
  myData.humidity = lastHum;

  // Automatic Fan Relay control with anti-chatter hold timer
  bool prevFan = myData.fan_state;
  if (myData.temperature >= TEMP_FAN_THRESHOLD || myData.gas_level >= gasAlertThreshold) {
    fanHoldUntil = millis() + FAN_MIN_HOLD_MS;
  }

  if (millis() < fanHoldUntil) {
    myData.fan_state = true;
  } else if (myData.temperature < (TEMP_FAN_THRESHOLD - 0.8) &&
             myData.gas_level < (gasAlertThreshold - GAS_HYSTERESIS)) {
    myData.fan_state = false;
  }

  setRelayState(myData.fan_state);

  // Instant screen refresh on state change or active dynamic pages
  if (myData.flame_detected != prevFlame ||
      myData.motion_tamper != prevTamper ||
      myData.fan_state != prevFan ||
      ((currentPage == 1 || currentPage == 4 || currentPage == 5) && millis() - lastFastOledUpdate > 200)) {
    lastFastOledUpdate = millis();
    updateOLED();
  }

  // Emergency alert handling (Buzzer + Red LED + Immediate ESP-NOW packet)
  bool isEmergency = (myData.flame_detected ||
                      myData.gas_level >= gasAlertThreshold ||
                      myData.motion_tamper);

  if (isEmergency) {
    setRGB(true, false, false);
    digitalWrite(BUZZER_PIN, HIGH);
    delay(45);
    digitalWrite(BUZZER_PIN, LOW);

    if (millis() - lastAlertSent > 800) {
      lastAlertSent = millis();
      sendPacket(1);
      updateOLED();
    }
  } else {
    setRGB(false, true, false);
    digitalWrite(BUZZER_PIN, LOW);
  }

  // Periodic heartbeat transmission every 1.5 seconds
  if (millis() - lastHeartbeat > 1500) {
    lastHeartbeat = millis();
    sendPacket(isEmergency ? 1 : 0);
    updateOLED();
  }

  delay(25);
}