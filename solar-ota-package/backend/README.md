# Solar Disconnect Backend (Phase 1)

REST API + MQTT 5 backend + SQLite + browser dashboard for the ESP32 solar-disconnect
device, integrating with the **existing** AWS EMQX broker and **unchanged** ESP32 firmware.

```
Browser dashboard -> REST API (FastAPI) -> backend -> EMQX -> ESP32
Browser dashboard <- REST API <- backend (SQLite) <- EMQX <- ESP32
```

| Feature | Where |
|---|---|
| MQTT 5 client, persistent session, QoS 1 | `app/mqtt_service.py` |
| Ingest `/state` `/status` `/hb` `/ack` `/event` | `app/mqtt_service.py`, `app/db.py` |
| Command creation + `/cmd` publish (kill-switch protected) | `app/main.py`, `app/commands.py` |
| ACK / EXECUTED / CONFIRMED / FAILED lifecycle (forward-only) | `app/db.py: apply_device_message` |
| REST API | `app/main.py`, [docs/API.md](docs/API.md) |
| Dashboard (login, state, ON/OFF, lifecycle, history, events) | `app/static/` |
| Dummy-device simulator + automated end-to-end check | `tools/sim_device.py`, `tools/e2e_check.py` |
| Docker + HTTPS (Caddy) | `Dockerfile`, `docker-compose.yml`, `Caddyfile`, [docs/DEPLOYMENT.md](docs/DEPLOYMENT.md) |

More: [docs/API.md](docs/API.md) · [docs/MQTT.md](docs/MQTT.md) ·
[docs/DEPLOYMENT.md](docs/DEPLOYMENT.md) · [docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md)

## Cloud deployment
The backend runs in Docker on the EC2 instance next to EMQX, behind Caddy (automatic HTTPS). See
[docs/DEPLOYMENT.md](docs/DEPLOYMENT.md). `COMMAND_PUBLISH_ENABLED` is `false` by default: the dashboard then shows a banner
and the ON/OFF buttons are disabled (intended safety interlock; enabling it is a deliberate operator decision).

## Command stages (never conflated)

1. **REST received / published**: the backend's MQTT client accepted the message (`PUBLISHED`). Not delivery.
2. **Broker PUBACK**: EMQX accepted the publish (`reason_code` 0 = Success; 16 = no matching subscriber; 0x87 = not authorized). Says nothing about the ESP32.
3. **Device**: `ACKNOWLEDGED` -> `EXECUTED` -> `CONFIRMED`, or `FAILED` (with the firmware's `reason`). Only these prove what the device did.

Status only moves forward; `CONFIRMED` and `FAILED` are final and mutually exclusive.
Out-of-order and duplicate messages are handled idempotently. Unknown command IDs,
malformed payloads and mismatched device IDs are kept in `events` only.

## Windows setup (backend on your PC)

Python 3.10+. In PowerShell inside the project folder:

```powershell
python -m venv .venv
.venv\Scripts\Activate.ps1          # if blocked: Set-ExecutionPolicy -Scope Process Bypass
pip install -r requirements.txt
copy .env.example .env               # first time only; when upgrading keep your .env and data\
notepad .env
uvicorn app.main:app --port 8000     # single worker, never --workers N
```

Open **http://127.0.0.1:8000/** for the dashboard. Interactive API docs: `/docs`.

`.env` (secrets go only here, never in chat, Git or ZIPs):

| Setting | Meaning |
|---|---|
| `MQTT_HOST` | **Current EC2 public IP. The single place to change it** (`host.docker.internal` on EC2 in Docker) |
| `MQTT_PASSWORD` | `backend` account password |
| `API_KEY` | key for scripts/curl (`X-API-Key`). Never sent to the browser |
| `DASHBOARD_PASSWORD` | operator password for the browser login (empty = login disabled) |
| `COMMAND_PUBLISH_ENABLED` | safety interlock, default `false` (see below) |
| `COMMAND_VALIDITY_SECONDS` | default 300 (10..86400) |
| `COOKIE_SECURE`, `SESSION_TTL_SECONDS` | `true` only behind HTTPS; session length (default 8 h) |

Upgrading from Step 3: add `DASHBOARD_PASSWORD=` (choose one). Existing database and
`.env` keep working; new columns are added automatically (additive migrations).

### Safety interlock
While `COMMAND_PUBLISH_ENABLED=false`, `POST /commands` returns a 403 preview and
publishes/stores nothing and the dashboard disables ON/OFF. Check
`GET /api/health` -> `commands.target_topic` before enabling.

### One backend per client ID
`MQTT_CLIENT_ID` identifies the backend's persistent session (`MQTT_CLEAN_START=false`,
expiry 3600 s). Two processes with the same ID disconnect each other.

### AWS security group
Backend on your PC: allow TCP 1883 from your PC's public IP only (`/32`). Never open 18083.
Dashboard on EC2: allow TCP 8000 from your own IP only (it is plain HTTP in Phase 1).

## Testing

**Test A - dummy device, fully automated (no real ESP32).** Start a second backend
configured for the dummy device `testdev001` with its own client ID and database, then run the check:

```powershell
$env:DEVICE_ID="testdev001"; $env:COMMAND_PUBLISH_ENABLED="true"
$env:MQTT_CLIENT_ID="solar-backend-testdev001"; $env:MQTT_CLEAN_START="true"
$env:MQTT_SESSION_EXPIRY="0"; $env:DB_PATH="data\test_solar.db"; $env:COMMAND_VALIDITY_SECONDS="10"
uvicorn app.main:app --port 8000
# second window (same folder, venv active):
python tools\e2e_check.py
```
The simulator needs an MQTT user allowed to publish `solar/v1/testdev001/{ack,event,state,status,hb}`
and subscribe `.../cmd`; if the `backend` user cannot, set `SIM_MQTT_USERNAME` /
`SIM_MQTT_PASSWORD` in `.env` to one that can (e.g. the one your MQTTX uses).
While it is running you can also `python tools\sim_device.py` and use the dashboard against `testdev001`.
Afterwards remove the `$env:` variables (`Remove-Item Env:DEVICE_ID` ...) or open a new window.

**Test B - real ESP32** (only with the operator's explicit approval): normal `.env`
(real `DEVICE_ID`, `COMMAND_PUBLISH_ENABLED=true`), dashboard -> Send ON/OFF -> watch the lifecycle.
The `tools/api.py post` helper refuses non-`testdev` devices unless `--real-device-approved` is given.

## ESP32 MQTT session

Persistent vs clean session is a **firmware build option** (`CONFIG_MQTT_LINK_PERSISTENT_SESSION`); the boot
log line `MQTT session: ...` states which one the flashed build uses. The backend works under either.

**Observed on the tested build:** `MQTT session: persistent, expiry=3600 seconds`. In the real-device test a command
published while the ESP32's PPP link was down (broker still showing `online`) was queued by EMQX and delivered about
2 s after the device reconnected; the device acknowledged and executed it. So with this build:

- A command sent to an unreachable device is **queued by the broker and delivered later**, only if the device
  reconnects before `expires_at` (default 300 s). After that the ESP32 rejects it silently (nothing on MQTT), which is why
  every command carries an expiry.
- The broker keeps the retained status `online` until the keepalive times out (60 s keepalive, up to ~90 s), so
  `ONLINE` is a broker-level fact, not proof of reachability. The dashboard shows "ONLINE? no heartbeat" when the last heartbeat is older than 100 s.
- Only the device's own ACK/EXECUTED/CONFIRMED/FAILED proves what happened. With a *clean-session* build the same command would instead be lost
  (broker PUBACK reason 16 usually shows it).

## No automatic republish
Commands are published from one place (the POST handler). paho re-sends unacknowledged QoS 1
messages after a reconnect and queues publishes made while disconnected (both reproduced against
a real broker), so the backend refuses to publish while disconnected and calls `drop_out_messages()`
on disconnect and before every reconnect. A command with no PUBACK when the link dropped is
**dropped, never resent**; its row keeps `puback_at` empty with a reason, delivery is UNKNOWN.

## Database (SQLite, `data/solar.db`)

| Table | Contents |
|---|---|
| `commands` | one row per command: exact payload, status, `created_at`, `published_at`, `puback_at/reason/code`, device stage times (Step 4) |
| `device_state` | latest `/state` with `retained` flag |
| `device_link` | latest `/status` and `/hb` |
| `events` | append-only `ack`, `event`, `status` messages |

Command `status` only moves forward: `CREATED` -> `PUBLISHED` or `PUBLISH_FAILED`
(device statuses from Step 4). A late PUBACK never overwrites a later status.
Migrations are additive only.

## Known limitations (Phase 2 items)

- Rejected commands publish nothing over MQTT (firmware logs to serial only): silence cannot
  distinguish rejection, loss or an offline device. The dashboard labels a command that expired with no
  response as such (view only; stored status unchanged).
- `ONLINE` is broker-level and can lag a dead link by up to ~90 s (see ESP32 MQTT session).
- `/state` is published on connect and every ~30 s only; the dashboard also uses the device's own
  EXECUTED/CONFIRMED/FAILED `actual_state` to show results sooner.
- Retained `/state` carries no wall-clock time; it is shown as "last known (retained)".
- No retries, reconciliation, exactly-once semantics, TLS/mTLS, multi-device or user management.
- Dashboard login is a single shared operator password over plain HTTP (restrict by security group / use a tunnel).
- Time: `issued_at`/`expires_at` use the backend host clock; keep it accurate.

See [docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md).
