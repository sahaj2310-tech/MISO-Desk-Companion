# -*- coding: utf-8 -*-
"""Stage-2 test: the two-stage wake word on controlled sentences around MISO's real name ("MEE-so").

For every voice condition (2 voices x 3 speaking rates): the name is taught from that voice's 5 'teach' clips with the
firmware-faithful stage 1 (kws_port.py), then 60 sentences (12 each: addressed, mentioned, food = "miso soup",
acoustically similar words, no name) are played into the stream (clean, and with real background noise at 10 dB SNR).
Stage 1 gives a DTW score per sentence; stage 2 sends the sentence to Gemini exactly as the firmware does:
  P_ans  = the firmware's verify-and-answer request (voiceAnswer: 'addressed' + heard + reply), and
  P_call = the firmware's name-check prompt (wakeCheck: 'name_said ... to call the robot'), applied to the whole clip.
Audio: 16 -> 8 kHz (polyphase low-pass), 0.2 s lead-in, level from the loudest 30 % of 25 ms frames, 16-bit WAV.
The API key is read from GEMINI_API_KEY and never printed or stored. Output: results/llm_verify.json

usage: python llm_verify.py <stimuli_dir> [--model gemini-flash-lite-latest] [--limit N]"""
import os, sys, io, json, time, base64, wave, random
import numpy as np, requests
from scipy.io import wavfile
from scipy.signal import resample_poly
import kws_port as K

STIM = sys.argv[1]
MODEL = sys.argv[sys.argv.index("--model") + 1] if "--model" in sys.argv else "gemini-flash-lite-latest"
LIMIT = int(sys.argv[sys.argv.index("--limit") + 1]) if "--limit" in sys.argv else None
WORKERS = int(sys.argv[sys.argv.index("--workers") + 1]) if "--workers" in sys.argv else 6
HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "results", "llm_verify.json")
NOISE_DIR = os.path.join(os.environ.get("SPEECH_COMMANDS_DIR", os.path.expanduser(r"~\datasets\speech_commands_v0.02")),
                         "_background_noise_")
CLASSES = ["addressed", "mentioned", "food", "alike", "none"]
rng = np.random.default_rng(7); random.seed(7)

READINGS = ("MISO's readings right now: temperature 23.4 C, humidity 46 %, light normal, noise 41 dB, air quality normal, "
            "nobody close.")
P_ANS = (READINGS +
  "\n\nThis audio was recorded by MISO's own microphone; a check heard the speaker call MISO by name "
  "(pronounced \"MEE-so\": miso, meeso, me-so, hey MISO, \ubbf8\uc18c\uc57c ..., any accent). "
  "addressed = true if that name is said anywhere in the clip; false if it isn't said at all (other talk, a "
  "different word like mister, or the food miso soup). If not addressed, leave heard and reply empty. "
  "The name can be at the start, in the middle or at the end; the question can come before or after it, and "
  "earlier words in the clip may be other talk. If addressed: heard = exactly what they said to MISO, in "
  "their language, and answer them in reply. If they ask you to say hi or hello, greet or wave to someone, set "
  "action to \"wave\" (a hand waves on your screen). If nothing after the name can be understood, leave heard empty "
  "and in reply kindly ask them to say it again.")
S_ANS = {"type": "OBJECT", "properties": {
    "addressed": {"type": "BOOLEAN"}, "heard": {"type": "STRING"}, "reply": {"type": "STRING"},
    "emotion": {"type": "STRING", "enum": ["normal", "happy", "surprised", "sad", "angry", "tired", "question", "yes", "no", "laugh", "hello"]},
    "action": {"type": "STRING", "enum": ["none", "wave", "nod", "shake"]}, "face_color": {"type": "STRING"},
    "language": {"type": "STRING", "enum": ["en", "ko"]}},
    "required": ["addressed", "heard", "reply", "emotion", "language"],
    "propertyOrdering": ["addressed", "heard", "reply", "emotion", "action", "face_color", "language"]}
P_CALL = ("A short clip from the microphone of MISO, a small desk robot. People call it by saying its name, pronounced "
  "\"MEE-so\" (it may sound like meeso, mee-so, me so, miso, meso, or Korean \ubbf8\uc18c / \ubbf8\uc18c\uc57c), often as "
  "\"hey MISO\", usually at the start, said with any accent. The clip may stop in the middle of a sentence. First write the "
  "first few words you hear in first_words, then decide. name_said = true if the speaker says that name (or a word that "
  "sounds like \"mee-so\") to call the robot. false only for clearly different words (mister, missile), the food (miso "
  "soup), talk without that name, music, noise or beeps.")
S_CALL = {"type": "OBJECT", "properties": {"first_words": {"type": "STRING"}, "name_said": {"type": "BOOLEAN"}},
          "required": ["first_words", "name_said"], "propertyOrdering": ["first_words", "name_said"]}
PROMPTS = {"P_ans": (P_ANS, S_ANS, 0.6, 800, "addressed"), "P_call": (P_CALL, S_CALL, 0.0, 80, "name_said")}

def db_to_rms(db): return K.FS_SCALE * 10 ** ((db - 120.0) / 20.0)
def load(p):
    sr, x = wavfile.read(p); assert sr == 16000
    return x.astype(float)
def active_rms(x):
    b = x[:len(x) // 400 * 400].reshape(-1, 400); r = np.sort(np.sqrt((b * b).mean(1)))[::-1]
    return max(np.sqrt(np.mean(r[:max(1, int(len(r) * 0.3))] ** 2)), 1e-3)
NOISES = [load(os.path.join(NOISE_DIR, f)) for f in sorted(os.listdir(NOISE_DIR))
          if f.endswith(".wav") and "white" not in f and "pink" not in f]
def at_mic(x, snr):
    """speech at 65 dB SPL active level, plus real background noise at the SNR (None = clean)"""
    y = x / active_rms(x) * db_to_rms(65.0)
    if snr is not None:
        n = NOISES[rng.integers(len(NOISES))]; s = rng.integers(0, len(n) - len(y)); seg = n[s:s + len(y)]
        y = y + seg / max(np.sqrt(np.mean(seg * seg)), 1e-3) * db_to_rms(65.0 - snr)
    return y
def pinkgap(sec):
    w = rng.standard_normal(int(16000 * sec)); f = np.fft.rfft(w); k = np.arange(len(f)); k[0] = 1
    p = np.fft.irfft(f / np.sqrt(k), len(w)); return p / np.sqrt(np.mean(p * p)) * db_to_rms(35.0)

def wav8(y16):
    """what MISO sends: 8 kHz, 0.2 s quiet lead-in, gain so the loudest 30 % of 25 ms frames sit at -12 dBFS, limiter"""
    y = resample_poly(y16, 1, 2)
    y = np.r_[np.zeros(1600), y]
    b = y[:len(y) // 200 * 200].reshape(-1, 200); r = np.sort(np.sqrt((b * b).mean(1)))[::-1]
    lvl = np.sqrt(np.mean(r[:max(1, int(len(r) * 0.3))] ** 2))
    y = y * (32768 * 10 ** (-12 / 20) / max(lvl, 1.0))
    y = np.tanh(y / 32767) * 32767
    bio = io.BytesIO()
    with wave.open(bio, "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(8000); w.writeframes(y.astype("<i2").tobytes())
    return bio.getvalue()

SESSION = requests.Session()
MAXTOK_MIN = 0          # llm_ablation.py raises this for models that think before answering (same cap for every prompt)
def gemini(wav, prompt_key):
    text, schema, temp, maxtok, field = PROMPTS[prompt_key]
    maxtok = max(maxtok, MAXTOK_MIN)
    body = {"contents": [{"role": "user", "parts": [
                {"inlineData": {"mimeType": "audio/wav", "data": base64.b64encode(wav).decode()}}, {"text": text}]}],
            "generationConfig": {"responseMimeType": "application/json", "temperature": temp, "maxOutputTokens": maxtok,
                                 "responseSchema": schema}}
    url = f"https://generativelanguage.googleapis.com/v1beta/models/{MODEL}:generateContent"
    for attempt in range(8):
        t0 = time.time()
        try:
            r = SESSION.post(url, json=body, headers={"x-goog-api-key": os.environ["GEMINI_API_KEY"]}, timeout=(10, 40))
        except requests.RequestException as e:
            time.sleep(5 * (attempt + 1)); continue
        dt = time.time() - t0
        if r.status_code == 200:
            j = r.json()
            try:
                out = json.loads(j["candidates"][0]["content"]["parts"][0]["text"])
            except Exception:
                return {"ok": False, "err": "parse", "s": dt,
                        "finish": (j.get("candidates") or [{}])[0].get("finishReason"),
                        "tok_out": j.get("usageMetadata", {}).get("candidatesTokenCount"),
                        "tok_think": j.get("usageMetadata", {}).get("thoughtsTokenCount")}
            return {"ok": True, "verdict": bool(out.get(field, False)), "out": out, "s": round(dt, 3),
                    "model": j.get("modelVersion"), "tok_in": j.get("usageMetadata", {}).get("promptTokenCount"),
                    "tok_out": j.get("usageMetadata", {}).get("candidatesTokenCount")}
        if r.status_code in (429, 500, 503):
            time.sleep(min(60, 4 * 2 ** attempt)); continue
        return {"ok": False, "err": f"http {r.status_code}", "s": dt}
    return {"ok": False, "err": "retries"}

def main():
    stim = json.load(open(os.path.join(HERE, "stimuli.json"), encoding="utf-8"))
    res = json.load(open(OUT)) if os.path.exists(OUT) else {"model": MODEL, "items": []}
    done = {(it["cond"], it["cls"], it["i"], it["snr"]) for it in res["items"]}
    conds = sorted(d for d in os.listdir(STIM) if os.path.isdir(os.path.join(STIM, d)))
    jobs = []
    for cond in conds:
        d = os.path.join(STIM, cond)
        # ---- stage 1: teach the name with this voice's 5 recordings, then score every sentence in one stream
        fe = K.FrontEnd()
        for _ in range(3): fe.push(pinkgap(1.0))
        for i in range(len(stim["warmup"])):                  # the same voice talks before teaching (cepstral mean settles)
            fe.push(at_mic(load(os.path.join(d, f"warmup_{i:02d}.wav")), None)); fe.push(pinkgap(1.0))
        spans = []
        for i in range(5):
            f0 = fe.n; fe.push(at_mic(load(os.path.join(d, f"teach_{i:02d}.wav")), None)); spans.append((f0, fe.n)); fe.push(pinkgap(1.0))
        T = [K.enroll_cut(fe, a, b + 30) for a, b in spans]; T = [t for t in T if t is not None]
        T, theta = K.finish_enroll(T)
        for snr in (None, 10):
            items = [(c, i) for c in CLASSES for i in range(len(stim[c]))]
            random.shuffle(items)
            clips = {}
            for c, i in items:
                y = at_mic(load(os.path.join(d, f"{c}_{i:02d}.wav")), snr)
                f0 = fe.n; fe.push(y); f1 = fe.n; fe.push(pinkgap(1.2))
                clips[(c, i)] = (y, f0, f1)
            for c, i in items:
                key = (cond, c, i, snr)
                if key in done: continue
                y, f0, f1 = clips[(c, i)]
                s1, nchk = K.burst_score(fe, T, f0, f1)
                it = {"cond": cond, "cls": c, "i": i, "snr": snr, "text": stim[c][i], "theta": theta,
                      "n_templates": len(T), "s1": s1, "ratio": s1 / theta}
                jobs.append((it, wav8(y)))
                if LIMIT and len(jobs) >= LIMIT: break
    print(len(jobs), "items to verify", flush=True)
    # ---- stage 2: the requests, a few at a time (each item keeps its own audio; 429/503 back off inside gemini())
    import threading
    from concurrent.futures import ThreadPoolExecutor
    lock = threading.Lock()
    def work(job):
        it, wav = job
        it["P_ans"] = gemini(wav, "P_ans")
        if it["snr"] is None: it["P_call"] = gemini(wav, "P_call")
        with lock:
            res["items"].append(it)
            json.dump(res, open(OUT, "w"), indent=0)
            print(f"{it['cond']} snr={it['snr']} {it['cls']} {it['i']}: ratio {it['ratio']:.2f}  ans={it['P_ans'].get('verdict')}"
                  f"  call={it.get('P_call', {}).get('verdict')}  ({it['P_ans'].get('s')} s)  [{len(res['items'])}]", flush=True)
    with ThreadPoolExecutor(max_workers=WORKERS) as ex:
        list(ex.map(work, jobs))
    print("done", len(res["items"]), "items")

if __name__ == "__main__":
    main()
