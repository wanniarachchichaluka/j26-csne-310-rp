#include "cmd_auth.h"

#include <inttypes.h>
#include <math.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"
#include "nvs.h"
#include "psa/crypto.h"

#include "cmd_auth_core.h"
#include "mqtt_link.h"

static const char *TAG = "CMD_AUTH";

#define NS          "cmd_auth"
#define KEY_NAME    "k"
#define SEQ_NAME    "seq"

#if defined(CONFIG_CMD_AUTH_MODE_ENFORCE)
#define MODE_ENFORCE 1
#define MODE_NAME "enforce"
#elif defined(CONFIG_CMD_AUTH_MODE_PERMISSIVE)
#define MODE_ENFORCE 0
#define MODE_NAME "permissive"
#else
#define MODE_ENFORCE 0
#define MODE_NAME "off"
#endif

#if !defined(CONFIG_CMD_AUTH_MODE_OFF)
#define AUTH_ACTIVE 1
#else
#define AUTH_ACTIVE 0
#endif

static uint8_t  s_key[CA_KEY_BYTES];
static bool     s_have_key;
static uint32_t s_last_seq;
static uint32_t s_verified, s_rejected, s_unsigned;
static bool     s_psa_ready;

const char *cmd_auth_mode_name(void) { return MODE_NAME; }
bool cmd_auth_has_key(void) { return s_have_key; }
uint32_t cmd_auth_get_last_seq(void) { return s_last_seq; }
uint32_t cmd_auth_get_verified_count(void) { return s_verified; }
uint32_t cmd_auth_get_rejected_count(void) { return s_rejected; }
uint32_t cmd_auth_get_unsigned_count(void) { return s_unsigned; }

/* HMAC-SHA256 through the PSA API (mbedTLS 4). Returns 0 on success. */
static int hmac_sha256(const uint8_t *key, size_t key_len,
                       const uint8_t *msg, size_t msg_len,
                       uint8_t out[CA_MAC_BYTES])
{
    if (!s_psa_ready) {
        if (psa_crypto_init() != PSA_SUCCESS) {
            return -1;
        }
        s_psa_ready = true;
    }

    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
    psa_set_key_bits(&attr, key_len * 8);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));

    psa_key_id_t id = 0;

    if (psa_import_key(&attr, key, key_len, &id) != PSA_SUCCESS) {
        return -1;
    }

    size_t out_len = 0;
    psa_status_t st = psa_mac_compute(id, PSA_ALG_HMAC(PSA_ALG_SHA_256),
                                      msg, msg_len, out, CA_MAC_BYTES, &out_len);
    psa_destroy_key(id);

    return (st == PSA_SUCCESS && out_len == CA_MAC_BYTES) ? 0 : -1;
}

static void log_fingerprint(const char *what)
{
    static const uint8_t label[] = "SG1-fp";
    uint8_t mac[CA_MAC_BYTES];
    char hex[2 * 4 + 1];

    if (hmac_sha256(s_key, sizeof(s_key), label, sizeof(label) - 1, mac) == 0) {
        ca_hex_encode(mac, 4, hex);
        ESP_LOGI(TAG, "%s | key fingerprint=%s", what, hex);
    }
}

esp_err_t cmd_auth_init(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS open failed (%s): no key available.", esp_err_to_name(err));
        return ESP_OK;
    }

    size_t len = sizeof(s_key);
    s_have_key = (nvs_get_blob(h, KEY_NAME, s_key, &len) == ESP_OK && len == sizeof(s_key));
    (void)nvs_get_u32(h, SEQ_NAME, &s_last_seq);

#ifdef CONFIG_CMD_AUTH_BOOTSTRAP_KEY_HEX
    {
        const char *hex = CONFIG_CMD_AUTH_BOOTSTRAP_KEY_HEX;

        if (hex[0] != '\0') {
            uint8_t k[CA_KEY_BYTES];
#ifdef CONFIG_CMD_AUTH_BOOTSTRAP_OVERWRITE
            const bool overwrite = true;
#else
            const bool overwrite = false;
#endif
            if (!ca_hex_decode(hex, k, sizeof(k))) {
                ESP_LOGE(TAG, "Bootstrap key is not 64 hex characters: ignored.");
            } else if (s_have_key && !overwrite) {
                ESP_LOGW(TAG, "Bootstrap key present in this build but NVS already has a key: "
                              "left unchanged. Rebuild with the option empty.");
            } else if (nvs_set_blob(h, KEY_NAME, k, sizeof(k)) == ESP_OK &&
                       nvs_set_u32(h, SEQ_NAME, 0) == ESP_OK &&
                       nvs_commit(h) == ESP_OK) {
                memcpy(s_key, k, sizeof(s_key));
                s_have_key = true;
                s_last_seq = 0;
                ESP_LOGW(TAG, "Device key written to NVS. Rebuild with the bootstrap option EMPTY.");
            } else {
                ESP_LOGE(TAG, "Writing the bootstrap key to NVS failed.");
            }
            memset(k, 0, sizeof(k));
        }
    }
#endif

    nvs_close(h);

    ESP_LOGI(TAG, "Command authentication mode=%s key=%s last_seq=%" PRIu32,
             MODE_NAME, s_have_key ? "present" : "absent", s_last_seq);

    if (s_have_key) {
        log_fingerprint("Key loaded");
    }

#if MODE_ENFORCE
    if (!s_have_key) {
        ESP_LOGE(TAG, "ENFORCE mode without a key: every command will be rejected "
                      "(auth_no_key). Local safety is unaffected.");
    }
#endif

    return ESP_OK;
}

#if AUTH_ACTIVE
static bool get_str(const cJSON *o, const char *name, const char **out)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, name);

    if (!cJSON_IsString(it) || it->valuestring == NULL) {
        return false;
    }

    *out = it->valuestring;
    return true;
}

static bool get_int(const cJSON *o, const char *name, int64_t *out)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, name);

    if (!cJSON_IsNumber(it)) {
        return false;
    }

    double d = it->valuedouble;

    if (!isfinite(d) || d < 0.0 || d >= 9007199254740992.0 || d != (double)(int64_t)d) {
        return false;
    }

    *out = (int64_t)d;
    return true;
}

static void persist_seq(uint32_t seq, bool *ok)
{
    nvs_handle_t h;

    *ok = false;

    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }

    *ok = (nvs_set_u32(h, SEQ_NAME, seq) == ESP_OK && nvs_commit(h) == ESP_OK);
    nvs_close(h);
}

static cmd_auth_decision_t reject(const char *id, const char *why, const char **reason)
{
    s_rejected++;
    *reason = why;
    ESP_LOGW(TAG, "COMMAND REJECTED BY AUTH | id=%s | reason=%s | rejected_total=%" PRIu32,
             id != NULL ? id : "unavailable", why, s_rejected);
    return CMD_AUTH_REJECT;
}

#endif /* AUTH_ACTIVE */

cmd_auth_decision_t cmd_auth_check(const char *payload, size_t len, const char **reason)
{
    static const char *none = "";

    *reason = none;

#if !AUTH_ACTIVE
    (void)payload;
    (void)len;
    return CMD_AUTH_ALLOW;
#else
    if (payload == NULL || len == 0) {
        return CMD_AUTH_ALLOW;      /* downstream validation rejects it */
    }

    cJSON *root = cJSON_ParseWithLength(payload, len);

    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return CMD_AUTH_ALLOW;      /* not a command: downstream rejects it */
    }

    const char *command_id = NULL;
    const char *mac_hex = NULL;
    int64_t seq64 = 0;
    const bool has_mac = get_str(root, "mac", &mac_hex);
    const bool has_seq = get_int(root, "seq", &seq64);

    (void)get_str(root, "command_id", &command_id);

    cmd_auth_decision_t out;

    if (!has_mac) {
        if (MODE_ENFORCE) {
            out = reject(command_id, "auth_missing", reason);
        } else {
            s_unsigned++;
            ESP_LOGW(TAG, "Unsigned command accepted (permissive mode) | id=%s | unsigned_total=%" PRIu32,
                     command_id != NULL ? command_id : "unavailable", s_unsigned);
            out = CMD_AUTH_ALLOW;
        }
        cJSON_Delete(root);
        return out;
    }

    if (!s_have_key) {
        if (MODE_ENFORCE) {
            out = reject(command_id, "auth_no_key", reason);
        } else {
            s_unsigned++;
            ESP_LOGW(TAG, "Signed command but no device key yet: accepted unverified (permissive).");
            out = CMD_AUTH_ALLOW;
        }
        cJSON_Delete(root);
        return out;
    }

    const char *type = NULL;
    const char *desired = NULL, *version = NULL, *sha = NULL, *url = NULL, *murl = NULL;
    int64_t issued = 0, expires = 0, size = 0;
    ca_fields_t f = {0};

    (void)get_str(root, "type", &type);
    f.is_ota = (type != NULL && strcmp(type, "OTA") == 0);
    f.device_id = mqtt_link_get_device_id();
    f.command_id = command_id;
    f.seq = (uint32_t)seq64;

    bool ok = has_seq && seq64 <= (int64_t)UINT32_MAX && command_id != NULL &&
              get_int(root, "issued_at", &issued) && get_int(root, "expires_at", &expires);

    if (ok && !f.is_ota) {
        ok = get_str(root, "desired_state", &desired);
    } else if (ok) {
        ok = get_str(root, "version", &version) && get_str(root, "sha256", &sha) &&
             get_str(root, "url", &url) && get_int(root, "size", &size);
        (void)get_str(root, "manifest_url", &murl);
    }

    if (!ok || f.device_id == NULL) {
        out = reject(command_id, "auth_format", reason);
        cJSON_Delete(root);
        return out;
    }

    f.desired_state = desired;
    f.version = version;
    f.sha256 = sha;
    f.url = url;
    f.manifest_url = murl;
    f.size = size;
    f.issued_at = issued;
    f.expires_at = expires;

    ca_result_t r = ca_verify(&f, s_key, sizeof(s_key), mac_hex, hmac_sha256);

    if (r == CA_ERR_FORMAT) {
        out = reject(command_id, "auth_format", reason);
    } else if (r != CA_OK) {
        out = reject(command_id, "auth_bad_mac", reason);
    } else if (f.seq <= s_last_seq) {
        out = reject(command_id, "auth_replay", reason);
    } else {
        s_last_seq = f.seq;     /* advance in RAM first: a reset can never re-open a window */
        bool saved;
        persist_seq(f.seq, &saved);

        if (!saved && MODE_ENFORCE) {
            out = reject(command_id, "auth_store_failed", reason);
        } else {
            s_verified++;
            ESP_LOGI(TAG, "Command authenticated | id=%s | seq=%" PRIu32 "%s", command_id, f.seq,
                     saved ? "" : " | WARNING: seq not persisted");
            out = CMD_AUTH_ALLOW;
        }
    }

    cJSON_Delete(root);
    return out;
#endif
}
