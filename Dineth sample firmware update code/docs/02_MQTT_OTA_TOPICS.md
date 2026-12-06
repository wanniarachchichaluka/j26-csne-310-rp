# 02 MQTT topics for over-the-air updates (proposed contract v1.1)

Same rules as contract v1.0: prefix `solar/v1/<device_id>/`, QoS 1, MQTT 5.0. Existing topics and payloads unchanged.

| Topic suffix | Direction | Retained | Purpose |
|---|---|---|---|
| `ota/cmd` | cloud -> device | No | "Check for an update now" |
| `ota/result` | device -> cloud | No | Final outcome of one update attempt |
| `state` (existing) | device -> cloud | Yes | Three added fields: `fw_version`, `fw_floor`, `fw_seq_floor` |

## ota/cmd
```json
{ "request_id": "ota-0001", "action": "check" }
```
- `request_id`: 1-39 characters, same character rules as `command_id`.
- `action`: only `check`.
- The message carries **no trust and no URL**. The board always downloads from the URL built into its firmware
  and accepts only a description signed with both Component 4 keys. A fake trigger can only make it check.

## ota/result
```json
{
  "request_id": "ota-0001",
  "device_id": "8857212f1440",
  "running": 65,
  "offered": 66,
  "seq": 13,
  "outcome": "CONFIRMED",
  "reason": "NONE",
  "cause": "",
  "selftest": "PASS",
  "selftest_ms": 610,
  "floor": 66,
  "boots": 41,
  "t_ms": 123456
}
```
| `outcome` | Meaning |
|---|---|
| `CONFIRMED` | new image installed, self-test passed, kept |
| `ROLLBACK` | new image failed (`reason`: SELFTEST, TIMEOUT, RESTART with `cause` CRASH / WATCHDOG / ...); board back on the previous image |
| `INTERRUPTED` | power loss during the first boot; one retry allowed |
| `UPDATE_REFUSED` | nothing installed; `reason`: SIG, WRONG_TARGET, DOWNGRADE, BELOW_FLOOR, FAILED_BEFORE, SAME_VERSION, EXPIRED, SEQ_OLD, SIZE_MISMATCH, TOO_BIG, CURTAILED, ... |
| `UPDATE_FAILED` | download problem; `reason`: NO_DESC, NO_DATA, DEADLINE, INCOMPLETE, ... |
| `IMAGE_REJECTED` | downloaded but rejected: HASH_MISMATCH, VALIDATION, MISMATCH |

A `ROLLBACK` is reported by the previous image after it restarts, so `running` is the old version.
These outcome and reason names are the ones the Component 4 bench already measures (`C4EVT` events).
