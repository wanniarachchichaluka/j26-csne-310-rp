"""The ESP32 command contract, in one place.

This mirrors what cmd_manager.c (validate_command) expects. It is independent
of MQTT and of the mock actuator/sensor, so replacing the mock hardware with
the real hardware does not change anything here.

Payload (exactly these five fields):
  {"command_id": "cmd-a82f193e", "device_id": "8857212f1440",
   "desired_state": "OFF", "issued_at": 1795363462, "expires_at": 1795363762}

Rules enforced by the firmware (and re-checked here before publishing):
  command_id     1-39 chars from [A-Za-z0-9._-]
  device_id      optional on the device; if present it must equal the device's own ID
  desired_state  exactly "ON" or "OFF"
  issued_at      integer UTC seconds
  expires_at     integer UTC seconds, greater than issued_at
"""
import json
import re
import secrets
import time
from typing import Any, Dict, Optional

VALID_STATES = ("ON", "OFF")
COMMAND_FIELDS = ("command_id", "device_id", "desired_state", "issued_at", "expires_at")

_COMMAND_ID_RE = re.compile(r"^[A-Za-z0-9._-]{1,39}$")

# 2024-01-01 UTC. A backend clock earlier than this is certainly wrong, and the
# device would reject the command as expired or invalid, so refuse early.
_MIN_PLAUSIBLE_EPOCH = 1704067200


def new_command_id() -> str:
    """'cmd-' + 8 random hex chars = 12 characters (firmware limit is 39)."""
    return "cmd-" + secrets.token_hex(4)


def validate_command(cmd: Dict[str, Any]) -> None:
    """Raise ValueError if cmd would not satisfy the firmware's rules."""
    if set(cmd.keys()) != set(COMMAND_FIELDS):
        raise ValueError(f"command must have exactly the fields {COMMAND_FIELDS}")
    command_id = cmd["command_id"]
    if not isinstance(command_id, str) or not _COMMAND_ID_RE.match(command_id):
        raise ValueError("invalid command_id")
    if not isinstance(cmd["device_id"], str) or not cmd["device_id"]:
        raise ValueError("invalid device_id")
    if cmd["desired_state"] not in VALID_STATES:
        raise ValueError("desired_state must be exactly 'ON' or 'OFF'")
    for name in ("issued_at", "expires_at"):
        value = cmd[name]
        if isinstance(value, bool) or not isinstance(value, int) or value <= 0:
            raise ValueError(f"{name} must be a positive integer (UTC seconds)")
    if cmd["issued_at"] < _MIN_PLAUSIBLE_EPOCH:
        raise ValueError("backend clock looks wrong (before 2024); fix the system time")
    if cmd["expires_at"] <= cmd["issued_at"]:
        raise ValueError("expires_at must be greater than issued_at")


def build_command(
    desired_state: str,
    device_id: str,
    validity_seconds: int,
    now: Optional[float] = None,
) -> Dict[str, Any]:
    """Create a new command with a fresh ID and UTC-second timestamps."""
    issued_at = int(time.time() if now is None else now)
    cmd = {
        "command_id": new_command_id(),
        "device_id": device_id,
        "desired_state": desired_state,
        "issued_at": issued_at,
        "expires_at": issued_at + int(validity_seconds),
    }
    validate_command(cmd)
    return cmd


def to_payload(cmd: Dict[str, Any]) -> str:
    """The exact JSON text published to the /cmd topic (compact, no spaces)."""
    return json.dumps(cmd, separators=(",", ":"))
