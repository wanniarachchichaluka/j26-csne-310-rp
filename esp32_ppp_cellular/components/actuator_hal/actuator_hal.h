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
 * Initialise the real SSR output (Component 1).
 *
 * The SSR pin is driven LOW (SSR OFF = solar disconnected) as the first
 * thing this function does. The initial state is therefore always OFF.
 * Call this as early as possible in app_main().
 */
esp_err_t actuator_hal_init(void);

/** Set the requested actuator state (ON = SSR closed, OFF = SSR open). */
esp_err_t actuator_hal_set_state(actuator_state_t state);

/** Read the state back from the real GPIO pin level. */
esp_err_t actuator_hal_get_state(actuator_state_t *state);

/** Return true if the actuator HAL has been initialised. */
bool actuator_hal_is_initialized(void);

#ifdef __cplusplus
}
#endif
