#include "level_gauge.h"
#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define ADC_UNIT ADC_UNIT_1
#define ADC_CHANNEL_POT ADC_CHANNEL_2

_Static_assert(CLOSURE_PIN_1 != CLOSURE_PIN_2, "Use a separate GPIO for each water level");

static adc_oneshot_unit_handle_t adc1_handle;
static contact_filter_t lower, upper;

bool lower_contact_closed(void)
{
    return gpio_get_level(CLOSURE_PIN_1) == 0;
}

bool upper_contact_closed(void)
{
    return gpio_get_level(CLOSURE_PIN_2) == 0;
}

water_level_t sample_water_level(alarm_contacts_t mode)
{
    uint32_t now_ms = esp_timer_get_time() / 1000;
    contact_sample(&lower, lower_contact_closed(), now_ms, CONFIG_CONTACT_DEBOUNCE_MS);
    contact_sample(&upper, upper_contact_closed(), now_ms, CONFIG_CONTACT_DEBOUNCE_MS);
    if (!lower.ready || !upper.ready) {
        return WATER_FAULT;
    }
    return water_level(lower.closed, upper.closed, mode);
}

void init_closure_pins(void)
{
    const gpio_config_t inputs = {
        .pin_bit_mask = (1ULL << CLOSURE_PIN_1) | (1ULL << CLOSURE_PIN_2),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&inputs));

    // Prime the filters before announcing the endpoint. A noisy input must
    // not block startup indefinitely.
    int64_t deadline = esp_timer_get_time() + (CONFIG_CONTACT_DEBOUNCE_MS + 500) * 1000;
    while (esp_timer_get_time() < deadline) {
        sample_water_level(ALARM_CLOSED_OPEN);
        if (lower.ready && upper.ready) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(CONTACT_SAMPLE_MS));
    }
}

void init_potentiometer(void)
{
    // --- 1. Инициализация единицы АЦП ---
    adc_oneshot_unit_init_cfg_t init_config = {
        .unit_id = ADC_UNIT, // Выбираем ADC1
    };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&init_config, &adc1_handle));
    // ESP_LOGI(TAG, "Единица АЦП (ADC%d) инициализирована.", ADC_UNIT + 1);

    // --- 2. Конфигурация канала АЦП ---
    adc_oneshot_chan_cfg_t config = {
        .bitwidth = ADC_BITWIDTH_12, // Разрешение 12 бит (0-4095)
        .atten = ADC_ATTEN_DB_12,    // Ослабление 11 дБ для измерения до ~3.3V
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc1_handle, ADC_CHANNEL_POT, &config));
    // ESP_LOGI(TAG, "Канал АЦП (GPIO%d) сконфигурирован.", POTENTIOMETER_PIN_1);
}

int get_potentiometer(void)
{
    static int potentiometer_raw_value = 0;
    ESP_ERROR_CHECK(adc_oneshot_read(adc1_handle, ADC_CHANNEL_POT, &potentiometer_raw_value));

    return potentiometer_raw_value;
}
