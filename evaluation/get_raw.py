"""Raw readings and events from Firestore (admin, read-only) -> data/readings.json, data/events.json.
The service-account key path comes from the user environment variable MISO_FIREBASE_KEY; nothing secret is written."""
import json, os, winreg, requests
import google.auth.transport.requests
from google.oauth2 import service_account
HERE = os.path.dirname(os.path.abspath(__file__))
with winreg.OpenKey(winreg.HKEY_CURRENT_USER, "Environment") as k:
    kp = winreg.QueryValueEx(k, "MISO_FIREBASE_KEY")[0]
c = service_account.Credentials.from_service_account_file(kp, scopes=["https://www.googleapis.com/auth/datastore"])
s = google.auth.transport.requests.AuthorizedSession(c)
base = f"https://firestore.googleapis.com/v1/projects/{c.project_id}/databases/(default)/documents/devices/miso"
def val(v):
    if v is None: return None
    if "integerValue" in v: return int(v["integerValue"])
    if "doubleValue" in v: return v["doubleValue"]
    if "stringValue" in v: return v["stringValue"]
    if "booleanValue" in v: return v["booleanValue"]
    if "timestampValue" in v: return v["timestampValue"]
    if "nullValue" in v: return None
    if "mapValue" in v: return {k: val(x) for k, x in v["mapValue"].get("fields", {}).items()}
    if "arrayValue" in v: return [val(x) for x in v["arrayValue"].get("values", [])]
    return None
SKIP = {"dk"}                                     # the device key field is never copied
for coll in ("readings", "events"):
    out, tok = [], None
    while True:
        p = {"pageSize": 1000}
        if tok: p["pageToken"] = tok
        r = s.get(f"{base}/{coll}", params=p, timeout=60); r.raise_for_status(); j = r.json()
        for d in j.get("documents", []):
            o = {k: val(x) for k, x in d.get("fields", {}).items() if k not in SKIP}
            o["_id"] = d["name"].rsplit("/", 1)[1]
            out.append(o)
        tok = j.get("nextPageToken")
        if not tok: break
    json.dump(out, open(os.path.join(HERE, "data", f"{coll}.json"), "w"), indent=0)
    keys = sorted({k for o in out for k in o})
    print(coll, len(out), "fields:", keys)
