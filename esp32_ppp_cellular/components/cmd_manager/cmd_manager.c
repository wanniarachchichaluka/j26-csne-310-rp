
#include "cmd_manager.h"

#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"

#include "actuator_hal.h"
#include "sensor_hal.h"
#include "state_store.h"
#include "safety_manager.h"
#include "ota_manager.h"

#include "mqtt_link.h"
#include "cmd_auth.h"
#include "evt_journal.h"
#include "net.h"

#include "esp_log.h"

#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/queue.h"
#include "freertos/task.h"

/* Configuration */

#define CMD_QUEUE_LENGTH               8
#define CMD_MAX_PAYLOAD_LENGTH         1024
#define CMD_MANAGER_TASK_STACK         8192   /* integration: was 6144 */
#define CMD_MANAGER_TASK_PRIORITY         5

#define CMD_ID_MAX_LENGTH                39
#define CMD_TOPIC_MAX_LENGTH            160

/* Internal definitions */

static const char *TAG = "CMD_MANAGER";

typedef enum {
    MESSAGE_TYPE_COMMAND = 0,
    MESSAGE_TYPE_DEBUG
} message_type_t;

typedef struct {
    message_type_t type;
    size_t payload_len;
    bool payload_too_large;
    char payload[CMD_MAX_PAYLOAD_LENGTH + 1];
} queued_message_t;

/* Internal state */

static bool s_initialized = false;
static bool s_mqtt_started = false;

static QueueHandle_t s_message_queue = NULL;

static char s_command_topic[CMD_TOPIC_MAX_LENGTH];
static char s_debug_topic[CMD_TOPIC_MAX_LENGTH];
static char s_ack_topic[CMD_TOPIC_MAX_LENGTH];
static char s_event_topic[CMD_TOPIC_MAX_LENGTH];

static uint32_t s_rejected_count = 0;
static uint32_t s_accepted_count = 0;
static uint32_t s_dropped_count = 0;
static uint32_t s_ack_count = 0;

/* Stage 6.7 reporting state */

static portMUX_TYPE s_report_mux = portMUX_INITIALIZER_UNLOCKED;

static bool s_report_desired_available = false;
static bool s_report_desired_on = true;

static char s_report_command_id[
    CMD_MANAGER_REPORT_COMMAND_ID_MAX_LENGTH + 1
] = "";

static char s_report_last_result[
    CMD_MANAGER_REPORT_RESULT_MAX_LENGTH + 1
] = "NONE";

/* Reporting helpers */

static void update_report_command(
    const char *command_id,
    bool desired_on,
    const char *result
)
{
    taskENTER_CRITICAL(&s_report_mux);

    if (command_id != NULL) {
        snprintf(
            s_report_command_id,
            sizeof(s_report_command_id),
            "%s",
            command_id
        );
    }

    s_report_desired_available = true;
    s_report_desired_on = desired_on;

    if (result != NULL) {
        snprintf(
            s_report_last_result,
            sizeof(s_report_last_result),
            "%s",
            result
        );
    }

    taskEXIT_CRITICAL(&s_report_mux);
}

static void update_report_result(const char *result)
{
    if (result == NULL) {
        return;
    }

    taskENTER_CRITICAL(&s_report_mux);

    snprintf(
        s_report_last_result,
        sizeof(s_report_last_result),
        "%s",
        result
    );

    taskEXIT_CRITICAL(&s_report_mux);
}

/* State helpers */

static const char *actuator_state_name(actuator_state_t state)
{
    return (state == ACTUATOR_STATE_ON) ? "ON" : "OFF";
}

/* Command ID validation */

static bool is_valid_command_id(const char *command_id)
{
    if (command_id == NULL) {
        return false;
    }

    size_t length = strlen(command_id);

    if (length == 0 || length > CMD_ID_MAX_LENGTH) {
        return false;
    }

    for (size_t i = 0; i < length; i++) {
        char c = command_id[i];

        bool valid =
            (c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') ||
            c == '.' ||
            c == '_' ||
            c == '-';

        if (!valid) {
            return false;
        }
    }

    return true;
}

/* JSON integer validation */

static bool get_json_integer(
    const cJSON *object,
    const char *field_name,
    int64_t *value
)
{
    if (object == NULL || field_name == NULL || value == NULL) {
        return false;
    }

    const cJSON *item =
        cJSON_GetObjectItemCaseSensitive(object, field_name);

    if (!cJSON_IsNumber(item)) {
        return false;
    }

    double number = item->valuedouble;

    if (!isfinite(number) ||
        number < 0.0 ||
        number >= 9223372036854775808.0 ||
        number != (double)(int64_t)number) {
        return false;
    }

    *value = (int64_t)number;
    return true;
}

/* Strict JSON parsing */

static cJSON *parse_json_strict(
    const char *payload,
    size_t payload_len
)
{
    if (payload == NULL || payload_len == 0) {
        return NULL;
    }

    const char *parse_end = NULL;

    cJSON *root = cJSON_ParseWithLengthOpts(
        payload,
        payload_len,
        &parse_end,
        false
    );

    if (root == NULL || parse_end == NULL) {
        if (root != NULL) {
            cJSON_Delete(root);
        }
        return NULL;
    }

    const char *end = payload + payload_len;

    while (parse_end < end) {
        if (!isspace((unsigned char)*parse_end)) {
            cJSON_Delete(root);
            return NULL;
        }
        parse_end++;
    }

    return root;
}

/* ACK publication */

static int publish_command_ack(const char *command_id)
{
    if (command_id == NULL || s_ack_topic[0] == '\0') {
        ESP_LOGE(TAG, "ACK publish failed: invalid command ID or topic.");
        return -1;
    }

    const char *device_id = mqtt_link_get_device_id();

    if (device_id == NULL || device_id[0] == '\0') {
        ESP_LOGE(TAG, "ACK publish failed: device ID unavailable.");
        return -1;
    }

    uint32_t start_ms = esp_log_timestamp();

    cJSON *ack = cJSON_CreateObject();

    if (ack == NULL) {
        return -1;
    }

    bool json_ok =
        cJSON_AddStringToObject(ack, "command_id", command_id) != NULL &&
        cJSON_AddStringToObject(ack, "device_id", device_id) != NULL &&
        cJSON_AddStringToObject(ack, "status", "ACKNOWLEDGED") != NULL &&
        cJSON_AddNumberToObject(
            ack, "t_ms", (double)esp_log_timestamp()
        ) != NULL;

    if (!json_ok) {
        cJSON_Delete(ack);
        return -1;
    }

    char *payload = cJSON_PrintUnformatted(ack);
    cJSON_Delete(ack);

    if (payload == NULL) {
        return -1;
    }

    int msg_id = mqtt_link_publish(
        s_ack_topic,
        payload,
        1,
        false
    );

    cJSON_free(payload);

    uint32_t elapsed_ms = esp_log_timestamp() - start_ms;

    if (msg_id < 0) {
        ESP_LOGE(TAG, "ACKNOWLEDGEMENT PUBLISH FAILED | id=%s",
                 command_id);
        return -1;
    }

    s_ack_count++;

    ESP_LOGI(TAG,
             "ACK queued | id=%s | msg_id=%d | device_ms=%lu",
             command_id,
             msg_id,
             (unsigned long)elapsed_ms);

    return msg_id;
}

/* Event publication */

/*
 * Optional physical evidence (hardware integration) is added to the event
 * as extra fields. The mandatory fields are unchanged; the backend ignores
 * fields it does not know and keeps the full payload in its events table.
 */
static float round_to(float value, float scale)
{
    return (float)((int)(value * scale + (value >= 0.0f ? 0.5f : -0.5f))) / scale;
}

static int publish_command_event(
    const char *command_id,
    const char *status,
    const char *actual_state,
    const char *reason,
    const safety_exec_result_t *evidence
)
{
    if (command_id == NULL ||
        status == NULL ||
        s_event_topic[0] == '\0') {
        return -1;
    }

    const char *device_id = mqtt_link_get_device_id();

    if (device_id == NULL || device_id[0] == '\0') {
        return -1;
    }

    cJSON *event = cJSON_CreateObject();

    if (event == NULL) {
        return -1;
    }

    bool json_ok =
        cJSON_AddStringToObject(event, "command_id", command_id) != NULL &&
        cJSON_AddStringToObject(event, "device_id", device_id) != NULL &&
        cJSON_AddStringToObject(event, "status", status) != NULL &&
        cJSON_AddNumberToObject(
            event, "t_ms", (double)esp_log_timestamp()
        ) != NULL;

    if (actual_state != NULL) {
        json_ok = json_ok &&
            (cJSON_AddStringToObject(
                event, "actual_state", actual_state
            ) != NULL);
    }

    if (reason != NULL) {
        json_ok = json_ok &&
            (cJSON_AddStringToObject(
                event, "reason", reason
            ) != NULL);
    }

    if (evidence != NULL && evidence->evidence != NULL) {
        json_ok = json_ok &&
            cJSON_AddStringToObject(
                event, "evidence", evidence->evidence) != NULL &&
            cJSON_AddNumberToObject(
                event, "voltage_v",
                (double)round_to(evidence->voltage_v, 10.0f)) != NULL &&
            cJSON_AddNumberToObject(
                event, "current_before_a",
                (double)round_to(evidence->current_before_a, 1000.0f)) != NULL &&
            cJSON_AddNumberToObject(
                event, "current_after_a",
                (double)round_to(evidence->current_after_a, 1000.0f)) != NULL &&
            cJSON_AddNumberToObject(
                event, "attempts", (double)evidence->attempts) != NULL;
    }

    if (!json_ok) {
        cJSON_Delete(event);
        return -1;
    }

    char *payload = cJSON_PrintUnformatted(event);
    cJSON_Delete(event);

    if (payload == NULL) {
        return -1;
    }

    int msg_id = mqtt_link_publish(
        s_event_topic,
        payload,
        1,
        false
    );

    cJSON_free(payload);

    if (msg_id >= 0) {
        ESP_LOGI(TAG,
                 "Event queued | id=%s | status=%s | msg_id=%d",
                 command_id,
                 status,
                 msg_id);
    }

    return msg_id;
}

/*
 * Stage 6.8.1:
 * Save only after actuator readback and sensor confirmation.
 *
 * Then immediately load the NVS record and verify all fields.
 */

static bool save_and_verify_confirmed_command(
    const char *command_id,
    bool desired_on,
    int64_t expires_at
)
{
    state_store_command_t command = {0};

    snprintf(
        command.command_id,
        sizeof(command.command_id),
        "%s",
        command_id
    );

    command.desired_on = desired_on;
    command.expires_at = expires_at;

    ESP_LOGI(TAG, "==============================================");
    ESP_LOGI(TAG, "STAGE 6.8.1: SAVING CONFIRMED COMMAND TO NVS");
    ESP_LOGI(TAG, "Command ID: %s", command.command_id);
    ESP_LOGI(TAG, "Desired state: %s", desired_on ? "ON" : "OFF");
    ESP_LOGI(TAG, "Expiry UTC: %lld", (long long)expires_at);

    esp_err_t err = state_store_save_last_confirmed(&command);

    if (err != ESP_OK) {
        ESP_LOGE(TAG,
                 "NVS SAVE FAILED | id=%s | error=%s",
                 command_id,
                 esp_err_to_name(err));
        return false;
    }

    ESP_LOGI(TAG, "NVS save operation completed.");

    state_store_command_t saved = {0};

    err = state_store_load_last_confirmed(&saved);

    if (err != ESP_OK) {
        ESP_LOGE(TAG,
                 "NVS READBACK FAILED | id=%s | error=%s",
                 command_id,
                 esp_err_to_name(err));
        return false;
    }

    bool matches =
        strcmp(saved.command_id, command.command_id) == 0 &&
        saved.desired_on == command.desired_on &&
        saved.expires_at == command.expires_at;

    ESP_LOGI(TAG, "NVS READBACK:");
    ESP_LOGI(TAG, "Command ID: %s", saved.command_id);
    ESP_LOGI(TAG, "Desired state: %s",
             saved.desired_on ? "ON" : "OFF");
    ESP_LOGI(TAG, "Expiry UTC: %lld", (long long)saved.expires_at);

    if (!matches) {
        ESP_LOGE(TAG, "NVS READBACK MISMATCH.");
        return false;
    }

    ESP_LOGI(TAG, "NVS SAVE AND READBACK VERIFIED.");
    ESP_LOGI(TAG, "==============================================");

    return true;
}

/* Physical actuator execution and confirmation */

static void execute_command(
    const char *command_id,
    actuator_state_t desired_state,
    int64_t expires_at
)
{
    bool desired_on = (desired_state == ACTUATOR_STATE_ON);

    ESP_LOGI(TAG, "EXECUTING COMMAND ON THE PHYSICAL SSR");
    ESP_LOGI(TAG, "Command ID: %s", command_id);
    ESP_LOGI(TAG, "Requested: %s", actuator_state_name(desired_state));

    /*
     * All physical switching and verification is owned by the safety
     * manager: persisted OFF intent, SSR switching, current/voltage
     * evidence, trip latch. The ACK has already been published.
     */
    safety_exec_result_t res;

    safety_manager_execute_command(command_id, desired_on, expires_at, &res);

    const char *actual_name = res.actual_on ? "ON" : "OFF";

    if (!res.output_driven) {
        update_report_command(command_id, desired_on, "FAILED");

        publish_command_event(
            command_id,
            "FAILED",
            actual_name,
            res.reason != NULL ? res.reason : "actuator_error",
            &res
        );
        return;
    }

    update_report_command(command_id, desired_on, "EXECUTED");

    ESP_LOGI(TAG,
             "COMMAND EXECUTED | id=%s | actual_state=%s",
             command_id,
             actual_name);

    publish_command_event(command_id, "EXECUTED", actual_name, NULL, NULL);

    if (!res.confirmed) {
        update_report_result("FAILED");

        ESP_LOGE(TAG,
                 "PHYSICAL VERIFICATION FAILED | id=%s | reason=%s",
                 command_id,
                 res.reason != NULL ? res.reason : "unknown");

        publish_command_event(
            command_id,
            "FAILED",
            actual_name,
            res.reason != NULL ? res.reason : "verification_failed",
            &res
        );
        return;
    }

    /*
     * Persistence happens only after successful physical confirmation.
     */

    if (!save_and_verify_confirmed_command(
            command_id,
            desired_on,
            expires_at)) {

        update_report_result("PERSISTENCE_FAILED");

        ESP_LOGE(TAG,
                 "COMMAND PHYSICALLY CONFIRMED BUT NVS PERSISTENCE FAILED "
                 "| id=%s",
                 command_id);

        publish_command_event(
            command_id,
            "FAILED",
            actual_name,
            "persistence_error",
            &res
        );
        return;
    }

    update_report_result("CONFIRMED");

    ESP_LOGI(TAG,
             "COMMAND CONFIRMED AND SAVED | id=%s | state=%s | evidence=%s",
             command_id,
             actual_name,
             res.evidence != NULL ? res.evidence : "none");

    publish_command_event(command_id, "CONFIRMED", actual_name, NULL, &res);
}

/* Rejection reporting */

static void reject_command(
    const char *command_id,
    const char *reason
)
{
    s_rejected_count++;

    ESP_LOGW(TAG,
             "COMMAND REJECTED | id=%s | reason=%s | rejected_total=%lu",
             command_id != NULL ? command_id : "unavailable",
             reason,
             (unsigned long)s_rejected_count);

    actuator_state_t state = ACTUATOR_STATE_ON;

    if (actuator_hal_get_state(&state) == ESP_OK) {
        ESP_LOGI(TAG,
                 "Actuator unchanged after rejection: %s",
                 actuator_state_name(state));
    }
}

/* Command validation and processing */

static void validate_command(
    const char *payload,
    size_t payload_len
)
{
    if (payload_len > CMD_MAX_PAYLOAD_LENGTH) {
        reject_command(NULL, "payload_too_large");
        return;
    }

    cJSON *root = parse_json_strict(payload, payload_len);

    if (root == NULL) {
        reject_command(NULL, "invalid_json");
        return;
    }

    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        reject_command(NULL, "invalid_json_root");
        return;
    }

    const cJSON *id_item =
        cJSON_GetObjectItemCaseSensitive(root, "command_id");

    if (!cJSON_IsString(id_item) || id_item->valuestring == NULL) {
        cJSON_Delete(root);
        reject_command(NULL, "missing_command_id");
        return;
    }

    const char *command_id = id_item->valuestring;

    if (!is_valid_command_id(command_id)) {
        reject_command(command_id, "invalid_command_id");
        cJSON_Delete(root);
        return;
    }

    const cJSON *device_item =
        cJSON_GetObjectItemCaseSensitive(root, "device_id");

    if (device_item != NULL) {
        if (!cJSON_IsString(device_item) ||
            device_item->valuestring == NULL) {
            reject_command(command_id, "invalid_device_id");
            cJSON_Delete(root);
            return;
        }

        const char *local_id = mqtt_link_get_device_id();

        if (local_id == NULL ||
            strcmp(device_item->valuestring, local_id) != 0) {
            reject_command(command_id, "wrong_device_id");
            cJSON_Delete(root);
            return;
        }
    }

    const cJSON *desired_item =
        cJSON_GetObjectItemCaseSensitive(root, "desired_state");

    if (desired_item == NULL) {
        reject_command(command_id, "missing_desired_state");
        cJSON_Delete(root);
        return;
    }

    if (!cJSON_IsString(desired_item) ||
        desired_item->valuestring == NULL) {
        reject_command(command_id, "invalid_desired_state");
        cJSON_Delete(root);
        return;
    }

    actuator_state_t desired_state;

    if (strcmp(desired_item->valuestring, "ON") == 0) {
        desired_state = ACTUATOR_STATE_ON;
    } else if (strcmp(desired_item->valuestring, "OFF") == 0) {
        desired_state = ACTUATOR_STATE_OFF;
    } else {
        reject_command(command_id, "invalid_desired_state");
        cJSON_Delete(root);
        return;
    }

    int64_t issued_at = 0;
    int64_t expires_at = 0;

    if (!get_json_integer(root, "issued_at", &issued_at)) {
        reject_command(command_id, "invalid_or_missing_issued_at");
        cJSON_Delete(root);
        return;
    }

    if (!get_json_integer(root, "expires_at", &expires_at)) {
        reject_command(command_id, "invalid_or_missing_expires_at");
        cJSON_Delete(root);
        return;
    }

    if (expires_at <= issued_at) {
        reject_command(command_id, "invalid_timestamp_order");
        cJSON_Delete(root);
        return;
    }

    if (!net_time_is_trusted()) {
        reject_command(command_id, "time_untrusted");
        cJSON_Delete(root);
        return;
    }

    int64_t now = 0;

    if (net_get_trusted_utc_time(&now) != ESP_OK) {
        reject_command(command_id, "time_unavailable");
        cJSON_Delete(root);
        return;
    }

    if (now >= expires_at) {
        reject_command(command_id, "command_expired");
        cJSON_Delete(root);
        return;
    }

    s_accepted_count++;

    update_report_command(
        command_id,
        desired_state == ACTUATOR_STATE_ON,
        "ACKNOWLEDGED"
    );

    ESP_LOGI(TAG, "==============================================");
    ESP_LOGI(TAG, "COMMAND VALIDATED SUCCESSFULLY");
    ESP_LOGI(TAG, "Command ID: %s", command_id);
    ESP_LOGI(TAG, "Desired: %s", actuator_state_name(desired_state));
    ESP_LOGI(TAG, "Issued at: %lld", (long long)issued_at);
    ESP_LOGI(TAG, "Expires at: %lld", (long long)expires_at);
    ESP_LOGI(TAG, "Current UTC: %lld", (long long)now);

    int ack_msg_id = publish_command_ack(command_id);

    if (ack_msg_id < 0) {
        update_report_result("ACK_FAILED");

        ESP_LOGE(TAG,
                 "COMMAND NOT EXECUTED | id=%s | ACK publish failed",
                 command_id);

        cJSON_Delete(root);
        return;
    }

    execute_command(
        command_id,
        desired_state,
        expires_at
    );

    ESP_LOGI(TAG, "Command task stack headroom: %u bytes",
             (unsigned)(uxTaskGetStackHighWaterMark(NULL) *
                        sizeof(StackType_t)));

    ESP_LOGI(TAG, "==============================================");

    cJSON_Delete(root);
}

/* Mock debug processing */

static void process_debug_message(
    const char *payload,
    size_t payload_len
)
{
#ifdef CONFIG_CMD_DEBUG_TOPIC

    if (payload == NULL || payload_len == 0 || payload_len > 32) {
        ESP_LOGW(TAG, "Invalid mock debug message.");
        return;
    }

    if (strcmp(payload, "stuck_on") == 0) {
        sensor_hal_set_mock_mode(SENSOR_MOCK_STUCK_ON);
        ESP_LOGW(TAG, "Mock sensor mode: STUCK_ON");
    } else if (strcmp(payload, "stuck_off") == 0) {
        sensor_hal_set_mock_mode(SENSOR_MOCK_STUCK_OFF);
        ESP_LOGW(TAG, "Mock sensor mode: STUCK_OFF");
    } else if (strcmp(payload, "normal") == 0) {
        sensor_hal_set_mock_mode(SENSOR_MOCK_NORMAL);
        ESP_LOGI(TAG, "Mock sensor mode: NORMAL");
    } else {
        ESP_LOGW(TAG, "Unknown mock debug message: %s", payload);
    }

#else
    (void)payload;
    (void)payload_len;
#endif
}

/* Command processing task */

static void command_manager_task(void *arg)
{
    (void)arg;

    queued_message_t message;

    ESP_LOGI(TAG, "Command processing task started.");

    while (true) {
        if (xQueueReceive(
                s_message_queue,
                &message,
                portMAX_DELAY
            ) != pdTRUE) {
            continue;
        }

        if (message.payload_too_large) {
            if (message.type == MESSAGE_TYPE_COMMAND) {
                reject_command(NULL, "payload_too_large");
            } else {
                ESP_LOGW(TAG, "Oversized debug message rejected.");
            }
            continue;
        }

        if (message.type == MESSAGE_TYPE_COMMAND) {
            validate_command(
                message.payload,
                message.payload_len
            );
        } else if (message.type == MESSAGE_TYPE_DEBUG) {
            process_debug_message(
                message.payload,
                message.payload_len
            );
        }
    }
}

/* Initialisation */

esp_err_t cmd_manager_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Initialising command manager (physical SSR and sensors).");

    esp_err_t err = actuator_hal_init();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Actuator HAL initialisation failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    err = sensor_hal_init();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Sensor HAL initialisation failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    (void)cmd_auth_init();
    (void)evt_journal_init();

    s_message_queue = xQueueCreate(
        CMD_QUEUE_LENGTH,
        sizeof(queued_message_t)
    );

    if (s_message_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreate(
            command_manager_task,
            "cmd_manager",
            CMD_MANAGER_TASK_STACK,
            NULL,
            CMD_MANAGER_TASK_PRIORITY,
            NULL
        ) != pdPASS) {

        vQueueDelete(s_message_queue);
        s_message_queue = NULL;
        return ESP_ERR_NO_MEM;
    }

    s_initialized = true;

    ESP_LOGI(TAG, "Physical actuator and sensors are ready.");
    ESP_LOGI(TAG, "NVS confirmation persistence enabled.");

#ifdef CONFIG_CMD_DEBUG_TOPIC
    ESP_LOGW(TAG, "Mock debug topic option: ENABLED (not for production; "
                  "mock sensor modes stay refused unless "
                  "CONFIG_SENSOR_ALLOW_MOCK_MODES is set)");
#else
    ESP_LOGI(TAG, "Mock debug topic option: DISABLED");
#endif

    return ESP_OK;
}

/* MQTT subscription and topic setup */

esp_err_t cmd_manager_start_mqtt(void)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (s_mqtt_started) {
        return ESP_OK;
    }

    const char *prefix = mqtt_link_get_topic_prefix();

    if (prefix == NULL || prefix[0] == '\0') {
        return ESP_FAIL;
    }

    int written = snprintf(
        s_command_topic,
        sizeof(s_command_topic),
        "%s/cmd",
        prefix
    );

    if (written < 0 || written >= sizeof(s_command_topic)) {
        return ESP_ERR_INVALID_SIZE;
    }

    written = snprintf(
        s_debug_topic,
        sizeof(s_debug_topic),
        "%s/debug",
        prefix
    );

    if (written < 0 || written >= sizeof(s_debug_topic)) {
        return ESP_ERR_INVALID_SIZE;
    }

    written = snprintf(
        s_ack_topic,
        sizeof(s_ack_topic),
        "%s/ack",
        prefix
    );

    if (written < 0 || written >= sizeof(s_ack_topic)) {
        return ESP_ERR_INVALID_SIZE;
    }

    written = snprintf(
        s_event_topic,
        sizeof(s_event_topic),
        "%s/event",
        prefix
    );

    if (written < 0 || written >= sizeof(s_event_topic)) {
        return ESP_ERR_INVALID_SIZE;
    }

    ESP_LOGI(TAG, "Command topic: %s", s_command_topic);
    ESP_LOGI(TAG, "ACK publish topic: %s", s_ack_topic);
    ESP_LOGI(TAG, "Event publish topic: %s", s_event_topic);

    int msg_id = mqtt_link_subscribe(s_command_topic, 1);

    if (msg_id < 0) {
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Command subscription registered: %s",
             s_command_topic);

#ifdef CONFIG_CMD_DEBUG_TOPIC

    msg_id = mqtt_link_subscribe(s_debug_topic, 1);

    if (msg_id < 0) {
        return ESP_FAIL;
    }

    ESP_LOGW(TAG, "Mock debug subscription registered: %s",
             s_debug_topic);

#endif

    s_mqtt_started = true;
    return ESP_OK;
}

/* MQTT callback entry point */

void cmd_manager_handle_mqtt_message(
    const char *topic,
    const char *payload,
    size_t payload_len
)
{
    if (!s_initialized ||
        s_message_queue == NULL ||
        topic == NULL ||
        payload == NULL) {
        return;
    }

    message_type_t type;

    if (strcmp(topic, s_command_topic) == 0) {
        /*
         * Component 2 hardening: authenticate and replay-check the message
         * before ANY handler (switching or OTA) sees it. Mode "off" (the
         * default) lets everything through unchanged.
         */
        const char *auth_reason = "";

        if (cmd_auth_check(payload, payload_len, &auth_reason) == CMD_AUTH_REJECT) {
            s_rejected_count++;
            return;
        }

        /*
         * Firmware-update (OTA) messages share the command topic but are not
         * switching commands: hand them to ota_manager before they reach the
         * switching command queue. Everything else is unchanged.
         */
        if (ota_manager_handle_message(topic, payload, payload_len)) {
            return;
        }

        type = MESSAGE_TYPE_COMMAND;
    }
#ifdef CONFIG_CMD_DEBUG_TOPIC
    else if (strcmp(topic, s_debug_topic) == 0) {
        type = MESSAGE_TYPE_DEBUG;
    }
#endif
    else {
        return;
    }

    queued_message_t message = {0};

    message.type = type;
    message.payload_len = payload_len;

    if (payload_len > CMD_MAX_PAYLOAD_LENGTH) {
        message.payload_too_large = true;
    } else {
        memcpy(message.payload, payload, payload_len);
        message.payload[payload_len] = '\0';
    }

    if (xQueueSend(s_message_queue, &message, 0) != pdTRUE) {
        s_dropped_count++;

        ESP_LOGE(TAG,
                 "MESSAGE DROPPED: command queue full. "
                 "Dropped total=%lu",
                 (unsigned long)s_dropped_count);
    }
}

/* Hardening status (command authentication and event journal) */

void cmd_manager_get_hardening_status(cmd_hardening_status_t *status)
{
    if (status == NULL) {
        return;
    }

    status->auth_mode = cmd_auth_mode_name();
    status->auth_rejected = cmd_auth_get_rejected_count();
    status->auth_unsigned = cmd_auth_get_unsigned_count();
    status->journal_pending = evt_journal_get_pending();
}

/* Statistics */

uint32_t cmd_manager_get_rejected_count(void)
{
    return s_rejected_count;
}

uint32_t cmd_manager_get_accepted_count(void)
{
    return s_accepted_count;
}

uint32_t cmd_manager_get_dropped_count(void)
{
    return s_dropped_count;
}

uint32_t cmd_manager_get_ack_count(void)
{
    return s_ack_count;
}

/* Stage 6.7 reporting snapshot */

esp_err_t cmd_manager_get_report_state(
    cmd_manager_report_state_t *state
)
{
    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(state, 0, sizeof(*state));

    actuator_state_t actual_state;

    if (actuator_hal_get_state(&actual_state) == ESP_OK) {
        state->actual_state_available = true;
        /* ON if the SSR output is ON or a cut could not be confirmed. */
        state->actual_on = safety_manager_actual_on();
    }

    taskENTER_CRITICAL(&s_report_mux);

    state->desired_state_available = s_report_desired_available;
    state->desired_on = s_report_desired_on;

    memcpy(
        state->last_command_id,
        s_report_command_id,
        sizeof(state->last_command_id)
    );

    memcpy(
        state->last_result,
        s_report_last_result,
        sizeof(state->last_result)
    );

    taskEXIT_CRITICAL(&s_report_mux);

    return ESP_OK;
}

/* Status */

bool cmd_manager_is_initialized(void)
{
    return s_initialized;
}
