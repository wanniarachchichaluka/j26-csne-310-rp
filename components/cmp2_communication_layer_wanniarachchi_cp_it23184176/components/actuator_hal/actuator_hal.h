#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ACTUATOR_STATE_OFF = 0,
    ACTUATOR_STATE_ON = 1
} actuator_state_t;

/**
 * Initialise the mock actuator.
 *
 * Stage 6 uses a software-only mock.
 * Initial state is ON.
 */
esp_err_t actuator_hal_init(void);

/** Set the requested actuator state. */
esp_err_t actuator_hal_set_state(actuator_state_t state);

/** Read the mock actuator's current state. */
esp_err_t actuator_hal_get_state(actuator_state_t *state);

/** Return true if the actuator HAL has been initialised. */
bool actuator_hal_is_initialized(void);

#ifdef __cplusplus
}
#endif