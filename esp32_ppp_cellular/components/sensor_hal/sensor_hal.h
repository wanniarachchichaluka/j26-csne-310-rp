#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Mock fault modes. They are kept so Component 2's debug topic keeps
 * working. In NORMAL mode the readings come from the real sensors
 * (ZMPT101B voltage module and SCT-013 clamp). STUCK_ON / STUCK_OFF
 * override the result for testing only.
 */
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

/*
 * Latest values from the background measurement task, with extra
 * numbers used for the long "diary" debug line.
 */
typedef struct {
    bool     valid;          /* at least one voltage and one current result */
    float    voltage_v;      /* RMS volts, noise removed, zero-limit applied */
    float    current_a;      /* RMS amps, noise removed, NO dead zone        */
    uint32_t v_seq;          /* increases with every new voltage result      */
    uint32_t i_seq;          /* increases with every new current result      */
    float    v_center_v;     /* mean level at the voltage pin (volts)        */
    float    v_wave_mv;      /* AC wave RMS at the voltage pin (mV)          */
    float    v_before_noise_v; /* voltage if the noise were not removed      */
    float    i_center_v;     /* mean level at the clamp pin (volts)          */
    float    i_wave_mv;      /* AC wave RMS at the clamp pin (mV)            */
} sensor_latest_t;

/**
 * Initialise the ADC, measure the noise floors and start the background
 * measurement task.
 *
 * The SSR must already be OFF (actuator_hal_init() first), because the
 * clamp noise floor is measured with no current flowing.
 * This call takes about 7 seconds.
 */
esp_err_t sensor_hal_init(void);

/**
 * Take a FRESH reading: waits until a current window that started after
 * this call has finished. Takes about 0.4 to 0.6 s.
 */
esp_err_t sensor_hal_read(sensor_reading_t *reading);

/** Copy the latest background values without waiting. */
esp_err_t sensor_hal_get_latest(sensor_latest_t *latest);

/** Select a mock fault mode (testing only). */
esp_err_t sensor_hal_set_mock_mode(sensor_mock_mode_t mode);

/** Read the current mock fault mode. */
sensor_mock_mode_t sensor_hal_get_mock_mode(void);

#ifdef __cplusplus
}
#endif
