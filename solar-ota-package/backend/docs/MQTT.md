# MQTT contract

Source of truth: the ESP32 firmware (`cmd_manager.c`, `mqtt_link.c`). The backend depends only on this contract.
Topic base: `solar/v1/<device_id>/` (`TOPIC_PREFIX`, `DEVICE_ID`).

| Topic | Direction | QoS / retain | Payload |
|---|---|---|---|
| `cmd` | backend -> device | 1 / **never retained** | command JSON |
| `ack` | device -> backend | 1 | `{"command_id","device_id","status":"ACKNOWLEDGED","t_ms"}` |
| `event` | device -> backend | 1 | `{"command_id","device_id","status":"EXECUTED"\|"CONFIRMED"\|"FAILED","t_ms","actual_state"?,"reason"?}` |
| `state` | device -> backend | 1 / retained | JSON (`actual_state`, `desired_state`, `last_command_id`, `last_result`, `boot_count`, `reset_reason`, `uptime_s`, `csq`, `rssi_dbm`); on (re)connect and ~every 30 s |
| `status` | device -> backend | retained, LWT | plain text `online` / `offline` (not JSON) |
| `hb` | device -> backend | not retained | JSON heartbeat (no `device_id`) |

The backend subscribes (QoS 1) to exactly `state`, `status`, `hb`, `ack`, `event` and publishes only to `cmd`.

## Command payload (exactly five fields)
```json
{"command_id":"cmd-8a38da5d","device_id":"8857212f1440","desired_state":"ON","issued_at":1795751472,"expires_at":1795751772}
```
`command_id` 1-39 chars `[A-Za-z0-9._-]`; `desired_state` exactly `ON`/`OFF`; `issued_at`/`expires_at` integer UTC seconds,
`expires_at > issued_at`. The firmware **rejects silently** (serial log only, nothing on MQTT) anything invalid or expired.

## Firmware facts the backend relies on
- Failure details are in `reason`; `actual_state` is absent on `actuator_error` / `actuator_readback_error`.
- `t_ms` is boot-relative milliseconds, not wall-clock; backend receive time is used for ordering and display.
- Retained `state`/`status` deliveries are detected via the MQTT retain flag (`retainAsPublished=false`) and labelled `retained_last_known`.
- Device session mode (clean or persistent) is a firmware build option; the backend is correct under both (see README). The acceptance-test build used a **persistent session, 3600 s**, so EMQX queues `/cmd` for an offline device and delivers it on reconnect, and the firmware rejects it silently if `expires_at` has passed.

## Backend MQTT behaviour
MQTT 5, `MQTT_CLIENT_ID` persistent session (`clean_start=false`, expiry 3600 s), automatic reconnect, resubscribe on every connect,
permanent-refusal handling (bad credentials are not retried in a loop), no publish while disconnected, no republish of unacknowledged commands.
