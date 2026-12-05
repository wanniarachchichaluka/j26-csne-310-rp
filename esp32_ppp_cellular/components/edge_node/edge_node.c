#include "edge_node.h"

#include <ctype.h>
#include <string.h>

#include "actuator_hal.h"
#include "sensor_hal.h"

#include "esp_log.h"
#include "esp_timer.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#ifdef CONFIG_EDGE_NODE_SERIAL_CONSOLE
#include "driver/uart.h"
#endif

static const char *TAG = "EDGE_NODE";

#define EDGE_TASK_STACK        6144   /* integration: was 4096; the trip path persists NVS and publishes MQTT */
#define EDGE_TASK_PRIORITY     5
#define TELEMETRY_INTERVAL_MS  (CONFIG_EDGE_NODE_STATUS_INTERVAL_S * 1000)
#define POLL_MS                50

static SemaphoreHandle_t s_action_mutex = NULL;   /* one cut/reconnect at a time */
static bool s_cut_fault = false;
static bool s_started = false;
static edge_node_trip_cb_t s_trip_cb = NULL;
static edge_node_trip_pre_cb_t s_trip_pre_cb = NULL;

bool edge_node_is_fault(void)
{
    return s_cut_fault;
}

void edge_node_set_trip_callback(edge_node_trip_cb_t cb)
{
    s_trip_cb = cb;
}

void edge_node_set_trip_pre_callback(edge_node_trip_pre_cb_t cb)
{
    s_trip_pre_cb = cb;
}

static void ev_clear(edge_node_evidence_t *ev)
{
    if (ev != NULL) {
        memset(ev, 0, sizeof(*ev));
    }
}

/* ---------- the cut sequence (same steps as executeCutSequence) ---------- */

bool edge_node_cut(int attempts_already_made, edge_node_evidence_t *ev)
{
    edge_node_evidence_t local;
    if (ev == NULL) {
        ev = &local;
    }
    ev_clear(ev);

    if (s_action_mutex == NULL) {
        return false;
    }

    xSemaphoreTake(s_action_mutex, portMAX_DELAY);

    sensor_latest_t before;
    float before_a = 0.0f;
    float before_v = 0.0f;
    if (sensor_hal_get_latest(&before) == ESP_OK && before.valid) {
        before_a = before.current_a;
        before_v = before.voltage_v;
    }
    ev->current_before_a = before_a;
    ev->voltage_before_v = before_v;

    bool confirmed = false;
    int attempt = attempts_already_made;

    for (attempt = attempts_already_made + 1;
         attempt <= EDGE_NODE_MAX_ATTEMPTS;
         attempt++) {

        actuator_hal_set_state(ACTUATOR_STATE_OFF);     /* (re)send OFF */
        vTaskDelay(pdMS_TO_TICKS(EDGE_NODE_SSR_SETTLE_MS));

        sensor_reading_t r = {0};
        esp_err_t err = sensor_hal_read(&r);

        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Sensor read failed: %s", esp_err_to_name(err));
            ev->attempts = attempt;
            ev->sensor_error = true;
            continue;
        }

        ev->attempts = attempt;
        ev->current_after_a = r.current_a;
        ev->voltage_v = r.voltage_v;

        if (r.current_a < EDGE_NODE_CUT_VERIFY_LIMIT_A) {
            confirmed = true;
            break;
        }

        ESP_LOGW(TAG, "Attempt %d of %d: current is still %.2f A. Trying again...",
                 attempt, EDGE_NODE_MAX_ATTEMPTS, (double)r.current_a);
    }

    if (confirmed) {
        s_cut_fault = false;
        ev->success = true;
        /*
         * Integration fix: "no grid" is judged from the voltage BEFORE the
         * cut. A voltage module placed after the SSR (as on the bench, where
         * the lamp side has no source of its own) reads 0 V after every
         * successful cut, which must not turn a real current drop into
         * "weak" evidence.
         */
        ev->warn_no_grid = (before_v == 0.0f);
        ev->warn_weak_evidence = (before_a < EDGE_NODE_CUT_VERIFY_LIMIT_A);

        ESP_LOGI(TAG, "SUCCESS: load disconnected (attempt %d). "
                      "Evidence: current %.2f A -> %.2f A, voltage %.1f V -> %.1f V",
                 ev->attempts, (double)ev->current_before_a,
                 (double)ev->current_after_a,
                 (double)ev->voltage_before_v, (double)ev->voltage_v);

        if (ev->warn_no_grid) {
            ESP_LOGW(TAG, "NOTE: voltage read 0 V before the cut, so zero current may only mean the mains was off.");
        }
        if (ev->warn_weak_evidence) {
            ESP_LOGW(TAG, "NOTE: current was already about 0 A before the cut, so this does not prove the SSR opened. Test with a load that is ON.");
        }
    } else {
        s_cut_fault = true;
        ESP_LOGE(TAG, "NOT SUCCEEDED: current did not stop after %d attempts. "
                      "CHECK THE DEVICE MANUALLY.", EDGE_NODE_MAX_ATTEMPTS);
    }

    xSemaphoreGive(s_action_mutex);
    return confirmed;
}

/* ---------- reconnect (same steps as executeReconnectSequence) ---------- */

bool edge_node_reconnect(edge_node_evidence_t *ev)
{
    edge_node_evidence_t local;
    if (ev == NULL) {
        ev = &local;
    }
    ev_clear(ev);

    if (s_action_mutex == NULL) {
        return false;
    }

    xSemaphoreTake(s_action_mutex, portMAX_DELAY);

    esp_err_t err = actuator_hal_set_state(ACTUATOR_STATE_ON);
    if (err != ESP_OK) {
        xSemaphoreGive(s_action_mutex);
        return false;
    }
    s_cut_fault = false;

    vTaskDelay(pdMS_TO_TICKS(EDGE_NODE_SSR_SETTLE_MS));

    sensor_reading_t r = {0};
    err = sensor_hal_read(&r);

    ev->attempts = 1;
    ev->success = (err == ESP_OK);
    ev->sensor_error = (err != ESP_OK);
    ev->voltage_v = r.voltage_v;
    ev->current_after_a = r.current_a;

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Reconnect executed. Voltage %.1f V, current %.2f A",
                 (double)r.voltage_v, (double)r.current_a);
        if (r.current_a < EDGE_NODE_CUT_VERIFY_LIMIT_A) {
            ESP_LOGW(TAG, "NOTE: current is about 0 A, so the load may be switched off or not connected.");
        }
    }

    xSemaphoreGive(s_action_mutex);
    return ev->success;
}

/* ---------- backup trip: one step per new voltage result ---------- */

static void backup_check_step(const sensor_latest_t *s,
                              actuator_state_t state,
                              int *over_count)
{
#if EDGE_NODE_BACKUP_TRIP_ENABLED
    if (state != ACTUATOR_STATE_ON) {
        *over_count = 0;
        return;
    }

    if (s->voltage_v > EDGE_NODE_VOLTAGE_TRIP_V) {
        (*over_count)++;
    } else {
        *over_count = 0;
    }

    if (*over_count >= EDGE_NODE_OVER_COUNT_NEEDED) {
        *over_count = 0;

        ESP_LOGE(TAG, "BACKUP TRIP: voltage %.1f V is above %.1f V. "
                      "Cutting without a portal command.",
                 (double)s->voltage_v, (double)EDGE_NODE_VOLTAGE_TRIP_V);

        /* Integration change: latch + persist the trip before cutting. */
        if (s_trip_pre_cb != NULL) {
            s_trip_pre_cb(s->voltage_v);
        }

        edge_node_evidence_t ev;
        edge_node_cut(0, &ev);

        if (s_trip_cb != NULL) {
            s_trip_cb(s->voltage_v, &ev);
        }

        ESP_LOGI(TAG, "Edge node task stack headroom after trip: %u bytes",
                 (unsigned)(uxTaskGetStackHighWaterMark(NULL) *
                            sizeof(StackType_t)));
    }
#else
    (void)s; (void)state; (void)over_count;
#endif
}

/* ---------- backup trip + status line (own task) ---------- */

static void edge_node_task(void *arg)
{
    (void)arg;

    uint32_t last_v_seq = 0;
    int over_count = 0;
    int64_t last_telemetry_us = 0;

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));

        sensor_latest_t s;
        if (sensor_hal_get_latest(&s) != ESP_OK || !s.valid) {
            continue;
        }

        actuator_state_t state = ACTUATOR_STATE_OFF;
        actuator_hal_get_state(&state);

        /* ----- backup safety check: one step per NEW voltage result ----- */
        if (s.v_seq != last_v_seq) {
            last_v_seq = s.v_seq;
            backup_check_step(&s, state, &over_count);
        }

        /* ----- status line every second ----- */
        int64_t now = esp_timer_get_time();
        if (now - last_telemetry_us >= (int64_t)TELEMETRY_INTERVAL_MS * 1000) {
            last_telemetry_us = now;

            const char *st = (state == ACTUATOR_STATE_ON)
                                 ? "ON"
                                 : (s_cut_fault ? "FAULT (cut not confirmed)" : "OFF");

            ESP_LOGI(TAG, "Telemetry: Vrms=%.1f V, Irms=%.3f A, load=%s",
                     (double)s.voltage_v, (double)s.current_a, st);

#ifdef CONFIG_EDGE_NODE_DEBUG_DETAILS
            ESP_LOGI(TAG, "V centre %.3f V | V wave %.1f mV | Vrms %.1f V | "
                          "Vrms before noise removal %.1f V || "
                          "I centre %.3f V | I wave %.1f mV | current %.3f A",
                     (double)s.v_center_v, (double)s.v_wave_mv,
                     (double)s.voltage_v, (double)s.v_before_noise_v,
                     (double)s.i_center_v, (double)s.i_wave_mv,
                     (double)s.current_a);
#endif
        }
    }
}

/* ---------- typed commands for bench tests (CUT / RECONNECT) ---------- */

#ifdef CONFIG_EDGE_NODE_SERIAL_CONSOLE

static void console_task(void *arg)
{
    (void)arg;

    char buf[48];
    size_t n = 0;

    ESP_LOGI(TAG, "Ready. Type CUT or RECONNECT and press Enter.");

    while (true) {
        uint8_t c;
        int got = uart_read_bytes(UART_NUM_0, &c, 1, pdMS_TO_TICKS(100));

        if (got != 1) {
            continue;
        }

        if (c != '\n' && c != '\r') {
            if (n < sizeof(buf) - 1) {
                buf[n++] = (char)toupper(c);
            }
            continue;
        }

        buf[n] = '\0';
        n = 0;

        /* trim spaces */
        char *cmd = buf;
        while (*cmd == ' ') {
            cmd++;
        }
        size_t len = strlen(cmd);
        while (len > 0 && cmd[len - 1] == ' ') {
            cmd[--len] = '\0';
        }

        if (len == 0) {
            continue;
        }

        if (strcmp(cmd, "CUT") == 0) {
            ESP_LOGI(TAG, "ACK: CUT command received");
            edge_node_cut(0, NULL);
        } else if (strcmp(cmd, "RECONNECT") == 0) {
            ESP_LOGI(TAG, "ACK: RECONNECT command received");
            edge_node_reconnect(NULL);
        } else {
            ESP_LOGW(TAG, "Unknown command: %s (use CUT or RECONNECT)", cmd);
        }
    }
}

#endif /* CONFIG_EDGE_NODE_SERIAL_CONSOLE */

esp_err_t edge_node_init(void)
{
    if (s_started) {
        return ESP_OK;
    }

    if (!actuator_hal_is_initialized()) {
        ESP_LOGE(TAG, "Initialise actuator_hal and sensor_hal first.");
        return ESP_ERR_INVALID_STATE;
    }

    s_action_mutex = xSemaphoreCreateMutex();
    if (s_action_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreate(edge_node_task, "edge_node", EDGE_TASK_STACK, NULL,
                    EDGE_TASK_PRIORITY, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

#ifdef CONFIG_EDGE_NODE_SERIAL_CONSOLE
    esp_err_t err = uart_driver_install(UART_NUM_0, 256, 0, 0, NULL, 0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    if (xTaskCreate(console_task, "edge_console", 4096, NULL,
                    EDGE_TASK_PRIORITY - 1, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
#endif

    s_started = true;
    ESP_LOGI(TAG, "Edge node started. Backup trip limit %.1f V (%d readings in a row).",
             (double)EDGE_NODE_VOLTAGE_TRIP_V, EDGE_NODE_OVER_COUNT_NEEDED);

    return ESP_OK;
}
