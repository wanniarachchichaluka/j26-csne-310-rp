# C2 hardening package (2026-12-17) – Component 2 (communication layer)

Adds on top of your 12-Dec OTA base. MQTT topics, payloads and the 4 status names are unchanged. No credentials inside.
1. Command authentication (HMAC per device, replay protection, covers OTA sha256/size/url). Default firmware mode = OFF.
2. Event journal: LOCAL_TRIP / AUTO_RESTORE stored in NVS and delivered after reconnect (at-least-once).
3. Backend: tamper-evident audit log, "Actuation proof" dashboard card, new API: /api/audit, /api/audit/verify, /api/devices/<id>/evidence.
Docs: files/backend/docs/*.md. Compatible with Dineth's C4 diffs (dry-run clean; merged build OK in sandbox).

Tested in the sandbox: backend pytest 32 pass; host C test of the MAC/CRC code; firmware builds (OFF / PERMISSIVE+selftest / ENFORCE) with no new warnings; merged C2+C4 build.
NOT tested: real board, real broker, EC2 deploy, dashboard visually, PowerShell commands.

Layout: files/ (full new/changed files, copy over the project), diffs/ (vs 12-Dec base), BASE_SHA256.txt (check your files first), NEW_SHA256.txt.
Never run erase-flash. Keep the signing key outside the project. Never paste keys/passwords in chat.
