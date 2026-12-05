
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CMD_MANAGER_REPORT_COMMAND_ID_MAX_LENGTH 39
#define CMD_MANAGER_REPORT_RESULT_MAX_LENGTH     24

/*
 * Snapshot used by the Stage 6.7 retained state reporter.
 *
 * actual_state_available:
 *   true when the actuator HAL successfully returned its state.
 *
 * desired_state_available:
 *   true after a valid command has been processed.
 *
 * last_result:
 *   NONE, ACKNOWLEDGED, ACK_FAILED, EXECUTED,
 *   CONFIRMED, or FAILED.
 */
typedef struct {
    bool actual_state_available;
    bool actual_on;

    bool desired_state_available;
    bool desired_on;

    char last_command_id[
        CMD_MANAGER_REPORT_COMMAND_ID_MAX_LENGTH + 1
    ];

    char last_result[
        CMD_MANAGER_REPORT_RESULT_MAX_LENGTH + 1
    ];
} cmd_manager_report_state_t;

esp_err_t cmd_manager_init(void);

bool cmd_manager_is_initialized(void);

esp_err_t cmd_manager_start_mqtt(void);

void cmd_manager_handle_mqtt_message(
    const char *topic,
    const char *payload,
    size_t payload_len
);

uint32_t cmd_manager_get_rejected_count(void);
uint32_t cmd_manager_get_accepted_count(void);
uint32_t cmd_manager_get_dropped_count(void);
uint32_t cmd_manager_get_ack_count(void);

/*
 * Obtain a consistent command-reporting snapshot.
 * The actual actuator state is read from actuator_hal.
 */
esp_err_t cmd_manager_get_report_state(
    cmd_manager_report_state_t *state
);

#ifdef __cplusplus
}
#endif
