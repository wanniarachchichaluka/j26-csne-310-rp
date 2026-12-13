#include "sensor_hal.h"

#include <math.h>
#include <string.h>

#include "actuator_hal.h"

#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "SENSOR_HAL";

/* ---------- pins (set in menuconfig: Component 1 sensors) ---------- */
#define VOLT_GPIO  CONFIG_SENSOR_VOLT_GPIO
#define CURR_GPIO  CONFIG_SENSOR_CURR_GPIO

/* ---------- calibrated values (from the finalized Arduino code) ----- */
#define CURRENT_FACTOR       48.3f    /* A per volt RMS (calibrated)        */
#define LOOPS                5        /* turns of the live wire in the clamp */
#define VOLTAGE_FACTOR       771.0f   /* calibrated                          */
#define VOLT_NOISE_DEFAULT   0.0097f  /* volts RMS at the pin, mains OFF     */
#define VOLT_ZERO_LIMIT      10.0f    /* Vrms below this shows 0             */
#define OVERSAMPLE           4
#define SAMPLE_GAP_US        50
#define WINDOW_US            200000   /* 200 ms = 10 whole cycles of 50 Hz   */
#define NOISE_READS          15
#define NOISE_MARGIN_SD      2.0f
#define CUT_VERIFY_LIMIT_A   0.10f    /* load_detected threshold             */
#define ZMPT_WAVE_WARN_V     0.35f

#define MEAS_TASK_STACK      4096
#define MEAS_TASK_PRIORITY   6
#define MEAS_TASK_CORE       1
#define READ_TIMEOUT_MS      3000

/* ---------- state ---------- */
static bool s_initialized = false;
static sensor_mock_mode_t s_mock_mode = SENSOR_MOCK_NORMAL;

static adc_oneshot_unit_handle_t s_adc = NULL;
static adc_cali_handle_t s_cali = NULL;
static adc_channel_t s_volt_ch;
static adc_channel_t s_curr_ch;

static float s_clamp_noise_v = 0.0f;   /* clamp noise floor (volts RMS) */
static float s_volt_noise_v = 0.0f;    /* ZMPT noise (volts RMS)        */

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static sensor_latest_t s_latest;
static int64_t s_i_start_us = 0;       /* start time of the newest current window */

/* ---------- ADC setup ---------- */

static esp_err_t adc_setup(void)
{
    adc_unit_t unit_v, unit_i;

    esp_err_t err = adc_oneshot_io_to_channel(VOLT_GPIO, &unit_v, &s_volt_ch);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GPIO%d is not an ADC pin", VOLT_GPIO);
        return err;
    }

    err = adc_oneshot_io_to_channel(CURR_GPIO, &unit_i, &s_curr_ch);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GPIO%d is not an ADC pin", CURR_GPIO);
        return err;
    }

    if (unit_v != ADC_UNIT_1 || unit_i != ADC_UNIT_1) {
        ESP_LOGE(TAG, "Use ADC1 pins only (ADC2 stops working with Wi-Fi).");
        return ESP_ERR_INVALID_ARG;
    }

    adc_oneshot_unit_init_cfg_t init_cfg = {
        .unit_id = ADC_UNIT_1,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };

    err = adc_oneshot_new_unit(&init_cfg, &s_adc);
    if (err != ESP_OK) {
        return err;
    }

    adc_oneshot_chan_cfg_t ch_cfg = {
        .atten = ADC_ATTEN_DB_12,        /* ~0 to 3.1 V (was ADC_11db) */
        .bitwidth = ADC_BITWIDTH_12,
    };

    err = adc_oneshot_config_channel(s_adc, s_volt_ch, &ch_cfg);
    if (err != ESP_OK) {
        return err;
    }

    err = adc_oneshot_config_channel(s_adc, s_curr_ch, &ch_cfg);
    if (err != ESP_OK) {
        return err;
    }

    /* Factory calibration: raw count -> millivolts */
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = ADC_UNIT_1,
        .chan = s_volt_ch,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    err = adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali);
#elif ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    adc_cali_line_fitting_config_t cali_cfg = {
        .unit_id = ADC_UNIT_1,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    err = adc_cali_create_scheme_line_fitting(&cali_cfg, &s_cali);
#else
    err = ESP_ERR_NOT_SUPPORTED;
#endif

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ADC calibration not available: %s. "
                      "Calibration of the factors would be wrong.",
                 esp_err_to_name(err));
        return err;
    }

    return ESP_OK;
}

/* One reading in millivolts (same job as Arduino analogReadMilliVolts). */
static inline int read_mv(adc_channel_t ch)
{
    int raw = 0;
    int mv = 0;
    adc_oneshot_read(s_adc, ch, &raw);
    adc_cali_raw_to_voltage(s_cali, raw, &mv);
    return mv;
}

/* ---------- measuring: RMS of the AC wave over exactly 200 ms ---------- */

static float read_rms(adc_channel_t ch, float *center_out)
{
    for (int i = 0; i < 3; i++) {
        read_mv(ch);                          /* settle after switching pins */
    }

    double sum = 0, sum_sq = 0;
    long n = 0;
    int64_t start = esp_timer_get_time();

    while (esp_timer_get_time() - start < WINDOW_US) {
        float s = 0;
        for (int k = 0; k < OVERSAMPLE; k++) {
            s += (float)read_mv(ch);
        }
        double v = s / OVERSAMPLE / 1000.0;
        sum += v;
        sum_sq += v * v;
        n++;
        esp_rom_delay_us(SAMPLE_GAP_US);
    }

    /*
     * Give the idle task and other tasks some CPU time between windows
     * (the watchdog needs it). One tick = 10 ms at 100 Hz.
     */
    vTaskDelay(1);

    if (n == 0) {
        *center_out = 0.0f;
        return 0.0f;
    }

    double mean = sum / n;
    double var = sum_sq / n - mean * mean;
    if (var < 0) {
        var = 0;
    }

    *center_out = (float)mean;
    return (float)sqrt(var);
}

static float compute_voltage(float wave, float *before_noise_v)
{
    float sig = (wave > s_volt_noise_v)
                    ? sqrtf(wave * wave - s_volt_noise_v * s_volt_noise_v)
                    : 0.0f;

    *before_noise_v = wave * VOLTAGE_FACTOR;
    float v = sig * VOLTAGE_FACTOR;

    return (v < VOLT_ZERO_LIMIT) ? 0.0f : v;
}

static float compute_current(float rms)
{
    float sig = (rms > s_clamp_noise_v)
                    ? sqrtf(rms * rms - s_clamp_noise_v * s_clamp_noise_v)
                    : 0.0f;

    return sig * CURRENT_FACTOR / LOOPS;
}

/* ---------- noise floors (SSR must be OFF, mains off for voltage) ------ */

static void measure_noise_floors(void)
{
    float c;

    ESP_LOGI(TAG, "SSR is OFF. Measuring clamp noise floor...");

    float cr[NOISE_READS];
    float cm = 0;

    for (int i = 0; i < NOISE_READS; i++) {
        cr[i] = read_rms(s_curr_ch, &c);
        cm += cr[i];
    }
    cm /= NOISE_READS;

    float cv = 0;
    for (int i = 0; i < NOISE_READS; i++) {
        cv += (cr[i] - cm) * (cr[i] - cm);
    }
    float csd = sqrtf(cv / (NOISE_READS - 1));

    s_clamp_noise_v = cm + NOISE_MARGIN_SD * csd;

    ESP_LOGI(TAG, "Clamp noise: average %.2f mV, SD %.2f mV, "
                  "floor used %.2f mV RMS",
             (double)(cm * 1000.0f), (double)(csd * 1000.0f),
             (double)(s_clamp_noise_v * 1000.0f));

    if (cm > 0.030f) {
        ESP_LOGW(TAG, "Clamp noise is high. Is current flowing through the clamp?");
    }

    ESP_LOGI(TAG, "Measuring voltage noise (only valid if mains to ZMPT is OFF)...");

    bool mains_off = true;
    float vtotal = 0;

    for (int i = 0; i < NOISE_READS; i++) {
        float r = read_rms(s_volt_ch, &c);
        if (r >= 0.060f) {
            mains_off = false;
            break;
        }
        vtotal += r;
    }

    if (mains_off) {
        s_volt_noise_v = vtotal / NOISE_READS;
        ESP_LOGI(TAG, "Voltage noise: %.2f mV RMS (measured, mains off). "
                      "Put %.4f in VOLT_NOISE_DEFAULT",
                 (double)(s_volt_noise_v * 1000.0f), (double)s_volt_noise_v);
    } else {
        s_volt_noise_v = VOLT_NOISE_DEFAULT;
        ESP_LOGW(TAG, "Mains is ON at startup. Using default voltage noise: "
                      "%.2f mV RMS",
                 (double)(s_volt_noise_v * 1000.0f));
    }
}

/* ---------- background measurement task ---------- */

static void measurement_task(void *arg)
{
    (void)arg;

    while (true) {
        /* voltage */
        float vc;
        float vw = read_rms(s_volt_ch, &vc);
        float vb;
        float v = compute_voltage(vw, &vb);

        if (vw > ZMPT_WAVE_WARN_V) {
            ESP_LOGW(TAG, "ZMPT wave above 350 mV. Plug OUT, turn the trimpot down.");
        }

        portENTER_CRITICAL(&s_lock);
        s_latest.voltage_v = v;
        s_latest.v_center_v = vc;
        s_latest.v_wave_mv = vw * 1000.0f;
        s_latest.v_before_noise_v = vb;
        s_latest.v_seq++;
        portEXIT_CRITICAL(&s_lock);

        /* current */
        int64_t i_start = esp_timer_get_time();
        float ic;
        float iw = read_rms(s_curr_ch, &ic);
        float a = compute_current(iw);

        portENTER_CRITICAL(&s_lock);
        s_latest.current_a = a;
        s_latest.i_center_v = ic;
        s_latest.i_wave_mv = iw * 1000.0f;
        s_latest.i_seq++;
        s_i_start_us = i_start;
        s_latest.valid = (s_latest.v_seq > 0);
        portEXIT_CRITICAL(&s_lock);
    }
}

/* ---------- public API ---------- */

esp_err_t sensor_hal_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    if (!actuator_hal_is_initialized()) {
        ESP_LOGE(TAG, "Actuator HAL must be initialised first.");
        return ESP_ERR_INVALID_STATE;
    }

    /* The clamp noise floor is only valid with the SSR open. */
    actuator_state_t st;
    if (actuator_hal_get_state(&st) != ESP_OK || st != ACTUATOR_STATE_OFF) {
        ESP_LOGE(TAG, "SSR must be OFF while measuring noise floors.");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = adc_setup();
    if (err != ESP_OK) {
        return err;
    }

    memset(&s_latest, 0, sizeof(s_latest));
    measure_noise_floors();

    s_mock_mode = SENSOR_MOCK_NORMAL;
    s_initialized = true;

#if CONFIG_FREERTOS_UNICORE
    BaseType_t ok = xTaskCreate(
        measurement_task, "c1_measure", MEAS_TASK_STACK, NULL,
        MEAS_TASK_PRIORITY, NULL);
#else
    BaseType_t ok = xTaskCreatePinnedToCore(
        measurement_task, "c1_measure", MEAS_TASK_STACK, NULL,
        MEAS_TASK_PRIORITY, NULL, MEAS_TASK_CORE);
#endif

    if (ok != pdPASS) {
        s_initialized = false;
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Real sensors ready: voltage GPIO%d, clamp GPIO%d.",
             VOLT_GPIO, CURR_GPIO);

    return ESP_OK;
}

esp_err_t sensor_hal_get_latest(sensor_latest_t *latest)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (latest == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    portENTER_CRITICAL(&s_lock);
    *latest = s_latest;
    portEXIT_CRITICAL(&s_lock);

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

    /*
     * Wait for a current window that STARTED after this call, so the
     * reading cannot contain current from before the SSR was switched.
     */
    int64_t t_request = esp_timer_get_time();
    int64_t t_limit = t_request + (int64_t)READ_TIMEOUT_MS * 1000;
    sensor_latest_t snap;

    while (true) {
        int64_t i_start;

        portENTER_CRITICAL(&s_lock);
        snap = s_latest;
        i_start = s_i_start_us;
        portEXIT_CRITICAL(&s_lock);

        if (snap.valid && i_start >= t_request) {
            break;
        }
        if (esp_timer_get_time() > t_limit) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }

    bool detected = snap.current_a > CUT_VERIFY_LIMIT_A;
    float current = snap.current_a;

    switch (s_mock_mode) {
    case SENSOR_MOCK_NORMAL:
        break;
    case SENSOR_MOCK_STUCK_ON:
        detected = true;
        current = (current > CUT_VERIFY_LIMIT_A) ? current : 1.0f;
        break;
    case SENSOR_MOCK_STUCK_OFF:
        detected = false;
        current = 0.0f;
        break;
    default:
        return ESP_ERR_INVALID_ARG;
    }

    reading->voltage_v = snap.voltage_v;
    reading->current_a = current;
    reading->load_detected = detected;

    return ESP_OK;
}

esp_err_t sensor_hal_set_mock_mode(sensor_mock_mode_t mode)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

#ifndef CONFIG_SENSOR_ALLOW_MOCK_MODES
    /*
     * Integration change: with real hardware the STUCK_ON / STUCK_OFF test
     * overrides are refused unless explicitly enabled for a bench build.
     * Only NORMAL is accepted, so a stale debug-topic setting can never
     * falsify the physical verification.
     */
    if (mode != SENSOR_MOCK_NORMAL) {
        ESP_LOGE(TAG, "Mock sensor modes are disabled in this build "
                      "(CONFIG_SENSOR_ALLOW_MOCK_MODES is off).");
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif

    if (mode < SENSOR_MOCK_NORMAL || mode > SENSOR_MOCK_STUCK_OFF) {
        return ESP_ERR_INVALID_ARG;
    }

    s_mock_mode = mode;
    ESP_LOGW(TAG, "Sensor test mode changed to: %d", (int)mode);

    return ESP_OK;
}

sensor_mock_mode_t sensor_hal_get_mock_mode(void)
{
    return s_mock_mode;
}
