# -*- coding: utf-8 -*-
"""Budget-adaptive self-calibration (BASC) of the stage-1 sensitivity s, evaluated by trace-driven simulation.

Every stage-1 detection costs one LLM request. A request that the LLM rejects is a false activation that the robot can
observe for free (the verdict comes back with the answer). BASC uses only these observable rejections:
    s <- s - eta              after every rejected verification
    s <- s + eta * rho * dt   continuously (dt in hours)
so that s settles where the rate of rejected requests equals the budget rho (per hour), clamped to [S_MIN, S_MAX].

Trace: the measured pairs (stage-1 score ratio, LLM verdict of the deployed request) of the controlled utterances
(results/llm_verify.json, complete voice conditions). Each simulated utterance draws one measured pair of its class,
clean or at 10 dB SNR. Calls ("addressed") and background talk (no name, mentions, the food word, similar words) arrive
as Poisson processes. Policies: fixed s = 1.40 (deployed), fixed s = 2.0, the best fixed s in hindsight under the same
budget (oracle, chosen per scenario from the grid), and BASC. Output: results/basc_sim.json"""
import os, json, collections
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
items = json.load(open(os.path.join(HERE, "results", "llm_verify.json")))["items"]
cnt = collections.Counter((it["cond"], it["snr"]) for it in items)
items = [it for it in items if cnt[(it["cond"], it["snr"])] >= 58 and it["P_ans"].get("ok")]
POOL = {}
for it in items:
    env = "clean" if it["snr"] is None else "noisy"
    POOL.setdefault(env, {}).setdefault(it["cls"], []).append((it["ratio"], bool(it["P_ans"]["verdict"])))
POOL = {e: {c: np.array(v, dtype=float) for c, v in d.items()} for e, d in POOL.items()}

MIX = {"none": 0.85, "alike": 0.08, "mentioned": 0.05, "food": 0.02}   # composition of background talk near the robot
CALLS_PER_H = 6.0
RHO = 10.0                 # budget: rejected (wasted) requests per hour; 400 answers/day firmware budget ~ 17/h over 24 h
ETA = 0.05
S0, S_MIN, S_MAX = 1.40, 1.0, 3.5
HOURS = 8.0
RUNS = 400
GRID = np.round(np.arange(1.0, 3.51, 0.05), 2)
SCEN = {
    "quiet room (60 bursts/h)": [("clean", 60.0, HOURS)],
    "busy room (600 bursts/h)": [("clean", 600.0, HOURS)],
    "noisy room (300 bursts/h, 10 dB SNR)": [("noisy", 300.0, HOURS)],
    "quiet then busy (4 h + 4 h)": [("clean", 60.0, HOURS / 2), ("clean", 600.0, HOURS / 2)],
}

def stream(rng, phases):
    """list of (time_h, env, cls, ratio, verdict) for one run"""
    ev, t0 = [], 0.0
    for env, lam_n, dur in phases:
        for cls, lam in [("addressed", CALLS_PER_H)] + [(c, lam_n * w) for c, w in MIX.items()]:
            n = rng.poisson(lam * dur)
            ts = t0 + rng.uniform(0, dur, n)
            P = POOL[env][cls]; k = rng.integers(0, len(P), n)
            ev += [(t, env, cls, P[j, 0], P[j, 1]) for t, j in zip(ts, k)]
        t0 += dur
    ev.sort(key=lambda e: e[0]); return ev

def run(ev, policy, s_fixed=None, trace=None, rho=RHO):
    s, last = (S0 if policy == "basc" else s_fixed), 0.0
    m = collections.Counter()
    for t, env, cls, r, v in ev:
        if policy == "basc":
            s = min(S_MAX, s + ETA * rho * (t - last)); last = t
            if trace is not None: trace.append((t, s))
        call = cls == "addressed"
        m["calls"] += call
        if r < s:                                     # stage 1 fires -> one LLM request
            m["requests"] += 1
            if v:                                     # the LLM accepts: MISO answers
                m["answered_calls" if call else "false_answers"] += 1
            else:                                     # the LLM rejects: an observable false activation (or a lost call)
                m["rejected"] += 1
                if call: m["rejected_calls"] += 1
                if policy == "basc":
                    if s < S_MIN + ETA: m["rej_low"] += 1      # the only term of the guarantee that the clamp adds
                    s = max(S_MIN, s - ETA)
    return m

def summarize(ms, hours, rho=RHO):
    rec = [100 * m["answered_calls"] / max(1, m["calls"]) for m in ms]
    rej = [m["rejected"] / hours for m in ms]; fa = [m["false_answers"] / hours for m in ms]; rq = [m["requests"] / hours for m in ms]
    q = lambda a: [round(float(np.median(a)), 2), round(float(np.percentile(a, 10)), 2), round(float(np.percentile(a, 90)), 2)]
    return {"recall_pct": q(rec), "rejected_per_h": q(rej), "false_answers_per_h": q(fa), "requests_per_h": q(rq),
            "within_budget_pct": round(100 * float(np.mean(np.array(rej) <= rho)), 1),
            "max_excess_requests": round(float(max(m["rejected"] - rho * hours for m in ms)), 2),
            "bound_excess_requests": round((S0 - S_MIN) / ETA, 2), "rejections_near_lower_limit": int(sum(m["rej_low"] for m in ms))}

def main():
    rng = np.random.default_rng(2026)
    out = {"setup": {"calls_per_h": CALLS_PER_H, "background_mix": MIX, "budget_rejected_per_h": RHO, "eta": ETA, "s0": S0,
                     "s_range": [S_MIN, S_MAX], "hours": HOURS, "runs": RUNS,
                     "pool_sizes": {e: {c: int(len(v)) for c, v in d.items()} for e, d in POOL.items()}},
           "scenarios": {}, "traces": {}}
    for name, phases in SCEN.items():
        runs = [stream(rng, phases) for _ in range(RUNS)]
        res = {"fixed s = 1.40": summarize([run(e, "fixed", 1.40) for e in runs], HOURS),
               "fixed s = 2.0": summarize([run(e, "fixed", 2.0) for e in runs], HOURS)}
        # oracle: best fixed s in hindsight that stays within the budget in at least 90 % of the runs
        best = None
        for s in GRID:
            sm = summarize([run(e, "fixed", float(s)) for e in runs[:150]], HOURS)
            if sm["rejected_per_h"][2] <= RHO and (best is None or sm["recall_pct"][0] >= best[1]["recall_pct"][0]):
                best = (float(s), sm)
        res[f"best fixed s in hindsight (s = {best[0]:.2f})"] = summarize([run(e, "fixed", best[0]) for e in runs], HOURS)
        res["BASC (adaptive)"] = summarize([run(e, "basc") for e in runs], HOURS)
        out["scenarios"][name] = res
        if name.startswith(("busy", "quiet then")):        # trade-off curves: fixed s sweep vs BASC at several budgets
            fx = {f"{s:.2f}": summarize([run(e, "fixed", float(s)) for e in runs[:150]], HOURS) for s in GRID[::2]}
            bs = {str(r): summarize([run(e, "basc", rho=r) for e in runs[:150]], HOURS, rho=r) for r in (2.0, 5.0, 10.0, 20.0)}
            out.setdefault("tradeoff", {})[name] = {"fixed": fx, "basc": bs}
        tr_all = []
        for e in runs[:200]:
            tr = []; run(e, "basc", trace=tr); tr_all.append(tr)
        tg = np.linspace(0, HOURS, 97)
        S = np.array([np.interp(tg, [a for a, _ in tr] or [0], [b for _, b in tr] or [S0]) for tr in tr_all])
        out["traces"][name] = {"t_h": tg.round(3).tolist(), "s_median": np.median(S, 0).round(3).tolist(),
                               "s_p10": np.percentile(S, 10, 0).round(3).tolist(), "s_p90": np.percentile(S, 90, 0).round(3).tolist(),
                               "s_final_median": round(float(np.median(S[:, -1])), 2)}
        print(name, json.dumps(res))
    json.dump(out, open(os.path.join(HERE, "results", "basc_sim.json"), "w"), indent=1)

if __name__ == "__main__":
    main()
