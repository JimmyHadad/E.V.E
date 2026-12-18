# E.V.E v2.0 — Three-node measurement system

This version consolidates gas, flame and IMU sensing on the master gateway and uses the Ubuntu host's local webcam instead of the ESP32-CAM node. See the [main project README](../../README.md) for the illustrated evolution, prototype and telemetry evidence.

## Architecture

- Node 1: DHT11, analog soil moisture, cooling relay, fan and local OLED.
- Node 2: RFID, proximity, IR beam, IR remote, touch, servo gate and local OLED.
- Node 3: ESP-NOW master, JSON USB serial, MQ-2, IR flame, IMU and local OLED.
- Edge host: FastAPI, OpenCV webcam/optional YuNet + SFace, WebSocket dashboard, Edge TTS and optional Telegram.

## Ubuntu setup

From this version directory:

```bash
python3 -m venv .venv
source .venv/bin/activate
python -m pip install -r requirements.txt
cp eve_brain_backend/alert_config.example.json eve_brain_backend/alert_config.json
chmod 600 eve_brain_backend/alert_config.json
./start_eve.sh
```

Open http://127.0.0.1:8000. If the serial port or camera is inaccessible, check local USB/video device permissions. The original report used Ubuntu 22.04 LTS; dependency versions in this cleaned release are not locked.

### Firmware

Use Arduino IDE with the ESP32 boards package supporting the sketch's current ESP32 API (the Node 2 sketch uses pin-based LEDC attach/detach). Install Adafruit GFX, Adafruit SSD1306, DHT sensor library and MFRC522 as required by the sketches.

1. Flash Node 3 and read its station MAC from its serial output or OLED.
2. Copy `eve_config.example.h` to `eve_config.h` inside the Node 1 and Node 2 sketch folders.
3. Set the actual gateway MAC in each local header, and set your own authorized RFID UID in the Node 2 header; learn the remote codes locally using the firmware's built-in learning mode.
4. Flash Nodes 1 and 2. Connect Node 3 to the host via USB at 115,200 bps.

Neither the original gateway MAC nor the authorized tag UID is distributed. Never commit local headers or actual credentials.

### Vision and Telegram

- The dashboard selects the local webcam; it requests 640 × 480 frames at 20 FPS. Actual settings depend on the camera and driver.
- For optional face recognition, obtain the upstream OpenCV Zoo YuNet (`face_detection_yunet_2023mar.onnx`) and SFace (`face_recognition_sface_2021dec.onnx`) files under their applicable terms, and put them in `vision_models/`.
- Use the enrollment controls only with consent, or add local consented images to `faces_db/`. Face recognition is disabled by default.
- Configure a fresh Telegram bot token and authorized chat ID if wanted. Commands are accepted only from that configured chat. Auto-alerts are disabled by default.
- The page has an existing r128 Three.js CDN fallback; for offline use put a legitimate local r128 `three.min.js` distribution in `eve_3d_web/`. Edge TTS needs network access.

## Reliability changes

The supplied engineering report discusses relay latch-up, servo lock-up, RFID brownout and shared-bus stalls. This version's firmware uses a high-impedance relay OFF state, revised servo pulse and detach logic, RFID recovery/watchdog, and separate I2C buses on Node 3. See [engineering notes](../../docs/engineering-notes.md).

The dashboard is local-only by default. The experimental camera/HTTP interfaces are not hardened or production-authenticated. Do not expose them to untrusted networks. The code was statically validated, not flashed/retested after packaging.
