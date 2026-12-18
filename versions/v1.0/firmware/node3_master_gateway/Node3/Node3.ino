// =============================================================================
// EVE 3D & ESP-NOW — Final Upgraded Node 3 (Master Gateway & Telemetry Hub)
// Board: ESP32 30-Pin DOIT DevKit V1
// Role:
// - Receives live ESP-NOW packets from Node 1 (Env/Safety) & Node 2 (Access)
// - Renders a 4-Page Pro Dashboard on OLED #3 (Yellow/Blue separated, 100kHz)
// - Streams real-time JSON telemetry over USB Serial (115200) to EVE 3D on Ubuntu
// =============================================================================

#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// Hardware Pin Definitions on Node 3 (Master)
#define BOOT_BTN_PIN    0    // Built-in BOOT button to switch OLED pages (1/4..4/4)
#define STATUS_LED_PIN  2    // Built-in Blue LED on ESP32 board (flashes on packet RX)

#define TOTAL_PAGES     4

// Lock I2C bus at 100kHz for rock-solid OLED #3 rendering
Adafruit_SSD1306 display(128, 64, &Wire, -1, 100000UL, 100000UL);
bool oled_ok = false;

// Unified ESP-NOW Packet Structure (52 bytes — identical across Node 1, 2, 3)
typedef struct struct_message {
  uint8_t node_id;        // 1 = Environment & Safety, 2 = Access & Interaction
  uint8_t event_type;     // 0 = Periodic Heartbeat, 1 = Priority Alert / Event
  float temperature;      // DHT11 Temperature (C)
  float humidity;         // DHT11 Humidity (%)
  int gas_level;          // MQ-2 Gas Analog Level
  bool flame_detected;    // Flame Sensor (true = Fire Alert)
  int soil_moisture;      // Soil Moisture (%)
  bool motion_tamper;     // MPU6050 Vibration/Tilt Alert
  bool fan_state;         // Cooling Fan Relay State
  char rfid_uid[20];      // Scanned RFID UID / Command Tag ("CREATOR", "EVE-REPORT", etc.)
  bool access_granted;    // Gate Access Result
  float distance_cm;      // Ultrasonic Distance (cm)
  bool door_open;         // IR Beam Status
  bool touch_pressed;     // TTP223 EVE Voice Briefing Trigger
  uint32_t ir_code;       // IR Remote Hex Code
} struct_message;

struct_message incomingPacket;
struct_message node1Latest;
struct_message node2Latest;

uint32_t node1RxCount = 0;
uint32_t node2RxCount = 0;
unsigned long node1LastSeen = 0;
unsigned long node2LastSeen = 0;
unsigned long ledTurnOffAt = 0;
unsigned long alertBannerUntil = 0;
char latestAlertText[22] = "ALL SYSTEMS NOMINAL";

int currentPage = 0;
bool lastBtnState = HIGH;
unsigned long btnPressStart = 0;
unsigned long lastOledRefresh = 0;
volatile bool newPacketArrived = false;

String masterMacStr = "";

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

// Forward received packet as single-line JSON over USB Serial to EVE on Ubuntu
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

// Evaluate incoming packet for priority alerts
void updateAlertBanner(const struct_message &pkt) {
  if (pkt.node_id == 1) {
    if (pkt.flame_detected) {
      strcpy(latestAlertText, "N1: FIRE DETECTED!");
      alertBannerUntil = millis() + 4000;
    } else if (pkt.gas_level >= 1600) {
      strcpy(latestAlertText, "N1: HIGH GAS ALERT!");
      alertBannerUntil = millis() + 4000;
    } else if (pkt.motion_tamper) {
      strcpy(latestAlertText, "N1: SHAKE ALERT!");
      alertBannerUntil = millis() + 3500;
    }
  } else if (pkt.node_id == 2 && pkt.event_type == 1) {
    if (strcmp(pkt.rfid_uid, "EVE-REPORT") == 0 || pkt.touch_pressed) {
      strcpy(latestAlertText, "N2: EVE AI BRIEFING");
      alertBannerUntil = millis() + 3500;
    } else if (strncmp(pkt.rfid_uid, "DENY:", 5) == 0) {
      strcpy(latestAlertText, "N2: ACCESS DENIED!");
      alertBannerUntil = millis() + 4000;
    } else if (strcmp(pkt.rfid_uid, "IR-BREACH") == 0) {
      strcpy(latestAlertText, "N2: IR GATE BREACH!");
      alertBannerUntil = millis() + 4000;
    } else if (strcmp(pkt.rfid_uid, "LOCKDOWN") == 0) {
      strcpy(latestAlertText, "N2: LOCKDOWN ACTIVE");
      alertBannerUntil = millis() + 4000;
    } else if (pkt.access_granted) {
      strcpy(latestAlertText, "N2: WELCOME CREATOR");
      alertBannerUntil = millis() + 3500;
    }
  }
}

// ESP-NOW Receive Callback
#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
void OnDataRecv(const esp_now_recv_info_t *recv_info, const uint8_t *incomingData, int len) {
#else
void OnDataRecv(const uint8_t *mac, const uint8_t *incomingData, int len) {
#endif
  if (len == sizeof(struct_message)) {
    memcpy(&incomingPacket, incomingData, sizeof(incomingPacket));

    if (incomingPacket.node_id == 1) {
      memcpy(&node1Latest, &incomingPacket, sizeof(struct_message));
      node1RxCount++;
      node1LastSeen = millis();
    } else if (incomingPacket.node_id == 2) {
      memcpy(&node2Latest, &incomingPacket, sizeof(struct_message));
      node2RxCount++;
      node2LastSeen = millis();
    }

    updateAlertBanner(incomingPacket);
    sendJsonToSerial(incomingPacket);

    // Flash built-in blue LED briefly on every received packet
    digitalWrite(STATUS_LED_PIN, HIGH);
    ledTurnOffAt = millis() + 40;
    newPacketArrived = true;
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
    display.print(F("EVE AI NETWORK v1.0"));
    display.drawLine(0, 14, 127, 14, SSD1306_WHITE);

    // Bottom Blue Zone (Y: 18..63)
    display.drawRoundRect(0, 18, 128, 46, 4, SSD1306_WHITE);
    display.setTextSize(2);
    display.setCursor(16, 23);
    display.print(F("MASTER #3"));

    display.setTextSize(1);
    display.setCursor(12, 42);
    display.print(F("CENTRAL TELEMETRY"));

    display.drawRect(14, 53, 100, 6, SSD1306_WHITE);
    display.fillRect(14, 53, step, 6, SSD1306_WHITE);

    display.display();
    delay(250);
  }
  delay(200);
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
  display.print(F("/4]"));

  display.drawLine(0, 14, 127, 14, SSD1306_WHITE);
}

// Render OLED #3 pages
void updateOLED() {
  if (!oled_ok) return;

  bool n1Online = (node1RxCount > 0 && (millis() - node1LastSeen < 8000));
  bool n2Online = (node2RxCount > 0 && (millis() - node2LastSeen < 8000));

  display.clearDisplay();

  // ---------------- Page [1/4]: Master Network Overview ----------------
  if (currentPage == 0) {
    drawHeader("EVE MASTER HUB", 1);

    display.setTextSize(1);
    display.setCursor(0, 19);
    display.print(F("N1 ENV : "));
    display.print(n1Online ? F("ONLINE (") : F("WAIT ("));
    display.print(node1RxCount);
    display.print(F(")"));

    display.setCursor(0, 30);
    display.print(F("N2 ACC : "));
    display.print(n2Online ? F("ONLINE (") : F("WAIT ("));
    display.print(node2RxCount);
    display.print(F(")"));

    if (millis() < alertBannerUntil) {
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

  // ---------------- Page [2/4]: Node 1 Live Mirror ----------------
  else if (currentPage == 1) {
    drawHeader("NODE-1 ENV LIVE", 2);

    display.setTextSize(1);
    display.setCursor(0, 19);
    display.print(F("TMP:"));
    display.print(node1Latest.temperature, 1);
    display.print(F("C HUM:"));
    display.print(node1Latest.humidity, 0);
    display.print(F("%"));

    display.setCursor(0, 31);
    display.print(F("GAS:"));
    display.print(node1Latest.gas_level);
    display.setCursor(68, 31);
    display.print(F("SOIL:"));
    display.print(node1Latest.soil_moisture);
    display.print(F("%"));

    display.setCursor(0, 43);
    display.print(F("FIR:"));
    display.print(node1Latest.flame_detected ? F("ALRT") : F("SAFE"));
    display.setCursor(68, 43);
    display.print(F("SHK:"));
    display.print(node1Latest.motion_tamper ? F("YES") : F("NO"));

    display.setCursor(0, 55);
    display.print(F("FAN:"));
    display.print(node1Latest.fan_state ? F("ON") : F("OFF"));
    display.setCursor(68, 55);
    display.print(n1Online ? F("LINK:OK") : F("LINK:WAIT"));
  }

  // ---------------- Page [3/4]: Node 2 Live Mirror ----------------
  else if (currentPage == 2) {
    drawHeader("NODE-2 ACC LIVE", 3);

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

  // ---------------- Page [4/4]: Master MAC & Event Log ----------------
  else if (currentPage == 3) {
    drawHeader("MASTER INFO", 4);

    display.setTextSize(1);
    display.setCursor(0, 19);
    display.print(F("MAC:"));
    display.print(masterMacStr);

    display.setCursor(0, 31);
    display.print(F("CAM: SET IN UI"));

    display.drawRoundRect(0, 42, 128, 20, 3, SSD1306_WHITE);
    display.setCursor(4, 48);
    display.print(latestAlertText);
  }

  display.display();
}

// Check built-in BOOT button to cycle through pages 1/4 to 4/4
void checkBootButton() {
  bool reading = digitalRead(BOOT_BTN_PIN);
  if (lastBtnState == HIGH && reading == LOW) {
    btnPressStart = millis();
  }
  if (lastBtnState == LOW && reading == HIGH) {
    if (millis() - btnPressStart > 40) {
      currentPage = (currentPage + 1) % TOTAL_PAGES;
      updateOLED();
    }
  }
  lastBtnState = reading;
}

void setup() {
  Serial.begin(115200);
  delay(200);

  pinMode(BOOT_BTN_PIN, INPUT_PULLUP);
  pinMode(STATUS_LED_PIN, OUTPUT);
  digitalWrite(STATUS_LED_PIN, LOW);

  strcpy(node2Latest.rfid_uid, "NONE");

  // Initialize I2C OLED #3 at 100kHz on D21 (SDA) and D22 (SCL)
  Wire.begin(21, 22, 100000UL);
  if (display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    oled_ok = true;
  }

  showBootSplash();

  // Initialize Wi-Fi Station mode for ESP-NOW reception
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  masterMacStr = getMasterMacAddress();

  if (esp_now_init() == ESP_OK) {
    esp_now_register_recv_cb(OnDataRecv);
  }

  updateOLED();
}

void loop() {
  checkBootButton();

  if (ledTurnOffAt > 0 && millis() > ledTurnOffAt) {
    ledTurnOffAt = 0;
    digitalWrite(STATUS_LED_PIN, LOW);
  }

  if (newPacketArrived || (millis() - lastOledRefresh > 1000)) {
    newPacketArrived = false;
    lastOledRefresh = millis();
    updateOLED();
  }
}