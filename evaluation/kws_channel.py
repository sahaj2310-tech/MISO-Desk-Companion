# -*- coding: utf-8 -*-
"""Channel-change ablation of cepstral mean normalization (CMN), speaker-taught protocol.
The name is taught as in kws_bench.py; then the 'room or microphone changes': ten of the speaker's own warm-up recordings
and all test recordings (the name + same-voice negatives) pass through a fixed coloration (second-order 300-3400 Hz
band-pass mixed 70/30 with the direct signal, about the response change of a different small microphone or placement).
Run with and without CMN. Output: results/kws_channel.json.  usage: python kws_channel.py <speech_commands_dir>"""
import os, sys, json, random, collections, time
import numpy as np
from scipy.signal import butter, lfilter
import kws_bench as KB, kws_port as K

b_, a_ = butter(2, [300 / 8000, 3400 / 8000], btype="band")
def color(x): return 0.7 * lfilter(b_, a_, x) * 2.0 + 0.3 * x      # (band-pass gain restored; the level is re-normalized anyway)

_prep = KB.prepared
def play_colored(fe, clips, snr=None):
    spans = []
    for rel in clips:
        y = _prep(rel, snr); y = color(y); y = y / KB.active_rms(y) * KB.db_to_rms(KB.SPEECH_DB)
        f0 = fe.n; fe.push(y); f1 = fe.n; spans.append((f0, f1)); fe.push(KB.gap())
    return spans

def main():
    t0 = time.time()
    import hashlib
    targets = set()
    for name in KB.NAMES:
        c = collections.Counter(KB.spk(f) for f in KB.files(name)); targets |= {s for s, v in c.items() if v >= 4}
    by_spk_all = collections.defaultdict(list)          # only the target speakers' files are hashed (duplicates are
    for w in sorted(os.listdir(KB.ROOT)):               # always copies within one speaker's recordings)
        if os.path.isdir(os.path.join(KB.ROOT, w)) and not w.startswith("_") and w not in KB.NAMES:
            seen = set()
            for f in sorted(os.listdir(os.path.join(KB.ROOT, w))):
                if not f.endswith(".wav") or f.split("_")[0] not in targets: continue
                h = hashlib.md5(open(os.path.join(KB.ROOT, w, f), "rb").read()).hexdigest()
                if h in seen: continue
                seen.add(h); by_spk_all[f.split("_")[0]].append(f"{w}/{f}")
    out = {"filter": "0.7 x band-pass(300-3400 Hz, 2nd order) + 0.3 x direct", "rows": []}
    for name in KB.NAMES:
        per = collections.defaultdict(list)
        for f in KB.files(name): per[KB.spk(f)].append(f)
        for s in sorted(s for s, v in per.items() if len(v) >= 4):
            utt = sorted(per[s]); enr, pos = utt[:3], utt[3:]
            mine = by_spk_all[s]
            warmpool = sorted(f for f in mine if f.split("/")[0] in KB.WARM_WORDS)
            warm = random.sample(warmpool, min(20, len(warmpool)))
            warm2 = random.sample(warmpool, min(10, len(warmpool)))
            same = sorted(f for f in mine if f.split("/")[0] not in KB.WARM_WORDS)
            A = pos + same; order = list(range(len(A))); random.shuffle(order)
            row = {"name": name, "speaker": s}
            for cmn in (True, False):
                fe = K.FrontEnd(cmn=cmn)
                for _ in range(3): fe.push(KB.gap())
                KB.play(fe, warm)
                sp = KB.play(fe, enr)
                T = [K.enroll_cut(fe, f0, f1 + 30) for f0, f1 in sp]; T = [t for t in T if t is not None]
                if len(T) < 3: row["fail"] = True; break
                T, theta = K.finish_enroll(T)
                if theta <= 0: row["fail"] = True; break
                play_colored(fe, warm2)                                     # the user keeps talking after the change
                spans = play_colored(fe, [A[i] for i in order])
                sc = [K.burst_score(fe, T, f0, f1)[0] for f0, f1 in spans]
                back = [0.0] * len(A)
                for k, i in enumerate(order): back[i] = sc[k]
                row["cmn" if cmn else "nocmn"] = {"theta": theta, "pos": back[:len(pos)], "same": back[len(pos):]}
            out["rows"].append(row)
            print(name, s, round(time.time() - t0), "s", flush=True)
            json.dump(out, open(os.path.join(KB.OUT, "kws_channel.json"), "w"))
    print("done")

if __name__ == "__main__":
    main()
