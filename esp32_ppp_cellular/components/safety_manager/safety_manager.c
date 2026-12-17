#include "safety_manager.h"

#include <stdio.h>
#include <string.h>

#include "actuator_hal.h"
#include "edge_node.h"
#include "sensor_hal.h"
#include "state_store.h"

#include "mqtt_link.h"
#include "evt_journal.h"
#include "net.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "SAFETY";

/* ---------------------------------------------------------------------
 * Hardware configuration sanity checks (compile time)
 * The modem UART uses GPIO17 (TX) and GPIO18 (RX), fixed in net.c.
 * ------------------------------------------------------------------- */

#define MODEM_UART_TX_GPIO 17
#define MODEM_UART_RX_GPIO 18

#if (CONFIG_ACTUATOR_SSR_GPIO == MODEM_UART_TX_GPIO) || \
    (CONFIG_ACTUATOR_SSR_GPIO == MODEM_UART_RX_GPIO) || \
    (CONFIG_SENSOR_VOLT_GPIO == MODEM_UART_TX_GPIO)   || \
    (CONFIG_SENSOR_VOLT_GPIO == MODEM_UART_RX_GPIO)   || \
    (CONFIG_SENSOR_CURR_GPIO == MODEM_UART_TX_GPIO)   || \
    (CONFIG_SENSOR_CURR_GPIO == MODEM_UART_RX_GPIO)
#error "SSR or sensor GPIO conflicts with the modem UART pins (GPIO17/GPIO18)."
#endif

#if (CONFIG_NET_MODEM_POWER_GPIO >= 0) && \
    ((CONFIG_NET_MODEM_POWER_GPIO == CONFIG_ACTUATOR_SSR_GPIO) || \
     (CONFIG_NET_MODEM_POWER_GPIO == CONFIG_SENSOR_VOLT_GPIO)  || \
     (CONFIG_NET_MODEM_POWER_GPIO == CONFIG_SENSOR_CURR_GPIO))
#error "Modem power GPIO conflicts with the SSR or a sensor GPIO."
#endif

#ifdef CONFIG_CMD_DEBUG_TOPIC
#warning "CMD_DEBUG_TOPIC is enabled: not for production hardware builds."
#endif

/* ---------------------------------------------------------------------
 * Configuration
 * ------------------------------------------------------------------- */

#define EXPIRY_TASK_STACK      6144
#define EXPIRY_TASK_PRIORITY   4
#define EXPIRY_POLL_MS         1000

#define CURRENT_LIMIT_A        EDGE_NODE_CUT_VERIFY_LIMIT_A

#define EVENT_TOPIC_MAX        160
#define EVENT_PAYLOAD_MAX      384

/* ---------------------------------------------------------------------
 * State
 * ------------------------------------------------------------------- */

static bool s_initialized = false;
static volatile bool s_restore_done = false;

static SemaphoreHandle_t s_mutex = NULL;      /* serialises every switching decision */
static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;

static bool s_trip_latched = false;
static uint32_t s_trip_count = 0;

static bool s_off_active = false;
static char s_off_id[STATE_STORE_COMMAND_ID_MAX_LENGTH + 1] = "";
static int64_t s_off_expires_at = 0;

static void expiry_task(void *arg);

static uint32_t s_change_seq = 0;
static uint32_t s_local_event_seq = 0;

static void mark_changed(void)
{
    portENTER_CRITICAL(&s_state_mux);
    s_change_seq++;
    portEXIT_CRITICAL(&s_state_mux);
}

/* ---------------------------------------------------------------------
 * Local (unsolicited) events: LOCAL_TRIP, AUTO_RESTORE
 *
 * They go to the normal event topic with a "local-..." command_id and a
 * status the backend does not apply to any command, so the backend keeps
 * them in its events table only. The lifecycle contract is unchanged.
 * ------------------------------------------------------------------- */

static float round2(float v)
{
    return (float)((int)(v * 100.0f + (v >= 0 ? 0.5f : -0.5f))) / 100.0f;
}

static void publish_local_event(const char *kind,
                                const char *status,
                                bool actual_on,
                                float voltage_v,
                                float current_before_a,
                                float current_after_a,
                                bool cut_confirmed)
{
    const char *prefix = mqtt_link_get_topic_prefix();
    const char *device_id = mqtt_link_get_device_id();

    if (prefix == NULL || prefix[0] == '\0' ||
        device_id == NULL || device_id[0] == '\0') {
        return;
    }

    char topic[EVENT_TOPIC_MAX];
    int n = snprintf(topic, sizeof(topic), "%s/event", prefix);

    if (n < 0 || (size_t)n >= sizeof(topic)) {
        return;
    }

    uint32_t boot_count = 0;
    state_store_get_boot_count(&boot_count);

    uint32_t seq;
    portENTER_CRITICAL(&s_state_mux);
    seq = ++s_local_event_seq;
    portEXIT_CRITICAL(&s_state_mux);

    char payload[EVENT_PAYLOAD_MAX];

    n = snprintf(
        payload, sizeof(payload),
        "{\"command_id\":\"local-%s-%lu-%lu\","
        "\"device_id\":\"%s\","
        "\"status\":\"%s\","
        "\"t_ms\":%llu,"
        "\"actual_state\":\"%s\","
        "\"voltage_v\":%.2f,"
        "\"current_before_a\":%.3f,"
        "\"current_after_a\":%.3f,"
        "\"cut_confirmed\":%s}",
        kind,
        (unsigned long)boot_count,
        (unsigned long)seq,
        device_id,
        status,
        (unsigned long long)(esp_timer_get_time() / 1000),
        actual_on ? "ON" : "OFF",
        (double)round2(voltage_v),
        (double)current_before_a,
        (double)current_after_a,
        cut_confirmed ? "true" : "false");

    if (n < 0 || (size_t)n >= sizeof(payload)) {
        return;
    }

    /*
     * Journal first: the event is stored in NVS and delivered by the journal's
     * drain task (in order, erased only after the broker's PUBACK), so it
     * survives an MQTT outage or a reset. Only if the journal cannot store it
     * do we fall back to the old direct publish.
     */
    if (evt_journal_put(payload)) {
        ESP_LOGI(TAG, "Local event %s journaled for delivery.", status);
        return;
    }

    int msg_id = mqtt_link_publish(topic, payload, 1, false);

    if (msg_id < 0) {
        ESP_LOGW(TAG, "Local event %s could not be published now "
                      "(MQTT offline). The retained /state will show it.",
                 status);
    } else {
        ESP_LOGI(TAG, "Local event %s published | msg_id=%d", status, msg_id);
    }
}

/* ---------------------------------------------------------------------
 * Persisted trip latch
 * ------------------------------------------------------------------- */

static void trip_pre_cb(float voltage_v)
{
    /*
     * Runs in the edge_node task before the trip cut. Latch in RAM first,
     * then persist. A failed NVS write must never delay the protection.
     */
    uint32_t count;

    portENTER_CRITICAL(&s_state_mux);
    s_trip_latched = true;
    s_trip_count++;
    count = s_trip_count;
    s_change_seq++;
    portEXIT_CRITICAL(&s_state_mux);

    ESP_LOGE(TAG, "SAFETY TRIP LATCHED at %.1f V (trip #%lu). "
                  "Only the maintenance procedure can clear it.",
             (double)voltage_v, (unsigned long)count);

    esp_err_t err = state_store_set_trip(true, count);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "TRIP LATCH NOT PERSISTED: %s. It is latched in RAM "
                      "only and would be lost by a reset.",
                 esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "Trip latch persisted in NVS.");
    }
}

static void trip_post_cb(float voltage_v, const edge_node_evidence_t *ev)
{
    bool cut_ok = (ev != NULL) && ev->success;

    ESP_LOGE(TAG, "LOCAL TRIP complete: voltage %.1f V, cut %s.",
             (double)voltage_v,
             cut_ok ? "CONFIRMED" : "NOT CONFIRMED - CHECK THE DEVICE");

    mark_changed();

    publish_local_event(
        "trip", "LOCAL_TRIP",
        !cut_ok,                                   /* unconfirmed cut = still ON */
        voltage_v,
        (ev != NULL) ? ev->current_before_a : 0.0f,
        (ev != NULL) ? ev->current_after_a : 0.0f,
        cut_ok);
}

/* ---------------------------------------------------------------------
 * Physical ON helper (caller holds s_mutex)
 * ------------------------------------------------------------------- */

typedef struct {
    bool  driven;
    bool  confirmed;
    bool  sensor_error;
    const char *reason;
    const char *evidence;
    float voltage_v;
    float current_a;
} on_outcome_t;

static void switch_on_and_verify(on_outcome_t *out)
{
    memset(out, 0, sizeof(*out));
    out->reason = "on_not_verifiable";
    out->evidence = "none";

    edge_node_evidence_t ev;
    bool ok = edge_node_reconnect(&ev);

    out->voltage_v = ev.voltage_v;
    out->current_a = ev.current_after_a;

    actuator_state_t st = ACTUATOR_STATE_OFF;
    esp_err_t err = actuator_hal_get_state(&st);

    out->driven = (err == ESP_OK && st == ACTUATOR_STATE_ON);

    if (!out->driven) {
        out->reason = "actuator_readback_error";
        return;
    }

    if (!ok || ev.sensor_error) {
        out->sensor_error = true;
        out->reason = "sensor_error";
        return;
    }

#ifdef CONFIG_SAFETY_VOLTAGE_SENSOR_LOAD_SIDE
    /* Load-side voltage is the primary ON evidence; 0 A alone never fails ON. */
    if (ev.voltage_v >= (float)CONFIG_SAFETY_ON_MIN_VOLTAGE_V) {
        out->confirmed = true;
        out->reason = NULL;
        out->evidence = "voltage";
    } else {
        out->reason = "no_load_side_voltage";
    }
#else
    /*
     * The voltage sensor is not known to be on the load side, so voltage
     * cannot prove the SSR closed. Only load current can.
     */
    if (ev.current_after_a > CURRENT_LIMIT_A) {
        out->confirmed = true;
        out->reason = NULL;
        out->evidence = "current";
    } else {
        out->reason = "on_not_verifiable";
    }
#endif
}

/* ---------------------------------------------------------------------
 * Startup
 * ------------------------------------------------------------------- */

static void load_persisted_state(void)
{
    bool latched = false;
    uint32_t count = 0;

    esp_err_t err = state_store_get_trip(&latched, &count);

    if (err != ESP_OK) {
        /* Unknown trip state: fail safe, treat as latched. */
        ESP_LOGE(TAG, "Could not read the trip latch (%s). "
                      "Fail-safe: treating the trip as LATCHED.",
                 esp_err_to_name(err));
        latched = true;
    }

    /* One-shot maintenance token (menuconfig). */
    const char *token = CONFIG_SAFETY_TRIP_CLEAR_TOKEN;

    if (token[0] != '\0') {
        char stored[STATE_STORE_TOKEN_MAX_LENGTH + 1] = "";
        state_store_get_clear_token(stored, sizeof(stored));

        if (strcmp(stored, token) != 0) {
            if (latched) {
                ESP_LOGW(TAG, "==============================================");
                ESP_LOGW(TAG, "MAINTENANCE: clearing the latched safety trip "
                              "(new token '%s').", token);
                ESP_LOGW(TAG, "==============================================");
            }

            if (state_store_set_trip(false, count) == ESP_OK &&
                state_store_set_clear_token(token) == ESP_OK) {
                latched = false;
            } else {
                ESP_LOGE(TAG, "Could not clear the trip latch; it stays latched.");
            }
        } else {
            ESP_LOGI(TAG, "Maintenance token already used; no trip clearing.");
        }
    }

    s_trip_latched = latched;
    s_trip_count = count;

    state_store_command_t intent = {0};

    err = state_store_load_off_intent(&intent);

    if (err == ESP_OK) {
        s_off_active = true;
        snprintf(s_off_id, sizeof(s_off_id), "%s", intent.command_id);
        s_off_expires_at = intent.expires_at;
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        /* A corrupt record must not silently re-energise the load. */
        ESP_LOGE(TAG, "OFF intent record unreadable (%s). Fail-safe: "
                      "keeping a placeholder OFF intent until time is trusted.",
                 esp_err_to_name(err));
        s_off_active = true;
        snprintf(s_off_id, sizeof(s_off_id), "unreadable-record");
        s_off_expires_at = 1;           /* expires as soon as time is trusted */
    }
    /*
     * Integration fix: the old "migration from the last-confirmed record"
     * was removed. That record is never cleared when an OFF expires and the
     * SSR is restored, so after every later reboot it would recreate an OFF
     * intent that no longer exists and hold the SSR OFF until SNTP made the
     * time trusted (for ever without coverage). The OFF intent record above
     * is the only source of an OFF decision.
     */
}

esp_err_t safety_manager_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    if (!actuator_hal_is_initialized()) {
        ESP_LOGE(TAG, "Initialise actuator_hal and sensor_hal first.");
        return ESP_ERR_INVALID_STATE;
    }

    s_mutex = xSemaphoreCreateMutex();

    if (s_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }

    load_persisted_state();

    edge_node_set_trip_pre_callback(trip_pre_cb);
    edge_node_set_trip_callback(trip_post_cb);

    if (xTaskCreate(expiry_task, "safety_expiry", EXPIRY_TASK_STACK, NULL,
                    EXPIRY_TASK_PRIORITY, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    s_initialized = true;

    ESP_LOGI(TAG, "==============================================");
    ESP_LOGI(TAG, "SAFETY MANAGER READY");
    ESP_LOGI(TAG, "Trip latch: %s (trips so far: %lu)",
             s_trip_latched ? "LATCHED" : "clear",
             (unsigned long)s_trip_count);
    ESP_LOGI(TAG, "Persisted OFF intent: %s",
             s_off_active ? s_off_id : "none");
#ifdef CONFIG_SAFETY_VOLTAGE_SENSOR_LOAD_SIDE
    ESP_LOGI(TAG, "ON verification: LOAD-SIDE voltage >= %d V",
             CONFIG_SAFETY_ON_MIN_VOLTAGE_V);
#else
    ESP_LOGW(TAG, "ON verification: voltage sensor NOT declared load-side; "
                  "ON is confirmed only by load current > %.2f A.",
             (double)CURRENT_LIMIT_A);
#endif
#ifdef CONFIG_SAFETY_WEAK_OFF_CONFIRMS
    ESP_LOGW(TAG, "OFF with weak evidence is reported CONFIRMED (bench setting).");
#else
    ESP_LOGI(TAG, "OFF with weak evidence is reported FAILED (off_not_verifiable).");
#endif
    ESP_LOGI(TAG, "Over-voltage trip: %d V, %d readings in a row.",
             CONFIG_EDGE_NODE_TRIP_VOLTAGE_V,
             CONFIG_EDGE_NODE_TRIP_OVER_COUNT);
    ESP_LOGI(TAG, "==============================================");

    return ESP_OK;
}

/* Caller holds s_mutex. */
static void restore_on_locked(const char *why, on_outcome_t *out)
{
    on_outcome_t local;

    if (out == NULL) {
        out = &local;
    }

    state_store_clear_off_intent();

    portENTER_CRITICAL(&s_state_mux);
    s_off_active = false;
    s_off_id[0] = '\0';
    s_off_expires_at = 0;
    s_change_seq++;
    portEXIT_CRITICAL(&s_state_mux);

    switch_on_and_verify(out);

    ESP_LOGW(TAG, "SSR switched ON (%s). Voltage %.1f V, current %.3f A. "
                  "Verification: %s (%s).",
             why, (double)out->voltage_v, (double)out->current_a,
             out->confirmed ? "confirmed" : "NOT confirmed",
             out->confirmed ? out->evidence
                            : (out->reason != NULL ? out->reason : "unknown"));
}

esp_err_t safety_manager_startup_restore(void)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    ESP_LOGI(TAG, "==============================================");
    ESP_LOGI(TAG, "STARTUP DECISION (SSR output is currently OFF)");

    if (s_trip_latched) {
        ESP_LOGE(TAG, "Safety trip is LATCHED: the SSR stays OFF.");
    } else if (s_off_active) {
        int64_t now = 0;
        bool trusted = net_time_is_trusted() &&
                       net_get_trusted_utc_time(&now) == ESP_OK &&
                       now > 0;

        if (!trusted) {
            ESP_LOGW(TAG, "OFF intent %s present and time is not trusted: "
                          "the SSR stays OFF (never assume expiry).",
                     s_off_id);
        } else if (now >= s_off_expires_at) {
            restore_on_locked("startup: persisted OFF intent has expired", NULL);
        } else {
            ESP_LOGW(TAG, "OFF intent %s is still valid for %lld s: "
                          "the SSR stays OFF.",
                     s_off_id, (long long)(s_off_expires_at - now));
        }
    } else {
        restore_on_locked("startup: no OFF intent and no trip", NULL);
    }

    ESP_LOGI(TAG, "==============================================");

    s_restore_done = true;
    mark_changed();

    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

/* ---------------------------------------------------------------------
 * Runtime expiry of a persisted OFF intent
 * ------------------------------------------------------------------- */

static void expiry_task(void *arg)
{
    (void)arg;

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(EXPIRY_POLL_MS));

        if (!s_restore_done) {
            continue;
        }

        /* Cheap unlocked pre-check; everything is re-checked under the lock. */
        bool maybe;
        portENTER_CRITICAL(&s_state_mux);
        maybe = s_off_active && !s_trip_latched;
        portEXIT_CRITICAL(&s_state_mux);

        if (!maybe) {
            continue;
        }

        int64_t now = 0;

        if (!net_time_is_trusted() ||
            net_get_trusted_utc_time(&now) != ESP_OK ||
            now <= 0) {
            continue;                   /* untrusted time: never assume expiry */
        }

        xSemaphoreTake(s_mutex, portMAX_DELAY);

        /*
         * Re-read the CURRENT intent under the lock. A newer command that
         * replaced or cleared the intent while we waited wins: this task
         * only ever acts on the intent that is active right now.
         */
        if (s_off_active && !s_trip_latched && now >= s_off_expires_at) {
            ESP_LOGW(TAG, "OFF intent %s expired (UTC %lld >= %lld) with "
                          "trusted time and no trip: restoring ON.",
                     s_off_id, (long long)now, (long long)s_off_expires_at);

            on_outcome_t on;
            restore_on_locked("runtime: OFF intent expired", &on);

            publish_local_event("restore", "AUTO_RESTORE",
                                safety_manager_actual_on(),
                                on.voltage_v, 0.0f, on.current_a,
                                on.confirmed);

            ESP_LOGI(TAG, "Expiry task stack headroom: %u bytes",
                     (unsigned)(uxTaskGetStackHighWaterMark(NULL) *
                                sizeof(StackType_t)));
        }

        xSemaphoreGive(s_mutex);
    }
}

/* ---------------------------------------------------------------------
 * Command execution
 * ------------------------------------------------------------------- */

static void execute_off(const char *command_id,
                        int64_t expires_at,
                        safety_exec_result_t *res)
{
    /*
     * 1. Persist the accepted OFF intent BEFORE touching the SSR.
     *    A failed write does not stop the cut (disconnecting is the safe
     *    direction) but the command is then reported FAILED, because the
     *    restart behaviour is not guaranteed.
     */
    state_store_command_t intent = {0};
    snprintf(intent.command_id, sizeof(intent.command_id), "%s", command_id);
    intent.desired_on = false;
    intent.expires_at = expires_at;

    esp_err_t perr = state_store_save_off_intent(&intent);

    portENTER_CRITICAL(&s_state_mux);
    s_off_active = true;               /* a newer command replaces the old intent */
    snprintf(s_off_id, sizeof(s_off_id), "%s", command_id);
    s_off_expires_at = expires_at;
    s_change_seq++;
    portEXIT_CRITICAL(&s_state_mux);

    if (perr != ESP_OK) {
        res->persist_failed = true;
        ESP_LOGE(TAG, "OFF intent NOT persisted (%s). Cutting anyway.",
                 esp_err_to_name(perr));
    }

    /* 2. Cut with verification (up to 4 attempts, 300 ms settling each). */
    edge_node_evidence_t ev;
    bool cut_ok = edge_node_cut(0, &ev);

    res->output_driven = true;
    res->attempts = ev.attempts;
    res->voltage_v = ev.voltage_v;
    res->current_before_a = ev.current_before_a;
    res->current_after_a = ev.current_after_a;

    if (!cut_ok) {
        res->confirmed = false;

        if (ev.sensor_error) {
            res->actual_on = false;     /* output is LOW; the sensors failed */
            res->reason = "sensor_error";
            res->evidence = "none";
        } else {
            res->actual_on = true;      /* current still flows: load is energised */
            res->reason = "cut_not_confirmed";
            res->evidence = "none";
        }
        return;
    }

    res->actual_on = false;

    /*
     * 3. The cut is confirmed by current < 0.10 A. Strong only when current
     *    was really flowing before the cut and the grid is present.
     */
    bool weak = ev.warn_weak_evidence || ev.warn_no_grid;

    res->evidence = weak ? "weak" : "strong";

    if (weak) {
#ifdef CONFIG_SAFETY_WEAK_OFF_CONFIRMS
        res->confirmed = true;
        res->reason = NULL;
        ESP_LOGW(TAG, "OFF confirmed with WEAK evidence (before %.3f A, "
                      "grid %.1f V): the sensors cannot prove the SSR opened.",
                 (double)ev.current_before_a, (double)ev.voltage_v);
#else
        res->confirmed = false;
        res->reason = "off_not_verifiable";
        ESP_LOGW(TAG, "OFF NOT verifiable: current was already about 0 A "
                      "before the cut (before %.3f A, grid %.1f V).",
                 (double)ev.current_before_a, (double)ev.voltage_v);
#endif
    } else {
        res->confirmed = true;
        res->reason = NULL;
    }

    if (res->confirmed && res->persist_failed) {
        res->confirmed = false;
        res->reason = "persistence_error";
    }
}

static void execute_on(safety_exec_result_t *res)
{
    if (safety_manager_trip_latched()) {
        res->output_driven = false;
        res->confirmed = false;
        res->actual_on = false;
        res->reason = "safety_trip_latched";
        res->evidence = "none";
        ESP_LOGE(TAG, "ON refused: a safety trip is latched. The SSR "
                      "stays OFF. Cloud commands cannot clear a trip.");
        return;
    }

    /*
     * A newer ON command supersedes any older OFF intent. Clear it BEFORE
     * switching so a reset right after the switch cannot return to OFF.
     */
    state_store_clear_off_intent();

    portENTER_CRITICAL(&s_state_mux);
    s_off_active = false;
    s_off_id[0] = '\0';
    s_off_expires_at = 0;
    s_change_seq++;
    portEXIT_CRITICAL(&s_state_mux);

    on_outcome_t on;
    switch_on_and_verify(&on);

    res->output_driven = on.driven;
    res->attempts = 1;
    res->voltage_v = on.voltage_v;
    res->current_after_a = on.current_a;
    res->evidence = on.evidence;
    res->actual_on = on.driven;
    res->confirmed = on.confirmed;
    res->reason = on.confirmed ? NULL : on.reason;

    /* A trip may have been latched while the ON sequence was running. */
    if (safety_manager_trip_latched() && res->confirmed) {
        res->confirmed = false;
        res->reason = "safety_trip_latched";
    }
}

void safety_manager_execute_command(const char *command_id,
                                    bool desired_on,
                                    int64_t expires_at,
                                    safety_exec_result_t *result)
{
    if (result == NULL) {
        return;
    }

    memset(result, 0, sizeof(*result));
    result->evidence = "none";

    if (!s_initialized || command_id == NULL) {
        result->reason = "safety_manager_not_ready";
        return;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    if (desired_on) {
        execute_on(result);
    } else {
        execute_off(command_id, expires_at, result);
    }

    mark_changed();

    xSemaphoreGive(s_mutex);

    ESP_LOGI(TAG, "Command %s %s: driven=%d confirmed=%d actual=%s "
                  "evidence=%s reason=%s",
             command_id, desired_on ? "ON" : "OFF",
             (int)result->output_driven, (int)result->confirmed,
             result->actual_on ? "ON" : "OFF",
             result->evidence != NULL ? result->evidence : "none",
             result->reason != NULL ? result->reason : "-");
}

/* ---------------------------------------------------------------------
 * Status
 * ------------------------------------------------------------------- */

bool safety_manager_trip_latched(void)
{
    bool v;
    portENTER_CRITICAL(&s_state_mux);
    v = s_trip_latched;
    portEXIT_CRITICAL(&s_state_mux);
    return v;
}

bool safety_manager_actual_on(void)
{
    actuator_state_t st = ACTUATOR_STATE_OFF;

    if (actuator_hal_get_state(&st) == ESP_OK && st == ACTUATOR_STATE_ON) {
        return true;
    }

    /* An unconfirmed cut means current may still flow. */
    return edge_node_is_fault();
}

void safety_manager_get_status(safety_status_t *status)
{
    if (status == NULL) {
        return;
    }

    memset(status, 0, sizeof(*status));

    sensor_latest_t latest;

    if (sensor_hal_get_latest(&latest) == ESP_OK) {
        status->sensors_valid = latest.valid;
        status->voltage_v = latest.voltage_v;
        status->current_a = latest.current_a;
    }

    portENTER_CRITICAL(&s_state_mux);
    status->trip_latched = s_trip_latched;
    status->trip_count = s_trip_count;
    status->off_active = s_off_active;
    status->off_expires_at = s_off_active ? s_off_expires_at : 0;
    status->change_seq = s_change_seq;
    portEXIT_CRITICAL(&s_state_mux);

    status->cut_fault = edge_node_is_fault();
}
