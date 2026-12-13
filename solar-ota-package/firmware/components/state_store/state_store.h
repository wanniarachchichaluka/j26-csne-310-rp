#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define STATE_STORE_COMMAND_ID_MAX_LENGTH 39

typedef struct {
    char command_id[STATE_STORE_COMMAND_ID_MAX_LENGTH + 1];
    bool desired_on;
    int64_t expires_at;
} state_store_command_t;

/**
 * Initialise NVS and open the solar_state namespace.
 *
 * Increments the boot counter exactly once per successful
 * initialisation during this boot.
 *
 * This function never automatically erases flash.
 */
esp_err_t state_store_init(void);

/** Get the boot count for this device. */
esp_err_t state_store_get_boot_count(uint32_t *boot_count);

/**
 * Save the last confirmed command.
 *
 * This should only be called after physical-state confirmation.
 */
esp_err_t state_store_save_last_confirmed(
    const state_store_command_t *command
);

/** Load the last confirmed command. */
esp_err_t state_store_load_last_confirmed(
    state_store_command_t *command
);

/* ------------------------------------------------------------------
 * Safety persistence (hardware integration). Additive: the boot counter
 * and last-confirmed-command functions above are unchanged.
 * ------------------------------------------------------------------ */

#define STATE_STORE_TOKEN_MAX_LENGTH 31

/** Load the latched over-voltage trip flag and the trip counter.
 *  A missing key means "not latched" / 0. */
esp_err_t state_store_get_trip(bool *latched, uint32_t *trip_count);

/** Persist (or clear) the trip latch. Committed before returning. */
esp_err_t state_store_set_trip(bool latched, uint32_t trip_count);

/**
 * Persist an accepted OFF intent (command id + expiry) BEFORE the SSR is
 * switched OFF, so a reset during or after the cut still comes back OFF.
 */
esp_err_t state_store_save_off_intent(const state_store_command_t *command);

/** Load the OFF intent. ESP_ERR_NVS_NOT_FOUND when none is active. */
esp_err_t state_store_load_off_intent(state_store_command_t *command);

/** Clear the OFF intent (a newer command or a trusted expiry replaced it). */
esp_err_t state_store_clear_off_intent(void);

/** Maintenance token used for the deliberate one-shot trip clearing. */
esp_err_t state_store_get_clear_token(char *token, size_t token_size);
esp_err_t state_store_set_clear_token(const char *token);

#ifdef __cplusplus
}
#endif
