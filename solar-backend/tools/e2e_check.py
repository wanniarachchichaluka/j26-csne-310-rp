"""Automated end-to-end check against a DUMMY device (never the real ESP32).

Start the backend first, configured for the dummy device (see README, Test A):
    DEVICE_ID=testdev001  COMMAND_PUBLISH_ENABLED=true  (separate DB / client id)
Then run:   python tools/e2e_check.py

It starts a simulated device (tools/sim_device.py) inside this process, drives
the REST API exactly like the dashboard does, and checks every stage of the
lifecycle plus the edge cases (failures, out-of-order, duplicates, unknown
command, malformed and mismatched messages, auth). It refuses to run unless
the backend's device id starts with "testdev".
"""
import json
import os
import sys
import time
import urllib.error
import urllib.request

from dotenv import load_dotenv

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sim_device import SimDevice  # noqa: E402

load_dotenv()
BASE = os.getenv("API_BASE_URL", "http://127.0.0.1:8000").rstrip("/")
KEY = os.getenv("API_KEY", "")
PASSWORD = os.getenv("DASHBOARD_PASSWORD", "")
RESULTS = []


def check(name, ok, detail=""):
    RESULTS.append(bool(ok))
    print(f"  [{'PASS' if ok else 'FAIL'}] {name}" + (f"   <- {detail}" if detail and not ok else ""))


def http(method, path, body=None, key=KEY, headers=None):
    h = dict(headers or {})
    if key:
        h["X-API-Key"] = key
    data = None
    if body is not None:
        data = json.dumps(body).encode(); h["Content-Type"] = "application/json"
    req = urllib.request.Request(BASE + path, data=data, method=method, headers=h)
    try:
        with urllib.request.urlopen(req, timeout=20) as r:
            return r.status, json.loads(r.read() or b"null"), r.headers
    except urllib.error.HTTPError as e:
        raw = e.read()
        try:
            return e.code, json.loads(raw), e.headers
        except ValueError:
            return e.code, raw, e.headers


def post(dev, state):
    s, d, _ = http("POST", f"/api/devices/{dev}/commands", {"desired_state": state})
    return s, d


def wait_status(cid, wanted, timeout=15):
    end = time.time() + timeout
    d = None
    while time.time() < end:
        s, d, _ = http("GET", f"/api/commands/{cid}")
        if s == 200 and d["status"] in wanted:
            return d
        time.sleep(0.3)
    return d


def main():
    s, h, _ = http("GET", "/api/health", key="")
    if s != 200:
        sys.exit(f"Backend not reachable at {BASE}")
    dev = h["device_id"]
    if not dev.startswith("testdev"):
        sys.exit(f"ABORT: backend device is {dev!r}. This check only runs against a dummy 'testdev...' device.")
    if not h["commands"]["publish_enabled"]:
        sys.exit("ABORT: start the backend with COMMAND_PUBLISH_ENABLED=true (for the dummy device).")
    if h["mqtt"] != "connected":
        sys.exit(f"ABORT: backend MQTT is {h['mqtt']!r}: {h.get('mqtt_last_error')}")
    validity = h["commands"]["validity_seconds"]
    print(f"Backend OK. Device {dev}, topic {h['commands']['target_topic']}, validity {validity}s\n")

    sim = SimDevice(dev, "ok", step_delay=0.3, state_interval=5,
                    host=os.getenv("MQTT_HOST"), port=int(os.getenv("MQTT_PORT", "1883")),
                    username=os.getenv("SIM_MQTT_USERNAME") or os.getenv("MQTT_USERNAME"),
                    password=os.getenv("SIM_MQTT_PASSWORD") or os.getenv("MQTT_PASSWORD"),
                    prefix=os.getenv("TOPIC_PREFIX", "solar/v1").strip("/"),
                    client_id=f"e2e-sim-{dev}", log=lambda m: None)
    sim.start()
    time.sleep(2.0)
    if sim.refused:
        sim.stop()
        sys.exit("ABORT: the broker refused the simulator's publishes (%s).\nThe MQTT user used by the "
                 "simulator must be allowed to publish solar/v1/testdev001/{ack,event,state,status,hb} and "
                 "subscribe solar/v1/testdev001/cmd. Set SIM_MQTT_USERNAME / SIM_MQTT_PASSWORD in .env to a "
                 "user that has this (e.g. the one your MQTTX uses). See README." % sim.refused[0])

    print("1. Auth")
    check("no key -> 401", http("GET", f"/api/devices/{dev}", key="")[0] == 401)
    check("wrong key -> 401", http("GET", f"/api/devices/{dev}", key="wrong")[0] == 401)
    s, d, _ = http("GET", "/api/auth/session", key="")
    check("session endpoint public, unauthenticated", s == 200 and d["authenticated"] is False)
    if PASSWORD:
        s, d, hd = http("POST", "/api/auth/login", {"password": "definitely-wrong"}, key="")
        check("wrong password -> 401", s == 401)
        s, d, hd = http("POST", "/api/auth/login", {"password": PASSWORD}, key="")
        cookie = (hd.get("Set-Cookie") or "")
        check("login -> 200 + HttpOnly SameSite=Strict cookie",
              s == 200 and "HttpOnly" in cookie and "SameSite=strict" in cookie.replace("Strict", "strict"))
        ck = cookie.split(";")[0]
        s, d, _ = http("GET", f"/api/devices/{dev}/commands", key="", headers={"Cookie": ck})
        check("cookie authenticates REST (no API key sent)", s == 200)
        check("API key never appears in dashboard files",
              KEY not in urllib.request.urlopen(BASE + "/").read().decode()
              and KEY not in urllib.request.urlopen(BASE + "/static/dashboard.js").read().decode())
    else:
        print("  (DASHBOARD_PASSWORD not set: browser login checks skipped)")

    print("2. Device info and state")
    s, d, _ = http("GET", "/api/devices")
    check("device list", s == 200 and d["devices"][0]["device_id"] == dev)
    s, d, _ = http("GET", f"/api/devices/{dev}")
    check("device info has topics + state", s == 200 and d["topics"]["cmd"].endswith(f"{dev}/cmd") and "state" in d)
    check("link online", d["link"]["mqtt_status"] == "online", d["link"])
    check("actual_state present", d["state"] and d["state"]["actual_state"] in ("ON", "OFF"))

    print("3. Normal lifecycle (ON)")
    sim.mode = "ok"
    s, c = post(dev, "ON")
    check("POST -> 202", s == 202, f"{s} {c}")
    check("broker PUBACK Success", c["stages"]["broker_puback"]["reason_code"] == 0, c["stages"]["broker_puback"])
    cid = c["command_id"]
    d = wait_status(cid, ("CONFIRMED", "FAILED"))
    check("status CONFIRMED", d["status"] == "CONFIRMED", d["status"])
    st = d["stages"]
    check("ack, executed, confirmed all recorded", all(st[k]["received"] for k in
          ("device_ack", "device_executed", "device_confirmed")))
    check("device_failed not set", not st["device_failed"]["received"])
    check("stage order ack<=executed<=confirmed", st["device_ack"]["at"] <= st["device_executed"]["at"] <= st["device_confirmed"]["at"])
    check("actual_state ON", d["actual_state"] == "ON")
    time.sleep(0.5)
    s, dv, _ = http("GET", f"/api/devices/{dev}/state")
    check("reported_actual_state is ON with a source", dv["reported_actual_state"]["value"] == "ON" and dv["reported_actual_state"]["source"] in ("state", "command_event"), dv["reported_actual_state"])
    check("device state now ON (live)", dv["state"]["actual_state"] == "ON" and dv["state_freshness"] == "live", dv["state"])

    print("4. OFF + device failure modes")
    s, c = post(dev, "OFF"); d = wait_status(c["command_id"], ("CONFIRMED", "FAILED"))
    check("OFF CONFIRMED, actual OFF", d["status"] == "CONFIRMED" and d["actual_state"] == "OFF")
    sim.mode = "fail-sensor"
    s, c = post(dev, "ON"); d = wait_status(c["command_id"], ("CONFIRMED", "FAILED"))
    check("sensor_mismatch -> FAILED with reason", d["status"] == "FAILED" and d["failure_reason"] == "sensor_mismatch", d)
    check("FAILED keeps earlier EXECUTED stage", d["stages"]["device_executed"]["received"] and d["stages"]["device_failed"]["received"])
    check("failure actual_state reported", d["actual_state"] in ("ON", "OFF"))
    sim.mode = "fail-actuator"
    s, c = post(dev, "OFF"); d = wait_status(c["command_id"], ("CONFIRMED", "FAILED"))
    check("actuator_error -> FAILED, no actual_state", d["status"] == "FAILED" and d["failure_reason"] == "actuator_error" and d["actual_state"] is None, d)
    sim.mode = "ack-only"
    s, c = post(dev, "ON"); d = wait_status(c["command_id"], ("ACKNOWLEDGED",)); time.sleep(1.0)
    d = http("GET", f"/api/commands/{c['command_id']}")[1]
    check("ack-only stays ACKNOWLEDGED (no result invented)", d["status"] == "ACKNOWLEDGED" and not d["stages"]["device_confirmed"]["received"])
    sim.mode = "silent"
    s, c = post(dev, "OFF"); time.sleep(1.5)
    d = http("GET", f"/api/commands/{c['command_id']}")[1]
    check("silent device: stays PUBLISHED, device stages empty", d["status"] == "PUBLISHED" and not d["stages"]["device_ack"]["received"])
    if validity <= 15:
        time.sleep(max(0, d["expires_at"] - time.time()) + 1)
        d = http("GET", f"/api/commands/{c['command_id']}")[1]
        check("expired without response: view-only label, status unchanged",
              d["status"] == "PUBLISHED" and d["expiry"] and d["expiry"]["label"] == "no_device_response_by_expiry", d["expiry"])
    else:
        print(f"  (validity {validity}s: expiry-label check skipped; start backend with COMMAND_VALIDITY_SECONDS=10 to include it)")

    print("5. Out-of-order, duplicate, unknown, malformed, mismatched")
    sim.mode = "manual"
    s, c = post(dev, "ON"); cid = c["command_id"]; mk = lambda status, **x: sim._msg(cid, status, **x)
    sim.publish_raw("event", mk("EXECUTED", actual_state="ON")); time.sleep(0.4)
    sim.publish_raw("ack", mk("ACKNOWLEDGED")); time.sleep(0.4)
    d = http("GET", f"/api/commands/{cid}")[1]
    check("late ACK after EXECUTED: status not moved back, ack stage recorded",
          d["status"] == "EXECUTED" and d["stages"]["device_ack"]["received"], d["status"])
    sim.publish_raw("event", mk("CONFIRMED", actual_state="ON")); sim.publish_raw("event", mk("CONFIRMED", actual_state="ON"))
    sim.publish_raw("ack", mk("ACKNOWLEDGED")); time.sleep(0.6)
    d1 = http("GET", f"/api/commands/{cid}")[1]
    check("CONFIRMED; duplicates are idempotent", d1["status"] == "CONFIRMED")
    sim.publish_raw("event", mk("FAILED", reason="sensor_mismatch")); time.sleep(0.6)
    d2 = http("GET", f"/api/commands/{cid}")[1]
    check("FAILED after CONFIRMED ignored (final stays)", d2["status"] == "CONFIRMED" and d2["failure_reason"] is None
          and not d2["stages"]["device_failed"]["received"])
    check("duplicate did not change timestamps", d1["stages"]["device_confirmed"]["at"] == d2["stages"]["device_confirmed"]["at"])

    before = http("GET", f"/api/devices/{dev}/commands?limit=200")[1]["commands"]
    sim.publish_raw("ack", {"command_id": "cmd-doesnotexist", "device_id": dev, "status": "ACKNOWLEDGED", "t_ms": 1})
    sim.publish_raw("event", {"command_id": "cmd-doesnotexist", "device_id": dev, "status": "CONFIRMED", "t_ms": 2})
    sim.publish_raw("event", "this is {not json"); sim.publish_raw("ack", '["array"]')
    s, c = post(dev, "OFF"); cid2 = c["command_id"]
    sim.publish_raw("event", {"command_id": cid2, "device_id": "someone-else", "status": "CONFIRMED", "t_ms": 3})
    sim.publish_raw("event", {"command_id": cid2, "device_id": dev, "status": "BOGUS", "t_ms": 4})
    sim.publish_raw("ack", {"command_id": cid2, "device_id": dev, "status": "CONFIRMED", "t_ms": 5})  # wrong topic/status pair
    time.sleep(1.0)
    after = http("GET", f"/api/devices/{dev}/commands?limit=200")[1]["commands"]
    check("unknown command_id created no command", len(after) == len(before) + 1)
    check("unknown ID -> 404", http("GET", "/api/commands/cmd-doesnotexist")[0] == 404)
    d = http("GET", f"/api/commands/{cid2}")[1]
    check("mismatched device_id / bogus status / wrong status-for-topic not applied", d["status"] == "PUBLISHED", d["status"])
    ev = http("GET", f"/api/devices/{dev}/events?limit=200")[1]["events"]
    types = {e["type"] for e in ev}
    check("all of it kept in events (incl. *_invalid)", {"ack", "event", "event_invalid", "ack_invalid"} <= types, types)
    check("backend still healthy", http("GET", "/api/health", key="")[1]["mqtt"] == "connected")

    print("6. History")
    s, hist, _ = http("GET", f"/api/devices/{dev}/commands?limit=5")
    check("history newest first, limit honoured",
          s == 200 and len(hist["commands"]) == 5 and hist["commands"][0]["command_id"] == cid2)
    check("limit validation", http("GET", f"/api/devices/{dev}/commands?limit=0")[0] == 422)
    check("wrong device -> 404", http("GET", "/api/devices/nope/commands")[0] == 404)

    sim.stop()
    ok = all(RESULTS)
    print(f"\n{'ALL CHECKS PASSED' if ok else 'SOME CHECKS FAILED'} ({sum(RESULTS)}/{len(RESULTS)})")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
