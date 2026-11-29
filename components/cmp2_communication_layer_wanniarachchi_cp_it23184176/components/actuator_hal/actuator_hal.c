#include "actuator_hal.h"

#include "esp_log.h"

static const char *TAG = "ACTUATOR_HAL";

static bool s_initialized = false;
static actuator_state_t s_state = ACTUATOR_STATE_ON;

esp_err_t actuator_hal_init(void)
{
    s_state = ACTUATOR_STATE_ON;
    s_initialized = true;

    ESP_LOGI(TAG, "Mock actuator initialised.");
    ESP_LOGI(TAG, "Initial mock actuator state: ON");
    ESP_LOGW(TAG, "No physical SSR GPIO is configured.");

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

    s_state = state;

    ESP_LOGI(TAG, "Mock actuator state changed to: %s",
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

    *state = s_state;

    return ESP_OK;
}

bool actuator_hal_is_initialized(void)
{
    return s_initialized;
}