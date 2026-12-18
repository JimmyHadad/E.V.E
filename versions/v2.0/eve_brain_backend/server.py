#!/usr/bin/env python3
import asyncio, glob, hashlib, json, os, threading, time, urllib.parse, urllib.request
from typing import Dict, Any, Optional, List, Tuple
import cv2, numpy as np, serial, edge_tts
from fastapi import FastAPI, WebSocket, Query, Body
from fastapi.responses import FileResponse, JSONResponse, Response
from fastapi.staticfiles import StaticFiles

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_DIR = os.path.abspath(os.path.join(BASE_DIR, ".."))
WEB_DIR = os.path.join(PROJECT_DIR, "eve_3d_web")
AUDIO_DIR = os.path.join(WEB_DIR, "audio_cache")
FACES_DB_DIR = os.path.join(PROJECT_DIR, "faces_db")
MODELS_DIR = os.path.join(PROJECT_DIR, "vision_models")
CONFIG_PATH = os.path.join(BASE_DIR, "alert_config.json")
EVE_VOICE = "en-US-AriaNeural"

os.makedirs(AUDIO_DIR, exist_ok=True)
os.makedirs(FACES_DB_DIR, exist_ok=True)

PHRASES = {
    "online":       "Eve system fully online. All three hardware nodes and laptop facial recognition are ready.",
    "creator_card": "Welcome back, Creator. Identification card verified. Opening the smart security gate now.",
    "creator_rem":  "Welcome back, Creator. Remote command verified. Opening the smart security gate now.",
    "deny":         "Access denied! Unauthorized identification card detected at Node 2! Step away from the gate immediately!",
    "breach":       "Intrusion alert! The infrared perimeter beam was crossed while the security gate is locked!",
    "lockdown":     "Emergency lockdown mode activated. All gate access is now restricted.",
    "visitor":      "Attention: a visitor is standing at the entrance. Please scan your identification card.",
    "fire":         "Critical emergency on Node 3 Master Hub! Flame sensor triggered! Fire hazard detected in the sector!",
    "gas":          "Warning on Node 3 Master Hub! High gas or smoke concentration detected!",
    "tamper":       "Warning on Node 3 Master Hub! Unusual vibration or physical tampering detected by the motion sensor!",
    "fan_on":       "Environmental notice on Node 1: high temperature detected. Cooling fan activated automatically.",
    "soil_dry":     "Botanical alert on Node 1: plant soil moisture is critically low and needs water now.",
    "supreme_msg":  "Eve Supreme protocol engaged. Capturing live camera snapshot and sending an urgent message to your phone now.",
    "phone_req":    "Incoming request from mobile. Transmitting live telemetry to your phone now.",
    "face_unknown": "Security notice! An unrecognized person was spotted by the laptop vision camera.",
}

DEFAULT_CONFIG = {
    "cam_index": 0,
    "cam_mirror": True,
    "telegram_bot_token": "",
    "telegram_chat_id": "",
    "auto_supreme_on_danger": False,
    "face_recognition_enabled": False,
}

def load_cfg() -> Dict[str, Any]:
    c = dict(DEFAULT_CONFIG)
    if os.path.exists(CONFIG_PATH):
        try:
            with open(CONFIG_PATH, "r", encoding="utf-8") as f:
                raw = json.load(f)
            for k in DEFAULT_CONFIG:
                if k in raw:
                    c[k] = raw[k]
        except Exception:
            pass
    return c

def save_cfg(new_c: Dict[str, Any]) -> Dict[str, Any]:
    c = load_cfg()
    for k in DEFAULT_CONFIG:
        if k in new_c:
            c[k] = new_c[k]
    fd = os.open(CONFIG_PATH, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        json.dump(c, f, indent=2)
    os.chmod(CONFIG_PATH, 0o600)
    return c

alert_config = load_cfg()
app = FastAPI()
app.mount("/static", StaticFiles(directory=WEB_DIR), name="static")

active_ws: Optional[WebSocket] = None
main_loop: Optional[asyncio.AbstractEventLoop] = None
tts_lock = asyncio.Lock()
speech_seq_id = 0
last_speech_by_key: Dict[str, float] = {}

n1_prev_flame = n1_prev_high_gas = n1_prev_tamper = n1_prev_fan = False
n1_prev_low_soil = True

system_state: Dict[str, Any] = {
    "serial_connected": False,
    "serial_port": "SCANNING...",
    "emotion": "neutral",
    "last_event": "SYSTEM READY",
    "cam_online": False,
    "cam_label": "LAPTOP CAM #0",
    "cam_mirror": bool(alert_config.get("cam_mirror", True)),
    "gas_threshold": 2100,
    "node3_imu": "SCANNING",
    "supreme_count": 0,
    "last_alert_status": "READY",
    "face_status": "SCANNING...",
    "enrolled_count": 0,
    "node1": {
        "online": False, "temp": 20.0, "hum": 50.0,
        "gas": 0, "flame": False, "soil": 70, "tamper": False, "fan": False, "rx_count": 0
    },
    "node2": {
        "online": False, "rfid": "NONE", "access": False,
        "dist_cm": 120.0, "door_open": False, "touch": False, "ir_code": 0, "rx_count": 0
    },
}

# ---------------- Local Laptop Camera State (Zero Network / Zero IP) ----------------
cam_lock = threading.Lock()
latest_raw_frame: Optional[np.ndarray] = None
latest_live_jpg: Optional[bytes] = None
cam_overlay_box: Optional[Tuple[int, int, int, int, str, bool, float]] = None
cam_reopen_event = threading.Event()

# ---------------- Face ID Models (YuNet + SFace) ----------------
YUNET_PATH = os.path.join(MODELS_DIR, "face_detection_yunet_2023mar.onnx")
SFACE_PATH = os.path.join(MODELS_DIR, "face_recognition_sface_2021dec.onnx")
face_detector = None
face_recognizer = None
enrolled_faces: List[Tuple[str, Any]] = []
faces_lock = threading.Lock()

def init_vision() -> bool:
    global face_detector, face_recognizer
    if not (os.path.exists(YUNET_PATH) and os.path.exists(SFACE_PATH)):
        return False
    try:
        face_detector = cv2.FaceDetectorYN.create(YUNET_PATH, "", (320, 320), 0.72, 0.3, 5000)
        face_recognizer = cv2.FaceRecognizerSF.create(SFACE_PATH, "")
        return True
    except Exception:
        return False

def reload_faces_database() -> int:
    global enrolled_faces
    if (face_detector is None or face_recognizer is None) and not init_vision():
        system_state["enrolled_count"] = 0
        return 0
    files = []
    for ext in ("*.jpg", "*.jpeg", "*.png", "*.webp", "*.JPG", "*.JPEG", "*.PNG"):
        files.extend(glob.glob(os.path.join(FACES_DB_DIR, ext)))
    new_db = []
    for fpath in sorted(files):
        img = cv2.imread(fpath)
        if img is None:
            continue
        h, w = img.shape[:2]
        if max(h, w) > 640:
            s = 640.0 / max(h, w)
            img = cv2.resize(img, (int(w * s), int(h * s)))
            h, w = img.shape[:2]
        face_detector.setInputSize((w, h))
        _, faces = face_detector.detect(img)
        if faces is not None and len(faces) > 0:
            best = max(faces, key=lambda f: f[2] * f[3])
            feat = face_recognizer.feature(face_recognizer.alignCrop(img, best))
            clean_name = os.path.splitext(os.path.basename(fpath))[0].split("_")[0].strip()
            new_db.append((clean_name, feat))
    with faces_lock:
        enrolled_faces = new_db
    system_state["enrolled_count"] = len(set(n for n, _ in new_db))
    return system_state["enrolled_count"]

def open_local_camera(preferred_idx: int) -> Tuple[Optional[cv2.VideoCapture], int]:
    candidates = [preferred_idx] + [i for i in (0, 1, 2) if i != preferred_idx]
    for idx in candidates:
        for backend in (cv2.CAP_V4L2, cv2.CAP_ANY):
            cap = cv2.VideoCapture(idx, backend)
            if cap is not None and cap.isOpened():
                cap.set(cv2.CAP_PROP_FRAME_WIDTH, 640)
                cap.set(cv2.CAP_PROP_FRAME_HEIGHT, 480)
                cap.set(cv2.CAP_PROP_FPS, 20)
                cap.set(cv2.CAP_PROP_BUFFERSIZE, 1)
                ok, _ = cap.read()
                if ok:
                    return cap, idx
            if cap is not None:
                cap.release()
    return None, preferred_idx

def camera_worker():
    global latest_raw_frame, latest_live_jpg
    cap: Optional[cv2.VideoCapture] = None
    active_idx = int(alert_config.get("cam_index", 0))
    fail_streak = 0

    while True:
        if cam_reopen_event.is_set():
            cam_reopen_event.clear()
            if cap is not None:
                cap.release()
                cap = None

        if cap is None or not cap.isOpened():
            pref = int(alert_config.get("cam_index", 0))
            cap, active_idx = open_local_camera(pref)
            if cap is None:
                system_state["cam_online"] = False
                system_state["cam_label"] = "CAM OFFLINE"
                time.sleep(2.0)
                continue
            system_state["cam_online"] = True
            system_state["cam_label"] = f"LAPTOP CAM #{active_idx}"
            fail_streak = 0

        ok, frame = cap.read()
        if not ok or frame is None:
            fail_streak += 1
            if fail_streak >= 15:
                cap.release()
                cap = None
                system_state["cam_online"] = False
                system_state["cam_label"] = "RECONNECTING..."
            time.sleep(0.05)
            continue

        fail_streak = 0
        if bool(alert_config.get("cam_mirror", True)):
            frame = cv2.flip(frame, 1)

        disp = frame.copy()
        now = time.time()
        with cam_lock:
            latest_raw_frame = frame
            box_info = cam_overlay_box

        if box_info and now < box_info[6]:
            x, y, w, h, label_txt, is_known, _ = box_info
            color = (129, 185, 16) if is_known else (95, 42, 255)
            cv2.rectangle(disp, (x, y), (x + w, y + h), color, 2)
            cv2.rectangle(disp, (x, max(0, y - 26)), (x + max(w, 150), y), color, -1)
            cv2.putText(disp, label_txt, (x + 6, max(18, y - 7)),
                        cv2.FONT_HERSHEY_SIMPLEX, 0.55, (255, 255, 255), 2)

        ok_enc, enc = cv2.imencode(".jpg", disp, [int(cv2.IMWRITE_JPEG_QUALITY), 82])
        if ok_enc:
            with cam_lock:
                latest_live_jpg = enc.tobytes()

        time.sleep(0.03)

def fetch_snap(annotated: bool = True) -> Optional[bytes]:
    with cam_lock:
        if annotated and latest_live_jpg:
            return latest_live_jpg
        raw = None if latest_raw_frame is None else latest_raw_frame.copy()
    if raw is None:
        return None
    ok, enc = cv2.imencode(".jpg", raw, [int(cv2.IMWRITE_JPEG_QUALITY), 92])
    return enc.tobytes() if ok else None

async def send_ws(payload: Dict[str, Any]):
    global active_ws
    if active_ws:
        try:
            await active_ws.send_text(json.dumps(payload))
        except Exception:
            active_ws = None

async def synth_mp3(text: str) -> str:
    d = hashlib.md5(f"{EVE_VOICE}:pure:{text}".encode("utf-8")).hexdigest()[:16]
    p = os.path.join(AUDIO_DIR, f"eve_{d}.mp3")
    if not os.path.exists(p) or os.path.getsize(p) < 500:
        await edge_tts.Communicate(text, EVE_VOICE, rate="+0%", pitch="+0Hz").save(p)
    return f"/static/audio_cache/eve_{d}.mp3"

async def trigger_speech(text: str, expr: str = "neutral", label: str = "", key: str = "", cd: float = 4.5):
    global speech_seq_id
    now = time.time()
    if key:
        if (now - last_speech_by_key.get(key, 0.0)) < cd:
            return
        last_speech_by_key[key] = now
    async with tts_lock:
        system_state["emotion"] = expr
        if label:
            system_state["last_event"] = label
        try:
            url = await asyncio.wait_for(synth_mp3(text), timeout=6.0)
        except Exception:
            return
        speech_seq_id += 1
        await send_ws({
            "type": "speech",
            "speech_id": speech_seq_id,
            "text": text,
            "audio_url": url,
            "expr": expr,
            "event_label": system_state["last_event"],
        })

def build_briefing() -> str:
    n1, n2 = system_state["node1"], system_state["node2"]
    return (
        f"System status report. On Node 1, temperature is {n1['temp']:.0f} degrees Celsius, "
        f"humidity is {n1['hum']:.0f} percent, soil moisture is {n1['soil']} percent, "
        f"and the cooling fan is {'active' if n1['fan'] else 'on standby'}. "
        f"On Node 3 Master Safety Hub, gas level is {n1['gas']}, "
        f"fire status is {'alert' if n1['flame'] else 'clear'}, "
        f"and vibration status is {'triggered' if n1['tamper'] else 'stable'}. "
        f"On Node 2, the security gate is {'open' if n2['access'] else 'locked'}, "
        f"sonar distance is {n2['dist_cm']:.0f} centimeters, "
        f"and the perimeter beam is {'crossed' if n2['door_open'] else 'secure'}."
    )

def format_tg_summary(title: str = "LIVE SENSOR SUMMARY") -> str:
    n1, n2 = system_state["node1"], system_state["node2"]
    gas_lim = int(system_state.get("gas_threshold", 2100))
    gas_st = "🚨 HIGH!" if n1["gas"] >= gas_lim else "NORMAL"
    soil_st = "⚠️ DRY" if n1["soil"] <= 20 else "OK"
    return (
        f"⚡ EVE SUPREME // SYSTEM REPORT ⚡\n"
        f"━━━━━━━━━━━━━━━━━━━━━━\n"
        f"📌 Event  : {title}\n"
        f"🕒 Time   : {time.strftime('%Y-%m-%d | %H:%M:%S')}\n"
        f"👁️ Vision : {system_state.get('face_status', 'IDLE')}\n"
        f"━━━━━━━━━━━━━━━━━━━━━━\n\n"
        f"🌿 NODE 1 — CLIMATE & SOIL\n"
        f"  • 🌡️ Temp     : {n1['temp']:.1f} °C\n"
        f"  • 💧 Humidity : {n1['hum']:.0f} %\n"
        f"  • 🌱 Soil     : {n1['soil']} % ({soil_st})\n"
        f"  • 🌀 Fan      : {'🌀 ON (ACTIVE)' if n1['fan'] else 'OFF (STANDBY)'}\n\n"
        f"🛡️ NODE 3 — MASTER & SAFETY HUB\n"
        f"  • 💨 Gas MQ-2 : {n1['gas']} / {gas_lim} ({gas_st})\n"
        f"  • 🔥 Fire     : {'🔥 FIRE DETECTED!' if n1['flame'] else '✅ SAFE'}\n"
        f"  • 📳 Tamper   : {'🚨 SHAKE ALERT!' if n1['tamper'] else '✅ STABLE'}\n\n"
        f"🔐 NODE 2 — SMART ACCESS & GATE\n"
        f"  • 🚪 Gate     : {'🔓 OPEN (90°)' if n2['access'] else '🔒 LOCKED'}\n"
        f"  • 🪪 Last Tag : {n2['rfid']}\n"
        f"  • 📏 Sonar    : {n2['dist_cm']:.0f} cm\n"
        f"  • 🚨 IR Beam  : {'🚨 CROSSED!' if n2['door_open'] else '✅ SECURE'}\n"
        f"━━━━━━━━━━━━━━━━━━━━━━"
    )

TG_KB = json.dumps({
    "keyboard": [[{"text": "📊 Live Summary"}, {"text": "📸 Live Photo"}], [{"text": "⚡ EVE Supreme"}]],
    "resize_keyboard": True,
})

def send_tg_text(tok: str, cid: str, txt: str):
    data = urllib.parse.urlencode({"chat_id": cid, "text": txt, "reply_markup": TG_KB}).encode("utf-8")
    urllib.request.urlopen(
        urllib.request.Request(f"https://api.telegram.org/bot{tok}/sendMessage", data=data, method="POST"),
        timeout=6.0,
    ).close()

def send_tg_photo(tok: str, cid: str, cap: str, jpg: bytes):
    b = f"----EveB{int(time.time()*1000)}"
    body = bytearray()
    for k, v in (("chat_id", cid), ("caption", cap), ("reply_markup", TG_KB)):
        body.extend(f"--{b}\r\nContent-Disposition: form-data; name=\"{k}\"\r\n\r\n{v}\r\n".encode("utf-8"))
    body.extend(f"--{b}\r\nContent-Disposition: form-data; name=\"photo\"; filename=\"cam.jpg\"\r\nContent-Type: image/jpeg\r\n\r\n".encode("utf-8"))
    body.extend(jpg)
    body.extend(f"\r\n--{b}--\r\n".encode("utf-8"))
    req = urllib.request.Request(
        f"https://api.telegram.org/bot{tok}/sendPhoto",
        data=bytes(body),
        headers={"Content-Type": f"multipart/form-data; boundary={b}"},
        method="POST",
    )
    urllib.request.urlopen(req, timeout=8.0).close()

def dispatch_tg_sync(reason: str, jpg_override: Optional[bytes] = None) -> str:
    tok = str(alert_config.get("telegram_bot_token", "")).strip()
    cid = str(alert_config.get("telegram_chat_id", "")).strip()
    if not (tok and cid):
        return "SUPREME ACTIVE (SET TG IN ⚙️)"
    try:
        txt = format_tg_summary(reason)
        jpg = jpg_override or fetch_snap(annotated=True)
        if jpg:
            send_tg_photo(tok, cid, txt, jpg)
            return "TG PHOTO+MSG SENT"
        send_tg_text(tok, cid, txt)
        return "TG MSG SENT"
    except Exception:
        return "TG ERR"

async def trigger_supreme(reason: str, custom_speech: str = "", jpg_override: Optional[bytes] = None):
    system_state["supreme_count"] += 1
    system_state["last_alert_status"] = "DISPATCHING..."
    await send_ws({"type": "telemetry", "state": system_state})
    asyncio.create_task(
        trigger_speech(
            custom_speech or PHRASES["supreme_msg"],
            expr="supreme",
            label=f"⚡ EVE SUPREME: {reason}",
            key=f"sup_{reason}",
            cd=4.0,
        )
    )
    st = await asyncio.get_running_loop().run_in_executor(None, dispatch_tg_sync, reason, jpg_override)
    system_state["last_alert_status"] = st
    await send_ws({"type": "telemetry", "state": system_state})

def annotate_face_jpg(orig_frame: np.ndarray, box: np.ndarray, scale: float, label_txt: str, is_known: bool) -> bytes:
    out = orig_frame.copy()
    x, y, w, h = int(box[0] / scale), int(box[1] / scale), int(box[2] / scale), int(box[3] / scale)
    color = (129, 185, 16) if is_known else (95, 42, 255)
    cv2.rectangle(out, (x, y), (x + w, y + h), color, 2)
    cv2.rectangle(out, (x, max(0, y - 26)), (x + max(w, 140), y), color, -1)
    cv2.putText(out, label_txt, (x + 6, max(18, y - 7)), cv2.FONT_HERSHEY_SIMPLEX, 0.55, (255, 255, 255), 2)
    ok, enc = cv2.imencode(".jpg", out, [int(cv2.IMWRITE_JPEG_QUALITY), 92])
    return enc.tobytes() if ok else b""

def vision_worker():
    global cam_overlay_box
    last_greet: Dict[str, float] = {}
    last_unk = 0.0
    while True:
        time.sleep(0.65)
        if not bool(alert_config.get("face_recognition_enabled", True)) or not face_detector or not face_recognizer:
            with cam_lock:
                cam_overlay_box = None
            continue
        with cam_lock:
            orig = None if latest_raw_frame is None else latest_raw_frame.copy()
        if orig is None:
            continue

        oh, ow = orig.shape[:2]
        scale = (480.0 / max(oh, ow)) if max(oh, ow) > 480 else 1.0
        frame = cv2.resize(orig, (int(ow * scale), int(oh * scale))) if scale < 1.0 else orig
        fh, fw = frame.shape[:2]
        face_detector.setInputSize((fw, fh))
        _, faces = face_detector.detect(frame)

        if faces is None or len(faces) == 0:
            with cam_lock:
                cam_overlay_box = None
            if system_state["face_status"] != "CLEAR (NO FACE)":
                system_state["face_status"] = "CLEAR (NO FACE)"
                if main_loop:
                    asyncio.run_coroutine_threadsafe(send_ws({"type": "telemetry", "state": system_state}), main_loop)
            continue

        best = max(faces, key=lambda f: f[2] * f[3])
        feat = face_recognizer.feature(face_recognizer.alignCrop(frame, best))
        best_name, best_score = "UNKNOWN", 0.0
        with faces_lock:
            db_copy = list(enrolled_faces)
        for name, rfeat in db_copy:
            sc = face_recognizer.match(feat, rfeat, cv2.FaceRecognizerSF_FR_COSINE)
            if sc > best_score:
                best_score = sc
                if sc >= 0.363:
                    best_name = name

        bx, by, bw, bh = int(best[0] / scale), int(best[1] / scale), int(best[2] / scale), int(best[3] / scale)
        now = time.time()
        tok = str(alert_config.get("telegram_bot_token", "")).strip()
        cid = str(alert_config.get("telegram_chat_id", "")).strip()

        if best_name != "UNKNOWN":
            pct = int(min(99, max(70, best_score * 100 + 35)))
            tag = f"{best_name.upper()} ({pct}%)"
            with cam_lock:
                cam_overlay_box = (bx, by, bw, bh, tag, True, now + 1.8)
            system_state["face_status"] = f"✅ {tag}"
            if (now - last_greet.get(best_name, 0.0)) > 20.0:
                last_greet[best_name] = now
                if main_loop:
                    asyncio.run_coroutine_threadsafe(
                        trigger_speech(
                            f"Welcome back, {best_name}. Facial identity verified.",
                            expr="happy",
                            label=f"👁️ FACE ID: {best_name.upper()}",
                            key=f"f_{best_name}",
                            cd=12.0,
                        ),
                        main_loop,
                    )
                if tok and cid:
                    try:
                        boxed_jpg = annotate_face_jpg(orig, best, scale, tag, True)
                        if boxed_jpg:
                            cap = (
                                f"✅ EVE ACCESS LOG // PERSON ENTERED\n"
                                f"━━━━━━━━━━━━━━━━━━━━━━\n"
                                f"👤 Name   : {best_name.upper()}\n"
                                f"🎯 Match  : {pct}% Verified Face ID\n"
                                f"🕒 Time   : {time.strftime('%Y-%m-%d | %H:%M:%S')}\n"
                                f"🚪 Gate   : {'🔓 OPEN' if system_state['node2']['access'] else '🔒 MONITORED'}\n"
                                f"━━━━━━━━━━━━━━━━━━━━━━"
                            )
                            send_tg_photo(tok, cid, cap, boxed_jpg)
                            system_state["last_alert_status"] = f"TG ENTRY SENT ({best_name.upper()})"
                    except Exception:
                        pass
        elif len(db_copy) > 0:
            with cam_lock:
                cam_overlay_box = (bx, by, bw, bh, "UNKNOWN VISITOR", False, now + 1.8)
            system_state["face_status"] = "🚨 UNKNOWN PERSON"
            if (now - last_unk) > 25.0:
                last_unk = now
                boxed_unk = annotate_face_jpg(orig, best, scale, "UNKNOWN VISITOR", False)
                if main_loop:
                    if bool(alert_config.get("auto_supreme_on_danger", True)):
                        asyncio.run_coroutine_threadsafe(
                            trigger_supreme("UNKNOWN PERSON AT CAMERA", custom_speech=PHRASES["face_unknown"], jpg_override=boxed_unk),
                            main_loop,
                        )
                    else:
                        asyncio.run_coroutine_threadsafe(
                            trigger_speech(PHRASES["face_unknown"], expr="angry", label="👁️ UNKNOWN FACE!", key="f_unk", cd=15.0),
                            main_loop,
                        )
        else:
            with cam_lock:
                cam_overlay_box = (bx, by, bw, bh, "FACE (DB EMPTY)", True, now + 1.8)
            system_state["face_status"] = "FACE DETECTED (ENROLL DB)"

        if main_loop:
            asyncio.run_coroutine_threadsafe(send_ws({"type": "telemetry", "state": system_state}), main_loop)

def tg_worker():
    offset = 0
    while True:
        tok = str(alert_config.get("telegram_bot_token", "")).strip()
        if not tok:
            time.sleep(2.5)
            continue
        try:
            with urllib.request.urlopen(f"https://api.telegram.org/bot{tok}/getUpdates?timeout=15&offset={offset}", timeout=20.0) as r:
                data = json.loads(r.read().decode("utf-8", errors="ignore"))
            for u in data.get("result", []):
                offset = u["update_id"] + 1
                m = u.get("message") or {}
                txt = str(m.get("text", "")).strip()
                cid = str((m.get("chat") or {}).get("id", ""))
                if not (cid and txt):
                    continue
                if cid != str(alert_config.get("telegram_chat_id", "")).strip():
                    continue
                if txt in ("/start", "📊 Live Summary", "/summary", "1"):
                    if main_loop:
                        asyncio.run_coroutine_threadsafe(
                            trigger_speech(PHRASES["phone_req"], expr="supreme", label="📱 PHONE: LIVE SUMMARY", key="t_sum", cd=2.0),
                            main_loop,
                        )
                    send_tg_text(tok, cid, format_tg_summary("LIVE SENSOR SUMMARY"))
                elif txt in ("📸 Live Photo", "📸 Node 4 Photo", "/photo", "2"):
                    jpg = fetch_snap(annotated=True)
                    if jpg:
                        send_tg_photo(tok, cid, f"📸 EVE Laptop Vision @ {time.strftime('%H:%M:%S')}", jpg)
                    else:
                        send_tg_text(tok, cid, "⚠️ Laptop camera offline.")
                elif txt in ("⚡ EVE Supreme", "/supreme"):
                    if main_loop:
                        asyncio.run_coroutine_threadsafe(trigger_supreme("ACTIVATED FROM PHONE"), main_loop)
                else:
                    send_tg_text(tok, cid, "⚡ EVE Ready. Tap a button below:")
        except Exception:
            time.sleep(3.0)

async def process_pkt(pkt: Dict[str, Any]):
    global n1_prev_flame, n1_prev_high_gas, n1_prev_tamper, n1_prev_fan, n1_prev_low_soil
    nid = int(pkt.get("node_id", 0))
    evt = int(pkt.get("event_type", 0))
    auto_sup = bool(alert_config.get("auto_supreme_on_danger", True))

    if nid == 3:
        if "gas_lim" in pkt:
            system_state["gas_threshold"] = int(pkt["gas_lim"])
        if "imu_type" in pkt:
            imu_ok = bool(pkt.get("imu_ok", False))
            system_state["node3_imu"] = f"{pkt['imu_type']} ({pkt.get('imu_id', '')})" if imu_ok else "NOT FOUND"
        await send_ws({"type": "telemetry", "state": system_state})
        return

    if nid == 1:
        n1 = system_state["node1"]
        fl = bool(pkt.get("flame", pkt.get("flame_detected", False)))
        gs = int(pkt.get("gas", pkt.get("gas_level", n1["gas"])))
        sl = int(pkt.get("soil", pkt.get("soil_moisture", n1["soil"])))
        tm = bool(pkt.get("tamper", pkt.get("motion_tamper", False)))
        fn = bool(pkt.get("fan", pkt.get("fan_state", False)))
        n1.update({
            "online": True,
            "temp": float(pkt.get("temp", pkt.get("temperature", n1["temp"]))),
            "hum": float(pkt.get("hum", pkt.get("humidity", n1["hum"]))),
            "gas": gs,
            "flame": fl,
            "soil": sl,
            "tamper": tm,
            "fan": fn,
            "rx_count": n1["rx_count"] + 1,
        })
        await send_ws({"type": "telemetry", "state": system_state})

        gas_lim = int(system_state.get("gas_threshold", 2100))
        hg, ls = (gs >= gas_lim), (sl <= 15)
        if fl and not n1_prev_flame:
            asyncio.create_task(trigger_supreme("FIRE ON NODE 3", PHRASES["fire"]) if auto_sup else trigger_speech(PHRASES["fire"], "fear", "N3: FIRE!", "fire", 8.0))
        elif hg and not n1_prev_high_gas:
            asyncio.create_task(trigger_supreme("HIGH GAS ON NODE 3", PHRASES["gas"]) if auto_sup else trigger_speech(PHRASES["gas"], "fear", "N3: HIGH GAS!", "gas", 8.0))
        elif tm and not n1_prev_tamper:
            asyncio.create_task(trigger_speech(PHRASES["tamper"], "fear", "N3: TAMPER!", "tamper", 6.0))
        elif fn and not n1_prev_fan:
            asyncio.create_task(trigger_speech(PHRASES["fan_on"], "fear", "N1: FAN ON", "fan", 8.0))
        elif ls and not n1_prev_low_soil:
            asyncio.create_task(trigger_speech(PHRASES["soil_dry"], "fear", "N1: SOIL DRY", "soil", 15.0))
        n1_prev_flame, n1_prev_high_gas, n1_prev_tamper, n1_prev_fan, n1_prev_low_soil = fl, hg, tm, fn, ls

    elif nid == 2:
        n2 = system_state["node2"]
        rf = str(pkt.get("rfid", pkt.get("rfid_uid", "NONE"))).strip()
        ac = bool(pkt.get("access", pkt.get("access_granted", False)))
        n2.update({
            "online": True,
            "rfid": rf,
            "access": ac,
            "dist_cm": float(pkt.get("dist_cm", pkt.get("distance_cm", n2["dist_cm"]))),
            "door_open": bool(pkt.get("door_open", False)),
            "touch": bool(pkt.get("touch", pkt.get("touch_pressed", False))),
            "ir_code": int(pkt.get("ir_code", 0)),
            "rx_count": n2["rx_count"] + 1,
        })
        await send_ws({"type": "telemetry", "state": system_state})
        if evt == 1:
            if rf == "EVE-REPORT":
                asyncio.create_task(trigger_speech(build_briefing(), "neutral", "N2: VOICE BRIEFING", "brief", 5.0))
            elif rf == "CREATOR" and ac:
                asyncio.create_task(trigger_speech(PHRASES["creator_card"], "happy", "N2: WELCOME CREATOR", "c_card", 3.5))
            elif rf == "REM-CREATOR" and ac:
                asyncio.create_task(trigger_speech(PHRASES["creator_rem"], "happy", "N2: REMOTE OPEN", "c_rem", 3.5))
            elif rf.startswith("DENY:"):
                asyncio.create_task(trigger_speech(PHRASES["deny"], "angry", f"N2: {rf}", f"d_{rf}", 3.5))
            elif rf == "IR-BREACH":
                asyncio.create_task(trigger_supreme("BEAM BREACH NODE 2", PHRASES["breach"]) if auto_sup else trigger_speech(PHRASES["breach"], "angry", "N2: BREACH!", "breach", 5.0))
            elif rf == "LOCKDOWN":
                asyncio.create_task(trigger_speech(PHRASES["lockdown"], "angry", "N2: LOCKDOWN", "lkdn", 4.0))
            elif rf == "VISITOR":
                asyncio.create_task(trigger_speech(PHRASES["visitor"], "neutral", "N2: VISITOR", "vis", 8.0))

def serial_worker():
    while True:
        cands = sorted(glob.glob("/dev/ttyUSB*") + glob.glob("/dev/ttyACM*"))
        if not cands:
            system_state["serial_connected"] = False
            system_state["serial_port"] = "PLUG IN NODE 3"
            time.sleep(2.0)
            continue
        try:
            with serial.Serial(cands[0], 115200, timeout=1.0) as ser:
                system_state["serial_connected"] = True
                system_state["serial_port"] = cands[0]
                if main_loop:
                    asyncio.run_coroutine_threadsafe(send_ws({"type": "telemetry", "state": system_state}), main_loop)
                while True:
                    line = ser.readline().decode("utf-8", errors="ignore").strip()
                    if line.startswith("{") and line.endswith("}") and main_loop:
                        try:
                            asyncio.run_coroutine_threadsafe(process_pkt(json.loads(line)), main_loop)
                        except Exception:
                            pass
        except Exception:
            system_state["serial_connected"] = False
            time.sleep(2.0)

@app.on_event("startup")
async def on_startup():
    global main_loop
    main_loop = asyncio.get_running_loop()
    asyncio.get_running_loop().run_in_executor(None, reload_faces_database)
    threading.Thread(target=camera_worker, daemon=True).start()
    threading.Thread(target=serial_worker, daemon=True).start()
    threading.Thread(target=tg_worker, daemon=True).start()
    threading.Thread(target=vision_worker, daemon=True).start()

@app.get("/")
async def index():
    return FileResponse(os.path.join(WEB_DIR, "index.html"))

@app.get("/api/cam/snapshot")
async def api_cam_snapshot():
    jpg = fetch_snap(annotated=True)
    if not jpg:
        return Response(status_code=503)
    return Response(content=jpg, media_type="image/jpeg", headers={"Cache-Control": "no-store, no-cache"})

@app.post("/api/cam/mirror")
async def api_cam_mirror():
    global alert_config
    new_val = not bool(alert_config.get("cam_mirror", True))
    alert_config = save_cfg({"cam_mirror": new_val})
    system_state["cam_mirror"] = new_val
    await send_ws({"type": "telemetry", "state": system_state})
    return JSONResponse({"ok": True, "cam_mirror": new_val})

@app.get("/api/briefing")
async def api_briefing():
    txt = build_briefing()
    asyncio.create_task(trigger_speech(txt, "neutral", "MANUAL VOICE BRIEFING", "m_brief", 1.0))
    return JSONResponse({"ok": True, "text": txt})

@app.get("/api/preset")
async def api_preset(key: str = Query(...), expr: str = Query("neutral")):
    txt = PHRASES.get(key, PHRASES["online"])
    asyncio.create_task(trigger_speech(txt, expr, f"TEST: {expr.upper()}", "", 0.5))
    return JSONResponse({"ok": True, "text": txt})

@app.get("/api/supreme_alert")
async def api_supreme_alert(reason: str = Query("MANUAL CREATOR SIGNAL")):
    asyncio.create_task(trigger_supreme(reason))
    return JSONResponse({"ok": True})

@app.get("/api/vision/reload")
async def api_vision_reload():
    c = await asyncio.get_running_loop().run_in_executor(None, reload_faces_database)
    await send_ws({"type": "telemetry", "state": system_state})
    return JSONResponse({"ok": True, "enrolled_count": c})

@app.get("/api/vision/enroll_cam")
async def api_vision_enroll_cam(name: str = Query("Creator")):
    jpg = await asyncio.get_running_loop().run_in_executor(None, fetch_snap, False)
    if not jpg:
        return JSONResponse({"ok": False, "error": "Laptop camera offline"})
    safe = "".join(c for c in name if c.isalnum() or c in ("-", "_", " ")).strip() or "Creator"
    with open(os.path.join(FACES_DB_DIR, f"{safe}.jpg"), "wb") as f:
        f.write(jpg)
    c = await asyncio.get_running_loop().run_in_executor(None, reload_faces_database)
    await send_ws({"type": "telemetry", "state": system_state})
    return JSONResponse({"ok": True, "enrolled_count": c})

@app.get("/api/config")
async def api_get_cfg():
    return JSONResponse(alert_config)

@app.post("/api/config")
async def api_save_cfg(payload: Dict[str, Any] = Body(...)):
    global alert_config
    old_idx = int(alert_config.get("cam_index", 0))
    if "cam_index" in payload:
        try:
            payload["cam_index"] = int(payload["cam_index"])
        except Exception:
            payload["cam_index"] = 0
    alert_config = save_cfg(payload)
    system_state["cam_mirror"] = bool(alert_config.get("cam_mirror", True))
    if int(alert_config.get("cam_index", 0)) != old_idx:
        cam_reopen_event.set()
    await send_ws({"type": "telemetry", "state": system_state})
    return JSONResponse({"ok": True, "config": alert_config})

@app.websocket("/ws")
async def ws_ep(ws: WebSocket):
    global active_ws
    await ws.accept()
    if active_ws and active_ws != ws:
        try:
            await active_ws.send_text(json.dumps({"type": "replaced"}))
            await active_ws.close()
        except Exception:
            pass
    active_ws = ws
    try:
        await ws.send_text(json.dumps({"type": "telemetry", "state": system_state}))
        while True:
            if await ws.receive_text() == "ping":
                await ws.send_text(json.dumps({"type": "pong"}))
    except Exception:
        if active_ws == ws:
            active_ws = None

if __name__ == "__main__":
    import uvicorn
    uvicorn.run(app, host="127.0.0.1", port=8000, log_level="warning")
