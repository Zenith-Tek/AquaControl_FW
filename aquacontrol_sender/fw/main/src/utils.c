#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "utils.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "main.h"

float ultrasonic_data = 0.0f;
struct timeval sleep_enter_time;
static const char *TAG = "Utils";

// Tries curve-fitting calibration first (more accurate), falls back to
// line-fitting if the chip doesn't support it. Returns true on success and
// sets *out_handle; false if neither scheme is available (caller should
// fall back to the uncalibrated linear estimate in that case).
static bool adc_calibration_init(adc_unit_t unit, adc_channel_t channel, adc_atten_t atten,
                                  adc_cali_handle_t *out_handle, bool *out_is_curve_fitting)
{
    adc_cali_handle_t handle = NULL;
    esp_err_t ret = ESP_FAIL;

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t curve_cfg = {
        .unit_id = unit,
        .chan = channel,
        .atten = atten,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ret = adc_cali_create_scheme_curve_fitting(&curve_cfg, &handle);
    if (ret == ESP_OK) {
        *out_handle = handle;
        *out_is_curve_fitting = true;
        return true;
    }
#endif

#if ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    adc_cali_line_fitting_config_t line_cfg = {
        .unit_id = unit,
        .atten = atten,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ret = adc_cali_create_scheme_line_fitting(&line_cfg, &handle);
    if (ret == ESP_OK) {
        *out_handle = handle;
        *out_is_curve_fitting = false;
        return true;
    }
#endif

    ESP_LOGW(TAG, "ADC calibration unavailable (%s), falling back to uncalibrated estimate", esp_err_to_name(ret));
    return false;
}

static void adc_calibration_deinit(adc_cali_handle_t handle, bool is_curve_fitting)
{
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    if (is_curve_fitting) {
        adc_cali_delete_scheme_curve_fitting(handle);
        return;
    }
#endif
#if ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    adc_cali_delete_scheme_line_fitting(handle);
#endif
}

void power_peripherals_on(void)
{
    // Configure power control pins as OUTPUT
    // Make sure pad hold is disabled so we can drive them
    gpio_hold_dis(LORA_PWR_GPIO);
    gpio_hold_dis(JSN_PWR_GPIO);

    gpio_config_t io_conf = {
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = (1ULL << LORA_PWR_GPIO) | (1ULL << JSN_PWR_GPIO),
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);

    // Set LOW (0) to turn on P-channel MOSFETs
    gpio_set_level(LORA_PWR_GPIO, 0);
    gpio_set_level(JSN_PWR_GPIO, 0);
    ESP_LOGI(TAG, "Peripherals powered ON");
}

void power_lora_only_on(void)
{
    gpio_hold_dis(LORA_PWR_GPIO);
    gpio_hold_dis(JSN_PWR_GPIO);

    gpio_config_t io_conf = {
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = (1ULL << LORA_PWR_GPIO) | (1ULL << JSN_PWR_GPIO),
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);

    // Set LOW (0) to turn on LoRa, HIGH (1) to keep JSN off
    gpio_set_level(LORA_PWR_GPIO, 0);
    gpio_set_level(JSN_PWR_GPIO, 1);
    ESP_LOGI(TAG, "LoRa powered ON, JSN powered OFF (Emergency Mode)");
}

void power_peripherals_off(void)
{
    // Set HIGH (1) to turn off P-channel MOSFETs
    gpio_set_level(LORA_PWR_GPIO, 1);
    gpio_set_level(JSN_PWR_GPIO, 1);

    // Enable pad hold so they stay HIGH during deep sleep
    gpio_hold_en(LORA_PWR_GPIO);
    gpio_hold_en(JSN_PWR_GPIO);

    // Enable global deep sleep hold
    gpio_deep_sleep_hold_en();
    ESP_LOGI(TAG, "Peripherals powered OFF and pad hold enabled");
}

uint8_t read_battery_percentage(float *out_voltage_v)
{
    adc_oneshot_unit_handle_t adc1_handle;
    adc_oneshot_unit_init_cfg_t init_config = {
        .unit_id = ADC_UNIT_1,
    };
    esp_err_t err = adc_oneshot_new_unit(&init_config, &adc1_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create ADC oneshot unit: %s", esp_err_to_name(err));
        return 100;
    }

    adc_oneshot_chan_cfg_t config = {
        .bitwidth = ADC_BITWIDTH_DEFAULT,
        .atten = ADC_ATTEN_DB_12,
    };
    // BAT_IN is connected to GPIO1, which is ADC1 Channel 1 on ESP32-C3
    err = adc_oneshot_config_channel(adc1_handle, ADC_CHANNEL_1, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to config ADC channel: %s", esp_err_to_name(err));
        adc_oneshot_del_unit(adc1_handle);
        return 100;
    }

    adc_cali_handle_t cali_handle = NULL;
    bool is_curve_fitting = false;
    bool have_cali = adc_calibration_init(ADC_UNIT_1, ADC_CHANNEL_1, ADC_ATTEN_DB_12, &cali_handle, &is_curve_fitting);

    int raw_val = 0;
    int samples = 8;
    for (int i = 0; i < samples; i++) {
        int val = 0;
        adc_oneshot_read(adc1_handle, ADC_CHANNEL_1, &val);
        raw_val += val;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    raw_val /= samples;
    adc_oneshot_del_unit(adc1_handle);

    // Convert raw reading to the pin voltage. Prefer the chip's actual
    // eFuse-calibrated ADC curve over a fixed linear estimate -- the ESP32
    // ADC is non-linear and its true full-scale/Vref vary per chip, so a
    // hardcoded "/4095*3.1" assumption can be off by double-digit percent,
    // especially away from mid-range.
    float pin_voltage_v;
    if (have_cali) {
        int voltage_mv = 0;
        adc_cali_raw_to_voltage(cali_handle, raw_val, &voltage_mv);
        adc_calibration_deinit(cali_handle, is_curve_fitting);
        pin_voltage_v = voltage_mv / 1000.0f;
    } else {
        pin_voltage_v = ((float)raw_val / 4095.0f) * 3.1f;
    }

    // Battery divider is 100k/100k, so battery voltage = pin voltage * 2.
    float battery_voltage = pin_voltage_v * 2.0f;

    // Report the actual (unclamped) measured voltage to the caller, so sag
    // under load is still visible even when it falls below the 0%-point.
    if (out_voltage_v) *out_voltage_v = battery_voltage;

    // Li-ion rest-voltage discharge curve is a plateau, not a straight line:
    // it sits near 3.8-4.2V for most of the cell's usable capacity, then
    // drops off sharply below ~3.6V. A linear 3.3V-4.2V map (the old
    // approach) understates charge badly in that plateau -- e.g. 4.01V came
    // out as 78% instead of the ~85-90% real capacity it actually represents.
    // Interpolate over a standard rest-voltage curve instead.
    static const struct { float v; uint8_t pct; } curve[] = {
        {4.20f, 100}, {4.15f, 95}, {4.11f, 90}, {4.08f, 85}, {4.02f, 80},
        {3.98f, 75}, {3.95f, 70}, {3.91f, 65}, {3.87f, 60}, {3.85f, 55},
        {3.84f, 50}, {3.82f, 45}, {3.80f, 40}, {3.77f, 35}, {3.75f, 30},
        {3.73f, 25}, {3.71f, 20}, {3.69f, 15}, {3.61f, 10}, {3.27f, 5},
        {3.00f, 0},
    };
    const int curve_len = sizeof(curve) / sizeof(curve[0]);

    uint8_t pct;
    if (battery_voltage >= curve[0].v) {
        pct = curve[0].pct;
    } else if (battery_voltage <= curve[curve_len - 1].v) {
        pct = curve[curve_len - 1].pct;
    } else {
        pct = curve[curve_len - 1].pct;
        for (int i = 0; i < curve_len - 1; i++) {
            if (battery_voltage <= curve[i].v && battery_voltage >= curve[i + 1].v) {
                float span = curve[i].v - curve[i + 1].v;
                float frac = (battery_voltage - curve[i + 1].v) / span;
                pct = (uint8_t)(curve[i + 1].pct + frac * (curve[i].pct - curve[i + 1].pct));
                break;
            }
        }
    }
    ESP_LOGI(TAG, "Battery Raw ADC: %d, Voltage: %.2fV, Percentage: %d%%", raw_val, battery_voltage, pct);
    return pct;
}

uint8_t read_solar_voltage(void)
{
    adc_oneshot_unit_handle_t adc1_handle;
    adc_oneshot_unit_init_cfg_t init_config = {
        .unit_id = ADC_UNIT_1,
    };
    esp_err_t err = adc_oneshot_new_unit(&init_config, &adc1_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create ADC oneshot unit: %s", esp_err_to_name(err));
        return 0;
    }

    adc_oneshot_chan_cfg_t config = {
        .bitwidth = ADC_BITWIDTH_DEFAULT,
        .atten = ADC_ATTEN_DB_12,
    };
    // SOL_IN is connected to GPIO0, which is ADC1 Channel 0 on ESP32-C3
    err = adc_oneshot_config_channel(adc1_handle, ADC_CHANNEL_0, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to config ADC channel for solar: %s", esp_err_to_name(err));
        adc_oneshot_del_unit(adc1_handle);
        return 0;
    }

    adc_cali_handle_t cali_handle = NULL;
    bool is_curve_fitting = false;
    bool have_cali = adc_calibration_init(ADC_UNIT_1, ADC_CHANNEL_0, ADC_ATTEN_DB_12, &cali_handle, &is_curve_fitting);

    int raw_val = 0;
    int samples = 8;
    for (int i = 0; i < samples; i++) {
        int val = 0;
        adc_oneshot_read(adc1_handle, ADC_CHANNEL_0, &val);
        raw_val += val;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    raw_val /= samples;
    adc_oneshot_del_unit(adc1_handle);

    // Convert raw reading to the pin voltage using the chip's actual
    // calibrated ADC curve (see read_battery_percentage for why).
    float pin_voltage_v;
    if (have_cali) {
        int voltage_mv = 0;
        adc_cali_raw_to_voltage(cali_handle, raw_val, &voltage_mv);
        adc_calibration_deinit(cali_handle, is_curve_fitting);
        pin_voltage_v = voltage_mv / 1000.0f;
    } else {
        pin_voltage_v = ((float)raw_val / 4095.0f) * 3.1f;
    }

    // Solar divider is 100k/100k, so Solar voltage = pin voltage * 2.
    float solar_voltage = pin_voltage_v * 2.0f;

    // A tenth of a volt resolution (e.g. 5.2V -> 52)
    uint8_t volt_x10 = (uint8_t)(solar_voltage * 10.0f);
    ESP_LOGI(TAG, "Solar Raw ADC: %d, Voltage: %.2fV, Decivolts: %d", raw_val, solar_voltage, volt_x10);
    return volt_x10;
}

static float get_single_reading(void)
{
    // Send a 20us HIGH pulse to TRIG. The datasheet minimum is 10us, but
    // running on battery means a weaker/sagging supply rail under load --
    // the extra margin makes the pulse reliably detected by the sensor's
    // comparator even when the rail isn't as clean as bench/direct power.
    gpio_set_level(TRIG_GPIO, 0);
    esp_rom_delay_us(2);
    gpio_set_level(TRIG_GPIO, 1);
    esp_rom_delay_us(20);
    gpio_set_level(TRIG_GPIO, 0);

    // Wait for ECHO to go HIGH (timeout 30ms)
    int timeout = 30000;
    while (gpio_get_level(ECHO_GPIO) == 0 && timeout--) {
        esp_rom_delay_us(1);
    }
    if (timeout <= 0) {
        return -1.0f;
    }

    int64_t start_time = esp_timer_get_time();

    // Wait for ECHO to go LOW (timeout 30ms)
    timeout = 30000;
    while (gpio_get_level(ECHO_GPIO) == 1 && timeout--) {
        esp_rom_delay_us(1);
    }
    if (timeout <= 0) {
        return -1.0f;
    }

    int64_t end_time = esp_timer_get_time();
    int64_t duration = end_time - start_time;

    // Distance = duration / 2 * speed of sound (0.0343 cm/us)
    return (duration / 2.0f) * 0.0343f;
}

float read_filtered_ultrasonic_distance(void)
{
    float readings[3];
    int valid_count = 0;

    for (int i = 0; i < 3; i++) {
        float val = get_single_reading();
        if (val > 0.0f && val < 500.0f) {
            readings[valid_count++] = val;
        }
        vTaskDelay(pdMS_TO_TICKS(35));
    }

    if (valid_count == 0) {
        ESP_LOGW(TAG, "All ultrasonic readings failed!");
        return -1.0f;
    }

    // Sort valid readings (bubble sort)
    for (int i = 0; i < valid_count - 1; i++) {
        for (int j = 0; j < valid_count - i - 1; j++) {
            if (readings[j] > readings[j + 1]) {
                float temp = readings[j];
                readings[j] = readings[j + 1];
                readings[j + 1] = temp;
            }
        }
    }

    // Select the median
    float median = readings[valid_count / 2];
    ESP_LOGI(TAG, "Filtered Median Distance: %.2f cm (from %d valid samples)", median, valid_count);
    return median;
}

void ultrasonic_init(void)
{
    gpio_config_t io_conf = {
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = (1ULL << TRIG_GPIO),
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);

    io_conf.mode = GPIO_MODE_INPUT;
    io_conf.pin_bit_mask = (1ULL << ECHO_GPIO);
    io_conf.pull_up_en = GPIO_PULLUP_DISABLE,
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE,
    gpio_config(&io_conf);
}

static void isolate_unused_gpios(void)
{
    // Note: I2C driver is completely uninitialized and not used anywhere in the Sender firmware.
    // The I2C hardware peripheral remains clock-gated (fully powered down) during active mode,
    // and is completely power-gated (0 uA) during deep sleep.
    
    // GPIO 8 is NC (Not Connected) on the schematic. Isolate to prevent leakage.
    gpio_reset_pin(GPIO_NUM_8);
    gpio_set_pull_mode(GPIO_NUM_8, GPIO_FLOATING);

    // GPIO 2 is NC (Not Connected) on the schematic. Isolate to prevent leakage.
    gpio_reset_pin(GPIO_NUM_2);
    gpio_set_pull_mode(GPIO_NUM_2, GPIO_FLOATING);
}



extern uint8_t rtc_full_debug_mode;

void deepsleep(uint32_t sleep_time_sec)
{
    if (rtc_full_debug_mode) {
        ESP_LOGW(TAG, "FULL DEBUG MODE ACTIVE (via DB). Bypassing deep sleep. Delaying %lu seconds...", (unsigned long)sleep_time_sec);
        vTaskDelay(pdMS_TO_TICKS(sleep_time_sec * 1000));
        return;
    }
#if !PRODUCTION_MODE
    ESP_LOGW(TAG, "DEBUG MODE ACTIVE (PRODUCTION_MODE=0). Bypassing deep sleep. Delaying %lu seconds...", (unsigned long)sleep_time_sec);
    vTaskDelay(pdMS_TO_TICKS(sleep_time_sec * 1000));
    return;
#endif

    struct timeval now;
    gettimeofday(&now, NULL);
    int sleep_time_ms = (now.tv_sec - sleep_enter_time.tv_sec) * 1000 + (now.tv_usec - sleep_enter_time.tv_usec) / 1000;

    if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER) {
        printf("Wake up from timer. Time spent in deep sleep: %dms\n", sleep_time_ms);
    }

    vTaskDelay(100 / portTICK_PERIOD_MS);

    ESP_LOGI(TAG, "Enabling timer wakeup, %lus\n", (unsigned long)sleep_time_sec);
    esp_sleep_enable_timer_wakeup((uint64_t)sleep_time_sec * 1000000ULL);

    // NOTE: deliberately NOT registering a deep-sleep wake stub here.
    // wake_stub_example() (rtcwake.c) was leftover ESP-IDF example/demo code
    // -- unused by any real AquaControl logic -- and it isn't actually safe
    // to run as a wake stub: wake stub code and the data it touches must
    // live in RTC Fast Memory (via RTC_IRAM_ATTR, or a rtc_wake_stub*.c
    // filename per ESP-IDF's linker convention), but rtcwake.c uses neither.
    // Registering it caused the RTC watchdog to fire and force-reset the
    // chip on every single wake (self-healing into a normal boot right
    // after, which is why it was invisible functionally) -- every
    // "reported reboot/crash: Watchdog" from the sender was actually this,
    // not a real crash. Letting the chip do a normal, stub-free deep sleep
    // wake avoids that extra reset+reboot entirely.
    ESP_LOGI(TAG, "Entering deep sleep");
    gettimeofday(&sleep_enter_time, NULL);

    isolate_unused_gpios();
    esp_deep_sleep_start();
}

void init_sender_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS Init failed: %s", esp_err_to_name(err));
    }
}

void load_sender_debug_modes_from_nvs(uint8_t *full_debug, uint8_t *log_debug)
{
    nvs_handle_t nvs_h;
    if (nvs_open("sender_cfg", NVS_READONLY, &nvs_h) == ESP_OK) {
        uint8_t val = 0;
        if (nvs_get_u8(nvs_h, "full_debug", &val) == ESP_OK) {
            *full_debug = val;
        }
        val = 0;
        if (nvs_get_u8(nvs_h, "log_debug", &val) == ESP_OK) {
            *log_debug = val;
        }
        nvs_close(nvs_h);
    }
}

void save_sender_debug_modes_to_nvs(uint8_t full_debug, uint8_t log_debug)
{
    nvs_handle_t nvs_h;
    if (nvs_open("sender_cfg", NVS_READWRITE, &nvs_h) == ESP_OK) {
        nvs_set_u8(nvs_h, "full_debug", full_debug);
        nvs_set_u8(nvs_h, "log_debug", log_debug);
        nvs_commit(nvs_h);
        nvs_close(nvs_h);
        ESP_LOGI(TAG, "Saved debug modes to NVS -> FullDebug: %d, LogDebug: %d", full_debug, log_debug);
    }
}

void load_ble_pending_from_nvs(uint8_t *ble_pending)
{
    nvs_handle_t nvs_h;
    if (nvs_open("sender_cfg", NVS_READONLY, &nvs_h) == ESP_OK) {
        uint8_t val = 0;
        if (nvs_get_u8(nvs_h, "ble_pending", &val) == ESP_OK) {
            *ble_pending = val;
        }
        nvs_close(nvs_h);
    }
}

void save_ble_pending_to_nvs(uint8_t ble_pending)
{
    nvs_handle_t nvs_h;
    if (nvs_open("sender_cfg", NVS_READWRITE, &nvs_h) == ESP_OK) {
        nvs_set_u8(nvs_h, "ble_pending", ble_pending);
        nvs_commit(nvs_h);
        nvs_close(nvs_h);
        ESP_LOGI(TAG, "Saved ble_pending to NVS -> %d", ble_pending);
    }
}
