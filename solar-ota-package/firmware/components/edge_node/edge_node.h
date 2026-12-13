#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Settings carried over from the finalized Arduino code */
#define EDGE_NODE_MAX_ATTEMPTS          4       /* first try + 3 retries      */
#define EDGE_NODE_SSR_SETTLE_MS         300     /* wait after switching       */
#define EDGE_NODE_CUT_VERIFY_LIMIT_A    0.10f   /* below this = cut worked    */
#define EDGE_NODE_BACKUP_TRIP_ENABLED   1
/* Integration change: trip limit and count are menuconfig settings
 * (defaults 253 V and 3 readings in a row, as in the finalized sketch). */
#define EDGE_NODE_VOLTAGE_TRIP_V        ((float)CONFIG_EDGE_NODE_TRIP_VOLTAGE_V)  /* prototype limit; target ~244 V, confirm with CEB */
#define EDGE_NODE_OVER_COUNT_NEEDED     CONFIG_EDGE_NODE_TRIP_OVER_COUNT          /* readings in a row */

/* Evidence for one cut or reconnect, ready for Component 2 / 3 */
typedef struct {
    bool  success;            /* cut confirmed / reconnect executed            */
    int   attempts;           /* attempt number that succeeded (or last tried) */
    float current_before_a;   /* current just before the action                */
    float current_after_a;    /* current measured to prove the result          */
    float voltage_v;          /* voltage measured after the action             */
    float voltage_before_v;   /* integration: voltage just before the cut      */
    bool  warn_no_grid;       /* voltage read 0 V BEFORE the cut: zero current may be a dead grid */
    bool  warn_weak_evidence; /* current was already about 0 A before the cut */
    bool  sensor_error;       /* integration: a sensor read failed during the action */
} edge_node_evidence_t;

/*
 * Called after a backup trip (no command_id). Component 2 should publish
 * a LOCAL_TRIP event from here. Runs in the edge_node task.
 */
typedef void (*edge_node_trip_cb_t)(float voltage_v,
                                    const edge_node_evidence_t *evidence);

/*
 * Integration change: called BEFORE the trip cut starts, from the
 * edge_node task. The safety manager uses it to latch and persist the
 * trip first, so a reset during the cut cannot lose it.
 */
typedef void (*edge_node_trip_pre_cb_t)(float voltage_v);

/**
 * Start the background tasks: backup trip watcher, 1 s status line, and
 * (if enabled in menuconfig) the typed-command console for bench tests.
 * actuator_hal_init() and sensor_hal_init() must have run first
 * (cmd_manager_init() does both).
 */
esp_err_t edge_node_init(void);

void edge_node_set_trip_callback(edge_node_trip_cb_t cb);
void edge_node_set_trip_pre_callback(edge_node_trip_pre_cb_t cb);

/**
 * Cut with verification. 'attempts_already_made' lets the caller count
 * attempts it already tried itself (use 0 for a fresh cut).
 * Tries again until EDGE_NODE_MAX_ATTEMPTS in total.
 * Returns true if the cut is confirmed (current below the limit).
 */
bool edge_node_cut(int attempts_already_made, edge_node_evidence_t *ev);

/** Switch the SSR on and report voltage and current. */
bool edge_node_reconnect(edge_node_evidence_t *ev);

/** True after a cut that could not be confirmed (until the next reconnect). */
bool edge_node_is_fault(void);

#ifdef __cplusplus
}
#endif
