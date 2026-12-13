"""Command-line helper for firmware (OTA) delivery. Python standard library only.

Run from the solar-backend folder (on the EC2 host or on your PC):

  python3 tools/ota_cli.py publish <image.bin> --version 1.0.1 [--manifest desc.txt] [--sha256-file x.sha256.txt]
  python3 tools/ota_cli.py list
  python3 tools/ota_cli.py send <firmware_id> --approved          # publishes the OTA command to the REAL device
  python3 tools/ota_cli.py status <ota-job-id> [--watch]
  python3 tools/ota_cli.py jobs

The API key is read from .env (never typed, never printed).
API_BASE_URL (default http://127.0.0.1:8000) selects the backend.

SAFETY: `send` makes the device download, verify and install a new firmware image and
reboot. It refuses to run without --approved. COMMAND_PUBLISH_ENABLED=true must also be set
on the backend, otherwise the backend only returns a preview.
"""
import argparse
import json
import os
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request


def _load_env(path=".env"):
    env = {}
    try:
        with open(path, "r", encoding="utf-8") as fh:
            for line in fh:
                line = line.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                k, v = line.split("=", 1)
                env[k.strip()] = v.strip().strip('"').strip("'")
    except OSError:
        pass
    return env


ENV = _load_env()
BASE = os.environ.get("API_BASE_URL", "http://127.0.0.1:8000").rstrip("/")
KEY = os.environ.get("API_KEY") or ENV.get("API_KEY", "")
DEVICE = os.environ.get("DEVICE_ID") or ENV.get("DEVICE_ID", "8857212f1440")


def call(method, path, data=None, content_type=None, timeout=60):
    headers = {"X-API-Key": KEY}
    if content_type:
        headers["Content-Type"] = content_type
    req = urllib.request.Request(BASE + path, data=data, method=method, headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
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


def first_sha256(path):
    with open(path, "r", encoding="utf-8", errors="replace") as fh:
        m = re.search(r"\b[0-9a-fA-F]{64}\b", fh.read())
    return m.group(0).lower() if m else None


def cmd_publish(args):
    if not KEY:
        sys.exit("API_KEY not found in .env (run this from the solar-backend folder).")
    q = {"version": args.version}
    if args.sha256_file:
        expected = first_sha256(args.sha256_file)
        if not expected:
            sys.exit(f"No 64-hex SHA-256 found in {args.sha256_file}")
        q["expected_sha256"] = expected
        print(f"Expected SHA-256 from {args.sha256_file}: {expected}")
    with open(args.image, "rb") as fh:
        blob = fh.read()
    status, res = call("PUT", "/api/ota/firmware?" + urllib.parse.urlencode(q), blob,
                       "application/octet-stream", timeout=120)
    show(status, res)
    if status != 201:
        sys.exit(1)
    if args.manifest:
        with open(args.manifest, "rb") as fh:
            text = fh.read()
        status, res = call("PUT", f"/api/ota/firmware/{res['firmware_id']}/manifest", text,
                           "application/octet-stream")
        show(status, res)
        if status != 201:
            sys.exit(1)
    print(f"\nfirmware_id = {res['firmware_id']}")


def cmd_list(_args):
    show(*call("GET", "/api/ota/firmware"))


def cmd_send(args):
    if not args.approved:
        sys.exit("Refusing: `send` installs new firmware on the REAL device and reboots it.\n"
                 "Add --approved when you really mean it.")
    show(*call("POST", f"/api/devices/{DEVICE}/ota",
               json.dumps({"firmware_id": args.firmware_id}).encode(), "application/json"))


def cmd_status(args):
    last = None
    while True:
        status, res = call("GET", f"/api/ota/jobs/{args.job_id}")
        if status != 200:
            show(status, res)
            return
        brief = (res["status"], res["failure_reason"])
        if brief != last:
            print(time.strftime("%H:%M:%S"), res["status"], res["failure_reason"] or "")
            last = brief
        if not args.watch or res["status"] in ("CONFIRMED", "FAILED", "PUBLISH_FAILED"):
            break
        time.sleep(3)
    print(json.dumps(res, indent=2))


def cmd_jobs(_args):
    show(*call("GET", f"/api/devices/{DEVICE}/ota"))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("publish"); p.add_argument("image"); p.add_argument("--version", required=True)
    p.add_argument("--manifest"); p.add_argument("--sha256-file"); p.set_defaults(fn=cmd_publish)
    sub.add_parser("list").set_defaults(fn=cmd_list)
    p = sub.add_parser("send"); p.add_argument("firmware_id"); p.add_argument("--approved", action="store_true")
    p.set_defaults(fn=cmd_send)
    p = sub.add_parser("status"); p.add_argument("job_id"); p.add_argument("--watch", action="store_true")
    p.set_defaults(fn=cmd_status)
    sub.add_parser("jobs").set_defaults(fn=cmd_jobs)
    args = ap.parse_args()
    args.fn(args)


if __name__ == "__main__":
    main()
