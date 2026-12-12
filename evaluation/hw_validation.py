# -*- coding: utf-8 -*-
"""Hardware validation from MISO's own deployment logs (Firestore readings + events, 21 Nov - 10 Dec 2026).
Two independent recording paths on the robot are compared: the event stream (each reaction when it fired, with the value
the firmware measured) and the periodic telemetry (one reading every 30 s, uploaded by the ESP32 itself).
  1. telemetry chain: sessions, upload intervals, completeness, Wi-Fi signal, logged upload failures
  2. sensor availability: share of readings in which each channel returned a value
  3. agreement of the two recording paths (events: USB -> laptop hub -> Firestore, laptop clock; telemetry: Wi-Fi -> Firestore,
     robot clock). noisePk, dist and fx are snapshots at upload time, so they are not compared with events.
  4. physical plausibility: noise with / without someone in front of the robot, knock counter vs knock events
Output: results/hw_validation.json (+ arrays for the figure in results/hw_validation_arrays.json)"""
import os, re, json, collections
from datetime import datetime
import numpy as np
from scipy.stats import mannwhitneyu

HERE = os.path.dirname(os.path.abspath(__file__))
D = next(p for p in (os.path.join(HERE, "..", "data"), os.path.join(HERE, "data")) if os.path.exists(os.path.join(p, "readings.json")))
R = json.load(open(os.path.join(D, "readings.json"))); E = json.load(open(os.path.join(D, "events.json")))
ts = lambda s: datetime.fromisoformat(s.replace("Z", "+00:00")).timestamp()
for x in R: x["_t"] = ts(x["time"])
for x in E: x["_t"] = ts(x["time"])
R.sort(key=lambda x: x["_t"]); E.sort(key=lambda x: x["_t"])
dev = [x for x in R if x.get("src") == "esp32"]
out, arr = {}, {}

# ---- 1. telemetry chain (readings uploaded by the ESP32 itself)
GAP = 600.0                                              # a pause of > 10 min starts a new powered session
t = np.array([x["_t"] for x in dev]); dt = np.diff(t)
cuts = np.where(dt > GAP)[0]
starts = np.r_[0, cuts + 1]; ends = np.r_[cuts, len(t) - 1]
inside = dt[dt <= GAP]
sess = [(t[a], t[b], b - a + 1) for a, b in zip(starts, ends)]
expected = sum(int(round((b - a) / 30.0)) + 1 for a, b, _ in sess)
dur_h = sum(b - a for a, b, _ in sess) / 3600
rssi = np.array([x["rssi"] for x in dev if isinstance(x.get("rssi"), (int, float))])
fails = [x for x in E if x["kind"] == "cloud" and "failed" in x["text"]]
joins = [int(m.group(1)) for x in E if x["kind"] == "wifi" for m in [re.search(r"\((-?\d+) dBm\)", x["text"])] if m]
dup = len(dev) - len({(x["time"]) for x in dev})
out["telemetry"] = {
    "readings_total": len(R),
    "days_with_readings_kst": len({datetime.utcfromtimestamp(x["_t"] + 9 * 3600).strftime("%Y-%m-%d") for x in R}),
    "hours_with_readings": len({x["time"][:13] for x in R}), "reading_hours_at_30s": round(len(R) * 30 / 3600, 1),
    "readings_device": len(dev), "readings_hub": sum(1 for x in R if x.get("src") == "hub"),
    "readings_untagged": sum(1 for x in R if x.get("src") is None),
    "sessions": len(sess), "powered_hours": round(dur_h, 1),
    "interval_s_median": round(float(np.median(inside)), 2),
    "interval_s_p5_p95": [round(float(np.percentile(inside, 5)), 1), round(float(np.percentile(inside, 95)), 1)],
    "interval_within_30pm3_pct": round(100 * float(np.mean(np.abs(inside - 30) <= 3)), 1),
    "intervals_over_90s": int(np.sum(inside > 90)),
    "completeness_pct": round(100 * len(dev) / expected, 1), "expected_slots": expected,
    "duplicates": dup, "upload_failures_logged": len(fails),
    "rssi_dBm_median": float(np.median(rssi)), "rssi_dBm_p5_p95": [float(np.percentile(rssi, 5)), float(np.percentile(rssi, 95))],
    "rssi_n": int(len(rssi)), "wifi_joins": len(joins),
    "wifi_join_dBm_median": float(np.median(joins)) if joins else None,
}
arr["intervals"] = inside.round(2).tolist(); arr["rssi"] = rssi.tolist()

# ---- 2. sensor availability (share of device readings with a value)
CH = {"temperature (DHT11)": "t", "humidity (DHT11)": "h", "light (KY-018)": "light", "distance (HC-SR04)": "dist",
      "noise (INMP441)": "noise", "air (MQ-135)": "air"}
av = {}
for lab, k in CH.items():
    v = [x.get(k) for x in dev]
    av[lab] = round(100 * float(np.mean([isinstance(z, (int, float)) for z in v])), 1)
out["availability_pct"] = av
lt = [x["light"] for x in dev if isinstance(x.get("light"), (int, float))]

# ---- 3. event-telemetry agreement
tr = np.array([x["_t"] for x in R])
def next_reading(te, win=35.0):
    i = int(np.searchsorted(tr, te))
    return R[i] if i < len(R) and tr[i] - te <= win else None
def near_readings(te, win=20.0):
    a, b = np.searchsorted(tr, te - win), np.searchsorted(tr, te + win)
    return R[a:b]
agree = {}
# knock: the cumulative knock counter must increase between the readings around the event
kn = [x for x in E if x["kind"] == "knock"]
ok = []
for x in kn:
    i = int(np.searchsorted(tr, x["_t"]))
    if i == 0 or i >= len(R) or tr[i] - x["_t"] > 35 or x["_t"] - tr[i - 1] > 35: continue
    a, b = R[i - 1].get("knocks"), R[i].get("knocks")
    if not all(isinstance(z, (int, float)) for z in (a, b)) or b < a: continue      # counter reset (reboot) -> skip
    ok.append(b > a)
agree["knock"] = {"events": len(kn), "paired": len(ok), "confirmed_pct": round(100 * float(np.mean(ok)), 1) if ok else None,
                  "criterion": "knock counter increased between the readings before and after the event"}
# dark sleep: 'the room stayed dark' -> the last light reading before it is in the dark part of the recorded range
lt_arr = np.array(lt); p75 = float(np.percentile(lt_arr, 75))
sl = [x for x in E if x["kind"] == "sleep" and "dark" in x["text"]]
ok = []; vals = []
for x in sl:
    i = int(np.searchsorted(tr, x["_t"]))
    prev = [R[j].get("light") for j in range(max(0, i - 4), i) if isinstance(R[j].get("light"), (int, float))
            and x["_t"] - tr[j] <= 120]
    if not prev: continue
    vals.append(prev[-1]); ok.append(prev[-1] >= p75)
agree["dark_sleep"] = {"events": len(sl), "paired": len(ok), "confirmed_pct": round(100 * float(np.mean(ok)), 1) if ok else None,
                       "criterion": "last light reading within 2 min before is above the 75th percentile of all light readings (darker)",
                       "light_mV_p75": round(p75), "event_light_mV_median": float(np.median(vals)) if vals else None}
out["event_telemetry_agreement"] = agree

# ---- 4. physical plausibility
near = [x["noise"] for x in dev if isinstance(x.get("noise"), (int, float)) and isinstance(x.get("dist"), (int, float)) and x["dist"] <= 100]
far = [x["noise"] for x in dev if isinstance(x.get("noise"), (int, float)) and isinstance(x.get("dist"), (int, float)) and x["dist"] > 150]
u = mannwhitneyu(near, far, alternative="greater") if near and far else None
out["plausibility"] = {
    "noise_dB_someone_within_1m_median": float(np.median(near)) if near else None, "n_near": len(near),
    "noise_dB_nobody_within_1_5m_median": float(np.median(far)) if far else None, "n_far": len(far),
    "mannwhitney_p_near_louder": float(u.pvalue) if u else None,
    "t_range_C": [min(x["t"] for x in dev if isinstance(x.get("t"), (int, float))), max(x["t"] for x in dev if isinstance(x.get("t"), (int, float)))],
}
arr["noise_near"] = near; arr["noise_far"] = far

# ---- 5. field activity: what the deployed robot did (event log + hourly cloud summaries)
def cnt(pred): return sum(1 for x in E if pred(x))
loud_db = [int(m.group(1)) for x in E for m in [re.search(r"^Reaction: loud \((\d+) dB\)", x["text"])] if m]
pres_cm = [(m.group(1), int(m.group(2))) for x in E for m in [re.match(r"Reaction: (too close|hello) \((\d+) cm\)", x["text"])] if m]
CJ = os.path.join(D, "cloud.json")
cj = json.load(open(CJ)) if os.path.exists(CJ) else {}
alerts = sum(v.get("alerts", 0) for v in cj.get("days", {}).values())
present_min = sum(v.get("present_min", 0) or 0 for v in cj.get("hours", {}).values())
out["field_activity"] = {
    "events_total": len(E), "days_with_events": len({x["time"][:10] for x in E}),
    "knock_reactions": cnt(lambda x: x["text"] == "Reaction: knock"),
    "loud_startles": len(loud_db), "loud_dB_range": [min(loud_db), max(loud_db)] if loud_db else None,
    "too_close": sum(1 for k, _ in pres_cm if k == "too close"),
    "too_close_cm_range": [min(d for k, d in pres_cm if k == "too close"), max(d for k, d in pres_cm if k == "too close")],
    "hello": sum(1 for k, _ in pres_cm if k == "hello"),
    "dizzy_shaken": cnt(lambda x: x["text"].startswith("Reaction: dizzy")),
    "other_reactions": cnt(lambda x: x["kind"] == "reaction") - cnt(lambda x: x["text"] == "Reaction: knock") - len(loud_db)
                       - len(pres_cm) - cnt(lambda x: x["text"].startswith("Reaction: dizzy")),
    "fell_asleep_dark": cnt(lambda x: x["kind"] == "sleep" and "dark" in x["text"]),
    "woken_up": cnt(lambda x: x["kind"] == "sleep" and "woken" in x["text"]),
    "touch_interactions": cnt(lambda x: x["kind"] == "touch"),
    "phone_control_sessions": cnt(lambda x: x["kind"] == "phone" and "opened" in x["text"]),
    "idle_activities": cnt(lambda x: x["kind"] == "idle"),
    "wifi_joins": cnt(lambda x: x["kind"] == "wifi" and "joined" in x["text"]),
    "alerts_raised": alerts, "presence_minutes": present_min,
}
json.dump(out, open(os.path.join(HERE, "results", "hw_validation.json"), "w"), indent=1)
json.dump(arr, open(os.path.join(HERE, "results", "hw_validation_arrays.json"), "w"))
print(json.dumps(out, indent=1))
