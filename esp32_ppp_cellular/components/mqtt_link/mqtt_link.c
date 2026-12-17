#include "mqtt_link.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_system.h"

#include "mqtt_client.h"

#if CONFIG_MQTT_LINK_USE_V5
#include "mqtt5_client.h"
#endif

#include "net.h"

#ifndef CONFIG_MQTT_LINK_BROKER_URI
#define CONFIG_MQTT_LINK_BROKER_URI "mqtt://3.110.104.186:1883"
#endif

#ifndef CONFIG_MQTT_LINK_USERNAME
#define CONFIG_MQTT_LINK_USERNAME "device-001"
#endif

#ifndef CONFIG_MQTT_LINK_PASSWORD
#define CONFIG_MQTT_LINK_PASSWORD ""
#endif

#ifndef CONFIG_MQTT_LINK_DEVICE_ID
#define CONFIG_MQTT_LINK_DEVICE_ID ""
#endif

#ifndef CONFIG_MQTT_LINK_TOPIC_BASE
#define CONFIG_MQTT_LINK_TOPIC_BASE "solar/v1"
#endif

#ifndef CONFIG_MQTT_LINK_KEEPALIVE_S
#define CONFIG_MQTT_LINK_KEEPALIVE_S 60
#endif

#ifndef CONFIG_MQTT_LINK_USE_V5
#define CONFIG_MQTT_LINK_USE_V5 0
#endif

#ifndef CONFIG_MQTT_LINK_PERSISTENT_SESSION
#define CONFIG_MQTT_LINK_PERSISTENT_SESSION 0
#endif

#ifndef CONFIG_MQTT_LINK_SESSION_EXPIRY_S
#define CONFIG_MQTT_LINK_SESSION_EXPIRY_S 3600
#endif

#if CONFIG_MQTT_LINK_USE_V5 && !CONFIG_MQTT_PROTOCOL_5
#error "Enable MQTT protocol 5.0 under Component config -> ESP-MQTT Configurations."
#endif

#define MQTT_LINK_TASK_STACK_SIZE       8192
#define MQTT_LINK_TASK_PRIORITY         5
#define MQTT_LINK_POLL_INTERVAL_MS      1000
#define MQTT_LINK_HEARTBEAT_INTERVAL_MS 30000
#define MQTT_LINK_RECONNECT_TIMEOUT_MS  5000

#define MQTT_LINK_DEVICE_ID_SIZE        24
#define MQTT_LINK_CLIENT_ID_SIZE        48
#define MQTT_LINK_TOPIC_PREFIX_SIZE     96
#define MQTT_LINK_TOPIC_SIZE            128
#define MQTT_LINK_PAYLOAD_SIZE          512
#define MQTT_LINK_MAX_EXTRA_SUBS        8
#define MQTT_LINK_MAX_RX_PAYLOAD        1024
#define MQTT_LINK_MQTT_BUFFER_SIZE      2048

#define MQTT_LINK_STATUS_ONLINE         "online"
#define MQTT_LINK_STATUS_OFFLINE        "offline"

#if CONFIG_MQTT_LINK_PERSISTENT_SESSION
#define MQTT_LINK_SESSION_EXPIRY_S CONFIG_MQTT_LINK_SESSION_EXPIRY_S
#else
#define MQTT_LINK_SESSION_EXPIRY_S 0
#endif

static const char *TAG = "MQTT_LINK";

typedef struct {
    char topic[MQTT_LINK_TOPIC_SIZE];
    int qos;
} mqtt_link_subscription_t;

static esp_mqtt_client_handle_t s_client;
static TaskHandle_t s_service_task;

static bool s_started;
static volatile bool s_connected;

static uint32_t s_connect_count;
static uint32_t s_loss_count;
static uint32_t s_heartbeat_count;

static char s_device_id[MQTT_LINK_DEVICE_ID_SIZE];
static char s_client_id[MQTT_LINK_CLIENT_ID_SIZE];
static char s_topic_prefix[MQTT_LINK_TOPIC_PREFIX_SIZE];
static char s_topic_in[MQTT_LINK_TOPIC_SIZE];
static char s_topic_out[MQTT_LINK_TOPIC_SIZE];
static char s_topic_hb[MQTT_LINK_TOPIC_SIZE];
static char s_topic_status[MQTT_LINK_TOPIC_SIZE];

static mqtt_link_subscription_t s_extra_subs[MQTT_LINK_MAX_EXTRA_SUBS];
static size_t s_extra_sub_count;

static mqtt_link_message_cb_t s_message_cb;
static mqtt_link_published_cb_t s_published_cb = NULL;

static char s_rx_topic[MQTT_LINK_TOPIC_SIZE];
static char s_rx_payload[MQTT_LINK_MAX_RX_PAYLOAD + 1];
static size_t s_rx_topic_len;
static size_t s_rx_payload_len;
static size_t s_rx_expected_len;
static bool s_rx_in_progress;

static void mqtt_link_event_handler(
    void *handler_args,
    esp_event_base_t base,
    int32_t event_id,
    void *event_data
);

static void mqtt_link_service_task(void *arg);

static bool mqtt_link_format_topic(
    char *destination,
    size_t destination_size,
    const char *suffix
)
{
    int len = snprintf(
        destination,
        destination_size,
        "%s/%s",
        s_topic_prefix,
        suffix
    );

    return len >= 0 && (size_t)len < destination_size;
}

static void mqtt_link_initialize_names(void)
{
    uint8_t mac[6] = {0};

    if (CONFIG_MQTT_LINK_DEVICE_ID[0] != '\0') {
        int len = snprintf(
            s_device_id,
            sizeof(s_device_id),
            "%s",
            CONFIG_MQTT_LINK_DEVICE_ID
        );

        if (len < 0 || (size_t)len >= sizeof(s_device_id)) {
            ESP_LOGE(TAG, "Configured device ID is too long");
            s_device_id[0] = '\0';
            return;
        }
    } else {
        esp_err_t err = esp_read_mac(mac, ESP_MAC_WIFI_STA);

        if (err != ESP_OK) {
            ESP_LOGE(
                TAG,
                "Failed to read MAC address: %s",
                esp_err_to_name(err)
            );
            s_device_id[0] = '\0';
            return;
        }

        int len = snprintf(
            s_device_id,
            sizeof(s_device_id),
            "%02x%02x%02x%02x%02x%02x",
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]
        );

        if (len < 0 || (size_t)len >= sizeof(s_device_id)) {
            ESP_LOGE(TAG, "Device ID formatting failed");
            s_device_id[0] = '\0';
            return;
        }
    }

    int client_len = snprintf(
        s_client_id,
        sizeof(s_client_id),
        "%s",
        s_device_id
    );

    int prefix_len = snprintf(
        s_topic_prefix,
        sizeof(s_topic_prefix),
        "%s/%s",
        CONFIG_MQTT_LINK_TOPIC_BASE,
        s_device_id
    );

    if (client_len < 0 ||
        (size_t)client_len >= sizeof(s_client_id) ||
        prefix_len < 0 ||
        (size_t)prefix_len >= sizeof(s_topic_prefix)) {
        ESP_LOGE(TAG, "MQTT client ID or topic prefix is too long");
        s_device_id[0] = '\0';
        s_client_id[0] = '\0';
        s_topic_prefix[0] = '\0';
        return;
    }

    if (!mqtt_link_format_topic(
            s_topic_in, sizeof(s_topic_in), "in") ||
        !mqtt_link_format_topic(
            s_topic_out, sizeof(s_topic_out), "out") ||
        !mqtt_link_format_topic(
            s_topic_hb, sizeof(s_topic_hb), "hb") ||
        !mqtt_link_format_topic(
            s_topic_status, sizeof(s_topic_status), "status")) {
        ESP_LOGE(TAG, "MQTT topic formatting failed");
        s_device_id[0] = '\0';
        s_client_id[0] = '\0';
        s_topic_prefix[0] = '\0';
        return;
    }

    ESP_LOGI(TAG, "Broker: %s", CONFIG_MQTT_LINK_BROKER_URI);
    ESP_LOGI(TAG, "MQTT username: %s",
             CONFIG_MQTT_LINK_USERNAME[0] != '\0'
                 ? CONFIG_MQTT_LINK_USERNAME : "(none)");
    ESP_LOGI(TAG, "MQTT client ID: %s", s_client_id);
    ESP_LOGI(TAG, "MQTT topic prefix: %s", s_topic_prefix);
    ESP_LOGI(TAG, "MQTT input topic: %s", s_topic_in);
    ESP_LOGI(TAG, "MQTT output topic: %s", s_topic_out);
    ESP_LOGI(TAG, "MQTT heartbeat topic: %s", s_topic_hb);
    ESP_LOGI(TAG, "MQTT status topic: %s", s_topic_status);
    ESP_LOGI(TAG, "MQTT keepalive: %d seconds",
             CONFIG_MQTT_LINK_KEEPALIVE_S);

#if CONFIG_MQTT_LINK_USE_V5
    ESP_LOGI(TAG, "MQTT protocol: 5.0");
#else
    ESP_LOGI(TAG, "MQTT protocol: 3.1.1");
#endif

#if CONFIG_MQTT_LINK_PERSISTENT_SESSION
    ESP_LOGI(TAG, "MQTT session: persistent, expiry=%d seconds",
             MQTT_LINK_SESSION_EXPIRY_S);
#else
    ESP_LOGI(TAG, "MQTT session: clean");
#endif
}

static void mqtt_link_handle_complete_message(
    const char *topic,
    size_t topic_len,
    const char *payload,
    size_t payload_len
)
{
    char topic_copy[MQTT_LINK_TOPIC_SIZE];
    char payload_copy[MQTT_LINK_MAX_RX_PAYLOAD + 1];

    if (topic == NULL || payload == NULL) {
        return;
    }

    if (topic_len >= sizeof(topic_copy)) {
        ESP_LOGW(TAG, "Incoming topic too long: %u bytes",
                 (unsigned int)topic_len);
        return;
    }

    if (payload_len > MQTT_LINK_MAX_RX_PAYLOAD) {
        ESP_LOGW(TAG, "Incoming payload too long: %u bytes",
                 (unsigned int)payload_len);
        return;
    }

    memcpy(topic_copy, topic, topic_len);
    topic_copy[topic_len] = '\0';

    memcpy(payload_copy, payload, payload_len);
    payload_copy[payload_len] = '\0';

    ESP_LOGI(
        TAG,
        "RX topic=%s payload_len=%u payload=%s",
        topic_copy,
        (unsigned int)payload_len,
        payload_copy
    );

    mqtt_link_message_cb_t cb = s_message_cb;

    if (cb != NULL) {
        cb(topic_copy, payload_copy, payload_len);
    }
}

static void mqtt_link_subscribe_all(void)
{
    if (s_client == NULL || !s_connected) {
        return;
    }

    int msg_id = esp_mqtt_client_subscribe_single(
        s_client,
        s_topic_in,
        1
    );

    if (msg_id < 0) {
        ESP_LOGE(TAG, "Failed to subscribe to %s", s_topic_in);
    } else {
        ESP_LOGI(TAG, "Subscribe requested: %s (QoS 1)", s_topic_in);
    }

    for (size_t i = 0; i < s_extra_sub_count; i++) {
        msg_id = esp_mqtt_client_subscribe_single(
            s_client,
            s_extra_subs[i].topic,
            s_extra_subs[i].qos
        );

        if (msg_id < 0) {
            ESP_LOGE(
                TAG,
                "Failed to subscribe to extra topic: %s",
                s_extra_subs[i].topic
            );
        } else {
            ESP_LOGI(
                TAG,
                "Extra subscribe requested: %s (QoS %d)",
                s_extra_subs[i].topic,
                s_extra_subs[i].qos
            );
        }
    }
}

static void mqtt_link_publish_status(const char *status)
{
    if (s_client == NULL || !s_connected) {
        return;
    }

    int msg_id = esp_mqtt_client_publish(
        s_client,
        s_topic_status,
        status,
        0,
        1,
        1
    );

    if (msg_id < 0) {
        ESP_LOGE(TAG, "Failed to publish retained status: %s", status);
    } else {
        ESP_LOGI(
            TAG,
            "Retained status publish queued: %s=%s, msg_id=%d",
            s_topic_status,
            status,
            msg_id
        );
    }
}

static void mqtt_link_event_handler(
    void *handler_args,
    esp_event_base_t base,
    int32_t event_id,
    void *event_data
)
{
    (void)handler_args;
    (void)base;

    esp_mqtt_event_handle_t event = event_data;

    if (event == NULL) {
        return;
    }

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        s_connected = true;
        s_connect_count++;

        ESP_LOGI(
            TAG,
            "Connected to broker; connection count=%" PRIu32,
            s_connect_count
        );

        mqtt_link_publish_status(MQTT_LINK_STATUS_ONLINE);
        mqtt_link_subscribe_all();
        break;

    case MQTT_EVENT_DISCONNECTED:
        if (s_connected) {
            s_loss_count++;
        }

        s_connected = false;
        s_rx_in_progress = false;

        ESP_LOGW(
            TAG,
            "Disconnected from broker; loss count=%" PRIu32,
            s_loss_count
        );
        break;

    case MQTT_EVENT_SUBSCRIBED:
        ESP_LOGI(
            TAG,
            "SUBACK received; message ID=%d",
            event->msg_id
        );
        break;

    case MQTT_EVENT_UNSUBSCRIBED:
        ESP_LOGI(
            TAG,
            "Unsubscribed; message ID=%d",
            event->msg_id
        );
        break;

    case MQTT_EVENT_PUBLISHED:
        ESP_LOGI(
            TAG,
            "Publish acknowledged; message ID=%d",
            event->msg_id
        );

        if (s_published_cb != NULL) {
            s_published_cb(event->msg_id);
        }
        break;

    case MQTT_EVENT_DATA: {
        if (event->topic == NULL || event->data == NULL) {
            ESP_LOGW(TAG, "MQTT data event has a null topic or payload");
            break;
        }

        if (event->current_data_offset == 0) {
            s_rx_in_progress = true;
            s_rx_topic_len = (size_t)event->topic_len;
            s_rx_payload_len = 0;
            s_rx_expected_len = (size_t)event->total_data_len;

            if (s_rx_topic_len >= sizeof(s_rx_topic) ||
                s_rx_expected_len > MQTT_LINK_MAX_RX_PAYLOAD) {
                ESP_LOGW(
                    TAG,
                    "Incoming message exceeds configured receive limits"
                );
                s_rx_in_progress = false;
                break;
            }

            memcpy(s_rx_topic, event->topic, s_rx_topic_len);
            s_rx_topic[s_rx_topic_len] = '\0';
        }

        if (!s_rx_in_progress) {
            break;
        }

        if (event->current_data_offset != (int)s_rx_payload_len) {
            ESP_LOGW(TAG, "Unexpected MQTT fragment offset; dropping message");
            s_rx_in_progress = false;
            break;
        }

        if (event->data_len < 0 ||
            s_rx_payload_len + (size_t)event->data_len >
                MQTT_LINK_MAX_RX_PAYLOAD) {
            ESP_LOGW(TAG, "MQTT receive buffer limit exceeded");
            s_rx_in_progress = false;
            break;
        }

        memcpy(
            s_rx_payload + s_rx_payload_len,
            event->data,
            (size_t)event->data_len
        );

        s_rx_payload_len += (size_t)event->data_len;

        if (s_rx_payload_len == s_rx_expected_len) {
            s_rx_payload[s_rx_payload_len] = '\0';

            mqtt_link_handle_complete_message(
                s_rx_topic,
                s_rx_topic_len,
                s_rx_payload,
                s_rx_payload_len
            );

            s_rx_in_progress = false;
        }
        break;
    }

    case MQTT_EVENT_ERROR:
        if (event->error_handle != NULL) {
            ESP_LOGE(
                TAG,
                "MQTT error: type=%d connect_code=%d tls_err=%d "
                "tls_stack_err=%d sock_errno=%d",
                event->error_handle->error_type,
                event->error_handle->connect_return_code,
                event->error_handle->esp_tls_last_esp_err,
                event->error_handle->esp_tls_stack_err,
                event->error_handle->esp_transport_sock_errno
            );
        } else {
            ESP_LOGE(TAG, "MQTT error event without error details");
        }
        break;

    default:
        break;
    }
}

static void mqtt_link_destroy_client(void)
{
    s_connected = false;

    if (s_client != NULL) {
        esp_mqtt_client_handle_t client = s_client;
        s_client = NULL;

        esp_err_t err = esp_mqtt_client_stop(client);

        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(
                TAG,
                "MQTT client stop returned: %s",
                esp_err_to_name(err)
            );
        }

        err = esp_mqtt_client_destroy(client);

        if (err != ESP_OK) {
            ESP_LOGW(
                TAG,
                "MQTT client destroy returned: %s",
                esp_err_to_name(err)
            );
        }
    }

    s_rx_in_progress = false;
}

static esp_err_t mqtt_link_create_client(void)
{
    if (s_client != NULL) {
        return ESP_OK;
    }

    if (s_client_id[0] == '\0' || s_topic_prefix[0] == '\0') {
        mqtt_link_initialize_names();

        if (s_client_id[0] == '\0' || s_topic_prefix[0] == '\0') {
            return ESP_FAIL;
        }
    }

    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = CONFIG_MQTT_LINK_BROKER_URI,
        .credentials.client_id = s_client_id,
        .session.keepalive = CONFIG_MQTT_LINK_KEEPALIVE_S,
        .session.last_will.topic = s_topic_status,
        .session.last_will.msg = MQTT_LINK_STATUS_OFFLINE,
        .session.last_will.msg_len =
            (int)(sizeof(MQTT_LINK_STATUS_OFFLINE) - 1),
        .session.last_will.qos = 1,
        .session.last_will.retain = 1,
        .network.reconnect_timeout_ms = MQTT_LINK_RECONNECT_TIMEOUT_MS,
        .network.disable_auto_reconnect = false,
        .buffer.size = MQTT_LINK_MQTT_BUFFER_SIZE,
        .buffer.out_size = MQTT_LINK_MQTT_BUFFER_SIZE,
    };

#if CONFIG_MQTT_LINK_USE_V5
    mqtt_cfg.session.protocol_ver = MQTT_PROTOCOL_V_5;
#else
    mqtt_cfg.session.protocol_ver = MQTT_PROTOCOL_V_3_1_1;
#endif

    if (CONFIG_MQTT_LINK_USERNAME[0] != '\0') {
        mqtt_cfg.credentials.username = CONFIG_MQTT_LINK_USERNAME;
        mqtt_cfg.credentials.authentication.password =
            CONFIG_MQTT_LINK_PASSWORD;
    }

#if CONFIG_MQTT_LINK_PERSISTENT_SESSION
    mqtt_cfg.session.disable_clean_session = true;
#endif

    s_client = esp_mqtt_client_init(&mqtt_cfg);

    if (s_client == NULL) {
        ESP_LOGE(TAG, "esp_mqtt_client_init failed");
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = esp_mqtt_client_register_event(
        s_client,
        ESP_EVENT_ANY_ID,
        mqtt_link_event_handler,
        NULL
    );

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Failed to register MQTT events: %s",
            esp_err_to_name(err)
        );
        mqtt_link_destroy_client();
        return err;
    }

#if CONFIG_MQTT_LINK_USE_V5
    esp_mqtt5_connection_property_config_t connect_property = {
        .session_expiry_interval = MQTT_LINK_SESSION_EXPIRY_S,
        .maximum_packet_size = MQTT_LINK_MQTT_BUFFER_SIZE,
        .receive_maximum = 100,
        .topic_alias_maximum = 0,
        .request_resp_info = false,
        .request_problem_info = true,
    };

    err = esp_mqtt5_client_set_connect_property(
        s_client,
        &connect_property
    );

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Setting MQTT 5.0 connection properties failed: %s",
            esp_err_to_name(err)
        );
        mqtt_link_destroy_client();
        return err;
    }
#endif

    ESP_LOGI(TAG, "Starting MQTT client");

    err = esp_mqtt_client_start(s_client);

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Failed to start MQTT client: %s",
            esp_err_to_name(err)
        );
        mqtt_link_destroy_client();
        return err;
    }

    return ESP_OK;
}

static void mqtt_link_publish_heartbeat(void)
{
    if (s_client == NULL || !s_connected) {
        return;
    }

    char payload[MQTT_LINK_PAYLOAD_SIZE];
    char rssi_dbm_text[16];

    uint64_t uptime_s = (uint64_t)(esp_timer_get_time() / 1000000ULL);
    uint32_t heap_free = esp_get_free_heap_size();
    uint32_t heap_min = esp_get_minimum_free_heap_size();

    /*
     * net_get_rssi() currently supplies the modem CSQ value (0..31,
     * 99 = unknown). Convert valid CSQ to an approximate dBm value.
     */
    int csq = net_get_rssi();

    if (csq >= 0 && csq <= 31) {
        snprintf(rssi_dbm_text, sizeof(rssi_dbm_text), "%d",
                 -113 + (2 * csq));
    } else {
        snprintf(rssi_dbm_text, sizeof(rssi_dbm_text), "null");
    }

    const char *net_state = net_get_state_name();

    int len = snprintf(
        payload,
        sizeof(payload),
        "{"
        "\"uptime_s\":%" PRIu64 ","
        "\"csq\":%d,"
        "\"rssi_dbm\":%s,"
        "\"heap_free\":%" PRIu32 ","
        "\"heap_min\":%" PRIu32 ","
        "\"ppp_up\":%s,"
        "\"net_state\":\"%s\","
        "\"net_recovery_count\":%" PRIu32 ","
        "\"mqtt_connect_count\":%" PRIu32 ","
        "\"mqtt_loss_count\":%" PRIu32
        "}",
        uptime_s,
        csq,
        rssi_dbm_text,
        heap_free,
        heap_min,
        net_is_up() ? "true" : "false",
        net_state != NULL ? net_state : "unknown",
        net_get_recovery_count(),
        s_connect_count,
        s_loss_count
    );

    if (len < 0 || (size_t)len >= sizeof(payload)) {
        ESP_LOGE(TAG, "Heartbeat payload formatting failed");
        return;
    }

    int msg_id = esp_mqtt_client_publish(
        s_client,
        s_topic_hb,
        payload,
        len,
        1,
        0
    );

    if (msg_id < 0) {
        ESP_LOGE(TAG, "Heartbeat publish request failed");
        return;
    }

    s_heartbeat_count++;

    ESP_LOGI(
        TAG,
        "Heartbeat queued: msg_id=%d count=%" PRIu32 " payload=%s",
        msg_id,
        s_heartbeat_count,
        payload
    );
}

static void mqtt_link_log_csv(void)
{
    uint64_t uptime_s = (uint64_t)(esp_timer_get_time() / 1000000ULL);
    uint32_t heap_free = esp_get_free_heap_size();
    uint32_t heap_min = esp_get_minimum_free_heap_size();

    const char *net_state = net_get_state_name();

    ESP_LOGI(
        TAG,
        "CSV,uptime_s,%" PRIu64
        ",heap_free,%" PRIu32
        ",heap_min,%" PRIu32
        ",ppp_up,%d"
        ",net_state,%s"
        ",recovery_count,%" PRIu32
        ",mqtt_connected,%d"
        ",mqtt_connect_count,%" PRIu32
        ",mqtt_loss_count,%" PRIu32
        ",heartbeat_count,%" PRIu32,
        uptime_s,
        heap_free,
        heap_min,
        net_is_up() ? 1 : 0,
        net_state != NULL ? net_state : "unknown",
        net_get_recovery_count(),
        s_connected ? 1 : 0,
        s_connect_count,
        s_loss_count,
        s_heartbeat_count
    );
}

static void mqtt_link_service_task(void *arg)
{
    (void)arg;

    TickType_t last_heartbeat = xTaskGetTickCount();
    TickType_t last_csv = last_heartbeat;

    const TickType_t poll_ticks =
        pdMS_TO_TICKS(MQTT_LINK_POLL_INTERVAL_MS);

    const TickType_t heartbeat_ticks =
        pdMS_TO_TICKS(MQTT_LINK_HEARTBEAT_INTERVAL_MS);

    ESP_LOGI(TAG, "MQTT service task started");

    while (true) {
        if (net_is_up()) {
            if (s_client == NULL) {
                ESP_LOGI(TAG, "PPP is up; creating MQTT client");

                esp_err_t err = mqtt_link_create_client();

                if (err != ESP_OK) {
                    ESP_LOGE(
                        TAG,
                        "MQTT client creation failed: %s",
                        esp_err_to_name(err)
                    );
                }
            }
        } else if (s_client != NULL) {
            ESP_LOGW(TAG, "PPP is down; stopping MQTT client");
            mqtt_link_destroy_client();
        }

        TickType_t now = xTaskGetTickCount();

        if ((now - last_heartbeat) >= heartbeat_ticks) {
            last_heartbeat = now;
            mqtt_link_publish_heartbeat();
        }

        if ((now - last_csv) >= heartbeat_ticks) {
            last_csv = now;
            mqtt_link_log_csv();
        }

        vTaskDelay(poll_ticks);
    }
}

esp_err_t mqtt_link_start(void)
{
    if (s_started) {
        return ESP_OK;
    }

    mqtt_link_initialize_names();

    if (s_device_id[0] == '\0' ||
        s_client_id[0] == '\0' ||
        s_topic_prefix[0] == '\0') {
        return ESP_FAIL;
    }

    s_connect_count = 0;
    s_loss_count = 0;
    s_heartbeat_count = 0;

    BaseType_t task_result = xTaskCreate(
        mqtt_link_service_task,
        "mqtt_link_service",
        MQTT_LINK_TASK_STACK_SIZE,
        NULL,
        MQTT_LINK_TASK_PRIORITY,
        &s_service_task
    );

    if (task_result != pdPASS) {
        s_service_task = NULL;
        ESP_LOGE(TAG, "Failed to create MQTT service task");
        return ESP_ERR_NO_MEM;
    }

    s_started = true;
    return ESP_OK;
}

int mqtt_link_subscribe(const char *topic, int qos)
{
    if (topic == NULL || topic[0] == '\0' || qos < 0 || qos > 2) {
        return -1;
    }

    if (strlen(topic) >= sizeof(s_extra_subs[0].topic)) {
        ESP_LOGE(TAG, "Subscription topic is too long");
        return -1;
    }

    for (size_t i = 0; i < s_extra_sub_count; i++) {
        if (strcmp(s_extra_subs[i].topic, topic) == 0) {
            s_extra_subs[i].qos = qos;

            if (s_client != NULL && s_connected) {
                return esp_mqtt_client_subscribe_single(
                    s_client, topic, qos
                );
            }

            return 0;
        }
    }

    if (s_extra_sub_count >= MQTT_LINK_MAX_EXTRA_SUBS) {
        ESP_LOGE(TAG, "Extra subscription list is full");
        return -1;
    }

    int len = snprintf(
        s_extra_subs[s_extra_sub_count].topic,
        sizeof(s_extra_subs[s_extra_sub_count].topic),
        "%s",
        topic
    );

    if (len < 0 ||
        (size_t)len >= sizeof(s_extra_subs[s_extra_sub_count].topic)) {
        ESP_LOGE(TAG, "Subscription topic is too long");
        return -1;
    }

    s_extra_subs[s_extra_sub_count].qos = qos;
    s_extra_sub_count++;

    if (s_client != NULL && s_connected) {
        return esp_mqtt_client_subscribe_single(s_client, topic, qos);
    }

    return 0;
}

int mqtt_link_publish(
    const char *topic,
    const char *payload,
    int qos,
    bool retain
)
{
    if (topic == NULL || payload == NULL || qos < 0 || qos > 2) {
        return -1;
    }

    if (s_client == NULL || !s_connected) {
        ESP_LOGW(TAG, "Publish rejected: MQTT is not connected");
        return -1;
    }

    int msg_id = esp_mqtt_client_publish(
        s_client,
        topic,
        payload,
        0,
        qos,
        retain ? 1 : 0
    );

    if (msg_id < 0) {
        ESP_LOGE(TAG, "Publish request failed for topic %s", topic);
    } else {
        ESP_LOGI(
            TAG,
            "Publish queued: topic=%s qos=%d msg_id=%d",
            topic,
            qos,
            msg_id
        );
    }

    return msg_id;
}

void mqtt_link_set_published_cb(mqtt_link_published_cb_t cb)
{
    s_published_cb = cb;
}

void mqtt_link_set_message_cb(mqtt_link_message_cb_t cb)
{
    s_message_cb = cb;
}

const char *mqtt_link_get_device_id(void)
{
    return s_device_id;
}

const char *mqtt_link_get_topic_prefix(void)
{
    return s_topic_prefix;
}

const char *mqtt_link_get_topic_in(void)
{
    return s_topic_in;
}

const char *mqtt_link_get_topic_out(void)
{
    return s_topic_out;
}

const char *mqtt_link_get_topic_hb(void)
{
    return s_topic_hb;
}

const char *mqtt_link_get_status_topic(void)
{
    return s_topic_status;
}

bool mqtt_link_is_connected(void)
{
    return s_connected;
}

uint32_t mqtt_link_get_connect_count(void)
{
    return s_connect_count;
}

uint32_t mqtt_link_get_loss_count(void)
{
    return s_loss_count;
}

uint32_t mqtt_link_get_heartbeat_count(void)
{
    return s_heartbeat_count;
}
