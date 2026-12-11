# -*- coding: utf-8 -*-
"""Offline benchmark of MISO's wake-word stage 1 (firmware-faithful port in kws_port.py) on Google Speech Commands v0.02
(Warden 2018, CC BY 4.0). Two names of the corpus stand in for the user-defined name: "marvin" and "sheila".

Protocol SD (speaker-dependent, the way MISO is taught): every speaker with >= 4 recordings of the name teaches it with 3
(the firmware's minimum); tested on that speaker's remaining recordings of the name (positives), all of that speaker's
recordings of 15 other words (same-voice negatives) and 300 random recordings of other words by other speakers.
Protocol MS (multi-speaker teaching): 5 recordings from 5 different speakers (validation list); tested on the official
test list (held-out speakers), clean and with the corpus's background noise at 20/10/5 dB SNR; 10 random teaching sets.

Every clip is played into one continuous stream (1.0 s of 35 dB SPL pink noise between clips), with the speech scaled to an
active level of 65 dB SPL at the microphone, so the background tracker and the running cepstral mean behave as on the robot.
Output: results/kws_scores.json (one best-match score per clip and condition) used by kws_report.py.

usage: python kws_bench.py <speech_commands_dir> [--quick]"""
import os, sys, json, time, random, collections
import numpy as np
from scipy.io import wavfile
import kws_port as K

ROOT = sys.argv[1]
QUICK = "--quick" in sys.argv
PART = sys.argv[sys.argv.index("--part") + 1] if "--part" in sys.argv else "SD,MS"
OUTF = sys.argv[sys.argv.index("--out") + 1] if "--out" in sys.argv else "kws_scores.json"
ONLY = sys.argv[sys.argv.index("--names") + 1].split(",") if "--names" in sys.argv else None
NAMES = ["marvin", "sheila"]
NEG = ["bed", "bird", "cat", "dog", "follow", "happy", "house", "learn", "nine", "no", "seven", "tree", "visual", "wow"]
# warm-up speech of the same speaker (the running cepstral mean settles on that voice and microphone before teaching);
# all of the speaker's other words are same-voice negatives
WARM_WORDS = {"zero", "one", "two", "three", "four", "five", "six", "eight", "yes", "up", "down", "left", "right"}
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "results")
os.makedirs(OUT, exist_ok=True)
rng = np.random.default_rng(2026); random.seed(2026)

SPEECH_DB, ROOM_DB, GAP_S = 65.0, 35.0, 1.0

def db_to_rms(db): return K.FS_SCALE * 10 ** ((db - 120.0) / 20.0)

def pink(n):
    w = rng.standard_normal(n)
    f = np.fft.rfft(w); k = np.arange(len(f)); k[0] = 1
    p = np.fft.irfft(f / np.sqrt(k), n)
    return p / np.sqrt(np.mean(p * p))

GAP = None
def gap():
    global GAP
    if GAP is None: GAP = pink(int(16000 * GAP_S) * 50) * db_to_rms(ROOM_DB)
    s = rng.integers(0, len(GAP) - int(16000 * GAP_S))
    return GAP[s:s + int(16000 * GAP_S)]

_cache = {}
def load(rel):
    if rel not in _cache:
        sr, x = wavfile.read(os.path.join(ROOT, rel))
        assert sr == 16000
        x = x.astype(float)
        if len(x) < 16000: x = np.r_[x, np.zeros(16000 - len(x))]
        _cache[rel] = x
    return _cache[rel]

def active_rms(x):
    b = x[:len(x) // 400 * 400].reshape(-1, 400)
    r = np.sqrt((b * b).mean(1)); r = np.sort(r)[::-1]
    return max(np.sqrt(np.mean(r[:max(1, int(len(r) * 0.3))] ** 2)), 1e-3)

NOISE = None
def noise_bank():
    global NOISE
    if NOISE is None:
        NOISE = []
        d = os.path.join(ROOT, "_background_noise_")
        for f in sorted(os.listdir(d)):
            if f.endswith(".wav") and "white" not in f and "pink" not in f:      # real recordings only
                sr, x = wavfile.read(os.path.join(d, f)); NOISE.append(x.astype(float))
    return NOISE

def prepared(rel, snr=None):
    """Clip scaled to 65 dB SPL active level, optionally with real background noise at the given SNR (active speech level
    vs noise RMS)."""
    x = load(rel)
    y = x / active_rms(x) * db_to_rms(SPEECH_DB)
    if snr is not None:
        nb = noise_bank(); n = nb[rng.integers(len(nb))]
        s = rng.integers(0, len(n) - len(y)); seg = n[s:s + len(y)]
        seg = seg / max(np.sqrt(np.mean(seg * seg)), 1e-3) * db_to_rms(SPEECH_DB - snr)
        y = y + seg
    return y

def play(fe, clips, snr=None):
    """Play clips into a running front end (1 s of room noise after each); returns [(f0, f1)] frame range per clip."""
    spans = []
    for rel in clips:
        f0 = fe.n; fe.push(prepared(rel, snr)); f1 = fe.n; spans.append((f0, f1)); fe.push(gap())
    return spans

def session(warm, enr, tests, cmn=True):
    """One continuous stream, as on the robot: 3 s of room noise, warm-up speech (the running cepstral mean settles on the
    room's speech, as it does long before anyone teaches the name), teaching (cut like the firmware does), then the test
    clips. tests = list of (clips, snr). Returns (templates, theta, [scores per test list]) or None if fewer than 3
    teaching recordings are valid."""
    fe = K.FrontEnd(cmn=cmn)
    for _ in range(3): fe.push(gap())
    play(fe, warm)
    spans = play(fe, enr)
    T = [K.enroll_cut(fe, f0, f1 + 30) for f0, f1 in spans]
    T = [t for t in T if t is not None]
    if len(T) < 3: return None
    T, theta = K.finish_enroll(T)
    out = []
    for clips, snr in tests:
        sp = play(fe, clips, snr)
        out.append([K.burst_score(fe, T, f0, f1)[0] for f0, f1 in sp])
    return T, theta, out

def teach(rels, cmn=True, warm=()):
    r = session(list(warm), rels, [], cmn)
    return None if r is None else (r[0], r[1])

def spk(rel): return os.path.basename(rel).split("_")[0]
_files = {}
def files(word):
    """recordings of a word, with exact duplicates removed (the corpus contains identical files under different names; a
    test clip identical to a teaching clip would score ~0)"""
    if word not in _files:
        import hashlib
        seen, out = set(), []
        for f in sorted(os.listdir(os.path.join(ROOT, word))):
            if not f.endswith(".wav"): continue
            h = hashlib.md5(open(os.path.join(ROOT, word, f), "rb").read()).hexdigest()
            if h in seen: continue
            seen.add(h); out.append(f"{word}/{f}")
        _files[word] = out
    return _files[word]

def main():
    t0 = time.time()
    test_list = set(open(os.path.join(ROOT, "testing_list.txt")).read().split())
    val_list = set(open(os.path.join(ROOT, "validation_list.txt")).read().split())
    neg_all = [f for w in NEG for f in files(w)]
    by_spk_all = collections.defaultdict(list)          # every recording of every speaker except the two names
    for w in sorted(os.listdir(ROOT)):
        if os.path.isdir(os.path.join(ROOT, w)) and not w.startswith("_") and w not in NAMES:
            for f in files(w): by_spk_all[spk(f)].append(f)
    res = {"meta": {"speech_db": SPEECH_DB, "room_db": ROOM_DB, "gap_s": GAP_S, "names": NAMES, "neg_words": NEG},
           "SD": [], "MS": []}

    # ---------------- protocol SD
    for name in ([n for n in NAMES if not ONLY or n in ONLY] if "SD" in PART else []):
        per = collections.defaultdict(list)
        for f in files(name): per[spk(f)].append(f)
        speakers = sorted(s for s, v in per.items() if len(v) >= 4)
        if QUICK: speakers = speakers[:3]
        for s in speakers:
            utt = sorted(per[s]); enr, pos = utt[:3], utt[3:]
            mine = by_spk_all[s]
            warm = random.sample(sorted(f for f in mine if f.split("/")[0] in WARM_WORDS), min(20, sum(f.split("/")[0] in WARM_WORDS for f in mine)))
            same = sorted(f for f in mine if f.split("/")[0] not in WARM_WORDS)
            other = random.sample([f for f in neg_all if spk(f) != s], 300 if not QUICK else 40)
            xname = random.sample([f for f in files(name) if spk(f) != s], 100 if not QUICK else 20)
            row = {"name": name, "speaker": s, "n_pos": len(pos), "n_same": len(same), "n_warm": len(warm)}
            A = pos + same; oa = list(range(len(A))); random.shuffle(oa)
            Bc = other + xname; ob = list(range(len(Bc))); random.shuffle(ob)
            noisy = {snr: (lambda o: (o, [A[i] for i in o]))(random.sample(range(len(A)), len(A))) for snr in (20, 10, 5)}
            for cmn in (True, False):
                tests = [([A[i] for i in oa], None)]
                if cmn: tests += [(noisy[snr][1], snr) for snr in (20, 10, 5)]
                tests += [([Bc[i] for i in ob], None)]
                r = session(warm, enr, tests, cmn=cmn)
                if r is None: row["fail_" + str(cmn)] = True; continue
                T, theta, scs = r
                def unshuffle(order, sc, n):
                    back = [0.0] * n
                    for k, i in enumerate(order): back[i] = sc[k]
                    return back
                a = unshuffle(oa, scs[0], len(A)); b = unshuffle(ob, scs[-1], len(Bc))
                d = {"theta": theta, "n_templates": len(T), "pos": a[:len(pos)], "same": a[len(pos):],
                     "other": b[:len(other)], "xname": b[len(other):]}
                if cmn:
                    for k, snr in enumerate((20, 10, 5)):
                        x = unshuffle(noisy[snr][0], scs[1 + k], len(A))
                        d[f"snr{snr}"] = {"pos": x[:len(pos)], "same": x[len(pos):]}
                row["cmn" if cmn else "nocmn"] = d
            res["SD"].append(row)
            print(f"SD {name} {s}: pos {len(pos)} same {len(same)}  {time.time() - t0:.0f} s", flush=True)
            json.dump(res, open(os.path.join(OUT, OUTF), "w"))

    # ---------------- protocol MS
    runs = 10 if not QUICK else 1
    for name in ([n for n in NAMES if not ONLY or n in ONLY] if "MS" in PART else []):
        val = [f for f in files(name) if f in val_list]
        tst = [f for f in files(name) if f in test_list]
        tneg = [f for f in neg_all if f in test_list]
        for r in range(runs):
            spks = {}
            for f in random.sample(val, len(val)):
                if spk(f) not in spks: spks[spk(f)] = f
                if len(spks) == 5: break
            pos = random.sample(tst, min(len(tst), 150 if not QUICK else 20))
            negpool = random.sample(tneg, (400 if not QUICK else 40) + 20)
            warm, neg = negpool[:20], negpool[20:]
            clips = pos + neg
            orders = []
            for _ in range(4):
                o = list(range(len(clips))); random.shuffle(o); orders.append(o)
            snrs = (None, 20, 10, 5)
            rr = session(warm, list(spks.values()), [([clips[i] for i in o], snr) for o, snr in zip(orders, snrs)])
            if rr is None: print("MS teach failed", name, r); continue
            T, theta, scs = rr
            row = {"name": name, "run": r, "theta": theta, "n_templates": len(T)}
            for o, snr, sc in zip(orders, snrs, scs):
                back = [0.0] * len(clips)
                for k, i in enumerate(o): back[i] = sc[k]
                row["clean" if snr is None else f"snr{snr}"] = {"pos": back[:len(pos)], "neg": back[len(pos):]}
            res["MS"].append(row)
            print(f"MS {name} run {r}  {time.time() - t0:.0f} s", flush=True)
            json.dump(res, open(os.path.join(OUT, OUTF), "w"))
    print("done", round(time.time() - t0), "s")

if __name__ == "__main__":
    main()


