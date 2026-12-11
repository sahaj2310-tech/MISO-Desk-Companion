# -*- coding: utf-8 -*-
"""Model comparison and prompt ablation of stage 2 on the clean controlled sentences (audio regenerated exactly as in
llm_verify.py: scaling only). Results go to results/llm_ablation.json as items[model][prompt] = list of verdict records.
P_ans = the firmware's verify-and-answer request (deployed); P_strict = an address-strict variant (proposed, not deployed).
usage: python llm_ablation.py <stimuli_dir> --model gemini-3.1-flash-lite --prompts P_ans,P_strict --conds David_r-2,David_r0"""
import os, sys, json, threading, time
from concurrent.futures import ThreadPoolExecutor
import llm_verify as LV

STRICT = LV.P_ANS.replace(
    "addressed = true if that name is said anywhere in the clip; false if it isn't said at all (other talk, a "
    "different word like mister, or the food miso soup).",
    "addressed = true only if the speaker talks TO MISO: calls it by its name to get its attention or asks it something. "
    "addressed = false if the name is only mentioned while talking about MISO to someone else, if the word is the food "
    "(miso soup, miso paste), a different word (mister, missile, me so), or if the name is not said at all.")
assert STRICT != LV.P_ANS
LV.PROMPTS["P_strict"] = (STRICT, LV.S_ANS, 0.6, 800, "addressed")
OUT = os.path.join(LV.HERE, "results", "llm_ablation.json")

def arg(k, d=None): return sys.argv[sys.argv.index(k) + 1] if k in sys.argv else d

def main():
    stim_dir = sys.argv[1]; model = arg("--model"); prompts = arg("--prompts", "P_ans").split(",")
    conds = arg("--conds").split(","); workers = int(arg("--workers", "3"))
    LV.MODEL = model
    LV.MAXTOK_MIN = int(arg("--maxtok", "0"))
    stim = json.load(open(os.path.join(LV.HERE, "stimuli.json"), encoding="utf-8"))
    res = json.load(open(OUT)) if os.path.exists(OUT) else {"items": {}}
    lock = threading.Lock(); stop = threading.Event()
    jobs = []
    for pr in prompts:
        have = {(r["cond"], r["cls"], r["i"]) for r in res["items"].get(model, {}).get(pr, []) if r["out"].get("ok")}
        for cond in conds:
            for c in ("addressed", "mentioned", "food", "alike", "none"):
                for i in range(len(stim[c])):
                    if (cond, c, i) not in have: jobs.append((pr, cond, c, i))
    print(len(jobs), "requests", flush=True)
    def work(job):
        if stop.is_set(): return
        pr, cond, c, i = job
        x = LV.load(os.path.join(stim_dir, cond, f"{c}_{i:02d}.wav"))
        o = LV.gemini(LV.wav8(LV.at_mic(x, None)), pr)
        if not o.get("ok") and o.get("err") == "parse":           # one more try; a second failure is recorded, not hidden
            print("parse failure", o, flush=True)
            o = LV.gemini(LV.wav8(LV.at_mic(x, None)), pr)
        if not o.get("ok") and o.get("err") != "parse":
            stop.set(); print("stopping:", o.get("err"), flush=True); return
        with lock:
            lst = res["items"].setdefault(model, {}).setdefault(pr, [])
            lst[:] = [r for r in lst if (r["cond"], r["cls"], r["i"]) != (cond, c, i)]
            lst.append({"cond": cond, "cls": c, "i": i, "out": o})
            json.dump(res, open(OUT, "w"), indent=0)
    with ThreadPoolExecutor(max_workers=workers) as ex: list(ex.map(work, jobs))
    print("done", {m: {p: len(v) for p, v in d.items()} for m, d in res["items"].items()})

if __name__ == "__main__":
    main()
