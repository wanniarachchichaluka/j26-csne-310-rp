#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initialise the modem/PPP stack and start the background network task.
 * Returns quickly. Use net_wait_up() to wait for a PPP IP address.
 */
esp_err_t net_start(void);

/** True while PPP has an IP address. */
bool net_is_up(void);

/** Wait for PPP IP acquisition. Returns ESP_OK or ESP_ERR_TIMEOUT. */
esp_err_t net_wait_up(uint32_t timeout_ms);

/** Register a callback for network up/down transitions. */
void net_register_cb(void (*cb)(bool up));

/** Last signal quality value read in command mode; -1 means unavailable. */
int net_get_rssi(void);

/** Number of successful network recoveries since boot. */
uint32_t net_get_recovery_count(void);

/** Current network state name. */
const char *net_get_state_name(void);

/**
 * Run DNS, HTTP, SNTP and HTTPS checks over PPP.
 * Run from a dedicated task with a sufficiently large stack.
 * Returns ESP_OK only if all checks pass.
 */
esp_err_t net_selftest_run(void);

/** One quick HTTP GET for a future soak test. */
esp_err_t net_selftest_http_quick(void);

/**
 * Return true after this boot has successfully synchronised system time
 * through the existing SNTP self-test.
 */
bool net_time_is_trusted(void);

/**
 * Read current UTC Unix time.
 *
 * Returns ESP_OK only when SNTP time is trusted and the epoch is valid.
 */
esp_err_t net_get_trusted_utc_time(int64_t *utc_seconds);

#ifdef __cplusplus
}
#endif
