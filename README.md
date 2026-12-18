# E.V.E

**Distributed embedded instrumentation · Real-time monitoring · Computer vision · 3D human-machine interface**

E.V.E is a working experimental ESP32 sensor network and Ubuntu edge-host application. It combines environmental measurement, smart access, safety monitoring, a holographic interface, speech synthesis and optional Telegram notifications.

[v2.0 — current prototype](versions/v2.0/) · [v1.0 — archived prototype](versions/v1.0/) · [Engineering notes](docs/engineering-notes.md)

## Physical prototype — v2.0

<p align="center">
  <img src="docs/images/01-prototype.jpg" alt="E.V.E v2.0 full prototype on a workbench, with three ESP32 breadboards and the Ubuntu laptop" width="850">
</p>

*Report Figure 1 — Full system setup.* Node 1 is on the left, Node 2 at the front right and Node 3 at the rear right. The laptop is the edge host, running the backend and 3D dashboard. A power bank and 5 V cooling fan complete the breadboard prototype. The camera preview and personal speech/status area are masked.

## System architecture

```mermaid
flowchart TD
  N1["Node 1 · Climate / soil / cooling"] -->|"ESP-NOW · 2.4 GHz"| N3["Node 3 · Master gateway / safety hub"]
  N2["Node 2 · Smart access / proximity"] -->|"ESP-NOW · 2.4 GHz"| N3
  N3 -->|"USB UART · 115200 bps / JSON"| CORE["Ubuntu · Python / FastAPI backend"]
  CAM["Built-in webcam"] -->|"OpenCV · local frames"| CORE
  CORE -->|"WebSocket telemetry + speech"| HMI["Three.js holographic dashboard"]
  CORE -->|"Optional alerts and commands"| TG["Telegram · E.V.E Supreme"]
```

*Derived from report Figure 2; personal device identifiers are omitted.* The measurement chain runs from transduction and local conditioning to ESP-NOW, serial telemetry and edge processing.

### The three hardware nodes

| Node 1 — Climate & soil | Node 2 — Smart access | Node 3 — Master & safety |
| :---: | :---: | :---: |
| <img src="docs/images/node-1.jpg" alt="Node 1 breadboard, soil probe and fan" width="255"> | <img src="docs/images/node-2.jpg" alt="Node 2 breadboard with RFID and ultrasonic sensor" width="255"> | <img src="docs/images/node-3.jpg" alt="Node 3 gateway and safety-sensor breadboard" width="255"> |
| DHT11, soil moisture, cooling relay and fan | MFRC522 RFID, HC-SR04, IR beam, IR remote, touch, SG90 servo | MQ-2 gas, IR flame, IMU, ESP-NOW receiver and USB gateway |

*Report Figure 3 — close-up crops from the full prototype photograph, in report order (a), (b), (c).*

## Version evolution: v1.0 → v2.0

| Engineering aspect | v1.0 | v2.0 |
|---|---|---|
| Embedded topology | **4 ESP32 nodes**; Node 4 is dedicated vision | **3 ESP32 nodes**; host takes over vision |
| Optical capture | ESP32-CAM snapshots over Wi-Fi | Built-in Ubuntu webcam; OpenCV requests 640 × 480 at 20 FPS |
| Safety instrumentation | Gas, flame and MPU6050 motion on Node 1 | MQ-2, flame and auto-identifying IMU on Node 3 |
| I2C topology | Node 1 OLED and IMU share `Wire` | Node 3 OLED on `Wire`; IMU isolated on `Wire1` |
| Cooling control | Active-LOW relay; 31°C threshold; driven OFF state; gas-triggered ventilation | 26°C set-point with 0.8°C hysteresis; High-Z OFF; temperature-based fan control |
| Gate control (SG90) | 0° / 90°, 500–2400 µs mapped range; PWM cleared after 700 ms | 15° / 105°, 600–2300 µs mapped range; PWM detached and pin driven LOW after 550 ms |
| RFID fault recovery | Recovery function and periodic watchdog already present in archived firmware | Recovery and watchdog retained; revised servo PWM handling reduces a source of disturbance |
| Telemetry transport | ESP-NOW → Node 3 → USB JSON at 115,200 bps | Same transport; gateway merges local safety readings and provides IMU / gas-limit status |
| HUD and voice | Four-node dashboard, Three.js avatar, Edge TTS | Three-node measurement dashboard, local camera popup, tab coordination and Edge TTS |
| Telegram / face ID | YuNet + SFace; known/unknown events, alerts and photo requests | Same capability with revised local capture and telemetry grouping |

**Why v2.0 matters:** this is a reliability-focused redesign, not simply the removal of a node. It removes the network-dependent camera path, consolidates safety acquisition and improves electrical conditioning and actuator/peripheral handling. The historical engineering report documents the development faults; the comparison above also checks the two supplied firmware snapshots, which already share some recovery and transport features.

## Live operation — v2.0

### Desktop interface

<p align="center">
  <img src="docs/images/02-desktop-hud.png" alt="E.V.E desktop interface with cyan holographic avatar and live telemetry panels" width="960">
</p>

*Report Figure 4 — Desktop 3D HUD.* The left side displays climate/soil, safety and access telemetry and controls the local vision feed. The right side displays USB status, avatar expression and speech controls, and Telegram functions. Private camera content, identity labels and speech text have been covered.

### Telegram notifications and interaction

<table>
  <tr>
    <th>Recognized participant</th>
    <th>Unknown-person system report</th>
  </tr>
  <tr>
    <td valign="top" align="center"><img src="docs/images/03-telegram-access.png" alt="Redacted Telegram recognized-person access log and interactive reply buttons" width="320"></td>
    <td valign="top" align="center"><img src="docs/images/04-telegram-alert.png" alt="Redacted Telegram unknown-person report containing all three nodes' telemetry" width="320"></td>
  </tr>
  <tr>
    <td valign="top"><strong>Report Figure 5.</strong> A recognized face triggers an access log with a displayed match value (91% in this example), gate status and command buttons. The private frame, name and event timestamp have been removed.</td>
    <td valign="top"><strong>Report Figure 6.</strong> An unknown face triggers an E.V.E Supreme report containing the event, vision state, climate, safety and access telemetry. The timestamp and unrelated camera/phone content have been removed.</td>
  </tr>
</table>

The three Telegram reply commands are **Live Summary**, **Live Photo** and **EVE Supreme**. Face-match percentages are application-displayed match scores, not measured recognition accuracy or a guarantee of identity.

### Observed engineering verification

Selected readings from the supplied live screenshots (report §7.1):

| Measurement | Desktop HUD | Telegram system report |
|---|---:|---:|
| Temperature | 21.8°C | 21.8°C |
| Relative humidity | 67% | 67% |
| Soil moisture indication | 82% | 0% (dry) |
| MQ-2 gas (raw reading) | 1179 | 1142; limit 1730 |
| Visitor distance | 58 cm | 28 cm |
| Fan, flame, gate | OFF / SAFE / LOCKED | OFF / SAFE / LOCKED |

These are **separate snapshots**, not simultaneous reference-instrument measurements. The gas values are indicated ADC readings, not calibrated concentration; the differing soil/distance readings do not establish measurement error. The original report describes functional testing, but calibration curves, quantified uncertainty, repeatability and PCB implementation remain future work.

## Repository layout

```text
EVE/
├── README.md
├── docs/
│   ├── engineering-notes.md
│   └── images/                  # Redacted v2.0 prototype evidence
└── versions/
    ├── v1.0/                    # 4-node ESP32-CAM archive
    └── v2.0/                    # 3-node laptop-vision archive
        ├── firmware/
        ├── eve_brain_backend/
        ├── eve_3d_web/
        ├── faces_db/            # Empty; local-only
        ├── vision_models/       # Empty; obtain upstream files if required
        ├── requirements.txt
        └── start_eve.sh
```

## Getting started

Choose a version and follow its setup instructions: [v2.0](versions/v2.0/README.md) (recommended for the current prototype) or [v1.0](versions/v1.0/README.md) (historical).

Both snapshots are independent: configure the gateway MAC and authorized RFID UID in ignored local firmware headers, install Python dependencies, then configure optional Telegram and face recognition locally. The backend is bound to localhost for the publication copies.

## Privacy and project status

This repository contains the sanitized source snapshots and redacted v2.0 documentary evidence. The original engineering report and original screenshots are not included because they contain identifiers. Real faces, face data, private bot and Wi-Fi settings, hardware IDs, locally learned remote codes, generated speech, virtual environments and third-party model binaries are excluded.

All private configuration values must be supplied locally. Automatic notifications and face identification are disabled by default; only enroll consenting participants. Treat the prototype as an educational system, not a production access-control or certified safety system. Do not expose the experimental services to untrusted networks.

The public packaging was statically checked, but the hardware and live Telegram/vision paths have not been retested after redaction and configuration changes. No software license is asserted here; the owner can choose one before inviting external reuse.
