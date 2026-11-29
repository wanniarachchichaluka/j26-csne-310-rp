
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "net.h"
#include "mqtt_link.h"

#include "state_store.h"
#include "cmd_manager.h"
#include "actuator_hal.h"

/* ---------------------------------------------------------
 * Configuration
 * --------------------------------------------------------- */

static const char *TAG = "APP";

#define PPP_WAIT_TIMEOUT_MS          180000
#define SELFTEST_TASK_STACK          12288
#define SELFTEST_TASK_PRIORITY       5

#define STATE_REPORT_TASK_STACK       5120
#define STATE_REPORT_TASK_PRIORITY    4

#define STATE_REPORT_POLL_MS          1000
#define STATE_REPORT_INTERVAL_MS      30000

#define STATE_TOPIC_MAX_LENGTH        160
#define STATE_PAYLOAD_MAX_LENGTH      512

/* ---------------------------------------------------------
 * Reset reason helper
 * --------------------------------------------------------- */

static const char *get_reset_reason_name(void)
{
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:   return "POWERON_RESET";
        case ESP_RST_EXT:       return "EXT_RESET";
        case ESP_RST_SW:        return "SW_RESET";
        case ESP_RST_PANIC:     return "PANIC_RESET";
        case ESP_RST_INT_WDT:   return "INT_WDT_RESET";
        case ESP_RST_TASK_WDT:  return "TASK_WDT_RESET";
        case ESP_RST_WDT:       return "WDT_RESET";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP_RESET";
        case ESP_RST_BROWNOUT:  return "BROWNOUT_RESET";
        case ESP_RST_SDIO:      return "SDIO_RESET";
        default:                return "UNKNOWN_RESET";
    }
}

/* ---------------------------------------------------------
 * Stage 6.8.2: Expiry-aware startup restoration
 * --------------------------------------------------------- */

static void keep_actuator_on(const char *reason)
{
    ESP_LOGW(TAG,
             "SAFE STARTUP: keeping actuator ON | reason=%s",
             reason);

    esp_err_t err =
        actuator_hal_set_state(ACTUATOR_STATE_ON);

    if (err != ESP_OK) {
        ESP_LOGE(TAG,
                 "Could not set mock actuator ON: %s",
                 esp_err_to_name(err));
        return;
    }

    actuator_state_t actual_state = ACTUATOR_STATE_OFF;

    err = actuator_hal_get_state(&actual_state);

    if (err != ESP_OK || actual_state != ACTUATOR_STATE_ON) {
        ESP_LOGE(TAG,
                 "SAFE STARTUP actuator ON readback failed.");
    } else {
        ESP_LOGI(TAG,
                 "Safe startup actuator state verified: ON");
    }
}

static void restore_last_confirmed_state(void)
{
    ESP_LOGI(TAG, "==============================================");
    ESP_LOGI(TAG, "STAGE 6.8.2: EXPIRY-AWARE STARTUP RESTORATION");
    ESP_LOGI(TAG, "Initial actuator state: ON");
    ESP_LOGI(TAG, "==============================================");

    /*
     * The mock actuator was initialised ON by cmd_manager_init().
     * Keep ON unless every restoration check succeeds.
     */

    if (!net_time_is_trusted()) {
        keep_actuator_on("time_untrusted");
        return;
    }

    int64_t now_utc = 0;

    esp_err_t err = net_get_trusted_utc_time(&now_utc);

    if (err != ESP_OK || now_utc <= 0) {
        keep_actuator_on("trusted_time_unavailable");
        return;
    }

    ESP_LOGI(TAG,
             "Trusted UTC available for restoration: %lld",
             (long long)now_utc);

    state_store_command_t saved_command = {0};

    err = state_store_load_last_confirmed(&saved_command);

    if (err != ESP_OK) {
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            keep_actuator_on("no_saved_command");
        } else {
            ESP_LOGE(TAG,
                     "NVS restoration read failed: %s",
                     esp_err_to_name(err));

            keep_actuator_on("nvs_read_error");
        }

        return;
    }

    ESP_LOGI(TAG, "Saved command loaded from NVS.");
    ESP_LOGI(TAG, "Command ID: %s", saved_command.command_id);
    ESP_LOGI(TAG,
             "Saved desired state: %s",
             saved_command.desired_on ? "ON" : "OFF");
    ESP_LOGI(TAG,
             "Saved expiry UTC: %lld",
             (long long)saved_command.expires_at);

    /*
     * Validate the saved record before applying it.
     */
    size_t id_length = strnlen(
        saved_command.command_id,
        sizeof(saved_command.command_id)
    );

    if (id_length == 0 ||
        id_length > STATE_STORE_COMMAND_ID_MAX_LENGTH ||
        saved_command.expires_at <= 0) {

        keep_actuator_on("invalid_saved_record");
        return;
    }

    /*
     * Expired commands must never restore OFF.
     */
    if (now_utc >= saved_command.expires_at) {
        ESP_LOGW(TAG,
                 "Saved command has expired. "
                 "Current UTC=%lld expiry UTC=%lld",
                 (long long)now_utc,
                 (long long)saved_command.expires_at);

        keep_actuator_on("saved_command_expired");
        return;
    }

    /*
     * All checks passed.
     * Apply the saved confirmed state.
     */
    actuator_state_t desired_state =
        saved_command.desired_on ?
        ACTUATOR_STATE_ON :
        ACTUATOR_STATE_OFF;

    ESP_LOGI(TAG,
             "Restoring unexpired confirmed state: %s",
             saved_command.desired_on ? "ON" : "OFF");

    err = actuator_hal_set_state(desired_state);

    if (err != ESP_OK) {
        ESP_LOGE(TAG,
                 "Saved state restoration failed: %s",
                 esp_err_to_name(err));

        keep_actuator_on("actuator_set_error");
        return;
    }

    /*
     * Read back the actuator state.
     */
    actuator_state_t actual_state = ACTUATOR_STATE_ON;

    err = actuator_hal_get_state(&actual_state);

    if (err != ESP_OK || actual_state != desired_state) {
        ESP_LOGE(TAG,
                 "Restoration readback mismatch.");

        keep_actuator_on("actuator_readback_mismatch");
        return;
    }

    ESP_LOGI(TAG, "==============================================");
    ESP_LOGI(TAG, "STARTUP RESTORATION SUCCESSFUL");
    ESP_LOGI(TAG, "Command ID: %s", saved_command.command_id);
    ESP_LOGI(TAG,
             "Restored state: %s",
             saved_command.desired_on ? "ON" : "OFF");
    ESP_LOGI(TAG,
             "Command expires at UTC: %lld",
             (long long)saved_command.expires_at);
    ESP_LOGI(TAG, "Actuator readback: VERIFIED");
    ESP_LOGI(TAG, "==============================================");
}

/* ---------------------------------------------------------
 * State reporting
 * --------------------------------------------------------- */

static char s_state_topic[STATE_TOPIC_MAX_LENGTH] = {0};

static bool s_state_reporter_started = false;

static esp_err_t publish_device_state(void)
{
    if (s_state_topic[0] == '\0') {
        ESP_LOGE(TAG, "Cannot publish state: state topic unavailable.");
        return ESP_ERR_INVALID_STATE;
    }

    if (!mqtt_link_is_connected()) {
        ESP_LOGW(TAG, "State publication skipped: MQTT disconnected.");
        return ESP_ERR_INVALID_STATE;
    }

    const char *device_id = mqtt_link_get_device_id();

    if (device_id == NULL || device_id[0] == '\0') {
        ESP_LOGE(TAG, "State publication failed: device ID unavailable.");
        return ESP_FAIL;
    }

    cmd_manager_report_state_t report = {0};

    esp_err_t err = cmd_manager_get_report_state(&report);

    if (err != ESP_OK) {
        ESP_LOGE(TAG,
                 "Could not obtain command state snapshot: %s",
                 esp_err_to_name(err));
        return err;
    }

    uint32_t boot_count = 0;

    err = state_store_get_boot_count(&boot_count);

    if (err != ESP_OK) {
        ESP_LOGE(TAG,
                 "Could not read boot count for state report: %s",
                 esp_err_to_name(err));
        return err;
    }

    int64_t uptime_us = esp_timer_get_time();

    uint64_t uptime_s =
        (uptime_us > 0) ?
        ((uint64_t)uptime_us / 1000000ULL) :
        0ULL;

    int csq = net_get_rssi();

    bool signal_available = (csq >= 0 && csq <= 31);

    int rssi_dbm = 0;

    if (signal_available) {
        rssi_dbm = -113 + (2 * csq);
    }

    const char *actual_state_json = "null";

    if (report.actual_state_available) {
        actual_state_json =
            report.actual_on ? "\"ON\"" : "\"OFF\"";
    }

    const char *desired_state_json = "null";

    if (report.desired_state_available) {
        desired_state_json =
            report.desired_on ? "\"ON\"" : "\"OFF\"";
    }

    char command_id_json[
        CMD_MANAGER_REPORT_COMMAND_ID_MAX_LENGTH + 4
    ];

    if (report.last_command_id[0] != '\0') {
        snprintf(
            command_id_json,
            sizeof(command_id_json),
            "\"%s\"",
            report.last_command_id
        );
    } else {
        snprintf(
            command_id_json,
            sizeof(command_id_json),
            "null"
        );
    }

    const char *last_result =
        (report.last_result[0] != '\0') ?
        report.last_result :
        "NONE";

    const char *reset_reason = get_reset_reason_name();

    uint32_t heap_free = esp_get_free_heap_size();

    char payload[STATE_PAYLOAD_MAX_LENGTH];

    int written = snprintf(
        payload,
        sizeof(payload),

        "{"
            "\"device_id\":\"%s\","
            "\"actual_state\":%s,"
            "\"desired_state\":%s,"
            "\"last_command_id\":%s,"
            "\"last_result\":\"%s\","
            "\"boot_count\":%lu,"
            "\"reset_reason\":\"%s\","
            "\"uptime_s\":%llu,"
            "\"csq\":",

        device_id,
        actual_state_json,
        desired_state_json,
        command_id_json,
        last_result,
        (unsigned long)boot_count,
        reset_reason,
        (unsigned long long)uptime_s
    );

    if (written < 0 || written >= sizeof(payload)) {
        ESP_LOGE(TAG, "State JSON construction failed.");
        return ESP_ERR_INVALID_SIZE;
    }

    size_t used = (size_t)written;

    int appended;

    if (signal_available) {
        appended = snprintf(
            payload + used,
            sizeof(payload) - used,

            "%d,"
            "\"rssi_dbm\":%d,",

            csq,
            rssi_dbm
        );
    } else {
        appended = snprintf(
            payload + used,
            sizeof(payload) - used,

            "null,"
            "\"rssi_dbm\":null,"
        );
    }

    if (appended < 0 ||
        (size_t)appended >= sizeof(payload) - used) {
        ESP_LOGE(TAG, "State signal JSON construction failed.");
        return ESP_ERR_INVALID_SIZE;
    }

    used += (size_t)appended;

    appended = snprintf(
        payload + used,
        sizeof(payload) - used,

        "\"heap_free\":%lu"
        "}",

        (unsigned long)heap_free
    );

    if (appended < 0 ||
        (size_t)appended >= sizeof(payload) - used) {
        ESP_LOGE(TAG, "State heap JSON construction failed.");
        return ESP_ERR_INVALID_SIZE;
    }

    ESP_LOGI(TAG, "==============================================");
    ESP_LOGI(TAG, "PUBLISHING RETAINED DEVICE STATE");
    ESP_LOGI(TAG, "Topic : %s", s_state_topic);
    ESP_LOGI(TAG, "State : %s", payload);
    ESP_LOGI(TAG, "QoS   : 1");
    ESP_LOGI(TAG, "Retain: true");

    int msg_id = mqtt_link_publish(
        s_state_topic,
        payload,
        1,
        true
    );

    if (msg_id < 0) {
        ESP_LOGE(TAG, "Retained state publish request failed.");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG,
             "Retained state publish queued; message ID=%d",
             msg_id);

    ESP_LOGI(TAG, "==============================================");

    return ESP_OK;
}

/* ---------------------------------------------------------
 * State reporter task
 * --------------------------------------------------------- */

static void state_report_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "Stage 6.7 retained state reporter started.");

    uint32_t last_seen_connect_count = 0;

    int64_t last_publish_time_ms = 0;

    while (true) {
        if (!mqtt_link_is_connected()) {
            vTaskDelay(pdMS_TO_TICKS(STATE_REPORT_POLL_MS));
            continue;
        }

        uint32_t connect_count = mqtt_link_get_connect_count();

        int64_t now_ms = esp_timer_get_time() / 1000;

        bool new_connection =
            (connect_count != last_seen_connect_count);

        bool periodic_report_due =
            (last_publish_time_ms == 0) ||
            ((now_ms - last_publish_time_ms) >=
             STATE_REPORT_INTERVAL_MS);

        if (new_connection || periodic_report_due) {
            ESP_LOGI(TAG,
                     "State report trigger: %s",
                     new_connection ?
                     "MQTT connection/reconnection" :
                     "30-second interval");

            esp_err_t err = publish_device_state();

            if (new_connection) {
                last_seen_connect_count = connect_count;
            }

            last_publish_time_ms = now_ms;

            if (err == ESP_OK) {
                ESP_LOGI(TAG, "Stage 6.7 state report queued.");
            } else {
                ESP_LOGW(TAG,
                         "Stage 6.7 state report was not queued.");
            }
        }

        vTaskDelay(pdMS_TO_TICKS(STATE_REPORT_POLL_MS));
    }
}

/* ---------------------------------------------------------
 * Start state reporter
 * --------------------------------------------------------- */

static esp_err_t start_state_reporter(void)
{
    if (s_state_reporter_started) {
        return ESP_OK;
    }

    const char *prefix = mqtt_link_get_topic_prefix();

    if (prefix == NULL || prefix[0] == '\0') {
        ESP_LOGE(TAG, "Cannot create state topic: MQTT prefix unavailable.");
        return ESP_FAIL;
    }

    int written = snprintf(
        s_state_topic,
        sizeof(s_state_topic),
        "%s/state",
        prefix
    );

    if (written < 0 || written >= sizeof(s_state_topic)) {
        ESP_LOGE(TAG, "State topic is too long.");
        return ESP_ERR_INVALID_SIZE;
    }

    ESP_LOGI(TAG, "Retained state topic: %s", s_state_topic);

    if (xTaskCreate(
            state_report_task,
            "state_report",
            STATE_REPORT_TASK_STACK,
            NULL,
            STATE_REPORT_TASK_PRIORITY,
            NULL
        ) != pdPASS) {

        ESP_LOGE(TAG, "Could not create state reporter task.");
        return ESP_ERR_NO_MEM;
    }

    s_state_reporter_started = true;

    ESP_LOGI(TAG, "Stage 6.7 state reporter task created.");

    return ESP_OK;
}

/* ---------------------------------------------------------
 * MQTT message callback
 * --------------------------------------------------------- */

static void mqtt_message_callback(
    const char *topic,
    const char *payload,
    size_t payload_len
)
{
    if (topic == NULL || payload == NULL) {
        return;
    }

    ESP_LOGI(TAG, "==============================================");
    ESP_LOGI(TAG, "MQTT MESSAGE RECEIVED BY ESP32");
    ESP_LOGI(TAG, "Receive topic : %s", topic);
    ESP_LOGI(TAG, "Payload length: %u bytes", (unsigned)payload_len);
    ESP_LOGI(TAG, "Received data : %s", payload);
    ESP_LOGI(TAG, "==============================================");

    cmd_manager_handle_mqtt_message(
        topic,
        payload,
        payload_len
    );

    if (strcmp(topic, mqtt_link_get_topic_in()) == 0) {
        const char *out_topic = mqtt_link_get_topic_out();

        ESP_LOGI(TAG, "MQTT ECHO PUBLISH");
        ESP_LOGI(TAG, "Destination topic: %s", out_topic);
        ESP_LOGI(TAG, "Outgoing payload : %s", payload);
        ESP_LOGI(TAG, "QoS              : 1");
        ESP_LOGI(TAG, "Retain            : false");

        int msg_id = mqtt_link_publish(
            out_topic,
            payload,
            1,
            false
        );

        if (msg_id >= 0) {
            ESP_LOGI(TAG,
                     "Echo publish queued; message ID=%d",
                     msg_id);

            ESP_LOGI(TAG,
                     "Awaiting MQTT broker acknowledgement for message ID=%d",
                     msg_id);
        } else {
            ESP_LOGE(TAG, "Echo publish request failed");
        }

        ESP_LOGI(TAG, "==============================================");
    }
}

/* ---------------------------------------------------------
 * Network and MQTT startup task
 * --------------------------------------------------------- */

static void stage6_start_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "Waiting for PPP IP acquisition...");

    esp_err_t err = net_wait_up(PPP_WAIT_TIMEOUT_MS);

    if (err != ESP_OK) {
        ESP_LOGE(TAG,
                 "PPP did not become ready within %u ms: %s",
                 (unsigned)PPP_WAIT_TIMEOUT_MS,
                 esp_err_to_name(err));

        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "PPP is UP.");

    ESP_LOGI(TAG, "Running the existing network and HTTPS self-test.");

    err = net_selftest_run();

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "NETWORK AND HTTPS SELF-TEST PASSED");
        ESP_LOGI(TAG, "DNS, HTTP, SNTP and HTTPS checks passed.");
    } else {
        ESP_LOGE(TAG, "NETWORK AND HTTPS SELF-TEST FAILED");

        ESP_LOGW(TAG,
                 "Starting MQTT because PPP is available; "
                 "review the network test failure separately.");
    }

    /*
     * Stage 6.8.2:
     * Restore the saved state after the SNTP attempt,
     * but BEFORE MQTT command subscriptions are registered.
     */
    restore_last_confirmed_state();

    mqtt_link_set_message_cb(mqtt_message_callback);

    ESP_LOGI(TAG, "Starting the continuous MQTT link service.");

    err = mqtt_link_start();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mqtt_link_start failed: %s",
                 esp_err_to_name(err));

        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "MQTT service started.");

    err = cmd_manager_start_mqtt();

    if (err != ESP_OK) {
        ESP_LOGE(TAG,
                 "Command MQTT subscription setup failed: %s",
                 esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "Command and debug MQTT subscriptions registered.");
    }

    err = start_state_reporter();

    if (err != ESP_OK) {
        ESP_LOGE(TAG,
                 "Could not start retained state reporter: %s",
                 esp_err_to_name(err));
    }

    ESP_LOGI(TAG, "Device ID: %s", mqtt_link_get_device_id());
    ESP_LOGI(TAG, "Topic prefix: %s", mqtt_link_get_topic_prefix());
    ESP_LOGI(TAG, "MQTT input topic: %s", mqtt_link_get_topic_in());
    ESP_LOGI(TAG, "MQTT output topic: %s", mqtt_link_get_topic_out());
    ESP_LOGI(TAG, "MQTT heartbeat topic: %s", mqtt_link_get_topic_hb());

    ESP_LOGI(TAG, "MQTT retained status topic: %s",
             mqtt_link_get_status_topic());

    ESP_LOGI(TAG, "MQTT retained state topic: %s", s_state_topic);

    ESP_LOGI(TAG,
             "MQTT Last Will: retained 'offline', QoS 1; "
             "connected status: retained 'online', QoS 1");

    ESP_LOGI(TAG, "==============================================");
    ESP_LOGI(TAG, "STAGE 6.8.2 STARTUP RESTORATION READY");
    ESP_LOGI(TAG, "Expiry-aware saved-state restoration enabled.");
    ESP_LOGI(TAG, "Untrusted time or expired command: safe ON.");
    ESP_LOGI(TAG, "Actuator and sensor: mock HAL only.");
    ESP_LOGI(TAG, "No physical GPIO or SSR control is configured.");
    ESP_LOGI(TAG, "Existing Stage 5 MQTT behavior remains enabled.");
    ESP_LOGI(TAG, "==============================================");

    vTaskDelete(NULL);
}

/* ---------------------------------------------------------
 * Application entry point
 * --------------------------------------------------------- */

void app_main(void)
{
    ESP_LOGI(TAG, "==============================================");
    ESP_LOGI(TAG, "ESP32 PPP Cellular Project");
    ESP_LOGI(TAG, "Phase 1 / Stage 6.8.2: Expiry-Aware Recovery");
    ESP_LOGI(TAG, "==============================================");

    /*
     * Step 1: Initialise NVS.
     * No automatic flash erase is performed.
     */
    esp_err_t err = state_store_init();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "State store initialisation failed: %s",
                 esp_err_to_name(err));

        ESP_LOGE(TAG,
                 "Stopping startup rather than erasing or "
                 "overwriting persistent storage.");

        return;
    }

    uint32_t boot_count = 0;

    err = state_store_get_boot_count(&boot_count);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not read boot count: %s",
                 esp_err_to_name(err));
        return;
    }

    ESP_LOGI(TAG, "Persistent boot count: %lu",
             (unsigned long)boot_count);

    /*
     * Step 2: Initialise mock hardware interfaces
     * and the command manager.
     *
     * Mock actuator starts ON.
     */
    err = cmd_manager_init();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Command manager initialisation failed: %s",
                 esp_err_to_name(err));
        return;
    }

    ESP_LOGI(TAG, "Stage 6 mock interfaces initialised.");

    /*
     * Step 3: Start the existing network manager.
     */
    err = net_start();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "net_start() failed: %s",
                 esp_err_to_name(err));
        return;
    }

    ESP_LOGI(TAG, "Network manager started.");

    /*
     * Step 4: Start PPP wait, network self-test,
     * state restoration and MQTT startup.
     */
    if (xTaskCreate(
            stage6_start_task,
            "stage6_start",
            SELFTEST_TASK_STACK,
            NULL,
            SELFTEST_TASK_PRIORITY,
            NULL
        ) != pdPASS) {

        ESP_LOGE(TAG, "Could not create the Stage 6 setup task.");
        return;
    }

    ESP_LOGI(TAG, "Stage 6 setup task created.");
}
