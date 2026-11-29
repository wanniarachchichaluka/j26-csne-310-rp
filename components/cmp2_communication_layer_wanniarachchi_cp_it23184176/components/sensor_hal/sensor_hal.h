#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SENSOR_MOCK_NORMAL = 0,
    SENSOR_MOCK_STUCK_ON,
    SENSOR_MOCK_STUCK_OFF
} sensor_mock_mode_t;

typedef struct {
    float voltage_v;
    float current_a;
    bool load_detected;
} sensor_reading_t;

/** Initialise the mock sensor. */
esp_err_t sensor_hal_init(void);

/**
 * Read the current mock sensor values.
 *
 * Normal mode mirrors the actuator state.
 */
esp_err_t sensor_hal_read(sensor_reading_t *reading);

/** Select a mock fault mode for later verification tests. */
esp_err_t sensor_hal_set_mock_mode(sensor_mock_mode_t mode);

/** Read the current mock fault mode. */
sensor_mock_mode_t sensor_hal_get_mock_mode(void);

#ifdef __cplusplus
}
#endif