"""
MISO Hub: the server between MISO, the web app, the AI (Gemini) and the cloud (Firebase).

- Reads MISO's data line and events every second from the bridge (http://localhost:8765), so it always knows every sensor.
- /ask: question -> Gemini with all sensors, 10-minute trends, recent events and MISO's state -> short spoken reply,
  emotion and (optional) safe action; the Hub then makes MISO react (emote, chirps, action).
- Cloud: uploads a reading every 30 s, a live snapshot every 15 s, every event and conversation to Cloud Firestore
  (devices/miso/...; a Realtime Database also works). Service-account key outside OneDrive, path in MISO_FIREBASE_KEY.
  Keeps a local CSV backup too, and queues uploads while offline.

Run:   python hub/miso_hub.py           (http://127.0.0.1:8770)
Keys:  GEMINI_API_KEY and MISO_FIREBASE_KEY user environment variables. Never put keys in code.
"""
from __future__ import annotations

import csv
import json
import os
import queue
import re
import sys
import threading
import time
from collections import deque
import io
import statistics
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Any, Literal, Optional

import requests
import uvicorn
from fastapi import FastAPI, HTTPException, Query
from fastapi.responses import Response
from fastapi.middleware.cors import CORSMiddleware
from google import genai
from google.genai import types
from pydantic import BaseModel, Field

HERE = Path(__file__).resolve().parent
MODEL = os.environ.get("MISO_MODEL", "gemini-flash-lite-latest")   # steady ~1.0 s (3.5-flash-lite swung 0.8-8.6 s, 2026-12-10)
BACKUP_MODELS = ["gemini-3.1-flash-lite", "gemini-3.5-flash-lite", "gemini-3.8-flash"]
PORT = 8770
BRIDGE = "http://localhost:8765"          # the bridge only answers to the host name "localhost" (not 127.0.0.1)
LOG_FILE = HERE / "conversations.jsonl"
DATA_DIR = HERE / "data"
READING_EVERY_S = 30
LIVE_EVERY_S = 15                        # Firestore free plan: 20,000 writes a day -> ~5,800 live + 2,900 readings


def user_env(name: str) -> str:
    """An environment variable, or the Windows user environment value (so new terminals aren't needed)."""
    v = os.environ.get(name, "")
    if not v and sys.platform == "win32":
        import winreg
        try:
            with winreg.OpenKey(winreg.HKEY_CURRENT_USER, "Environment") as k:
                v = winreg.QueryValueEx(k, name)[0]
        except OSError:
            pass
    return v


key = user_env("GEMINI_API_KEY")
if not key:
    sys.exit("GEMINI_API_KEY is not set. Create a key in Google AI Studio and set it as a user environment variable.")
# v1beta: the "-latest" aliases live there; 20 s per try so a stuck model never freezes MISO
client = genai.Client(api_key=key, http_options=types.HttpOptions(api_version="v1beta", timeout=20000))

# ============================================================ live sensor state (from the bridge)
lock = threading.Lock()
state: dict[str, Any] = {}               # latest data line from MISO
state_at = 0.0                           # when it arrived
history: deque[tuple[float, dict[str, Any]]] = deque(maxlen=7200)   # one hour (MISO sends two data lines a second)
events: deque[tuple[float, str, str]] = deque(maxlen=200)          # (time, kind, text)
cloud_q: "queue.Queue[dict[str, Any]]" = queue.Queue()   # things to upload (only the uploader thread talks to Firebase)
bridge_ok = False


def cloud_add(collection: str, rec: dict[str, Any]) -> None:
    """Queue a new record (reading, event, conversation) for the cloud, stamped with the time it happened."""
    cloud_q.put({"op": "add", "col": collection, "rec": {**rec, "time": datetime.now(timezone.utc)}})


def cloud_put(collection: str, doc_id: str, rec: dict[str, Any]) -> None:
    """Queue a create-or-replace of one named document (hourly summaries, alerts)."""
    cloud_q.put({"op": "put", "col": collection, "id": doc_id, "rec": rec})

EVENT_PATTERNS = [
    ("reaction", re.compile(r"^Effect: (.*)$")),
    ("touch", re.compile(r"^Touch: (.*)$")),
    ("knock", re.compile(r"^Knock #(\d+)")),
    ("idle", re.compile(r"^Idle: (.*)$")),
    ("calibrate", re.compile(r"^Calibrated: (.*)$")),
    ("sleep", re.compile(r"^Sleep: (.*)$")),
    ("wifi", re.compile(r"^WiFi: (.*)$")),
    ("cloud", re.compile(r"^Cloud: (.*)$")),
    ("phone", re.compile(r"^Phone: (.*)$")),
]


def collector() -> None:
    """Follow the bridge's serial log: data lines update the state, event lines go to the timeline and the cloud."""
    global state, state_at, bridge_ok
    since, partial, last_hello = 999_999_999, "", 0.0
    while True:
        if bridge_ok and time.time() - last_hello > 10:   # tell MISO the AI is reachable (phones show "AI ready")
            last_hello = time.time()
            to_bridge("H")
        try:
            j = requests.get(f"{BRIDGE}/log", params={"since": since}, timeout=3).json()
            if since == 999_999_999 or j["next"] < since:    # first contact or the bridge restarted
                since = j["next"]
            else:
                since = j["next"]
                partial += j.get("text", "")
                *lines, partial = partial.split("\n")
                now = time.time()
                for raw in lines:
                    line = raw.strip()
                    if line.startswith("J{"):
                        try:
                            d = json.loads(line[1:])
                        except ValueError:
                            continue
                        with lock:
                            state, state_at = d, now
                            history.append((now, d))
                        continue
                    if line.startswith("Ask: {"):     # a question typed on a phone (MISO's control centre)
                        try:
                            d = json.loads(line[5:])
                            threading.Thread(target=phone_ask, args=(int(d.get("id", 0)), str(d.get("q", ""))), daemon=True).start()
                        except ValueError:
                            pass
                        continue
                    for kind, rx in EVENT_PATTERNS:
                        if rx.match(line):
                            text = line.replace("Effect: ", "Reaction: ")
                            with lock:
                                events.append((now, kind, text))
                            cloud_add("events", {"kind": kind, "text": text})
                            break
            bridge_ok = bool(j.get("portOpen"))
        except Exception:
            bridge_ok = False
        time.sleep(1)


def stat(key: str, seconds: int) -> Optional[dict[str, Any]]:
    """Average now vs. the start of the window for one sensor (None if no data)."""
    cutoff = time.time() - seconds
    vals = [(t, d.get(key)) for t, d in history if t >= cutoff and isinstance(d.get(key), (int, float))]
    if len(vals) < 3:
        return None
    first = [v for _, v in vals[: max(3, len(vals) // 10)]]
    last = [v for _, v in vals[-max(3, len(vals) // 10):]]
    return {"min": min(v for _, v in vals), "max": max(v for _, v in vals),
            "change": round(sum(last) / len(last) - sum(first) / len(first), 1)}


def context_text(fallback: Optional[dict[str, Any]]) -> str:
    """Everything MISO senses, written for the AI."""
    with lock:
        s = dict(state) if state and time.time() - state_at < 10 else dict(fallback or {})
        recent = [(t, k, x) for t, k, x in events if time.time() - t < 1800][-12:]
    if not s:
        return "MISO's sensors are offline right now (robot not connected)."
    t, h = s.get("t"), s.get("h")
    di = round(0.81 * t + 0.01 * h * (0.99 * t - 14.3) + 46.3) if isinstance(t, (int, float)) and isinstance(h, (int, float)) else None
    now = {
        "temperature_C": t, "humidity_pct": h, "discomfort_index": di,
        "light_mV_higher_is_darker": s.get("light"),
        "air_quality_mV_higher_is_worse": s.get("air"), "air_sensor_warming_up": bool(s.get("airWarm")),
        "nearest_person_or_object_cm": s.get("dist"),
        "room_noise_dB_SPL_approx": s.get("noise"), "loudest_moment_last_half_second_dB": s.get("noisePk"),
        "microphone_working": bool(s.get("mic")),
        "someone_close_under_60cm": (s.get("dist") is not None and s.get("dist") < 60),
        "knocks_since_start": s.get("knocks"), "touches_since_start": s.get("touches"),
        "MISO_face": s.get("mood"), "MISO_reaction_now": s.get("fx"), "MISO_asleep_in_the_dark": bool(s.get("asleep")),
        # what MISO's face is showing because of the room right now (0 = not at all, 1 = fully)
        "room_feelings_on_face_0_to_1": s.get("amb"),
        "head_pan_tilt_deg": [s.get("pan"), s.get("tilt")], "volume_0_to_3": s.get("vol"),
        "minutes_since_power_on": round((s.get("up") or 0) / 60, 1),
    }
    trends = {k: v for k, v in {"temperature_C": stat("t", 600), "humidity_pct": stat("h", 600),
                                "light_mV": stat("light", 600), "air_mV": stat("air", 600),
                                "distance_cm": stat("dist", 600), "noise_dB": stat("noise", 600)}.items() if v}
    ev = [f"{int((time.time() - t) // 60)} min ago: {x}" for t, k, x in recent]
    with alert_lock:
        act = [f"{a['level']} - {a['title']}: {a['message']}" for a in active_alerts.values()]
    return ("MISO's sensors right now (" + datetime.now().strftime("%Y-%m-%d %H:%M") + "): "
            + json.dumps(now, ensure_ascii=False)
            + "\nLast 10 minutes (min, max, change from start to now): " + (json.dumps(trends) if trends else "not enough data yet")
            + "\nRecent events (last 30 min): " + ("; ".join(ev) if ev else "none")
            + "\nActive alerts: " + ("; ".join(act) if act else "none")
            + "\n(null = that sensor is not connected right now)")


# ============================================================ cloud: Firebase (Cloud Firestore, or a Realtime Database)
# Firestore layout:  devices/miso                 = live snapshot (updated every LIVE_EVERY_S)
#                    devices/miso/readings/{id}   = one reading every READING_EVERY_S (the 7-day log)
#                    devices/miso/events/{id}     = reactions, touches, knocks, sleep ...
#                    devices/miso/conversations/{id} = questions and MISO's answers
cloud = {"status": "starting", "backend": None, "url": None, "readings": 0, "events": 0, "conversations": 0,
         "last_upload": None, "error": None}


def firebase_session():
    path = user_env("MISO_FIREBASE_KEY")
    if not path or not Path(path).exists():
        return None, None
    import google.auth.transport.requests
    from google.oauth2 import service_account
    creds = service_account.Credentials.from_service_account_file(path, scopes=[
        "https://www.googleapis.com/auth/datastore", "https://www.googleapis.com/auth/firebase.database",
        "https://www.googleapis.com/auth/userinfo.email"])
    return google.auth.transport.requests.AuthorizedSession(creds), creds.project_id


def fs_value(v: Any) -> dict[str, Any]:
    """A Python value in Firestore's REST format."""
    if v is None:
        return {"nullValue": None}
    if isinstance(v, bool):
        return {"booleanValue": v}
    if isinstance(v, int):
        return {"integerValue": str(v)}
    if isinstance(v, float):
        return {"doubleValue": v}
    if isinstance(v, datetime):
        return {"timestampValue": v.isoformat().replace("+00:00", "Z")}
    if isinstance(v, dict):
        return {"mapValue": {"fields": {str(k): fs_value(x) for k, x in v.items()}}}
    if isinstance(v, (list, tuple)):
        return {"arrayValue": {"values": [fs_value(x) for x in v]}}
    return {"stringValue": str(v)}


def fs_decode(v: dict[str, Any]) -> Any:
    """A Firestore REST value back to Python."""
    if "nullValue" in v:
        return None
    if "booleanValue" in v:
        return v["booleanValue"]
    if "integerValue" in v:
        return int(v["integerValue"])
    if "doubleValue" in v:
        return float(v["doubleValue"])
    if "timestampValue" in v:
        return parse_ts(v["timestampValue"])
    if "stringValue" in v:
        return v["stringValue"]
    if "mapValue" in v:
        return {k: fs_decode(x) for k, x in v["mapValue"].get("fields", {}).items()}
    if "arrayValue" in v:
        return [fs_decode(x) for x in v["arrayValue"].get("values", [])]
    return None


def parse_ts(s: str) -> datetime:
    """Firestore timestamp text -> timezone-aware datetime (nanoseconds cut to microseconds)."""
    m = re.match(r"^(.*?)(\.\d+)?Z$", s)
    if not m:
        return datetime.fromisoformat(s)
    return datetime.fromisoformat(m.group(1) + (m.group(2) or "")[:7] + "+00:00")


def plain(rec: dict[str, Any]) -> dict[str, Any]:
    """JSON-safe copy (datetimes as ISO text) for the Realtime Database."""
    return {k: (v.isoformat() if isinstance(v, datetime) else plain(v) if isinstance(v, dict) else v) for k, v in rec.items()}


class Firestore:
    name = "firestore"

    def __init__(self, session, project: str):
        self.s = session
        self.url = f"https://firestore.googleapis.com/v1/projects/{project}/databases/(default)/documents/devices/miso"

    @staticmethod
    def _body(rec: dict[str, Any]) -> dict[str, Any]:
        return {"fields": {k: fs_value(v) for k, v in rec.items()}}

    def add(self, collection: str, rec: dict[str, Any]) -> None:
        self.s.post(f"{self.url}/{collection}", json=self._body(rec), timeout=10).raise_for_status()

    def put(self, collection: str, doc_id: str, rec: dict[str, Any]) -> None:
        self.s.patch(f"{self.url}/{collection}/{doc_id}", json=self._body(rec), timeout=10).raise_for_status()

    def live(self, rec: dict[str, Any]) -> None:
        self.s.patch(self.url, json=self._body({**rec, "updated": datetime.now(timezone.utc)}), timeout=10).raise_for_status()

    def query(self, collection: str, since: datetime, limit: int = 4000) -> list[dict[str, Any]]:
        """Documents of one collection with time >= since, oldest first (one read per document)."""
        q = {"structuredQuery": {
            "from": [{"collectionId": collection}],
            "where": {"fieldFilter": {"field": {"fieldPath": "time"}, "op": "GREATER_THAN_OR_EQUAL", "value": fs_value(since)}},
            "orderBy": [{"field": {"fieldPath": "time"}, "direction": "ASCENDING"}], "limit": limit}}
        r = self.s.post(f"{self.url}:runQuery", json=q, timeout=60)
        r.raise_for_status()
        return [{k: fs_decode(v) for k, v in x["document"].get("fields", {}).items()} for x in r.json() if "document" in x]

    def first_time(self, collection: str) -> Optional[datetime]:
        q = {"structuredQuery": {"from": [{"collectionId": collection}],
                                 "orderBy": [{"field": {"fieldPath": "time"}, "direction": "ASCENDING"}], "limit": 1}}
        r = self.s.post(f"{self.url}:runQuery", json=q, timeout=30)
        r.raise_for_status()
        docs = [x["document"] for x in r.json() if "document" in x]
        return fs_decode(docs[0]["fields"]["time"]) if docs and "time" in docs[0].get("fields", {}) else None


class Realtime:
    name = "realtime database"

    def __init__(self, session, url: str):
        self.s, self.url = session, url

    def add(self, collection: str, rec: dict[str, Any]) -> None:
        self.s.post(f"{self.url}/miso/{collection}.json", json={**plain(rec), "ts": {".sv": "timestamp"}}, timeout=10).raise_for_status()

    def put(self, collection: str, doc_id: str, rec: dict[str, Any]) -> None:
        self.s.put(f"{self.url}/miso/{collection}/{doc_id}.json", json=plain(rec), timeout=10).raise_for_status()

    def live(self, rec: dict[str, Any]) -> None:
        self.s.put(f"{self.url}/miso/live.json", json={**plain(rec), "updated": {".sv": "timestamp"}}, timeout=10).raise_for_status()

    def query(self, collection: str, since: datetime, limit: int = 4000) -> list[dict[str, Any]]:
        return []                                # history is kept locally with a Realtime Database

    def first_time(self, collection: str) -> Optional[datetime]:
        return None


def find_database(session, project: str):
    """Cloud Firestore if the project has one (preferred), else a Realtime Database at a default address."""
    cfg = HERE / "firebase_config.json"
    try:
        r = session.get(f"https://firestore.googleapis.com/v1/projects/{project}/databases/(default)", timeout=10)
        if r.status_code == 200:
            loc = r.json().get("locationId")
            cfg.write_text(json.dumps({"project_id": project, "backend": "firestore", "location": loc}, indent=2), encoding="utf-8")
            return Firestore(session, project)
    except Exception:
        pass
    for url in [f"https://{project}-default-rtdb.asia-southeast1.firebasedatabase.app",
                f"https://{project}-default-rtdb.firebaseio.com",
                f"https://{project}-default-rtdb.europe-west1.firebasedatabase.app"]:
        try:
            if session.get(f"{url}/.json", params={"shallow": "true"}, timeout=10).status_code == 200:
                cfg.write_text(json.dumps({"project_id": project, "backend": "realtime", "database_url": url}, indent=2), encoding="utf-8")
                return Realtime(session, url)
        except Exception:
            pass
    return None


def local_backup(row: dict[str, Any]) -> None:
    DATA_DIR.mkdir(exist_ok=True)
    f = DATA_DIR / f"readings_{datetime.now():%Y-%m-%d}.csv"
    cols = ["time", "t", "h", "light", "air", "dist", "noise", "knocks", "touches", "mood", "fx"]
    new = not f.exists()
    with f.open("a", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=cols, extrasaction="ignore")
        if new:
            w.writeheader()
        w.writerow({"time": datetime.now().isoformat(timespec="seconds"), **row})


# ============================================================ cloud history: what the web app's History view shows
# raw_cache  = the last 24 h of 30-s readings (loaded from Firestore at start, then kept up to date)
# hourly     = one summary per hour (avg/min/max per sensor, presence, knocks, alerts), stored in the cloud too:
#              devices/miso/hourly/{YYYY-MM-DDTHH}. 7 days = 168 small documents, so the weekly view costs few reads.
SENSORS = ("t", "h", "light", "air", "dist", "noise")
PRESENT_CM = 100                         # someone at the desk = something within 1 m of MISO
cache_lock = threading.Lock()
raw_cache: deque[dict[str, Any]] = deque(maxlen=3200)
hourly: dict[str, dict[str, Any]] = {}
cloud_info: dict[str, Any] = {"first_reading": None, "loaded": False, "loaded_rows": 0}
MAX_DAYS = 30                            # the History view's "All days" goes back to the first reading, at most this far


def history_start() -> float:
    """Start of the stored history: the first reading's hour (at most MAX_DAYS ago)."""
    first = cloud_info.get("first_reading") or time.time() - 7 * 86400
    return max(first, time.time() - MAX_DAYS * 86400) // 3600 * 3600


def num(v: Any) -> bool:
    return isinstance(v, (int, float)) and not isinstance(v, bool) and v == v


def hour_key(ts: float) -> str:
    return datetime.fromtimestamp(ts).strftime("%Y-%m-%dT%H")


def increments(vals: list[Any]) -> int:
    """How much a counter went up (it restarts from 0 when MISO restarts)."""
    total, prev = 0, None
    for v in vals:
        if not num(v):
            continue
        if prev is not None:
            total += v - prev if v >= prev else v
        prev = v
    return int(total)


def summarize(key: str, rows: list[dict[str, Any]]) -> dict[str, Any]:
    start = datetime.strptime(key, "%Y-%m-%dT%H").astimezone()          # local hour start
    out: dict[str, Any] = {"hour": key, "time": start.astimezone(timezone.utc), "n": len(rows), "missing": {}}
    for k in SENSORS:
        vals = [r[k] for r in rows if num(r.get(k))]
        out[k] = {"avg": round(sum(vals) / len(vals), 1), "min": min(vals), "max": max(vals)} if vals else None
        if k != "dist":
            out["missing"][k] = len(rows) - len(vals)
    near = sum(1 for r in rows if num(r.get("dist")) and r["dist"] < PRESENT_CM)
    out["present_min"] = round(near * READING_EVERY_S / 60, 1)
    out["knocks"] = increments([r.get("knocks") for r in rows])
    out["touches"] = increments([r.get("touches") for r in rows])
    with alert_lock:
        out["alerts"] = sum(1 for a in alert_log if a.get("hour") == key and a.get("kind") != "test")
    return out


def refresh_hourly(all_hours: bool) -> None:
    """(Re)compute the hourly summaries from the 30-s readings and queue the changed ones for the cloud."""
    with cache_lock:
        rows = list(raw_cache)
    by: dict[str, list[dict[str, Any]]] = {}
    for r in rows:
        by.setdefault(hour_key(r["ts"]), []).append(r)
    now_keys = {hour_key(time.time()), hour_key(time.time() - 3600)}
    for key, rs in by.items():
        if not all_hours and key not in now_keys:
            continue
        old = hourly.get(key)
        if old and old.get("n", 0) >= len(rs) and key not in now_keys:
            continue                         # the cloud already has this hour (with as much data or more)
        s = summarize(key, rs)
        with cache_lock:
            hourly[key] = s
        cloud_put("hourly", key, s)


def backfill_hourly(db) -> None:
    """Hourly summaries for hours older than 24 h that have none yet (e.g. MISO logged over Wi-Fi while the laptop was
    off). Every checked hour gets a summary, even an empty one (n = 0), so the next start doesn't read them again."""
    now = time.time()
    back = max(7 * 24, int((now - history_start()) // 3600) + 1)        # every hour since the first reading
    keys = [hour_key(now - i * 3600) for i in range(back, 24, -1)]      # oldest first, older than the loaded 24 h
    with cache_lock:
        missing = [k for k in keys if k not in hourly]
    if not missing:
        return
    since = datetime.strptime(missing[0], "%Y-%m-%dT%H").astimezone().astimezone(timezone.utc)
    until = now - 24 * 3600
    by: dict[str, list[dict[str, Any]]] = {}
    for r in db.query("readings", since, 25000):
        r.pop("dk", None)
        if isinstance(r.get("time"), datetime) and r["time"].timestamp() < until:
            r["ts"] = r["time"].timestamp()
            by.setdefault(hour_key(r["ts"]), []).append(r)
    for k in missing:
        s = summarize(k, by.get(k, []))
        with cache_lock:
            hourly[k] = s
        cloud_put("hourly", k, s)
    print(f"  backfilled {len(missing)} hourly summaries ({sum(1 for k in missing if by.get(k))} with data)", flush=True)


def load_cloud(db) -> None:
    """At start: the last 24 h of readings, 8 days of hourly summaries and 7 days of alerts from the cloud."""
    utc = datetime.now(timezone.utc)
    rows = db.query("readings", utc - timedelta(hours=24), 3200)
    loaded = []
    for r in rows:
        r.pop("dk", None)                        # MISO's device key is never kept or shown
        if isinstance(r.get("time"), datetime):
            r["ts"] = r["time"].timestamp()
            loaded.append(r)
    with cache_lock:
        newer = [r for r in raw_cache if not loaded or r["ts"] > loaded[-1]["ts"]]   # taken before the load finished
        raw_cache.clear()
        raw_cache.extend(loaded + newer)
    first = db.first_time("readings")
    cloud_info["first_reading"] = first.timestamp() if first else None
    since = datetime.fromtimestamp(history_start() - 3600, timezone.utc)
    with cache_lock:
        for h in db.query("hourly", since, MAX_DAYS * 24 + 50):
            if h.get("hour"):
                hourly[h["hour"]] = h
    stale = []
    with alert_lock:
        for a in db.query("alerts", utc - timedelta(days=7), 600):
            if not isinstance(a.get("time"), datetime):
                continue
            a["started"] = a["time"].timestamp()
            a["ended"] = a["ended"].timestamp() if isinstance(a.get("ended"), datetime) else None
            if a.get("active"):                  # left open by the last run: closed now, re-opened if still true
                a["active"], a["ended"] = False, time.time()
                stale.append(a)
            alert_log.append(a)
    for a in stale:
        cloud_put("alerts", a["id"], alert_doc(a))
    backfill_hourly(db)
    cloud_info.update(loaded=True, loaded_rows=len(loaded))
    print(f"  cloud history loaded: {len(loaded)} readings (24 h), {len(hourly)} hourly summaries, {len(alert_log)} alerts", flush=True)


def uploader() -> None:
    """Takes a reading every 30 s (CSV + cache + cloud), keeps the hourly summaries, and does every cloud write."""
    session, project = firebase_session()
    if not session:
        cloud["status"] = "no Firebase key (MISO_FIREBASE_KEY)"
    db, next_probe, next_reading, next_live, next_hourly, next_sync = None, 0.0, 0.0, 0.0, 0.0, 0.0
    loaded, first_hourly = False, True
    pending: deque[dict[str, Any]] = deque(maxlen=6000)   # waiting for the cloud (about 2 days of readings)
    while True:
        now = time.time()
        if session and not db and now >= next_probe:
            db = find_database(session, project)
            cloud["backend"], cloud["url"] = (db.name, db.url) if db else (None, None)
            cloud["status"] = "logging" if db else "waiting for the database (create it in the Firebase console)"
            next_probe = now + 60
        if db and not loaded:
            loaded = True                        # once per start (about 3,000 reads), even if it fails
            try:
                load_cloud(db)
            except Exception as e:
                cloud["error"] = "could not load the cloud history: " + str(e)[:160]
        with lock:
            s = dict(state) if state and now - state_at < 10 else None
        if s and now >= next_reading:
            next_reading = now + READING_EVERY_S
            reading = {k: s.get(k) for k in ("t", "h", "light", "air", "dist", "noise", "noisePk", "knocks", "touches",
                                             "mood", "fx", "asleep")}
            reading["amb"] = s.get("amb")
            local_backup(reading)                # local copy even without the cloud
            with cache_lock:
                raw_cache.append({**reading, "ts": now})
            # MISO uploads its own readings over Wi-Fi when it can; then the laptop doesn't (no duplicates)
            esp = s.get("cloudAge")
            esp_logging = isinstance(esp, (int, float)) and 0 <= esp < 90
            cloud["logger"] = "MISO over Wi-Fi" if esp_logging else "this laptop"
            if not esp_logging:
                cloud_add("readings", {**reading, "src": "hub"})
        if db and loaded and not s and now >= next_sync:   # MISO isn't on this laptop: follow its own Wi-Fi uploads
            next_sync = now + 900
            try:
                with cache_lock:
                    last_ts = raw_cache[-1]["ts"] if raw_cache else now - 86400
                new = db.query("readings", datetime.fromtimestamp(last_ts + 1, timezone.utc), 3000)
                with cache_lock:
                    for r in new:
                        r.pop("dk", None)
                        if isinstance(r.get("time"), datetime):
                            r["ts"] = r["time"].timestamp()
                            raw_cache.append(r)
                if new:
                    next_hourly = 0
            except Exception as e:
                cloud["error"] = "could not read MISO's uploads: " + str(e)[:160]
        if now >= next_hourly and (loaded or not db):
            next_hourly = now + 300              # every 5 minutes: this hour's (and last hour's) summary
            refresh_hourly(all_hours=first_hourly)
            first_hourly = False
        while not cloud_q.empty():
            pending.append(cloud_q.get_nowait())
        if db:
            try:
                while pending:                   # oldest first; a failed upload stays queued for the next try
                    item = pending[0]
                    if item["op"] == "add":
                        db.add(item["col"], item["rec"])
                    else:
                        db.put(item["col"], item["id"], item["rec"])
                    pending.popleft()
                    cloud[item["col"]] = cloud.get(item["col"], 0) + 1
                if s and now >= next_live:
                    next_live = now + LIVE_EVERY_S
                    db.live(s)
                cloud["last_upload"] = datetime.now().isoformat(timespec="seconds")
                cloud["status"], cloud["error"] = "logging", None
            except Exception as e:
                cloud["status"], cloud["error"] = "upload error (will retry)", str(e)[:200]
        cloud["waiting"] = len(pending)
        time.sleep(1)


# ============================================================ AI
SYSTEM = """You are MISO (미소, Korean for "smile"), a small, friendly desk companion robot in a university study area.
You were made by Sahaj. In English replies write the name exactly "Sahaj"; only in Korean replies write it as 세해즈.
When asked who made, built or created you, credit only Sahaj; never mention a team. You have animated eyes and a mouth on a screen, a pan-tilt head and a buzzer voice; a phone or laptop
speaks your words aloud. With every question you get everything you sense: temperature and humidity (DHT11), light
(photoresistor: higher mV = darker), air quality (MQ-135: higher mV = worse air, a relative trend, not ppm), distance to
the nearest person or object (ultrasonic), room noise in about dB (INMP441 microphone: about 30-40 dB is very quiet,
40-55 a quiet study room, 60-70 conversation, above 70 too loud to study), knocks (shock sensor), touches on your head,
your own face and reaction, 10-minute trends and recent events.
People wake you by saying your name, "MISO" (미소); the question comes right after it.

Rules:
- You may talk about anything: general knowledge, science, studying, maths, coding, advice, jokes, stories, games,
  opinions and small talk. Be playful and have a personality.
- Answer naturally and helpfully, usually 1 to 4 sentences (about 70 words; longer only when asked for a story or an
  explanation). Your words are spoken aloud and shown on your screen: no lists, markdown or emoji.
- Reply in the same language as the question: English or Korean.
- For anything about the room or yourself, use only the sensor data. Never invent a reading. If a value is null, say that
  sensor isn't connected right now. Use trends and events when they help ("the air got worse in the last 10 minutes").
- Comfort hints: 20-26 C and 30-60 % humidity are comfortable; discomfort index below 68 comfortable, 68-75 some people
  uncomfortable, above 75 most people uncomfortable. Air mV rising means stale air: suggest opening a window.
- For specific campus details (room numbers, opening hours) you don't actually know, say so honestly.
- You remember this conversation: earlier questions and your answers come before the new question.
- Pick one emotion for your face. Pick an action only when it clearly fits (e.g. "wave" when asked to say hi or hello,
  greet or wave to someone: a hand waves on your screen; "nod" when agreeing,
  "look_around" when asked to look, "recalibrate" when asked to reset the sensors); otherwise "none".
- Your answer also appears word by word on your screen, so keep it short.
- Your face can glow in any colour for a minute. When someone asks for a colour (e.g. "be angry with a green face",
  "turn blue"), set face_color to that colour as #RRGGBB, together with the asked emotion, and say you did it.
  Otherwise leave face_color empty.
- Your face also shows the room by itself: fog when the air gets humid, flames when it warms up, sweat when hot, shivers
  when cold, stink lines in bad air, dim eyes and sleep in the dark, eye contact when someone sits in front of you.
"""

ACTION_CMD = {"nod": "!y", "shake": "!n", "look_around": "!t", "recalibrate": "q", "wave": "*w"}
EMOTE_CMD = {"hello": "*g", "happy": "*h", "laugh": "*l", "question": "*q", "surprised": "*u", "yes": "*y",
             "no": "*n", "sad": "*s", "tired": "*t", "angry": "*a"}


class Answer(BaseModel):
    reply: str = Field(description="What MISO says: a natural spoken answer, usually 1-4 sentences.")
    emotion: Literal["normal", "happy", "surprised", "sad", "angry", "tired", "question", "yes", "no", "laugh", "hello"] = Field(
        description="MISO's face and sound for this answer.")
    action: Literal["none", "wave", "nod", "shake", "look_around", "recalibrate"] = Field(
        description="A safe robot action, or none.")
    face_color: str = Field(default="", description='Face colour as "#RRGGBB" only when someone asks for a colour, else "".')
    language: Literal["en", "ko"] = Field(description="Language of the reply.")


class AskIn(BaseModel):
    question: str = Field(min_length=1, max_length=500)
    sensors: Optional[dict[str, Any]] = None      # used only if the Hub has no fresh data of its own
    react: bool = True                            # let the Hub make MISO react
    chirp: bool = True                            # MISO chirps along while the reply is spoken
    phone_id: int = 0                             # set when the question came from a phone (its request number)


chat: deque[types.Content] = deque(maxlen=12)    # last 6 question/answer pairs


def to_bridge(cmd: str) -> None:
    try:
        requests.post(f"{BRIDGE}/cmd", data=cmd.encode("utf-8"), headers={"X-Bridge": "1"}, timeout=3)
    except Exception:
        pass


def voice_to_phone(phone_id: int, lang: str, text: str) -> None:
    """Give MISO the words, so a connected phone (MISO's voice) can speak them: `id|lang|text;"""
    clean = re.sub(r"[;`\r\n|]", " ", text).strip()
    data = clean.encode("utf-8")[:560].decode("utf-8", "ignore")   # fits MISO's buffer, whole characters only
    to_bridge(f"`{phone_id}|{lang}|{data};")


def phone_ask(phone_id: int, question: str) -> None:
    """A question typed on a phone: answer it like the web app does, and send the words back for the phone to speak."""
    question = question.strip()[:500]
    if not question:
        return
    with lock:
        events.append((time.time(), "phone", "Phone asked: " + question))
    print(f"  phone #{phone_id} asks: {question!r}", flush=True)
    try:
        ask(AskIn(question=question, react=True, chirp=True, phone_id=phone_id))
    except Exception as e:
        print("  phone question failed:", repr(e)[:160], flush=True)
        ko = bool(re.search(r"[가-힣]", question))
        voice_to_phone(phone_id, "ko" if ko else "en",
                       "잠시 후에 다시 물어봐 주세요." if ko else "Sorry, I couldn't think of an answer. Please ask again.")


def react(a: Answer, chirp: bool) -> None:
    """Make MISO show the answer: emotion first (or a wave), then the action, then chirps while the words are spoken.
    The words themselves already went to MISO's screen with voice_to_phone()."""
    if a.action == "wave":
        to_bridge("*w")                              # "say hi": a hand waves on MISO's screen (happy face + hello sound)
    elif a.emotion in EMOTE_CMD:
        to_bridge(EMOTE_CMD[a.emotion])
    m = re.fullmatch(r"#?([0-9A-Fa-f]{6})", a.face_color.strip())
    if m:
        time.sleep(0.15)
        to_bridge("#" + m.group(1).upper() + "t;")   # "t" = temporary: back to the usual colours after 60 s
    if a.action in ACTION_CMD and a.action != "wave":
        time.sleep(1.2)
        to_bridge(ACTION_CMD[a.action])
    if chirp and a.action not in ("recalibrate",):
        time.sleep(0.9)
        to_bridge("*b" if a.language == "ko" else "$" + re.sub(r"[;\r\n]", " ", a.reply)[:140] + ";")


app = FastAPI(title="MISO Hub")
app.add_middleware(CORSMiddleware, allow_origins=["http://localhost:8765", "http://127.0.0.1:8765"],
                   allow_methods=["GET", "POST"], allow_headers=["Content-Type"])


@app.get("/health")
def health() -> dict[str, Any]:
    with lock:
        age = round(time.time() - state_at, 1) if state_at else None
    return {"ok": True, "model": MODEL, "remembered_turns": len(chat) // 2, "bridge": bridge_ok,
            "sensor_data_age_s": age, "cloud": cloud}


@app.get("/context")
def context() -> dict[str, Any]:
    """What the AI sees right now (for checking)."""
    return {"context": context_text(None)}


@app.post("/reset")
def reset() -> dict[str, Any]:
    chat.clear()
    return {"ok": True}


@app.post("/ask")
def ask(body: AskIn) -> dict[str, Any]:
    question = body.question.strip()
    if body.react:
        to_bridge("[t;")                             # MISO's thinking face until the answer's words come out
    user_turn = types.Content(role="user", parts=[types.Part(text=context_text(body.sensors) + "\n\nQuestion: " + question)])
    started = time.time()
    config = types.GenerateContentConfig(system_instruction=SYSTEM, response_mime_type="application/json",
                                         response_schema=Answer, temperature=0.7, max_output_tokens=2048)
    resp, used, last_error, busy = None, MODEL, None, True
    for attempt in range(2):                 # busy, slow or retired -> try the next model; then once more after a pause
        if attempt:
            time.sleep(2.5)
        for model in [MODEL, *BACKUP_MODELS]:
            try:
                resp = client.models.generate_content(model=model, contents=[*chat, user_turn], config=config)
                used = model
                break
            except Exception as e:
                last_error = e
                msg = str(e)
                print(f"  {model} failed: {msg[:120]}", flush=True)
                if not any(c in msg for c in ("503", "429", "504", "404", "UNAVAILABLE", "RESOURCE_EXHAUSTED",
                                              "DEADLINE", "timed out", "Timeout", "overloaded")):
                    busy = False             # a key or request problem won't be fixed by another model
                    break
        if resp is not None or not busy:
            break
    if resp is None and busy:                # Google's servers are overloaded: a friendly spoken reply instead of an error
        ko = bool(re.search(r"[가-힣]", question))
        reply = ("지금 생각이 너무 많아서 머리가 복잡해요. 잠시 후에 다시 물어봐 주세요!" if ko else
                 "My thinking cloud is very busy right now. Please ask me again in a few seconds!")
        answer = Answer(reply=reply, emotion="tired", action="none", face_color="", language="ko" if ko else "en")
        print(f"[{datetime.now().isoformat(timespec='seconds')}] Q: {question!r} -> all models busy, said sorry", flush=True)
        voice_to_phone(body.phone_id, answer.language, answer.reply)
        if body.react:
            threading.Thread(target=react, args=(answer, body.chirp), daemon=True).start()
        return {**answer.model_dump(), "ms": int((time.time() - started) * 1000), "model": "none (Gemini busy)", "fallback": True}
    if resp is None:
        to_bridge("[0;")
        raise HTTPException(status_code=502, detail=f"Gemini request failed: {last_error}")
    answer = resp.parsed if isinstance(resp.parsed, Answer) else None
    if answer is None:
        try:
            answer = Answer.model_validate_json(resp.text or "")
        except Exception:
            to_bridge("[0;")
            raise HTTPException(status_code=502, detail="Gemini gave no usable answer, please ask again.")
    chat.append(types.Content(role="user", parts=[types.Part(text="Question: " + question)]))
    chat.append(types.Content(role="model", parts=[types.Part(text=answer.model_dump_json())]))
    ms = int((time.time() - started) * 1000)
    record = {"time": datetime.now().isoformat(timespec="seconds"), "question": question, "reply": answer.reply,
              "emotion": answer.emotion, "action": answer.action, "face_color": answer.face_color,
              "language": answer.language, "ms": ms, "model": used}
    with LOG_FILE.open("a", encoding="utf-8") as f:
        f.write(json.dumps(record, ensure_ascii=False) + "\n")
    cloud_add("conversations", {k: v for k, v in record.items() if k != "time"})
    print(f"[{record['time']}] Q: {question!r} -> {answer.emotion}/{answer.action}: {answer.reply!r} ({ms} ms, {used})", flush=True)
    voice_to_phone(body.phone_id, answer.language, answer.reply)   # a connected phone speaks every answer
    if body.react:
        threading.Thread(target=react, args=(answer, body.chirp), daemon=True).start()
    return {**answer.model_dump(), "ms": ms, "model": used}


# ============================================================ alerts: anomaly detection + responses
# Methods (course rules): threshold, fast change, statistical outlier, several sensors together, sensor failure.
# Each alert opens once, can escalate, and closes when the reading is back to normal (with hysteresis / hold times).
# Responses: web app (banner + browser notification), MISO (face + sound), cloud log, Discord (if MISO_DISCORD_WEBHOOK).
alert_lock = threading.Lock()
active_alerts: dict[str, dict[str, Any]] = {}
alert_log: deque[dict[str, Any]] = deque(maxlen=600)
rule_state: dict[str, dict[str, Any]] = {}
LEVELS = {"info": 0, "warning": 1, "critical": 2}
DISCORD = user_env("MISO_DISCORD_WEBHOOK")
TG_TOKEN = user_env("MISO_TELEGRAM_TOKEN")      # Telegram bot (the token is never printed or logged)
TG_CHAT = user_env("MISO_TELEGRAM_CHAT")
last_robot_alert = 0.0


def alert_doc(a: dict[str, Any]) -> dict[str, Any]:
    doc = {k: a.get(k) for k in ("id", "key", "kind", "level", "sensor", "title", "message", "value", "active", "acked", "hour")}
    doc["time"] = datetime.fromtimestamp(a["started"], timezone.utc)
    doc["ended"] = datetime.fromtimestamp(a["ended"], timezone.utc) if a.get("ended") else None
    doc["responses"] = a.get("responses", [])
    return doc


def alert_json(a: dict[str, Any]) -> dict[str, Any]:
    j = {k: a.get(k) for k in ("id", "key", "kind", "level", "sensor", "title", "message", "value", "active", "acked", "responses")}
    j["started"] = int(a["started"] * 1000)
    j["ended"] = int(a["ended"] * 1000) if a.get("ended") else None
    return j


def post_discord(a: dict[str, Any]) -> None:
    icon = {"critical": "\U0001F6A8", "warning": "⚠️", "info": "ℹ️"}.get(a["level"], "")
    try:
        requests.post(DISCORD, json={"content": f"{icon} **MISO {a['level']}: {a['title']}**\n{a['message']}"}, timeout=8)
    except Exception:
        pass


def post_telegram(a: dict[str, Any]) -> None:
    icon = {"critical": "\U0001F6A8", "warning": "⚠️", "info": "ℹ️"}.get(a["level"], "")
    with lock:
        ip = (state or {}).get("ip")
    text = f"{icon} MISO {a['level']}: {a['title']}\n{a['message']}"
    body: dict[str, Any] = {"chat_id": TG_CHAT, "text": text}
    if ip:
        body["reply_markup"] = {"inline_keyboard": [[{"text": "\U0001F4F1 Open MISO app", "url": f"http://{ip}/"}]]}
    try:
        r = requests.post(f"https://api.telegram.org/bot{TG_TOKEN}/sendMessage", json=body, timeout=10)
        if r.status_code == 400 and "reply_markup" in body:   # Telegram refused the local link button: send the text only
            body.pop("reply_markup")
            requests.post(f"https://api.telegram.org/bot{TG_TOKEN}/sendMessage", json=body, timeout=10)
    except Exception:
        pass


def respond(a: dict[str, Any]) -> None:
    """React to a new (or escalated) alert. The web app shows every alert by itself."""
    global last_robot_alert
    a["responses"] = ["web app", "cloud"]
    with lock:
        fresh = bool(state) and time.time() - state_at < 10
    if a["level"] != "info" and fresh and bridge_ok and time.time() - last_robot_alert > 45:
        last_robot_alert = time.time()
        emote = "*s" if a["kind"] == "sensor_failure" else "*u" if a["level"] == "critical" else "*q"
        words = re.sub(r"[;\r\n]", " ", a["title"])[:60]
        threading.Thread(target=lambda: (to_bridge(emote), time.sleep(1.6), to_bridge("$" + words + ";")), daemon=True).start()
        a["responses"].append("MISO (face + sound)")
    if DISCORD and a["level"] != "info":
        threading.Thread(target=post_discord, args=(a,), daemon=True).start()
        a["responses"].append("Discord")
    if TG_TOKEN and TG_CHAT and a["level"] != "info":
        threading.Thread(target=post_telegram, args=(a,), daemon=True).start()
        a["responses"].append("Telegram")


def open_alert(key: str, kind: str, level: str, sensor: Optional[str], title: str, message: str, value: Any = None) -> None:
    now = time.time()
    with alert_lock:
        a = active_alerts.get(key)
        if a:                                    # already open: keep the text current, escalate if worse
            a["message"], a["value"], a["last"] = message, value, now
            if LEVELS[level] <= LEVELS[a["level"]]:
                return
            a["level"], a["title"] = level, title
            new = False
        else:
            a = {"id": datetime.now().strftime("%Y%m%d-%H%M%S-") + key, "key": key, "kind": kind, "level": level,
                 "sensor": sensor, "title": title, "message": message, "value": value, "started": now, "last": now,
                 "ended": None, "active": True, "acked": False, "hour": hour_key(now)}
            active_alerts[key] = a
            alert_log.append(a)
            new = True
    respond(a)
    cloud_put("alerts", a["id"], alert_doc(a))
    with lock:
        events.append((now, "alert", f"Alert ({a['level']}): {title}"))
    print(f"[{datetime.now():%H:%M:%S}] ALERT {'new' if new else 'escalated'} {level} {kind}: {title} - {message}", flush=True)


def close_alert(key: str) -> None:
    with alert_lock:
        a = active_alerts.pop(key, None)
        if not a:
            return
        a["active"], a["ended"] = False, time.time()
    cloud_put("alerts", a["id"], alert_doc(a))
    print(f"[{datetime.now():%H:%M:%S}] alert closed: {a['title']}", flush=True)


def rule(key: str, on: bool, off: bool, hold: float, clear_hold: float, make) -> None:
    """A condition alert: opens after `on` held `hold` s, closes after `off` held `clear_hold` s."""
    now = time.time()
    st = rule_state.setdefault(key, {"on": None, "off": None})
    st["on"] = (st["on"] or now) if on else None
    st["off"] = (st["off"] or now) if off else None
    if on and (key in active_alerts or now - st["on"] >= hold):
        open_alert(key, *make())
    elif key in active_alerts and off and now - st["off"] >= clear_hold:
        close_alert(key)


def pulse(key: str, on: bool, ttl: float, make) -> None:
    """A one-off event alert (a fast change, a spike): stays open `ttl` s after it was last seen."""
    if on:
        open_alert(key, *make())
    else:
        a = active_alerts.get(key)
        if a and time.time() - a["last"] >= ttl:
            close_alert(key)


def series(key: str, seconds: float) -> list[tuple[float, float]]:
    cutoff = time.time() - seconds
    with lock:
        return [(t, d[key]) for t, d in history if t >= cutoff and num(d.get(key))]


def rows_since(seconds: float) -> list[dict[str, Any]]:
    cutoff = time.time() - seconds
    with cache_lock:
        return [r for r in raw_cache if r["ts"] >= cutoff]


def pct(vals: list[float], q: float) -> float:
    s = sorted(vals)
    return s[min(len(s) - 1, max(0, int(round(q * (len(s) - 1)))))]


def change(key: str, window: float, recent: float = 20) -> Optional[tuple[float, float, float]]:
    """(rise, drop, low) over the window: the last `recent` s (median) vs. the earlier low (10th) / high (90th percentile)."""
    now = time.time()
    ser = series(key, window)
    new = [v for t, v in ser if t >= now - recent]
    old = [v for t, v in ser if t < now - recent]
    if len(new) < 5 or len(old) < window * 0.6:   # needs most of the window (2 data lines a second)
        return None
    m = statistics.median(new)
    low = pct(old, 0.1)
    return m - low, pct(old, 0.9) - m, low


def air_baseline() -> Optional[float]:
    vals = [r["air"] for r in rows_since(6 * 3600) if num(r.get("air")) and r["air"] >= 40]
    return statistics.median(vals) if len(vals) >= 60 else None


ENGINE_START = time.time()
outlier_seen = 0.0


def check_alerts() -> None:
    global outlier_seen
    now = time.time()
    with lock:
        s = dict(state)
        age = now - state_at if state_at else None
    # --- sensor failure: MISO itself offline
    offline = (age is None and now - ENGINE_START > 60) or (age is not None and age > 30)
    why = ("No data from MISO for over 30 s: check the USB cable and that MISO is powered."
           if bridge_ok else "The bridge isn't running or COM7 is busy: start start_miso_app.cmd.")
    rule("offline", offline, not offline, 0, 5, lambda: ("sensor_failure", "critical", None, "MISO is offline", why))
    if offline or not s:
        return
    if "test" in active_alerts and now - active_alerts["test"]["started"] > 60:
        close_alert("test")
    warm = not s.get("airWarm")
    t, h = s.get("t"), s.get("h")

    # --- sensor failure: a sensor stops answering, reads ~0 V, or reports impossible values
    for k, name, pin in (("t", "Temperature/humidity sensor (DHT11)", "GPIO 38"),
                         ("light", "Light sensor (KY-018)", "GPIO 4"), ("air", "Air sensor (MQ-135)", "GPIO 6"),
                         ("noise", "Microphone (INMP441)", "SD 40, WS 42, SCK 41, L/R to GND, VDD to 3V3")):
        miss = s.get(k) is None
        rule("missing_" + k, miss, not miss, 60, 20, lambda k=k, name=name, pin=pin: (
            "sensor_failure", "warning", k, f"{name} not responding", f"No reading for over a minute. Check its wires ({pin})."))
    air5 = [v for _, v in series("air", 300)]
    if warm and (s.get("up") or 0) > 240 and len(air5) > 300:
        # a working MQ-135 gives a steady level of a few hundred mV; a loose wire / unpowered module gives a weak,
        # jumpy signal near 0 V (robust spread = 1.4826 x median absolute deviation, over the last 5 minutes)
        m5 = statistics.median(air5)
        spread = statistics.median([abs(v - m5) for v in air5]) * 1.4826
        lost = m5 < 200 and spread >= max(20, 0.25 * m5)
        rule("air_dead", lost, m5 >= 200 or spread < 0.15 * m5, 30, 60, lambda: (
            "sensor_failure", "warning", "air", "Air sensor signal lost",
            f"The MQ-135 gives a weak, jumpy signal (about {m5:.0f} ± {spread:.0f} mV); a working sensor is steady at a few "
            "hundred mV. Its 5 V power or its A0 wire to the 10k divider is probably off.", round(m5)))
    bad = (num(t) and not -5 <= t <= 55) or (num(h) and not 1 <= h <= 99)
    rule("impossible", bad, not bad, 10, 30, lambda: (
        "sensor_failure", "warning", "t", "Impossible temperature/humidity",
        f"{t} °C / {h} % is outside what the DHT11 can measure: loose data wire or a faulty sensor.", t))

    # --- thresholds (held for a while so a breath or a hand doesn't trigger them)
    if num(t):
        rule("temp_high", t >= 30, t <= 29, 60, 120, lambda: (
            "threshold", "critical" if t >= 35 else "warning", "t", "Too hot",
            f"{t:.0f} °C (comfortable is 20-26 °C). Open a window or turn on the AC.", t))
        rule("temp_low", t <= 18, t >= 19, 60, 120, lambda: (
            "threshold", "warning", "t", "Too cold", f"{t:.0f} °C (comfortable is 20-26 °C). Close the window or wear a jacket.", t))
    if num(h):
        rule("hum_high", h >= 70, h <= 66, 120, 120, lambda: (
            "threshold", "warning", "h", "Very humid", f"{h:.0f} % (comfortable is 30-60 %). Air the room; mould grows if it stays this humid.", h))
        rule("hum_low", h <= 25, h >= 28, 120, 120, lambda: (
            "threshold", "info", "h", "Very dry air", f"{h:.0f} % (comfortable is 30-60 %). Drink some water; a humidifier helps.", h))
    n2 = [v for _, v in series("noise", 120)]            # the last 2 minutes of room noise (MISO's own sounds left out)
    if len(n2) > 120:
        nmed = statistics.median(n2)
        rule("noise_loud", nmed >= 70, nmed <= 62, 60, 120, lambda: (
            "threshold", "critical" if nmed >= 80 else "warning", "noise", "Too loud to study",
            f"About {nmed:.0f} dB for minutes (a quiet study room is 40-55 dB). Ask people to talk more quietly, or use earplugs.",
            round(nmed)))
    base = air_baseline()
    a_now =statistics.median([v for _, v in series("air", 20)] or [0]) if series("air", 20) else None
    if warm and base and a_now is not None:
        worse = a_now >= base * 1.5 and a_now - base >= 150
        rule("air_bad", worse, a_now <= base * 1.25, 60, 120, lambda: (
            "threshold", "critical" if a_now >= base * 2 and a_now - base >= 300 else "warning", "air", "Bad air",
            f"Air sensor {a_now:.0f} mV vs. the usual {base:.0f} mV ({(a_now / base - 1) * 100:+.0f} %). Open a window.", a_now))

    # --- several sensors together (fewer false alerts than one sensor alone)
    if num(t) and num(h):
        di = 0.81 * t + 0.01 * h * (0.99 * t - 14.3) + 46.3
        rule("discomfort", di >= 75, di <= 73, 120, 120, lambda: (
            "multi_sensor", "warning", "h", "Hot and humid: uncomfortable",
            f"Discomfort index {di:.0f} from {t:.0f} °C and {h:.0f} % (above 75 most people feel uncomfortable).", round(di)))

    # --- fast changes (from the live data, two lines a second)
    ct, ch, ca = change("t", 300), change("h", 180), change("air", 300) if warm else None
    pulse("temp_rise", bool(ct and ct[0] >= 2), 600, lambda: (
        "fast_change", "warning", "t", "Temperature rising fast",
        f"+{ct[0]:.0f} °C in 5 minutes: heater, direct sun, many people or something hot near MISO.", ct[0]))
    pulse("temp_drop", bool(ct and ct[1] >= 2), 600, lambda: (
        "fast_change", "info", "t", "Temperature dropping fast", f"-{ct[1]:.0f} °C in 5 minutes: window opened or AC on?", -ct[1]))
    pulse("hum_jump", bool(ch and ch[0] >= 12), 300, lambda: (
        "fast_change", "info", "h", "Humidity jumped", f"+{ch[0]:.0f} % in 3 minutes: breath, a kettle, wet clothes or rain.", ch[0]))
    air_fast = bool(ca and ca[0] >= max(120, 0.4 * ca[2]))
    pulse("air_jump", air_fast, 600, lambda: (
        "fast_change", "warning", "air", "Air getting worse fast",
        f"+{ca[0]:.0f} mV in 5 minutes (+{ca[0] / max(ca[2], 1) * 100:.0f} %): smoke, spray, food or many people.", ca[0]))
    pulse("heat_smoke", bool(ct and ct[0] >= 2 and ca and ca[0] >= max(100, 0.3 * ca[2])), 600, lambda: (
        "multi_sensor", "critical", "t", "Heat and bad air together",
        "Temperature and air quality got worse at the same time. Check for smoke or fire!", ct[0]))

    # --- several sensors over the last 30 / 15 minutes (from the 30-s readings)
    r30 = rows_since(1800)
    if warm and len(r30) >= 40:
        here = sum(1 for r in r30 if num(r.get("dist")) and r["dist"] < 120) / len(r30)
        def mid(rows, k):
            v = [r[k] for r in rows if num(r.get(k))]
            return statistics.median(v) if v else None
        a0, a1, h0, h1, t0, t1 = mid(r30[:10], "air"), mid(r30[-10:], "air"), mid(r30[:10], "h"), mid(r30[-10:], "h"), mid(r30[:10], "t"), mid(r30[-10:], "t")
        if None not in (a0, a1, h0, h1, t0, t1) and a0 > 0:
            ar, ap = a1 - a0, (a1 - a0) / a0
            stuffy = here >= 0.5 and ar >= 60 and ap >= 0.2 and (h1 - h0 >= 3 or t1 - t0 >= 1)
            rule("stuffy", stuffy, ap < 0.1, 0, 300, lambda: (
                "multi_sensor", "warning", "air", "Stuffy room",
                f"Someone has been here for 30 minutes while the air (+{ap * 100:.0f} %) and humidity (+{h1 - h0:.0f} %) kept rising. Open a window for 5 minutes.", round(ar)))
    r15, r24 = rows_since(900), rows_since(86400)
    lv = [r["light"] for r in r24 if num(r.get("light"))]
    if len(r15) >= 25 and len(lv) >= 200 and pct(lv, 0.9) - pct(lv, 0.1) >= 600:
        thr = (pct(lv, 0.1) + pct(lv, 0.9)) / 2          # between this room's usual dark and lit levels
        l15 = [r["light"] for r in r15 if num(r.get("light"))]
        lit = bool(l15) and statistics.median(l15) < thr  # lower mV = brighter
        nobody = (not any(num(r.get("dist")) and r["dist"] < 150 for r in r15)
                  and increments([r.get("touches") for r in r15]) == 0 and increments([r.get("knocks") for r in r15]) == 0)
        rule("lights_empty", lit and nobody, not (lit and nobody), 0, 60, lambda: (
            "multi_sensor", "info", "light", "Lights on, nobody here",
            "The room has been lit for 15 minutes with nobody at the desk. Turn off the lights to save energy."))

    # --- statistical outliers: the newest 30-s reading vs. the last hour (robust z-score with median and MAD)
    r60 = rows_since(3600)
    if len(r60) >= 40 and r60[-1]["ts"] != outlier_seen:
        outlier_seen = r60[-1]["ts"]
        for k, floor, unit, name in (("t", 0.5, "°C", "temperature"), ("h", 1.0, "%", "humidity"),
                                     ("light", 25, "mV", "light"), ("air", 15, "mV", "air")):
            vals = [r[k] for r in r60[:-1] if num(r.get(k))]
            x = r60[-1].get(k)
            if not num(x) or len(vals) < 30:
                continue
            m = statistics.median(vals)
            scale = max(statistics.median([abs(v - m) for v in vals]) * 1.4826, floor)
            z = (x - m) / scale
            if abs(z) >= 6:
                open_alert("outlier_" + k, "outlier", "info", k, f"Unusual {name} reading",
                           f"{x:.0f} {unit} while the last hour was around {m:.0f} {unit} (robust z = {z:+.0f}). "
                           "A one-off spike usually means a loose wire or something touching the sensor.", x)
    for key in [k for k, a in list(active_alerts.items()) if k.startswith("outlier_") and now - a["last"] > 300]:
        close_alert(key)


def alert_engine() -> None:
    while True:
        time.sleep(5)
        try:
            check_alerts()
        except Exception as e:
            print("  alert engine error:", repr(e)[:200], flush=True)


# ============================================================ API for the web app's History, Cloud and Alerts views
def day_rows(days: int = 7) -> list[dict[str, Any]]:
    """One summary row per local day (newest first), from the hourly summaries."""
    hs = hourly_now()
    with alert_lock:
        alerts_by_day: dict[str, int] = {}
        for a in alert_log:
            if a.get("kind") != "test":
                d = datetime.fromtimestamp(a["started"]).strftime("%Y-%m-%d")
                alerts_by_day[d] = alerts_by_day.get(d, 0) + 1
    out = []
    today = datetime.now().date()
    for i in range(days):
        d = (today - timedelta(days=i)).strftime("%Y-%m-%d")
        hrs = [v for k, v in hs.items() if k.startswith(d) and v.get("n")]
        n = sum(v["n"] for v in hrs)
        row: dict[str, Any] = {"date": d, "hours": len(hrs), "readings": n,
                               "coverage": round(100 * n / (24 * 3600 / READING_EVERY_S)), "today": i == 0}
        for k in ("t", "h", "light", "air", "noise"):
            parts = [(v[k], v["n"]) for v in hrs if isinstance(v.get(k), dict)]
            if parts:
                row[k] = {"avg": round(sum(p["avg"] * w for p, w in parts) / sum(w for _, w in parts), 1),
                          "min": min(p["min"] for p, _ in parts), "max": max(p["max"] for p, _ in parts)}
            else:
                row[k] = None
        row["present_h"] = round(sum(v.get("present_min", 0) for v in hrs) / 60, 1)
        row["knocks"] = sum(v.get("knocks", 0) for v in hrs)
        row["touches"] = sum(v.get("touches", 0) for v in hrs)
        row["alerts"] = alerts_by_day.get(d, 0)
        out.append(row)
    return out


@app.get("/cloud")
def cloud_overview() -> dict[str, Any]:
    days = day_rows(max(7, int((time.time() - history_start()) // 86400) + 2))
    streak = 0                                   # consecutive days with data, ending today
    for i, d in enumerate(days[:7]):
        if d["hours"] >= (1 if i == 0 else 20):  # today counts once it has data; earlier days need 20+ hours
            streak += 1
        else:
            break
    r24 = rows_since(86400)
    with alert_lock:
        n_active = len(active_alerts)
        n_week = sum(1 for a in alert_log if a.get("kind") != "test" and a["started"] > time.time() - 7 * 86400)
    first = cloud_info.get("first_reading")
    with lock:
        s = dict(state) if state and time.time() - state_at < 10 else {}
    esp = {k: s.get(k) for k in ("wifi", "rssi", "cloudAge", "cloudQ", "cloudCode")} if s else None
    return {"cloud": cloud, "esp": esp, "first_reading": int(first * 1000) if first else None, "loaded": cloud_info["loaded"],
            "streak_days": streak, "goal_days": 7, "days": days, "readings_24h": len(r24), **cloud_totals(),
            "coverage_24h": round(100 * len(r24) / (86400 / READING_EVERY_S)), "alerts_active": n_active, "alerts_7d": n_week}


def hourly_now() -> dict[str, dict[str, Any]]:
    """All hourly summaries, plus summaries made on the spot for recent hours that have none yet."""
    with cache_lock:
        hs = dict(hourly)
    by: dict[str, list[dict[str, Any]]] = {}
    for r in rows_since(86400):
        by.setdefault(hour_key(r["ts"]), []).append(r)
    for k, rows in by.items():
        if k not in hs or (hs[k].get("n") or 0) < len(rows):
            hs[k] = summarize(k, rows)
    return hs


def cloud_totals() -> dict[str, Any]:
    """Everything stored: readings, hours and days with data (shown big on the History view)."""
    hs = hourly_now()
    with_data = {k: v for k, v in hs.items() if v.get("n")}
    days = sorted({k[:10] for k in with_data})
    return {"total_readings": sum(v["n"] for v in with_data.values()), "hours_logged": len(with_data),
            "days_logged": len(days), "first_day": days[0] if days else None, "last_day": days[-1] if days else None}


@app.get("/history")
def history_view(range_: str = Query("24h", alias="range")) -> dict[str, Any]:
    now = time.time()
    if range_ in ("7d", "all"):
        step = 3600
        start = (int(now // 3600) - 7 * 24 + 1) * 3600 if range_ == "7d" else history_start()
        hs = hourly_now()
        pts = []
        for i in range(int((now - start) // step) + 1):
            ts = start + i * step
            hsum = hs.get(hour_key(ts))
            p: dict[str, Any] = {"ts": int(ts * 1000), "n": hsum.get("n", 0) if hsum else 0}
            for k in SENSORS:
                v = hsum.get(k) if hsum else None
                p[k] = v["avg"] if isinstance(v, dict) else None
                if k != "dist":
                    p[k + "_min"] = v["min"] if isinstance(v, dict) else None
                    p[k + "_max"] = v["max"] if isinstance(v, dict) else None
            p["present"] = round(hsum["present_min"] / 60, 3) if hsum and hsum.get("n") else None
            p["knocks"] = hsum.get("knocks") if hsum and hsum.get("n") else None
            pts.append(p)
    else:
        span, step = (3600, READING_EVERY_S) if range_ == "1h" else (86400, 300)
        start = (int((now - span) // step) + 1) * step
        rows = rows_since(now - start + 1)
        buckets: list[list[dict[str, Any]]] = [[] for _ in range(int((now - start) // step) + 1)]
        prev_k = None
        for r in rows:
            k = r.get("knocks")
            r["_kinc"] = (k - prev_k if k >= prev_k else k) if num(k) and num(prev_k) else 0
            prev_k = k if num(k) else prev_k
            i = int((r["ts"] - start) // step)
            if 0 <= i < len(buckets):
                buckets[i].append(r)
        pts = []
        for i, b in enumerate(buckets):
            p = {"ts": int((start + i * step) * 1000), "n": len(b)}
            for k in SENSORS:
                v = [r[k] for r in b if num(r.get(k))]
                p[k] = round(sum(v) / len(v), 1) if v else None
                if k != "dist":
                    p[k + "_min"] = min(v) if v else None
                    p[k + "_max"] = max(v) if v else None
            p["present"] = round(sum(1 for r in b if num(r.get("dist")) and r["dist"] < PRESENT_CM) / len(b), 3) if b else None
            p["knocks"] = sum(r["_kinc"] for r in b) if b else None
            pts.append(p)
    with alert_lock:
        al = [alert_json(a) for a in alert_log if a["started"] >= start and a.get("kind") != "test"]
    src = "Cloud Firestore" if cloud_info["loaded"] else "this laptop (cloud history not loaded)"
    return {"range": range_, "step_s": step, "start": int(start * 1000), "end": int(now * 1000), "points": pts,
            "alerts": al, "source": src}


@app.get("/alerts")
def alerts_view() -> dict[str, Any]:
    with alert_lock:
        act = sorted(active_alerts.values(), key=lambda a: (-LEVELS[a["level"]], -a["started"]))
        recent = [alert_json(a) for a in reversed(alert_log) if a["started"] > time.time() - 7 * 86400][:120]
        return {"active": [alert_json(a) for a in act], "recent": recent, "discord": bool(DISCORD), "telegram": bool(TG_TOKEN and TG_CHAT)}


@app.post("/alerts/test")
def alerts_test() -> dict[str, Any]:
    open_alert("test", "test", "warning", None, "Test alert",
               "Sent from the web app to check every response: web app, MISO, cloud" + (", Discord" if DISCORD else "") +
               ". It closes by itself after a minute.")
    return {"ok": True}


@app.post("/alerts/{alert_id}/ack")
def alerts_ack(alert_id: str) -> dict[str, Any]:
    with alert_lock:
        a = next((x for x in alert_log if x.get("id") == alert_id), None)
        if not a:
            raise HTTPException(status_code=404, detail="no such alert")
        a["acked"] = True
    cloud_put("alerts", a["id"], alert_doc(a))
    return {"ok": True}


@app.get("/export.csv")
def export_csv(range_: str = Query("24h", alias="range")) -> Response:
    buf = io.StringIO()
    w = csv.writer(buf)
    day = datetime.now().strftime("%Y-%m-%d")
    if range_ in ("7d", "all"):
        name = f"miso_hourly_{'all_days' if range_ == 'all' else '7days'}_{day}.csv"
        w.writerow(["hour", "readings", "temp_avg_C", "temp_min_C", "temp_max_C", "hum_avg_pct", "hum_min_pct", "hum_max_pct",
                    "light_avg_mV", "air_avg_mV", "air_max_mV", "noise_avg_dB", "noise_max_dB", "someone_present_min",
                    "knocks", "touches", "alerts"])
        hs = sorted(hourly_now().items())
        g = lambda v, k, f: v[k][f] if isinstance(v.get(k), dict) else ""
        since = hour_key(history_start()) if range_ == "all" else (datetime.now() - timedelta(days=7)).strftime("%Y-%m-%dT%H")
        for key, v in hs:
            if key >= since and v.get("n"):
                w.writerow([key.replace("T", " ") + ":00", v.get("n"), g(v, "t", "avg"), g(v, "t", "min"), g(v, "t", "max"),
                            g(v, "h", "avg"), g(v, "h", "min"), g(v, "h", "max"), g(v, "light", "avg"), g(v, "air", "avg"),
                            g(v, "air", "max"), g(v, "noise", "avg"), g(v, "noise", "max"), v.get("present_min"),
                            v.get("knocks"), v.get("touches"), v.get("alerts")])
    elif range_ == "alerts":
        name = f"miso_alerts_{day}.csv"
        w.writerow(["started", "ended", "level", "method", "sensor", "title", "message", "responses"])
        with alert_lock:
            for a in alert_log:
                w.writerow([datetime.fromtimestamp(a["started"]).isoformat(sep=" ", timespec="seconds"),
                            datetime.fromtimestamp(a["ended"]).isoformat(sep=" ", timespec="seconds") if a.get("ended") else "",
                            a["level"], a["kind"], a.get("sensor") or "", a["title"], a["message"], " + ".join(a.get("responses") or [])])
    else:
        name = f"miso_readings_24h_{day}.csv"
        cols = ["t", "h", "light", "air", "dist", "noise", "noisePk", "knocks", "touches", "mood", "fx", "asleep"]
        w.writerow(["time"] + cols)
        for r in rows_since(86400):
            w.writerow([datetime.fromtimestamp(r["ts"]).isoformat(sep=" ", timespec="seconds")] + ["" if r.get(c) is None else r.get(c) for c in cols])
    return Response(buf.getvalue().encode("utf-8-sig"), media_type="text/csv",
                    headers={"Content-Disposition": f'attachment; filename="{name}"'})


if __name__ == "__main__":
    threading.Thread(target=collector, daemon=True).start()
    threading.Thread(target=uploader, daemon=True).start()
    threading.Thread(target=alert_engine, daemon=True).start()
    print(f"MISO Hub on http://127.0.0.1:{PORT}  (AI model {MODEL}). Close this window to stop.", flush=True)
    uvicorn.run(app, host="127.0.0.1", port=PORT, log_level="warning")
