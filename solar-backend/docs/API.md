# REST API

Base URL `http://<host>:8000`. Interactive docs at `/docs`. JSON everywhere.

**Authentication.** Every endpoint except `/api/health`, `/api/auth/*` and `/` requires either
the `X-API-Key: <API_KEY>` header (scripts) or the HttpOnly session cookie from `POST /api/auth/login`
(the dashboard; the API key itself is never sent to a browser). Missing/wrong -> `401`; server without
`API_KEY` -> `503` (fails closed).

Times are UNIX seconds (UTC) from the backend clock, with `*_iso` variants.

## Auth
| Method & path | Notes |
|---|---|
| `POST /api/auth/login` `{"password":"..."}` | 200 sets cookie (HttpOnly, SameSite=Strict); 401 wrong; 429 after 5 failures in 5 min; 503 if `DASHBOARD_PASSWORD` unset |
| `POST /api/auth/logout` | clears cookie |
| `GET /api/auth/session` | `{authenticated, login_enabled}` (public) |

## Health (public)
`GET /api/health` -> `status` (`ok`/`degraded`), `database`, `mqtt` (`connected|disconnected|disabled|not_configured`),
`mqtt_subscriptions`, `device_id`, `commands: {publish_enabled, target_topic, validity_seconds}`.

## Devices
- `GET /api/devices` -> `{devices:[{device_id}]}` (Phase 1: one device).
- `GET /api/devices/{id}` -> identity, `topics`, `commands`, plus everything in `/state`.
- `GET /api/devices/{id}/state` ->
  - `state_freshness`: `no_data` | `retained_last_known` | `live` | `stale` (live older than `STATE_STALE_SECONDS`)
  - `reported_actual_state`: `{value, source: "state"|"command_event", at, command_id}`; the newer of the last `/state`
    and the last device-reported result (`/state` only arrives every ~30 s)
  - `state`: parsed last `/state` (nullable fields, `payload` = original JSON)
  - `link`: `mqtt_status` (`online`/`offline`/null; broker-level only), `last_heartbeat`
- `GET /api/devices/{id}/events?limit=50&type=ack` -> recent received messages (`ack`, `event`, `status`, `*_invalid`), newest first. `limit` 1..200.
- Unknown device -> `404`.

## Commands
### `POST /api/devices/{id}/commands`
Body: `{"desired_state":"ON"}` or `"OFF"` exactly (anything else, extra fields -> `422`). The backend generates
`command_id` (`cmd-` + 8 hex) and `issued_at`/`expires_at`.

| Status | Meaning |
|---|---|
| `202` | accepted and published; **not** delivery. Body is the command view |
| `403` | `COMMAND_PUBLISH_ENABLED=false`: preview only, nothing published or stored |
| `503` | MQTT not connected; nothing published (row stored as `PUBLISH_FAILED`) |
| `502` | broker refused the publish (e.g. 0x87) |

### `GET /api/commands/{command_id}`  /  `GET /api/devices/{id}/commands?limit=50`
Command view (history is newest first, `limit` 1..200):
```json
{
  "command_id": "cmd-8a38da5d", "device_id": "...", "desired_state": "ON",
  "issued_at": 1795751472, "expires_at": 1795751772,
  "status": "CONFIRMED",
  "failure_reason": null, "actual_state": "ON",
  "expiry": null,
  "stages": {
    "rest_request_received": {"received": true, "at": 0, "at_iso": ""},
    "mqtt_publish_handed_off": {"received": true},
    "broker_puback": {"received": true, "reason": "Success", "reason_code": 0},
    "device_ack": {}, "device_executed": {}, "device_confirmed": {}, "device_failed": {}
  },
  "payload": {"command_id": "...", "device_id": "...", "desired_state": "ON", "issued_at": 0, "expires_at": 0},
  "warnings": []
}
```
`status`: `CREATED, PUBLISHED, PUBLISH_FAILED, ACKNOWLEDGED, EXECUTED, CONFIRMED, FAILED`.
`failure_reason` = backend reason for `PUBLISH_FAILED`, or the device's `reason` for `FAILED`
(`actuator_error`, `actuator_readback_error`, `sensor_mismatch`, `persistence_error`).
`expiry` (view only, status unchanged) is `no_device_response_by_expiry` or `no_final_result_by_expiry` once
`expires_at` has passed without a final result.

## Examples
```powershell
python tools\api.py health ; python tools\api.py state ; python tools\api.py get cmd-xxxxxxxx
curl -H "X-API-Key: $KEY" http://127.0.0.1:8000/api/devices/8857212f1440/commands?limit=10
```
