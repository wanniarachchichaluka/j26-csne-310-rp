#pragma once

/*
 * ota_manager: cloud-delivered firmware update for the ESP32.
 *
 * Flow (all on EXISTING MQTT topics, no new status names):
 *   cloud -> /cmd   {"type":"OTA","command_id":"ota-xxxxxxxx","device_id":...,
 *                    "issued_at":...,"expires_at":...,"version":...,"size":N,
 *                    "sha256":"<64 hex>","url":"https://...","manifest_url":"https://..."}
 *   device -> /ack   ACKNOWLEDGED        command valid, update accepted
 *   device -> /event EXECUTED            image downloaded, size + SHA-256 + image checks
 *                                        passed, boot slot switched, rebooting now
 *   device -> /event CONFIRMED           the NEW image booted, reached MQTT and was marked
 *                                        valid (sent by the new image)
 *   device -> /event FAILED + reason     any failure, including "rolled_back"
 *
 * Handover point for the signature / policy check: ota_manager_set_verify_hook().
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_partition.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Optional verification hook (the place to plug in signature / version policy).
 *
 * Called after the image was fully downloaded, written, validated by ESP-IDF and its SHA-256
 * matched the cloud's value, and BEFORE the boot partition is switched.
 *   part         the partition that now holds the new image
 *   desc         the new image's app descriptor (version, project name, ...)
 *   manifest     descriptor text delivered with the image (NULL / 0 if none)
 *   reason       buffer the hook fills with a short reason (<= reason_len) when it rejects
 * Return ESP_OK to accept; anything else rejects (the update fails with
 * "verify_hook_rejected:<reason>" and the boot partition is NOT switched).
 * With no hook registered the image is accepted (the log says so).
 */
typedef esp_err_t (*ota_verify_hook_t)(const esp_partition_t *part,
                                       const esp_app_desc_t *desc,
                                       const char *manifest,
                                       size_t manifest_len,
                                       char *reason,
                                       size_t reason_len);

void ota_manager_set_verify_hook(ota_verify_hook_t hook);

/**
 * Call once, after NVS is initialised and before net_start().
 * Detects the first boot after an update (or a rollback) and starts a small task that
 * marks the new image valid / reports the result once MQTT is connected.
 */
esp_err_t ota_manager_init(void);

/**
 * Offer an incoming /cmd message to the OTA manager.
 * Returns true if the message is an OTA command and was taken over (the caller must not
 * process it as a switching command); false for everything else.
 */
bool ota_manager_handle_message(const char *topic, const char *payload, size_t payload_len);

/* For the retained /state report. */
const char *ota_manager_fw_version(void);   /* running image version string */
const char *ota_manager_phase_name(void);   /* idle | downloading | verifying | rebooting */
int ota_manager_progress_pct(void);         /* 0..100 while downloading, else 0 */

#ifdef __cplusplus
}
#endif
