# Engineering notes — E.V.E v1.0 and v2.0

Based on the supplied Measurements Engineering report (v2.0) and the two supplied source snapshots. The original report is retained privately; its figure references below identify the source of the public, redacted evidence.

## Source reconciliation

- Report §1.3 (Table 1) and §6 describe the fault analysis from development. Inspection of the delivered v1.0 snapshot shows newline-delimited JSON USB transport at 115,200 bps and RFID recovery/watchdog already present. The archived v1.0 servo routine already sends a mapped PWM command directly, rather than the historical 15 ms step loop described in the report. These features are therefore described as retained or refined, not invented in v2.0.
- Report §2 and §3 assign the safety sensors to Node 3 in v2.0. The v1.0 firmware locates them on Node 1 (including its shared I2C IMU path); the v2.0 gateway uses `Wire` for OLED and `Wire1` for IMU.
- The quoted relay/servo issues are documented observations from development, not independent measurements performed on the archive by the publication packager.

## Measurement and conditioning

| Channel | Transducer | v2.0 acquisition / processing |
|---|---|---|
| Air temperature / humidity | DHT11 | Node 1; D4; threshold 26°C, 0.8°C hysteresis |
| Soil moisture | Analog probe | Node 1; ADC1 (D32) |
| Proximity | HC-SR04 | Node 2; ultrasonic ToF and exponential smoothing |
| Gate state / interaction | IR beam, RFID, touch and remote | Node 2; digital/status events and servo command |
| Gas | MQ-2 | Node 3; ADC1 (D34), dynamic baseline with threshold |
| Flame | IR flame sensor | Node 3; digital input D35 |
| Tamper | 6-axis ITG/MPU IMU | Node 3; separate Wire1 bus, device identification |
| Vision | Laptop webcam | OpenCV capture; optional confidence-gated YuNet/SFace identification |

## Fault mitigation described in report §6

| Reported symptom | v2.0 documented response |
|---|---|
| Active-LOW relay remains ON | Logic supplied at 3.3 V; 5 V fan load kept on relay contacts; High-Z GPIO OFF |
| Servo jitters / locks at end stop | Revised gate angles and pulse mapping; attach on demand; detach after 550 ms |
| RFID fails after servo current surge | Deterministic reinitialization and health watchdog; retained in v2.0 |
| Wi-Fi camera lag and I2C stalls | Direct local webcam; separate OLED / IMU buses on master |

These are the report's implemented remedies, not universal electrical design recommendations. Validate actual modules, supply and pin ratings, and wiring against their documentation before building. In particular, analog sensor outputs must remain within the ESP32 ADC input limits. The supplied breadboard prototype is not a certified alarm or access system.

## Media mapping

| Public image | Original report reference | What it demonstrates |
|---|---|---|
| `images/01-prototype.jpg` | Fig. 1 | Complete three-node setup with Ubuntu host |
| `images/node-1.jpg`, `node-2.jpg`, `node-3.jpg` | Fig. 3 | Physical assembly crops, in a/b/c order |
| `images/02-desktop-hud.png` | Fig. 4 | Live telemetry, avatar and interaction controls |
| `images/03-telegram-access.png` | Fig. 5 | Recognized-person event and same-screenshot reply buttons |
| `images/04-telegram-alert.png` | Fig. 6 | Unknown-person alert and complete three-node snapshot |

Figure 2 is represented by a Mermaid diagram in the main README without the hardware MAC. Figure 7 is represented by the fault-mitigation table above, not republished as a wiring instruction. All evidence images are original project captures with crops and irreversible privacy masks; no telemetry values were fabricated.

## Limits and next work

The report's live snapshots demonstrate functionality end to end; they do not quantify camera latency reductions or statistically validate face identification, sensor calibration or system reliability. Calibration against reference instruments, uncertainty/repeatability measurements and a custom PCB are identified as next work. The current sanitized files have not been run on the actual hardware after changes.

## Public snapshot changes

- Actual gateway MAC addresses, RFID UID and predefined remote commands removed; ignored firmware-header templates provided.
- Telegram secrets and user settings removed; ignored JSON templates provided. Incoming Telegram commands restricted to the configured chat.
- Loopback bind, disabled-by-default face ID/automatic alerts, and protected local configuration-file permissions.
- Private face database and generated speech removed; E.V.E avatar textures retained. Source screenshots cropped and masked; the original report is excluded.
- Third-party model binaries, the vendored Three.js bundle and virtual environments excluded; installation instructions provided.
- No license chosen on behalf of the project owner.
