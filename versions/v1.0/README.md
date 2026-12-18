# E.V.E — v1.0

E.V.E is an experimental distributed embedded system with an Ubuntu-hosted Python backend and a Three.js holographic dashboard. Version 1.0 connects four ESP32 hardware nodes for live telemetry, alerts, interaction and optional computer vision.

## Architecture

```mermaid
flowchart LR
  N1[Node 1: Environment and safety] -->|ESP-NOW| N3[Node 3: Gateway]
  N2[Node 2: Access and interaction] -->|ESP-NOW| N3
  N3 -->|USB serial 115200| Core[Python / FastAPI backend]
  N4[Node 4: ESP32-CAM] -->|HTTP snapshots| Core
  Core -->|WebSocket| UI[3D web dashboard]
  Core -->|Optional| TG[Telegram alerts]
```

| Component | Purpose |
|---|---|
| Node 1 | DHT11, gas, flame, soil moisture and motion sensing; temperature-controlled fan |
| Node 2 | RFID, IR remote learning, ultrasonic proximity, touch, gate servo and OLED |
| Node 3 | Receives sensor messages, displays status and forwards JSON over USB |
| Node 4 | ESP32-CAM snapshots, rotation, mirror, flash and HD controls |
| Backend | Serial processing, FastAPI, speech synthesis, optional vision and Telegram |
| Web UI | Animated E.V.E avatar, status dashboard, camera controls and voice feedback |

## Get started on Ubuntu

Use Python 3 with a compatible version of OpenCV, NumPy and the other dependencies. Dependency versions are not locked in this public snapshot.

```bash
python3 -m venv .venv
source .venv/bin/activate
python -m pip install -r requirements.txt
cp eve_brain_backend/alert_config.example.json eve_brain_backend/alert_config.json
chmod 600 eve_brain_backend/alert_config.json
./start_eve.sh
```

Open http://127.0.0.1:8000. The server binds to loopback by default. If USB serial access is denied, check device permissions and use the appropriate local serial group.

### Firmware setup

Open each sketch in Arduino IDE with the ESP32 board package. The original sketches use ESP-NOW, Wire and ESP32 board libraries, plus Adafruit GFX, Adafruit SSD1306, DHT sensor library and MFRC522. Node 4 targets AI Thinker ESP32-CAM.

1. Flash Node 3 first and obtain its station MAC from the display/serial output.
2. In the Node 1 and Node 2 sketch directories, copy `eve_config.example.h` to `eve_config.h`, then set the correct six-byte gateway MAC.
3. In Node 2's private config, set your own authorized RFID UID. Learn your own remote with the built-in remote-learning mode; no previously configured remote codes are included.
4. In Node 4's sketch directory, copy `eve_config.example.h` to `eve_config.h`, fill in your local Wi-Fi details and, optionally, a unique recovery AP name/password. Use the camera IP printed over serial in the dashboard configuration.
5. Connect Node 3 to Ubuntu over USB and start the backend.

### Optional services

- Telegram: create your own bot and specify its token and authorized chat ID in the dashboard settings or private JSON file. The backend accepts incoming bot commands only from the configured chat.
- Vision: optional; obtain the YuNet (`face_detection_yunet_2023mar.onnx`) and SFace (`face_recognition_sface_2021dec.onnx`) model files from the OpenCV Zoo upstream distributions. Put them in `vision_models/` after reviewing their terms. Add images of consenting participants to your local `faces_db/`; no real face images are distributed.
- Three.js: the page supports the existing r128 CDN fallback. For offline use, place a legitimate r128 `three.min.js` distribution in `eve_3d_web/`.
- Speech synthesis uses Edge TTS and requires connectivity.

## Privacy and security

This is a sanitized source snapshot, not the private backup. Wi-Fi and Telegram credentials, chat IDs, personal hardware addresses, RFID identifiers, private face images, generated audio and the original virtual environment are excluded. Local settings are ignored by Git. The E.V.E avatar artwork is retained with metadata stripped.

The camera firmware and local web interface are experimental and do not implement full production-grade authentication. Keep them on a trusted, isolated network, do not port-forward them, and use only with consent. Face recognition, automatic alerts and the recovery AP are opt-in. This prototype is not a certified safety or security system.

## Repository scope

The firmware, backend and dashboard are preserved as an archival v1.0 snapshot with privacy-safe publication settings. No third-party model binaries or dependency packages are redistributed. Full hardware, camera and Telegram integration testing requires the original devices and user-provided configurations.

See the [main project README](../../README.md) for illustrated v2.0 evidence and the version comparison.
