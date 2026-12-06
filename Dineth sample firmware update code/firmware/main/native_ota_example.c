/* OTA example

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_app_format.h"
#include "esp_app_desc.h"
#include "esp_http_client.h"
#include "esp_flash_partitions.h"
#include "esp_partition.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
#include "driver/uart.h"     // E1: serial commands read through the UART driver
#include "protocol_examples_common.h"
#include "errno.h"
#include "c4_desc.h"          // WP3: signed update description
#include "psa/crypto.h"       // WP3 Part 3: SHA-256 of the image while downloading
#include "esp_timer.h"        // WP3 Part 3: time spent hashing (microseconds)
#include <time.h>
#include "esp_netif_sntp.h"   // WP3 Part 4: network time (SNTP)

#if CONFIG_EXAMPLE_CONNECT_WIFI
#include "esp_wifi.h"
#endif

#define BUFFSIZE 1024
#define HASH_LEN 32 /* SHA-256 digest length */

/* ---- Fault injection switch (Component 4 test addition) ----
 * E1: every test switch below (#ifndef) can also be set from the build command
 * (see main/CMakeLists.txt); the values written here are always the normal ones.
 * 0 = normal firmware.
 * 1 = deliberately broken firmware: it crashes while on probation,
 *     before it can confirm itself. Used ONLY to test that the
 *     bootloader rolls back on its own. Always set back to 0 after testing. */
#ifndef FAULT_INJECT_CRASH_ON_PROBATION
#define FAULT_INJECT_CRASH_ON_PROBATION 0
#endif
#ifndef FAULT_INJECT_HANG_ON_PROBATION
#define FAULT_INJECT_HANG_ON_PROBATION 0 // 1 = deliberately get stuck on probation (tests the timeout)
#endif
#define PROBATION_TIMEOUT_MS 30000         // max time allowed on probation before forced rollback (30 s)
#define MAX_DOWNLOAD_MS 120000   // WP1: the whole download must finish within 120 s (measured normal: ~24.5 s)
/* While it’s 1, every firmware you build will crash during probation and roll back. You can use this to test that the bootloader rolls back on its own. Always set back to 0 after testing. */

/* ---- Phase 2: actuation-level self-test (Component 4 novelty) ----
 * Stage 1 stand-in: a jumper wire from GPIO26 to GPIO27.
 *   GPIO26 = relay command (output), GPIO27 = feedback sensor (input). */
#ifndef USE_ACTUATION_TEST
#define USE_ACTUATION_TEST       1       // 1 = new actuation self-test, 0 = old BOOT button check (baseline, for E1)
#endif
#define RELAY_CMD_GPIO           GPIO_NUM_26 // output: stands in for the relay command
#define RELAY_FB_GPIO            GPIO_NUM_27 // input: stands in for the feedback sensor
#define SETTLE_MS                100         // wait after switching before reading feedback
#define TEST_CYCLES              3           // number of OFF/ON rounds
#ifndef FAULT_INJECT_STUCK_RELAY
#define FAULT_INJECT_STUCK_RELAY 0   // 1 = build firmware whose relay command silently does nothing
#endif

/* ---- WP3 Part 4: time source for the freshness checks ----
 * 0 = normal SNTP. TEST ONLY: 1 = pretend no time server answers (the board must use its time floor),
 * 2 = pretend the time server lies and reports 60 days in the past. Always set back to 0 after testing. */
#ifndef TEST_TIME_MODE
#define TEST_TIME_MODE 0
#endif
#define C4_NTP_SERVER  "pool.ntp.org"
#define SNTP_WAIT_MS   15000          // lwIP may wait up to 5 s before the first request (startup delay)

/* ---- WP2 mutation testing ----
 * 0 = normal firmware. n = remove ONE defence, to prove the bench test for it can fail.
 * Base side (flash as v50):  1 downgrade check, 2 floor check, 3 announced-size check,
 *   4 byte counter, 5 download deadline, 6 NO_DATA check, 7 RESTART detection at boot,
 *   8 FAILED_BEFORE check.
 * Image side (served):        9 self-test always passes (build with FAULT_INJECT_STUCK_RELAY 1, v52),
 *   10 no probation guard (build with FAULT_INJECT_HANG_ON_PROBATION 1, v54).
 * WP3 (base side):            11 description signatures not checked, 12 device type not checked,
 *   13 image SHA-256 not compared, 14 size limit = slot instead of the signed size (WP2 behaviour),
 *   15 expiry not checked, 16 seq not checked,
 *   17 retry granted for any restart cause, 18 no retry limit.
 * Always set back to 0 after a mutant build. */
#ifndef MUTANT
#define MUTANT 0
#endif

static const char *TAG = "native_ota_example";

/* ---- WP1: structured event lines ----
 * Every decision prints ONE line tagged C4EVT with key=value fields,
 * so a PC script can read results without parsing free text. */
#define EVT_TAG "C4EVT"
#define EVT(fmt, ...) ESP_LOGI(EVT_TAG, "ev=" fmt, ##__VA_ARGS__)

static const char *reset_name(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:  return "POWERON";   // power-up or EN button
    case ESP_RST_SW:       return "SW";        // esp_restart(), e.g. after an update
    case ESP_RST_PANIC:    return "PANIC";     // crash (abort, exception)
    case ESP_RST_TASK_WDT: return "TASK_WDT";  // a task stopped responding
    case ESP_RST_INT_WDT:  return "INT_WDT";
    case ESP_RST_BROWNOUT: return "BROWNOUT";  // supply voltage dropped
    default:               return "OTHER";
    }
}

static const char *state_name(esp_ota_img_states_t st)
{
    switch (st) {
    case ESP_OTA_IMG_NEW:            return "NEW";
    case ESP_OTA_IMG_PENDING_VERIFY: return "PENDING_VERIFY";
    case ESP_OTA_IMG_VALID:          return "VALID";
    case ESP_OTA_IMG_INVALID:        return "INVALID";
    case ESP_OTA_IMG_ABORTED:        return "ABORTED";
    default:                         return "UNDEFINED";
    }
}
/*an ota data write buffer ready to write to the flash*/
static char ota_write_data[BUFFSIZE + 1] = { 0 };
extern const uint8_t server_cert_pem_start[] asm("_binary_ca_cert_pem_start");
extern const uint8_t server_cert_pem_end[] asm("_binary_ca_cert_pem_end");

#define OTA_URL_SIZE 256

static void http_cleanup(esp_http_client_handle_t client)
{
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
}

static void __attribute__((noreturn)) task_fatal_error(void)
{
    ESP_LOGE(TAG, "Exiting task due to fatal error...");
    (void)vTaskDelete(NULL);

    while (1) {
        ;
    }
}

static void print_sha256 (const uint8_t *image_hash, const char *label)
{
    char hash_print[HASH_LEN * 2 + 1];
    hash_print[HASH_LEN * 2] = 0;
    for (int i = 0; i < HASH_LEN; ++i) {
        sprintf(&hash_print[i * 2], "%02x", image_hash[i]);
    }
    ESP_LOGI(TAG, "%s: %s", label, hash_print);
}

static void infinite_loop(void)
{
    int i = 0;
    ESP_LOGI(TAG, "When a new firmware is available on the server, press the reset button to download it");
    while(1) {
        ESP_LOGI(TAG, "Waiting for a new firmware ... %d", ++i);
        vTaskDelay(2000 / portTICK_PERIOD_MS);
    }
}

/* Downgrade protection (Component 4 addition).
 * Turn a version text like "5" into a number, so 9 and 10 compare correctly
 * (as plain text, "10" would sort before "9").
 * Returns false if the text is not a plain whole number. */
static bool parse_version(const char *text, long *out)
{
    char *end = NULL;
    long value = strtol(text, &end, 10);
    if (end == text || *end != '\0' || value < 0) {
        return false;
    }
    *out = value;
    return true;
}

/* ---- WP1 Part 3: update record in NVS ----
 * NVS (non-volatile storage) keeps this record through restarts and power loss:
 * restart counter, minimum version (floor), failed updates in a row,
 * and the last 8 update outcomes. */
#define REC_NS      "c4rec"   // NVS namespace for the update record
#define REC_KEY     "rec"     // key of the record blob
#define REC_LOG_LEN 8         // keep the last 8 outcomes (ring buffer)
#define FAIL_ALERT  3         // this many failed updates in a row -> ANOMALY event

enum { OUT_CONFIRMED = 1, OUT_ROLLBACK = 2, OUT_REFUSED = 3, OUT_INTERRUPTED = 4 };   // 4: WP3 Part 5
enum { R_NONE = 0, R_SELFTEST, R_TIMEOUT, R_RESTART, R_DOWNGRADE, R_BELOW_FLOOR, R_FAILED_BEFORE,
       R_BAD_VERSION, R_TOO_BIG, R_DEADLINE, R_VALIDATION, R_INCOMPLETE,
       R_DESC_FORMAT, R_SIG, R_WRONG_TARGET, R_MISMATCH,            // WP3 Part 2
       R_SIZE_MISMATCH, R_HASH_MISMATCH,                           // WP3 Part 3
       R_EXPIRED, R_SEQ_OLD, R_COUNT };                             // WP3 Part 4

static const char *const OUT_NAME[] = { "NONE", "CONFIRMED", "ROLLBACK", "REFUSED", "INTERRUPTED" };
static const char *const REASON_NAME[R_COUNT] = { "NONE", "SELFTEST", "TIMEOUT", "RESTART", "DOWNGRADE",
    "BELOW_FLOOR", "FAILED_BEFORE", "BAD_VERSION", "TOO_BIG", "DEADLINE", "VALIDATION", "INCOMPLETE",
    "DESC_FORMAT", "SIG", "WRONG_TARGET", "MISMATCH", "SIZE_MISMATCH", "HASH_MISMATCH",
    "EXPIRED", "SEQ_OLD" };

typedef struct {
    uint32_t boot;      // restart number when it happened (the board has no clock)
    uint32_t ver;       // firmware version concerned
    uint8_t  outcome;   // OUT_CONFIRMED, OUT_ROLLBACK or OUT_REFUSED
    uint8_t  reason;    // R_... value
    uint8_t  pad[2];
} rec_entry_t;

typedef struct {
    uint32_t boots;     // restart counter
    uint32_t min_ver;   // floor: highest confirmed version
    uint32_t fails;     // failed updates in a row
    uint32_t seen_bad;  // last failed version already recorded
    uint32_t next;      // entries written so far; next slot = next % REC_LOG_LEN
    rec_entry_t log[REC_LOG_LEN];
} rec_t;

static rec_t s_rec;            // RAM copy of the record
static uint32_t s_my_ver = 0;  // this image's version as a number

/* Read the record from NVS. The first time there is none, so it starts empty. */
static void rec_load(void)
{
    memset(&s_rec, 0, sizeof(s_rec));
    nvs_handle_t h;
    if (nvs_open(REC_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = sizeof(s_rec);
    if (nvs_get_blob(h, REC_KEY, &s_rec, &len) != ESP_OK || len != sizeof(s_rec)) {
        memset(&s_rec, 0, sizeof(s_rec));      // missing or different format: start empty
    }
    nvs_close(h);
}

/* Write the whole record back as one blob; nvs_commit() makes it permanent. */
static void rec_save(void)
{
    nvs_handle_t h;
    if (nvs_open(REC_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "Could not open the update record for writing");
        return;
    }
    if (nvs_set_blob(h, REC_KEY, &s_rec, sizeof(s_rec)) != ESP_OK || nvs_commit(h) != ESP_OK) {
        ESP_LOGE(TAG, "Could not save the update record");
    }
    nvs_close(h);
}

/* Add one outcome to the ring buffer, update the failure count, then save. */
static void rec_add(uint8_t outcome, uint8_t reason, uint32_t ver)
{
    rec_entry_t *e = &s_rec.log[s_rec.next % REC_LOG_LEN];
    e->boot = s_rec.boots;
    e->ver = ver;
    e->outcome = outcome;
    e->reason = reason;
    s_rec.next++;
    if (outcome == OUT_ROLLBACK)  s_rec.fails++;
    if (outcome == OUT_CONFIRMED) s_rec.fails = 0;
    rec_save();
}

/* Print the record as event lines, oldest log entry first. */
static void rec_print(void)
{
    uint32_t n = s_rec.next < REC_LOG_LEN ? s_rec.next : REC_LOG_LEN;
    EVT("RECORD boots=%" PRIu32 " min_ver=%" PRIu32 " fails=%" PRIu32 " entries=%" PRIu32,
        s_rec.boots, s_rec.min_ver, s_rec.fails, n);
    for (uint32_t i = 0; i < n; i++) {
        const rec_entry_t *e = &s_rec.log[(s_rec.next - n + i) % REC_LOG_LEN];
        EVT("LOG n=%" PRIu32 " boot=%" PRIu32 " ver=%" PRIu32 " outcome=%s reason=%s", i + 1, e->boot, e->ver,
            e->outcome <= OUT_INTERRUPTED ? OUT_NAME[e->outcome] : "?",
            e->reason < R_COUNT ? REASON_NAME[e->reason] : "?");
    }
    if (s_rec.fails >= FAIL_ALERT) {
        EVT("ANOMALY reason=REPEATED_FAILURES fails=%" PRIu32, s_rec.fails);
    }
}

/* ---- WP3 Part 5: interrupted-probation retry ----
 * A restart during probation makes the bootloader return to the previous image. If the reset
 * reason says the power was lost (POWERON / EXT), the new image was interrupted, not faulty:
 * the board allows ONE more install of the same signed version. Any other cause stays a failure.
 * Kept under its own NVS key, so the update record keeps its layout. */
#define RETRY_KEY "retry"
#define RETRY_MAX 1
typedef struct {
    uint32_t ver;    // version that was interrupted (0 = none)
    uint32_t used;   // retries already granted for it
} retry_t;
static retry_t s_retry;
static bool s_retry_granted = false;            // set when this boot installs a retry

static void retry_load(void)
{
    memset(&s_retry, 0, sizeof(s_retry));
    nvs_handle_t h;
    if (nvs_open(REC_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = sizeof(s_retry);
    if (nvs_get_blob(h, RETRY_KEY, &s_retry, &len) != ESP_OK || len != sizeof(s_retry)) {
        memset(&s_retry, 0, sizeof(s_retry));
    }
    nvs_close(h);
}

static void retry_save(void)
{
    nvs_handle_t h;
    if (nvs_open(REC_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "Could not open NVS for the retry record");
        return;
    }
    if (nvs_set_blob(h, RETRY_KEY, &s_retry, sizeof(s_retry)) != ESP_OK || nvs_commit(h) != ESP_OK) {
        ESP_LOGE(TAG, "Could not save the retry record");
    }
    nvs_close(h);
}

/* Why the previous image stopped, from the reset reason this image sees at boot. */
static const char *reset_cause(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:
    case ESP_RST_EXT:      return "INTERRUPTED";   // power lost or EN pressed: not the image's fault
    case ESP_RST_PANIC:    return "CRASH";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:      return "WATCHDOG";
    case ESP_RST_BROWNOUT: return "BROWNOUT";      // counted as a failure: a bad image driving the relay can cause it
    case ESP_RST_SW:       return "SOFTWARE";      // the image restarted itself without confirming
    default:               return "UNKNOWN";
    }
}

/* ---- WP3 Part 4: freshness floors (freeze defence) ----
 * Kept under their own NVS key, so the update record above keeps its layout (changing its size
 * would make the board treat it as unreadable and lose the version floor min_ver).
 * Both values are raised ONLY from correctly signed descriptions, never from SNTP. */
#define FRESH_KEY "fresh"
typedef struct {
    uint32_t seq;      // highest seq seen in a correctly signed description
    uint32_t issued;   // latest issued time seen in a correctly signed description (time floor)
} fresh_t;
static fresh_t s_fresh;

static void fresh_load(void)
{
    memset(&s_fresh, 0, sizeof(s_fresh));
    nvs_handle_t h;
    if (nvs_open(REC_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = sizeof(s_fresh);
    if (nvs_get_blob(h, FRESH_KEY, &s_fresh, &len) != ESP_OK || len != sizeof(s_fresh)) {
        memset(&s_fresh, 0, sizeof(s_fresh));
    }
    nvs_close(h);
}

static void fresh_save(void)
{
    nvs_handle_t h;
    if (nvs_open(REC_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "Could not open NVS for the freshness floors");
        return;
    }
    if (nvs_set_blob(h, FRESH_KEY, &s_fresh, sizeof(s_fresh)) != ESP_OK || nvs_commit(h) != ESP_OK) {
        ESP_LOGE(TAG, "Could not save the freshness floors");
    }
    nvs_close(h);
}

/* Start SNTP early, so the time arrives while the description is being fetched. */
static void time_start(void)
{
#if TEST_TIME_MODE != 1
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(C4_NTP_SERVER);
    if (esp_netif_sntp_init(&cfg) != ESP_OK) {
        ESP_LOGW(TAG, "SNTP could not start");
    }
#endif
}

/* board time = max(SNTP time, time floor). Sets *src to SNTP, FLOOR or NONE. */
static uint32_t time_now(const char **src, uint32_t *sntp_out)
{
    uint32_t sntp = 0;
#if TEST_TIME_MODE != 1
    if (esp_netif_sntp_sync_wait(pdMS_TO_TICKS(SNTP_WAIT_MS)) == ESP_OK) {
        time_t t = time(NULL);
        if (t > 1700000000) {                   // after Nov 2023: a real answer, not the 1970 default
            sntp = (uint32_t)t;
        }
    }
#if TEST_TIME_MODE == 2
    if (sntp != 0) {
        sntp -= 60u * 86400u;                   // TEST: a lying time server, 60 days in the past
    }
#endif
#endif
    *sntp_out = sntp;
    if (sntp == 0 && s_fresh.issued == 0) {
        *src = "NONE";
        return 0;
    }
    if (sntp >= s_fresh.issued) {
        *src = "SNTP";
        return sntp;
    }
    *src = "FLOOR";                             // no answer, or an answer older than a signed issued time
    return s_fresh.issued;
}

/* ---- WP3 Part 2: signed update description ----
 * Before any image byte is downloaded, the board fetches the description published next to
 * the image (".../native_ota.bin" -> ".../native_ota.desc.txt"), checks BOTH signatures
 * (release key and test key, embedded in this firmware), the device type, and runs the
 * version checks on the SIGNED version. Parser and signature check: c4_desc.c. */
extern const uint8_t release_pub_start[] asm("_binary_release_pub_bin_start");
extern const uint8_t release_pub_end[]   asm("_binary_release_pub_bin_end");
extern const uint8_t test_pub_start[]    asm("_binary_test_pub_bin_start");
extern const uint8_t test_pub_end[]      asm("_binary_test_pub_bin_end");

#define DESC_DEADLINE_MS 10000                  // the description must arrive within 10 s
static char s_desc_text[C4_DESC_MAX + 2];       // +1 byte to detect a too-large file, +1 for the final zero
static c4_desc_t s_desc;                        // the checked description (valid after desc_stage)

static bool desc_url(const char *img_url, char *out, size_t out_len)
{
    const char *suffix = ".desc.txt";
    size_t n = strlen(img_url);
    if (n >= 4 && strcmp(img_url + n - 4, ".bin") == 0) {
        n -= 4;                                 // replace ".bin"
    }
    if (n + strlen(suffix) + 1 > out_len) {
        return false;
    }
    memcpy(out, img_url, n);
    strcpy(out + n, suffix);
    return true;
}

/* Fetch and check the description. Returns only if every check passed;
 * on any refusal it reports one event and keeps running the current firmware. */
static void desc_stage(const esp_http_client_config_t *img_cfg, const esp_partition_t *running,
                       uint32_t *offered_ver)
{
    char url[OTA_URL_SIZE];
    fresh_load();                               // WP3 Part 4
    time_start();
    if (!desc_url(img_cfg->url, url, sizeof(url))) {
        EVT("UPDATE_FAILED reason=NO_DESC detail=URL");
        infinite_loop();
    }
    ESP_LOGI(TAG, "Fetching the update description: %s", url);
    esp_http_client_config_t cfg = *img_cfg;
    cfg.url = url;
    cfg.keep_alive_enable = false;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (c == NULL) {
        ESP_LOGE(TAG, "Failed to initialise HTTP connection for the description");
        task_fatal_error();
    }
    esp_err_t err = esp_http_client_open(c, 0);
    if (err != ESP_OK) {
        EVT("UPDATE_FAILED reason=NO_DESC detail=CONNECT err=%s", esp_err_to_name(err));
        esp_http_client_cleanup(c);
        infinite_loop();
    }
    int64_t clen = esp_http_client_fetch_headers(c);
    int status = esp_http_client_get_status_code(c);
    if (status != 200) {
        EVT("UPDATE_FAILED reason=NO_DESC detail=HTTP_%d", status);   // e.g. 404: no description published
        http_cleanup(c);
        infinite_loop();
    }
    if (clen > C4_DESC_MAX) {
        EVT("UPDATE_REFUSED reason=DESC_FORMAT detail=TOO_BIG declared=%" PRId64, clen);
        rec_add(OUT_REFUSED, R_DESC_FORMAT, 0);
        http_cleanup(c);
        infinite_loop();
    }
    size_t got = 0;
    uint32_t t0 = esp_log_timestamp();
    while (got <= C4_DESC_MAX) {
        if (esp_log_timestamp() - t0 > DESC_DEADLINE_MS) {
            EVT("UPDATE_FAILED reason=NO_DESC detail=DEADLINE received=%u", (unsigned)got);
            http_cleanup(c);
            infinite_loop();
        }
        int r = esp_http_client_read(c, s_desc_text + got, (int)(C4_DESC_MAX + 1 - got));
        if (r < 0) {
            EVT("UPDATE_FAILED reason=NO_DESC detail=READ_ERROR received=%u", (unsigned)got);
            http_cleanup(c);
            infinite_loop();
        }
        if (r == 0) {
            if (esp_http_client_is_complete_data_received(c) || errno == ECONNRESET || errno == ENOTCONN) {
                break;
            }
            continue;
        }
        got += (size_t)r;
    }
    http_cleanup(c);
    s_desc_text[got] = '\0';

    // 1. strict format (the version inside is NOT trusted until both signatures pass)
    const char *perr = (got > C4_DESC_MAX) ? "TOO_BIG" : c4_desc_parse(s_desc_text, got, &s_desc);
    if (perr) {
        EVT("UPDATE_REFUSED reason=DESC_FORMAT detail=%s bytes=%u", perr, (unsigned)got);
        rec_add(OUT_REFUSED, R_DESC_FORMAT, 0);
        infinite_loop();
    }
    // 2. both signatures
    int st_r = 0, st_t = 0;
    uint32_t v0 = esp_log_timestamp();
    c4_sig_t sr = c4_desc_verify(s_desc_text, &s_desc, true, release_pub_start,
                                 (size_t)(release_pub_end - release_pub_start), &st_r);
    c4_sig_t stt = c4_desc_verify(s_desc_text, &s_desc, false, test_pub_start,
                                  (size_t)(test_pub_end - test_pub_start), &st_t);
#if MUTANT == 11
    sr = stt = C4_SIG_OK;                       // MUTANT 11: signatures not checked
#endif
    if (sr != C4_SIG_OK || stt != C4_SIG_OK) {
        EVT("UPDATE_REFUSED reason=SIG release=%s test=%s psa=%d/%d", c4_sig_name(sr), c4_sig_name(stt), st_r, st_t);
        rec_add(OUT_REFUSED, R_SIG, 0);         // the version inside is untrusted, so record 0
        infinite_loop();
    }
    ESP_LOGI(TAG, "Both description signatures valid (%" PRIu32 " ms)", esp_log_timestamp() - v0);
    // 3. right device type
    if (MUTANT != 12 && strcmp(s_desc.device, C4_DEVICE) != 0) {   // MUTANT 12: removed
        EVT("UPDATE_REFUSED reason=WRONG_TARGET device=%s", s_desc.device);
        rec_add(OUT_REFUSED, R_WRONG_TARGET, s_desc.version);
        infinite_loop();
    }
    // WP3 Part 4: freshness (freeze and replay defence)
    const char *tsrc = "NONE";
    uint32_t sntp = 0;
    uint32_t now = time_now(&tsrc, &sntp);
    EVT("TIME source=%s now=%" PRIu32 " sntp=%" PRIu32 " floor_issued=%" PRIu32 " floor_seq=%" PRIu32,
        tsrc, now, sntp, s_fresh.issued, s_fresh.seq);
    if (MUTANT != 15 && s_desc.expires <= now) {                      // MUTANT 15: removed
        EVT("UPDATE_REFUSED reason=EXPIRED expires=%" PRIu32 " now=%" PRIu32 " time=%s",
            s_desc.expires, now, tsrc);
        rec_add(OUT_REFUSED, R_EXPIRED, s_desc.version);
        infinite_loop();
    }
    if (MUTANT != 16 && s_desc.seq < s_fresh.seq) {                   // MUTANT 16: removed
        EVT("UPDATE_REFUSED reason=SEQ_OLD seq=%" PRIu32 " floor=%" PRIu32, s_desc.seq, s_fresh.seq);
        rec_add(OUT_REFUSED, R_SEQ_OLD, s_desc.version);
        infinite_loop();
    }
    bool raised = false;                        // remember the newest signed description, even if refused later
    if (s_desc.seq > s_fresh.seq)       { s_fresh.seq = s_desc.seq;       raised = true; }
    if (s_desc.issued > s_fresh.issued) { s_fresh.issued = s_desc.issued; raised = true; }
    if (raised) {
        fresh_save();
    }
    EVT("FRESH_OK seq=%" PRIu32 " issued=%" PRIu32 " expires=%" PRIu32 " now=%" PRIu32 " time=%s",
        s_desc.seq, s_desc.issued, s_desc.expires, now, tsrc);
    // WP3 Part 3: the signed size must be a plausible image that fits the update slot
    const esp_partition_t *next_slot = esp_ota_get_next_update_partition(NULL);
    if (next_slot == NULL || s_desc.size < 1024 || s_desc.size > next_slot->size) {
        EVT("UPDATE_REFUSED reason=TOO_BIG detail=SIGNED_SIZE signed=%" PRIu32 " limit=%lu", s_desc.size,
            next_slot ? (unsigned long)next_slot->size : 0UL);
        rec_add(OUT_REFUSED, R_TOO_BIG, s_desc.version);
        infinite_loop();
    }
    // 4. version checks on the SIGNED version, before any image byte is downloaded
    esp_app_desc_t running_info;
    memset(&running_info, 0, sizeof(running_info));
    esp_ota_get_partition_description(running, &running_info);
    running_info.version[sizeof(running_info.version) - 1] = '\0';
    EVT("UPDATE_OFFER new=%" PRIu32 " running=%s seq=%" PRIu32 " source=DESC",
        s_desc.version, running_info.version, s_desc.seq);
    long new_ver = (long)s_desc.version;
    long running_ver = 0;
    if (!parse_version(running_info.version, &running_ver)) {
        EVT("UPDATE_REFUSED reason=BAD_VERSION running=%s", running_info.version);
        rec_add(OUT_REFUSED, R_BAD_VERSION, 0);
        infinite_loop();
    }
    const esp_partition_t *last_invalid = esp_ota_get_last_invalid_partition();
    esp_app_desc_t inv;
    long inv_ver = -1;
    if (MUTANT != 8 && last_invalid != NULL &&                       // MUTANT 8: removed
        esp_ota_get_partition_description(last_invalid, &inv) == ESP_OK) {
        inv.version[sizeof(inv.version) - 1] = '\0';
        if (parse_version(inv.version, &inv_ver) && inv_ver == new_ver) {
            retry_load();                                            // WP3 Part 5
            bool can_retry = (s_retry.ver == (uint32_t)new_ver) &&
                             (MUTANT == 18 || s_retry.used < RETRY_MAX);   // MUTANT 18: no retry limit
            if (can_retry) {
                s_retry.used++;
                retry_save();                   // saved BEFORE installing, so a restart cannot reset it
                s_rec.seen_bad = 0;             // a second failure of this version must be reported too
                rec_save();
                s_retry_granted = true;
                EVT("RETRY ver=%ld reason=INTERRUPTED attempt=%" PRIu32, new_ver, s_retry.used + 1);
            } else {
                EVT("UPDATE_REFUSED reason=FAILED_BEFORE new=%ld retries_used=%" PRIu32,
                    new_ver, s_retry.ver == (uint32_t)new_ver ? s_retry.used : 0);
                rec_add(OUT_REFUSED, R_FAILED_BEFORE, (uint32_t)new_ver);
                infinite_loop();
            }
        }
    }
    if (MUTANT != 1 && new_ver < running_ver) {                      // MUTANT 1: removed
        EVT("UPDATE_REFUSED reason=DOWNGRADE new=%ld running=%ld", new_ver, running_ver);
        rec_add(OUT_REFUSED, R_DOWNGRADE, (uint32_t)new_ver);
        infinite_loop();
    }
    if (MUTANT != 2 && new_ver < (long)s_rec.min_ver) {             // MUTANT 2: removed
        EVT("UPDATE_REFUSED reason=BELOW_FLOOR new=%ld floor=%" PRIu32, new_ver, s_rec.min_ver);
        rec_add(OUT_REFUSED, R_BELOW_FLOOR, (uint32_t)new_ver);
        infinite_loop();
    }
    if (new_ver == running_ver) {
        EVT("UPDATE_REFUSED reason=SAME_VERSION new=%ld", new_ver);
        infinite_loop();
    }
    // WP3 Part 5: a fresh install (no failed copy of this version on the board, so no FAILED_BEFORE)
    // starts a new retry episode. The receiving board does this itself instead of relying on the new
    // image to clear the record after CONFIRMED (an older image may not have that code).
    if (!s_retry_granted) {
        retry_load();
        if (s_retry.ver == (uint32_t)new_ver && s_retry.used != 0) {
            EVT("RETRY_CLEARED ver=%ld reason=FRESH_INSTALL used_before=%" PRIu32, new_ver, s_retry.used);
            memset(&s_retry, 0, sizeof(s_retry));
            retry_save();
        }
    }
    *offered_ver = s_desc.version;
    EVT("DESC_OK ver=%" PRIu32 " seq=%" PRIu32 " size=%" PRIu32, s_desc.version, s_desc.seq, s_desc.size);
}

static void ota_example_task(void *pvParameter)
{
    esp_err_t err;
    /* update handle : set by esp_ota_begin(), must be freed via esp_ota_end() */
    esp_ota_handle_t update_handle = 0 ;
    const esp_partition_t *update_partition = NULL;
    uint32_t dl_start_ms = 0;   // WP1: download start time (ms since boot)
    uint32_t offered_ver = 0;   // WP1 Part 3: version of the image being downloaded (0 = not read yet)

    ESP_LOGI(TAG, "Starting OTA example task");

    const esp_partition_t *configured = esp_ota_get_boot_partition();
    const esp_partition_t *running = esp_ota_get_running_partition();

    if (configured != running) {
        ESP_LOGW(TAG, "Configured OTA boot partition at offset 0x%08"PRIx32", but running from offset 0x%08"PRIx32,
                 configured->address, running->address);
        ESP_LOGW(TAG, "(This can happen if either the OTA boot data or preferred boot image become corrupted somehow.)");
    }
    ESP_LOGI(TAG, "Running partition type %d subtype %d (offset 0x%08"PRIx32")",
             running->type, running->subtype, running->address);

    esp_http_client_config_t config = {
        .url = CONFIG_EXAMPLE_FIRMWARE_UPG_URL,
        .cert_pem = (char *)server_cert_pem_start,
        .timeout_ms = CONFIG_EXAMPLE_OTA_RECV_TIMEOUT,
        .keep_alive_enable = true,
    };

#ifdef CONFIG_EXAMPLE_FIRMWARE_UPGRADE_URL_FROM_STDIN
    char url_buf[OTA_URL_SIZE];
    if (strcmp(config.url, "FROM_STDIN") == 0) {
        example_configure_stdin_stdout();
        fgets(url_buf, OTA_URL_SIZE, stdin);
        int len = strlen(url_buf);
        url_buf[len - 1] = '\0';
        config.url = url_buf;
    } else {
        ESP_LOGE(TAG, "Configuration mismatch: wrong firmware upgrade image url");
        abort();
    }
#endif

#ifdef CONFIG_EXAMPLE_SKIP_COMMON_NAME_CHECK
    config.skip_cert_common_name_check = true;
#endif

    // WP3 Part 2: the signed description decides first; returns only if every check passed
    desc_stage(&config, running, &offered_ver);

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        ESP_LOGE(TAG, "Failed to initialise HTTP connection");
        task_fatal_error();
    }
    uint32_t req_start_ms = esp_log_timestamp();   // WP1: the deadline clock starts at the request
    err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open HTTP connection: %s", esp_err_to_name(err));
        EVT("UPDATE_FAILED reason=HTTP_CONNECT err=%s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        task_fatal_error();
    }
    int64_t declared_len = esp_http_client_fetch_headers(client);   // WP1: size announced by the server (Content-Length); -1 or 0 if not sent

    update_partition = esp_ota_get_next_update_partition(NULL);
    assert(update_partition != NULL);
    ESP_LOGI(TAG, "Writing to partition subtype %d at offset 0x%"PRIx32,
             update_partition->subtype, update_partition->address);

    // WP1 + WP3 Part 3: an announced size must equal the SIGNED size exactly, before anything is written
    // (the signed size is already known to fit the slot, so this also covers the old slot check)
#if MUTANT == 3
    (void)declared_len;                 // MUTANT 3: announced-size check removed
#else
    if (declared_len > 0 && declared_len != (int64_t)s_desc.size) {
        ESP_LOGE(TAG, "Announced size %" PRId64 " differs from the signed size %" PRIu32 ", refusing",
                 declared_len, s_desc.size);
        EVT("UPDATE_REFUSED reason=SIZE_MISMATCH declared=%" PRId64 " signed=%" PRIu32, declared_len, s_desc.size);
        rec_add(OUT_REFUSED, R_SIZE_MISMATCH, offered_ver);
        http_cleanup(client);
        infinite_loop();          // keep running the current firmware
    }
#endif

    int binary_file_length = 0;
    // WP3 Part 3: stop at the exact signed size (WP2 finding: the slot limit let ~190 KB of junk in)
    const uint32_t size_limit = (MUTANT == 14) ? update_partition->size : s_desc.size;   // MUTANT 14: slot limit
    psa_hash_operation_t hash_op = PSA_HASH_OPERATION_INIT;   // SHA-256 of every byte written
    int64_t hash_us = 0;                                       // time spent hashing
    /*deal with all receive packet*/
    bool image_header_was_checked = false;
    while (1) {
        int data_read = esp_http_client_read(client, ota_write_data, BUFFSIZE);
        // WP1: download deadline (blocks the slow-retrieval attack)
        if (MUTANT != 5 && esp_log_timestamp() - req_start_ms > MAX_DOWNLOAD_MS) {   // MUTANT 5: removed
            ESP_LOGE(TAG, "Download deadline of %d ms passed, aborting", MAX_DOWNLOAD_MS);
            EVT("UPDATE_FAILED reason=DEADLINE received=%d limit_ms=%d", binary_file_length, MAX_DOWNLOAD_MS);
            rec_add(OUT_REFUSED, R_DEADLINE, offered_ver);
            http_cleanup(client);
            esp_ota_abort(update_handle);   // discard the half-written slot
            infinite_loop();
        }
        // WP1: real byte count may not exceed the slot (blocks the endless-data attack)
        if (MUTANT != 4 && data_read > 0 && binary_file_length + data_read > (int)size_limit) {   // MUTANT 4: removed
            ESP_LOGE(TAG, "Received more than the signed image size, aborting");
            EVT("UPDATE_FAILED reason=TOO_BIG received=%d limit=%lu",
                binary_file_length + data_read, (unsigned long)size_limit);
            rec_add(OUT_REFUSED, R_TOO_BIG, offered_ver);
            http_cleanup(client);
            esp_ota_abort(update_handle);
            infinite_loop();
        }
        if (data_read < 0) {
            ESP_LOGE(TAG, "Error: SSL data read error");
            // WP2 finding: this path had no event. A connection cut during the download ends here.
            EVT("UPDATE_FAILED reason=INCOMPLETE detail=READ_ERROR received=%d errno=%d", binary_file_length, errno);
            rec_add(OUT_REFUSED, R_INCOMPLETE, offered_ver);   // a cut-off download is a security-relevant event
            http_cleanup(client);
            esp_ota_abort(update_handle);                     // release the half-written slot
            task_fatal_error();
        } else if (data_read > 0) {
            if (image_header_was_checked == false) {
                esp_app_desc_t new_app_info;
                if (data_read > sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t)) {
                    // check current version with downloading
                    memcpy(&new_app_info, &ota_write_data[sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t)], sizeof(esp_app_desc_t));
                    new_app_info.version[sizeof(new_app_info.version) - 1] = '\0';   // untrusted text: make sure it ends
                    ESP_LOGI(TAG, "New firmware version: %s", new_app_info.version);
                    // WP3 Part 2: the image must be the one the signed description names
                    long hdr_ver = -1;
                    if (!parse_version(new_app_info.version, &hdr_ver) || hdr_ver != (long)s_desc.version) {
                        EVT("UPDATE_REFUSED reason=MISMATCH header=%s desc=%" PRIu32, new_app_info.version, s_desc.version);
                        rec_add(OUT_REFUSED, R_MISMATCH, s_desc.version);
                        http_cleanup(client);
                        infinite_loop();
                    }

                    esp_app_desc_t running_app_info;
                    if (esp_ota_get_partition_description(running, &running_app_info) == ESP_OK) {
                        ESP_LOGI(TAG, "Running firmware version: %s", running_app_info.version);
                    }
                    // (the UPDATE_OFFER event now comes from the signed description, in desc_stage)

                    const esp_partition_t* last_invalid_app = esp_ota_get_last_invalid_partition();
                    esp_app_desc_t invalid_app_info;
                    if (esp_ota_get_partition_description(last_invalid_app, &invalid_app_info) == ESP_OK) {
                        ESP_LOGI(TAG, "Last invalid firmware version: %s", invalid_app_info.version);
                    }

                    // check current version with last invalid partition
                    if (MUTANT != 8 && !s_retry_granted && last_invalid_app != NULL) {   // MUTANT 8: removed; WP3 Part 5: not on a granted retry
                        if (memcmp(invalid_app_info.version, new_app_info.version, sizeof(new_app_info.version)) == 0) {
                            ESP_LOGW(TAG, "New version is the same as invalid version.");
                            EVT("UPDATE_REFUSED reason=FAILED_BEFORE new=%s", new_app_info.version);
                            rec_add(OUT_REFUSED, R_FAILED_BEFORE, (uint32_t)strtol(invalid_app_info.version, NULL, 10));
                            ESP_LOGW(TAG, "Previously, there was an attempt to launch the firmware with %s version, but it failed.", invalid_app_info.version);
                            ESP_LOGW(TAG, "The firmware has been rolled back to the previous version.");
                            http_cleanup(client);
                            infinite_loop();
                        }
                    }
                    // ---- Downgrade protection (Component 4 addition) ----
                    // The downloaded header is untrusted, so make sure the text ends.
                    new_app_info.version[sizeof(new_app_info.version) - 1] = '\0';

                    long new_ver = 0;
                    long running_ver = 0;
                    if (!parse_version(new_app_info.version, &new_ver) ||
                        !parse_version(running_app_info.version, &running_ver)) {
                        ESP_LOGE(TAG, "Version is not a plain number, refusing update");
                        EVT("UPDATE_REFUSED reason=BAD_VERSION new=%s", new_app_info.version);
                        rec_add(OUT_REFUSED, R_BAD_VERSION, 0);
                        http_cleanup(client);
                        infinite_loop();
                    }
                    if (MUTANT != 1 && new_ver < running_ver) {      // MUTANT 1: downgrade check removed
                        ESP_LOGE(TAG, "DOWNGRADE BLOCKED: new version %ld is older than running version %ld",
                                 new_ver, running_ver);
                        EVT("UPDATE_REFUSED reason=DOWNGRADE new=%ld running=%ld", new_ver, running_ver);
                        rec_add(OUT_REFUSED, R_DOWNGRADE, (uint32_t)new_ver);
                        http_cleanup(client);
                        infinite_loop();
                    }
                    offered_ver = (uint32_t)new_ver;
                    // WP1 Part 3: never accept a version older than the last confirmed one (the floor),
                    // even when the board itself runs an older image (for example after a fallback).
                    if (MUTANT != 2 && new_ver < (long)s_rec.min_ver) {   // MUTANT 2: floor check removed
                        ESP_LOGE(TAG, "BELOW FLOOR: new version %ld is older than the last confirmed version %" PRIu32,
                                 new_ver, s_rec.min_ver);
                        EVT("UPDATE_REFUSED reason=BELOW_FLOOR new=%ld floor=%" PRIu32, new_ver, s_rec.min_ver);
                        rec_add(OUT_REFUSED, R_BELOW_FLOOR, (uint32_t)new_ver);
                        http_cleanup(client);
                        infinite_loop();
                    }
                    if (new_ver == running_ver) {
                        ESP_LOGW(TAG, "Current running version is the same as a new. We will not continue the update.");
                        EVT("UPDATE_REFUSED reason=SAME_VERSION new=%ld", new_ver);
                        http_cleanup(client);
                        infinite_loop();
                    }

                    image_header_was_checked = true;

                    err = esp_ota_begin(update_partition, OTA_WITH_SEQUENTIAL_WRITES, &update_handle);
                    if (err != ESP_OK) {
                        ESP_LOGE(TAG, "esp_ota_begin failed (%s)", esp_err_to_name(err));
                        http_cleanup(client);
                        esp_ota_abort(update_handle);
                        task_fatal_error();
                    }
                    ESP_LOGI(TAG, "esp_ota_begin succeeded");
                    psa_status_t hs0 = psa_hash_setup(&hash_op, PSA_ALG_SHA_256);   // WP3 Part 3
                    if (hs0 != PSA_SUCCESS) {
                        EVT("UPDATE_FAILED reason=HASH_ERROR psa=%d", (int)hs0);
                        http_cleanup(client);
                        esp_ota_abort(update_handle);
                        infinite_loop();
                    }
                    dl_start_ms = esp_log_timestamp();   // WP1: start the download clock
                } else {
                    ESP_LOGE(TAG, "received package is not fit len");
                    http_cleanup(client);
                    esp_ota_abort(update_handle);
                    task_fatal_error();
                }
            }
            err = esp_ota_write( update_handle, (const void *)ota_write_data, data_read);
            if (err != ESP_OK) {
                http_cleanup(client);
                esp_ota_abort(update_handle);
                task_fatal_error();
            }
            int64_t h0 = esp_timer_get_time();          // WP3 Part 3: hash exactly the bytes written
            psa_hash_update(&hash_op, (const uint8_t *)ota_write_data, (size_t)data_read);
            hash_us += esp_timer_get_time() - h0;
            binary_file_length += data_read;
            ESP_LOGD(TAG, "Written image length %d", binary_file_length);
        } else if (data_read == 0) {
           /*
            * As esp_http_client_read never returns negative error code, we rely on
            * `errno` to check for underlying transport connectivity closure if any
            */
            if (errno == ECONNRESET || errno == ENOTCONN) {
                ESP_LOGE(TAG, "Connection closed, errno = %d", errno);
                break;
            }
            if (esp_http_client_is_complete_data_received(client) == true) {
                ESP_LOGI(TAG, "Connection closed");
                break;
            }
        }
    }
    // WP1: the server connected but sent no image data, so nothing was written.
    // This is a network failure, not an image refusal: report it and keep the current firmware.
    if (MUTANT != 6 && !image_header_was_checked) {      // MUTANT 6: NO_DATA check removed
        ESP_LOGE(TAG, "No image data received from the server");
        EVT("UPDATE_FAILED reason=NO_DATA bytes=%d", binary_file_length);
        http_cleanup(client);
        infinite_loop();
    }
    ESP_LOGI(TAG, "Total Write binary data length: %d", binary_file_length);
    EVT("DOWNLOAD_DONE bytes=%d dur_ms=%" PRIu32 " hash_ms=%d", binary_file_length,
        esp_log_timestamp() - dl_start_ms, (int)(hash_us / 1000));
    if (esp_http_client_is_complete_data_received(client) != true) {
        ESP_LOGE(TAG, "Error in receiving complete file");
        EVT("UPDATE_FAILED reason=INCOMPLETE bytes=%d", binary_file_length);
        rec_add(OUT_REFUSED, R_INCOMPLETE, offered_ver);
        http_cleanup(client);
        esp_ota_abort(update_handle);
        task_fatal_error();
    }
    // WP3 Part 3: exactly the signed number of bytes ...
    if ((uint32_t)binary_file_length != s_desc.size) {
        EVT("UPDATE_FAILED reason=%s detail=SIZE received=%d signed=%" PRIu32,
            (uint32_t)binary_file_length < s_desc.size ? "INCOMPLETE" : "TOO_BIG", binary_file_length, s_desc.size);
        rec_add(OUT_REFUSED, (uint32_t)binary_file_length < s_desc.size ? R_INCOMPLETE : R_TOO_BIG, offered_ver);
        http_cleanup(client);
        esp_ota_abort(update_handle);
        infinite_loop();
    }
    // ... and exactly the signed fingerprint, checked BEFORE esp_ota_end and before the boot setting changes
    uint8_t digest[32] = { 0 };
    size_t dlen = 0;
    psa_status_t hs = psa_hash_finish(&hash_op, digest, sizeof(digest), &dlen);
    bool hash_ok = (hs == PSA_SUCCESS && dlen == sizeof(digest) && memcmp(digest, s_desc.sha256, sizeof(digest)) == 0);
#if MUTANT == 13
    hash_ok = true;                             // MUTANT 13: hash not compared
#endif
    if (!hash_ok) {
        print_sha256(digest, "Received image SHA-256");
        print_sha256(s_desc.sha256, "Signed   image SHA-256");
        EVT("IMAGE_REJECTED reason=HASH_MISMATCH psa=%d", (int)hs);
        rec_add(OUT_REFUSED, R_HASH_MISMATCH, offered_ver);
        http_cleanup(client);
        esp_ota_abort(update_handle);           // the slot is released; the boot setting was never touched
        infinite_loop();
    }
    ESP_LOGI(TAG, "Image size and SHA-256 match the signed description");

    err = esp_ota_end(update_handle);
    if (err != ESP_OK) {
        EVT("IMAGE_REJECTED reason=%s", err == ESP_ERR_OTA_VALIDATE_FAILED ? "VALIDATION" : esp_err_to_name(err));
        rec_add(OUT_REFUSED, R_VALIDATION, offered_ver);
        if (err == ESP_ERR_OTA_VALIDATE_FAILED) {
            ESP_LOGE(TAG, "Image validation failed, image is corrupted");
        } else {
            ESP_LOGE(TAG, "esp_ota_end failed (%s)!", esp_err_to_name(err));
        }
        http_cleanup(client);
        task_fatal_error();
    }

    err = esp_ota_set_boot_partition(update_partition);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed (%s)!", esp_err_to_name(err));
        http_cleanup(client);
        task_fatal_error();
    }
    ESP_LOGI(TAG, "Prepare to restart system!");
    EVT("UPDATE_INSTALLED slot=%s", update_partition->label);
    esp_restart();
    return ;
}

/* Probation guard (Component 4 addition).
 * Runs as a separate task while new firmware is on probation.
 * If the main program does not reach a decision (pass or fail) within
 * PROBATION_TIMEOUT_MS, the firmware is assumed stuck and is rolled back. */
static TaskHandle_t s_probation_guard = NULL;

static void probation_guard_task(void *arg)
{
    // Wait for the "decision made" signal, or give up after the timeout.
    // Returns 0 if no signal arrived in time.
    uint32_t decided = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(PROBATION_TIMEOUT_MS));

    if (decided == 0) {
        ESP_LOGE(TAG, "PROBATION TIMEOUT: no decision within %d ms, forcing rollback",
                 PROBATION_TIMEOUT_MS);
        EVT("ROLLBACK reason=TIMEOUT limit_ms=%d", PROBATION_TIMEOUT_MS);
        s_rec.seen_bad = s_my_ver;                  // WP1 Part 3: this failure is recorded now
        rec_add(OUT_ROLLBACK, R_TIMEOUT, s_my_ver);
        esp_ota_mark_app_invalid_rollback_and_reboot();
    }
    vTaskDelete(NULL);   // decision arrived in time: the guard removes itself
}

/* ---- Relay control and actuation self-test (Phase 2) ---- */

/* Set up the two pins. The feedback pin gets a pull-down, so a missing
 * wire reads as OFF and the test fails safe (rolls back). */
static void relay_hw_init(void)
{
    static bool s_relay_hw_ready = false;   // E1: set up once per boot (a repeated set-up only
    if (s_relay_hw_ready) {                  // printed "gpio: conflict found for GPIO[26]")
        return;
    }
    gpio_config_t out = {
        .pin_bit_mask = 1ULL << RELAY_CMD_GPIO,
        .mode = GPIO_MODE_INPUT_OUTPUT,          // output, and its level can still be read
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&out);

    gpio_config_t in = {
        .pin_bit_mask = 1ULL << RELAY_FB_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,    // no wire = reads 0 (OFF)
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&in);
    s_relay_hw_ready = true;
}

/* The ONE function that drives the relay. The real disconnect command
 * must use this same function, so the self-test checks the real path.
 * E1: the curtail command also uses it, so a relay fault exists in both check modes. */
static void relay_set(bool on)
{
#if FAULT_INJECT_STUCK_RELAY
    (void)on;                                    // injected bug: command is silently ignored
#else
    gpio_set_level(RELAY_CMD_GPIO, on ? 1 : 0);
#endif
}

/* Independent read-back. Stage 2: replace with a current-sensor reading. */
static bool relay_feedback_is_on(void)
{
    return gpio_get_level(RELAY_FB_GPIO) == 1;
}

#if USE_ACTUATION_TEST
/* Possible outcomes of the actuation test. Each one has its own log message,
 * so a failed update tells the engineer WHERE the problem is. */
typedef enum {
    ACT_OK = 0,
    ACT_CMD_FAULT,          // firmware did not drive the command pin (software fault)
    ACT_FEEDBACK_LOST,      // command sent, feedback line not connected (wire/sensor missing)
    ACT_FEEDBACK_STUCK_OFF, // command sent, feedback held LOW by something (e.g. shorted to GND)
    ACT_FEEDBACK_STUCK_ON,  // commanded OFF but feedback still ON (e.g. welded relay, short to 3.3 V)
} act_result_t;

static const char *act_result_name(act_result_t r)
{
    switch (r) {
    case ACT_OK:                 return "OK";
    case ACT_CMD_FAULT:          return "COMMAND FAULT (firmware did not drive the relay pin)";
    case ACT_FEEDBACK_LOST:      return "FEEDBACK LOST (feedback line disconnected)";
    case ACT_FEEDBACK_STUCK_OFF: return "FEEDBACK STUCK OFF (feedback held low)";
    case ACT_FEEDBACK_STUCK_ON:  return "FEEDBACK STUCK ON (relay did not open)";
    default:                     return "UNKNOWN";
    }
}

/* WP1: short fault codes (no spaces) for the C4EVT line */
static const char *act_result_code(act_result_t r)
{
    switch (r) {
    case ACT_OK:                 return "OK";
    case ACT_CMD_FAULT:          return "CMD_FAULT";
    case ACT_FEEDBACK_LOST:      return "FB_LOST";
    case ACT_FEEDBACK_STUCK_OFF: return "FB_STUCK_OFF";
    case ACT_FEEDBACK_STUCK_ON:  return "FB_STUCK_ON";
    default:                     return "UNKNOWN";
    }
}

/* Is the commanded level really on the command pin? (pin is INPUT_OUTPUT,
 * so we can read back what the firmware actually wrote) */
static bool cmd_pin_matches(bool expected_on)
{
    return gpio_get_level(RELAY_CMD_GPIO) == (expected_on ? 1 : 0);
}

/* Is the feedback pin floating (connected to nothing)?
 * A floating pin follows whichever internal resistor is switched on:
 * pull-up -> reads 1, pull-down -> reads 0. A pin that is really connected
 * to something keeps that level no matter which resistor is on. */
static bool feedback_is_floating(void)
{
    gpio_set_pull_mode(RELAY_FB_GPIO, GPIO_PULLUP_ONLY);
    vTaskDelay(pdMS_TO_TICKS(2));
    int with_pullup = gpio_get_level(RELAY_FB_GPIO);

    gpio_set_pull_mode(RELAY_FB_GPIO, GPIO_PULLDOWN_ONLY);   // back to the normal fail-safe setting
    vTaskDelay(pdMS_TO_TICKS(2));
    int with_pulldown = gpio_get_level(RELAY_FB_GPIO);

    return (with_pullup == 1 && with_pulldown == 0);
}

/* One OFF/ON round with a specific diagnosis for every failure. */
static act_result_t actuation_cycle(int i)
{
    // ---- OFF step ----
    relay_set(false);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    if (!cmd_pin_matches(false)) {
        ESP_LOGE(TAG, "ACTUATION TEST: cycle %d, commanded OFF but the command pin is still HIGH", i);
        return ACT_CMD_FAULT;
    }
    if (relay_feedback_is_on()) {
        ESP_LOGE(TAG, "ACTUATION TEST: cycle %d, commanded OFF but feedback is still ON", i);
        return ACT_FEEDBACK_STUCK_ON;
    }

    // ---- ON step ----
    relay_set(true);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    if (!cmd_pin_matches(true)) {
        ESP_LOGE(TAG, "ACTUATION TEST: cycle %d, commanded ON but the command pin stayed LOW", i);
        return ACT_CMD_FAULT;
    }
    if (!relay_feedback_is_on()) {
        if (feedback_is_floating()) {
            ESP_LOGE(TAG, "ACTUATION TEST: cycle %d, command sent but feedback line is disconnected", i);
            return ACT_FEEDBACK_LOST;
        }
        ESP_LOGE(TAG, "ACTUATION TEST: cycle %d, command sent but feedback is held LOW", i);
        return ACT_FEEDBACK_STUCK_OFF;
    }
    return ACT_OK;
}

/* Switch OFF and ON a few times and check the feedback agrees each time.
 * Returns true only if every check matched. */
static bool actuation_self_test(void)
{
    relay_hw_init();
    bool initial_state = relay_feedback_is_on();   // remember the state before testing
    act_result_t result = ACT_OK;
    uint32_t t0 = esp_log_timestamp();             // WP1: self-test start time

    ESP_LOGI(TAG, "ACTUATION TEST: starting (%d cycles)", TEST_CYCLES);

    for (int i = 1; i <= TEST_CYCLES; i++) {
        result = actuation_cycle(i);
        if (result != ACT_OK) {
            break;                                 // stop at the first failure
        }
        ESP_LOGI(TAG, "ACTUATION TEST: cycle %d/%d OK", i, TEST_CYCLES);
    }

    relay_set(initial_state);   // put the relay back how it was before the test
    EVT("SELFTEST method=ACTUATION res=%s fault=%s dur_ms=%" PRIu32,
        result == ACT_OK ? "PASS" : "FAIL", act_result_code(result), esp_log_timestamp() - t0);

    if (result == ACT_OK) {
        ESP_LOGI(TAG, "ACTUATION TEST PASSED");
        return true;
    }
    ESP_LOGE(TAG, "ACTUATION TEST FAILED: %s", act_result_name(result));
    return false;
}
#else
/* Baseline (Phase 1) health check: reads the BOOT button only.
 * Kept so the baseline can be compared against the actuation test (Test D). */
static bool diagnostic(void)
{
    relay_hw_init();   // same pin setup as the new version, so only the check differs
    gpio_config_t io_conf;
    io_conf.intr_type    = GPIO_INTR_DISABLE;
    io_conf.mode         = GPIO_MODE_INPUT;
    io_conf.pin_bit_mask = (1ULL << CONFIG_EXAMPLE_GPIO_DIAGNOSTIC);
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.pull_up_en   = GPIO_PULLUP_ENABLE;
    gpio_config(&io_conf);

    uint32_t t0 = esp_log_timestamp();   // WP1: check start time
    ESP_LOGI(TAG, "Diagnostics (5 sec)...");
    vTaskDelay(5000 / portTICK_PERIOD_MS);

    bool diagnostic_is_ok = gpio_get_level(CONFIG_EXAMPLE_GPIO_DIAGNOSTIC);

    EVT("SELFTEST method=BOOT_BUTTON res=%s fault=%s dur_ms=%" PRIu32,
        diagnostic_is_ok ? "PASS" : "FAIL", diagnostic_is_ok ? "OK" : "BOOT_LOW", esp_log_timestamp() - t0);
    gpio_reset_pin(CONFIG_EXAMPLE_GPIO_DIAGNOSTIC);
    return diagnostic_is_ok;
}
#endif

/* ---- E1: curtail command (both check modes) ----
 * Test stand-in for the utility's disconnect command (Component 1 relay function, WP7).
 * The bench sends the line "CURTAIL" over the serial port AFTER the update decision. The firmware
 * drives the relay through relay_set() (the same path the self-test checks), reads the
 * feedback, and reports one event:
 *   ev=CURTAIL res=OK|FAIL on=OK|FAIL off=OK|FAIL ver=<running version> dur_ms=<n>
 *   on  = commanded ON (supply connected), feedback read ON
 *   off = commanded OFF (curtailed),       feedback read OFF
 * It is a measurement for the bench (can the running firmware really switch the relay?),
 * never part of the update decision. The relay is left at the level it had before. */
static void curtail_command(void)
{
    relay_hw_init();
    bool initial = (gpio_get_level(RELAY_CMD_GPIO) == 1);   // commanded level before the test
    uint32_t t0 = esp_log_timestamp();

    relay_set(true);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    bool on_ok = relay_feedback_is_on();

    relay_set(false);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    bool off_ok = !relay_feedback_is_on();

    relay_set(initial);
    EVT("CURTAIL res=%s on=%s off=%s ver=%s dur_ms=%" PRIu32, (on_ok && off_ok) ? "OK" : "FAIL",
        on_ok ? "OK" : "FAIL", off_ok ? "OK" : "FAIL", esp_app_get_description()->version,
        esp_log_timestamp() - t0);
}

/* Reads command lines from the serial console through the UART driver (receive buffer only;
 * log output keeps its normal path). Started only after the probation decision, so it never
 * runs during the self-test. A line ends with CR or LF; empty lines are skipped; unknown
 * lines are ignored. */
static void command_task(void *arg)
{
    const uart_port_t port = (uart_port_t)CONFIG_ESP_CONSOLE_UART_NUM;
    if (!uart_is_driver_installed(port) &&
        uart_driver_install(port, 256, 0, 0, NULL, 0) != ESP_OK) {
        ESP_LOGE(TAG, "Serial commands unavailable (UART driver install failed)");
        vTaskDelete(NULL);
    }
    ESP_LOGI(TAG, "Serial commands ready (CURTAIL)");

    char line[32];
    size_t n = 0;
    bool too_long = false;
    uint8_t c;
    while (1) {
        if (uart_read_bytes(port, &c, 1, portMAX_DELAY) != 1) {
            continue;
        }
        if (c == '\r' || c == '\n') {
            line[n] = '\0';
            if (too_long) {
                ESP_LOGW(TAG, "Unknown command ignored");
            } else if (strcmp(line, "CURTAIL") == 0) {
                curtail_command();
            } else if (n > 0) {
                ESP_LOGW(TAG, "Unknown command ignored");
            }
            n = 0;
            too_long = false;
        } else if (n < sizeof(line) - 1) {
            line[n++] = (char)c;
        } else {
            too_long = true;                   // longer than any command: drop the rest
        }
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "OTA example app_main start");

    uint8_t sha_256[HASH_LEN] = { 0 };
    esp_partition_t partition;

    // get sha256 digest for the partition table
    partition.address   = ESP_PARTITION_TABLE_OFFSET;
    partition.size      = ESP_PARTITION_TABLE_MAX_LEN;
    partition.type      = ESP_PARTITION_TYPE_DATA;
    esp_partition_get_sha256(&partition, sha_256);
    print_sha256(sha_256, "SHA-256 for the partition table: ");

    // get sha256 digest for bootloader
    partition.address   = ESP_BOOTLOADER_OFFSET;
    partition.size      = ESP_PARTITION_TABLE_OFFSET;
    partition.type      = ESP_PARTITION_TYPE_APP;
    esp_partition_get_sha256(&partition, sha_256);
    print_sha256(sha_256, "SHA-256 for bootloader: ");

    // get sha256 digest for running partition
    esp_partition_get_sha256(esp_ota_get_running_partition(), sha_256);
    print_sha256(sha_256, "SHA-256 for current firmware: ");

    // Initialize NVS (WP1 Part 3: moved here so the update record is available before probation).
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        // OTA app partition table has a smaller NVS partition size than the non-OTA
        // partition table. This size mismatch may cause NVS initialization to fail.
        // If this happens, we erase NVS partition and initialize NVS again.
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK( err );

    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_app_desc_t *me = esp_app_get_description();   // WP1: this image's version
    esp_ota_img_states_t ota_state;
    esp_err_t st = esp_ota_get_state_partition(running, &ota_state);   // factory slot has no state
    const esp_partition_t *bad = esp_ota_get_last_invalid_partition();
    esp_app_desc_t bad_info;
    bool have_bad = (bad != NULL) && (esp_ota_get_partition_description(bad, &bad_info) == ESP_OK);
    EVT("BOOT ver=%s slot=%s reset=%s state=%s last_invalid=%s", me->version, running->label,
        reset_name(esp_reset_reason()), st == ESP_OK ? state_name(ota_state) : "NONE",
        have_bad ? bad_info.version : "none");
    // WP1 Part 3: load the update record and count this restart
    rec_load();
    s_rec.boots++;
    long v = 0;
    s_my_ver = parse_version(me->version, &v) ? (uint32_t)v : 0;
    if (MUTANT != 7 && have_bad && parse_version(bad_info.version, &v) && (uint32_t)v != s_rec.seen_bad) {   // MUTANT 7: removed
        // A failure the image could not report itself: crash or power loss during probation
        s_rec.seen_bad = (uint32_t)v;
        const char *cause = reset_cause(esp_reset_reason());      // WP3 Part 5
        bool interrupted = (strcmp(cause, "INTERRUPTED") == 0);
#if MUTANT == 17
        interrupted = true;                     // MUTANT 17: every restart treated as an interruption
#endif
        EVT("ROLLBACK reason=RESTART ver=%ld cause=%s detected=at_boot", v, cause);
        retry_load();
        if (interrupted) {
            if (s_retry.ver != (uint32_t)v) {   // first interruption of this version: one retry allowed
                s_retry.ver = (uint32_t)v;
                s_retry.used = 0;
                retry_save();
            }
            rec_add(OUT_INTERRUPTED, R_RESTART, (uint32_t)v);   // not counted as a failure
        } else {
            if (s_retry.ver == (uint32_t)v) {   // a real failure: no retry for this version
                memset(&s_retry, 0, sizeof(s_retry));
                retry_save();
            }
            rec_add(OUT_ROLLBACK, R_RESTART, (uint32_t)v);      // also saves the restart counter
        }
    } else {
        rec_save();
    }
    rec_print();
    if (st == ESP_OK) {
        if (ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
            // Start the probation guard first, so it covers everything that follows.
#if MUTANT != 10
            xTaskCreate(probation_guard_task, "probation_guard", 8192, NULL, 5, &s_probation_guard);
#else
            (void)probation_guard_task;                 // MUTANT 10: no probation guard
#endif
#if FAULT_INJECT_CRASH_ON_PROBATION
            // Simulate a serious bug: crash before the health check can confirm us.
            ESP_LOGE(TAG, "FAULT INJECTION: crashing during probation (before confirming)");
            abort();
#endif
#if FAULT_INJECT_HANG_ON_PROBATION
            // Simulate a hang: never finishes, never decides (only the guard can rescue this).
            ESP_LOGE(TAG, "FAULT INJECTION: hanging during probation (never deciding)");
            while (1) {
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
#endif
            // Health check: the actuation self-test (Phase 2), or the old BOOT check (baseline).
#if USE_ACTUATION_TEST
            bool diagnostic_is_ok = actuation_self_test();
#if MUTANT == 9
            diagnostic_is_ok = true;            // MUTANT 9: self-test result ignored
#endif
#else
            bool diagnostic_is_ok = diagnostic();
#endif
            // Decision reached in time: tell the guard to stand down.
            if (s_probation_guard != NULL) {
                xTaskNotifyGive(s_probation_guard);
            }
            if (diagnostic_is_ok) {
                ESP_LOGI(TAG, "Diagnostics completed successfully! Continuing execution ...");
                EVT("CONFIRMED ver=%s", me->version);
                esp_ota_mark_app_valid_cancel_rollback();
                rec_add(OUT_CONFIRMED, R_NONE, s_my_ver);     // WP1 Part 3
                retry_load();                                 // WP3 Part 5: a confirmed release needs no retry
                if (s_retry.ver != 0) {
                    memset(&s_retry, 0, sizeof(s_retry));
                    retry_save();
                }
                if (s_my_ver > s_rec.min_ver) {
                    s_rec.min_ver = s_my_ver;                 // raise the floor to this confirmed version
                    rec_save();
                    EVT("FLOOR_RAISED min_ver=%" PRIu32, s_rec.min_ver);
                }
            } else {
                ESP_LOGE(TAG, "Diagnostics failed! Start rollback to the previous version ...");
                EVT("ROLLBACK reason=SELFTEST ver=%s", me->version);
                s_rec.seen_bad = s_my_ver;                    // WP1 Part 3: recorded before restarting
                rec_add(OUT_ROLLBACK, R_SELFTEST, s_my_ver);
                esp_ota_mark_app_invalid_rollback_and_reboot();
            }
        }
    }

    // E1: serial commands (CURTAIL), started after the probation decision
    xTaskCreate(command_task, "c4_cmd", 4096, NULL, 3, NULL);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* This helper function configures Wi-Fi or Ethernet, as selected in menuconfig.
     * Read "Establishing Wi-Fi or Ethernet Connection" section in
     * examples/protocols/README.md for more information about this function.
     */
    ESP_ERROR_CHECK(example_connect());

#if CONFIG_EXAMPLE_CONNECT_WIFI
    /* Ensure to disable any WiFi power save mode, this allows best throughput
     * and hence timings for overall OTA operation.
     */
    esp_wifi_set_ps(WIFI_PS_NONE);
#endif // CONFIG_EXAMPLE_CONNECT_WIFI

    xTaskCreate(&ota_example_task, "ota_example_task", 8192, NULL, 5, NULL);
}

