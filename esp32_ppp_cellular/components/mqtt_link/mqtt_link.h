#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*mqtt_link_message_cb_t)(
    const char *topic,
    const char *payload,
    size_t payload_len
);

/**
 * Start the MQTT link service.
 *
 * The service monitors the PPP/network state and starts or stops
 * the MQTT client accordingly.
 */
esp_err_t mqtt_link_start(void);

/**
 * Subscribe to an additional topic.
 * The subscription is reapplied after reconnecting.
 *
 * Returns the MQTT message ID when sent immediately, or a negative
 * value on failure. A subscription made while disconnected is stored.
 */
int mqtt_link_subscribe(const char *topic, int qos);

/**
 * Publish a null-terminated payload.
 *
 * Returns a message ID, or a negative value if publishing cannot
 * be initiated. QoS 1 acknowledgement is reported asynchronously.
 */
int mqtt_link_publish(
    const char *topic,
    const char *payload,
    int qos,
    bool retain
);

/**
 * Register the application callback for incoming MQTT messages.
 *
 * The topic and payload passed to the callback are null-terminated.
 * payload_len excludes the terminating null character.
 */
void mqtt_link_set_message_cb(mqtt_link_message_cb_t cb);

/**
 * Register a callback for the broker's PUBACK (QoS 1) of a message published
 * with mqtt_link_publish(). It runs in the MQTT event task: keep it short.
 */
typedef void (*mqtt_link_published_cb_t)(int msg_id);
void mqtt_link_set_published_cb(mqtt_link_published_cb_t cb);

/* Topic getters: returned strings remain valid for the program lifetime. */
const char *mqtt_link_get_device_id(void);
const char *mqtt_link_get_topic_prefix(void);
const char *mqtt_link_get_topic_in(void);
const char *mqtt_link_get_topic_out(void);
const char *mqtt_link_get_topic_hb(void);
const char *mqtt_link_get_status_topic(void);

/* Service status and counters. */
bool mqtt_link_is_connected(void);
uint32_t mqtt_link_get_connect_count(void);
uint32_t mqtt_link_get_loss_count(void);
uint32_t mqtt_link_get_heartbeat_count(void);

#ifdef __cplusplus
}
#endif
