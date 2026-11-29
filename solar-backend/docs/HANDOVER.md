# Handover (Phase 1 final)

## Architecture
Browser -> HTTPS (Caddy, Let's Encrypt, DuckDNS name) -> FastAPI backend (127.0.0.1:8000) -> EMQX (same EC2 host, via
`host.docker.internal:1883`) -> ESP32 -> EMQX -> backend -> SQLite -> dashboard. Compose project `solar-backend` (services
`backend`, `caddy`) is separate from the existing EMQX container, which is never managed by this project.
Backend MQTT client id `solar-backend-8857212f1440` (persistent session); database `data/solar.db`. Device id `8857212f1440`.

## Dashboard login and use
Open the HTTPS URL, log in with `DASHBOARD_PASSWORD` (session cookie, HttpOnly, Secure). **Send ON** sends immediately; **Send OFF**
asks for confirmation. A command is a request valid for 300 s. The lifecycle panel shows Requested, Published, Broker accepted
(PUBACK), Device ACK, Device executed, Device confirmed. Only CONFIRMED/FAILED are final results; PUBACK alone is not success.
Actual state comes from the device (/state about every 30 s, or the command's EXECUTED/CONFIRMED report).

## Daily operations (on EC2, in ~/solar-backend)
- Health: `sudo docker compose ps`; `curl -s http://127.0.0.1:8000/api/health` (or the health path in docs/API.md)
- Logs: `sudo docker compose logs -f backend`, `sudo docker compose logs caddy`
- Restart backend only: `sudo docker compose up -d --no-deps --force-recreate backend`
- Never run anything that stops or recreates the `emqx` container as part of backend work.
- Update code: replace files, `sudo docker compose up -d --build backend`.

## Back up the database
    sudo docker exec solar-backend python -c "import sqlite3;s=sqlite3.connect('file:data/solar.db?mode=ro',uri=True);d=sqlite3.connect('data/backup-$(date +%Y%m%d).db');s.backup(d)"
Copy the backup off the instance (`scp`). Do not copy `solar.db` while writing without the backup API. Keep backups out of Git and ZIPs.

## EC2 public IP change (no Elastic IP is configured)
Stop/start of the instance changes the public IP. Nothing changes on the server (the backend uses `host.docker.internal`).
Update: the DuckDNS record (so the HTTPS URL works), the ESP32 firmware broker IP, MQTTX, ssh/scp, and the EMQX dashboard URL.
Caddy renews/keeps its certificate for the DuckDNS name; port 80/443 must stay open in the security group.

## Separate laptop development backend
Never reuse the production client id or database: a second client with the same id disconnects the cloud backend.
In the laptop `.env` set `MQTT_CLIENT_ID=solar-backend-laptop-dev`, `DB_PATH=data/dev.db`, `COMMAND_PUBLISH_ENABLED=false`
(unless intentionally testing; prefer the simulator `tools/sim_device.py` with a test device id).

## Security status
- Done: HTTPS, dashboard password and signed cookie, API key only server-side, port 8000 local only, strong dashboard passphrase.
- Remaining: EMQX `backend` user password is weak and should be rotated (EMQX dashboard -> new password -> update `MQTT_PASSWORD` in
  the instance `.env` -> recreate backend -> check five SUBACKs). Restrict security-group ports 22 and 18083 to your IP.
  MQTT (1883) is plain text; TLS is Phase 2.
