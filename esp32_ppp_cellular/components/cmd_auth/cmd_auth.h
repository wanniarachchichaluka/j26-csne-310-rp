#pragma once
/*
 * Command authentication and anti-replay for the /cmd topic.
 *
 * Applies to switching commands and OTA commands alike. The backend adds two
 * optional fields to a command: "seq" (integer, increasing per device) and
 * "mac" (64 lowercase hex characters, HMAC-SHA256 over the canonical message in
 * cmd_auth_core.h). Devices running older firmware ignore both fields.
 *
 * The device key lives in NVS (namespace "cmd_auth"), not in the image, so
 * images sent over the air never contain it.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CMD_AUTH_ALLOW = 0,
    CMD_AUTH_REJECT,
} cmd_auth_decision_t;

/* Call once after NVS is initialised. Never fails the boot. */
esp_err_t cmd_auth_init(void);

/*
 * Decide whether a /cmd payload may be processed.
 * On CMD_AUTH_REJECT *reason points at a static string (auth_missing,
 * auth_no_key, auth_bad_mac, auth_replay, auth_format, auth_store_failed).
 * A payload that is not valid JSON is allowed through here: the normal
 * validation rejects it.
 */
cmd_auth_decision_t cmd_auth_check(const char *payload, size_t len, const char **reason);

const char *cmd_auth_mode_name(void);          /* "off" | "permissive" | "enforce" */
bool        cmd_auth_has_key(void);
uint32_t    cmd_auth_get_last_seq(void);
uint32_t    cmd_auth_get_verified_count(void);
uint32_t    cmd_auth_get_rejected_count(void);
uint32_t    cmd_auth_get_unsigned_count(void);

#ifdef __cplusplus
}
#endif
