# -*- coding: utf-8 -*-
"""Replay of the light-event rules over every light reading MISO uploaded to Firestore (data/readings.json).

For each recorded operating point V (divider output, mV) we compute the change in the light level
L = ln((Vref - V) / V) that each rule needs before it reports "darker" or "brighter". Because L = gamma ln E + c, a change
in L is a change in log-illuminance up to the unknown photoresistor exponent gamma, so comparing the rules in L units
needs no assumption about gamma.
  log rule (proposed): |dL| = 0.9 at every operating point.
  previous rule:       darker if V rises by max(400 mV, 0.6 V); brighter if V falls by max(400 mV, 0.4 V).
Writes results/light_replay.json."""
import os, json, math
import numpy as np
HERE = os.path.dirname(os.path.abspath(__file__))
VREF = 3300.0
_rp = [p for p in (os.path.join(HERE, "..", "data", "readings.json"), os.path.join(HERE, "data", "readings.json"))
       if os.path.exists(p)]
R = json.load(open(_rp[0]))                           # written by get_raw.py (paper source tree or evaluation/ folder)
V = np.array([r["light"] for r in R if isinstance(r.get("light"), (int, float)) and 0 < r["light"] < VREF])
n_all = sum(1 for r in R if isinstance(r.get("light"), (int, float)))
def L(v): return np.log((VREF - v) / v)

dark_target = V + np.maximum(400, 0.6 * V)
brt_target = V - np.maximum(400, 0.4 * V)
dark_possible = dark_target < VREF
brt_possible = brt_target > 0
dL_dark = np.where(dark_possible, L(V) - L(np.minimum(dark_target, VREF - 1e-6)), np.inf)
dL_brt = np.where(brt_possible, L(np.maximum(brt_target, 1e-6)) - L(V), np.inf)

def q(x):
    x = x[np.isfinite(x)]
    return {"n": int(len(x)), "median": round(float(np.median(x)), 2), "p5": round(float(np.percentile(x, 5)), 2),
            "p95": round(float(np.percentile(x, 95)), 2), "min": round(float(x.min()), 2), "max": round(float(x.max()), 2)}
out = {
    "readings_with_light": int(n_all), "in_range": int(len(V)),
    "V_mV_percentiles_0_5_25_50_75_95_100": [round(float(x)) for x in np.percentile(V, [0, 5, 25, 50, 75, 95, 100])],
    "old_dark_impossible_pct": round(100 * float(np.mean(~dark_possible)), 1),
    "old_bright_impossible_pct": round(100 * float(np.mean(~brt_possible)), 1),
    "old_dark_dL": q(dL_dark), "old_bright_dL": q(dL_brt),
    "old_dark_needs_more_than_2x_log_pct": round(100 * float(np.mean(~dark_possible | (dL_dark > 1.8))), 1),
    "old_dark_more_sensitive_than_log_pct": round(100 * float(np.mean(dark_possible & (dL_dark < 0.9))), 1),
    "old_bright_more_sensitive_than_log_pct": round(100 * float(np.mean(brt_possible & (dL_brt < 0.9))), 1),
    "log_rule_dL": 0.9,
    "log_rule_dark_mV_at_p5_p50_p95": None,
}
pts = np.percentile(V, [5, 50, 95])
out["log_rule_dark_mV_at_p5_p50_p95"] = [round(float(VREF / (1 + math.exp(L(v) - 0.9)) - v)) for v in pts]
out["log_rule_bright_mV_at_p5_p50_p95"] = [round(float(v - VREF / (1 + math.exp(L(v) + 0.9)))) for v in pts]
json.dump(out, open(os.path.join(HERE, "results", "light_replay.json"), "w"), indent=1)
np.save(os.path.join(HERE, "results", "light_V.npy"), V)
print(json.dumps(out, indent=1))
