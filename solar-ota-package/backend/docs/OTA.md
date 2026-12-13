# Firmware update (OTA) delivery - backend

**Status of this document:** the backend part was tested in a sandbox with a fake MQTT publisher
(upload, SHA-256 check, signed URL, HTTP Range, expiry, job lifecycle). It has NOT yet been run on
your EC2 instance, and the end-to-end path with a real ESP32 has NOT been run.

## Architecture
```
operator --(ssh, tools/ota_cli.py)--> backend  data/firmware/<fw-id>.bin (+ .manifest)
backend  --MQTT /cmd {"type":"OTA", url, size, sha256, version}-->  ESP32
ESP32    --HTTPS GET signed URL (Caddy, Let's Encrypt)-->            backend
ESP32    --/ack ACKNOWLEDGED, /event EXECUTED | CONFIRMED | FAILED--> backend (table ota_jobs)
```
No new MQTT topic and no new status name. The OTA command uses `/cmd` with `"type":"OTA"`; the
ESP32 firmware routes it to its OTA manager. Older firmware rejects it harmlessly.

Why not S3 first: the device only needs a URL, a size and a SHA-256. Serving from the backend adds
no AWS account, IAM role or credentials, and uses the TLS certificate you already have. To move to S3
later, change `build_download_url()` in `app/ota.py` to return a pre-signed S3 URL; nothing on the
device changes.

## Message published on /cmd (about 460 bytes; device limit 1024)
```json
{"type":"OTA","command_id":"ota-1a2b3c4d","device_id":"8857212f1440","issued_at":1796799021,
 "expires_at":1796799921,"version":"v65","size":856064,"sha256":"<64 hex>",
 "url":"https://<site>/ota/dl/ota-1a2b3c4d/image?e=<expiry>&s=<sig>",
 "manifest_url":"https://<site>/ota/dl/ota-1a2b3c4d/manifest?e=<expiry>&s=<sig>"}
```
`manifest_url` is present only if a descriptor file was uploaded with the image; it is delivered
to the device unchanged.

## Lifecycle (same status names as switching commands)
| Status | Meaning |
|---|---|
| PUBLISHED | backend handed the message to MQTT (says nothing about the device) |
| ACKNOWLEDGED | device validated the command and accepted the update |
| EXECUTED | image downloaded, size + SHA-256 + ESP-IDF image checks passed, boot slot switched, device rebooting |
| CONFIRMED | the NEW image booted, connected to MQTT and was marked valid (sent by the new image) |
| FAILED + reason | any failure, including `rolled_back` |

## REST API (X-API-Key or dashboard session)
| Method / path | Purpose |
|---|---|
| `PUT /api/ota/firmware?version=V[&expected_sha256=H]` | raw body = .bin; returns `firmware_id` (`fw-` + 12 hex of SHA-256) |
| `PUT /api/ota/firmware/{id}/manifest` | raw body = descriptor text (max 2048 bytes) |
| `GET /api/ota/firmware` | list stored images |
| `POST /api/devices/{device_id}/ota` `{"firmware_id":...}` | create and publish the OTA command (403 preview if `COMMAND_PUBLISH_ENABLED=false`; 409 if a job is in flight) |
| `GET /api/ota/jobs/{command_id}` / `GET /api/devices/{id}/ota` | job status |
| `GET /ota/dl/{command_id}/{image|manifest}?e=&s=` | device download (no API key; HMAC-signed, expiring, per job) |

The signing key is derived from `API_KEY` and `DASHBOARD_PASSWORD`. Changing either invalidates
outstanding download links.

## Deploy (EC2, does not touch EMQX)
```
cd ~/solar-backend
sudo docker compose up -d --build            # rebuilds/restarts the backend container only
sudo docker compose exec caddy caddy reload --config /etc/caddy/Caddyfile
```
The Caddyfile change only stops compression on `/ota/dl/*` so Content-Length is exact.

## Limits (honest list)
- Download is a single streaming request: if the cellular link drops mid-download the device reports
  FAILED and the operator resends. Resume / retry is Phase 2.
- Integrity is SHA-256 delivered over MQTT, which is plain TCP today. It protects against corruption,
  not against an attacker who can alter MQTT. Authenticity needs the signature check (Component 3's
  hook) and MQTT TLS (Phase 2).
- One OTA job in flight per device (409 otherwise). Backend is single-worker.
