#pragma once

#include <stdbool.h>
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

#ifdef __cplusplus
}
#endif