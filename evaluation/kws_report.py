# -*- coding: utf-8 -*-
"""Statistics for the offline wake-word benchmark (results/kws_scores.json), the stage-2 test (results/llm_verify.json),
the robot's own wake-word field logs and the knock-gating counts (../data/measurements.json).
Writes results/summary.json (every number quoted in the paper) and prints a readable report."""
import os, json, math, collections
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
R = os.path.join(HERE, "results")
S_VALUES = (1.0, 1.24, 1.40)

def wilson(k, n, z=1.96):
    if n == 0: return (float("nan"), float("nan"), float("nan"))
    p = k / n; d = 1 + z * z / n; c = (p + z * z / (2 * n)) / d; h = z * math.sqrt(p * (1 - p) / n + z * z / (4 * n * n)) / d
    return (p, max(0.0, c - h), min(1.0, c + h))
def pct(t): return [round(100 * x, 1) for x in t]

def eer(pos, neg):
    """equal error rate and its threshold, from score lists (accept if score < threshold)"""
    pos = np.asarray(pos); neg = np.asarray(neg)
    th = np.unique(np.r_[pos, neg])
    best = (1.0, None)
    for t in th:
        frr = np.mean(pos >= t) if len(pos) else 0; far = np.mean(neg < t) if len(neg) else 0
        if abs(frr - far) < best[0]: best = (abs(frr - far), (frr + far) / 2, t)
    return best[1], best[2]

def auc(pos, neg):
    """probability that a positive scores lower (closer) than a negative"""
    pos = np.asarray(pos); neg = np.asarray(neg)
    return float(np.mean([(np.sum(neg > p) + 0.5 * np.sum(neg == p)) / len(neg) for p in pos]))

def sd_report(res):
    out = {}
    for r in res["SD"]:                    # theta <= 0 means "no name taught" on the robot (kwLoad): a failed teaching
        for key in ("cmn", "nocmn"):
            if key in r and r[key]["theta"] <= 0:
                del r[key]; r["fail_" + str(key == "cmn")] = True
    for key in ("cmn", "nocmn"):
        rows = [r for r in res["SD"] if key in r]
        P, Ss, O, X = [], [], [], []           # ratios (score / theta)
        Praw, Nraw = [], []
        for r in rows:
            d = r[key]; th = d["theta"]
            P += [x / th for x in d["pos"]]; Ss += [x / th for x in d["same"]]; O += [x / th for x in d["other"]]
            X += [x / th for x in d["xname"]]
            Praw += d["pos"]; Nraw += d["same"] + d["other"]
        o = {"models": len(rows), "n_pos": len(P), "n_same": len(Ss), "n_other": len(O), "n_xname": len(X)}
        for s in S_VALUES:
            o[f"s{s}"] = {"FRR": pct(wilson(sum(p >= s for p in P), len(P))),
                          "FAR_same": pct(wilson(sum(x < s for x in Ss), len(Ss))),
                          "FAR_other": pct(wilson(sum(x < s for x in O), len(O))),
                          "accept_other_speaker_name": pct(wilson(sum(x < s for x in X), len(X)))}
        e, t = eer(P, Ss + O); o["EER_ratio"] = round(100 * e, 1); o["EER_ratio_s"] = round(float(t), 2)
        e2, t2 = eer(Praw, Nraw); o["EER_global_threshold"] = round(100 * e2, 1); o["EER_global_value"] = round(float(t2), 2)
        o["AUC_ratio"] = round(auc(P, Ss + O), 3); o["AUC_raw"] = round(auc(Praw, Nraw), 3)
        o["AUC_same_only"] = round(auc(P, Ss), 3)
        e3, t3 = eer(P, Ss); o["EER_same_only"] = round(100 * e3, 1)
        o["templates_kept"] = dict(collections.Counter(r[key]["n_templates"] for r in rows))
        if key == "cmn":
            for snr in (20, 10, 5):
                Pn, Sn = [], []
                for r in rows:
                    d = r[key].get(f"snr{snr}")
                    if not d: continue
                    th = r[key]["theta"]; Pn += [x / th for x in d["pos"]]; Sn += [x / th for x in d["same"]]
                if not Pn: continue
                q = {"n_pos": len(Pn), "n_same": len(Sn)}
                for s in S_VALUES:
                    q[f"s{s}"] = {"FRR": pct(wilson(sum(p >= s for p in Pn), len(Pn))),
                                  "FAR_same": pct(wilson(sum(x < s for x in Sn), len(Sn)))}
                e4, _ = eer(Pn, Sn); q["EER"] = round(100 * e4, 1); q["AUC"] = round(auc(Pn, Sn), 3)
                o[f"snr{snr}"] = q
        o["theta_median"] = round(float(np.median([r[key]["theta"] for r in rows])), 2)
        o["theta_iqr"] = [round(float(x), 2) for x in np.percentile([r[key]["theta"] for r in rows], [25, 75])]
        o["_ratios"] = {"pos": P, "same": Ss, "other": O, "xname": X}
        out[key] = o
    out["teach_fail"] = {"cmn": sum(1 for r in res["SD"] if r.get("fail_True")), "nocmn": sum(1 for r in res["SD"] if r.get("fail_False")),
                         "attempts": len(res["SD"])}
    return out

def ms_report(res):
    out = {}
    for cond in ("clean", "snr20", "snr10", "snr5"):
        per = []; P = []; N = []
        for r in res["MS"]:
            if cond not in r: continue
            th = r["theta"]; p = [x / th for x in r[cond]["pos"]]; n = [x / th for x in r[cond]["neg"]]
            P += p; N += n
            per.append((np.mean([x >= 1.4 for x in p]), np.mean([x < 1.4 for x in n]), eer(p, n)[0]))
        if not per: continue
        per = np.asarray(per)
        o = {"runs": len(per), "n_pos": len(P), "n_neg": len(N)}
        for s in S_VALUES:
            o[f"s{s}"] = {"FRR": pct(wilson(sum(p >= s for p in P), len(P))), "FAR": pct(wilson(sum(x < s for x in N), len(N)))}
        o["run_mean_sd_at_1.40"] = {"FRR": [round(100 * per[:, 0].mean(), 1), round(100 * per[:, 0].std(ddof=1), 1)] if len(per) > 1 else None,
                                    "FAR": [round(100 * per[:, 1].mean(), 1), round(100 * per[:, 1].std(ddof=1), 1)] if len(per) > 1 else None,
                                    "EER": [round(100 * per[:, 2].mean(), 1), round(100 * per[:, 2].std(ddof=1), 1)] if len(per) > 1 else None}
        e, _ = eer(P, N); o["EER_pooled"] = round(100 * e, 1); o["AUC"] = round(auc(P, N), 3)
        o["theta_median"] = round(float(np.median([r["theta"] for r in res["MS"]])), 2)
        o["_ratios"] = {"pos": P, "neg": N}
        out[cond] = o
    return out

def field_report():
    M = json.load(open(os.path.join(HERE, "..", "data", "measurements.json")))
    acc = []; [acc.append(tuple(map(float, x))) for x in M["called"] if tuple(map(float, x)) not in acc]
    rej = []; [rej.append(tuple(map(float, x))) for x in M["closest"] if tuple(map(float, x)) not in rej]
    ra = [d / t for d, t in acc]; rr = [d / t for d, t in rej]
    return {"n_trig": len(ra), "n_not": len(rr), "AUC_trig_vs_not": round(auc(ra, rr), 3),
            "note": "unlabelled logs: triggered bursts vs bursts that did not trigger (relative to the active threshold)"}

def shock_report():
    """Model-based error analysis of the tiered thresholds from the robot's logged counts: self-induced contacts per 0.2 s
    window during gestures (negative binomial fitted by moments, bootstrap CI) and contacts per knock (per-session means)."""
    from scipy import stats
    ges = np.array([2, 2, 6, 2, 2, 3, 9, 8, 3, 3, 7, 2, 2, 3, 4, 5, 8, 3])
    M = json.load(open(os.path.join(HERE, "..", "data", "measurements.json")))
    seen = []; [seen.append(tuple(map(int, d))) for d in M["diagshock"] if tuple(map(int, d)) not in seen]
    perk = np.array([c / k for k, c, b in seen if k > 0])
    def nb_tail(x, N):
        m, v = x.mean(), x.var(ddof=1)
        if v <= m: return float(stats.poisson.sf(N - 1, m))
        p = m / v; r = m * p / (1 - p)
        return float(stats.nbinom.sf(N - 1, r, p))
    rng = np.random.default_rng(1)
    out = {"gesture_windows": len(ges), "gesture_mean": round(float(ges.mean()), 2), "gesture_var": round(float(ges.var(ddof=1)), 2),
           "knock_sessions": len(perk), "contacts_per_knock": [round(float(x), 1) for x in perk],
           "contacts_per_knock_min": round(float(perk.min()), 1)}
    W = 8                                          # 0.2 s windows per gesture: about 0.9 s of movement + the 0.7 s tail
    out["windows_per_gesture"] = W
    for N in (1, 3, 6, 9, 10, 14):
        boots = [nb_tail(rng.choice(ges, len(ges)), N) for _ in range(2000)]
        p = nb_tail(ges, N)
        out[f"P_false_gesture_N{N}"] = {"est": float(p), "ci95_hi": float(np.percentile(boots, 95)),
                                        "per_gesture": float(1 - (1 - p) ** W),
                                        "per_gesture_ci95_hi": float(1 - (1 - np.percentile(boots, 95)) ** W)}
        # missed knock while gesturing if a knock's contacts fall below N (Poisson around each session's mean, conservative)
        out[f"P_miss_knock_N{N}"] = round(float(np.mean([stats.poisson.cdf(N - 1, m) for m in perk])), 4)
    return out

def llm_report():
    p = os.path.join(R, "llm_verify.json")
    if not os.path.exists(p): return None
    d = json.load(open(p)); items = d["items"]
    cnt = collections.Counter((it["cond"], it["snr"]) for it in items)
    full = {k for k, v in cnt.items() if v >= 58}               # complete voice conditions only (60 sentences each)
    items = [it for it in items if (it["cond"], it["snr"]) in full]
    out = {"model": d["model"], "items": len(items), "conditions": sorted(f"{c}|{s}" for c, s in full),
           "model_versions": sorted({it["P_ans"].get("model") for it in items if it["P_ans"].get("model")})}
    for snr in (None, 10):
        tag = "clean" if snr is None else "snr10"
        o = {}
        for c in ("addressed", "mentioned", "food", "alike", "none"):
            its = [it for it in items if it["cls"] == c and it["snr"] == snr]
            if not its: continue
            n = len(its)
            s1 = {s: sum(it["ratio"] < s for it in its) for s in S_VALUES}
            ans = [it for it in its if it["P_ans"].get("ok")]
            row = {"n": n, "stage1_accept_s1.40": pct(wilson(s1[1.40], n)), "stage1_accept_s1.0": pct(wilson(s1[1.0], n)),
                   "llm_ans_true": pct(wilson(sum(it["P_ans"]["verdict"] for it in ans), len(ans))),
                   "cascade_ans_s1.40": pct(wilson(sum(it["ratio"] < 1.40 and it["P_ans"].get("verdict", False) for it in its), n)),
                   "api_errors": n - len(ans)}
            if snr is None:
                cl = [it for it in its if it.get("P_call", {}).get("ok")]
                row["llm_call_true"] = pct(wilson(sum(it["P_call"]["verdict"] for it in cl), len(cl)))
                row["cascade_call_s1.40"] = pct(wilson(sum(it["ratio"] < 1.40 and it["P_call"].get("verdict", False) for it in its), n))
            o[c] = row
        out[tag] = o
    # prompt ablation (clean): address-strict variant (proposed, not deployed)
    o = {}
    for c in ("addressed", "mentioned", "food", "alike", "none"):
        its = [it for it in items if it["cls"] == c and it["snr"] is None and it.get("P_strict", {}).get("ok")]
        if its: o[c] = {"n": len(its), "llm_strict_true": pct(wilson(sum(it["P_strict"]["verdict"] for it in its), len(its)))}
    out["strict_clean"] = o
    # sensitivity sweep: stage 1 alone vs the cascade, per class (clean and 10 dB)
    grid = [round(x, 2) for x in np.arange(1.0, 4.01, 0.1)]
    sw = {}
    for snr in (None, 10):
        tag = "clean" if snr is None else "snr10"
        sw[tag] = {}
        for c in ("addressed", "mentioned", "food", "alike", "none"):
            its = [it for it in items if it["cls"] == c and it["snr"] == snr and it["P_ans"].get("ok")]
            if not its: continue
            sw[tag][c] = {"stage1": [round(100 * float(np.mean([it["ratio"] < s for it in its])), 1) for s in grid],
                          "cascade": [round(100 * float(np.mean([it["ratio"] < s and it["P_ans"]["verdict"] for it in its])), 1) for s in grid]}
    out["sweep_grid"] = grid; out["_sweep"] = sw
    lat = [it["P_ans"]["s"] for it in items if it["P_ans"].get("ok")]
    latc = [it["P_call"]["s"] for it in items if it.get("P_call", {}).get("ok")]
    out["latency_ans_s"] = {"n": len(lat), "median": round(float(np.median(lat)), 2), "p90": round(float(np.percentile(lat, 90)), 2),
                            "min": round(min(lat), 2), "max": round(max(lat), 2)} if lat else None
    out["latency_call_s"] = {"n": len(latc), "median": round(float(np.median(latc)), 2),
                             "p90": round(float(np.percentile(latc, 90)), 2)} if latc else None
    tin = [it["P_ans"].get("tok_in") or 0 for it in items if it["P_ans"].get("ok")]
    out["tokens_in_median"] = int(np.median(tin)) if tin else None
    return out

def channel_report():
    p = os.path.join(R, "kws_channel.json")
    if not os.path.exists(p): return None
    rows = [r for r in json.load(open(p))["rows"] if not r.get("fail") and "cmn" in r and "nocmn" in r]
    out = {"models": len(rows)}
    for key in ("cmn", "nocmn"):
        P = [x / r[key]["theta"] for r in rows for x in r[key]["pos"]]; N = [x / r[key]["theta"] for r in rows for x in r[key]["same"]]
        o = {"n_pos": len(P), "n_same": len(N), "AUC": round(auc(P, N), 3)}
        e, _ = eer(P, N); o["EER"] = round(100 * e, 1)
        for s in S_VALUES:
            o[f"s{s}"] = {"FRR": pct(wilson(sum(x >= s for x in P), len(P))), "FAR_same": pct(wilson(sum(x < s for x in N), len(N)))}
        out[key] = o
    return out

def ablation_report():
    """stage 2 on the same clean sentences: repeat requests (test-retest), a second model, and the address-strict prompt"""
    p = os.path.join(R, "llm_ablation.json")
    if not os.path.exists(p): return None
    d = json.load(open(p))["items"]
    base = json.load(open(os.path.join(R, "llm_verify.json")))["items"]
    conds = sorted({r["cond"] for m in d.values() for lst in m.values() for r in lst})
    keys = {(r["cond"], r["cls"], r["i"]) for m in d.values() for lst in m.values() for r in lst if r["out"].get("ok")}
    # paired comparison: the deployed prompts are scored on exactly the sentences the extra requests covered
    main = {(it["cond"], it["cls"], it["i"]): it["P_ans"]["verdict"] for it in base
            if it["snr"] is None and (it["cond"], it["cls"], it["i"]) in keys and it["P_ans"].get("ok")}
    callv = {(it["cond"], it["cls"], it["i"]): it["P_call"]["verdict"] for it in base
             if it["snr"] is None and (it["cond"], it["cls"], it["i"]) in keys and it.get("P_call", {}).get("ok")}
    out = {"conds": conds, "n_items": len(main),
           "n_per_class": dict(collections.Counter(k[1] for k in main)),
           "deployed_first_request": {}, "namecheck_first_request": {}}
    CL = ("addressed", "mentioned", "food", "alike", "none")
    for c in CL:
        v = [x for (cd, cc, i), x in main.items() if cc == c]
        out["deployed_first_request"][c] = pct(wilson(sum(v), len(v)))
        v = [x for (cd, cc, i), x in callv.items() if cc == c]
        out["namecheck_first_request"][c] = pct(wilson(sum(v), len(v)))
    for model, prs in d.items():
        for pr, lst in prs.items():
            ok = [r for r in lst if r["out"].get("ok")]
            o = {}
            for c in CL:
                v = [r["out"]["verdict"] for r in ok if r["cls"] == c]
                if v: o[c] = pct(wilson(sum(v), len(v))) + [len(v)]
            if pr == "P_ans":       # agreement with the first request of the deployed configuration on the same audio
                pairs = [(main[(r["cond"], r["cls"], r["i"])], r["out"]["verdict"]) for r in ok if (r["cond"], r["cls"], r["i"]) in main]
                o["agreement_with_first_request_pct"] = round(100 * float(np.mean([a == b for a, b in pairs])), 1) if pairs else None
                o["pairs"] = len(pairs)
            o["model_versions"] = sorted({r["out"].get("model") for r in ok if r["out"].get("model")})
            out[f"{model}|{pr}"] = o
    return out

def main():
    S = {}
    kp = os.path.join(R, "kws_scores.json")
    parts = {"kws_sd_marvin.json": ("SD", "marvin"), "kws_sd_sheila.json": ("SD", "sheila"),
             "kws_ms_marvin.json": ("MS", "marvin"), "kws_ms_sheila.json": ("MS", "sheila")}
    if all(os.path.exists(os.path.join(R, f)) for f in parts):    # the benchmark was run in four parallel processes
        merged = None
        for f, (proto, name) in parts.items():
            d = json.load(open(os.path.join(R, f)))
            if merged is None: merged = {"meta": d["meta"], "SD": [], "MS": []}
            merged[proto] += [r for r in d[proto] if r["name"] == name]
        json.dump(merged, open(kp, "w"))
    if os.path.exists(kp):
        res = json.load(open(kp))
        S["SD"] = sd_report(res); S["MS"] = ms_report(res)
    S["shock"] = shock_report(); S["llm"] = llm_report(); S["ablation"] = ablation_report(); S["channel"] = channel_report()
    clean = json.loads(json.dumps(S, default=float))
    def strip(o):
        if isinstance(o, dict): return {k: strip(v) for k, v in o.items() if not k.startswith("_")}
        return o
    json.dump(strip(clean), open(os.path.join(R, "summary.json"), "w"), indent=1)
    json.dump(clean, open(os.path.join(R, "summary_full.json"), "w"))
    print(json.dumps(strip(clean), indent=1))

if __name__ == "__main__":
    main()
