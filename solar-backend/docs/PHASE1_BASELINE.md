# Phase 1 baseline (completed 2026-11-27)

Browser -> REST -> backend -> EMQX -> ESP32 -> EMQX -> backend -> REST -> browser, working end to end
against the existing AWS EMQX broker and the unmodified ESP32 firmware (mock actuator and sensor).

## Delivered
FastAPI REST API, MQTT 5 client (persistent session, QoS 1), SQLite persistence (commands, device state,
events, device link; additive migrations), device ACK/EXECUTED/CONFIRMED/FAILED lifecycle (forward-only,
idempotent), device/state/events/command/history endpoints, browser dashboard with cookie login, OFF
confirmation and lifecycle tracker, Dockerfile + Compose, documentation, dummy-device simulator and an
automated end-to-end check.

## Acceptance evidence
| Test | Result |
|---|---|
| Local automated check (Mosquitto, simulated device) | 40/40 |
| Same check against the real EMQX with dummy device `testdev001` (user's PC) | 40/40, dashboard lifecycle verified |
| Real ESP32 `8857212f1440`, command `cmd-871427a2` OFF | ACK, EXECUTED, CONFIRMED; actual state OFF |
| Real ESP32, command `cmd-b64d48c6` OFF | ACK, EXECUTED, CONFIRMED; actual state OFF |
| Real ESP32, command `cmd-f18d6679` ON | ACK, EXECUTED, CONFIRMED; actual state ON |
Backend log and ESP32 serial log agree on payloads, timing and results. Only the mock actuator was
involved. Broker PUBACK was `Success` for every command; device stages came only from device messages.

## Cloud deployment (completed 2026-11-29)
Backend, REST API, dashboard and SQLite now run on the same AWS EC2 instance as EMQX, as a separate Compose
project (`backend` + `caddy`); the laptop is no longer needed.
- Image built and started on EC2; `MQTT_HOST=host.docker.internal`; `COMMAND_PUBLISH_ENABLED=false` throughout deployment and testing.
- Production `solar.db` migrated from the laptop (SQLite backup API, SHA256 and row counts verified: 3 commands, all CONFIRMED).
- Persistence: database survives container restart and `down`/`up` (probe test); `./data` and `./caddy/data` are bind mounts.
- EMQX container never stopped, restarted or modified by the deployment.
- Public HTTPS through Caddy with a Let's Encrypt certificate for a DuckDNS hostname; backend port 8000 is not public.
- Acceptance: public HTTPS dashboard shows the real ESP32 ONLINE with live `/state` (~30 s) and heartbeat (~30 s)
  updates, served entirely from EC2. No real ESP32 command was sent during deployment.
- Not observed: `solar-backend` autostart after an instance reboot (EMQX's autostart was observed); optional phone-on-mobile-data check.
- Operational note: the public IP changes on instance stop/start; update DuckDNS and the ESP32 firmware (nothing on the server).

## Observed behaviour worth knowing (inputs to Phase 2)
- With the persistent device session, `cmd-871427a2` was published while the ESP32's PPP link was down
  (cellular recovery), accepted by the broker, and delivered ~2 s later on reconnect. Dashboard "ONLINE" is
  broker-level only and lagged the outage; a no-recent-heartbeat warning was added.
- `/state` is published every ~30 s; the dashboard uses the device's own EXECUTED/CONFIRMED `actual_state`
  to show results sooner.

## Not verified / known limitations
- Backend autostart after an instance reboot (`restart: unless-stopped`) was not observed for the backend container itself (EMQX's was).
- Rejected commands are silent on MQTT; queued-then-late delivery relies on `expires_at` only.
- No TLS/mTLS, multi-user auth, multi-device, retries, reconciliation or exactly-once semantics; dashboard is plain HTTP.
- Real hardware (GPIO/ADC) not exercised.

## Phase 2 candidates
MQTT 5 Message Expiry Interval matching `expires_at`; presence from heartbeat + LWT with explicit timeouts;
retry/reconciliation policy for commands with no ACK; deduplication guarantees; TLS and stronger auth;
multi-device; Docker deployment validation on EC2.

## Cloud deployment (completed 2026-11-29)
The backend, REST API, dashboard and SQLite database run in Docker on the same AWS EC2 instance as EMQX, as a separate
Compose project (`backend` + `caddy`); the laptop is not needed.

| Item | Result |
|---|---|
| Image build and run on EC2 | OK; container healthy; MQTT connected through `host.docker.internal:1883` (single `MQTT_HOST` setting) |
| EMQX container | Never stopped or modified by the deployment |
| Persistence | SQLite in bind-mounted `./data`; survived restart and full `down`/`up` |
| Database migration | Laptop `solar.db` exported with the SQLite backup API; SHA256 and row counts matched; 3 real commands intact |
| HTTPS | Caddy + Let's Encrypt certificate for a DuckDNS hostname; port 8000 never public |
| Live data | Heartbeat and state every ~30 s received and shown from the cloud; sustained for 54+ minutes |
| Safety | `COMMAND_PUBLISH_ENABLED=false` throughout; no command sent during deployment |

Operational notes: public IP changes on stop/start (update DuckDNS and the ESP32 firmware; nothing on the server);
the `backend` MQTT user should have a strong password; SSH (22) and the EMQX dashboard (18083) are best restricted to the operator's IP.

## Final verification: cloud commands (2026-11-29, production EC2, real ESP32, mock actuator)
`COMMAND_PUBLISH_ENABLED=true` set on the instance (backup of `.env`, compose file and database made first; only the
`backend` container recreated; EMQX start time unchanged; five SUBACKs OK, session_present=True).
| Command | Result (production SQLite) |
|---|---|
| `cmd-887218be` OFF from the public HTTPS dashboard | PUBACK Success (code 0), ACKNOWLEDGED, EXECUTED, CONFIRMED, actual OFF |
| `cmd-4fa05136` ON | PUBACK Success (code 0), ACKNOWLEDGED, EXECUTED, CONFIRMED, actual ON |
ESP32 serial log shows receipt, validation, ACK, mock execution, 5/5 sensor matches, NVS save and CONFIRMED event for each.
Database: integrity ok, 5 commands, 43 events. HB and STATE kept arriving every ~30 s. Port 8000 listens on 127.0.0.1 only; HTTPS 200.
Observation: the device published EXECUTED twice for `cmd-887218be`; the backend recorded the second as a duplicate (no state change).
Hardware: mock actuator and sensor only; no physical relay/SSR was operated.
Not verified: external-network test of port 8000, laptop backend stopped (not checked by script), API-key-not-in-JS check
(the check script could not read the key; the API key is never sent to the browser by design), MQTT password rotation, reboot autostart.
