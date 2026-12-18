// =============================================================================
// EVE 3D & ESP-NOW — v2.0: Node 1 (Climate, Soil & Cooling Unit)
// Board: ESP32 30-Pin DOIT DevKit V1
// Hardware:
// - OLED #1 (I2C Wire): SDA=D21, SCL=D22 (Dedicated bus, no other I2C device)
// - DHT11: DATA=D4 | Soil Moisture: AO=D32 (3V3)
// - Active-LOW Relay + 5V Fan: IN=D26 (VIN 5V, Open-Drain High-Z OFF fix)
// - Active Buzzer: D25 | RGB LED: R=D18, G=D19, B=D23 | BOOT Button: D0
// Controls:
// - Short Press BOOT: Cycle 4 OLED Pages
// - Long Press BOOT (>1.0s): Toggle Manual Fan Override (ON / AUTO)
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
#define RELAY_FAN_PIN   26
#define BUZZER_PIN      25
#define LED_R_PIN       18
#define LED_G_PIN       19
#define LED_B_PIN       23

// Thresholds & Timing Constants
#define TEMP_FAN_THRESHOLD    26.0  // Fan turns ON automatically at 26.0 C (Winter)
#define TEMP_HYSTERESIS       0.8   // Turns OFF below 25.2 C (in AUTO mode)
#define FAN_MIN_HOLD_MS       4000  // Minimum auto fan run duration (4 seconds)
#define LONG_PRESS_MS         1000  // Hold BOOT > 1 second to toggle Fan
#define TOTAL_PAGES           4     // DHT11, Soil, Fan Control, Summary

// Relay Polarity (Active-LOW: LOW = ON, High-Z INPUT = OFF)
#define RELAY_ON              LOW

// Lock I2C bus clock at 100kHz to prevent OLED corruption
Adafruit_SSD1306 display(128, 64, &Wire, -1, 100000UL, 100000UL);
DHT dht(DHTPIN, DHTTYPE);
portMUX_TYPE dhtMux = portMUX_INITIALIZER_UNLOCKED;

bool oled_ok = false;
bool dht_ok = false;

bool autoFanState = false;
bool manualFanOverride = false;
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
unsigned long lastOverheatBeep = 0;
unsigned long lastFastOledUpdate = 0;

float lastTemp = 20.0;
float lastHum = 50.0;
int smoothedSoilRaw = 4095;

// Set Relay state safely (Open-Drain style: LOW = ON, High-Z INPUT = OFF)
void setRelayState(bool active) {
  if (active) {
    pinMode(RELAY_FAN_PIN, OUTPUT);
    digitalWrite(RELAY_FAN_PIN, RELAY_ON); // Pulls optocoupler ON
  } else {
    pinMode(RELAY_FAN_PIN, INPUT);         // High-Z stops 5V-to-3.3V leak -> Relay OFF
  }
}

// Set RGB status indicator LED
void setRGB(bool r, bool g, bool b) {
  digitalWrite(LED_R_PIN, r ? HIGH : LOW);
  digitalWrite(LED_G_PIN, g ? HIGH : LOW);
  digitalWrite(LED_B_PIN, b ? HIGH : LOW);
}

// Quick buzzer feedback helper
void beepFeedback(int count, int onMs) {
  for (int i = 0; i < count; i++) {
    digitalWrite(BUZZER_PIN, HIGH);
    delay(onMs);
    digitalWrite(BUZZER_PIN, LOW);
    if (i < count - 1) delay(60);
  }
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

  pinMode(pin, OUTPUT);
  digitalWrite(pin, LOW);
  delay(18);

  portENTER_CRITICAL(&dhtMux);
  digitalWrite(pin, HIGH);
  delayMicroseconds(30);
  pinMode(pin, INPUT_PULLUP);

  if (waitPinState(pin, LOW, 100) < 0)  { portEXIT_CRITICAL(&dhtMux); return false; }
  if (waitPinState(pin, HIGH, 100) < 0) { portEXIT_CRITICAL(&dhtMux); return false; }
  if (waitPinState(pin, LOW, 100) < 0)  { portEXIT_CRITICAL(&dhtMux); return false; }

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

  // Keep line pulled HIGH after transaction so DHT11 never hangs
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

  if (readDHT11Fast(DHTPIN, t, h)) {
    lastTemp = t;
    lastHum = h;
    dht_ok = true;
    return;
  }

  t = dht.readTemperature(false, true);
  h = dht.readHumidity(true);
  pinMode(DHTPIN, INPUT_PULLUP);
  if (!isnan(t) && !isnan(h) && t >= 5.0f && t <= 55.0f) {
    lastTemp = t;
    lastHum = h;
    dht_ok = true;
  }
}

// Smoothed Soil Moisture percentage (0..100%)
int readSmoothSoilPct() {
  long sum = 0;
  for (int i = 0; i < 8; i++) {
    sum += analogRead(SOIL_PIN);
  }
  int currentRaw = sum / 8;
  smoothedSoilRaw = (smoothedSoilRaw * 7 + currentRaw * 3) / 10;
  return map(constrain(smoothedSoilRaw, 1200, 4095), 4095, 1200, 0, 100);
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
    display.print(F("EVE AI NETWORK v2.0"));
    display.drawLine(0, 14, 127, 14, SSD1306_WHITE);

    // Bottom Blue Zone (Y: 18..63)
    display.drawRoundRect(0, 18, 128, 46, 4, SSD1306_WHITE);
    display.setTextSize(2);
    display.setCursor(22, 23);
    display.print(F("NODE #1"));

    display.setTextSize(1);
    display.setCursor(10, 42);
    display.print(F("CLIMATE & SOIL UNIT"));

    display.drawRect(14, 53, 100, 6, SSD1306_WHITE);
    display.fillRect(14, 53, step, 6, SSD1306_WHITE);

    display.display();
    delay(250);
  }
  delay(200);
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

// Render current telemetry page on OLED display
void updateOLED() {
  if (!oled_ok) return;

  display.clearDisplay();

  // ---------------- Page [1/4]: Climate Sensor (DHT11) ----------------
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

    int tempPct = map((long)(myData.temperature * 10), 100, 350, 0, 100);
    drawBar(0, 41, 128, 8, tempPct);

    display.setCursor(0, 54);
    display.print(F("LIM:"));
    display.print((int)TEMP_FAN_THRESHOLD);
    display.print(F("C"));
    display.setCursor(62, 54);
    display.print(F("FAN:"));
    display.print(myData.fan_state ? (manualFanOverride ? F("MAN") : F("ON")) : F("OFF"));
  }

  // ---------------- Page [2/4]: Soil Moisture Sensor ----------------
  else if (currentPage == 1) {
    drawHeader("SOIL MOISTURE", 2);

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

  // ---------------- Page [3/4]: Cooling Fan Control ----------------
  else if (currentPage == 2) {
    drawHeader("COOLING FAN", 3);

    display.setTextSize(2);
    display.setCursor(2, 20);
    display.print(myData.fan_state ? F("FAN ON") : F("FAN OFF"));

    display.setTextSize(1);
    if (manualFanOverride) {
      display.fillRoundRect(82, 19, 46, 18, 3, SSD1306_WHITE);
      display.setTextColor(SSD1306_BLACK);
      display.setCursor(88, 24);
      display.print(F("MANUAL"));
      display.setTextColor(SSD1306_WHITE);
    } else {
      display.drawRoundRect(82, 19, 46, 18, 3, SSD1306_WHITE);
      display.setCursor(92, 24);
      display.print(F("AUTO"));
    }

    int tempPct = map((long)(myData.temperature * 10), 100, 350, 0, 100);
    drawBar(0, 41, 128, 8, tempPct);

    display.setCursor(0, 54);
    display.print(F("HOLD BOOT: TOGGLE"));
  }

  // ---------------- Page [4/4]: Full System Summary ----------------
  else if (currentPage == 3) {
    drawHeader("NODE-1 SUMMARY", 4);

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

    // Row 2 (Y = 31): Soil & Irrigation
    display.setCursor(0, 31);
    display.print(F("SOIL:"));
    display.print(myData.soil_moisture);
    display.print(F("%"));
    display.setCursor(66, 31);
    display.print(myData.soil_moisture > 30 ? F("MOIST") : F("DRY!"));

    // Row 3 (Y = 42): Fan Mode & Sensor Health
    display.setCursor(0, 42);
    display.print(F("MODE:"));
    display.print(manualFanOverride ? F("MAN") : F("AUTO"));
    display.setCursor(66, 42);
    display.print(F("DHT:"));
    display.print(dht_ok ? F("OK") : F("WAIT"));

    // Row 4 (Y = 55): Overall Status & Fan
    display.drawLine(0, 51, 127, 51, SSD1306_WHITE);
    display.setCursor(0, 55);
    bool isHot = (myData.temperature >= TEMP_FAN_THRESHOLD);
    display.print(isHot ? F("ST:HOT") : F("ST:SAFE"));
    display.setCursor(66, 55);
    display.print(F("FAN:"));
    display.print(myData.fan_state ? F("ON") : F("OFF"));
  }

  display.display();
}

// Transmit telemetry packet to Master Gateway via ESP-NOW
void sendPacket(uint8_t evtType) {
  myData.node_id = THIS_NODE_ID;
  myData.event_type = evtType;
  myData.gas_level = 0;         // Handled locally on Node 3
  myData.flame_detected = false;
  myData.motion_tamper = false;
  strcpy(myData.rfid_uid, "NONE");
  esp_now_send(masterAddress, (uint8_t *) &myData, sizeof(myData));
}

// Handle BOOT button: Short press = next page | Long press (>1s) = toggle manual fan
void checkBootButton() {
  bool reading = digitalRead(BOOT_BTN_PIN);

  if (lastBtnState == HIGH && reading == LOW) {
    btnPressStart = millis();
    longPressHandled = false;
  }

  // Long press (> 1.0s): Toggle manual fan ON/OFF
  if (reading == LOW && !longPressHandled && (millis() - btnPressStart >= LONG_PRESS_MS)) {
    longPressHandled = true;
    manualFanOverride = !manualFanOverride;

    if (manualFanOverride) {
      myData.fan_state = true;
      setRelayState(true);
      beepFeedback(1, 90);
    } else {
      fanHoldUntil = 0;
      autoFanState = (myData.temperature >= TEMP_FAN_THRESHOLD);
      myData.fan_state = autoFanState;
      setRelayState(myData.fan_state);
      beepFeedback(2, 60);
    }

    sendPacket(0);
    updateOLED();
  }

  // Short press: cycle through pages 1/4 to 4/4
  if (lastBtnState == LOW && reading == HIGH) {
    if (!longPressHandled && (millis() - btnPressStart > 40)) {
      currentPage = (currentPage + 1) % TOTAL_PAGES;
      updateOLED();
    }
  }

  lastBtnState = reading;
}

void setup() {
  setRelayState(false);
  Serial.begin(115200);
  delay(200);

  memset(&myData, 0, sizeof(myData));

  pinMode(BOOT_BTN_PIN, INPUT_PULLUP);
  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(LED_R_PIN, OUTPUT);
  pinMode(LED_G_PIN, OUTPUT);
  pinMode(LED_B_PIN, OUTPUT);

  digitalWrite(BUZZER_PIN, LOW);
  setRGB(false, false, true);

  Wire.begin(21, 22, 100000UL);
  Wire.setTimeOut(50);
  if (display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    oled_ok = true;
  }

  dht.begin();
  pinMode(DHTPIN, INPUT_PULLUP);

  smoothedSoilRaw = analogRead(SOIL_PIN);
  updateClimateReadings();

  showBootSplash();

  myData.temperature = lastTemp;
  myData.humidity = lastHum;
  myData.soil_moisture = readSmoothSoilPct();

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

  // Read smoothed soil moisture
  myData.soil_moisture = readSmoothSoilPct();

  // Read DHT11 every 1.5 seconds and refresh screen immediately if changed
  static unsigned long lastDhtRead = 0;
  if (millis() - lastDhtRead > 1500) {
    lastDhtRead = millis();
    float prevT = lastTemp;
    float prevH = lastHum;
    updateClimateReadings();
    myData.temperature = lastTemp;
    myData.humidity = lastHum;
    if ((lastTemp != prevT || lastHum != prevH) && (currentPage == 0 || currentPage == 2 || currentPage == 3)) {
      updateOLED();
    }
  }
  myData.temperature = lastTemp;
  myData.humidity = lastHum;

  // Automatic + Manual Fan Relay control with anti-chatter hold timer
  bool prevFan = myData.fan_state;
  if (myData.temperature >= TEMP_FAN_THRESHOLD) {
    fanHoldUntil = millis() + FAN_MIN_HOLD_MS;
    autoFanState = true;
  } else if (millis() >= fanHoldUntil && myData.temperature < (TEMP_FAN_THRESHOLD - TEMP_HYSTERESIS)) {
    autoFanState = false;
  }

  myData.fan_state = manualFanOverride || autoFanState;
  setRelayState(myData.fan_state);

  // Instant screen refresh on fan change or dynamic soil/summary pages
  if (myData.fan_state != prevFan ||
      ((currentPage == 1 || currentPage == 3) && millis() - lastFastOledUpdate > 300)) {
    lastFastOledUpdate = millis();
    updateOLED();
  }

  // Status LED & Overheat alert handling
  bool isOverheat = (myData.temperature >= TEMP_FAN_THRESHOLD);

  if (isOverheat) {
    setRGB(true, false, false);
    if (millis() - lastOverheatBeep > 2000) {
      lastOverheatBeep = millis();
      beepFeedback(1, 60);
    }
    if (millis() - lastAlertSent > 1000) {
      lastAlertSent = millis();
      sendPacket(1);
      updateOLED();
    }
  } else if (manualFanOverride) {
    setRGB(false, false, true);  // Blue LED indicates Manual Fan Override
    digitalWrite(BUZZER_PIN, LOW);
  } else {
    setRGB(false, true, false);  // Green LED indicates Normal / Safe
    digitalWrite(BUZZER_PIN, LOW);
  }

  // Periodic heartbeat transmission every 1.5 seconds
  if (millis() - lastHeartbeat > 1500) {
    lastHeartbeat = millis();
    sendPacket(isOverheat ? 1 : 0);
    updateOLED();
  }

  delay(25);
}