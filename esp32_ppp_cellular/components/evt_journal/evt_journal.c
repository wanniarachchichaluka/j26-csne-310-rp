#include "evt_journal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#include "evt_journal_core.h"
#include "mqtt_link.h"

static const char *TAG = "EVT_JOURNAL";

#define NS              "evtj"
#define ACK_TIMEOUT_US  (60LL * 1000 * 1000)
#define POLL_MS         1000

typedef struct {
    bool     used;
    uint32_t seq;
} slot_t;

static slot_t            s_slots[EVJ_SLOTS];
static nvs_handle_t      s_nvs;
static bool              s_open;
static uint32_t          s_next_seq = 1;
static SemaphoreHandle_t s_lock;
static StaticSemaphore_t s_lock_buf;
static TaskHandle_t      s_task;
static bool              s_started;

static uint32_t s_dropped, s_delivered;

/* in flight: one message at a time keeps the order */
static int      s_inflight_slot = -1;
static int      s_inflight_msg_id = -1;
static int64_t  s_inflight_at;
static volatile int s_acked_msg_id = -1;

static void slot_key(int slot, char *k)
{
    snprintf(k, 4, "e%d", slot);
}

static bool open_locked(void)
{
    if (s_open) {
        return true;
    }

    if (nvs_open(NS, NVS_READWRITE, &s_nvs) != ESP_OK) {
        return false;
    }

    uint32_t max_seq = 0;

    for (int i = 0; i < EVJ_SLOTS; i++) {
        evj_record_t rec;
        size_t len = sizeof(rec);
        char key[4];

        slot_key(i, key);
        s_slots[i].used = false;

        esp_err_t err = nvs_get_blob(s_nvs, key, &rec, &len);

        if (err == ESP_OK && len == sizeof(rec) && evj_validate(&rec) &&
            (rec.seq % EVJ_SLOTS) == (uint32_t)i) {
            s_slots[i].used = true;
            s_slots[i].seq = rec.seq;

            if (rec.seq > max_seq) {
                max_seq = rec.seq;
            }
        } else if (err == ESP_OK) {
            ESP_LOGW(TAG, "Slot %d is corrupt: discarded.", i);
            nvs_erase_key(s_nvs, key);
            nvs_commit(s_nvs);
        }
    }

    s_next_seq = max_seq + 1;
    s_open = true;
    return true;
}

static void lock(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

uint32_t evt_journal_get_pending(void)
{
    uint32_t n = 0;

    for (int i = 0; i < EVJ_SLOTS; i++) {
        if (s_slots[i].used) {
            n++;
        }
    }

    return n;
}

uint32_t evt_journal_get_dropped(void) { return s_dropped; }
uint32_t evt_journal_get_delivered(void) { return s_delivered; }

bool evt_journal_put(const char *payload)
{
    evj_record_t rec;
    bool ok = false;

    lock();

    if (open_locked()) {
        uint32_t seq = s_next_seq;
        int slot = (int)(seq % EVJ_SLOTS);

        if (evj_encode(&rec, seq, payload)) {
            char key[4];

            slot_key(slot, key);

            if (s_slots[slot].used && slot != s_inflight_slot) {
                s_dropped++;
                ESP_LOGW(TAG, "Journal full: oldest undelivered event (seq %" PRIu32 ") overwritten.",
                         s_slots[slot].seq);
            }

            if (slot == s_inflight_slot) {
                s_inflight_slot = -1;        /* its entry is replaced: forget the old send */
                s_inflight_msg_id = -1;
            }

            if (nvs_set_blob(s_nvs, key, &rec, sizeof(rec)) == ESP_OK && nvs_commit(s_nvs) == ESP_OK) {
                s_slots[slot].used = true;
                s_slots[slot].seq = seq;
                s_next_seq = seq + 1;
                ok = true;
            }
        }
    }

    unlock();

    if (ok && s_task != NULL) {
        xTaskNotifyGive(s_task);
    }

    if (!ok) {
        ESP_LOGE(TAG, "Event could not be journaled.");
    }

    return ok;
}

static void on_published(int msg_id)
{
    s_acked_msg_id = msg_id;
}

static int oldest_slot_locked(void)
{
    int best = -1;

    for (int i = 0; i < EVJ_SLOTS; i++) {
        if (s_slots[i].used && (best < 0 || s_slots[i].seq < s_slots[best].seq)) {
            best = i;
        }
    }

    return best;
}

static void erase_slot_locked(int slot)
{
    char key[4];

    slot_key(slot, key);
    nvs_erase_key(s_nvs, key);
    nvs_commit(s_nvs);
    s_slots[slot].used = false;
}

static void drain_once(void)
{
    char topic[160];
    const char *prefix = mqtt_link_get_topic_prefix();

    if (prefix == NULL || prefix[0] == '\0') {
        return;
    }

    lock();

    if (!open_locked()) {
        unlock();
        return;
    }

    /* 1. settle the message in flight */
    if (s_inflight_slot >= 0) {
        int acked = s_acked_msg_id;

        if (acked >= 0 && acked == s_inflight_msg_id) {
            ESP_LOGI(TAG, "Journaled event delivered (PUBACK) | seq=%" PRIu32 " | pending=%" PRIu32,
                     s_slots[s_inflight_slot].seq, evt_journal_get_pending() - 1);
            erase_slot_locked(s_inflight_slot);
            s_delivered++;
            s_inflight_slot = -1;
            s_inflight_msg_id = -1;
            s_acked_msg_id = -1;
        } else if (!mqtt_link_is_connected() ||
                   esp_timer_get_time() - s_inflight_at > ACK_TIMEOUT_US) {
            ESP_LOGW(TAG, "No PUBACK for journaled event: will retry.");
            s_inflight_slot = -1;
            s_inflight_msg_id = -1;
        } else {
            unlock();
            return;                       /* still waiting */
        }
    }

    /* 2. send the oldest entry */
    int slot = oldest_slot_locked();

    if (slot < 0 || !mqtt_link_is_connected()) {
        unlock();
        return;
    }

    evj_record_t rec;
    size_t len = sizeof(rec);
    char key[4];

    slot_key(slot, key);

    if (nvs_get_blob(s_nvs, key, &rec, &len) != ESP_OK || len != sizeof(rec) || !evj_validate(&rec)) {
        ESP_LOGW(TAG, "Slot %d unreadable: discarded.", slot);
        erase_slot_locked(slot);
        unlock();
        return;
    }

    char payload[EVJ_PAYLOAD_MAX + 24];
    size_t n = rec.len;

    memcpy(payload, rec.payload, n);
    payload[n] = '\0';

    if (n > 1 && payload[n - 1] == '}') {
        n--;
        n += (size_t)snprintf(payload + n, sizeof(payload) - n, ",\"journaled\":true}");
    }

    snprintf(topic, sizeof(topic), "%s/event", prefix);
    s_acked_msg_id = -1;

    int msg_id = mqtt_link_publish(topic, payload, 1, false);

    if (msg_id >= 0) {
        s_inflight_slot = slot;
        s_inflight_msg_id = msg_id;
        s_inflight_at = esp_timer_get_time();
        ESP_LOGI(TAG, "Journaled event sent | seq=%" PRIu32 " | msg_id=%d", rec.seq, msg_id);
    }

    unlock();
}

#ifdef CONFIG_EVT_JOURNAL_SELFTEST
static void selftest_once(void)
{
    static bool done;
    const char *device_id = mqtt_link_get_device_id();

    if (done || device_id == NULL || device_id[0] == '\0') {
        return;
    }

    char payload[EVJ_PAYLOAD_MAX];
    int n = snprintf(payload, sizeof(payload),
                     "{\"command_id\":\"local-jtest-%" PRIu32 "\",\"device_id\":\"%s\","
                     "\"status\":\"JOURNAL_TEST\",\"t_ms\":%llu}",
                     s_next_seq, device_id, (unsigned long long)(esp_timer_get_time() / 1000));

    if (n > 0 && (size_t)n < sizeof(payload) && evt_journal_put(payload)) {
        ESP_LOGW(TAG, "SELFTEST: synthetic event journaled (MQTT connected now: %s) | pending=%" PRIu32,
                 mqtt_link_is_connected() ? "yes" : "no", evt_journal_get_pending());
        done = true;
    }
}
#endif

static void drain_task(void *arg)
{
    (void)arg;

    while (true) {
#ifdef CONFIG_EVT_JOURNAL_SELFTEST
        selftest_once();
#endif
        drain_once();
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(POLL_MS));
    }
}

esp_err_t evt_journal_init(void)
{
    if (s_started) {
        return ESP_OK;
    }

    lock();
    bool ok = open_locked();
    unlock();

    if (!ok) {
        ESP_LOGE(TAG, "NVS open failed: journal unavailable (events use direct publish).");
        return ESP_OK;
    }

    mqtt_link_set_published_cb(on_published);

    if (xTaskCreate(drain_task, "evt_journal", 4096, NULL, 3, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "Drain task could not be created.");
        return ESP_OK;
    }

    s_started = true;
    ESP_LOGI(TAG, "Event journal ready | pending=%" PRIu32 " | next_seq=%" PRIu32,
             evt_journal_get_pending(), s_next_seq);
    return ESP_OK;
}
