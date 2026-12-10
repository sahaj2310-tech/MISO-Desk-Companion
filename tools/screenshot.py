"""
Takes a picture of MISO's screen through the bridge (MISO must be on USB and the bridge running).
MISO's command S sends the next frame as run-length-coded RGB565 lines "SCR:...". This saves it as a PNG.
    python tools/screenshot.py out.png [commands to send first, e.g. "]en|Hello there;"] [--wait SECONDS]
"""
import base64
import json
import struct
import sys
import time
import urllib.request
import zlib

BRIDGE = "http://localhost:8765"


def post(cmd: str) -> None:
    req = urllib.request.Request(BRIDGE + "/cmd", data=cmd.encode("utf-8"), headers={"X-Bridge": "1"}, method="POST")
    urllib.request.urlopen(req, timeout=5).read()


def log(since: int) -> dict:
    with urllib.request.urlopen(f"{BRIDGE}/log?since={since}", timeout=5) as r:
        return json.loads(r.read().decode("utf-8", "replace"))


def png(path: str, w: int, h: int, rgb: bytes) -> None:
    raw = b"".join(b"\x00" + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


def main() -> None:
    args = [a for a in sys.argv[1:]]
    wait = 0.0
    if "--wait" in args:
        i = args.index("--wait"); wait = float(args[i + 1]); del args[i:i + 2]
    out = args[0] if args else "miso_screen.png"
    since = log(0)["next"]
    for c in args[1:]:
        post(c)
    if wait:
        time.sleep(wait)
    post("S")
    text, t0 = "", time.time()
    while time.time() - t0 < 30:
        j = log(since); since = j["next"]; text += j.get("text", "")
        if "SCR:END" in text:
            break
        time.sleep(0.2)
    lines = [l.strip() for l in text.splitlines() if l.startswith("SCR:")]
    try:
        b = lines.index(next(l for l in lines if l.startswith("SCR:BEGIN")))
    except StopIteration:
        sys.exit("no screenshot came back (is MISO on USB and the bridge running?)")
    _, w, h = lines[b].split(" ")
    w, h = int(w), int(h)
    data = bytearray()
    for l in lines[b + 1:]:
        if l == "SCR:END":
            break
        try:
            data += base64.b64decode(l[4:])
        except Exception:
            print("skipped a damaged line")
    px = bytearray()
    for i in range(0, len(data) - 2, 3):
        n, c = data[i], data[i + 1] << 8 | data[i + 2]
        r, g, bl = (c >> 11) << 3, ((c >> 5) & 0x3F) << 2, (c & 0x1F) << 3
        px += bytes((r, g, bl)) * n
    need = w * h * 3
    if len(px) != need:
        print(f"warning: {len(px) // 3} of {w * h} pixels (a line was damaged)")
        px = (px + bytes(need))[:need]
    png(out, w, h, bytes(px))
    print("saved", out)


if __name__ == "__main__":
    main()
