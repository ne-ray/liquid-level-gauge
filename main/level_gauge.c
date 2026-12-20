#include "level_gauge.h"
#include "water_level.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

_Static_assert(CLOSURE_PIN_1 != CLOSURE_PIN_2, "Use a separate GPIO for each water level");

static contact_filter_t lower, upper;

bool lower_contact_closed(void)
{
    return gpio_get_level(CLOSURE_PIN_1) == 0;
}

bool upper_contact_closed(void)
{
    return gpio_get_level(CLOSURE_PIN_2) == 0;
}

void sample_contacts(bool lower_closed, bool upper_closed, contact_state_t states[2])
{
    uint32_t now_ms = esp_timer_get_time() / 1000;
    contact_sample(&lower, lower_closed, now_ms, CONFIG_CONTACT_DEBOUNCE_MS);
    contact_sample(&upper, upper_closed, now_ms, CONFIG_CONTACT_DEBOUNCE_MS);
    states[0] = (contact_state_t){.ready = lower.ready, .closed = lower.closed};
    states[1] = (contact_state_t){.ready = upper.ready, .closed = upper.closed};
}

bool contacts_sample_pending(void)
{
    return contact_sample_pending(&lower) || contact_sample_pending(&upper);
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

    // Prime the filters before announcing the endpoints. A noisy input must
    // not block startup indefinitely.
    int64_t deadline = esp_timer_get_time() + (CONFIG_CONTACT_DEBOUNCE_MS + 500) * 1000;
    while (esp_timer_get_time() < deadline) {
        contact_state_t states[2];
        sample_contacts(lower_contact_closed(), upper_contact_closed(), states);
        if (states[0].ready && states[1].ready) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(CONTACT_SAMPLE_MS));
    }
}
