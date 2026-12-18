#include "battery.h"

#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "sdkconfig.h"

#define BATTERY_SAMPLES 16

_Static_assert(CONFIG_BATTERY_ADC_GPIO != CONFIG_CLOSURE_PIN_1 &&
               CONFIG_BATTERY_ADC_GPIO != CONFIG_CLOSURE_PIN_2,
               "Battery ADC and float switches require separate GPIOs");

static const char *TAG = "battery";
static adc_unit_t unit;
static adc_cali_handle_t calibration;
static adc_channel_t channel;
static const adc_oneshot_chan_cfg_t input = {
    .atten = ADC_ATTEN_DB_12,
    .bitwidth = ADC_BITWIDTH_12,
};

void battery_init(void)
{
    esp_err_t err = adc_oneshot_io_to_channel(CONFIG_BATTERY_ADC_GPIO, &unit, &channel);
    if (err == ESP_OK) {
        const adc_cali_curve_fitting_config_t curve = {
            .unit_id = unit,
            .chan = channel,
            .atten = input.atten,
            .bitwidth = input.bitwidth,
        };
        err = adc_cali_create_scheme_curve_fitting(&curve, &calibration);
    }
    // A missing ADC or calibration must not stop water level reporting.
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Battery measurement disabled: %s", esp_err_to_name(err));
        calibration = NULL;
    }
}

uint16_t battery_read_mv(void)
{
    if (!calibration) {
        return BATTERY_MV_UNKNOWN;
    }

    // On ESP32-C6 a live oneshot unit holds the MODEM domain on in light sleep.
    // Keep only the calibration handle between measurement bursts.
    adc_oneshot_unit_handle_t adc;
    const adc_oneshot_unit_init_cfg_t config = {.unit_id = unit};
    esp_err_t err = adc_oneshot_new_unit(&config, &adc);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ADC allocation failed: %s", esp_err_to_name(err));
        return BATTERY_MV_UNKNOWN;
    }

    err = adc_oneshot_config_channel(adc, channel, &input);
    int sum = 0;
    for (int i = 0; err == ESP_OK && i < BATTERY_SAMPLES; ++i) {
        int raw;
        err = adc_oneshot_read(adc, channel, &raw);
        if (err == ESP_OK) {
            sum += raw;
        }
    }
    esp_err_t release_err = adc_oneshot_del_unit(adc);
    if (release_err != ESP_OK) {
        ESP_LOGE(TAG, "ADC release failed: %s", esp_err_to_name(release_err));
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ADC measurement failed: %s", esp_err_to_name(err));
        return BATTERY_MV_UNKNOWN;
    }

    int pin_mv;
    int mean = (sum + BATTERY_SAMPLES / 2) / BATTERY_SAMPLES;
    err = adc_cali_raw_to_voltage(calibration, mean, &pin_mv);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ADC calibration failed: %s", esp_err_to_name(err));
        return BATTERY_MV_UNKNOWN;
    }
    return battery_from_adc_mv(pin_mv);
}
