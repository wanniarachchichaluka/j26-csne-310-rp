# Firmware update (OTA) - ESP32 side and hand-over to Component 3

## Verification status (read first)
| Item | Status |
|---|---|
| Code compiles on ESP-IDF v6.1.1 with your real sdkconfig + OTA layout, 0 warnings from the new code | DONE (sandbox build) |
| Backend delivery (upload, signed URL, Range, expiry, lifecycle) | tested in sandbox with a fake publisher |
| ota_manager running on a real ESP32 (download, hash check, slot switch, reboot, health check, rollback) | **NOT YET RUN** |
| Download over HTTPS from your Caddy site through the SIM A7670C | **NOT YET RUN** |
| Friend's `native_ota_study.bin` / `example_v65.desc.txt` content and boot behaviour | **NOT SEEN** (only file names and sizes were provided) |

## What was added (nothing removed)
- `components/ota_manager/` - new. Handles the OTA command, streaming download with SHA-256, ESP-IDF image
  validation, slot switch, reboot, post-boot health check, rollback reporting.
- `partitions.csv` - 4 MB flash, `ota_0` + `ota_1` (1728 KB each). `nvs` keeps its old offset/size, so the saved
  boot count, OFF intent, trip latch survive the one-time USB flash.
- `cmd_manager.c` - 6 lines: OTA messages on `/cmd` are offered to `ota_manager` first.
- `main/esp32_ppp_cellular.c` - calls `ota_manager_init()` after the safety manager, and adds `fw`, `ota`,
  `ota_pct` to the retained `/state`.
- Root `CMakeLists.txt` - `PROJECT_VER` (default `1.0.0`); override with `idf.py -DPROJECT_VER=1.0.1 build`.
- Actuator, sensors, edge node, safety manager, state store, net, mqtt_link: **unchanged**.

## Flow
1. `/cmd` OTA message -> parse, check device id, trusted time, not expired, https URL, size fits the slot.
2. `ACKNOWLEDGED`. Optional manifest downloaded (<= 2 KB) and kept in RAM.
3. Image streamed to the inactive slot; SHA-256 computed on the fly; exact size required.
4. `esp_ota_end()` image validation; SHA-256 compared with the cloud value; app descriptor read.
5. Verification hook (below). Then an NVS record `{command_id, target slot, old/new version}` is saved,
   the boot slot is switched, `EXECUTED` is published, the device reboots after 3 s.
6. New image: `ota_manager_init()` sees the record. It waits for MQTT (max `OTA_HEALTH_TIMEOUT_S`, 180 s),
   marks itself valid, publishes `CONFIRMED`, clears the record. If MQTT never connects it rolls back.
7. If the old image boots again (crash, power cycle before validation, rollback) it publishes
   `FAILED reason=rolled_back`.

Failure reasons include: `no_ota_partition_...`, `image_too_large`, `command_expired`, `time_untrusted`,
`http_open_failed:*`, `http_status_*`, `size_mismatch:*`, `connection_closed_at_*`, `download_timeout`,
`image_invalid:*`, `sha256_mismatch`, `verify_hook_rejected:*`, `manifest_download_failed`, `ota_busy`.

## Hand-over point for Component 3
```c
#include "ota_manager.h"
static esp_err_t my_check(const esp_partition_t *part, const esp_app_desc_t *desc,
                          const char *manifest, size_t manifest_len,
                          char *reason, size_t reason_len)
{
    /* verify signature / version policy; on rejection: snprintf(reason, reason_len, "bad_signature"); */
    return ESP_OK;
}
/* once, before the first OTA can arrive (e.g. right after ota_manager_init()): */
ota_manager_set_verify_hook(my_check);
```
The hook runs after download + SHA-256 + image validation and before the boot slot is switched. `manifest`
is the descriptor text exactly as uploaded (`example_v65.desc.txt`); NULL if none. Without a hook the
image is accepted on SHA-256 + ESP-IDF image checks only, and the log says so.
A registration function is used on purpose: a weak default function can be silently skipped by the linker.

## Safety notes for the combined system
- Reboot at any moment is safe by design (SSR LOW at boot, persisted OFF intent, trip latch). During an update
  the load is interrupted for about 10 s (reboot + 7 s sensor calibration) unless an OFF intent is active.
- Do not send switching commands while an update is running (about 1 minute); flash writes briefly stall the
  measurement task.
- Rollback: a new image that crashes or resets before it is marked valid is replaced by the previous one by the
  bootloader. A new image that is NOT this firmware and never calls `esp_ota_mark_app_valid_cancel_rollback()`
  also rolls back on the next reset. If it marks itself valid, only a USB reflash brings this firmware back.

## Kconfig (menuconfig -> "OTA firmware update")
`OTA_ENABLED` y, `OTA_ALLOW_HTTP` n, `OTA_TLS_TRUST` = pinned Let's Encrypt roots (ISRG X1 + X2; choose the
certificate bundle instead if your site is not issued by Let's Encrypt), `OTA_HTTP_TIMEOUT_MS` 20000,
`OTA_HEALTH_TIMEOUT_S` 180, `OTA_TASK_STACK_SIZE` 10240.

## Known limitations
- One attempt per command, no resume (Phase 2).
- The existing HTTPS self-test to example.com failed in earlier logs ("No matching trusted root certificate").
  Cause not investigated. OTA does not use that path by default (pinned roots), but if the first OTA fails with a
  TLS error, that is the first thing to look at.
- SHA-256 travels over unencrypted MQTT: integrity, not authenticity.
