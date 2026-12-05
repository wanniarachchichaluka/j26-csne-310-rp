#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Safety manager: the single owner of physical SSR switching decisions.
 *
 *  - persists an accepted OFF intent BEFORE the SSR is opened
 *  - verifies OFF / ON from physical measurements (never from PUBACK)
 *  - latches and persists an over-voltage trip; only a deliberate
 *    maintenance token (menuconfig) can clear it
 *  - restores ON after a persisted OFF intent expires, only on TRUSTED
 *    time and only when no trip is latched
 *  - works without PPP, MQTT, DNS or the cloud
 */

typedef struct {
    bool  output_driven;      /* the SSR output was actually switched        */
    bool  confirmed;          /* physical verification succeeded             */
    bool  actual_on;          /* best physical state to report               */
    bool  persist_failed;     /* OFF intent could not be written to NVS      */
    const char *reason;       /* NULL when confirmed, else a short reason    */
    const char *evidence;     /* "strong" | "weak" | "voltage" | "current" | "none" */
    int   attempts;           /* cut attempts used (OFF), 1 for ON           */
    float voltage_v;
    float current_before_a;
    float current_after_a;
} safety_exec_result_t;

typedef struct {
    bool     sensors_valid;
    float    voltage_v;
    float    current_a;
    bool     trip_latched;
    uint32_t trip_count;
    bool     off_active;       /* a persisted OFF intent is waiting to expire */
    int64_t  off_expires_at;
    bool     cut_fault;        /* last cut could not be confirmed             */
    uint32_t change_seq;       /* increases on every safety-relevant change   */
} safety_status_t;

/**
 * Load the persisted trip latch and OFF intent, apply the one-shot
 * maintenance token, register the edge_node trip hooks and create the
 * expiry task. Requires state_store, actuator_hal, sensor_hal and
 * edge_node to be initialised. Does not switch the SSR.
 */
esp_err_t safety_manager_init(void);

/**
 * Decide the initial SSR state after boot (call once, right after
 * safety_manager_init, before the network is started):
 *   trip latched                      -> stay OFF
 *   OFF intent, time not trusted      -> stay OFF (never assume expired)
 *   OFF intent, trusted and unexpired -> stay OFF
 *   OFF intent, trusted and expired   -> clear it and switch ON
 *   no OFF intent                     -> switch ON (normal operating state)
 */
esp_err_t safety_manager_startup_restore(void);

/**
 * Execute an already validated and acknowledged command.
 * Blocks for about 0.5 to 4 s. Never publishes MQTT messages itself.
 */
void safety_manager_execute_command(const char *command_id,
                                    bool desired_on,
                                    int64_t expires_at,
                                    safety_exec_result_t *result);

bool safety_manager_trip_latched(void);

/** Physical state to report: ON if the output is ON or a cut is unconfirmed. */
bool safety_manager_actual_on(void);

void safety_manager_get_status(safety_status_t *status);

#ifdef __cplusplus
}
#endif
