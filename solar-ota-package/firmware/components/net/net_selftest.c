#include "net.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

static const char *TAG = "SELFTEST";

#define HOST_A       "www.google.com"
#define HOST_B       "example.com"
#define HTTPS_URL    "https://example.com/"

#define TRUSTED_EPOCH_MINIMUM    1700000000LL

static bool s_sntp_started = false;
static bool s_time_trusted = false;

static int64_t now_ms(void)
{
    return (int64_t)(esp_timer_get_time() / 1000);
}

/* --------------------------------------------------------------------------
 * Trusted UTC time interface
 * -------------------------------------------------------------------------- */

bool net_time_is_trusted(void)
{
    if (!s_time_trusted) {
        return false;
    }

    time_t current_time = time(NULL);

    return ((int64_t)current_time >= TRUSTED_EPOCH_MINIMUM);
}

esp_err_t net_get_trusted_utc_time(int64_t *utc_seconds)
{
    if (utc_seconds == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *utc_seconds = 0;

    if (!net_time_is_trusted()) {
        return ESP_ERR_INVALID_STATE;
    }

    time_t current_time = time(NULL);

    if ((int64_t)current_time < TRUSTED_EPOCH_MINIMUM) {
        return ESP_ERR_INVALID_STATE;
    }

    *utc_seconds = (int64_t)current_time;

    return ESP_OK;
}

/* --------------------------------------------------------------------------
 * DNS test
 * -------------------------------------------------------------------------- */

static esp_err_t test_dns(const char *host,
                          int64_t *elapsed_ms,
                          char *ip,
                          size_t ip_size)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    int64_t start_ms = now_ms();
    int rc = getaddrinfo(host, "80", &hints, &res);
    *elapsed_ms = now_ms() - start_ms;

    if (rc != 0 || res == NULL) {
        ESP_LOGE(TAG, "DNS lookup failed for %s (rc=%d)", host, rc);

        if (res != NULL) {
            freeaddrinfo(res);
        }

        return ESP_FAIL;
    }

    struct sockaddr_in *addr = (struct sockaddr_in *)res->ai_addr;

    if (inet_ntop(AF_INET, &addr->sin_addr, ip, ip_size) == NULL) {
        freeaddrinfo(res);
        return ESP_FAIL;
    }

    freeaddrinfo(res);

    return ESP_OK;
}

/* --------------------------------------------------------------------------
 * Plain HTTP GET using lwIP sockets
 * -------------------------------------------------------------------------- */

static esp_err_t http_get(const char *host,
                          int *status,
                          int64_t *dns_ms,
                          int64_t *first_byte_ms)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;

    *status = 0;
    *dns_ms = 0;
    *first_byte_ms = 0;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    int64_t start_ms = now_ms();
    int rc = getaddrinfo(host, "80", &hints, &res);
    *dns_ms = now_ms() - start_ms;

    if (rc != 0 || res == NULL) {
        ESP_LOGE(TAG, "HTTP DNS failed for %s (rc=%d)", host, rc);

        if (res != NULL) {
            freeaddrinfo(res);
        }

        return ESP_FAIL;
    }

    int sock = socket(res->ai_family, res->ai_socktype, 0);

    if (sock < 0) {
        freeaddrinfo(res);
        ESP_LOGE(TAG, "Could not create HTTP socket");
        return ESP_FAIL;
    }

    struct timeval timeout = {
        .tv_sec = 10,
        .tv_usec = 0
    };

    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO,
               &timeout, sizeof(timeout));

    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO,
               &timeout, sizeof(timeout));

    if (connect(sock, res->ai_addr, res->ai_addrlen) != 0) {
        ESP_LOGE(TAG, "TCP connect to %s:80 failed", host);

        close(sock);
        freeaddrinfo(res);

        return ESP_FAIL;
    }

    freeaddrinfo(res);

    char request[256];

    int request_len = snprintf(
        request,
        sizeof(request),
        "GET / HTTP/1.1\r\n"
        "Host: %s\r\n"
        "User-Agent: esp32-ppp-stage-test\r\n"
        "Connection: close\r\n"
        "\r\n",
        host
    );

    if (request_len <= 0 || request_len >= sizeof(request)) {
        close(sock);
        return ESP_FAIL;
    }

    int sent = 0;

    while (sent < request_len) {
        int n = send(sock, request + sent, request_len - sent, 0);

        if (n <= 0) {
            ESP_LOGE(TAG, "HTTP request send failed");
            close(sock);
            return ESP_FAIL;
        }

        sent += n;
    }

    int64_t response_start_ms = now_ms();

    char buffer[512];

    int received = recv(sock, buffer, sizeof(buffer) - 1, 0);

    *first_byte_ms = now_ms() - response_start_ms;

    close(sock);

    if (received < 12) {
        ESP_LOGE(TAG, "HTTP response was empty or too short");
        return ESP_FAIL;
    }

    buffer[received] = '\0';

    if (strncmp(buffer, "HTTP/", 5) != 0) {
        ESP_LOGE(TAG, "Unexpected HTTP response: %.80s", buffer);
        return ESP_FAIL;
    }

    char *space = strchr(buffer, ' ');

    if (space == NULL) {
        return ESP_FAIL;
    }

    *status = atoi(space + 1);

    return (*status >= 200 && *status < 400) ? ESP_OK : ESP_FAIL;
}

/* --------------------------------------------------------------------------
 * SNTP clock synchronisation
 *
 * Successful synchronisation establishes time trust for this boot.
 * -------------------------------------------------------------------------- */

static esp_err_t sync_time(void)
{
    if (!s_sntp_started) {
        esp_sntp_config_t config =
            ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");

        esp_err_t err = esp_netif_sntp_init(&config);

        if (err != ESP_OK) {
            ESP_LOGE(TAG, "SNTP initialisation failed: %s",
                     esp_err_to_name(err));
            return err;
        }

        s_sntp_started = true;
    }

    esp_err_t err =
        esp_netif_sntp_sync_wait(pdMS_TO_TICKS(20000));

    time_t current_time = time(NULL);

    if (err != ESP_OK ||
        (int64_t)current_time < TRUSTED_EPOCH_MINIMUM) {

        ESP_LOGE(TAG, "Clock sync failed: err=%s epoch=%lld",
                 esp_err_to_name(err),
                 (long long)current_time);

        return ESP_FAIL;
    }

    s_time_trusted = true;

    struct tm utc;
    char formatted[40];

    gmtime_r(&current_time, &utc);

    strftime(formatted, sizeof(formatted),
             "%Y-%m-%d %H:%M:%S UTC", &utc);

    ESP_LOGI(TAG, "[PASS] SNTP clock synchronised: %s", formatted);
    ESP_LOGI(TAG, "CSV,sntp,PASS,%lld", (long long)current_time);
    ESP_LOGI(TAG, "Application time trust established.");

    return ESP_OK;
}

/* --------------------------------------------------------------------------
 * HTTPS GET with trusted-root certificate bundle
 * -------------------------------------------------------------------------- */

static esp_err_t https_get(int *status, int64_t *total_ms)
{
    *status = 0;
    *total_ms = 0;

    esp_http_client_config_t config = {
        .url = HTTPS_URL,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 25000,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .keep_alive_enable = false,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);

    if (client == NULL) {
        ESP_LOGE(TAG, "HTTPS client initialisation failed");
        return ESP_FAIL;
    }

    esp_http_client_set_method(client, HTTP_METHOD_GET);

    int64_t start_ms = now_ms();

    esp_err_t err = esp_http_client_perform(client);

    *total_ms = now_ms() - start_ms;

    if (err == ESP_OK) {
        *status = esp_http_client_get_status_code(client);

        ESP_LOGI(TAG, "HTTPS response status: %d", *status);

        ESP_LOGI(TAG, "HTTPS content length: %lld",
                 (long long)esp_http_client_get_content_length(client));
    } else {
        ESP_LOGE(TAG, "HTTPS request failed: %s",
                 esp_err_to_name(err));
    }

    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        return err;
    }

    return (*status >= 200 && *status < 400) ? ESP_OK : ESP_FAIL;
}

/* --------------------------------------------------------------------------
 * Public test functions
 * -------------------------------------------------------------------------- */

esp_err_t net_selftest_http_quick(void)
{
    int status = 0;
    int64_t dns_ms = 0;
    int64_t first_byte_ms = 0;

    return http_get(HOST_B, &status, &dns_ms, &first_byte_ms);
}

esp_err_t net_selftest_run(void)
{
    int passed = 0;
    const int total = 5;

    char ip[INET_ADDRSTRLEN] = {0};
    int64_t elapsed_ms = 0;

    ESP_LOGI(TAG, "==================================================");
    ESP_LOGI(TAG, "STAGE 3.5 + 3.6: NETWORK AND HTTPS TESTS");
    ESP_LOGI(TAG, "Transport: lwIP sockets / esp_http_client over PPP");
    ESP_LOGI(TAG, "CSV columns follow each test's log entry");
    ESP_LOGI(TAG, "==================================================");

    /* Test 1: DNS hostname A */
    if (test_dns(HOST_A, &elapsed_ms, ip, sizeof(ip)) == ESP_OK) {
        ESP_LOGI(TAG, "[PASS] DNS %s -> %s (%lld ms)",
                 HOST_A, ip, (long long)elapsed_ms);

        ESP_LOGI(TAG, "CSV,dns,%s,PASS,%lld,%s",
                 HOST_A, (long long)elapsed_ms, ip);

        passed++;
    } else {
        ESP_LOGE(TAG, "[FAIL] DNS %s", HOST_A);
        ESP_LOGI(TAG, "CSV,dns,%s,FAIL", HOST_A);
    }

    /* Test 2: DNS hostname B */
    if (test_dns(HOST_B, &elapsed_ms, ip, sizeof(ip)) == ESP_OK) {
        ESP_LOGI(TAG, "[PASS] DNS %s -> %s (%lld ms)",
                 HOST_B, ip, (long long)elapsed_ms);

        ESP_LOGI(TAG, "CSV,dns,%s,PASS,%lld,%s",
                 HOST_B, (long long)elapsed_ms, ip);

        passed++;
    } else {
        ESP_LOGE(TAG, "[FAIL] DNS %s", HOST_B);
        ESP_LOGI(TAG, "CSV,dns,%s,FAIL", HOST_B);
    }

    /* Test 3: Plain HTTP */
    {
        int status = 0;
        int64_t dns_ms = 0;
        int64_t first_byte_ms = 0;

        esp_err_t err =
            http_get(HOST_A, &status, &dns_ms, &first_byte_ms);

        if (err == ESP_OK) {
            ESP_LOGI(TAG,
                     "[PASS] HTTP GET %s status=%d DNS=%lld ms first-byte=%lld ms",
                     HOST_A,
                     status,
                     (long long)dns_ms,
                     (long long)first_byte_ms);

            ESP_LOGI(TAG, "CSV,http,%s,PASS,%d,%lld,%lld",
                     HOST_A,
                     status,
                     (long long)dns_ms,
                     (long long)first_byte_ms);

            passed++;
        } else {
            ESP_LOGE(TAG, "[FAIL] HTTP GET %s status=%d",
                     HOST_A, status);

            ESP_LOGI(TAG, "CSV,http,%s,FAIL,%d",
                     HOST_A, status);
        }
    }

    /* Test 4: Clock synchronisation */
    if (sync_time() == ESP_OK) {
        passed++;
    } else {
        ESP_LOGE(TAG, "[FAIL] SNTP clock synchronisation");
        ESP_LOGI(TAG, "CSV,sntp,FAIL");
    }

    /* Test 5: HTTPS with certificate validation */
    {
        uint32_t heap_before = esp_get_free_heap_size();
        uint32_t min_heap_before = esp_get_minimum_free_heap_size();

        int status = 0;
        int64_t https_total_ms = 0;

        esp_err_t err = https_get(&status, &https_total_ms);

        uint32_t heap_after = esp_get_free_heap_size();
        uint32_t min_heap_after = esp_get_minimum_free_heap_size();

        if (err == ESP_OK) {
            ESP_LOGI(TAG,
                     "[PASS] HTTPS GET %s status=%d total=%lld ms",
                     HTTPS_URL,
                     status,
                     (long long)https_total_ms);

            ESP_LOGI(TAG,
                     "HTTPS total includes DNS/TCP/TLS/HTTP; "
                     "it is not TLS-handshake-only timing.");

            passed++;
        } else {
            ESP_LOGE(TAG,
                     "[FAIL] HTTPS GET %s status=%d; check clock, "
                     "certificate bundle, DNS, and network",
                     HTTPS_URL, status);
        }

        ESP_LOGI(TAG,
                 "Heap bytes: before=%u after=%u minimum-before=%u "
                 "minimum-after=%u",
                 (unsigned)heap_before,
                 (unsigned)heap_after,
                 (unsigned)min_heap_before,
                 (unsigned)min_heap_after);

        ESP_LOGI(TAG,
                 "CSV,https,%s,%s,%d,%lld,%u,%u,%u,%u",
                 HTTPS_URL,
                 (err == ESP_OK) ? "PASS" : "FAIL",
                 status,
                 (long long)https_total_ms,
                 (unsigned)heap_before,
                 (unsigned)heap_after,
                 (unsigned)min_heap_before,
                 (unsigned)min_heap_after);
    }

    ESP_LOGI(TAG, "==================================================");
    ESP_LOGI(TAG, "NETWORK/HTTPS RESULT: %d / %d passed", passed, total);
    ESP_LOGI(TAG, "==================================================");

    return (passed == total) ? ESP_OK : ESP_FAIL;
}
