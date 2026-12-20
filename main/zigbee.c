#include "zigbee.h"

#include "boot_button.h"
#include "sensor_endpoints.h"
#include "sleep_schedule.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_zigbee.h"
#include "ezbee/platform/radio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "level_gauge.h"
#include "nvs_flash.h"
#include <sys/param.h>

#if !CONFIG_ZB_ZED
#error Select Zigbee End Device in menuconfig
#endif

#define BATTERY_INTERVAL_MS (CONFIG_BATTERY_SAMPLE_INTERVAL_S * 1000U)
#define REPORT_INTERVAL_MS 300000U
#define FIRST_REPORT_DELAY_MS 10000U
#define ZIGBEE_STORAGE "zb_storage"
#define MIGRATION_KEY "zb_migrated"
#define BOOT_GPIO CONFIG_BUTTON_ZIGBEE_CONNECT_PIN
#define STATUS_LED_GPIO CONFIG_LED_GPIO
#define UI_SAMPLE_MS 25U
#define JOIN_BLINK_MS 500U
#define RESET_BLINK_MS 100U
#define JOIN_LED_MS 2000U
#define REPORT_LED_DELAY_MS 100U
#define REPORT_LED_MS 200U
#define JOIN_SCAN_DURATION 4U
#define JOIN_SCAN_TIMEOUT_MS 20000U

_Static_assert(BOOT_GPIO != STATUS_LED_GPIO &&
               BOOT_GPIO != CONFIG_CLOSURE_PIN_1 && BOOT_GPIO != CONFIG_CLOSURE_PIN_2 &&
               BOOT_GPIO != CONFIG_BATTERY_ADC_GPIO &&
               STATUS_LED_GPIO != CONFIG_CLOSURE_PIN_1 && STATUS_LED_GPIO != CONFIG_CLOSURE_PIN_2 &&
               STATUS_LED_GPIO != CONFIG_BATTERY_ADC_GPIO,
               "BOOT, LED, float switches and battery ADC require separate GPIOs");

static const char *TAG = "water_gauge";

// After startup, shared state is accessed under the Zigbee stack lock.
static boot_button_t boot_button;
static TaskHandle_t sample_task;
static uint32_t last_battery_sample_ms;
static ezb_bdb_comm_mode_mask_t retry_mode;
static retry_timer_t join_retry;
static bool join_scan_requested;
static bool join_scan_attempted;
static bool join_scan_running;
static uint32_t join_scan_started_ms;
static unsigned join_scan_beacons;
static retry_timer_t report_timer;
static join_indicator_t join_indicator;
static bool network_ready;
static bool parent_lost;
static uint32_t led_pulse_since_ms;
static uint32_t led_pulse_delay_ms;
static uint32_t led_pulse_duration_ms;

static const gpio_num_t input_pins[] = {CLOSURE_PIN_1, CLOSURE_PIN_2, BOOT_GPIO};
static gpio_int_type_t wake_levels[GPIO_NUM_MAX];

static uint32_t millis(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void led_set(bool on)
{
    // XIAO ESP32-C6 user LED is active-low.
    gpio_set_level(STATUS_LED_GPIO, on ? 0 : 1);
}

static void input_changed(void *arg)
{
    gpio_intr_disable((gpio_num_t)(intptr_t)arg);
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(sample_task, &woken);
    if (woken) {
        portYIELD_FROM_ISR();
    }
}

static bool sample_input(gpio_num_t pin)
{
    bool low = gpio_get_level(pin) == 0;
    gpio_int_type_t opposite = low ? GPIO_INTR_HIGH_LEVEL : GPIO_INTR_LOW_LEVEL;
    // On C6 every wakeup enable on an LP pin acquires a clock reference.
    if (wake_levels[pin] != opposite) {
        ESP_ERROR_CHECK(gpio_intr_disable(pin));
        if (wake_levels[pin] != GPIO_INTR_DISABLE) {
            ESP_ERROR_CHECK(gpio_wakeup_disable(pin));
        }
        ESP_ERROR_CHECK(gpio_wakeup_enable(pin, opposite));
        wake_levels[pin] = opposite;
    }
    // The ISR may have masked the pin even if it bounced back to its old level.
    ESP_ERROR_CHECK(gpio_intr_enable(pin));
    return low;
}

static void request_sample(void)
{
    xTaskNotifyGive(sample_task);
}

static void init_user_interface(void)
{
    const gpio_config_t button_config = {
        .pin_bit_mask = 1ULL << BOOT_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    const gpio_config_t led_config = {
        .pin_bit_mask = 1ULL << STATUS_LED_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&button_config));
    ESP_ERROR_CHECK(gpio_config(&led_config));
    ESP_ERROR_CHECK(gpio_sleep_sel_dis(STATUS_LED_GPIO));
    led_set(false);
}

static void mark_network_ready(void)
{
    join_retry = (retry_timer_t){0};
    join_scan_requested = false;
    parent_lost = false;
    if (!network_ready) {
        led_pulse_since_ms = millis();
        led_pulse_delay_ms = 0;
        led_pulse_duration_ms = JOIN_LED_MS;
    }
    // During a fresh interview the coordinator still needs to bind both endpoints.
    report_timer = (retry_timer_t){.since_ms = millis(), .delay_ms = FIRST_REPORT_DELAY_MS, .pending = true};
    network_ready = true;
    request_sample();
}

static void mark_network_unready(void)
{
    network_ready = false;
    report_timer.pending = false;
    led_pulse_duration_ms = 0;
    request_sample();
}

static void init_zigbee_storage(void)
{
    ESP_ERROR_CHECK(nvs_flash_init_partition(ZIGBEE_STORAGE));

    nvs_handle_t settings;
    ESP_ERROR_CHECK(nvs_open("water_gauge", NVS_READWRITE, &settings));
    uint8_t migrated;
    esp_err_t err = nvs_get_u8(settings, MIGRATION_KEY, &migrated);
    if (err == ESP_OK) {
        nvs_close(settings);
        return;
    }
    if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_ERROR_CHECK(err);
    }

    const esp_zigbee_nvram_mig_config_t config = {
        .source_partition_name = "zb_legacy",
        .destination_partition_name = ZIGBEE_STORAGE,
    };
    err = esp_zigbee_nvram_migrate(&config);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Migrated legacy Zigbee storage");
    } else {
        ESP_LOGW(TAG, "Legacy Zigbee network unavailable: %s", esp_err_to_name(err));
    }

    // Keep the marker outside Zigbee storage so a BOOT reset cannot restore the old pairing.
    ESP_ERROR_CHECK(nvs_set_u8(settings, MIGRATION_KEY, 1));
    ESP_ERROR_CHECK(nvs_commit(settings));
    nvs_close(settings);
}

static void send_snapshot(void)
{
    sensor_report_all();
    report_timer = (retry_timer_t){.since_ms = millis(), .delay_ms = REPORT_INTERVAL_MS, .pending = true};
}

// Return the time until the next button or LED update is due.
static uint32_t sample_user_interface(bool raw_pressed, uint32_t now)
{
    boot_action_t action = boot_button_sample(&boot_button, raw_pressed, now);
    if (action == BOOT_RESET_ZIGBEE) {
        ESP_LOGI(TAG, "BOOT: resetting Zigbee network");
        led_set(false);
        // Clears only zb_storage and restarts. The migration marker stays intact.
        // The button is already released and debounced, so GPIO9 is high at reboot.
        esp_zigbee_factory_reset();
    }

    bool joined = network_ready && ezb_bdb_dev_joined();
    bool blink_join = join_indicator_active(&join_indicator, joined, now);
    if (action == BOOT_REPORT) {
        if (joined) {
            ESP_LOGI(TAG, "BOOT: sending both contacts and battery");
            sensor_update_battery();
            last_battery_sample_ms = millis();
            send_snapshot();
            // Separate the flash from any light already showing when BOOT was pressed.
            now = millis();
            led_pulse_since_ms = now;
            led_pulse_delay_ms = REPORT_LED_DELAY_MS;
            led_pulse_duration_ms = REPORT_LED_MS;
        } else {
            ESP_LOGI(TAG, "BOOT: not joined; automatic commissioning continues");
        }
    }

    uint32_t pulse_elapsed_ms = now - led_pulse_since_ms;
    if (pulse_elapsed_ms >= led_pulse_delay_ms + led_pulse_duration_ms) {
        led_pulse_duration_ms = 0;
    }
    uint32_t next_ms = UINT32_MAX;
    if (boot_button.raw_pressed != boot_button.pressed) {
        next_ms = UI_SAMPLE_MS;
    }
    if (boot_button_reset_armed(&boot_button, now)) {
        // Fast blink confirms that releasing BOOT will reset the network.
        led_set((now / RESET_BLINK_MS) % 2U == 0U);
        return MIN(next_ms, RESET_BLINK_MS - now % RESET_BLINK_MS);
    }
    if (boot_button.pressed && boot_button.raw_pressed) {
        next_ms = BOOT_LONG_PRESS_MS - (now - boot_button.pressed_since_ms);
    }
    if (!joined) {
        if (!blink_join) {
            led_set(false);
            return next_ms;
        }
        uint32_t elapsed = now - join_indicator.since_ms;
        led_set((elapsed / JOIN_BLINK_MS) % 2U == 0U);
        return MIN(next_ms, JOIN_BLINK_MS - elapsed % JOIN_BLINK_MS);
    }
    bool pulse_on = led_pulse_duration_ms > 0 && pulse_elapsed_ms >= led_pulse_delay_ms;
    led_set(pulse_on);
    if (led_pulse_duration_ms > 0) {
        uint32_t edge_ms = led_pulse_delay_ms + (pulse_on ? led_pulse_duration_ms : 0);
        next_ms = MIN(next_ms, edge_ms - pulse_elapsed_ms);
    }
    return next_ms;
}

static void schedule_commission_retry(ezb_bdb_comm_mode_mask_t action)
{
    if (join_retry.pending && retry_mode == action) {
        return;
    }
    retry_mode = action;
    retry_schedule(&join_retry, millis(), JOIN_RETRY_FIRST_MS, JOIN_RETRY_MAX_MS);
    ESP_LOGI(TAG, "Next Zigbee attempt in %u s", (unsigned)(join_retry.delay_ms / 1000U));
    request_sample();
}

static void commission(ezb_bdb_comm_mode_mask_t action)
{
    join_retry.pending = false;
    ezb_err_t err = ezb_bdb_start_top_level_commissioning(action);
    if (err != EZB_ERR_NONE) {
        ESP_LOGW(TAG, "Commissioning failed: 0x%x, retrying", (unsigned)err);
        schedule_commission_retry(action);
    }
}

static void join_scan_result(ezb_nwk_active_scan_result_t *result, void *ctx)
{
    if (result) {
        ++join_scan_beacons;
        ESP_LOGI(TAG, "Zigbee beacon: channel=%u PAN=0x%04x addr=0x%04x RSSI=%d LQI=%u permit_join=%u enddev_capacity=%u profile=%u version=%u",
                 (unsigned)result->channel_number, (unsigned)result->panid,
                 (unsigned)result->shortaddr, (int)result->rssi, (unsigned)result->lqa,
                 (unsigned)result->permit_join, (unsigned)result->enddev_capacity,
                 (unsigned)result->stack_profile, (unsigned)result->protocol_version);
        return;
    }
    ESP_LOGI(TAG, "Zigbee diagnostic scan finished: %u beacon(s)", join_scan_beacons);
    join_scan_running = false;
    request_sample();
}

static void start_join_scan(void)
{
    // Scan only once after NO_NETWORK. Keep the steering retry pending until the
    // scan completes, so a diagnostic scan and BDB steering never compete.
    static const ezb_nwk_scan_req_t req = {
        .scan_type = EZB_NWK_SCAN_TYPE_ACTIVE,
        .scan_duration = JOIN_SCAN_DURATION,
        .scan_channels = EZB_RADIO_2P4GHZ_ALL_CHANNEL_MASK,
        .active_scan_cb = join_scan_result,
    };
    join_scan_requested = false;
    join_scan_attempted = true;
    join_scan_beacons = 0;
    join_scan_started_ms = millis();
    join_scan_running = true;
    ESP_LOGI(TAG, "Zigbee diagnostic scan: channels 11-26");
    ezb_err_t err = ezb_nwk_scan(&req);
    if (err != EZB_ERR_NONE) {
        join_scan_running = false;
        ESP_LOGW(TAG, "Zigbee diagnostic scan could not start: 0x%x", (unsigned)err);
    }
}

static uint32_t sample_device(void)
{
    bool lower_closed = sample_input(CLOSURE_PIN_1);
    bool upper_closed = sample_input(CLOSURE_PIN_2);
    uint32_t now = millis();
    sensor_update_contacts(lower_closed, upper_closed, now);
    if (now - last_battery_sample_ms >= BATTERY_INTERVAL_MS) {
        last_battery_sample_ms = now;
        sensor_update_battery();
    }
    if (join_scan_running && now - join_scan_started_ms >= JOIN_SCAN_TIMEOUT_MS) {
        ESP_LOGW(TAG, "Zigbee diagnostic scan timed out, resuming commissioning");
        join_scan_running = false;
    }
    if (retry_remaining_ms(&join_retry, now) == 0 && !join_scan_running) {
        if (join_scan_requested && retry_mode == EZB_BDB_MODE_NETWORK_STEERING) {
            start_join_scan();
        }
        if (!join_scan_running) {
            commission(retry_mode);
        }
    }
    bool raw_pressed = sample_input(BOOT_GPIO);
    uint32_t next_ms = sample_user_interface(raw_pressed, millis());
    now = millis();
    if (retry_remaining_ms(&report_timer, now) == 0) {
        if (ezb_bdb_dev_joined()) {
            send_snapshot();
            now = millis();
        } else {
            // Avoid a tight loop if the stack is recovering its parent.
            report_timer.since_ms = now;
            report_timer.delay_ms = FIRST_REPORT_DELAY_MS;
        }
    }
    uint32_t battery_elapsed_ms = now - last_battery_sample_ms;
    next_ms = MIN(next_ms, BATTERY_INTERVAL_MS - MIN(battery_elapsed_ms, BATTERY_INTERVAL_MS));
    uint32_t join_wait_ms = join_scan_running
        ? JOIN_SCAN_TIMEOUT_MS - MIN(now - join_scan_started_ms, JOIN_SCAN_TIMEOUT_MS)
        : retry_remaining_ms(&join_retry, now);
    next_ms = MIN(next_ms, join_wait_ms);
    next_ms = MIN(next_ms, retry_remaining_ms(&report_timer, now));
    next_ms = MIN(next_ms, sensor_retry_remaining_ms(now));
    if (contacts_sample_pending()) {
        next_ms = MIN(next_ms, CONTACT_SAMPLE_MS);
    }
    return next_ms;
}

static void sample_loop(void *unused)
{
    TickType_t wait_ticks = portMAX_DELAY;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, wait_ticks);
        // The lock also serializes attributes and timers with the Zigbee callbacks.
        ESP_ERROR_CHECK(esp_zigbee_lock_acquire(portMAX_DELAY) ? ESP_OK : ESP_FAIL);
        uint32_t next_ms = sample_device();
        bool restart = parent_lost && !boot_button.raw_pressed && !boot_button.pressed;
        esp_zigbee_lock_release();
        if (restart) {
            // Restart BDB initialization with the saved network, without issuing
            // a leave or resetting the bindings. GPIO9 must be released first.
            ESP_LOGW(TAG, "Zigbee parent lost, restarting to restore the saved network");
            esp_restart();
        }
        wait_ticks = MAX(1U, pdMS_TO_TICKS(next_ms));
    }
}

static bool zigbee_signal_handler(const ezb_app_signal_t *signal)
{
    ezb_app_signal_type_t type = ezb_app_signal_get_type(signal);
    switch (type) {
    case EZB_ZDO_SIGNAL_SKIP_STARTUP:
        commission(EZB_BDB_MODE_INITIALIZATION);
        break;
    case EZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case EZB_BDB_SIGNAL_DEVICE_REBOOT: {
        const ezb_bdb_signal_simple_params_t *params = ezb_app_signal_get_params(signal);
        if (params->status != EZB_BDB_STATUS_SUCCESS) {
            mark_network_unready();
            ESP_LOGW(TAG, "Startup failed: 0x%x, retrying", params->status);
            schedule_commission_retry(EZB_BDB_MODE_INITIALIZATION);
        } else if (ezb_bdb_is_factory_new()) {
            mark_network_unready();
            ESP_LOGI(TAG, "Looking for a Zigbee network");
            commission(EZB_BDB_MODE_NETWORK_STEERING);
        } else {
            ESP_LOGI(TAG, "Restored Zigbee network");
            mark_network_ready();
        }
        break;
    }
    case EZB_BDB_SIGNAL_STEERING: {
        const ezb_bdb_signal_simple_params_t *params = ezb_app_signal_get_params(signal);
        if (params->status == EZB_BDB_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "Joined Zigbee network on channel %u", ezb_nwk_get_current_channel());
            mark_network_ready();
        } else {
            mark_network_unready();
            ESP_LOGW(TAG, "Join failed: 0x%x, retrying", params->status);
            if (params->status == EZB_BDB_STATUS_NO_NETWORK && !join_scan_attempted) {
                join_scan_requested = true;
            }
            schedule_commission_retry(EZB_BDB_MODE_NETWORK_STEERING);
        }
        break;
    }
    case EZB_ZDO_SIGNAL_PARENT_LOST:
        // This signal requires the full end-device timeout, not a single lost poll.
        parent_lost = true;
        mark_network_unready();
        break;
    case EZB_ZDO_SIGNAL_LEAVE:
        parent_lost = false;
        mark_network_unready();
        break;
    default:
        ESP_LOGD(TAG, "%s", ezb_app_signal_to_string(type));
        break;
    }
    return false;
}

static void zigbee_task(void *arg)
{
    init_user_interface();
    init_zigbee_storage();

    const esp_zigbee_config_t config = {
        .device_config = {
            .device_type = EZB_NWK_DEVICE_TYPE_END_DEVICE,
            .zed_config = {.ed_timeout = EZB_NWK_ED_TIMEOUT_64MIN, .keep_alive = 3000},
        },
        .platform_config = {
            .storage_partition_name = ZIGBEE_STORAGE,
            .radio_config.radio_mode = ESP_ZIGBEE_RADIO_MODE_NATIVE,
        },
    };
    ESP_ERROR_CHECK(esp_zigbee_init(&config));
    ezb_nwk_set_rx_on_when_idle(false);
    sensor_endpoints_register();
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_app_signal_add_handler(zigbee_signal_handler)));
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_bdb_set_primary_channel_set(EZB_RADIO_2P4GHZ_ALL_CHANNEL_MASK)));

    BaseType_t created = xTaskCreate(sample_loop, "gauge_sample", 4096, NULL, 4, &sample_task);
    ESP_ERROR_CHECK(created == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(gpio_install_isr_service(0));
    for (size_t i = 0; i < sizeof(input_pins) / sizeof(input_pins[0]); ++i) {
        gpio_num_t pin = input_pins[i];
        ESP_ERROR_CHECK(gpio_isr_handler_add(pin, input_changed, (void *)(intptr_t)pin));
    }
    ESP_ERROR_CHECK(esp_sleep_enable_gpio_wakeup());
    const esp_pm_config_t power = {
        .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz = 40,
        .light_sleep_enable = true,
    };
    ESP_ERROR_CHECK(esp_pm_configure(&power));

    ESP_ERROR_CHECK(esp_zigbee_start(false));
    last_battery_sample_ms = millis();
    request_sample();
    ESP_ERROR_CHECK(esp_zigbee_launch_mainloop());
    for (size_t i = 0; i < sizeof(input_pins) / sizeof(input_pins[0]); ++i) {
        gpio_num_t pin = input_pins[i];
        ESP_ERROR_CHECK(gpio_isr_handler_remove(pin));
        if (wake_levels[pin] != GPIO_INTR_DISABLE) {
            ESP_ERROR_CHECK(gpio_wakeup_disable(pin));
            wake_levels[pin] = GPIO_INTR_DISABLE;
        }
    }
    gpio_uninstall_isr_service();
    vTaskDelete(sample_task);
    vTaskDelete(NULL);
}

void zigbee_start(void)
{
    BaseType_t created = xTaskCreate(zigbee_task, "Zigbee_main", 4096, NULL, 5, NULL);
    ESP_ERROR_CHECK(created == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
}
