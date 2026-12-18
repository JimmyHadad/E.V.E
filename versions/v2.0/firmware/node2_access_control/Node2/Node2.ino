// =============================================================================
// EVE 3D & ESP-NOW — v2.0: Node 2 (Smart Access, Security & EVE Briefing Unit)
// Board: ESP32 30-Pin DOIT DevKit V1
// =============================================================================

#include <WiFi.h>
#include <esp_now.h>
#include <Wire.h>
#include <SPI.h>
#include <MFRC522.h>
#include <Preferences.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// Copy eve_config.example.h to eve_config.h and fill in local values.
#if __has_include("eve_config.h")
#include "eve_config.h"
#else
#define EVE_MASTER_MAC {0x00,0x00,0x00,0x00,0x00,0x00}
#define AUTHORIZED_UID ""
#define AUTHORIZED_NAME "CREATOR"
#endif

#define THIS_NODE_ID 2

// Hardware Pin Definitions
#define BOOT_BTN_PIN    0
#define TOUCH_PIN       4
#define RFID_SS_PIN     5
#define RFID_RST_PIN    27
#define SERVO_PIN       13
#define IR_RECV_PIN     15
#define BUZZER_PIN      25
#define ULTRA_TRIG_PIN  32
#define DOOR_IR_PIN     34
#define ULTRA_ECHO_PIN  35
#define LED_R_PIN       12
#define LED_G_PIN       14
#define LED_B_PIN       26

// Authorized Creator Card UID

// Safe Servo Gate Angle Calibration (Full 90-deg swing away from hard-stop)
#define SERVO_LOCK_ANGLE     15     // Safe closed position (avoids 0-deg stall)
#define SERVO_OPEN_ANGLE     105    // Safe open position (90 degrees from lock)
#define GATE_OPEN_HOLD_MS    4500   // Keep gate open for 4.5 seconds

// Sensor Thresholds
#define PROXIMITY_ALERT_CM   25.0   // Visitor greeting distance threshold (cm)
#define IR_BEAM_BROKEN_STATE LOW    // IR sensor outputs LOW when beam is crossed
#define TOTAL_PAGES          6      // 5 sensor pages + 1 summary page

// Lock I2C bus at 100kHz for stable OLED rendering
Adafruit_SSD1306 display(128, 64, &Wire, -1, 100000UL, 100000UL);
MFRC522 rfid(RFID_SS_PIN, RFID_RST_PIN);
Preferences prefs;

bool oled_ok = false;
bool rfid_ok = false;
bool gateServoOpen = false;
bool lockdownMode = false;
bool breachActive = false;
int lastAuthStatus = 0;

int currentServoAngle = -1;
bool servoAttached = false;
unsigned long servoDetachAt = 0;
unsigned long gateCloseAt = 0;
unsigned long breachClearAt = 0;
unsigned long eveReportClearAt = 0;
unsigned long lastVisitorNotify = 0;
unsigned long lastRfidWatchdog = 0;
unsigned long lastCardReadMs = 0;

int visitorCount = 0;
bool prevBeamBroken = false;
char lastRemoteCmd[18] = "NONE (PRESS KEY)";
char systemStateStr[16] = "STATE 2:GUARD";

int currentPage = 0;
bool lastBtnState = HIGH;
unsigned long btnPressStart = 0;
bool longPressHandled = false;

volatile uint32_t irLastEdgeUs = 0;
volatile uint8_t  irDecoderState = 0;
volatile uint8_t  irBitIndex = 0;
volatile uint32_t irShiftReg = 0;
volatile uint32_t irCapturedCode = 0;
volatile bool     irCodeReady = false;
unsigned long     lastIrAcceptMs = 0;

uint32_t irKeyOpen     = 0;
uint32_t irKeyLock     = 0;
uint32_t irKeyLockdown = 0;
uint32_t irKeyEve      = 0;

int irLearnStep = 0;

uint8_t masterAddress[] = EVE_MASTER_MAC;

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
unsigned long lastUltraRead = 0;
float smoothedDist = 120.0;

// Self-Healing RFID-RC522 Re-Initializer
void recoverRFID() {
  pinMode(RFID_RST_PIN, OUTPUT);
  digitalWrite(RFID_RST_PIN, LOW);
  delay(2);
  digitalWrite(RFID_RST_PIN, HIGH);
  delay(10);

  rfid.PCD_Init();
  rfid.PCD_SetAntennaGain(rfid.RxGain_max);
  rfid.PCD_AntennaOn();

  byte v = rfid.PCD_ReadRegister(rfid.VersionReg);
  rfid_ok = (v != 0x00 && v != 0xFF);
}

void checkRfidHealth() {
  byte txCtrl = rfid.PCD_ReadRegister(rfid.TxControlReg);
  byte ver = rfid.PCD_ReadRegister(rfid.VersionReg);
  if ((txCtrl & 0x03) != 0x03 || ver == 0x00 || ver == 0xFF) {
    recoverRFID();
  }
}

void IRAM_ATTR onIrPulseChange() {
  uint32_t now = micros();
  uint32_t dur = now - irLastEdgeUs;
  irLastEdgeUs = now;

  bool pinHigh = (digitalRead(IR_RECV_PIN) == HIGH);

  if (pinHigh) {
    if (dur >= 3500 && dur <= 11000) {
      irDecoderState = 1;
    }
  } else {
    if (irDecoderState == 1) {
      if (dur >= 3200 && dur <= 6000) {
        irDecoderState = 2;
        irBitIndex = 0;
        irShiftReg = 0;
      } else {
        irDecoderState = 0;
      }
    } else if (irDecoderState == 2) {
      if (dur >= 250 && dur <= 2600) {
        irShiftReg = (irShiftReg << 1) | ((dur > 1000) ? 1UL : 0UL);
        irBitIndex++;
        if (irBitIndex >= 32) {
          irCapturedCode = irShiftReg;
          irCodeReady = true;
          irDecoderState = 0;
        }
      } else {
        irDecoderState = 0;
      }
    }
  }
}

void loadSavedIrKeys() {
  prefs.begin("eve_ir", true);
  irKeyOpen     = prefs.getUInt("k_open", 0);
  irKeyLock     = prefs.getUInt("k_lock", 0);
  irKeyLockdown = prefs.getUInt("k_lkdn", 0);
  irKeyEve      = prefs.getUInt("k_eve",  0);
  prefs.end();
}

void saveLearnedIrKeys() {
  prefs.begin("eve_ir", false);
  prefs.putUInt("k_open", irKeyOpen);
  prefs.putUInt("k_lock", irKeyLock);
  prefs.putUInt("k_lkdn", irKeyLockdown);
  prefs.putUInt("k_eve",  irKeyEve);
  prefs.end();
}

void refreshSystemStateText() {
  if (lockdownMode) {
    strcpy(systemStateStr, "STATE 3:LKDOWN");
  } else if (millis() < eveReportClearAt) {
    strcpy(systemStateStr, "STATE 4:EVE AI");
  } else if (gateServoOpen) {
    strcpy(systemStateStr, "STATE 1:OPEN");
  } else {
    strcpy(systemStateStr, "STATE 2:GUARD");
  }
}

void setRGB(bool r, bool g, bool b) {
  digitalWrite(LED_R_PIN, r ? HIGH : LOW);
  digitalWrite(LED_G_PIN, g ? HIGH : LOW);
  digitalWrite(LED_B_PIN, b ? HIGH : LOW);
}

void playBeep(int durationMs, int count = 1, int gapMs = 60) {
  for (int i = 0; i < count; i++) {
    digitalWrite(BUZZER_PIN, HIGH);
    delay(durationMs);
    digitalWrite(BUZZER_PIN, LOW);
    if (i + 1 < count) delay(gapMs);
  }
}

// Clean 50Hz Hardware PWM Servo controller (Zero mid-pulse jitter + Silent idle)
void moveServoTo(int targetAngle) {
  targetAngle = constrain(targetAngle, 15, 165);
  currentServoAngle = targetAngle;

  if (!servoAttached) {
    ledcAttach(SERVO_PIN, 50, 12);
    servoAttached = true;
  }

  int pulseUs = map(targetAngle, 0, 180, 600, 2300);
  uint32_t duty = (pulseUs * 4096UL) / 20000UL;
  ledcWrite(SERVO_PIN, duty);

  // Detach PWM cleanly after 550ms -> ZERO idle jitter + re-arm RFID
  servoDetachAt = millis() + 550;
}

void sendPacket(uint8_t evtType) {
  myData.node_id = THIS_NODE_ID;
  myData.event_type = evtType;
  esp_now_send(masterAddress, (uint8_t *) &myData, sizeof(myData));
}

void grantCreatorAccess(const char* tagLabel) {
  if (lockdownMode) {
    lastAuthStatus = -1;
    strcpy(lastRemoteCmd, "BLOCKED BY LKDN");
    setRGB(true, false, false);
    playBeep(150, 3, 50);
    recoverRFID();
    return;
  }

  gateServoOpen = true;
  breachActive = false;
  lastAuthStatus = 1;
  gateCloseAt = millis() + GATE_OPEN_HOLD_MS;
  myData.access_granted = true;

  strncpy(myData.rfid_uid, tagLabel, sizeof(myData.rfid_uid) - 1);
  myData.rfid_uid[sizeof(myData.rfid_uid) - 1] = '\0';

  setRGB(false, true, false);
  moveServoTo(SERVO_OPEN_ANGLE);
  refreshSystemStateText();
  playBeep(80, 2, 50);
  sendPacket(1);
  recoverRFID();
}

void denyIntruderAccess(const char* badUid) {
  gateServoOpen = false;
  lastAuthStatus = -1;
  breachActive = true;
  breachClearAt = millis() + 3500;
  myData.access_granted = false;

  snprintf(myData.rfid_uid, sizeof(myData.rfid_uid), "DENY:%s", badUid);

  moveServoTo(SERVO_LOCK_ANGLE);
  setRGB(true, false, false);
  refreshSystemStateText();
  playBeep(160, 4, 60);
  sendPacket(1);
  recoverRFID();
}

void lockGateNow() {
  gateServoOpen = false;
  myData.access_granted = false;
  lastAuthStatus = 0;
  moveServoTo(SERVO_LOCK_ANGLE);
  setRGB(lockdownMode ? true : false, false, lockdownMode ? false : true);
  refreshSystemStateText();
  playBeep(60, 1);
  recoverRFID();
}

void triggerEveBriefing() {
  eveReportClearAt = millis() + 3000;
  myData.touch_pressed = true;
  strcpy(myData.rfid_uid, "EVE-REPORT");

  setRGB(false, true, true);
  refreshSystemStateText();
  playBeep(50, 3, 40);
  sendPacket(1);
}

float readUltrasonicCm() {
  digitalWrite(ULTRA_TRIG_PIN, LOW);
  delayMicroseconds(3);
  digitalWrite(ULTRA_TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(ULTRA_TRIG_PIN, LOW);

  long duration = pulseIn(ULTRA_ECHO_PIN, HIGH, 25000);
  if (duration <= 0) return smoothedDist;

  float cm = (duration * 0.0343f) / 2.0f;
  if (cm >= 2.0f && cm <= 350.0f) {
    smoothedDist = (smoothedDist * 0.6f) + (cm * 0.4f);
  }
  return smoothedDist;
}

void handleRemoteCommand(uint32_t code) {
  if (code == 0 || code == 0xFFFFFFFF) return;
  myData.ir_code = code;
  uint8_t cmdByte = (code >> 8) & 0xFF;

  Serial.printf("[IR REMOTE] Full Code: 0x%08X | Key Byte: 0x%02X\n", code, cmdByte);

  if (irLearnStep > 0) {
    if (irLearnStep == 1) {
      irKeyOpen = code;
      irLearnStep = 2;
      playBeep(70, 1);
      Serial.printf("[LEARN] Saved Button [1] OPEN = 0x%08X\n", code);
    } else if (irLearnStep == 2) {
      if (code == irKeyOpen) return;
      irKeyLock = code;
      irLearnStep = 3;
      playBeep(70, 1);
      Serial.printf("[LEARN] Saved Button [2] LOCK = 0x%08X\n", code);
    } else if (irLearnStep == 3) {
      if (code == irKeyLock) return;
      irKeyLockdown = code;
      irLearnStep = 4;
      playBeep(70, 1);
      Serial.printf("[LEARN] Saved Button [3] LOCKDOWN = 0x%08X\n", code);
    } else if (irLearnStep == 4) {
      if (code == irKeyLockdown) return;
      irKeyEve = code;
      irLearnStep = 0;
      saveLearnedIrKeys();
      strcpy(lastRemoteCmd, "KEYS SAVED OK!");
      playBeep(90, 3, 50);
      Serial.printf("[LEARN] Saved Button [0] EVE = 0x%08X (ALL SAVED!)\n", code);
    }
    return;
  }

  if ((irKeyOpen != 0 && code == irKeyOpen)) {
    lockdownMode = false;
    strcpy(lastRemoteCmd, "BTN 1: OPEN GATE");
    grantCreatorAccess("REM-CREATOR");
  }
  else if ((irKeyLock != 0 && code == irKeyLock)) {
    lockdownMode = false;
    strcpy(lastRemoteCmd, "BTN 2: LOCK GATE");
    lockGateNow();
    sendPacket(0);
  }
  else if ((irKeyLockdown != 0 && code == irKeyLockdown)) {
    lockdownMode = !lockdownMode;
    strcpy(lastRemoteCmd, lockdownMode ? "BTN 3: LKDN ON" : "BTN 3: LKDN OFF");
    if (lockdownMode) {
      lockGateNow();
      setRGB(true, false, false);
      strcpy(myData.rfid_uid, "LOCKDOWN");
      refreshSystemStateText();
      playBeep(200, 2, 80);
      sendPacket(1);
    } else {
      setRGB(false, false, true);
      refreshSystemStateText();
      playBeep(80, 2, 50);
      sendPacket(0);
    }
  }
  else if ((irKeyEve != 0 && code == irKeyEve)) {
    strcpy(lastRemoteCmd, "BTN 0: EVE BRIEF");
    triggerEveBriefing();
  }
  else {
    snprintf(lastRemoteCmd, sizeof(lastRemoteCmd), "KEY 0x%02X (UNSET)", cmdByte);
    playBeep(30, 1);
  }
}

void showBootSplash() {
  if (!oled_ok) return;

  for (int step = 0; step <= 100; step += 25) {
    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE);

    display.setTextSize(1);
    display.setCursor(10, 3);
    display.print(F("EVE AI NETWORK v2.0"));
    display.drawLine(0, 14, 127, 14, SSD1306_WHITE);

    display.drawRoundRect(0, 18, 128, 46, 4, SSD1306_WHITE);
    display.setTextSize(2);
    display.setCursor(22, 23);
    display.print(F("NODE #2"));

    display.setTextSize(1);
    display.setCursor(14, 42);
    display.print(F("ACCESS & GATE UNIT"));

    display.drawRect(14, 53, 100, 6, SSD1306_WHITE);
    display.fillRect(14, 53, step, 6, SSD1306_WHITE);

    display.display();
    delay(280);
  }
  delay(250);
}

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

void drawBar(int x, int y, int w, int h, int pct) {
  pct = constrain(pct, 0, 100);
  display.drawRect(x, y, w, h, SSD1306_WHITE);
  int fillW = ((w - 4) * pct) / 100;
  if (fillW > 0) {
    display.fillRect(x + 2, y + 2, fillW, h - 4, SSD1306_WHITE);
  }
}

void updateOLED() {
  if (!oled_ok) return;

  refreshSystemStateText();
  display.clearDisplay();

  if (currentPage == 0) {
    drawHeader("RFID ACCESS", 1);

    display.setTextSize(1);
    display.setCursor(0, 20);
    if (lastAuthStatus == 1) {
      display.print(F("USER: "));
      display.print(F(AUTHORIZED_NAME));
    } else if (lastAuthStatus == -1) {
      display.print(F("TAG : UNAUTHORIZED"));
    } else {
      display.print(F("UID : "));
      display.print(myData.rfid_uid);
    }

    if (lockdownMode) {
      display.fillRoundRect(0, 32, 128, 18, 3, SSD1306_WHITE);
      display.setTextColor(SSD1306_BLACK);
      display.setCursor(18, 37);
      display.print(F("LOCKDOWN ACTIVE"));
      display.setTextColor(SSD1306_WHITE);
    } else if (lastAuthStatus == 1 && gateServoOpen) {
      display.fillRoundRect(0, 32, 128, 18, 3, SSD1306_WHITE);
      display.setTextColor(SSD1306_BLACK);
      display.setCursor(14, 37);
      display.print(F("WELCOME: CREATOR"));
      display.setTextColor(SSD1306_WHITE);
    } else if (lastAuthStatus == -1 && millis() < breachClearAt) {
      display.fillRoundRect(0, 32, 128, 18, 3, SSD1306_WHITE);
      display.setTextColor(SSD1306_BLACK);
      display.setCursor(22, 37);
      display.print(F("ACCESS DENIED"));
      display.setTextColor(SSD1306_WHITE);
    } else {
      display.drawRoundRect(0, 32, 128, 18, 3, SSD1306_WHITE);
      display.setCursor(22, 37);
      display.print(F("SCAN ID CARD"));
    }

    display.setCursor(0, 54);
    display.print(rfid_ok ? F("RC522:OK") : F("RC522:CHK"));
    display.setCursor(66, 54);
    display.print(F("GATE:"));
    display.print(gateServoOpen ? F("OPEN") : F("LOCK"));
  }
  else if (currentPage == 1) {
    drawHeader("VISITOR SONAR", 2);

    display.setTextSize(2);
    display.setCursor(2, 20);
    display.print(myData.distance_cm, 0);
    display.print(F(" cm"));

    display.setTextSize(1);
    display.drawRoundRect(74, 19, 54, 18, 3, SSD1306_WHITE);
    display.setCursor(80, 24);
    display.print(myData.distance_cm <= PROXIMITY_ALERT_CM ? F("VISITOR") : F("CLEAR"));

    int proxPct = map(constrain((int)myData.distance_cm, 5, 150), 150, 5, 0, 100);
    drawBar(0, 41, 128, 8, proxPct);

    display.setCursor(0, 54);
    if (myData.distance_cm <= PROXIMITY_ALERT_CM) {
      display.print(F("SCAN CARD PLEASE"));
    } else {
      display.print(F("ENTRANCE CLEAR"));
    }
  }
  else if (currentPage == 2) {
    drawHeader("IR SAFETY BEAM", 3);

    display.setTextSize(2);
    display.setCursor(2, 20);
    if (breachActive && !gateServoOpen) {
      display.print(F("BREACH"));
    } else if (prevBeamBroken && gateServoOpen) {
      display.print(F("PASSING"));
    } else {
      display.print(F("SECURE"));
    }

    display.setTextSize(1);
    if (breachActive && !gateServoOpen) {
      display.fillRoundRect(0, 42, 128, 20, 3, SSD1306_WHITE);
      display.setTextColor(SSD1306_BLACK);
      display.setCursor(16, 48);
      display.print(F("INTRUSION ALARM"));
      display.setTextColor(SSD1306_WHITE);
    } else {
      display.drawRoundRect(0, 42, 128, 20, 3, SSD1306_WHITE);
      display.setCursor(12, 48);
      display.print(F("VISITORS COUNT: "));
      display.print(visitorCount);
    }
  }
  else if (currentPage == 3) {
    drawHeader("EVE VOICE PAD", 4);

    bool eveActive = (millis() < eveReportClearAt);
    display.setTextSize(2);
    display.setCursor(2, 20);
    display.print(eveActive ? F("SPEAKING") : F("STANDBY"));

    display.setTextSize(1);
    if (eveActive) {
      display.fillRoundRect(0, 42, 128, 20, 3, SSD1306_WHITE);
      display.setTextColor(SSD1306_BLACK);
      display.setCursor(10, 48);
      display.print(F("EVE REPORT ACTIVE"));
      display.setTextColor(SSD1306_WHITE);
    } else {
      display.drawRoundRect(0, 42, 128, 20, 3, SSD1306_WHITE);
      display.setCursor(6, 48);
      display.print(F("TOUCH FOR EVE BRIEF"));
    }
  }
  else if (currentPage == 4) {
    drawHeader("IR REMOTE CTRL", 5);

    if (irLearnStep > 0) {
      display.setTextSize(1);
      display.setCursor(0, 19);
      display.print(F("REMOTE LEARN STEP "));
      display.print(irLearnStep);
      display.print(F("/4"));

      display.fillRoundRect(0, 31, 128, 19, 3, SSD1306_WHITE);
      display.setTextColor(SSD1306_BLACK);
      display.setCursor(6, 36);
      if (irLearnStep == 1)      display.print(F("PRESS [1] = OPEN GATE"));
      else if (irLearnStep == 2) display.print(F("PRESS [2] = LOCK GATE"));
      else if (irLearnStep == 3) display.print(F("PRESS [3] = LOCKDOWN"));
      else if (irLearnStep == 4) display.print(F("PRESS [0] = EVE BRIEF"));
      display.setTextColor(SSD1306_WHITE);

      display.setCursor(0, 54);
      display.print(F("POINT REMOTE AT D15"));
    } else {
      display.setTextSize(1);
      display.setCursor(0, 18);
      display.print(systemStateStr);

      display.setCursor(0, 29);
      display.print(F("ACT: "));
      display.print(lastRemoteCmd);

      display.drawRoundRect(0, 40, 128, 12, 2, SSD1306_WHITE);
      display.setCursor(4, 42);
      display.print(F("HEX: 0x"));
      display.print(myData.ir_code, HEX);

      display.setCursor(0, 55);
      display.print(F("HOLD BOOT=LEARN KEYS"));
    }
  }
  else if (currentPage == 5) {
    drawHeader("NODE-2 SUMMARY", 6);

    display.setTextSize(1);
    display.setCursor(0, 20);
    display.print(F("USR:"));
    if (lastAuthStatus == 1) display.print(F("CREATOR"));
    else if (lastAuthStatus == -1) display.print(F("DENIED"));
    else display.print(F("IDLE"));

    display.setCursor(72, 20);
    display.print(F("VIS:"));
    display.print(visitorCount);

    display.setCursor(0, 31);
    display.print(F("DST:"));
    display.print(myData.distance_cm, 0);
    display.print(F("cm"));
    display.setCursor(72, 31);
    display.print(F("IR :"));
    display.print(breachActive ? F("BREACH") : F("SAFE"));

    display.setCursor(0, 42);
    display.print(F("LKD:"));
    display.print(lockdownMode ? F("ON") : F("OFF"));
    display.setCursor(72, 42);
    display.print(F("ANG:"));
    display.print(gateServoOpen ? SERVO_OPEN_ANGLE : SERVO_LOCK_ANGLE);

    display.drawLine(0, 51, 127, 51, SSD1306_WHITE);
    display.setCursor(0, 55);
    display.print(F("GATE:"));
    display.print(gateServoOpen ? F("OPEN") : F("LOCKED"));
    display.setCursor(72, 55);
    display.print(F("EVE:"));
    display.print(millis() < eveReportClearAt ? F("TALK") : F("RDY"));
  }

  display.display();
}

void checkBootButton() {
  bool reading = digitalRead(BOOT_BTN_PIN);

  if (lastBtnState == HIGH && reading == LOW) {
    btnPressStart = millis();
    longPressHandled = false;
  }

  if (reading == LOW && !longPressHandled && (millis() - btnPressStart > 1200)) {
    longPressHandled = true;
    if (currentPage == 4) {
      irLearnStep = 1;
      playBeep(100, 2, 50);
      Serial.println("[LEARN] Remote Learn Mode Started! Press Button [1] for OPEN GATE...");
    } else {
      if (gateServoOpen) {
        lockGateNow();
      } else {
        lockdownMode = false;
        grantCreatorAccess(AUTHORIZED_NAME);
      }
    }
    updateOLED();
  }

  if (lastBtnState == LOW && reading == HIGH) {
    if (!longPressHandled && (millis() - btnPressStart > 40)) {
      if (irLearnStep > 0) {
        irLearnStep = 0;
        strcpy(lastRemoteCmd, "LEARN CANCELED");
      } else {
        currentPage = (currentPage + 1) % TOTAL_PAGES;
      }
      updateOLED();
    }
  }

  lastBtnState = reading;
}

void setup() {
  Serial.begin(115200);
  delay(200);

  pinMode(BOOT_BTN_PIN, INPUT_PULLUP);
  pinMode(TOUCH_PIN, INPUT);
  pinMode(DOOR_IR_PIN, INPUT);
  pinMode(IR_RECV_PIN, INPUT_PULLUP);
  pinMode(ULTRA_TRIG_PIN, OUTPUT);
  pinMode(ULTRA_ECHO_PIN, INPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(LED_R_PIN, OUTPUT);
  pinMode(LED_G_PIN, OUTPUT);
  pinMode(LED_B_PIN, OUTPUT);

  digitalWrite(BUZZER_PIN, LOW);
  setRGB(false, false, true);

  strcpy(myData.rfid_uid, "NONE");
  myData.distance_cm = 100.0;

  loadSavedIrKeys();

  attachInterrupt(digitalPinToInterrupt(IR_RECV_PIN), onIrPulseChange, CHANGE);

  moveServoTo(SERVO_LOCK_ANGLE);

  Wire.begin(21, 22, 100000UL);
  Wire.setTimeOut(50);
  if (display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    oled_ok = true;
  }

  SPI.begin(18, 19, 23, 5);
  recoverRFID();

  showBootSplash();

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

  // Cleanly detach Servo PWM once in position (eliminates 100% of idle jitter!)
  if (servoDetachAt > 0 && millis() > servoDetachAt) {
    servoDetachAt = 0;
    if (servoAttached) {
      ledcDetach(SERVO_PIN);
      servoAttached = false;
    }
    pinMode(SERVO_PIN, OUTPUT);
    digitalWrite(SERVO_PIN, LOW);
    recoverRFID();
  }

  // Periodic RFID Antenna Watchdog every 1.2s
  if (millis() - lastRfidWatchdog > 1200) {
    lastRfidWatchdog = millis();
    checkRfidHealth();
  }

  // 1. Check RFID-RC522 Card / Keychain Scan
  if ((millis() - lastCardReadMs > 900) && rfid.PICC_IsNewCardPresent() && rfid.PICC_ReadCardSerial()) {
    lastCardReadMs = millis();
    rfid_ok = true;
    char uidBuf[20] = "";
    for (byte i = 0; i < rfid.uid.size && i < 6; i++) {
      char hexByte[4];
      snprintf(hexByte, sizeof(hexByte), "%s%02X", (i > 0 ? ":" : ""), rfid.uid.uidByte[i]);
      strcat(uidBuf, hexByte);
    }
    rfid.PICC_HaltA();
    rfid.PCD_StopCrypto1();

    Serial.printf("[RFID SCAN] UID: %s\n", uidBuf);

    if (AUTHORIZED_UID[0] != '\0' && strcasecmp(uidBuf, AUTHORIZED_UID) == 0) {
      grantCreatorAccess(AUTHORIZED_NAME);
    } else {
      denyIntruderAccess(uidBuf);
    }
    updateOLED();
  }

  // 2. Check Capacitive Touch Sensor (EVE Voice Briefing Trigger)
  static bool prevTouch = false;
  bool touchNow = (digitalRead(TOUCH_PIN) == HIGH);
  if (touchNow && !prevTouch) {
    triggerEveBriefing();
    updateOLED();
  }
  prevTouch = touchNow;
  myData.touch_pressed = (millis() < eveReportClearAt);

  // 3. Check Interrupt-Captured IR Remote Code (from D15)
  if (irCodeReady) {
    uint32_t captured = irCapturedCode;
    irCodeReady = false;
    if (millis() - lastIrAcceptMs > 300) {
      lastIrAcceptMs = millis();
      handleRemoteCommand(captured);
      updateOLED();
    }
  }

  // 4. Dual-Role IR Beam Sensor (on D34)
  bool beamBroken = (digitalRead(DOOR_IR_PIN) == IR_BEAM_BROKEN_STATE);
  myData.door_open = beamBroken;

  if (beamBroken) {
    if (gateServoOpen) {
      gateCloseAt = millis() + 2500;
      if (!prevBeamBroken) {
        visitorCount++;
        playBeep(40, 1);
        updateOLED();
      }
    } else if (!prevBeamBroken && millis() > breachClearAt) {
      breachActive = true;
      breachClearAt = millis() + 3500;
      strcpy(myData.rfid_uid, "IR-BREACH");
      setRGB(true, false, false);
      playBeep(120, 3, 50);
      sendPacket(1);
      updateOLED();
    }
  }
  prevBeamBroken = beamBroken;

  if (breachActive && !gateServoOpen && millis() > breachClearAt) {
    breachActive = false;
    setRGB(lockdownMode ? true : false, false, lockdownMode ? false : true);
    updateOLED();
  }

  // 5. Read Ultrasonic Distance every 250ms & Greet Waiting Visitor
  if (millis() - lastUltraRead > 250) {
    lastUltraRead = millis();
    myData.distance_cm = readUltrasonicCm();

    if (!gateServoOpen && myData.distance_cm <= PROXIMITY_ALERT_CM && (millis() - lastVisitorNotify > 8000)) {
      lastVisitorNotify = millis();
      strcpy(myData.rfid_uid, "VISITOR");
      sendPacket(1);
      updateOLED();
    }
  }

  // 6. Auto-lock Servo Gate after hold timer expires
  if (gateServoOpen && millis() > gateCloseAt && !beamBroken) {
    lockGateNow();
    updateOLED();
  }

  // 7. Periodic Heartbeat every 2 seconds
  if (millis() - lastHeartbeat > 2000) {
    lastHeartbeat = millis();
    sendPacket(0);
    updateOLED();
  }
}