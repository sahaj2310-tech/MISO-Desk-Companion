"""
Firebase check for MISO (uses the service-account key outside OneDrive, path in MISO_FIREBASE_KEY).
- shows which database the project has (Cloud Firestore is used; a Realtime Database also works)
- shows the Firestore security rules (they should be locked: the Hub's admin key bypasses them)
- reads MISO's live snapshot and the latest readings / events
Run:  python hub/firebase_setup.py
"""
import winreg

import google.auth.transport.requests
from google.oauth2 import service_account

with winreg.OpenKey(winreg.HKEY_CURRENT_USER, "Environment") as k:
    key_path = winreg.QueryValueEx(k, "MISO_FIREBASE_KEY")[0]
creds = service_account.Credentials.from_service_account_file(key_path, scopes=[
    "https://www.googleapis.com/auth/cloud-platform", "https://www.googleapis.com/auth/datastore",
    "https://www.googleapis.com/auth/firebase"])
s = google.auth.transport.requests.AuthorizedSession(creds)
project = creds.project_id
print("project:", project)

r = s.get(f"https://firestore.googleapis.com/v1/projects/{project}/databases/(default)", timeout=15)
if r.status_code != 200:
    print("No Cloud Firestore database. Create one: Firebase console -> Build -> Firestore Database -> Create "
          "(production mode, region asia-northeast3 Seoul).")
    raise SystemExit(1)
print("Firestore:", r.json().get("locationId"), r.json().get("type"))

r = s.get(f"https://firebaserules.googleapis.com/v1/projects/{project}/releases", timeout=15)
for rel in r.json().get("releases", []) if r.ok else []:
    if "cloud.firestore" in rel["name"]:
        src = s.get(f"https://firebaserules.googleapis.com/v1/{rel['rulesetName']}", timeout=15).json()
        text = "\n".join(f.get("content", "") for f in src.get("source", {}).get("files", []))
        locked = "if false" in text and "if true" not in text and "request.time" not in text
        print("rules:", "LOCKED (good)" if locked else "OPEN - lock them in the console (Firestore -> Rules)")

base = f"https://firestore.googleapis.com/v1/projects/{project}/databases/(default)/documents/devices/miso"
live = s.get(base, timeout=15)
if live.ok:
    print("live snapshot updated:", live.json()["fields"].get("updated", {}).get("timestampValue"))
for col in ("readings", "events", "conversations"):
    r = s.get(f"{base}/{col}", params={"pageSize": 300}, timeout=15)
    docs = r.json().get("documents", []) if r.ok else []
    more = " (or more)" if r.ok and r.json().get("nextPageToken") else ""
    print(f"{col}: {len(docs)}{more}")
