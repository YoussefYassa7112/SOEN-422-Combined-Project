import os
import sqlite3
import time
from datetime import datetime, timezone, timedelta

import requests
from flask import Flask, request, jsonify, send_from_directory

app = Flask(__name__)

# the database file is saved next to this app.py file
HERE = os.path.dirname(os.path.abspath(__file__))
DB_FILE = os.path.join(HERE, "rideguard.db")
# The BlindCycle React screen, after "npm run build" in the frontend folder
RIDER_DIR = os.path.join(HERE, "..", "frontend", "dist")
# The Telegram bot token: paste it into telegram_token.txt (next to this file).
# (It can also come from a TELEGRAM_TOKEN environment variable.)
TOKEN_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "telegram_token.txt")


def read_token():
    token = os.environ.get("TELEGRAM_TOKEN", "")
    if token == "" and os.path.exists(TOKEN_FILE):
        f = open(TOKEN_FILE)
        token = f.read().strip()
        f.close()
    if token == "PASTE_YOUR_TOKEN_HERE":
        token = ""
    return token


TELEGRAM_TOKEN = read_token()

# Latest status from the device (kept in memory, it changes every 2 seconds)
device = {
    "state": "unknown",
    "g": 0.0,
    "last_seen": 0,  # time.time() of the last message from the ESP32
}


# BlindCycle settings
BC_DEVICE_ID = "blindcycle-01"
# Allow ten-second device updates plus time for the HTTP request. (Tristan)
BC_DECISION_VALID_FOR_MS = 15000  # the ESP32 stops trusting a decision after this
RISK_LEVELS = ["SAFE", "WARNING", "CRITICAL", "SENSOR_ERROR"]


def now_iso():
    # Time in ISO format with the time zone (the React page needs this format)
    return datetime.now(timezone.utc).isoformat()


# Database

def get_db():
    conn = sqlite3.connect(DB_FILE)
    conn.row_factory = sqlite3.Row
    return conn


def create_tables():
    conn = get_db()
    conn.execute("""CREATE TABLE IF NOT EXISTS settings (
                        id INTEGER PRIMARY KEY,
                        contact_name TEXT,
                        chat_id TEXT,
                        threshold REAL)""")
    conn.execute("""CREATE TABLE IF NOT EXISTS crashes (
                        id INTEGER PRIMARY KEY AUTOINCREMENT,
                        time TEXT,
                        peak_g REAL,
                        severity TEXT,
                        notified TEXT,
                        rider_ok TEXT)""")
    # One row of settings, with default values
    row = conn.execute("SELECT * FROM settings WHERE id = 1").fetchone()
    if row is None:
        conn.execute("INSERT INTO settings (id, contact_name, chat_id, threshold) VALUES (1, '', '', 2.5)")
    # New column (combined project): was a car close to the rider just before the crash?
    columns = [c["name"] for c in conn.execute("PRAGMA table_info(crashes)").fetchall()]
    if "vehicle_nearby" not in columns:
        conn.execute("ALTER TABLE crashes ADD COLUMN vehicle_nearby TEXT DEFAULT 'no data'")

    # BlindCycle tables
    # here I describe the database tables, I have a table for the ESP32 device,
    # I have a table for each reading and I have a table for any change in overall risk.
    # Store each ESP32 device and its thresholds
    # (For this prototype, only one ESP32 device will be stored)
    conn.execute("""CREATE TABLE IF NOT EXISTS devices (
                        device_id TEXT PRIMARY KEY,
                        warning_threshold_cm REAL NOT NULL DEFAULT 100.0,
                        critical_threshold_cm REAL NOT NULL DEFAULT 40.0,
                        created_at TEXT,
                        updated_at TEXT)""")
    # Store the distance measurements sent by the ESP32
    conn.execute("""CREATE TABLE IF NOT EXISTS distance_readings (
                        id INTEGER PRIMARY KEY AUTOINCREMENT,
                        device_id TEXT NOT NULL REFERENCES devices(device_id),
                        left_cm REAL NOT NULL,
                        right_cm REAL NOT NULL,
                        left_risk TEXT NOT NULL,
                        right_risk TEXT NOT NULL,
                        overall_risk TEXT NOT NULL,
                        timestamp TEXT NOT NULL)""")
    # Store important changes in risk levels
    conn.execute("""CREATE TABLE IF NOT EXISTS alert_events (
                        id INTEGER PRIMARY KEY AUTOINCREMENT,
                        device_id TEXT NOT NULL REFERENCES devices(device_id),
                        previous_risk TEXT,
                        new_risk TEXT NOT NULL,
                        timestamp TEXT NOT NULL)""")
    # Register the BlindCycle device (only one device in this prototype)
    row = conn.execute("SELECT * FROM devices WHERE device_id = ?", (BC_DEVICE_ID,)).fetchone()
    if row is None:
        conn.execute("INSERT INTO devices (device_id, warning_threshold_cm, critical_threshold_cm, created_at, updated_at) "
                     "VALUES (?, 100.0, 40.0, ?, ?)", (BC_DEVICE_ID, now_iso(), now_iso()))
    conn.commit()
    conn.close()


def get_settings():
    conn = get_db()
    row = conn.execute("SELECT * FROM settings WHERE id = 1").fetchone()
    conn.close()
    return row


# Decisions made by the server

def classify_severity(peak_g):
    # The server decides how serious the crash is from the biggest g value.
    if peak_g >= 8:
        return "SEVERE"
    elif peak_g >= 5:
        return "SERIOUS"
    else:
        return "MODERATE"


def send_telegram(chat_id, text):
    # Returns True if Telegram accepted the message.
    if TELEGRAM_TOKEN == "" or chat_id == "":
        return False
    url = "https://api.telegram.org/bot" + TELEGRAM_TOKEN + "/sendMessage"
    try:
        r = requests.post(url, data={"chat_id": chat_id, "text": text}, timeout=5)
        return r.status_code == 200
    except Exception as e:
        print("Telegram error:", e)
        return False


# Routes used by the ESP32

@app.route("/api/status", methods=["POST"])
def api_status():
    device["state"] = request.form.get("state", "unknown")
    device["g"] = float(request.form.get("g", "0"))
    device["last_seen"] = time.time()
    # Downlink: send back the threshold chosen on the web page
    s = get_settings()
    return str(s["threshold"])


@app.route("/api/crash", methods=["POST"])
def api_crash():
    peak_g = float(request.form.get("peak_g", "0"))
    severity = classify_severity(peak_g)
    s = get_settings()
    # look at what the blind spot sensors saw just before the crash
    vehicle = vehicle_near_before_crash()

    text = ("RideGuard ALERT: possible " + severity + " crash!\n"
            "The rider did not press the 'I am OK' button.\n"
            "Impact: " + str(round(peak_g, 1)) + " g\n")
    if vehicle.startswith("WARNING") or vehicle.startswith("CRITICAL"):
        text = text + "A vehicle was close just before the crash: " + vehicle + "\n"
    text = text + "Time: " + time.strftime("%Y-%m-%d %H:%M:%S")
    ok = send_telegram(s["chat_id"], text)

    conn = get_db()
    conn.execute("INSERT INTO crashes (time, peak_g, severity, notified, rider_ok, vehicle_nearby) VALUES (?, ?, ?, ?, ?, ?)",
                 (time.strftime("%Y-%m-%d %H:%M:%S"), peak_g, severity, "yes" if ok else "no", "no", vehicle))
    conn.commit()
    conn.close()
    print("CRASH:", peak_g, "g", severity, "notified =", ok, "vehicle =", vehicle)

    # Downlink: tell the device if the contact was reached
    if ok:
        return "notified"
    else:
        return "no_contact"


@app.route("/api/ok", methods=["POST"])
def api_ok():
    # The rider pressed the button after the alarm: tell the contact they are OK.
    s = get_settings()
    send_telegram(s["chat_id"], "RideGuard: the rider pressed the button. They say they are OK.")
    conn = get_db()
    conn.execute("UPDATE crashes SET rider_ok = 'yes' WHERE id = (SELECT MAX(id) FROM crashes)")
    conn.commit()
    conn.close()
    return "ok"


# Routes used by the web page

@app.route("/")
def choose_role():
    # Start page: pick "Rider" or "Observer" (no login)
    return send_from_directory(os.path.join(HERE, "static"), "role.html")


@app.route("/observer")
def observer_page():
    # RideGuard screen, for the person watching the rider (family, friend)
    return send_from_directory(os.path.join(HERE, "static"), "index.html")


@app.route("/rider")
@app.route("/rider/")
@app.route("/rider/<path:filename>")
def rider_page(filename="index.html"):
    # BlindCycle React screen, for the rider (built files in frontend/dist)
    if not os.path.exists(os.path.join(RIDER_DIR, "index.html")):
        return ("The rider screen is not built yet. In the frontend folder run: "
                "npm install, then npm run build. Then restart the server."), 500
    if not os.path.exists(os.path.join(RIDER_DIR, filename)):
        filename = "index.html"
    return send_from_directory(RIDER_DIR, filename)


@app.route("/api/dashboard")
def api_dashboard():
    s = get_settings()
    conn = get_db()
    rows = conn.execute("SELECT * FROM crashes ORDER BY id DESC LIMIT 20").fetchall()
    conn.close()
    crashes = []
    for r in rows:
        crashes.append({"time": r["time"], "peak_g": r["peak_g"], "severity": r["severity"],
                        "notified": r["notified"], "rider_ok": r["rider_ok"],
                        "vehicle_nearby": r["vehicle_nearby"]})
    online = (time.time() - device["last_seen"]) < 10
    return jsonify({
        "online": online,
        "state": device["state"],
        "g": device["g"],
        "contact_name": s["contact_name"],
        "chat_id": s["chat_id"],
        "threshold": s["threshold"],
        "telegram_ready": TELEGRAM_TOKEN != "",
        "crashes": crashes,
        "blindspot": blindspot_summary(),
    })


@app.route("/api/crash_status")
def api_crash_status():
    # Used by the rider screen: what is the crash detector doing right now?
    s = get_settings()
    conn = get_db()
    last = conn.execute("SELECT * FROM crashes ORDER BY id DESC LIMIT 1").fetchone()
    conn.close()
    last_crash = None
    if last is not None:
        last_crash = {"time": last["time"], "peak_g": last["peak_g"], "severity": last["severity"],
                      "notified": last["notified"], "rider_ok": last["rider_ok"]}
    return jsonify({
        "online": (time.time() - device["last_seen"]) < 10,
        "state": device["state"],
        "g": device["g"],
        "contact_name": s["contact_name"],
        "last_crash": last_crash,
    })


@app.route("/api/settings", methods=["POST"])
def api_settings():
    name = request.form.get("contact_name", "")
    chat_id = request.form.get("chat_id", "")
    threshold = float(request.form.get("threshold", "2.5"))
    if threshold < 1.5:
        threshold = 1.5  # safety: too low would trigger all the time
    conn = get_db()
    conn.execute("UPDATE settings SET contact_name = ?, chat_id = ?, threshold = ? WHERE id = 1",
                 (name, chat_id, threshold))
    conn.commit()
    conn.close()
    return "saved"


@app.route("/api/find_contact")
def api_find_contact():
    # The contact sends any message to the bot first.
    # Then we ask Telegram who wrote to the bot last, and return their chat id.
    if TELEGRAM_TOKEN == "":
        return jsonify({"found": False, "error": "No Telegram token. Paste it into telegram_token.txt and restart the server."})
    url = "https://api.telegram.org/bot" + TELEGRAM_TOKEN + "/getUpdates"
    try:
        data = requests.get(url, timeout=5).json()
    except Exception as e:
        return jsonify({"found": False, "error": str(e)})
    results = data.get("result", [])
    if len(results) == 0:
        return jsonify({"found": False, "error": "No messages yet. Ask your contact to send /start to the bot."})
    last = results[-1].get("message", {})
    chat = last.get("chat", {})
    return jsonify({"found": True, "chat_id": str(chat.get("id", "")), "name": chat.get("first_name", "")})


@app.route("/api/test_message", methods=["POST"])
def api_test_message():
    s = get_settings()
    ok = send_telegram(s["chat_id"], "RideGuard test: you are set as the emergency contact.")
    return "sent" if ok else "failed"


#   For BlindCycle:
#   Here I define my API routes, validate incoming requests, make decisions to send back
#   to the ESP32 and read or write the database records.
#   (Before: Supabase PostgreSQL. Now: the shared SQLite file rideguard.db.)

def bad_request(message):
    # Same idea as FastAPI's validation error (HTTP 422)
    return jsonify({"detail": message}), 422


def get_bc_device(conn, device_id):
    return conn.execute("SELECT * FROM devices WHERE device_id = ?", (device_id,)).fetchone()


def is_number(value):
    # True for int/float (not True/False, not NaN or infinity)
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return False
    return value == value and value not in (float("inf"), float("-inf"))


# Define the data model for device thresholds
def check_thresholds(warning, critical):
    # Returns an error message, or "" if the thresholds are valid
    if not is_number(warning) or not is_number(critical):
        return "Thresholds must be numbers"
    if warning <= 0 or warning > 400 or critical <= 0 or critical > 400:
        return "Thresholds must be between 0 and 400 cm"
    # Critical threshold must be smaller than warning
    if critical >= warning:
        return "Critical threshold must be smaller than warning threshold"
    return ""


# Classify a distance using the device thresholds
def classify_distance(distance, warning_cm, critical_cm):
    if distance < 0:
        return "SENSOR_ERROR"
    if distance <= critical_cm:
        return "CRITICAL"
    if distance <= warning_cm:
        return "WARNING"
    return "SAFE"


# Determine the overall risk using both sensors
def calculate_overall_risk(left_risk, right_risk):
    if "CRITICAL" in (left_risk, right_risk):
        return "CRITICAL"
    if "SENSOR_ERROR" in (left_risk, right_risk):
        return "SENSOR_ERROR"
    if "WARNING" in (left_risk, right_risk):
        return "WARNING"
    return "SAFE"


# Convert a reading into a response dictionary
def reading_to_dict(r):
    return {
        "device_id": r["device_id"],
        "left_cm": r["left_cm"],
        "right_cm": r["right_cm"],
        "left_risk": r["left_risk"],
        "right_risk": r["right_risk"],
        "overall_risk": r["overall_risk"],
        "timestamp": r["timestamp"],
    }


# Convert an alert into a response dictionary
def alert_to_dict(a):
    return {
        "id": a["id"],
        "device_id": a["device_id"],
        "previous_risk": a["previous_risk"],
        "new_risk": a["new_risk"],
        "timestamp": a["timestamp"],
    }


def get_limit():
    # ?limit=... between 1 and 200 (default 50)
    try:
        limit = int(request.args.get("limit", "50"))
    except ValueError:
        return None
    if limit < 1 or limit > 200:
        return None
    return limit


# Check if the service is running
@app.route("/health")
def health():
    return jsonify({"status": "ok", "service": "RideGuard + BlindCycle"})


# Retrieve the thresholds stored for a device
@app.route("/api/threshold/<device_id>", methods=["GET"])
def bc_get_threshold(device_id):
    conn = get_db()
    d = get_bc_device(conn, device_id)
    conn.close()
    if d is None:
        return jsonify({"detail": "Device not found"}), 404
    # Convert a device's stored thresholds into a response
    return jsonify({"warning_threshold_cm": d["warning_threshold_cm"],
                    "critical_threshold_cm": d["critical_threshold_cm"]})


# Frontend interaction: Update device thresholds and save them in the database
@app.route("/api/threshold/<device_id>", methods=["PUT"])
def bc_update_threshold(device_id):
    # Called by the rider screen when the thresholds are saved
    data = request.get_json(silent=True)
    if not isinstance(data, dict):
        return bad_request("Send JSON with warning_threshold_cm and critical_threshold_cm")
    warning = data.get("warning_threshold_cm")
    critical = data.get("critical_threshold_cm")
    error = check_thresholds(warning, critical)
    if error != "":
        return bad_request(error)
    conn = get_db()
    if get_bc_device(conn, device_id) is None:
        conn.close()
        return jsonify({"detail": "Device not found"}), 404
    # Save the new thresholds
    conn.execute("UPDATE devices SET warning_threshold_cm = ?, critical_threshold_cm = ?, updated_at = ? "
                 "WHERE device_id = ?", (warning, critical, now_iso(), device_id))
    conn.commit()
    conn.close()
    return jsonify({"warning_threshold_cm": warning, "critical_threshold_cm": critical})


# Uplink: Receive sensor readings and store them in the database
@app.route("/api/distance", methods=["POST"])
def bc_receive_distance():
    # Uplink: the BlindCycle ESP32 sends {"device_id", "left_cm", "right_cm"}
    # (the data model for incoming distances: what the ESP32 sends to the server)
    data = request.get_json(silent=True)
    if not isinstance(data, dict):
        return bad_request("Send JSON with device_id, left_cm and right_cm")
    device_id = data.get("device_id")
    left = data.get("left_cm")
    right = data.get("right_cm")
    request_id = data.get("request_id")
    if not isinstance(device_id, str) or len(device_id) < 1 or len(device_id) > 100:
        return bad_request("device_id must be text (1 to 100 characters)")
    if not is_number(left) or not is_number(right) or left < -1 or left > 1000 or right < -1 or right > 1000:
        return bad_request("left_cm and right_cm must be numbers between -1 and 1000")

    conn = get_db()
    d = get_bc_device(conn, device_id)
    if d is None:
        conn.close()
        return jsonify({"detail": "Device not found"}), 404

    warning = d["warning_threshold_cm"]
    critical = d["critical_threshold_cm"]
    # Classify the left and right distances
    left_risk = classify_distance(left, warning, critical)
    right_risk = classify_distance(right, warning, critical)
    overall_risk = calculate_overall_risk(left_risk, right_risk)

    # Find the most recent reading for this device
    # (was the risk different last time? then save an alert event too)
    previous = conn.execute("SELECT overall_risk FROM distance_readings WHERE device_id = ? "
                            "ORDER BY id DESC LIMIT 1", (device_id,)).fetchone()
    previous_risk = previous["overall_risk"] if previous is not None else None

    # Save the new sensor measurement
    t = now_iso()
    conn.execute("INSERT INTO distance_readings (device_id, left_cm, right_cm, left_risk, right_risk, overall_risk, timestamp) "
                 "VALUES (?, ?, ?, ?, ?, ?, ?)", (device_id, left, right, left_risk, right_risk, overall_risk, t))
    # Record an event when the overall risk changes
    if previous_risk != overall_risk:
        conn.execute("INSERT INTO alert_events (device_id, previous_risk, new_risk, timestamp) VALUES (?, ?, ?, ?)",
                     (device_id, previous_risk, overall_risk, t))
    # Both records are committed together and return the response
    conn.commit()
    conn.close()

    # Downlink: the ESP32 uses this decision to control its buzzer.
    return jsonify({
        "success": True,
        "device_id": device_id,
        "request_id": request_id,
        "left_risk": left_risk,
        "right_risk": right_risk,
        "overall_risk": overall_risk,
        "threshold": {"warning_threshold_cm": warning, "critical_threshold_cm": critical},
        "decision_valid_for_ms": BC_DECISION_VALID_FOR_MS,
    })


# Get the latest stored reading for a device
@app.route("/api/status/<device_id>")
def bc_get_status(device_id):
    conn = get_db()
    r = conn.execute("SELECT * FROM distance_readings WHERE device_id = ? ORDER BY id DESC LIMIT 1",
                     (device_id,)).fetchone()
    conn.close()
    if r is None:
        return jsonify({"detail": "No distance reading received for this device"}), 404
    # convert the database row into a dictionary to then convert into JSON for the caller
    return jsonify(reading_to_dict(r))


# Retrieve recent distance measurements
@app.route("/api/history/<device_id>")
def bc_get_history(device_id):
    limit = get_limit()
    if limit is None:
        return bad_request("limit must be between 1 and 200")
    conn = get_db()
    rows = conn.execute("SELECT * FROM distance_readings WHERE device_id = ? ORDER BY id DESC LIMIT ?",
                        (device_id, limit)).fetchall()
    conn.close()
    return jsonify([reading_to_dict(r) for r in rows])


# Retrieve recent risk changes
@app.route("/api/alerts/<device_id>")
def bc_get_alerts(device_id):
    limit = get_limit()
    if limit is None:
        return bad_request("limit must be between 1 and 200")
    conn = get_db()
    rows = conn.execute("SELECT * FROM alert_events WHERE device_id = ? ORDER BY id DESC LIMIT ?",
                        (device_id, limit)).fetchall()
    conn.close()
    return jsonify([alert_to_dict(a) for a in rows])


# Combined project: the two systems use each other's data

def blindspot_summary():
    # Latest blind spot reading, for the observer screen
    conn = get_db()
    r = conn.execute("SELECT * FROM distance_readings WHERE device_id = ? ORDER BY id DESC LIMIT 1",
                     (BC_DEVICE_ID,)).fetchone()
    conn.close()
    if r is None:
        return {"online": False, "reading": None}
    age = datetime.now(timezone.utc) - datetime.fromisoformat(r["timestamp"])
    return {"online": age.total_seconds() < 15, "reading": reading_to_dict(r)}


def vehicle_near_before_crash():
    # Was a car close in the 30 s before the crash alert? (impact + 3 s still + 12 s countdown
    # is at least 15 s, so we look back 30 s). Returns for example "CRITICAL left (35 cm)",
    # "no" (nothing close) or "no data" (blind spot device was not sending).
    since = (datetime.now(timezone.utc) - timedelta(seconds=30)).isoformat()
    conn = get_db()
    rows = conn.execute("SELECT * FROM distance_readings WHERE device_id = ? AND timestamp >= ? ORDER BY id",
                        (BC_DEVICE_ID, since)).fetchall()
    conn.close()
    if len(rows) == 0:
        return "no data"
    worst = ""
    worst_cm = 0
    for r in rows:
        for side in ["left", "right"]:
            risk = r[side + "_risk"]
            cm = r[side + "_cm"]
            if risk == "CRITICAL" and (worst == "" or worst.startswith("WARNING") or cm < worst_cm):
                worst = "CRITICAL " + side
                worst_cm = cm
            elif risk == "WARNING" and (worst == "" or (worst.startswith("WARNING") and cm < worst_cm)):
                worst = "WARNING " + side
                worst_cm = cm
    if worst == "":
        return "no"
    return worst + " (" + str(round(worst_cm)) + " cm)"



if __name__ == "__main__":
    create_tables()
    if TELEGRAM_TOKEN == "":
        print("WARNING: no Telegram token. Paste it into telegram_token.txt and restart.")
    else:
        print("Telegram token loaded.")
    # host="0.0.0.0" so the ESP32 on the same Wi-Fi can reach this computer
    app.run(host="0.0.0.0", port=5000, debug=False)
