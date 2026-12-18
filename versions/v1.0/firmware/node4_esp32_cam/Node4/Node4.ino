// =============================================================================
// EVE 3D & ESP-NOW — Phase 3 (Part 2): Node 4 (ESP32-CAM HD Optical Vision Unit)
// Board: AI Thinker ESP32-CAM + ESP32-CAM-MB USB Shield
// Camera IP is printed over serial after connection.
// Features:
// - Full 4-Direction Rotation (0 deg, 90 deg, 180 deg, 270 deg) + V-Flip & H-Mirror
// - High-Clarity VGA (640x480) & SVGA (800x600) HD Modes (jpeg_quality = 9)
// - Full binary JPEG delivery via send_P(200, "image/jpeg", buf, len)
// =============================================================================

#include <WiFi.h>
#include <WebServer.h>
#include "esp_wifi.h"
#include "esp_camera.h"
#include "esp_log.h"
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"

// Enter your 2.4GHz Wi-Fi network credentials here
// Copy eve_config.example.h to eve_config.h and fill in local credentials.
#if __has_include("eve_config.h")
#include "eve_config.h"
#else
#define WIFI_SSID ""
#define WIFI_PASS ""
#define EVE_AP_SSID ""
#define EVE_AP_PASS ""
#endif

#define CAM_FLASH_PIN   4   // Front White LED (Active HIGH)
#define CAM_RED_LED     33  // Back Red Status LED (Active LOW)

WebServer visionServer(80);
bool flashEnabled = false;
bool camReady = false;
int vFlipState = 1;    // 1 = Vertical Flip
int hMirrorState = 0;  // 0 = Normal, 1 = Horizontal Mirror
int rotAngle = 0;      // 4-Way Rotation: 0, 90, 180, or 270 degrees
bool hdMode = true;    // true = High-Clarity VGA/SVGA

const char EVE_CAM_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width,initial-scale=1">
  <title>EVE AI - Node 4 HD Vision</title>
  <style>
    body { background:#050b14; color:#00f3ff; font-family:monospace; text-align:center; padding:14px; margin:0; }
    .stage { display:inline-flex; align-items:center; justify-content:center; border:2px solid #00f3ff; border-radius:12px; padding:12px; background:#0a1526; box-shadow:0 0 20px rgba(0,243,255,0.2); width:520px; height:520px; max-width:90vw; max-height:90vw; overflow:hidden; }
    img { max-width:480px; max-height:480px; width:100%; height:auto; border-radius:6px; display:block; transition:transform 0.25s ease; }
    .stat { color:#7dd3fc; font-size:13px; margin:6px 0 10px; }
    .row { margin:6px 0; }
    button { background:#082f49; color:#00f3ff; border:1px solid #00f3ff; padding:8px 12px; margin:3px; border-radius:6px; cursor:pointer; font-family:monospace; font-size:13px; }
    button:hover, button.active { background:#00f3ff; color:#050b14; font-weight:bold; }
  </style>
</head>
<body>
  <h2>EVE AI // NODE 4 HD VISION CORE</h2>
  <div class="stat" id="st">Connecting to OV2640 HD optical sensor...</div>
  <div class="stage"><img id="v" src="/capture" alt="Loading Camera..."></div>
  <div class="row">
    <button onclick="setRot(0)" id="r0">0&deg; UP</button>
    <button onclick="setRot(90)" id="r90">90&deg; RIGHT</button>
    <button onclick="setRot(180)" id="r180">180&deg; DOWN</button>
    <button onclick="setRot(270)" id="r270">270&deg; LEFT</button>
    <button onclick="stepRot()">ROTATE 90&deg; &#8635;</button>
  </div>
  <div class="row">
    <button onclick="live=!live;if(live)tick();">PAUSE / RESUME</button>
    <button onclick="fetch('/flip')">FLIP V</button>
    <button onclick="fetch('/mirror')">MIRROR H</button>
    <button onclick="fetch('/hd')">HD / FAST</button>
    <button onclick="fetch('/flash')">FLASH LED</button>
  </div>
  <script>
    let live = true, frames = 0, deg = 0;
    const im = document.getElementById("v");
    const st = document.getElementById("st");
    function applyRot(d) {
      deg = ((d % 360) + 360) % 360;
      im.style.transform = "rotate(" + deg + "deg)";
      [0,90,180,270].forEach(a => {
        const b = document.getElementById("r" + a);
        if (b) b.className = (a === deg) ? "active" : "";
      });
    }
    function setRot(d) {
      applyRot(d);
      fetch("/rotate?deg=" + deg).catch(()=>{});
    }
    function stepRot() {
      setRot((deg + 90) % 360);
    }
    fetch("/status").then(r=>r.json()).then(j=>{ if(j.rot!==undefined) applyRot(j.rot); }).catch(()=>{});
    function tick(){ if(live) im.src = "/capture?t=" + Date.now(); }
    im.onload = () => {
      frames++;
      st.innerText = "HD STREAM ONLINE | ROT: " + deg + " deg | FRAMES: " + frames + " | RES: " + im.naturalWidth + "x" + im.naturalHeight;
      setTimeout(tick, 110);
    };
    im.onerror = () => {
      st.innerText = "SYNCING FRAME...";
      setTimeout(tick, 500);
    };
    applyRot(0);
  </script>
</body>
</html>
)rawliteral";

bool setupOv2640Sensor() {
  esp_log_level_set("cam_hal", ESP_LOG_NONE);
  esp_log_level_set("esp_camera", ESP_LOG_ERROR);

  camera_config_t cfg;
  cfg.ledc_channel = LEDC_CHANNEL_0;
  cfg.ledc_timer   = LEDC_TIMER_0;
  cfg.pin_d0       = 5;
  cfg.pin_d1       = 18;
  cfg.pin_d2       = 19;
  cfg.pin_d3       = 21;
  cfg.pin_d4       = 36;
  cfg.pin_d5       = 39;
  cfg.pin_d6       = 34;
  cfg.pin_d7       = 35;
  cfg.pin_xclk     = 0;
  cfg.pin_pclk     = 22;
  cfg.pin_vsync    = 25;
  cfg.pin_href     = 23;
  cfg.pin_sccb_sda = 26;
  cfg.pin_sccb_scl = 27;
  cfg.pin_pwdn     = 32;
  cfg.pin_reset    = -1;
  cfg.xclk_freq_hz = 20000000;
  cfg.pixel_format = PIXFORMAT_JPEG;

  pinMode(32, OUTPUT);
  digitalWrite(32, HIGH);
  delay(20);
  digitalWrite(32, LOW);
  delay(20);

  if (psramFound()) {
    cfg.frame_size   = FRAMESIZE_VGA; // 640x480 High Clarity
    cfg.jpeg_quality = 9;             // Crisp HD JPEG quality
    cfg.fb_count     = 2;
    cfg.fb_location  = CAMERA_FB_IN_PSRAM;
    cfg.grab_mode    = CAMERA_GRAB_LATEST;
  } else {
    cfg.frame_size   = FRAMESIZE_VGA;
    cfg.jpeg_quality = 10;
    cfg.fb_count     = 1;
    cfg.fb_location  = CAMERA_FB_IN_DRAM;
    cfg.grab_mode    = CAMERA_GRAB_WHEN_EMPTY;
  }

  if (esp_camera_init(&cfg) != ESP_OK) {
    cfg.frame_size   = FRAMESIZE_CIF;
    cfg.jpeg_quality = 10;
    cfg.fb_count     = 1;
    cfg.fb_location  = CAMERA_FB_IN_DRAM;
    cfg.grab_mode    = CAMERA_GRAB_WHEN_EMPTY;
    if (esp_camera_init(&cfg) != ESP_OK) return false;
  }

  sensor_t *s = esp_camera_sensor_get();
  if (s) {
    s->set_vflip(s, vFlipState);
    s->set_hmirror(s, hMirrorState);
    s->set_brightness(s, 1);
    s->set_contrast(s, 1);
    s->set_saturation(s, 1);
    s->set_whitebal(s, 1);
    s->set_awb_gain(s, 1);
    s->set_exposure_ctrl(s, 1);
    s->set_aec2(s, 1);
    s->set_gain_ctrl(s, 1);
    s->set_lenc(s, 1);
  }

  camera_fb_t *warmup = esp_camera_fb_get();
  if (warmup) esp_camera_fb_return(warmup);

  return true;
}

void onRootPage() {
  visionServer.sendHeader("Access-Control-Allow-Origin", "*");
  visionServer.send_P(200, "text/html", EVE_CAM_HTML);
}

void onStatusJson() {
  String ip = (WiFi.getMode() == WIFI_AP) ? WiFi.softAPIP().toString() : WiFi.localIP().toString();
  String payload = "{\"node\":4,\"status\":\"online\",\"cam_ok\":" + String(camReady ? "true" : "false") +
                   ",\"rot\":" + String(rotAngle) + ",\"ip\":\"" + ip + "\"}";
  visionServer.sendHeader("Access-Control-Allow-Origin", "*");
  visionServer.send(200, "application/json", payload);
}

void onRotateAngle() {
  if (visionServer.hasArg("deg")) {
    int d = visionServer.arg("deg").toInt();
    rotAngle = ((d % 360) + 360) % 360;
  } else {
    rotAngle = (rotAngle + 90) % 360;
  }
  visionServer.sendHeader("Access-Control-Allow-Origin", "*");
  visionServer.send(200, "text/plain", String(rotAngle));
}

void onToggleFlash() {
  flashEnabled = !flashEnabled;
  digitalWrite(CAM_FLASH_PIN, flashEnabled ? HIGH : LOW);
  visionServer.sendHeader("Access-Control-Allow-Origin", "*");
  visionServer.send(200, "text/plain", flashEnabled ? "ON" : "OFF");
}

void onFlipVertical() {
  vFlipState = !vFlipState;
  sensor_t *s = esp_camera_sensor_get();
  if (s) s->set_vflip(s, vFlipState);
  visionServer.sendHeader("Access-Control-Allow-Origin", "*");
  visionServer.send(200, "text/plain", vFlipState ? "VFLIP_ON" : "VFLIP_OFF");
}

void onMirrorHorizontal() {
  hMirrorState = !hMirrorState;
  sensor_t *s = esp_camera_sensor_get();
  if (s) s->set_hmirror(s, hMirrorState);
  visionServer.sendHeader("Access-Control-Allow-Origin", "*");
  visionServer.send(200, "text/plain", hMirrorState ? "MIRROR_ON" : "MIRROR_OFF");
}

void onToggleHd() {
  hdMode = !hdMode;
  sensor_t *s = esp_camera_sensor_get();
  if (s) {
    if (psramFound()) {
      s->set_framesize(s, hdMode ? FRAMESIZE_SVGA : FRAMESIZE_VGA);
      s->set_quality(s, hdMode ? 8 : 10);
    } else {
      s->set_framesize(s, hdMode ? FRAMESIZE_VGA : FRAMESIZE_CIF);
      s->set_quality(s, hdMode ? 10 : 12);
    }
  }
  visionServer.sendHeader("Access-Control-Allow-Origin", "*");
  visionServer.send(200, "text/plain", hdMode ? "HD_MODE" : "FAST_MODE");
}

void onCaptureJpeg() {
  if (!camReady) {
    visionServer.send(503, "text/plain", "CAM_NOT_READY");
    return;
  }

  camera_fb_t *frame = esp_camera_fb_get();
  if (!frame || frame->len == 0) {
    if (frame) esp_camera_fb_return(frame);
    delay(30);
    frame = esp_camera_fb_get();
  }

  if (!frame || frame->len == 0) {
    if (frame) esp_camera_fb_return(frame);
    visionServer.send(500, "text/plain", "CAPTURE_ERROR");
    return;
  }

  visionServer.sendHeader("Access-Control-Allow-Origin", "*");
  visionServer.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
  visionServer.send_P(200, "image/jpeg", (const char *)frame->buf, frame->len);
  esp_camera_fb_return(frame);
}

bool waitForWifiConnect(int maxHalfSeconds) {
  int ticks = 0;
  while (WiFi.status() != WL_CONNECTED && ticks < maxHalfSeconds) {
    delay(500);
    Serial.print(".");
    digitalWrite(CAM_RED_LED, !digitalRead(CAM_RED_LED));
    ticks++;
  }
  Serial.println();
  return (WiFi.status() == WL_CONNECTED);
}

bool connectToHomeWifi() {
  if (WIFI_SSID[0] == '\0') return false;
  WiFi.persistent(false);
  WiFi.disconnect(true);
  delay(200);

  WiFi.mode(WIFI_STA);
  WiFi.setMinSecurity(WIFI_AUTH_WEP);
  WiFi.setSleep(false);

  wifi_config_t staCfg;
  if (esp_wifi_get_config(WIFI_IF_STA, &staCfg) == ESP_OK) {
    staCfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    esp_wifi_set_config(WIFI_IF_STA, &staCfg);
  }

  Serial.printf("[WIFI] Connecting to \"%s\"", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  return waitForWifiConnect(28);
}

void setup() {
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);
  esp_log_level_set("cam_hal", ESP_LOG_NONE);

  Serial.begin(115200);
  delay(500);

  pinMode(CAM_FLASH_PIN, OUTPUT);
  pinMode(CAM_RED_LED, OUTPUT);
  digitalWrite(CAM_FLASH_PIN, LOW);
  digitalWrite(CAM_RED_LED, HIGH);

  camReady = setupOv2640Sensor();

  String myIp;
  if (connectToHomeWifi()) {
    digitalWrite(CAM_RED_LED, LOW);
    myIp = WiFi.localIP().toString();
    Serial.printf("[OK] Connected to \"%s\"! IP: %s\n", WIFI_SSID, myIp.c_str());
  } else {
    WiFi.mode(WIFI_AP);
    if (EVE_AP_SSID[0] != '\0' && strlen(EVE_AP_PASS) >= 8) {
      WiFi.softAP(EVE_AP_SSID, EVE_AP_PASS);
    } else {
      Serial.println("[CONFIG] Configure Wi-Fi or a password-protected AP in eve_config.h");
      WiFi.mode(WIFI_OFF);
    }
    myIp = WiFi.softAPIP().toString();
  }

  digitalWrite(CAM_FLASH_PIN, HIGH);
  delay(70);
  digitalWrite(CAM_FLASH_PIN, LOW);

  visionServer.on("/", HTTP_GET, onRootPage);
  visionServer.on("/status", HTTP_GET, onStatusJson);
  visionServer.on("/rotate", HTTP_GET, onRotateAngle);
  visionServer.on("/flash", HTTP_GET, onToggleFlash);
  visionServer.on("/flip", HTTP_GET, onFlipVertical);
  visionServer.on("/mirror", HTTP_GET, onMirrorHorizontal);
  visionServer.on("/hd", HTTP_GET, onToggleHd);
  visionServer.on("/capture", HTTP_GET, onCaptureJpeg);
  visionServer.begin();

  Serial.println("==============================================");
  Serial.printf("WEB DASHBOARD : http://%s/\n", myIp.c_str());
  Serial.printf("SNAPSHOT URL  : http://%s/capture\n", myIp.c_str());
  Serial.println("==============================================");
}

void loop() {
  visionServer.handleClient();
}