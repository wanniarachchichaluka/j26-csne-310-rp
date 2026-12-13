#include "ota_manager.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"
#include "psa/crypto.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "mqtt_link.h"
#include "net.h"

static const char *TAG = "OTA";

#ifdef CONFIG_OTA_TLS_PINNED_ISRG
extern const char isrg_pem_start[] asm("_binary_isrg_roots_pem_start");
#endif

#define OTA_NVS_NAMESPACE      "ota_state"
#define OTA_NVS_KEY            "pending"
#define OTA_REC_MAGIC          0x4F544131u   /* "OTA1" */
#define OTA_CMD_ID_MAX         39
#define OTA_URL_MAX            383
#define OTA_VERSION_MAX        31
#define OTA_MANIFEST_MAX       2048
#define OTA_CHUNK              4096
#define OTA_TOTAL_TIMEOUT_US   (15LL * 60LL * 1000000LL)
#define OTA_MAX_EAGAIN         3
#define OTA_REBOOT_DELAY_MS    3000

/* ------------------------------------------------------------------ types */

typedef struct {
    char     command_id[OTA_CMD_ID_MAX + 1];
    char     version[OTA_VERSION_MAX + 1];
    char     url[OTA_URL_MAX + 1];
    char     manifest_url[OTA_URL_MAX + 1];
    char     sha256[65];
    uint32_t size;
    int64_t  issued_at;
    int64_t  expires_at;
} ota_job_t;

/* Written to NVS before the boot slot is switched; read by whichever image boots next. */
typedef struct {
    uint32_t magic;
    char     command_id[OTA_CMD_ID_MAX + 1];
    char     target_slot[17];
    char     old_version[OTA_VERSION_MAX + 1];
    char     new_version[OTA_VERSION_MAX + 1];
    uint32_t size;
} ota_record_t;

typedef struct {
    const char *version;
    const char *old_version;
    const char *slot;
    const char *manifest_sha256;
    const char *evidence;
    uint32_t    bytes;
    bool        has_bytes;
} ota_extra_t;

typedef enum {
    PHASE_IDLE = 0,
    PHASE_DOWNLOADING,
    PHASE_VERIFYING,
    PHASE_REBOOTING,
} phase_t;

typedef enum {
    BOOT_NORMAL = 0,
    BOOT_NEW_IMAGE,      /* we are the freshly installed image */
    BOOT_ROLLED_BACK,    /* an update was recorded, but we are not the target image */
} boot_kind_t;

/* ------------------------------------------------------------------ state */

static SemaphoreHandle_t   s_lock;
static bool                s_busy;
static volatile phase_t    s_phase = PHASE_IDLE;
static volatile int        s_pct;
static ota_verify_hook_t   s_hook;
static bool                s_initialised;
static boot_kind_t         s_boot_kind = BOOT_NORMAL;
static ota_record_t        s_boot_record;
static bool                s_psa_ready;

/* ------------------------------------------------------------------ small helpers */

void ota_manager_set_verify_hook(ota_verify_hook_t hook)
{
    s_hook = hook;
}

const char *ota_manager_fw_version(void)
{
    const esp_app_desc_t *d = esp_app_get_description();
    return (d != NULL) ? d->version : "unknown";
}

const char *ota_manager_phase_name(void)
{
    switch (s_phase) {
    case PHASE_DOWNLOADING: return "downloading";
    case PHASE_VERIFYING:   return "verifying";
    case PHASE_REBOOTING:   return "rebooting";
    default:                return "idle";
    }
}

int ota_manager_progress_pct(void)
{
    return (s_phase == PHASE_DOWNLOADING) ? s_pct : 0;
}

static bool is_valid_command_id(const char *id)
{
    size_t n = (id != NULL) ? strlen(id) : 0;

    if (n < 1 || n > OTA_CMD_ID_MAX) {
        return false;
    }

    for (size_t i = 0; i < n; i++) {
        char c = id[i];

        if (!(isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.')) {
            return false;
        }
    }

    return true;
}

/* Copy keeping only characters that are safe inside a JSON string we build by hand. */
static void sanitize_copy(char *dst, size_t dst_len, const char *src)
{
    size_t i = 0;

    if (dst_len == 0) {
        return;
    }

    for (; src != NULL && src[i] != '\0' && i + 1 < dst_len; i++) {
        char c = src[i];
        bool ok = isalnum((unsigned char)c) || c == '_' || c == '-' || c == '.' ||
                  c == ':' || c == '+';
        dst[i] = ok ? c : '_';
    }

    dst[i] = '\0';
}

static void to_hex(const uint8_t *in, size_t n, char *out)
{
    static const char hex[] = "0123456789abcdef";

    for (size_t i = 0; i < n; i++) {
        out[2 * i]     = hex[in[i] >> 4];
        out[2 * i + 1] = hex[in[i] & 0x0F];
    }

    out[2 * n] = '\0';
}

static bool is_hex64(const char *s)
{
    if (s == NULL || strlen(s) != 64) {
        return false;
    }

    for (int i = 0; i < 64; i++) {
        if (!isxdigit((unsigned char)s[i])) {
            return false;
        }
    }

    return true;
}

static esp_err_t sha256_begin(psa_hash_operation_t *op)
{
    if (!s_psa_ready) {
        if (psa_crypto_init() != PSA_SUCCESS) {
            return ESP_FAIL;
        }

        s_psa_ready = true;
    }

    *op = (psa_hash_operation_t)PSA_HASH_OPERATION_INIT;
    return (psa_hash_setup(op, PSA_ALG_SHA_256) == PSA_SUCCESS) ? ESP_OK : ESP_FAIL;
}

static void sha256_buf(const uint8_t *data, size_t len, char hex_out[65])
{
    uint8_t digest[32] = {0};
    size_t  dlen = 0;

    if (psa_hash_compute(PSA_ALG_SHA_256, data, len, digest, sizeof(digest), &dlen) !=
        PSA_SUCCESS) {
        hex_out[0] = '\0';
        return;
    }

    to_hex(digest, 32, hex_out);
}

/* ------------------------------------------------------------------ MQTT reporting */

static void topic_for(const char *suffix, char *out, size_t out_len)
{
    snprintf(out, out_len, "%s/%s", mqtt_link_get_topic_prefix(), suffix);
}

/* status: ACKNOWLEDGED (ack topic) or EXECUTED / CONFIRMED / FAILED (event topic). */
static int publish_status(const char *command_id, const char *status,
                          const char *reason, const ota_extra_t *x)
{
    char topic[96];
    char payload[512];
    char safe_reason[64] = "";
    char safe_ver[40];
    char safe_old[40];
    char safe_slot[20];
    bool is_ack = (strcmp(status, "ACKNOWLEDGED") == 0);

    topic_for(is_ack ? "ack" : "event", topic, sizeof(topic));

    int n = snprintf(payload, sizeof(payload),
                     "{\"command_id\":\"%s\",\"device_id\":\"%s\",\"status\":\"%s\","
                     "\"t_ms\":%lu,\"type\":\"OTA\"",
                     command_id, mqtt_link_get_device_id(), status,
                     (unsigned long)esp_log_timestamp());

    if (reason != NULL && reason[0] != '\0') {
        sanitize_copy(safe_reason, sizeof(safe_reason), reason);
        n += snprintf(payload + n, sizeof(payload) - n, ",\"reason\":\"%s\"", safe_reason);
    }

    if (x != NULL) {
        if (x->version != NULL) {
            sanitize_copy(safe_ver, sizeof(safe_ver), x->version);
            n += snprintf(payload + n, sizeof(payload) - n, ",\"version\":\"%s\"", safe_ver);
        }

        if (x->old_version != NULL) {
            sanitize_copy(safe_old, sizeof(safe_old), x->old_version);
            n += snprintf(payload + n, sizeof(payload) - n, ",\"fw_old\":\"%s\"", safe_old);
        }

        if (x->slot != NULL) {
            sanitize_copy(safe_slot, sizeof(safe_slot), x->slot);
            n += snprintf(payload + n, sizeof(payload) - n, ",\"slot\":\"%s\"", safe_slot);
        }

        if (x->has_bytes) {
            n += snprintf(payload + n, sizeof(payload) - n, ",\"bytes\":%lu",
                          (unsigned long)x->bytes);
        }

        if (x->manifest_sha256 != NULL && is_hex64(x->manifest_sha256)) {
            n += snprintf(payload + n, sizeof(payload) - n, ",\"manifest_sha256\":\"%s\"",
                          x->manifest_sha256);
        }

        if (x->evidence != NULL) {
            n += snprintf(payload + n, sizeof(payload) - n, ",\"evidence\":\"%s\"", x->evidence);
        }
    }

    if (n < 0 || (size_t)n >= sizeof(payload) - 2) {
        ESP_LOGE(TAG, "Status payload too long; not sent.");
        return -1;
    }

    payload[n++] = '}';
    payload[n]   = '\0';

    int id = mqtt_link_publish(topic, payload, 1, false);

    ESP_LOGI(TAG, "%s | id=%s | status=%s%s%s | msg_id=%d",
             is_ack ? "ACK queued" : "Event queued", command_id, status,
             reason ? " reason=" : "", reason ? reason : "", id);

    return id;
}

static void fail(const char *command_id, const char *reason, const ota_extra_t *x)
{
    ESP_LOGE(TAG, "OTA FAILED | id=%s | reason=%s", command_id, reason);
    publish_status(command_id, "FAILED", reason, x);
}

/* ------------------------------------------------------------------ HTTP */

static esp_err_t http_open(const char *url, esp_http_client_handle_t *out,
                           int64_t *content_len, int *status)
{
    esp_http_client_config_t cfg = {
        .url               = url,
        .timeout_ms        = CONFIG_OTA_HTTP_TIMEOUT_MS,
        .buffer_size       = 2048,
        .buffer_size_tx    = 1024,
        .keep_alive_enable = false,
#if defined(CONFIG_OTA_TLS_PINNED_ISRG)
        .cert_pem          = isrg_pem_start,
#else
        .crt_bundle_attach = esp_crt_bundle_attach,
#endif
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);

    if (client == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = esp_http_client_open(client, 0);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return err;
    }

    *content_len = esp_http_client_fetch_headers(client);
    *status      = esp_http_client_get_status_code(client);
    *out         = client;
    return ESP_OK;
}

static void http_close(esp_http_client_handle_t client)
{
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
}

/* Small text download (the manifest). Returns ESP_OK and a NUL-terminated buffer. */
static esp_err_t fetch_small(const char *url, char *buf, size_t cap, size_t *len_out)
{
    esp_http_client_handle_t client = NULL;
    int64_t clen = 0;
    int     status = 0;

    esp_err_t err = http_open(url, &client, &clen, &status);

    if (err != ESP_OK) {
        return err;
    }

    if (status != 200 || clen <= 0 || (size_t)clen >= cap) {
        ESP_LOGE(TAG, "Manifest: status=%d length=%lld", status, (long long)clen);
        http_close(client);
        return ESP_FAIL;
    }

    size_t got = 0;

    while (got < (size_t)clen) {
        int r = esp_http_client_read(client, buf + got, (int)((size_t)clen - got));

        if (r <= 0) {
            http_close(client);
            return ESP_FAIL;
        }

        got += (size_t)r;
    }

    buf[got] = '\0';
    *len_out = got;
    http_close(client);
    return ESP_OK;
}

/*
 * Download the image into `part`, hashing as it goes.
 * On failure `reason` is filled. On success the OTA handle has been ended (image validated).
 */
static esp_err_t download_image(const ota_job_t *job, const esp_partition_t *part,
                                char sha_hex_out[65], uint32_t *bytes_out,
                                char *reason, size_t reason_len)
{
    esp_http_client_handle_t client = NULL;
    int64_t clen = 0;
    int     status = 0;

    esp_err_t err = http_open(job->url, &client, &clen, &status);

    if (err != ESP_OK) {
        snprintf(reason, reason_len, "http_open_failed:%s", esp_err_to_name(err));
        return err;
    }

    if (status != 200) {
        snprintf(reason, reason_len, "http_status_%d", status);
        http_close(client);
        return ESP_FAIL;
    }

    if (clen != (int64_t)job->size) {
        snprintf(reason, reason_len, "size_mismatch:%lld_vs_%lu",
                 (long long)clen, (unsigned long)job->size);
        http_close(client);
        return ESP_FAIL;
    }

    uint8_t *buf = malloc(OTA_CHUNK);

    if (buf == NULL) {
        snprintf(reason, reason_len, "no_memory");
        http_close(client);
        return ESP_ERR_NO_MEM;
    }

    psa_hash_operation_t hop;

    if (sha256_begin(&hop) != ESP_OK) {
        snprintf(reason, reason_len, "hash_init_failed");
        free(buf);
        http_close(client);
        return ESP_FAIL;
    }

    esp_ota_handle_t handle = 0;

    err = esp_ota_begin(part, job->size, &handle);

    if (err != ESP_OK) {
        snprintf(reason, reason_len, "ota_begin_failed:%s", esp_err_to_name(err));
        psa_hash_abort(&hop);
        free(buf);
        http_close(client);
        return err;
    }

    ESP_LOGI(TAG, "Downloading %lu bytes into %s ...", (unsigned long)job->size, part->label);

    uint32_t total = 0;
    int      eagain = 0;
    int      last_logged = -1;
    int64_t  t0 = esp_timer_get_time();
    err = ESP_OK;

    while (total < job->size) {
        if (esp_timer_get_time() - t0 > OTA_TOTAL_TIMEOUT_US) {
            snprintf(reason, reason_len, "download_timeout");
            err = ESP_ERR_TIMEOUT;
            break;
        }

        size_t want = job->size - total;

        if (want > OTA_CHUNK) {
            want = OTA_CHUNK;
        }

        int r = esp_http_client_read(client, (char *)buf, (int)want);

        if (r == -ESP_ERR_HTTP_EAGAIN) {
            if (++eagain >= OTA_MAX_EAGAIN) {
                snprintf(reason, reason_len, "http_read_timeout");
                err = ESP_ERR_TIMEOUT;
                break;
            }

            continue;
        }

        if (r < 0) {
            snprintf(reason, reason_len, "http_read_error");
            err = ESP_FAIL;
            break;
        }

        if (r == 0) {
            if (esp_http_client_is_complete_data_received(client)) {
                break;
            }

            snprintf(reason, reason_len, "connection_closed_at_%lu", (unsigned long)total);
            err = ESP_FAIL;
            break;
        }

        eagain = 0;

        esp_err_t werr = esp_ota_write(handle, buf, (size_t)r);

        if (werr != ESP_OK) {
            snprintf(reason, reason_len, "%s:%s",
                     (werr == ESP_ERR_OTA_VALIDATE_FAILED) ? "image_invalid_header"
                                                           : "ota_write_failed",
                     esp_err_to_name(werr));
            err = werr;
            break;
        }

        psa_hash_update(&hop, buf, (size_t)r);
        total += (uint32_t)r;

        int pct = (int)(((uint64_t)total * 100u) / job->size);
        s_pct = pct;

        if (pct / 10 != last_logged) {
            last_logged = pct / 10;
            ESP_LOGI(TAG, "Download %d%% (%lu / %lu bytes)", pct,
                     (unsigned long)total, (unsigned long)job->size);
        }
    }

    free(buf);
    http_close(client);

    if (err == ESP_OK && total != job->size) {
        snprintf(reason, reason_len, "download_incomplete:%lu_of_%lu",
                 (unsigned long)total, (unsigned long)job->size);
        err = ESP_FAIL;
    }

    if (err != ESP_OK) {
        esp_ota_abort(handle);
        psa_hash_abort(&hop);
        return err;
    }

    s_phase = PHASE_VERIFYING;

    uint8_t digest[32];
    size_t  dlen = 0;

    if (psa_hash_finish(&hop, digest, sizeof(digest), &dlen) != PSA_SUCCESS) {
        snprintf(reason, reason_len, "hash_failed");
        esp_ota_abort(handle);
        return ESP_FAIL;
    }

    to_hex(digest, 32, sha_hex_out);
    *bytes_out = total;

    err = esp_ota_end(handle);

    if (err != ESP_OK) {
        snprintf(reason, reason_len, "image_invalid:%s", esp_err_to_name(err));
        return err;
    }

    return ESP_OK;
}

/* ------------------------------------------------------------------ NVS record */

static esp_err_t record_save(const ota_record_t *rec)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(OTA_NVS_NAMESPACE, NVS_READWRITE, &h);

    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_blob(h, OTA_NVS_KEY, rec, sizeof(*rec));

    if (err == ESP_OK) {
        err = nvs_commit(h);
    }

    nvs_close(h);
    return err;
}

static esp_err_t record_load(ota_record_t *rec)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(OTA_NVS_NAMESPACE, NVS_READONLY, &h);

    if (err != ESP_OK) {
        return err;
    }

    size_t len = sizeof(*rec);
    err = nvs_get_blob(h, OTA_NVS_KEY, rec, &len);
    nvs_close(h);

    if (err == ESP_OK && (len != sizeof(*rec) || rec->magic != OTA_REC_MAGIC)) {
        return ESP_ERR_INVALID_STATE;
    }

    return err;
}

static void record_clear(void)
{
    nvs_handle_t h;

    if (nvs_open(OTA_NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, OTA_NVS_KEY);
        nvs_commit(h);
        nvs_close(h);
    }
}

/* ------------------------------------------------------------------ job */

static bool get_str(const cJSON *root, const char *key, char *dst, size_t dst_len, bool required)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, key);

    if (!cJSON_IsString(it) || it->valuestring == NULL) {
        return !required;
    }

    if (strlen(it->valuestring) >= dst_len) {
        return false;
    }

    strcpy(dst, it->valuestring);
    return true;
}

static bool get_int(const cJSON *root, const char *key, int64_t *out)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, key);

    if (!cJSON_IsNumber(it) || it->valuedouble < 0 || it->valuedouble > 9.0e15) {
        return false;
    }

    *out = (int64_t)it->valuedouble;
    return true;
}

static bool url_scheme_ok(const char *url)
{
    if (strncmp(url, "https://", 8) == 0) {
        return true;
    }

#ifdef CONFIG_OTA_ALLOW_HTTP
    if (strncmp(url, "http://", 7) == 0) {
        return true;
    }
#endif

    return false;
}

static void run_job(ota_job_t *job)
{
    const char *id = job->command_id;
    char reason[96] = "";
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    const esp_partition_t *running = esp_ota_get_running_partition();
    const char *old_ver = ota_manager_fw_version();

    ESP_LOGI(TAG, "==============================================");
    ESP_LOGI(TAG, "OTA COMMAND VALIDATED");
    ESP_LOGI(TAG, "Command ID : %s", id);
    ESP_LOGI(TAG, "Version    : %s (running: %s)", job->version, old_ver);
    ESP_LOGI(TAG, "Size       : %lu bytes", (unsigned long)job->size);
    ESP_LOGI(TAG, "SHA-256    : %s", job->sha256);
    ESP_LOGI(TAG, "Running    : %s", running ? running->label : "?");
    ESP_LOGI(TAG, "Target     : %s", part ? part->label : "NONE");
    ESP_LOGI(TAG, "==============================================");

    if (part == NULL) {
        fail(id, "no_ota_partition_flash_ota_partition_table_over_usb_first", NULL);
        return;
    }

    if (job->size > part->size) {
        snprintf(reason, sizeof(reason), "image_too_large:%lu_gt_%lu",
                 (unsigned long)job->size, (unsigned long)part->size);
        fail(id, reason, NULL);
        return;
    }

    if (publish_status(id, "ACKNOWLEDGED", NULL, NULL) < 0) {
        ESP_LOGE(TAG, "ACK publish failed; OTA not started.");
        return;
    }

    /* Manifest first (small); it is handed to the verification hook as-is. */
    char    *manifest = NULL;
    size_t   manifest_len = 0;
    char     manifest_sha[65] = "";

    if (job->manifest_url[0] != '\0') {
        manifest = malloc(OTA_MANIFEST_MAX + 1);

        if (manifest == NULL ||
            fetch_small(job->manifest_url, manifest, OTA_MANIFEST_MAX + 1, &manifest_len) != ESP_OK) {
            free(manifest);
            fail(id, "manifest_download_failed", NULL);
            return;
        }

        sha256_buf((const uint8_t *)manifest, manifest_len, manifest_sha);
        ESP_LOGI(TAG, "Manifest: %u bytes, SHA-256 %s", (unsigned)manifest_len, manifest_sha);
    }

    s_pct = 0;
    s_phase = PHASE_DOWNLOADING;

    char     actual_sha[65] = "";
    uint32_t bytes = 0;

    esp_err_t err = download_image(job, part, actual_sha, &bytes, reason, sizeof(reason));

    if (err != ESP_OK) {
        s_phase = PHASE_IDLE;
        free(manifest);
        fail(id, reason, NULL);
        return;
    }

    if (strcasecmp(actual_sha, job->sha256) != 0) {
        ESP_LOGE(TAG, "SHA-256 mismatch: expected %s, got %s", job->sha256, actual_sha);
        s_phase = PHASE_IDLE;
        free(manifest);
        fail(id, "sha256_mismatch", NULL);
        return;
    }

    ESP_LOGI(TAG, "SHA-256 verified: %s", actual_sha);

    esp_app_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    err = esp_ota_get_partition_description(part, &desc);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not read the new image's descriptor: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "New image: project=%s version=%s idf=%s",
                 desc.project_name, desc.version, desc.idf_ver);
    }

    if (s_hook != NULL) {
        char hreason[48] = "rejected";
        esp_err_t herr = s_hook(part, &desc, manifest, manifest_len, hreason, sizeof(hreason));

        if (herr != ESP_OK) {
            snprintf(reason, sizeof(reason), "verify_hook_rejected:%s", hreason);
            s_phase = PHASE_IDLE;
            free(manifest);
            fail(id, reason, NULL);
            return;
        }

        ESP_LOGI(TAG, "Verification hook accepted the image.");
    } else {
        ESP_LOGW(TAG, "No verification hook installed: image accepted on SHA-256 + "
                      "ESP-IDF image checks only (no signature check).");
    }

    free(manifest);

    /* Record BEFORE switching the slot, so whichever image boots next can tell what happened. */
    ota_record_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.magic = OTA_REC_MAGIC;
    snprintf(rec.command_id, sizeof(rec.command_id), "%s", id);
    snprintf(rec.target_slot, sizeof(rec.target_slot), "%s", part->label);
    snprintf(rec.old_version, sizeof(rec.old_version), "%s", old_ver);
    snprintf(rec.new_version, sizeof(rec.new_version), "%s", desc.version);
    rec.size = bytes;

    if (record_save(&rec) != ESP_OK) {
        s_phase = PHASE_IDLE;
        fail(id, "nvs_record_save_failed", NULL);
        return;
    }

    err = esp_ota_set_boot_partition(part);

    if (err != ESP_OK) {
        record_clear();
        s_phase = PHASE_IDLE;
        snprintf(reason, sizeof(reason), "set_boot_failed:%s", esp_err_to_name(err));
        fail(id, reason, NULL);
        return;
    }

    s_phase = PHASE_REBOOTING;

    ota_extra_t x = {
        .version         = desc.version,
        .old_version     = old_ver,
        .slot            = part->label,
        .manifest_sha256 = manifest_sha[0] ? manifest_sha : NULL,
        .evidence        = "sha256_verified",
        .bytes           = bytes,
        .has_bytes       = true,
    };

    publish_status(id, "EXECUTED", NULL, &x);

    ESP_LOGW(TAG, "Boot slot switched to %s. Rebooting in %d ms to run the new image.",
             part->label, OTA_REBOOT_DELAY_MS);
    vTaskDelay(pdMS_TO_TICKS(OTA_REBOOT_DELAY_MS));
    esp_restart();
}

static void ota_job_task(void *arg)
{
    char      *payload = (char *)arg;
    ota_job_t *job = calloc(1, sizeof(*job));
    cJSON     *root = cJSON_Parse(payload);

    free(payload);

    if (job == NULL || root == NULL || !cJSON_IsObject(root)) {
        ESP_LOGE(TAG, "OTA message ignored: invalid JSON or no memory.");
        cJSON_Delete(root);
        free(job);
        vTaskDelete(NULL);
        return;
    }

    do {
        if (!get_str(root, "command_id", job->command_id, sizeof(job->command_id), true) ||
            !is_valid_command_id(job->command_id)) {
            ESP_LOGE(TAG, "OTA message ignored: missing or invalid command_id.");
            break;
        }

        const char *id = job->command_id;
        char dev[48] = "";
        const char *local = mqtt_link_get_device_id();

        if (get_str(root, "device_id", dev, sizeof(dev), false) && dev[0] != '\0' &&
            (local == NULL || strcmp(dev, local) != 0)) {
            fail(id, "wrong_device_id", NULL);
            break;
        }

        int64_t size = 0;

        if (!get_str(root, "version", job->version, sizeof(job->version), true) ||
            !get_str(root, "sha256", job->sha256, sizeof(job->sha256), true) ||
            !get_str(root, "url", job->url, sizeof(job->url), true) ||
            !get_str(root, "manifest_url", job->manifest_url, sizeof(job->manifest_url), false) ||
            !get_int(root, "size", &size) || !get_int(root, "issued_at", &job->issued_at) ||
            !get_int(root, "expires_at", &job->expires_at)) {
            fail(id, "invalid_or_missing_field", NULL);
            break;
        }

        job->size = (uint32_t)size;

        if (size <= 0 || size > 0x7FFFFFFF || !is_hex64(job->sha256) ||
            job->expires_at <= job->issued_at) {
            fail(id, "invalid_field_value", NULL);
            break;
        }

        if (!url_scheme_ok(job->url) ||
            (job->manifest_url[0] != '\0' && !url_scheme_ok(job->manifest_url))) {
            fail(id, "url_must_be_https", NULL);
            break;
        }

        if (!net_time_is_trusted()) {
            fail(id, "time_untrusted", NULL);
            break;
        }

        int64_t now = 0;

        if (net_get_trusted_utc_time(&now) != ESP_OK) {
            fail(id, "time_unavailable", NULL);
            break;
        }

        if (now >= job->expires_at) {
            fail(id, "command_expired", NULL);
            break;
        }

        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool was_busy = s_busy;
        s_busy = true;
        xSemaphoreGive(s_lock);

        if (was_busy) {
            fail(id, "ota_busy", NULL);
            break;     /* do not clear the flag: the other job owns it */
        }

        run_job(job);

        /* Only reached when the job failed (success reboots). */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_busy = false;
        xSemaphoreGive(s_lock);
        s_phase = PHASE_IDLE;
    } while (0);

    ESP_LOGI(TAG, "OTA task stack headroom: %u bytes",
             (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)));
    cJSON_Delete(root);
    free(job);
    vTaskDelete(NULL);
}

bool ota_manager_handle_message(const char *topic, const char *payload, size_t payload_len)
{
#ifndef CONFIG_OTA_ENABLED
    (void)topic; (void)payload; (void)payload_len;
    return false;
#else
    if (!s_initialised || payload == NULL || payload_len == 0 ||
        strstr(payload, "\"type\"") == NULL || strstr(payload, "\"OTA\"") == NULL) {
        return false;
    }

    (void)topic;     /* caller only passes the command topic */

    char *copy = malloc(payload_len + 1);

    if (copy == NULL) {
        ESP_LOGE(TAG, "OTA message dropped: no memory.");
        return true;
    }

    memcpy(copy, payload, payload_len);
    copy[payload_len] = '\0';

    /* Done in its own task: the caller is the MQTT event context and must not block. */
    if (xTaskCreate(ota_job_task, "ota_job", CONFIG_OTA_TASK_STACK_SIZE, copy, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "OTA message dropped: could not create the job task.");
        free(copy);
    }

    return true;
#endif
}

/* ------------------------------------------------------------------ boot-time result */

static void health_task(void *arg)
{
    (void)arg;

    const ota_record_t *rec = &s_boot_record;
    const int timeout_s = CONFIG_OTA_HEALTH_TIMEOUT_S;
    int waited = 0;

    ESP_LOGW(TAG, "First boot after an update (id=%s, %s -> %s). Waiting for MQTT before "
                  "marking the image valid (timeout %d s).",
             rec->command_id, rec->old_version, rec->new_version, timeout_s);

    while (!mqtt_link_is_connected()) {
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (++waited >= timeout_s) {
            if (s_boot_kind == BOOT_NEW_IMAGE) {
                ESP_LOGE(TAG, "New image never reached MQTT within %d s: ROLLING BACK.", timeout_s);
                esp_ota_mark_app_invalid_rollback_and_reboot();
            }

            ESP_LOGE(TAG, "MQTT not connected after %d s; will retry reporting.", timeout_s);
            waited = 0;
        }
    }

    vTaskDelay(pdMS_TO_TICKS(3000));   /* let the session settle */

    if (s_boot_kind == BOOT_NEW_IMAGE) {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();

        ESP_LOGW(TAG, "New image marked VALID (%s). Rollback cancelled.", esp_err_to_name(err));

        ota_extra_t x = {
            .version     = ota_manager_fw_version(),
            .old_version = rec->old_version,
            .slot        = rec->target_slot,
            .evidence    = "new_image_running_mqtt_connected",
        };

        if (publish_status(rec->command_id, "CONFIRMED", NULL, &x) >= 0) {
            record_clear();
        }
    } else {
        ota_extra_t x = {
            .version     = ota_manager_fw_version(),
            .old_version = rec->old_version,
        };

        if (publish_status(rec->command_id, "FAILED", "rolled_back", &x) >= 0) {
            record_clear();
        }
    }

    vTaskDelete(NULL);
}

esp_err_t ota_manager_init(void)
{
    if (s_initialised) {
        return ESP_OK;
    }

    s_lock = xSemaphoreCreateMutex();

    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;

    if (running != NULL) {
        esp_ota_get_state_partition(running, &st);
    }

    ESP_LOGI(TAG, "Running image: version=%s slot=%s state=%d",
             ota_manager_fw_version(), running ? running->label : "?", (int)st);

    if (esp_ota_get_next_update_partition(NULL) == NULL) {
        ESP_LOGW(TAG, "No OTA partitions in the partition table: OTA commands will be refused. "
                      "Flash the OTA partition table over USB once.");
    }

    esp_err_t err = record_load(&s_boot_record);

    if (err == ESP_OK) {
        if (running != NULL && strcmp(running->label, s_boot_record.target_slot) == 0) {
            s_boot_kind = BOOT_NEW_IMAGE;
        } else {
            s_boot_kind = BOOT_ROLLED_BACK;
        }

        if (xTaskCreate(health_task, "ota_health", 4096, NULL, 3, NULL) != pdPASS) {
            ESP_LOGE(TAG, "Could not create the OTA health task.");
        }
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "OTA record unreadable (%s); ignoring it.", esp_err_to_name(err));
        record_clear();
    }

    s_initialised = true;
    return ESP_OK;
}
