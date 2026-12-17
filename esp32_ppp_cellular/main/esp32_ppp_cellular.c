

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
#include "edge_node.h"
#include "safety_manager.h"
#include "ota_manager.h"

/* ---------------------------------------------------------
 * Configuration
 * --------------------------------------------------------- */

static const char *TAG = "APP";

#define PPP_WAIT_TIMEOUT_MS          180000
#define SELFTEST_TASK_STACK          12288
#define SELFTEST_TASK_PRIORITY       5

#define HW_START_TASK_STACK           8192
#define HW_START_TASK_PRIORITY        5

#define STATE_REPORT_TASK_STACK       5120
#define STATE_REPORT_TASK_PRIORITY    4

#define STATE_REPORT_POLL_MS          1000
#define STATE_REPORT_INTERVAL_MS      30000

#define STATE_TOPIC_MAX_LENGTH        160
#define STATE_PAYLOAD_MAX_LENGTH      768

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
 * Startup restoration
 *
 * The old Stage 6.8.2 restoration drove the (mock) actuator directly.
 * With the real SSR, every switching decision belongs to the safety
 * manager: safety_manager_startup_restore() runs in app_main() before the
 * network starts. It never depends on PPP, MQTT, DNS or the cloud, and a
 * persisted OFF intent or a latched trip can never be overridden here.
 * --------------------------------------------------------- */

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

    safety_status_t safety;
    safety_manager_get_status(&safety);

    cmd_hardening_status_t hardening;
    cmd_manager_get_hardening_status(&hardening);

    /*
     * Additive hardware-integration fields. Existing fields and their
     * order are unchanged; consumers that do not know these ignore them.
     */
    appended = snprintf(
        payload + used,
        sizeof(payload) - used,

        "\"heap_free\":%lu,"
        "\"sensors_valid\":%s,"
        "\"voltage_v\":%.1f,"
        "\"current_a\":%.3f,"
        "\"trip_latched\":%s,"
        "\"trip_count\":%lu,"
        "\"off_active\":%s,"
        "\"off_expires_at\":%lld,"
        "\"cut_fault\":%s,"
        "\"fw\":\"%s\","
        "\"ota\":\"%s\","
        "\"ota_pct\":%d,"
        "\"auth\":\"%s\","
        "\"auth_rej\":%lu,"
        "\"auth_uns\":%lu,"
        "\"jrn\":%lu"
        "}",

        (unsigned long)heap_free,
        safety.sensors_valid ? "true" : "false",
        (double)safety.voltage_v,
        (double)safety.current_a,
        safety.trip_latched ? "true" : "false",
        (unsigned long)safety.trip_count,
        safety.off_active ? "true" : "false",
        (long long)safety.off_expires_at,
        safety.cut_fault ? "true" : "false",
        ota_manager_fw_version(),
        ota_manager_phase_name(),
        ota_manager_progress_pct(),
        hardening.auth_mode,
        (unsigned long)hardening.auth_rejected,
        (unsigned long)hardening.auth_unsigned,
        (unsigned long)hardening.journal_pending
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
    uint32_t last_change_seq = 0;
    const char *last_ota_phase = ota_manager_phase_name();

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

        /*
         * Hardware integration: report promptly after a command finished,
         * a trip, or an automatic restore, instead of waiting up to 30 s.
         */
        safety_status_t safety_now;
        safety_manager_get_status(&safety_now);

        bool safety_changed =
            (safety_now.change_seq != last_change_seq) &&
            (last_publish_time_ms != 0) &&
            ((now_ms - last_publish_time_ms) >= 1500);

        const char *ota_phase_now = ota_manager_phase_name();
        bool ota_changed =
            (ota_phase_now != last_ota_phase) &&
            (last_publish_time_ms != 0) &&
            ((now_ms - last_publish_time_ms) >= 1500);

        if (new_connection || periodic_report_due || safety_changed || ota_changed) {
            last_change_seq = safety_now.change_seq;
            last_ota_phase = ota_phase_now;

            ESP_LOGI(TAG,
                     "State report trigger: %s",
                     new_connection ?
                     "MQTT connection/reconnection" :
                     (safety_changed ? "safety/actuator change" :
                      (ota_changed ? "firmware update phase change" :
                                     "30-second interval")));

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
     * Startup restoration already happened in app_main() through the
     * safety manager, before the network was started.
     */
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
    ESP_LOGI(TAG, "INTEGRATED FIRMWARE READY");
    ESP_LOGI(TAG, "Physical SSR and voltage/current sensors are active.");
    ESP_LOGI(TAG, "Safety manager: persisted OFF intent, trip latch,");
    ESP_LOGI(TAG, "runtime expiry on trusted time, local over-voltage trip.");
    ESP_LOGI(TAG, "Existing MQTT/command behavior remains enabled.");
    ESP_LOGI(TAG, "==============================================");

    vTaskDelete(NULL);
}

/* ---------------------------------------------------------
 * Hardware start task (steps 2 to 4 of the startup sequence)
 * --------------------------------------------------------- */

static void hardware_start_task(void *arg)
{
    (void)arg;

    esp_err_t err;

    /*
     * Step 2: Initialise the command manager (this also initialises the
     * sensors and takes about 7 s to measure the noise floors with the
     * SSR still OFF), then the edge node (backup trip watcher) and the
     * safety manager, and decide the initial SSR state.
     *
     * This is deliberately done BEFORE net_start(): the noise-floor
     * measurement needs a quiet supply, and local safety must not depend
     * on the network.
     */
    err = cmd_manager_init();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Command manager initialisation failed: %s",
                 esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }

    err = edge_node_init();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Edge node initialisation failed: %s",
                 esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }

    err = safety_manager_init();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Safety manager initialisation failed: %s",
                 esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }

    err = safety_manager_startup_restore();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Startup restoration failed: %s",
                 esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Physical SSR, sensors and safety manager initialised.");

    /*
     * Firmware-update manager. Local safety is already decided above, so a
     * first boot after an update never depends on the network for the SSR.
     * It only inspects the OTA slot/NVS record here; the "new image is
     * healthy" decision waits for MQTT (see ota_manager.c).
     */
    err = ota_manager_init();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA manager initialisation failed: %s", esp_err_to_name(err));
    }

    /*
     * Step 3: Start the existing network manager.
     */
    err = net_start();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "net_start() failed: %s",
                 esp_err_to_name(err));
        vTaskDelete(NULL);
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
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Stage 6 setup task created.");

    vTaskDelete(NULL);
}

/* ---------------------------------------------------------
 * Application entry point
 * --------------------------------------------------------- */

void app_main(void)
{
    /*
     * FIRST action: force the SSR output to its safe OFF level, before
     * NVS, the sensors, the modem or anything else that takes time.
     * (A 10 kOhm pull-down on the SSR input covers the time before this.)
     */
    esp_err_t err = actuator_hal_init();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SSR output initialisation failed: %s. "
                      "Stopping startup.", esp_err_to_name(err));
        return;
    }

    ESP_LOGI(TAG, "==============================================");
    ESP_LOGI(TAG, "ESP32 PPP Cellular Project");
    ESP_LOGI(TAG, "Phase 1: Integrated Physical SSR + Sensors");
    ESP_LOGI(TAG, "==============================================");

    /*
     * Step 1: Initialise NVS.
     * No automatic flash erase is performed.
     */
    err = state_store_init();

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
     * Steps 2 to 4 run in their own task with a large stack: the default
     * main-task stack is small, and the sensor calibration and the first
     * physical switching use float formatting and the ADC driver.
     */
    if (xTaskCreate(
            hardware_start_task,
            "hw_start",
            HW_START_TASK_STACK,
            NULL,
            HW_START_TASK_PRIORITY,
            NULL
        ) != pdPASS) {

        ESP_LOGE(TAG, "Could not create the hardware start task.");
        return;
    }
}
