# -*- coding: utf-8 -*-
"""Summary of the on-device validation (results/hil_bench.json -> results/hil_summary.json)."""
import os, json
import numpy as np
HERE = os.path.dirname(os.path.abspath(__file__))
r = json.load(open(os.path.join(HERE, "results", "hil_bench.json")))
S = {"info": r.get("info")}

def eer(pos, neg):
    pos, neg = np.asarray(pos), np.asarray(neg)
    th = np.unique(np.r_[pos, neg])
    far = np.array([np.mean(neg < t) for t in th]); frr = np.array([np.mean(pos >= t) for t in th])
    i = int(np.argmin(np.abs(far - frr))); return float(100 * (far[i] + frr[i]) / 2)

if "A" in r:
    sp = [s for s in r["A"]["speakers"] if "scores" in s]
    sc = [x for s in sp for x in s["scores"]]
    a = np.array([x["ratio_py"] for x in sc]); b = np.array([x["ratio_dev"] for x in sc])
    lab = np.array([x["label"] for x in sc])
    th = np.array([[s["theta_py"], s["theta_dev"]] for s in sp])
    blk = [float(s["stat"]["block_us_mean"]) for s in r["A"]["speakers"]]
    blkmax = [int(s["stat"]["block_us_max"]) for s in r["A"]["speakers"]]
    fr = [float(s["stat"]["frame_us_mean"]) for s in r["A"]["speakers"]]
    S["A"] = {
        "speakers": len(r["A"]["speakers"]), "speakers_enrolled": len(sp),
        "audio_s": round(sum(s["seconds_audio"] for s in r["A"]["speakers"]), 1),
        "frames": int(sum(s["frames_dev"] for s in r["A"]["speakers"])),
        "frames_equal": all(s["frames_py"] == s["frames_dev"] for s in r["A"]["speakers"]),
        "feat_mean_abs_diff": float(np.mean([s["feat_mean_abs_diff"] for s in r["A"]["speakers"]])),
        "feat_max_abs_diff": float(max(s["feat_max_abs_diff"] for s in r["A"]["speakers"])),
        "feat_rms": float(np.mean([s["feat_rms"] for s in r["A"]["speakers"]])),
        "theta_max_rel_diff_pct": float(100 * np.max(np.abs(th[:, 1] - th[:, 0]) / th[:, 0])),
        "clips": int(len(sc)), "ratio_max_abs_diff": float(np.max(np.abs(a - b))),
        "ratio_corr": float(np.corrcoef(a, b)[0, 1]),
        "decisions_equal_pct": {str(s): float(100 * np.mean((a < s) == (b < s))) for s in (1.0, 1.4, 2.0)},
        "eer_same_py": eer(a[lab == "pos"], a[lab == "same"]), "eer_same_dev": eer(b[lab == "pos"], b[lab == "same"]),
        "n_pos": int(np.sum(lab == "pos")), "n_same": int(np.sum(lab == "same")), "n_other": int(np.sum(lab == "other")),
        "block_us_mean": float(np.mean(blk)), "block_us_max": int(max(blkmax)), "frame_us_mean": float(np.mean(fr)),
        "frontend_core_load_pct": float(100 * np.mean(blk) / 25000.0),
    }
if "B" in r and r["B"]["calls"]:
    c = r["B"]["calls"]; us = np.array(r["B"]["timing_us"]); m = np.array([x["m"] for x in c]); n = np.array([x["n"] for x in c])
    d = np.array([x["dev"] - x["py"] for x in c]); rel = np.abs(d) / np.maximum(np.abs([x["py"] for x in c]), 1e-9)
    per_cell = us / (m * n)
    S["B"] = {"calls": int(len(c)), "max_abs_diff": float(np.max(np.abs(d))), "max_rel_diff": float(np.max(rel)),
              "us_mean": float(us.mean()), "us_max": int(us.max()), "us_per_cell_ns": float(1000 * per_cell.mean()),
              "m_range": [int(m.min()), int(m.max())], "n_range": [int(n.min()), int(n.max())],
              # one check = up to KW_TN = 5 templates of <= 80 frames against the 96-frame window, every 8 frames (100 ms)
              "worst_check_ms_5x80x96": float(5 * 80 * 96 * per_cell.mean() / 1000),
              "check_core_load_pct_worst": float(100 * 5 * 80 * 96 * per_cell.mean() / 1000 / 100.0)}
if "C" in r:
    R = r["C"]["runs"]; ev = sum(x["events"] for x in R)
    S["C"] = {"runs": len(R), "events": ev, "identical_runs": sum(x["py"] == x["dev"] for x in R),
              "trace_max_abs_diff": float(max(x["trace_max_abs_diff"] for x in R)),
              "us_per_event": float(sum(x["us_total"] for x in R) / ev), "scenarios": sorted({x["scenario"] for x in R}),
              "rejected_total": int(sum(x["dev"][0] for x in R))}
if "D" in r and r["D"].get("items"):
    it = [x for x in r["D"]["items"] if x.get("ok")]
    ms = np.array([x["ms"] for x in it]); lap = np.array([x["laptop_s"] for x in it if x.get("laptop_s")]) * 1000
    pair = [(x["verdict"], x["laptop_verdict"]) for x in it if "laptop_verdict" in x]
    by = {}
    for c in ("addressed", "mentioned", "food", "alike", "none"):
        v = [x["verdict"] for x in it if x["cls"] == c]
        if v: by[c] = [round(100 * float(np.mean(v)), 1), len(v)]
    allit = r["D"]["items"]
    att = [a for x in allit for a in x.get("attempts", [])]
    first_ok = [x for x in allit if x.get("attempts") and x["attempts"][0]["code"] == 200]
    S["D_attempts"] = {"sentences": len(allit), "attempts": len(att),
                       "first_attempt_ok_pct": float(100 * len(first_ok) / len(allit)) if allit else None,
                       "ok_after_retries_pct": float(100 * len(it) / len(allit)) if allit else None,
                       "failed_attempt_codes": sorted({a["code"] for a in att if a["code"] != 200}),
                       "first_attempt_ms_median": float(np.median([x["attempts"][0]["ms"] for x in first_ok])) if first_ok else None}
    import re as _re
    def _diag(a, k):
        m = _re.search(k + r"=(\d+)", a.get("diag", "")); return int(m.group(1)) if m else None
    okatt = [x["attempts"][-1] for x in it if x.get("attempts")]
    upload = [(_diag(a, "tsent") or 0) - (_diag(a, "conn") or 0) for a in okatt if _diag(a, "tsent")]
    server = [(_diag(a, "first") or 0) - (_diag(a, "tsent") or 0) for a in okatt if _diag(a, "first")]
    pairs_now = [(x["ms"], x["laptop_now"]["ms"], x["verdict"], x["laptop_now"].get("verdict")) for x in it
                 if x.get("laptop_now", {}).get("code") == 200]
    S["D_paired"] = {
        "pairs": len(pairs_now),
        "device_ms_median": float(np.median([p[0] for p in pairs_now])) if pairs_now else None,
        "laptop_now_ms_median": float(np.median([p[1] for p in pairs_now])) if pairs_now else None,
        "device_minus_laptop_ms_median": float(np.median([p[0] - p[1] for p in pairs_now])) if pairs_now else None,
        "verdict_agreement_now_pct": float(100 * np.mean([p[2] == p[3] for p in pairs_now])) if pairs_now else None,
        "device_upload_ms_median": float(np.median(upload)) if upload else None,
        "device_upload_ms_max": int(max(upload)) if upload else None,
        "server_wait_ms_median": float(np.median(server)) if server else None,
        "body_kb_median": float(np.median([x["wav_bytes"] * 4 / 3 / 1024 for x in it])) if it else None,
    }
    S["D"] = {"wifi": r["D"].get("wifi"), "requests_ok": len(it), "requests_failed": len(r["D"]["items"]) - len(it),
              "conds": sorted({x["cond"] for x in it}),
              "device_ms_median": float(np.median(ms)), "device_ms_p90": float(np.percentile(ms, 90)),
              "device_ms_min": int(ms.min()), "device_ms_max": int(ms.max()),
              "fresh_connection_ms_median": float(np.median([x["ms"] for x in it if x["fresh"]])) if any(x["fresh"] for x in it) else None,
              "reused_connection_ms_median": float(np.median([x["ms"] for x in it if not x["fresh"]])) if any(not x["fresh"] for x in it) else None,
              "laptop_ms_median_same_items": float(np.median(lap)) if len(lap) else None,
              "agreement_with_laptop_pct": float(100 * np.mean([a == b for a, b in pair])) if pair else None,
              "pairs": len(pair), "min_free_heap": int(min(x["minheap"] for x in it)),
              "wav_kb_median": float(np.median([x["wav_bytes"] for x in it]) / 1024), "accept_pct_by_class": by}
json.dump(S, open(os.path.join(HERE, "results", "hil_summary.json"), "w"), indent=1)
print(json.dumps(S, indent=1))
