#include "state_store.h"

#include <inttypes.h>
#include <string.h>

#include "nvs.h"
#include "nvs_flash.h"

#include "esp_log.h"

static const char *TAG = "STATE_STORE";

#define STATE_NAMESPACE       "solar_state"

#define KEY_BOOT_COUNT        "boot_count"
#define KEY_COMMAND_ID        "last_cmd_id"
#define KEY_DESIRED_ON        "last_desired"
#define KEY_EXPIRES_AT        "last_expires"

static nvs_handle_t s_nvs_handle;
static bool s_initialized = false;
static uint32_t s_boot_count = 0;

esp_err_t state_store_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Initialising NVS.");

    esp_err_t err = nvs_flash_init();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS initialisation failed: %s",
                 esp_err_to_name(err));

        if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
            err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
            ESP_LOGE(TAG,
                     "NVS requires attention. Automatic flash erase "
                     "is deliberately disabled.");
        }

        return err;
    }

    err = nvs_open(STATE_NAMESPACE, NVS_READWRITE, &s_nvs_handle);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not open namespace '%s': %s",
                 STATE_NAMESPACE, esp_err_to_name(err));
        return err;
    }

    err = nvs_get_u32(s_nvs_handle, KEY_BOOT_COUNT, &s_boot_count);

    if (err == ESP_ERR_NVS_NOT_FOUND) {
        s_boot_count = 0;
    } else if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not read boot count: %s",
                 esp_err_to_name(err));
        nvs_close(s_nvs_handle);
        return err;
    }

    if (s_boot_count == UINT32_MAX) {
        ESP_LOGE(TAG, "Boot counter overflow.");
        nvs_close(s_nvs_handle);
        return ESP_ERR_INVALID_STATE;
    }

    s_boot_count++;

    err = nvs_set_u32(s_nvs_handle, KEY_BOOT_COUNT, s_boot_count);

    if (err == ESP_OK) {
        err = nvs_commit(s_nvs_handle);
    }

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not persist boot count: %s",
                 esp_err_to_name(err));
        nvs_close(s_nvs_handle);
        return err;
    }

    s_initialized = true;

    ESP_LOGI(TAG, "NVS initialised.");
    ESP_LOGI(TAG, "Namespace: %s", STATE_NAMESPACE);
    ESP_LOGI(TAG, "Boot count: %" PRIu32, s_boot_count);

    return ESP_OK;
}

esp_err_t state_store_get_boot_count(uint32_t *boot_count)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (boot_count == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *boot_count = s_boot_count;

    return ESP_OK;
}

esp_err_t state_store_save_last_confirmed(
    const state_store_command_t *command)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (command == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t id_length = strnlen(
        command->command_id,
        sizeof(command->command_id)
    );

    if (id_length == 0 ||
        id_length > STATE_STORE_COMMAND_ID_MAX_LENGTH ||
        command->expires_at <= 0) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = nvs_set_str(
        s_nvs_handle,
        KEY_COMMAND_ID,
        command->command_id
    );

    if (err == ESP_OK) {
        err = nvs_set_u8(
            s_nvs_handle,
            KEY_DESIRED_ON,
            command->desired_on ? 1 : 0
        );
    }

    if (err == ESP_OK) {
        err = nvs_set_u64(
            s_nvs_handle,
            KEY_EXPIRES_AT,
            (uint64_t)command->expires_at
        );
    }

    if (err == ESP_OK) {
        err = nvs_commit(s_nvs_handle);
    }

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not save confirmed command: %s",
                 esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "Saved last confirmed command: %s",
             command->command_id);

    return ESP_OK;
}

esp_err_t state_store_load_last_confirmed(
    state_store_command_t *command)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (command == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(command, 0, sizeof(*command));

    size_t id_length = sizeof(command->command_id);

    esp_err_t err = nvs_get_str(
        s_nvs_handle,
        KEY_COMMAND_ID,
        command->command_id,
        &id_length
    );

    if (err != ESP_OK) {
        return err;
    }

    uint8_t desired_on = 0;

    err = nvs_get_u8(
        s_nvs_handle,
        KEY_DESIRED_ON,
        &desired_on
    );

    if (err != ESP_OK) {
        return err;
    }

    if (desired_on > 1) {
        return ESP_ERR_INVALID_STATE;
    }

    uint64_t expires_at = 0;

    err = nvs_get_u64(
        s_nvs_handle,
        KEY_EXPIRES_AT,
        &expires_at
    );

    if (err != ESP_OK) {
        return err;
    }

    if (expires_at == 0 || expires_at > INT64_MAX) {
        return ESP_ERR_INVALID_STATE;
    }

    command->desired_on = (desired_on != 0);
    command->expires_at = (int64_t)expires_at;

    return ESP_OK;
}