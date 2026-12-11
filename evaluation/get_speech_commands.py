"""Stream Google Speech Commands v0.02 (CC BY 4.0) and extract only the folders used in the benchmark."""
import tarfile, urllib.request, os, sys, time
URL = "http://download.tensorflow.org/data/speech_commands_v0.02.tar.gz"
OUT = sys.argv[1]
KEEP = {"marvin", "sheila", "_background_noise_", "bed", "bird", "cat", "dog", "happy", "house", "learn", "nine", "tree",
        "wow", "visual", "follow", "seven", "no"}
if '--all' in sys.argv: KEEP = None
os.makedirs(OUT, exist_ok=True)
t0 = time.time(); n = 0
with urllib.request.urlopen(URL) as r:
    with tarfile.open(fileobj=r, mode="r|gz") as tf:
        for m in tf:
            top = m.name.lstrip("./").split("/")[0]
            if m.isfile() and (KEEP is None or top in KEEP or m.name.endswith("_list.txt") or m.name.endswith("LICENSE")):
                m.name = m.name.lstrip("./")
                tf.extract(m, OUT, filter="data")
                n += 1
                if n % 5000 == 0: print(n, "files", round(time.time() - t0), "s", flush=True)
print("done", n, "files", round(time.time() - t0), "s")

