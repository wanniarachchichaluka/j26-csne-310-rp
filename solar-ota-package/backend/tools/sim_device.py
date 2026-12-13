"""Test-only ESP32 simulator for DUMMY devices (never the real device).

It speaks the same MQTT contract as the firmware (see docs/MQTT.md) so the
backend and dashboard can be exercised without the real ESP32:
  subscribes   <prefix>/<dev>/cmd            (QoS 1)
  publishes    status (retained, online / LWT offline), state (retained, every
               --state-interval s), hb, ack, event
It validates commands like cmd_manager.c: exactly the five fields, valid
types, 1..39 char command_id, desired_state ON/OFF, expires > issued, not
expired. A rejected command publishes NOTHING (like the firmware).

Safety: refuses any device id that does not start with "testdev".

Usage (reads MQTT_HOST/PORT from .env; credentials from SIM_MQTT_USERNAME /
SIM_MQTT_PASSWORD if set, else MQTT_USERNAME / MQTT_PASSWORD):
    python tools/sim_device.py                 # device testdev001, mode ok
    python tools/sim_device.py --mode fail-sensor
Modes: ok | fail-sensor | fail-actuator | ack-only | silent | manual
"""
import argparse
import json
import os
import re
import sys
import threading
import time

import paho.mqtt.client as mqtt
from dotenv import load_dotenv

CMD_FIELDS = {"command_id", "device_id", "desired_state", "issued_at", "expires_at"}
ID_RE = re.compile(r"^[A-Za-z0-9._-]{1,39}$")


class SimDevice:
    def __init__(self, device_id="testdev001", mode="ok", step_delay=0.4, state_interval=10,
                 host=None, port=None, username=None, password=None, prefix="solar/v1",
                 client_id=None, log=print):
        if not device_id.startswith("testdev"):
            raise SystemExit("REFUSED: the simulator only runs for device ids starting with 'testdev'.")
        self.device_id, self.mode, self.step_delay = device_id, mode, step_delay
        self.state_interval, self.prefix, self.log = state_interval, prefix, log
        self.base = f"{prefix}/{device_id}"
        self.actual = "OFF"
        self.desired = "OFF"
        self.last_command_id = ""
        self.last_result = "none"
        self.boot_count = 1
        self.t0 = time.time()
        self.connected = threading.Event()
        self.refused = []  # publishes the broker refused (ACL), as text
        self.seen = []  # commands received (valid and invalid) for test assertions
        self._stop = threading.Event()
        self.c = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2,
                             client_id=client_id or f"sim-{device_id}", protocol=mqtt.MQTTv5)
        if username:
            self.c.username_pw_set(username, password or "")
        self.c.will_set(f"{self.base}/status", "offline", qos=1, retain=True)
        self.c.on_connect = self._on_connect
        self.c.on_message = self._on_message
        self.c.on_publish = self._on_publish
        self.host, self.port = host, port

    # ------------------------------------------------------------ lifecycle
    def start(self):
        self.c.connect(self.host, self.port, keepalive=30)
        self.c.loop_start()
        if not self.connected.wait(10):
            raise RuntimeError("simulator could not connect to the broker")
        threading.Thread(target=self._periodic, daemon=True).start()

    def stop(self):
        self._stop.set()
        try:
            self.c.publish(f"{self.base}/status", "offline", qos=1, retain=True).wait_for_publish(3)
        except Exception:
            pass
        self.c.disconnect(); self.c.loop_stop()

    def _on_connect(self, c, ud, flags, rc, props):
        if rc.is_failure:
            self.log(f"[sim] connect refused: {rc}"); return
        c.subscribe(f"{self.base}/cmd", qos=1)
        c.publish(f"{self.base}/status", "online", qos=1, retain=True)
        self.publish_state()
        self.connected.set()
        self.log(f"[sim] {self.device_id} online, mode={self.mode}, listening on {self.base}/cmd")

    def _on_publish(self, c, ud, mid, rc, props):
        if rc.is_failure:
            self.refused.append(str(rc))
            self.log(f"[sim] broker REFUSED a publish: {rc}. The simulator's MQTT user may not "
                     "publish to the dummy device's ack/event/state/status topics (see README).")

    def _periodic(self):
        while not self._stop.wait(self.state_interval):
            self.publish_state()
            self.c.publish(f"{self.base}/hb", json.dumps(
                {"uptime_s": int(time.time() - self.t0), "csq": 20, "rssi_dbm": -73, "ppp_up": True}))

    # -------------------------------------------------------------- publish
    def publish_state(self):
        self.c.publish(f"{self.base}/state", json.dumps({
            "device_id": self.device_id, "actual_state": self.actual, "desired_state": self.desired,
            "last_command_id": self.last_command_id, "last_result": self.last_result,
            "boot_count": self.boot_count, "reset_reason": "poweron",
            "uptime_s": int(time.time() - self.t0), "csq": 20, "rssi_dbm": -73}),
            qos=1, retain=True)

    def publish_raw(self, suffix, payload, retain=False):
        """Publish anything on <base>/<suffix> (used by tests for odd cases)."""
        if not isinstance(payload, (str, bytes)):
            payload = json.dumps(payload)
        self.c.publish(f"{self.base}/{suffix}", payload, qos=1, retain=retain).wait_for_publish(5)

    def _msg(self, cid, status, **extra):
        d = {"command_id": cid, "device_id": self.device_id, "status": status,
             "t_ms": int((time.time() - self.t0) * 1000)}
        d.update(extra)
        return d

    # --------------------------------------------------------------- commands
    def _validate(self, text):
        try:
            cmd = json.loads(text)
        except ValueError:
            return None, "not JSON"
        if not isinstance(cmd, dict) or set(cmd) != CMD_FIELDS:
            return None, "fields are not exactly the five contract fields"
        if not isinstance(cmd["command_id"], str) or not ID_RE.match(cmd["command_id"]):
            return None, "bad command_id"
        if cmd["device_id"] != self.device_id:
            return None, "device_id mismatch"
        if cmd["desired_state"] not in ("ON", "OFF"):
            return None, "desired_state must be exactly ON or OFF"
        for k in ("issued_at", "expires_at"):
            if isinstance(cmd[k], bool) or not isinstance(cmd[k], int):
                return None, f"{k} must be an integer"
        if cmd["expires_at"] <= cmd["issued_at"]:
            return None, "expires_at <= issued_at"
        if time.time() > cmd["expires_at"]:
            return None, "expired"
        return cmd, None

    def _on_message(self, c, ud, msg):
        text = msg.payload.decode("utf-8", "replace")
        cmd, why = self._validate(text)
        self.seen.append({"valid": cmd is not None, "why": why, "text": text})
        if cmd is None:
            self.log(f"[sim] command REJECTED silently ({why})"); return
        threading.Thread(target=self._execute, args=(cmd,), daemon=True).start()

    def _execute(self, cmd):
        cid, want, mode = cmd["command_id"], cmd["desired_state"], self.mode
        self.log(f"[sim] command {cid} -> {want} (mode {mode})")
        self.last_command_id, self.desired = cid, want
        if mode in ("silent", "manual"):
            return
        time.sleep(self.step_delay)
        self.publish_raw("ack", self._msg(cid, "ACKNOWLEDGED"))
        if mode == "ack-only":
            return
        time.sleep(self.step_delay)
        if mode == "fail-actuator":
            self.last_result = "FAILED"
            self.publish_raw("event", self._msg(cid, "FAILED", reason="actuator_error"))
            self.publish_state(); return
        self.publish_raw("event", self._msg(cid, "EXECUTED", actual_state=want))
        time.sleep(self.step_delay)
        if mode == "fail-sensor":
            other = "OFF" if want == "ON" else "ON"
            self.actual, self.last_result = other, "FAILED"
            self.publish_raw("event", self._msg(cid, "FAILED", actual_state=other, reason="sensor_mismatch"))
        else:
            self.actual, self.last_result = want, "CONFIRMED"
            self.publish_raw("event", self._msg(cid, "CONFIRMED", actual_state=want))
        self.publish_state()


def main():
    load_dotenv()
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--device", default="testdev001")
    ap.add_argument("--mode", default="ok",
                    choices=["ok", "fail-sensor", "fail-actuator", "ack-only", "silent", "manual"])
    ap.add_argument("--delay", type=float, default=0.8, help="seconds between lifecycle messages")
    a = ap.parse_args()
    sim = SimDevice(a.device, a.mode, a.delay,
                    host=os.getenv("MQTT_HOST"), port=int(os.getenv("MQTT_PORT", "1883")),
                    username=os.getenv("SIM_MQTT_USERNAME") or os.getenv("MQTT_USERNAME"),
                    password=os.getenv("SIM_MQTT_PASSWORD") or os.getenv("MQTT_PASSWORD"),
                    prefix=os.getenv("TOPIC_PREFIX", "solar/v1").strip("/"))
    sim.start()
    try:
        while True:
            time.sleep(1)
    except KeyboardInterrupt:
        sim.stop()


if __name__ == "__main__":
    sys.exit(main())
