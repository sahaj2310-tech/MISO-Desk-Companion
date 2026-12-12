# -*- coding: utf-8 -*-
"""On-device validation (hardware in the loop) on the bare ESP32-S3 running device_bench.ino.

A. Front end + MFCC: speaker sessions built like kws_bench.py (SD protocol, name "marvin") are rounded to integers and fed
   to BOTH the Python replica (kws_port.FrontEnd) and the firmware code on the chip; features, enrollment thresholds and
   burst scores are compared, and the chip's processing time per 25 ms block is measured.
B. DTW: the chip's kwDtw on the best-check window of every test clip versus kws_port.kw_dtw; time per call.
C. BASC: Algorithm 1 in single precision on the chip versus basc_sim.run (float64) on the same event streams.
D. Gemini: the verify-and-answer request sent by the chip over Wi-Fi (TLS, CA bundle) with the controlled sentences;
   verdicts versus the laptop's, latency measured on the device.
Output: results/hil_bench.json.   usage: python hil_bench.py [--port COM7] [--parts A,B,C,D] [--speakers 6]"""
import os, sys, json, time, struct, random, hashlib, collections
import numpy as np, serial

HERE = os.path.dirname(os.path.abspath(__file__))
def arg(k, d=None): return sys.argv[sys.argv.index(k) + 1] if k in sys.argv else d
PORT = arg("--port", "COM7"); PARTS = arg("--parts", "A,B,C,D").split(","); NSPK = int(arg("--speakers", "6"))
SC = os.environ.get("SPEECH_COMMANDS_DIR", os.path.expanduser(r"~\datasets\speech_commands_v0.02"))
STIM = os.path.expanduser(r"~\datasets\miso_stimuli")
OUT = os.path.join(HERE, "results", "hil_bench.json")
_argv = sys.argv; sys.argv = [_argv[0], SC]
sys.path.insert(0, HERE)
import kws_port as K
import kws_bench as KB
sys.argv = [_argv[0], STIM]
import llm_verify as LV
sys.argv = _argv
res = json.load(open(OUT)) if os.path.exists(OUT) else {}
def save():
    json.dump(res, open(OUT, "w"), default=lambda o: o.item() if hasattr(o, "item") else str(o))

# ---------------------------------------------------------------- serial link
class Dev:
    def __init__(self, port):
        self.p = serial.Serial(); self.p.port = port; self.p.baudrate = 921600; self.p.timeout = 150
        self.p.dtr = False; self.p.rts = False; self.p.open()
        self.p.rts = True; time.sleep(0.15); self.p.rts = False          # EN pulse: restart the sketch
        t0 = time.time()
        while time.time() - t0 < 15:
            l = self.p.readline()
            if b"READY" in l: break
        else: raise SystemExit("device_bench did not answer (is it uploaded, is COM7 free?)")
    def line(self, prefix):
        while True:
            l = self.p.readline().decode("utf-8", "replace").strip()
            if not l: raise RuntimeError(f"timeout waiting for {prefix}")
            if l.startswith(prefix) or l.startswith("ERR"):
                if l.startswith("ERR"): raise RuntimeError(l)
                return l
    def send(self, cmd, payload=b""):
        self.p.write((cmd + "\n").encode());
        if payload: self.p.write(payload)
    def read(self, n):
        b = self.p.read(n)
        if len(b) != n: raise RuntimeError(f"short read {len(b)}/{n}")
        return b

def nframes(samples):                      # frames emitted after `samples` 16 kHz samples (frame at 8 kHz count 256+100k)
    h = samples // 2
    return 0 if h < K.KW_N else (h - K.KW_N) // K.KW_HOP + 1

# ---------------------------------------------------------------- A + B: wake word
def speakers_sd(name="marvin"):
    per = collections.defaultdict(list)
    for f in KB.files(name): per[KB.spk(f)].append(f)
    spk = sorted(s for s, v in per.items() if len(v) >= 4)
    random.Random(7).shuffle(spk)
    return spk[:NSPK], per

def speaker_files(s):
    """all recordings of speaker s (other than the names), exact duplicates removed"""
    out, seen = [], set()
    for w in sorted(os.listdir(SC)):
        d = os.path.join(SC, w)
        if not os.path.isdir(d) or w.startswith("_") or w in KB.NAMES: continue
        for f in sorted(os.listdir(d)):
            if f.startswith(s + "_"):
                h = hashlib.md5(open(os.path.join(d, f), "rb").read()).hexdigest()
                if h not in seen: seen.add(h); out.append(f"{w}/{f}")
    return out

def build_session(s, per, rng):
    utt = sorted(per[s]); enr, pos = utt[:3], utt[3:]
    mine = speaker_files(s)
    warm = rng.sample([f for f in mine if f.split("/")[0] in KB.WARM_WORDS], min(20, sum(f.split("/")[0] in KB.WARM_WORDS for f in mine)))
    same = [f for f in mine if f.split("/")[0] not in KB.WARM_WORDS]; same = rng.sample(same, min(12, len(same)))
    others = []
    for w in KB.NEG[:6]:
        fs = [f"{w}/{f}" for f in sorted(os.listdir(os.path.join(SC, w))) if not f.startswith(s + "_")]
        others += rng.sample(fs, 2)
    segs, spans, n = [], [], 0
    def add(x, label=None, rel=None):
        nonlocal n
        if label: spans.append({"label": label, "rel": rel, "s0": n, "s1": n + len(x)})
        segs.append(x); n += len(x)
    for _ in range(3): add(KB.gap())
    for rel in warm: add(KB.prepared(rel)); add(KB.gap())
    for rel in enr: add(KB.prepared(rel), "enr", rel); add(KB.gap())
    tests = [(r, "pos") for r in pos] + [(r, "same") for r in same] + [(r, "other") for r in others]
    rng.shuffle(tests)
    for rel, lab in tests: add(KB.prepared(rel), lab, rel); add(KB.gap())
    x = np.concatenate(segs)
    pad = (-len(x)) % 8000
    x = np.r_[x, KB.gap()[:pad]] if pad else x
    return np.round(x).astype(np.int32), spans

class Feats:                                # a front end whose features come from elsewhere (the chip)
    def __init__(self, F, ref): self._F = F; self.lvl = ref.lvl; self.bgl = ref.bgl
    def F(self): return self._F
    @property
    def n(self): return len(self._F)

def scores(fe, spans):
    T = []
    for sp in spans:
        if sp["label"] == "enr":
            t = K.enroll_cut(fe, nframes(sp["s0"]), nframes(sp["s1"]) + 30)
            if t is not None: T.append(t)
    if len(T) < 3: return None
    T, theta = K.finish_enroll(T)
    out = []
    for sp in spans:
        if sp["label"] in ("pos", "same", "other"):
            sc, _ = K.burst_score(fe, T, nframes(sp["s0"]), nframes(sp["s1"]))
            out.append({"label": sp["label"], "rel": sp["rel"], "score": sc, "ratio": sc / theta})
    return T, theta, out

def best_window(fe, T, f0, f1, tail=40):
    F = fe.F(); lv = np.asarray(fe.lvl); bg = np.asarray(fe.bgl)
    best, bw, voice_at, nxt = 1e9, None, -10 ** 9, f0
    for k in range(f0, min(f1 + tail, fe.n)):
        if lv[k] > max(bg[k] + 8, 48.0): voice_at = k
        if k - voice_at < 40 and k >= nxt:
            nxt = k + 8
            X = F[max(k + 1 - K.KW_WIN, 0):k + 1]
            sc = min(K.kw_dtw(t, X) for t in T)
            if sc < best: best, bw = sc, X
    return bw

def part_AB(dev):
    rng = random.Random(2026)
    spk, per = speakers_sd()
    A = {"speakers": [], "features": {}, "timing": {}}
    Bc = {"calls": [], "timing_us": []}
    allF = []
    for s in spk:
        x, spans = build_session(s, per, rng)
        ref = K.FrontEnd(); ref.push(x.astype(float))
        dev.send("RST"); dev.line("OK")
        Fd = []; t0 = time.time()
        for i in range(0, len(x), 8000):
            dev.send(f"AUD 8000", x[i:i + 8000].astype("<i4").tobytes())
            k, us = map(int, dev.line("FEA").split()[1:])
            Fd.append(np.frombuffer(dev.read(k * 48), "<f4").reshape(k, 12))
        Fd = np.concatenate(Fd).astype(float); Fp = ref.F()
        dev.send("STAT"); st = dict(kv.split("=") for kv in dev.line("STAT").split()[1:])
        n = min(len(Fd), len(Fp)); d = np.abs(Fd[:n] - Fp[:n])
        sp = scores(ref, spans); sd = scores(Feats(Fd[:n], ref), spans)
        row = {"speaker": s, "seconds_audio": len(x) / 16000, "frames_py": len(Fp), "frames_dev": len(Fd),
               "feat_max_abs_diff": float(d.max()), "feat_mean_abs_diff": float(d.mean()),
               "feat_rms": float(np.sqrt(np.mean(Fp[:n] ** 2))), "stat": st, "stream_s": round(time.time() - t0, 1)}
        if sp and sd:
            row["theta_py"], row["theta_dev"] = sp[1], sd[1]
            row["scores"] = [{"label": a["label"], "ratio_py": a["ratio"], "ratio_dev": b["ratio"]} for a, b in zip(sp[2], sd[2])]
            # B: the chip's kwDtw on the best window of each test clip, with the chip-derived templates
            Td = sd[0]; fe_d = Feats(Fd[:n], ref)
            for spn in spans:
                if spn["label"] not in ("pos", "same", "other"): continue
                X = best_window(fe_d, Td, nframes(spn["s0"]), nframes(spn["s1"]))
                if X is None: continue
                X32 = X.astype("<f4")
                for t in Td:
                    t8 = np.clip(np.rint(t * K.KW_Q), -127, 127).astype(np.int8)
                    dev.send(f"DTW {len(t8)} {len(X32)}", t8.tobytes() + X32.tobytes())
                    dd, us = dev.line("DTWR").split()[1:]
                    Bc["calls"].append({"m": len(t8), "n": len(X32), "dev": float(dd),
                                        "py": K.kw_dtw(t8.astype(float) / K.KW_Q, X32.astype(float))})
                    Bc["timing_us"].append(int(us))
        else:
            row["enroll_failed"] = True
        A["speakers"].append(row)
        print(f"A {s}: {row['seconds_audio']:.0f} s audio, frames {len(Fp)}/{len(Fd)}, max|dF| {row['feat_max_abs_diff']:.2e}, "
              f"block {st.get('block_us_mean')} us (max {st.get('block_us_max')})", flush=True)
        res["A"] = A; res["B"] = Bc; save()

# ---------------------------------------------------------------- C: BASC
def part_C(dev):
    import basc_sim as BSm
    rng = np.random.default_rng(99)
    C = {"runs": [], "eta": BSm.ETA, "rho": BSm.RHO}
    for name, phases in BSm.SCEN.items():
        for r in range(25):
            ev = BSm.stream(rng, phases)
            # reference: float64 Algorithm 1, the same arithmetic as basc_sim.run
            s, last, rej, ans, fa, low, tr = BSm.S0, 0.0, 0, 0, 0, 0, []
            for t, env, cls, ratio, v in ev:
                s = min(BSm.S_MAX, s + BSm.ETA * BSm.RHO * (t - last)); last = t
                if ratio < s:
                    if v: ans += cls == "addressed"; fa += cls != "addressed"
                    else:
                        rej += 1; low += s < BSm.S_MIN + BSm.ETA; s = max(BSm.S_MIN, s - BSm.ETA)
                tr.append(s)
            pay = b"".join(struct.pack("<ffBB", t, ratio, int(v), int(cls == "addressed")) for t, env, cls, ratio, v in ev)
            dev.send(f"BASC {len(ev)} {BSm.RHO} {BSm.ETA} {BSm.S0} {BSm.S_MIN} {BSm.S_MAX}", pay)
            f = dev.line("BASCR").split()[1:]
            trd = np.frombuffer(dev.read(4 * len(ev)), "<f4").astype(float)
            C["runs"].append({"scenario": name, "events": len(ev), "py": [rej, ans, fa, low], "dev": list(map(int, f[:4])),
                              "s_final_py": s, "s_final_dev": float(f[4]), "us_total": int(f[5]),
                              "trace_max_abs_diff": float(np.max(np.abs(trd - np.asarray(tr))))})
        print("C", name, "done", flush=True)
    res["C"] = C; save()

# ---------------------------------------------------------------- D: Gemini from the device
def laptop_now(wav):
    """the identical request from the laptop, sent at the same moment as the chip's (one attempt, 90 s limit)"""
    import base64, requests
    text, schema, temp, maxtok, field = LV.PROMPTS["P_ans"]
    body = {"contents": [{"role": "user", "parts": [{"inlineData": {"mimeType": "audio/wav", "data": base64.b64encode(wav).decode()}},
                                                   {"text": text}]}],
            "generationConfig": {"responseMimeType": "application/json", "temperature": temp, "maxOutputTokens": maxtok,
                                 "responseSchema": schema}}
    t0 = time.time()
    try:
        r = requests.post(f"https://generativelanguage.googleapis.com/v1beta/models/{LV.MODEL}:generateContent", json=body,
                          headers={"x-goog-api-key": os.environ["GEMINI_API_KEY"]}, timeout=(10, 90))
        ms = int(1000 * (time.time() - t0))
        if r.status_code != 200: return {"code": r.status_code, "ms": ms}
        out = json.loads(r.json()["candidates"][0]["content"]["parts"][0]["text"])
        return {"code": 200, "ms": ms, "verdict": bool(out.get(field, False))}
    except Exception as e:
        return {"code": -1, "ms": int(1000 * (time.time() - t0)), "err": type(e).__name__}

def part_D(dev, conds=("David_r0",), per_class=int(arg("--per-class", "6"))):
    import threading
    dev.send("WIFI"); w = dev.line("WIFI")
    D = res.get("D", {"wifi": w, "items": []}); D["wifi"] = w
    if " ok " not in w + " ":
        print("Wi-Fi not available:", w); res["D"] = D; save(); return
    stim = json.load(open(os.path.join(HERE, "stimuli.json"), encoding="utf-8"))
    lap = {(it["cond"], it["cls"], it["i"]): it["P_ans"] for it in json.load(open(os.path.join(HERE, "results", "llm_verify.json")))["items"]
           if it["snr"] is None}
    have = {(x["cond"], x["cls"], x["i"]) for x in D["items"] if x.get("ok")}
    for cond in conds:
        for c in LV.CLASSES:
            for i in range(min(per_class, len(stim[c]))):
                if (cond, c, i) in have: continue
                wav = LV.wav8(LV.at_mic(LV.load(os.path.join(STIM, cond, f"{c}_{i:02d}.wav")), None))
                attempts = []; lap_now = {}
                th = threading.Thread(target=lambda: lap_now.update(laptop_now(wav))); th.start()
                for a in range(3):            # like the firmware: a failed exchange is retried on a fresh connection
                    dev.send(f"GEM2 {len(wav)}", wav)
                    diag = dev.line("GEM2D")
                    f = dev.line("GEMR").split()[1:]
                    code, ms, fresh, minheap, n = map(int, f)
                    body = dev.read(n).decode("utf-8", "replace") if n else ""
                    attempts.append({"code": code, "ms": ms, "fresh": fresh, "diag": diag})
                    if code in (200, 429): break
                th.join()
                it = {"cond": cond, "cls": c, "i": i, "code": code, "ms": ms, "fresh": fresh, "minheap": minheap,
                      "wav_bytes": len(wav), "attempts": attempts, "laptop_now": lap_now}
                try:
                    out = json.loads(json.loads(body)["candidates"][0]["content"]["parts"][0]["text"])
                    it.update(ok=True, verdict=bool(out.get("addressed", False)))
                except Exception:
                    it.update(ok=False, err=body[:200])
                lp = lap.get((cond, c, i))
                if lp and lp.get("ok"): it.update(laptop_verdict=lp["verdict"], laptop_s=lp.get("s"))
                D["items"].append(it); res["D"] = D; save()
                print(f"D {cond} {c} {i}: {code} {ms} ms ({len(attempts)} attempt(s)) verdict={it.get('verdict')} | laptop now "
                      f"{lap_now.get('code')} {lap_now.get('ms')} ms verdict={lap_now.get('verdict')} | earlier laptop={it.get('laptop_verdict')}", flush=True)
                if code == 429: print("quota reached"); return

def main():
    dev = Dev(PORT)
    dev.send("INFO"); res["info"] = dev.line("INFO"); print(res["info"])
    if "C" in PARTS: part_C(dev)
    if "A" in PARTS or "B" in PARTS: part_AB(dev)
    if "D" in PARTS: part_D(dev)
    save(); print("done")

if __name__ == "__main__":
    main()
