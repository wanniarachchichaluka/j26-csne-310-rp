"""Small command-line helper for testing the REST API (stdlib + python-dotenv only).

Run from the solar-backend folder with the virtual environment active:

  python tools\\api.py health
  python tools\\api.py state
  python tools\\api.py check31          Test 3.1 (never publishes anything)
  python tools\\api.py post ON|OFF      create a command (see safety rule below)
  python tools\\api.py get <command_id>

The API key is read from .env, so you never type or paste it.
Set API_BASE_URL in the environment to talk to a backend that is not on
http://127.0.0.1:8000.

SAFETY: `post` refuses to run unless the backend's DEVICE_ID starts with
"testdev" (a dummy device nobody listens on). To deliberately command the real
device you must add the flag --real-device-approved.
"""
import json
import os
import re
import sqlite3
import sys
import urllib.error
import urllib.request

from dotenv import load_dotenv

load_dotenv()
BASE = os.getenv("API_BASE_URL", "http://127.0.0.1:8000").rstrip("/")
KEY = os.getenv("API_KEY", "")
DB_PATH = os.getenv("DB_PATH", "data/solar.db")


def call(method, path, body=None, raw=None, key=KEY):
    """Return (http_status, parsed_json_or_text)."""
    headers = {}
    if key:
        headers["X-API-Key"] = key
    data = None
    if raw is not None:
        data = raw.encode("utf-8")
        headers["Content-Type"] = "application/json"
    elif body is not None:
        data = json.dumps(body).encode("utf-8")
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(BASE + path, data=data, method=method, headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=15) as resp:
            status, text = resp.status, resp.read().decode("utf-8")
    except urllib.error.HTTPError as exc:
        status, text = exc.code, exc.read().decode("utf-8")
    except urllib.error.URLError as exc:
        print(f"Cannot reach the backend at {BASE}: {exc.reason}")
        sys.exit(2)
    try:
        return status, json.loads(text)
    except ValueError:
        return status, text


def show(status, parsed):
    print(f"HTTP {status}")
    print(json.dumps(parsed, indent=2) if not isinstance(parsed, str) else parsed)


def command_count():
    conn = sqlite3.connect(DB_PATH, timeout=5)
    try:
        return conn.execute("SELECT COUNT(*) FROM commands").fetchone()[0]
    finally:
        conn.close()


def command_columns():
    conn = sqlite3.connect(DB_PATH, timeout=5)
    try:
        return {r[1] for r in conn.execute("PRAGMA table_info(commands)")}
    finally:
        conn.close()


def contract_problems(preview, device_id, validity):
    """Check a previewed command against the firmware's rules (cmd_manager.c)."""
    p = preview.get("payload", {})
    problems = []
    expected_keys = {"command_id", "device_id", "desired_state", "issued_at", "expires_at"}
    if set(p) != expected_keys:
        problems.append(f"fields are {sorted(p)}, expected {sorted(expected_keys)}")
    cid = p.get("command_id")
    if not (isinstance(cid, str) and re.fullmatch(r"[A-Za-z0-9._-]{1,39}", cid)):
        problems.append(f"command_id {cid!r} is not 1-39 chars of [A-Za-z0-9._-]")
    if p.get("device_id") != device_id:
        problems.append(f"device_id {p.get('device_id')!r} != {device_id!r}")
    if p.get("desired_state") not in ("ON", "OFF"):
        problems.append(f"desired_state {p.get('desired_state')!r} is not exactly ON/OFF")
    for name in ("issued_at", "expires_at"):
        v = p.get(name)
        if isinstance(v, bool) or not isinstance(v, int):
            problems.append(f"{name} {v!r} is not an integer")
    if isinstance(p.get("issued_at"), int) and isinstance(p.get("expires_at"), int):
        if p["expires_at"] - p["issued_at"] != validity:
            problems.append(f"expires_at - issued_at = {p['expires_at'] - p['issued_at']}, "
                            f"expected {validity}")
        if p["issued_at"] > 10_000_000_000:
            problems.append("issued_at looks like milliseconds, not seconds")
    if preview.get("payload_json") != json.dumps(p, separators=(",", ":")):
        problems.append("payload_json is not the compact JSON of payload")
    return problems


def check31():
    """Test 3.1: kill switch, request validation and exact payload. Publishes nothing."""
    status, health = call("GET", "/api/health")
    if status != 200:
        print(f"Health check failed: HTTP {status}")
        return 1
    cmds = health.get("commands", {})
    if cmds.get("publish_enabled") is not False:
        print("ABORTED: command publishing is ENABLED on this backend. Test 3.1 must run with "
              "COMMAND_PUBLISH_ENABLED=false. Nothing was sent.")
        return 1
    device_id = health["device_id"]
    validity = cmds["validity_seconds"]
    base = f"/api/devices/{device_id}/commands"
    print(f"Backend: device_id={device_id}  publish_enabled=False  "
          f"validity_seconds={validity}  target_topic={cmds['target_topic']}\n")

    results = []

    def record(name, ok, detail=""):
        results.append(ok)
        print(f"[{'PASS' if ok else 'FAIL'}] {name}" + (f"  ({detail})" if detail else ""))

    columns = command_columns()
    needed = {"payload", "puback_reason", "puback_code"}
    record("database migrated (commands.payload / puback_reason / puback_code exist)",
           needed <= columns, f"missing: {sorted(needed - columns)}" if not needed <= columns else "")

    before = command_count()

    s, _ = call("POST", base, body={"desired_state": "OFF"}, key="")
    record("no API key -> 401", s == 401, f"got {s}")
    s, _ = call("POST", base, body={"desired_state": "OFF"}, key="definitely-wrong")
    record("wrong API key -> 401", s == 401, f"got {s}")
    s, _ = call("POST", "/api/devices/zzz/commands", body={"desired_state": "OFF"})
    record("unknown device id -> 404", s == 404, f"got {s}")
    s, _ = call("POST", base, body={"desired_state": "on"})
    record("lowercase 'on' rejected -> 422", s == 422, f"got {s}")
    s, _ = call("POST", base, body={"desired_state": "TOGGLE"})
    record("invalid state 'TOGGLE' rejected -> 422", s == 422, f"got {s}")
    s, _ = call("POST", base, body={})
    record("missing desired_state rejected -> 422", s == 422, f"got {s}")
    s, _ = call("POST", base, body={"desired_state": "OFF", "expires_at": 1})
    record("client-supplied extra field rejected -> 422", s == 422, f"got {s}")
    s, _ = call("POST", base, raw="this is not json")
    record("non-JSON body rejected -> 422", s == 422, f"got {s}")

    previews = {}
    for state in ("OFF", "ON"):
        s, body = call("POST", base, body={"desired_state": state})
        ok = (s == 403 and isinstance(body, dict) and body.get("published") is False
              and body.get("stored") is False)
        record(f"valid {state} request -> 403 preview, published=false stored=false", ok, f"got {s}")
        if ok:
            prev = {"payload": body["would_publish"]["payload"],
                    "payload_json": body["would_publish"]["payload_json"]}
            previews[state] = (body["would_publish"], prev)
            problems = contract_problems(prev, device_id, validity)
            record(f"  {state} payload satisfies the ESP32 command contract", not problems,
                   "; ".join(problems))
            wp = body["would_publish"]
            record(f"  {state} would go to {cmds['target_topic']} with qos=1 retain=false",
                   wp["topic"] == cmds["target_topic"] and wp["qos"] == 1 and wp["retain"] is False)

    after = command_count()
    record("no command record was inserted in the database", before == after,
           f"commands rows before={before} after={after}")

    print("\nExact payloads the backend would publish (nothing was sent):")
    for state, (wp, _) in previews.items():
        print(f"  {state}: {wp['payload_json']}")
    print("\nTest 3.1: " + ("ALL CHECKS PASSED" if all(results) else "SOME CHECKS FAILED"))
    return 0 if all(results) else 1


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    cmd = argv[1]
    if cmd == "health":
        show(*call("GET", "/api/health"))
    elif cmd == "state":
        _, health = call("GET", "/api/health")
        show(*call("GET", f"/api/devices/{health['device_id']}/state"))
    elif cmd == "check31":
        return check31()
    elif cmd == "get" and len(argv) >= 3:
        show(*call("GET", f"/api/commands/{argv[2]}"))
    elif cmd == "post" and len(argv) >= 3 and argv[2] in ("ON", "OFF"):
        _, health = call("GET", "/api/health")
        device_id = health["device_id"]
        if not device_id.startswith("testdev") and "--real-device-approved" not in argv:
            print(f"REFUSED: the backend targets device '{device_id}', which is not a dummy "
                  "'testdev...' device. This helper will not send a command to a real device "
                  "unless you add --real-device-approved.")
            return 1
        print(f"Sending {argv[2]} to device '{device_id}' "
              f"(topic {health['commands']['target_topic']})")
        show(*call("POST", f"/api/devices/{device_id}/commands",
                   body={"desired_state": argv[2]}))
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
