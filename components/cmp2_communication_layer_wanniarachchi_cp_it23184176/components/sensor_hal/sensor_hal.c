#include "sensor_hal.h"

#include "actuator_hal.h"

#include "esp_log.h"

static const char *TAG = "SENSOR_HAL";

#define MOCK_GRID_VOLTAGE_V       230.0f
#define MOCK_LOAD_CURRENT_A       1.0f

static bool s_initialized = false;
static sensor_mock_mode_t s_mock_mode = SENSOR_MOCK_NORMAL;

esp_err_t sensor_hal_init(void)
{
    if (!actuator_hal_is_initialized()) {
        ESP_LOGE(TAG, "Actuator HAL must be initialised first.");
        return ESP_ERR_INVALID_STATE;
    }

    s_mock_mode = SENSOR_MOCK_NORMAL;
    s_initialized = true;

    ESP_LOGI(TAG, "Mock sensor initialised.");
    ESP_LOGI(TAG, "Mock grid voltage: %.1f V",
             (double)MOCK_GRID_VOLTAGE_V);

    return ESP_OK;
}

esp_err_t sensor_hal_read(sensor_reading_t *reading)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (reading == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    actuator_state_t actuator_state;

    esp_err_t err = actuator_hal_get_state(&actuator_state);

    if (err != ESP_OK) {
        return err;
    }

    bool detected_load = (actuator_state == ACTUATOR_STATE_ON);

    switch (s_mock_mode) {
    case SENSOR_MOCK_NORMAL:
        break;

    case SENSOR_MOCK_STUCK_ON:
        detected_load = true;
        break;

    case SENSOR_MOCK_STUCK_OFF:
        detected_load = false;
        break;

    default:
        return ESP_ERR_INVALID_ARG;
    }

    reading->voltage_v = MOCK_GRID_VOLTAGE_V;
    reading->load_detected = detected_load;
    reading->current_a = detected_load ? MOCK_LOAD_CURRENT_A : 0.0f;

    return ESP_OK;
}

esp_err_t sensor_hal_set_mock_mode(sensor_mock_mode_t mode)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (mode < SENSOR_MOCK_NORMAL ||
        mode > SENSOR_MOCK_STUCK_OFF) {
        return ESP_ERR_INVALID_ARG;
    }

    s_mock_mode = mode;

    ESP_LOGW(TAG, "Mock sensor mode changed to: %d", (int)mode);

    return ESP_OK;
}

sensor_mock_mode_t sensor_hal_get_mock_mode(void)
{
    return s_mock_mode;
}