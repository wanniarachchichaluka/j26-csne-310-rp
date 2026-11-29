# Deployment (Docker on the EC2 instance)

The backend runs as its **own** Compose project in its **own** directory (`~/solar-backend`), next to the
existing EMQX container. It never starts, stops, or modifies EMQX. Use `sudo docker ...` if your user is not in the docker group.

## Services
- `backend`: FastAPI + MQTT client + SQLite. Single worker. Published only on `127.0.0.1:8000`.
- `caddy`: HTTPS reverse proxy on ports 80/443 with automatic Let's Encrypt certificates for `SITE_ADDRESS`.

## First deployment (as performed)
1. Copy the project ZIP to the instance and unpack to `~/solar-backend` (never copy your laptop `.env`, `.venv` or `data/`).
2. Create `.env` on the instance (secrets typed there only): `MQTT_HOST=host.docker.internal`, `MQTT_PASSWORD`, new `API_KEY`,
   strong `DASHBOARD_PASSWORD`, `DEVICE_ID`, `COMMAND_PUBLISH_ENABLED=false`, `DB_PATH=data/solar.db`.
3. `mkdir -p data && sudo chown 10001:10001 data` (container user uid 10001).
4. `sudo docker compose build && sudo docker compose up -d`; verify `curl http://127.0.0.1:8000/api/health`.
5. Database migration: stop the laptop backend, export with the SQLite backup API (`tools`-free one-liner in the runbook), `scp`,
   verify SHA256 + counts, install as `data/solar.db`, use the permanent `MQTT_CLIENT_ID`.
6. HTTPS: create a DuckDNS hostname pointing at the current public IP, set `SITE_ADDRESS` and `COOKIE_SECURE=true` in `.env`,
   `sudo docker compose up -d`.

Security group: allow 80 and 443 (and 1883 for the device); keep **8000 closed**; restrict 22 and 18083 to your own IP if possible.

## Persistence
`./data` (SQLite) and `./caddy/data` (certificates) are bind mounts and survive `down`, `up --build` and instance restarts.
Backup: copy `data/solar.db*` (or use the SQLite backup API). Both services use `restart: unless-stopped`.

## When the EC2 public IP changes (stop/start gives a new IP)
- **Cloud backend: nothing** (it reaches EMQX through `host.docker.internal`).
- **DuckDNS:** update the IP of your hostname on the DuckDNS website (the URL and certificate stay the same).
- **ESP32 firmware:** broker IP (done by the operator), and your MQTTX profile, SSH/scp commands and EMQX dashboard URL.
- An Elastic IP would remove all of this (optional, small monthly cost).

## Operations
`sudo docker compose ps` · `sudo docker compose logs -f backend` · `sudo docker compose logs caddy` ·
update code: replace files, `sudo docker compose up -d --build` · stop: `sudo docker compose down` (data stays).

## Command publishing on the cloud deployment
Production runs with `COMMAND_PUBLISH_ENABLED=true` (enabled 2026-11-29 after the verified OFF/ON test; see HANDOVER.md).
Anyone with the dashboard password can switch the device, so keep a strong passphrase. To make the dashboard read-only again:
set `COMMAND_PUBLISH_ENABLED=false` in the instance `.env`, then `sudo docker compose up -d --no-deps --force-recreate backend`.

## Reboot durability check (optional)
`sudo reboot` keeps the public IP. Afterwards `sudo docker compose ps` should show `solar-backend` and `solar-caddy` up
without any command from you, and the ESP32 reconnects by itself.
