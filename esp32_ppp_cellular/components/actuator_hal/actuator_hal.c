#include "actuator_hal.h"

#include "driver/gpio.h"
#include "esp_log.h"

static const char *TAG = "ACTUATOR_HAL";

#define SSR_GPIO ((gpio_num_t)CONFIG_ACTUATOR_SSR_GPIO)

static bool s_initialized = false;

esp_err_t actuator_hal_init(void)
{
    /*
     * Integration change: safe to call twice. app_main() calls this first
     * (SSR forced OFF before anything else); cmd_manager_init() calls it
     * again. The second call must not touch the pin, otherwise it would
     * drive the SSR LOW after the device had decided to be ON.
     */
    if (s_initialized) {
        return ESP_OK;
    }

    /*
     * SSR input: HIGH = ON (solar connected), LOW = OFF (disconnected).
     * INPUT_OUTPUT lets us read the real pin level back.
     * The internal pull-down helps after boot; the 10 k external
     * pull-down is still needed for the time before this code runs.
     */
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << SSR_GPIO,
        .mode = GPIO_MODE_INPUT_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    esp_err_t err = gpio_config(&cfg);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_config failed: %s", esp_err_to_name(err));
        return err;
    }

    /* Start disconnected. Never start with the load on. */
    err = gpio_set_level(SSR_GPIO, 0);

    if (err != ESP_OK) {
        return err;
    }

    s_initialized = true;

    ESP_LOGI(TAG, "Real SSR output on GPIO%d. Initial state: OFF "
                  "(start disconnected).", (int)SSR_GPIO);

    return ESP_OK;
}

esp_err_t actuator_hal_set_state(actuator_state_t state)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (state != ACTUATOR_STATE_ON &&
        state != ACTUATOR_STATE_OFF) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = gpio_set_level(
        SSR_GPIO, (state == ACTUATOR_STATE_ON) ? 1 : 0);

    if (err != ESP_OK) {
        return err;
    }

    ESP_LOGI(TAG, "SSR set to: %s",
             (state == ACTUATOR_STATE_ON) ? "ON" : "OFF");

    return ESP_OK;
}

esp_err_t actuator_hal_get_state(actuator_state_t *state)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *state = gpio_get_level(SSR_GPIO) ? ACTUATOR_STATE_ON
                                      : ACTUATOR_STATE_OFF;

    return ESP_OK;
}

bool actuator_hal_is_initialized(void)
{
    return s_initialized;
}
