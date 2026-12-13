# Firmware update (OTA) - one end-to-end test, step by step

Goal: from the cloud, deliver `native_ota_study.bin` + `example_v65.desc.txt` (Component 3's sample) to the
ESP32 over cellular, have the device download it, verify it and switch to it, and see every stage in the
backend. Switching/mains: not involved (no sensors/SSR attached for this test).

Honest status: none of this has run on your hardware yet. The firmware compiled; the backend was tested in a
sandbox. Expect to read logs and report back once.

Where each command runs: **[PS-IDF]** = ESP-IDF v6.1 PowerShell on your laptop, project folder.
**[PS]** = normal PowerShell on your laptop. **[EC2]** = SSH session on the instance.

## 0. Authorization (needed before step 6)
Sending the OTA command makes the real device download, install and reboot. Do step 6 only when you have
decided to. Reply to me with "authorized: one OTA update" if you want me to treat it as approved; the CLI also
refuses to send without `--approved`.

## 1. Laptop: put the new files in your project  [PS]
Copy the delivered `firmware` folder contents over your project (keep your own `sdkconfig`, `build`, `.git`):
`components\ota_manager\`, `components\cmd_manager\`, `main\`, `partitions.csv`, `CMakeLists.txt`,
`tools\ota_enable_config.py`, `docs\`.

Check the broker address first: it must be your CURRENT EC2 public IP (it changes on every stop/start).
Menuconfig -> "MQTT link" -> broker URI.

## 2. Laptop: switch sdkconfig to the OTA layout  [PS-IDF]
```
cd C:\Users\user\Desktop\temp\esp32_ppp_cellular
python tools\ota_enable_config.py
idf.py reconfigure
idf.py build
```
Expected: `Project build complete`, app about 0xCF5C0 bytes, "Smallest app partition is 0x1b0000".
(Your original sdkconfig is saved as `sdkconfig.before-ota`.)

## 3. EC2: deploy the backend update  [EC2]
Upload the delivered `backend` folder (replace `app`, `tools`, `docs`, `Caddyfile`, `.env.example`; keep `.env`
and `data`). Add to `.env` (optional, defaults are fine): `OTA_VALIDITY_SECONDS=900`.
```
cd ~/solar-backend
sudo docker compose up -d --build
sudo docker compose exec caddy caddy reload --config /etc/caddy/Caddyfile
sudo docker compose logs --tail 20 backend
curl -sv https://solarguard.duckdns.org/api/health 2>&1 | grep -i -E "issuer|HTTP/"
```
Expected: backend starts, health 200, issuer contains "Let's Encrypt". If the issuer is something else
(e.g. ZeroSSL), tell me, and in menuconfig choose the certificate-bundle option instead of pinned roots.
This does not touch the EMQX container.

## 4. Laptop: one-time USB flash  [PS-IDF]
The partition table and bootloader change, so this one needs USB. Nvs is kept (same offset/size).
```
idf.py -p COM5 flash monitor
```
(use your COM port). Expected in the log: normal boot, `OTA: Running image: version=1.0.0 slot=ota_0`,
PPP up, MQTT connected, and in `/state` (browser: `https://solarguard.duckdns.org/api/devices/8857212f1440/state`,
logged in) the fields `"fw":"1.0.0","ota":"idle"`. If `OTA: No OTA partitions` appears, the new table was not
flashed.

## 5. EC2: publish the two files to the cloud  [PS then EC2]
From your laptop (adjust key and paths):
```
[PS]  scp -i C:\path\your-key.pem "D:\j26-csne-310-rp\Dineth sample firmware update code\binary\binary\native_ota_study.bin" "D:\j26-csne-310-rp\Dineth sample firmware update code\binary\binary\example_v65.desc.txt" "D:\j26-csne-310-rp\Dineth sample firmware update code\binary\binary\native_ota_study.sha256.txt" ubuntu@<EC2-IP>:~/
```
On EC2:
```
cd ~/solar-backend
python3 tools/ota_cli.py publish ~/native_ota_study.bin --version v65 --manifest ~/example_v65.desc.txt --sha256-file ~/native_ota_study.sha256.txt
```
Expected: `HTTP 201`, `firmware_id = fw-xxxxxxxxxxxx`, and "Expected SHA-256 from ..." matching (a mismatch
means the file was damaged in transfer: HTTP 422). Note the `image_version` / `image_project` it prints.
If `--version` should be something other than `v65`, use Component 3's label.

## 6. EC2: send the update (only when authorized)  [EC2]
Keep the laptop serial monitor open (step 4). Then:
```
python3 tools/ota_cli.py send fw-xxxxxxxxxxxx --approved
python3 tools/ota_cli.py status ota-xxxxxxxx --watch
```
Expected serial log (about 1 to 3 minutes on cellular):
```
OTA: OTA COMMAND VALIDATED ... Target: ota_1
OTA: ACK queued ... ACKNOWLEDGED
OTA: Manifest: <n> bytes, SHA-256 ...
OTA: Downloading 856064 bytes into ota_1 ...
OTA: Download 10% ... 100%
OTA: SHA-256 verified: ...
OTA: No verification hook installed: image accepted on SHA-256 + ESP-IDF image checks only
OTA: Boot slot switched to ota_1. Rebooting ...
```
Backend `status --watch`: PUBLISHED -> ACKNOWLEDGED -> EXECUTED.

## 7. What happens after the reboot (depends on the sample app, which I have not seen)
| What you see | Meaning | Do |
|---|---|---|
| Boot log shows his app's project name / version | the update worked | that is the success point for delivery |
| His app runs, nothing on MQTT | expected: it is not our firmware | power-cycle the ESP32: if his app never marked itself valid, the bootloader rolls back to ours; our firmware then reports `FAILED rolled_back` (backend: FAILED, reason rolled_back) |
| His app marks itself valid and our firmware never returns | rollback is not triggered | reflash ours: `idf.py -p COM5 flash` |
| Reboot loop of his app | it crashes before validation | it rolls back by itself after a few resets |

Acceptance for "delivery from cloud to ESP32 works": EXECUTED in the backend, plus the new image's name in the
serial boot log, plus `ota_jobs` rows (`status` EXECUTED or later).

## 8. Optional but recommended: prove the full round trip with your OWN firmware (CONFIRMED path)
His sample can't send `CONFIRMED`, so this is the only way to see CONFIRMED and the health check work.
```
[PS-IDF]  idf.py -DPROJECT_VER=1.0.1 build
[PS]      scp -i C:\path\your-key.pem C:\Users\user\Desktop\temp\esp32_ppp_cellular\build\esp32_ppp_cellular.bin ubuntu@<EC2-IP>:~/ours_101.bin
[EC2]     python3 tools/ota_cli.py publish ~/ours_101.bin --version 1.0.1
[EC2]     python3 tools/ota_cli.py send fw-xxxx --approved      (needs its own authorization)
[EC2]     python3 tools/ota_cli.py status ota-xxxx --watch
```
Expected: ACKNOWLEDGED -> EXECUTED -> (reboot, about 40 s) -> CONFIRMED, `/state` shows `"fw":"1.0.1"`, serial shows
`New image marked VALID`. Build 1.0.1 only once flashed 1.0.0 has the OTA code (step 4).

## 9. Send me
The serial log from the `send` to the end, the `status` output, and `python3 tools/ota_cli.py jobs`. Passwords
and the API key must not be pasted (they are not printed by these tools).

## Warnings
- The ESP32 interrupts any load during an update; with the sensors/SSR connected, do this only in a safe,
  supervised setup, and do not send switching commands during the update.
- The EC2 IP is not an Elastic IP: after a stop/start update DuckDNS and the firmware broker URI.
