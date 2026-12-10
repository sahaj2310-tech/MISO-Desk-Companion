"""
Lets MISO (the ESP32, over Wi-Fi) add its readings to Cloud Firestore by itself, without the laptop.

- MISO never gets the service-account key. It sends a random device key (MISO_DEVICE_KEY in
  miso_bot/secrets.h, git-ignored), and the security rules allow exactly one thing with it:
  ADD a reading to devices/miso/readings, in the expected shape, with a believable timestamp.
  Nothing can be read, changed or deleted with it; everything else stays locked.
- Installs those rules, then tests: a write with the key works, a write without it is refused.

Run:  python hub/firebase_device_setup.py
"""
import datetime
import os
import re
import sys
import winreg
from pathlib import Path

import google.auth.transport.requests
import requests
from google.oauth2 import service_account

SECRETS = Path(__file__).resolve().parent.parent / "miso_bot" / "secrets.h"
FIELDS = ["t", "h", "light", "air", "dist", "noise", "noisePk", "knocks", "touches", "bpm", "mood", "fx", "asleep",
          "time", "src", "dk", "rssi"]


def device_key() -> str:
    m = re.search(r'#define\s+MISO_DEVICE_KEY\s+"([^"]+)"', SECRETS.read_text(encoding="utf-8"))
    if not m:
        sys.exit(f"MISO_DEVICE_KEY not found in {SECRETS}")
    return m.group(1)


def rules(key: str) -> str:
    keys = ", ".join(f'"{f}"' for f in FIELDS)
    return f"""rules_version = '2';
service cloud.firestore {{
  match /databases/{{database}}/documents {{
    // everything is locked: only the MISO Hub (admin service account) reads and writes
    match /{{document=**}} {{
      allow read, write: if false;
    }}
    // MISO itself (ESP32 over Wi-Fi) may only ADD readings: with its device key, in the expected shape,
    // stamped with a time between 3 days ago and 2 minutes from now
    match /devices/miso/readings/{{id}} {{
      allow create: if request.resource.data.dk == "{key}"
        && request.resource.data.keys().hasOnly([{keys}])
        && request.resource.data.time is timestamp
        && request.resource.data.time < request.time + duration.value(2, "m")
        && request.resource.data.time > request.time - duration.value(3, "d");
    }}
    // the phone app (served by MISO) shows every day of history: anyone may READ the hourly summaries
    // (averages per hour, for the phone app); raw readings, events, alerts and conversations stay locked
    match /devices/miso/hourly/{{id}} {{
      allow read: if true;
    }}
  }}
}}
"""


def main() -> None:
    with winreg.OpenKey(winreg.HKEY_CURRENT_USER, "Environment") as k:
        key_path = winreg.QueryValueEx(k, "MISO_FIREBASE_KEY")[0]
    creds = service_account.Credentials.from_service_account_file(key_path, scopes=[
        "https://www.googleapis.com/auth/cloud-platform", "https://www.googleapis.com/auth/firebase",
        "https://www.googleapis.com/auth/datastore"])
    admin = google.auth.transport.requests.AuthorizedSession(creds)
    project = creds.project_id
    dk = device_key()

    # 1. install the rules
    r = admin.post(f"https://firebaserules.googleapis.com/v1/projects/{project}/rulesets",
                   json={"source": {"files": [{"name": "firestore.rules", "content": rules(dk)}]}}, timeout=30)
    if r.status_code != 200:
        sys.exit(f"Could not create the rules ({r.status_code}): {r.text[:300]}")
    ruleset = r.json()["name"]
    rel = f"projects/{project}/releases/cloud.firestore"
    r = admin.patch(f"https://firebaserules.googleapis.com/v1/{rel}",
                    json={"release": {"name": rel, "rulesetName": ruleset}}, timeout=30)
    if r.status_code != 200:
        sys.exit(f"Could not publish the rules ({r.status_code}): {r.text[:300]}")
    print("rules installed:", ruleset.split("/")[-1])

    # 2. test like the ESP32 does (no Google credentials at all)
    docs = f"projects/{project}/databases/(default)/documents"
    url = f"https://firestore.googleapis.com/v1/{docs}:commit"
    now = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

    def write(doc_id: str, with_key: bool) -> int:
        fields = {"t": {"doubleValue": 24}, "src": {"stringValue": "setup-test"}, "time": {"timestampValue": now}}
        if with_key:
            fields["dk"] = {"stringValue": dk}
        body = {"writes": [{"update": {"name": f"{docs}/devices/miso/readings/{doc_id}", "fields": fields},
                            "currentDocument": {"exists": False}}]}
        return requests.post(url, json=body, timeout=30).status_code

    import time
    time.sleep(5)                                  # new rules take a few seconds to apply
    ok = write("setup-test-with-key", True)
    bad = write("setup-test-without-key", False)
    print(f"write WITH the device key:    {ok}  ({'allowed - good' if ok == 200 else 'REFUSED'})")
    print(f"write WITHOUT the device key: {bad}  ({'refused - good' if bad == 403 else 'NOT refused!'})")
    for d in ("setup-test-with-key", "setup-test-without-key"):   # clean up the test records
        admin.delete(f"https://firestore.googleapis.com/v1/{docs}/devices/miso/readings/{d}", timeout=30)
    pub = requests.get(f"https://firestore.googleapis.com/v1/{docs}/devices/miso/hourly?pageSize=1", timeout=30).status_code
    raw = requests.get(f"https://firestore.googleapis.com/v1/{docs}/devices/miso/readings?pageSize=1", timeout=30).status_code
    print(f"read hourly summaries, no key: {pub}  ({'allowed - good' if pub == 200 else 'REFUSED'})")
    print(f"read raw readings, no key:     {raw}  ({'refused - good' if raw == 403 else 'NOT refused!'})")
    if ok != 200 or bad != 403 or pub != 200 or raw != 403:
        sys.exit("The device test failed.")
    print("device access works and is locked down (only the hourly summaries are readable)")


if __name__ == "__main__":
    main()
