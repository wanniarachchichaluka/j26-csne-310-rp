#include "net.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"

#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_modem_api.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "lwip/sockets.h"

static const char *TAG = "NET";

/* ==========================================================================
 * Configuration
 * ========================================================================== */

#define MODEM_UART_PORT        UART_NUM_1
#define MODEM_UART_TX_PIN      17
#define MODEM_UART_RX_PIN      18
#define MODEM_UART_BAUD        115200
#define MODEM_UART_RX_BUFFER   4096
#define MODEM_UART_TX_BUFFER   2048

#define SYNC_TOTAL_MS          30000   /* how long to retry "AT" */
#define SYNC_RETRY_MS          1000
#define SIM_READY_TIMEOUT_MS   20000
#define REG_TIMEOUT_MS         120000  /* wait for network registration */
#define REG_POLL_MS            2000
#define PPP_IP_TIMEOUT_MS      60000   /* wait for IP after dialing */

#define BACKOFF_INITIAL_MS     5000
#define BACKOFF_MAX_MS         60000

/* Backup connectivity check while PPP is "up" */
#define PROBE_INTERVAL_MS      20000
#define PROBE_TIMEOUT_S        5
#define PROBE_MAX_FAILS        3
#define PROBE_IP               "1.1.1.1"
#define PROBE_PORT             443

#define BIT_GOT_IP             BIT0
#define BIT_LOST_IP            BIT1

typedef enum {
    NET_ST_INIT = 0,
    NET_ST_MODEM_CHECK,
    NET_ST_REGISTERING,
    NET_ST_DIALING,
    NET_ST_UP,
    NET_ST_RECOVERING
} net_state_t;

static const char *const k_state_names[] = {
    "INIT", "MODEM_CHECK", "REGISTERING", "DIALING", "UP", "RECOVERING"
};

/* ==========================================================================
 * State
 * ========================================================================== */

static volatile bool s_net_up = false;
static volatile bool s_in_data_mode = false;
static volatile net_state_t s_state = NET_ST_INIT;
static volatile int s_rssi = -1;
static volatile uint32_t s_recovery_count = 0;
static bool s_started = false;

static void (*s_net_callback)(bool up) = NULL;

static esp_netif_t *s_ppp_netif = NULL;
static esp_modem_dce_t *s_dce = NULL;
static EventGroupHandle_t s_eg = NULL;

/* ==========================================================================
 * Small helpers
 * ========================================================================== */

static int64_t now_ms(void)
{
    return (int64_t)(esp_timer_get_time() / 1000);
}

static void set_state(net_state_t st)
{
    if (s_state != st) {
        ESP_LOGI(TAG, "State: %s -> %s",
                 k_state_names[s_state], k_state_names[st]);
        s_state = st;
    }
}

static void notify(bool up)
{
    if (s_net_callback != NULL) {
        s_net_callback(up);
    }
}

/* Send one AT command in command mode, log a one-line version of the reply. */
static esp_err_t modem_at(const char *cmd, char *resp, size_t size,
                          uint32_t timeout_ms, bool verbose)
{
    memset(resp, 0, size);

    esp_err_t err = esp_modem_at(s_dce, cmd, resp, (int)timeout_ms);

    if (verbose) {
        char line[160];
        strncpy(line, resp, sizeof(line) - 1);
        line[sizeof(line) - 1] = '\0';
        for (char *p = line; *p; p++) {
            if (*p == '\r' || *p == '\n') {
                *p = ' ';
            }
        }
        ESP_LOGI(TAG, "AT> %s | %s | %s",
                 cmd, esp_err_to_name(err), line);
    }
    return err;
}

/* Parse the <stat> field from "+CEREG: <n>,<stat>" style replies. */
static int parse_reg_stat(const char *resp, const char *tag)
{
    const char *p = strstr(resp, tag);
    if (p == NULL) {
        return -1;
    }
    p += strlen(tag);

    int n = -1;
    int stat = -1;
    if (sscanf(p, " %d,%d", &n, &stat) >= 2) {
        return stat;
    }
    return -1;
}

/* ==========================================================================
 * Modem power control (optional hardware)
 * ========================================================================== */

static void modem_power_pin_init(void)
{
#if CONFIG_NET_MODEM_POWER_GPIO >= 0
    const gpio_num_t pin = (gpio_num_t)CONFIG_NET_MODEM_POWER_GPIO;
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << pin,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
#ifdef CONFIG_NET_MODEM_POWER_ACTIVE_HIGH
    gpio_set_level(pin, 1);
#else
    gpio_set_level(pin, 0);
#endif
    ESP_LOGI(TAG, "Modem power GPIO%d initialised (modem ON)",
             CONFIG_NET_MODEM_POWER_GPIO);
#endif
}

static void modem_soft_reset(void)
{
    char resp[128];
    ESP_LOGW(TAG, "Recovery: soft reset (AT+CFUN=1,1)");
    modem_at("AT+CFUN=1,1", resp, sizeof(resp), 5000, true);
    vTaskDelay(pdMS_TO_TICKS(12000));
}

static void modem_hw_power_cycle(void)
{
#if CONFIG_NET_MODEM_POWER_GPIO >= 0
    const gpio_num_t pin = (gpio_num_t)CONFIG_NET_MODEM_POWER_GPIO;
#ifdef CONFIG_NET_MODEM_POWER_ACTIVE_HIGH
    const int on = 1;
#else
    const int on = 0;
#endif
    ESP_LOGW(TAG, "Recovery: hardware power-cycle on GPIO%d",
             CONFIG_NET_MODEM_POWER_GPIO);
    gpio_set_level(pin, !on);
    vTaskDelay(pdMS_TO_TICKS(3000));
    gpio_set_level(pin, on);
    vTaskDelay(pdMS_TO_TICKS(12000));
#else
    ESP_LOGW(TAG, "No power GPIO wired - using soft reset instead");
    modem_soft_reset();
#endif
}

/* Try to leave PPP data mode when the modem ignores AT (stuck in data mode). */
static void modem_escape_data_mode(void)
{
    ESP_LOGW(TAG, "No AT answer - sending +++ escape sequence");
    vTaskDelay(pdMS_TO_TICKS(1100));
    uart_write_bytes(MODEM_UART_PORT, "+++", 3);
    vTaskDelay(pdMS_TO_TICKS(1100));
}

/* ==========================================================================
 * PPP / IP events
 * ========================================================================== */

static void net_ip_event_handler(void *arg, esp_event_base_t base,
                                 int32_t id, void *data)
{
    (void)arg;

    if (base != IP_EVENT) {
        return;
    }

    if (id == IP_EVENT_PPP_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;

        ESP_LOGI(TAG, "PPP up: IP " IPSTR "  GW " IPSTR "  mask " IPSTR,
                 IP2STR(&ev->ip_info.ip),
                 IP2STR(&ev->ip_info.gw),
                 IP2STR(&ev->ip_info.netmask));

        esp_netif_dns_info_t dns;
        if (s_ppp_netif &&
            esp_netif_get_dns_info(s_ppp_netif, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK) {
            ESP_LOGI(TAG, "DNS main:   " IPSTR, IP2STR(&dns.ip.u_addr.ip4));
        }
        if (s_ppp_netif &&
            esp_netif_get_dns_info(s_ppp_netif, ESP_NETIF_DNS_BACKUP, &dns) == ESP_OK) {
            ESP_LOGI(TAG, "DNS backup: " IPSTR, IP2STR(&dns.ip.u_addr.ip4));
        }

        s_net_up = true;
        xEventGroupClearBits(s_eg, BIT_LOST_IP);
        xEventGroupSetBits(s_eg, BIT_GOT_IP);
        notify(true);
    }
    else if (id == IP_EVENT_PPP_LOST_IP) {
        bool was_up = s_net_up;

        ESP_LOGW(TAG, "PPP lost IP");

        s_net_up = false;
        xEventGroupClearBits(s_eg, BIT_GOT_IP);
        xEventGroupSetBits(s_eg, BIT_LOST_IP);

        if (was_up) {
            notify(false);
        }
    }
}

/* ==========================================================================
 * Connection steps (command mode)
 * ========================================================================== */

/* Retry "AT" until the modem answers; escape data mode if needed. */
static esp_err_t modem_wait_ready(void)
{
    const int64_t start = now_ms();
    int attempt = 0;

    while ((now_ms() - start) < SYNC_TOTAL_MS) {
        attempt++;

        esp_err_t err = esp_modem_sync(s_dce);
        int64_t elapsed = now_ms() - start;

        if (err == ESP_OK) {
            ESP_LOGI(TAG, "AT sync OK on attempt %d (%lld ms)",
                     attempt, (long long)elapsed);
            return ESP_OK;
        }

        ESP_LOGW(TAG, "AT sync attempt %d failed at %lld ms: %s",
                 attempt, (long long)elapsed, esp_err_to_name(err));

        if (attempt == 3 || attempt == 10) {
            modem_escape_data_mode();
        } else {
            vTaskDelay(pdMS_TO_TICKS(SYNC_RETRY_MS));
        }
    }

    return ESP_ERR_TIMEOUT;
}

static esp_err_t modem_wait_sim_ready(void)
{
    char resp[256];
    const int64_t start = now_ms();

    while ((now_ms() - start) < SIM_READY_TIMEOUT_MS) {
        if (modem_at("AT+CPIN?", resp, sizeof(resp), 3000, false) == ESP_OK &&
            strstr(resp, "READY") != NULL) {
            ESP_LOGI(TAG, "SIM ready");
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }

    ESP_LOGE(TAG, "SIM not ready (check SIM card / PIN)");
    return ESP_ERR_TIMEOUT;
}

static esp_err_t modem_wait_registered(void)
{
    char resp[256];
    const int64_t start = now_ms();

    while ((now_ms() - start) < REG_TIMEOUT_MS) {
        int eps = -1;
        int cs = -1;

        if (modem_at("AT+CEREG?", resp, sizeof(resp), 3000, false) == ESP_OK) {
            eps = parse_reg_stat(resp, "+CEREG:");
        }
        if (modem_at("AT+CREG?", resp, sizeof(resp), 3000, false) == ESP_OK) {
            cs = parse_reg_stat(resp, "+CREG:");
        }

        ESP_LOGI(TAG, "Registration: CEREG=%d CREG=%d (1=home, 5=roaming)",
                 eps, cs);

        if (eps == 1 || eps == 5 || cs == 1 || cs == 5) {
            return ESP_OK;
        }

        vTaskDelay(pdMS_TO_TICKS(REG_POLL_MS));
    }

    ESP_LOGE(TAG, "Network registration timed out");
    return ESP_ERR_TIMEOUT;
}

/* Full bring-up sequence: command mode -> registered -> PPP data mode -> IP */
static esp_err_t connect_sequence(void)
{
    char resp[512];
    char cmd[128];
    esp_err_t err;

    /* 1. Modem answers AT */
    set_state(NET_ST_MODEM_CHECK);
    err = modem_wait_ready();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Modem never answered AT");
        return err;
    }

    /* 2. Full functionality + SIM */
    modem_at("AT+CFUN=1", resp, sizeof(resp), 10000, true);

    err = modem_wait_sim_ready();
    if (err != ESP_OK) {
        return err;
    }

    /* 3. PDP context */
    snprintf(cmd, sizeof(cmd), "AT+CGDCONT=1,\"IP\",\"%s\"", CONFIG_NET_APN);
    modem_at(cmd, resp, sizeof(resp), 5000, true);

    /* 4. Registration */
    set_state(NET_ST_REGISTERING);
    err = modem_wait_registered();
    if (err != ESP_OK) {
        return err;
    }

    /* 5. Signal and operator (command mode only) */
    int rssi = -1;
    int ber = -1;
    if (esp_modem_get_signal_quality(s_dce, &rssi, &ber) == ESP_OK) {
        s_rssi = rssi;
        ESP_LOGI(TAG, "Signal: CSQ=%d BER=%d%s", rssi, ber,
                 (rssi < 10 || rssi == 99) ? "  (WEAK - check antenna)" : "");
    }
    modem_at("AT+COPS?", resp, sizeof(resp), 5000, true);

    /* 6. Dial PPP */
    set_state(NET_ST_DIALING);
    xEventGroupClearBits(s_eg, BIT_GOT_IP | BIT_LOST_IP);

    ESP_LOGI(TAG, "Entering PPP data mode...");
    err = esp_modem_set_mode(s_dce, ESP_MODEM_MODE_DATA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not enter data mode: %s", esp_err_to_name(err));
        return err;
    }
    s_in_data_mode = true;

    /* 7. Wait for IP */
    EventBits_t bits = xEventGroupWaitBits(
        s_eg, BIT_GOT_IP, pdFALSE, pdFALSE,
        pdMS_TO_TICKS(PPP_IP_TIMEOUT_MS));

    if (!(bits & BIT_GOT_IP)) {
        ESP_LOGE(TAG, "No IP address within %d s", PPP_IP_TIMEOUT_MS / 1000);
        return ESP_ERR_TIMEOUT;
    }

    return ESP_OK;
}

/* Leave data mode if needed, apply the recovery rung, then reconnect. */
static esp_err_t connect_with_rung(int rung)
{
    if (s_in_data_mode) {
        esp_err_t err = esp_modem_set_mode(s_dce, ESP_MODEM_MODE_COMMAND);
        ESP_LOGI(TAG, "Left data mode: %s", esp_err_to_name(err));
        s_in_data_mode = false;
    }

    if (rung == 2) {
        modem_soft_reset();
    } else if (rung >= 3) {
        modem_hw_power_cycle();
    }

    return connect_sequence();
}

/* ==========================================================================
 * Backup connectivity probe (catches a dead link PPP did not report)
 * ========================================================================== */

static bool connectivity_probe(void)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        return false;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(PROBE_PORT);
    inet_pton(AF_INET, PROBE_IP, &addr.sin_addr);

    int flags = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, flags | O_NONBLOCK);

    bool ok = false;
    int rc = connect(s, (struct sockaddr *)&addr, sizeof(addr));

    if (rc == 0) {
        ok = true;
    } else if (errno == EINPROGRESS) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(s, &wfds);

        struct timeval tv = { .tv_sec = PROBE_TIMEOUT_S, .tv_usec = 0 };

        if (select(s + 1, NULL, &wfds, NULL, &tv) > 0) {
            int soerr = 0;
            socklen_t len = sizeof(soerr);
            getsockopt(s, SOL_SOCKET, SO_ERROR, &soerr, &len);
            ok = (soerr == 0);
        }
    }

    close(s);
    return ok;
}

/* Block while the link is healthy. Returns when it is lost. */
static void monitor_until_lost(void)
{
    int fails = 0;

    set_state(NET_ST_UP);

    for (;;) {
        EventBits_t bits = xEventGroupWaitBits(
            s_eg, BIT_LOST_IP, pdFALSE, pdFALSE,
            pdMS_TO_TICKS(PROBE_INTERVAL_MS));

        if (bits & BIT_LOST_IP) {
            ESP_LOGW(TAG, "Link lost (reported by PPP)");
            break;
        }

        if (connectivity_probe()) {
            fails = 0;
            continue;
        }

        fails++;
        ESP_LOGW(TAG, "Connectivity probe failed (%d/%d)",
                 fails, PROBE_MAX_FAILS);

        if (fails >= PROBE_MAX_FAILS) {
            ESP_LOGW(TAG, "Link considered dead (probe)");
            bool was_up = s_net_up;
            s_net_up = false;
            xEventGroupClearBits(s_eg, BIT_GOT_IP);
            if (was_up) {
                notify(false);
            }
            break;
        }
    }

    set_state(NET_ST_RECOVERING);
}

/* ==========================================================================
 * Network task: connect, monitor, recover (escalation ladder)
 * ========================================================================== */

static void net_task(void *arg)
{
    (void)arg;

    int rung = 1;
    int failed_cycles = 0;
    uint32_t backoff_ms = BACKOFF_INITIAL_MS;
    bool recovering = false;
    int64_t outage_start_ms = now_ms();

    for (;;) {
        ESP_LOGI(TAG, "Connect attempt (rung %d, failed cycles %d)",
                 rung, failed_cycles);

        esp_err_t err = connect_with_rung(rung);

        if (err == ESP_OK) {
            int64_t outage_ms = now_ms() - outage_start_ms;

            if (recovering) {
                s_recovery_count++;
                ESP_LOGI(TAG, "RECOVERED via rung %d after %lld ms "
                              "(recovery #%u)",
                         rung, (long long)outage_ms,
                         (unsigned)s_recovery_count);
                ESP_LOGI(TAG, "CSV,recovery,%d,%lld,%u",
                         rung, (long long)outage_ms,
                         (unsigned)s_recovery_count);
            } else {
                ESP_LOGI(TAG, "NET UP via rung %d after %lld ms",
                         rung, (long long)outage_ms);
            }

            rung = 1;
            failed_cycles = 0;
            backoff_ms = BACKOFF_INITIAL_MS;
            recovering = false;

            monitor_until_lost();

            recovering = true;
            outage_start_ms = now_ms();
            continue;
        }

        /* Failure: escalate and back off */
        failed_cycles++;
        ESP_LOGW(TAG, "Connect failed (%s). Failed cycles: %d/%d",
                 esp_err_to_name(err), failed_cycles,
                 CONFIG_NET_MAX_FAILED_CYCLES);

        if (failed_cycles >= CONFIG_NET_MAX_FAILED_CYCLES) {
            ESP_LOGE(TAG, "Too many failed cycles - restarting ESP32");
            vTaskDelay(pdMS_TO_TICKS(500));
            esp_restart();
        }

        if (rung < 3) {
            rung++;
        }

        ESP_LOGI(TAG, "Waiting %u ms before next attempt", (unsigned)backoff_ms);
        vTaskDelay(pdMS_TO_TICKS(backoff_ms));

        backoff_ms *= 2;
        if (backoff_ms > BACKOFF_MAX_MS) {
            backoff_ms = BACKOFF_MAX_MS;
        }

        set_state(NET_ST_RECOVERING);
    }
}

/* ==========================================================================
 * Public API
 * ========================================================================== */

esp_err_t net_start(void)
{
    if (s_started) {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "==================================================");
    ESP_LOGI(TAG, "Phase 1 / Stage 3: PPP over UART");
    ESP_LOGI(TAG, "APN: \"%s\"", CONFIG_NET_APN);
    ESP_LOGI(TAG, "==================================================");

    modem_power_pin_init();

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init failed: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop failed: %s", esp_err_to_name(err));
        return err;
    }

    s_eg = xEventGroupCreate();
    if (s_eg == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_PPP();
    s_ppp_netif = esp_netif_new(&netif_cfg);
    if (s_ppp_netif == NULL) {
        ESP_LOGE(TAG, "Failed to create PPP netif");
        return ESP_ERR_NO_MEM;
    }

    err = esp_event_handler_register(IP_EVENT, IP_EVENT_PPP_GOT_IP,
                                     &net_ip_event_handler, NULL);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_event_handler_register(IP_EVENT, IP_EVENT_PPP_LOST_IP,
                                     &net_ip_event_handler, NULL);
    if (err != ESP_OK) {
        return err;
    }

    esp_modem_dte_config_t dte_config = ESP_MODEM_DTE_DEFAULT_CONFIG();
    dte_config.uart_config.port_num = MODEM_UART_PORT;
    dte_config.uart_config.baud_rate = MODEM_UART_BAUD;
    dte_config.uart_config.tx_io_num = MODEM_UART_TX_PIN;
    dte_config.uart_config.rx_io_num = MODEM_UART_RX_PIN;
    dte_config.uart_config.flow_control = ESP_MODEM_FLOW_CONTROL_NONE;
    dte_config.uart_config.rx_buffer_size = MODEM_UART_RX_BUFFER;
    dte_config.uart_config.tx_buffer_size = MODEM_UART_TX_BUFFER;

    esp_modem_dce_config_t dce_config =
        ESP_MODEM_DCE_DEFAULT_CONFIG(CONFIG_NET_APN);

    /* A7670 uses the SIM7600-compatible command set */
    s_dce = esp_modem_new_dev(ESP_MODEM_DCE_SIM7600,
                              &dte_config, &dce_config, s_ppp_netif);
    if (s_dce == NULL) {
        ESP_LOGE(TAG, "Failed to create modem DCE");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Modem DTE/DCE created (UART1 TX=%d RX=%d %d baud)",
             MODEM_UART_TX_PIN, MODEM_UART_RX_PIN, MODEM_UART_BAUD);

    if (xTaskCreate(net_task, "net_task", 8192, NULL, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    s_started = true;
    return ESP_OK;
}

bool net_is_up(void)
{
    return s_net_up;
}

esp_err_t net_wait_up(uint32_t timeout_ms)
{
    if (s_net_up) {
        return ESP_OK;
    }
    if (s_eg == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    EventBits_t bits = xEventGroupWaitBits(
        s_eg, BIT_GOT_IP, pdFALSE, pdFALSE, pdMS_TO_TICKS(timeout_ms));

    return (bits & BIT_GOT_IP) ? ESP_OK : ESP_ERR_TIMEOUT;
}

void net_register_cb(void (*cb)(bool up))
{
    s_net_callback = cb;
}

int net_get_rssi(void)
{
    return s_rssi;
}

uint32_t net_get_recovery_count(void)
{
    return s_recovery_count;
}

const char *net_get_state_name(void)
{
    return k_state_names[s_state];
}
