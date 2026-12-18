#include "zigbee.h"

#include "battery.h"
#include "boot_button.h"
#include "sleep_schedule.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "esp_zigbee.h"
#include "ezbee/platform/radio.h"
#include "ezbee/zcl/cluster/basic_desc.h"
#include "ezbee/zcl/cluster/custom.h"
#include "ezbee/zcl/cluster/identify_desc.h"
#include "ezbee/zcl/cluster/power_config_desc.h"
#include "ezbee/zcl/cluster/power_config.h"
#include "ezbee/zha.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "level_gauge.h"
#include "nvs_flash.h"
#include <sys/param.h>

#if !CONFIG_ZB_ZED
#error Select Zigbee End Device in menuconfig
#endif

#define SENSOR_ENDPOINT 10
#define GAUGE_CLUSTER 0xFC6A
#define ATTR_WATER_LEVEL 0x0000
#define ATTR_ALARM_CONTACTS 0x0001
#define ATTR_BATTERY_MV 0x0002
#define BATTERY_INTERVAL_MS (CONFIG_BATTERY_SAMPLE_INTERVAL_S * 1000U)
#define SERVER EZB_ZCL_CLUSTER_SERVER
#define ZIGBEE_STORAGE "zb_storage"
#define MIGRATION_KEY "zb_migrated"
#define MODE_KEY "alarm_contacts"
#define BOOT_GPIO CONFIG_BUTTON_ZIGBEE_CONNECT_PIN
#define STATUS_LED_GPIO CONFIG_LED_GPIO
#define UI_SAMPLE_MS 25U
#define JOIN_BLINK_MS 500U
#define RESET_BLINK_MS 100U
#define JOIN_LED_MS 2000U
#define REPORT_LED_DELAY_MS 100U
#define REPORT_LED_MS 200U

_Static_assert(BOOT_GPIO != STATUS_LED_GPIO &&
               BOOT_GPIO != CONFIG_CLOSURE_PIN_1 && BOOT_GPIO != CONFIG_CLOSURE_PIN_2 &&
               BOOT_GPIO != CONFIG_BATTERY_ADC_GPIO &&
               STATUS_LED_GPIO != CONFIG_CLOSURE_PIN_1 && STATUS_LED_GPIO != CONFIG_CLOSURE_PIN_2 &&
               STATUS_LED_GPIO != CONFIG_BATTERY_ADC_GPIO,
               "BOOT, LED, float switches and battery ADC require separate GPIOs");

static const char *TAG = "water_gauge";
static const char *const level_names[] = {
    [WATER_LOW] = "low", [WATER_NORMAL] = "normal",
    [WATER_HIGH] = "high", [WATER_FAULT] = "fault",
};

// After startup, shared state is accessed under the Zigbee stack lock.
static nvs_handle_t settings;
static uint8_t mode = ALARM_CLOSED_OPEN;
static uint8_t level;
static uint16_t battery_mv;
static uint8_t battery_decivolts;
static boot_button_t boot_button;
static TaskHandle_t sample_task;
static uint32_t last_battery_sample_ms;
static ezb_bdb_comm_mode_mask_t retry_mode;
static retry_timer_t join_retry;
static retry_timer_t level_retry;
static uint8_t retry_level;
static join_indicator_t join_indicator;
static bool mode_write_pending;
static uint8_t requested_mode;
static bool network_ready;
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
    if (!network_ready) {
        led_pulse_since_ms = millis();
        led_pulse_delay_ms = 0;
        led_pulse_duration_ms = JOIN_LED_MS;
    }
    network_ready = true;
    request_sample();
}

static void mark_network_unready(void)
{
    network_ready = false;
    led_pulse_duration_ms = 0;
    request_sample();
}

static bool valid_mode(uint8_t value)
{
    return value >= ALARM_CLOSED_OPEN && value <= ALARM_OPEN_OPEN;
}

static void load_settings(void)
{
    ESP_ERROR_CHECK(nvs_open("water_gauge", NVS_READWRITE, &settings));
    uint8_t saved;
    esp_err_t err = nvs_get_u8(settings, MODE_KEY, &saved);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return;
    }
    ESP_ERROR_CHECK(err);
    if (valid_mode(saved)) {
        mode = saved;
    } else {
        ESP_LOGW(TAG, "Invalid stored contact mode %u, using default", saved);
    }
}

static void init_zigbee_storage(void)
{
    ESP_ERROR_CHECK(nvs_flash_init_partition(ZIGBEE_STORAGE));

    uint8_t migrated;
    esp_err_t err = nvs_get_u8(settings, MIGRATION_KEY, &migrated);
    if (err == ESP_OK) {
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
}

static ezb_zcl_status_t check_attribute(uint16_t attr_id, uint8_t endpoint, void *value)
{
    if (endpoint == SENSOR_ENDPOINT && attr_id == ATTR_ALARM_CONTACTS &&
        (!value || !valid_mode(*(const uint8_t *)value))) {
        return EZB_ZCL_STATUS_INVALID_VALUE;
    }
    return EZB_ZCL_STATUS_SUCCESS;
}

static bool update_attribute(uint16_t cluster, uint16_t attr, void *value)
{
    ezb_zcl_status_t status = ezb_zcl_set_attr_value(SENSOR_ENDPOINT, cluster, SERVER, attr,
                                                     EZB_ZCL_STD_MANUF_CODE, value, false);
    if (status != EZB_ZCL_STATUS_SUCCESS) {
        ESP_LOGE(TAG, "Failed to update Zigbee attribute 0x%04x/0x%04x: 0x%x", cluster, attr, status);
        return false;
    }
    return true;
}

// Called after the ZCL write has completed. Water level changes never go to flash.
static void apply_contact_mode(uint8_t requested)
{
    if (requested == mode) {
        return;
    }

    esp_err_t err = nvs_set_u8(settings, MODE_KEY, requested);
    if (err == ESP_OK) {
        err = nvs_commit(settings);
    }
    if (err == ESP_OK) {
        mode = requested;
        ESP_LOGI(TAG, "Saved alarm contact mode %u", mode);
    } else {
        ESP_LOGE(TAG, "Cannot apply contact mode %u: %s", requested, esp_err_to_name(err));
        update_attribute(GAUGE_CLUSTER, ATTR_ALARM_CONTACTS, &mode);
        mode_write_pending = false;
    }
}

static void on_attribute_write(uint8_t endpoint, uint16_t attr_id, void *value, uint16_t manuf_code)
{
    if (endpoint == SENSOR_ENDPOINT && attr_id == ATTR_ALARM_CONTACTS &&
        manuf_code == EZB_ZCL_STD_MANUF_CODE && value && valid_mode(*(const uint8_t *)value)) {
        requested_mode = *(const uint8_t *)value;
        mode_write_pending = true;
        request_sample();
    }
}

static void refresh_contacts(bool lower_closed, bool upper_closed)
{
    uint8_t next = sample_water_level(mode, lower_closed, upper_closed);
    // Never hold a new alarm behind a failed write of an older level.
    if (level_retry.pending && next != retry_level) {
        level_retry = (retry_timer_t){0};
    }
    if (next == level || (level_retry.pending && retry_remaining_ms(&level_retry, millis()) > 0)) {
        return;
    }
    if (update_attribute(GAUGE_CLUSTER, ATTR_WATER_LEVEL, &next)) {
        level_retry = (retry_timer_t){0};
        level = next;
        ESP_LOGI(TAG, "Water level: %s", level_names[level]);
    } else {
        retry_level = next;
        retry_schedule(&level_retry, millis(), LEVEL_RETRY_FIRST_MS, LEVEL_RETRY_MAX_MS);
    }
}

static void log_battery(void)
{
    if (battery_mv == BATTERY_MV_UNKNOWN) {
        ESP_LOGW(TAG, "Battery voltage unavailable");
    } else {
        ESP_LOGI(TAG, "Battery voltage: %u mV", battery_mv);
    }
}

static void refresh_battery(void)
{
    uint16_t mv = battery_read_mv();
    uint8_t decivolts = battery_zcl_voltage(mv);
    if (mv != battery_mv && update_attribute(GAUGE_CLUSTER, ATTR_BATTERY_MV, &mv)) {
        battery_mv = mv;
        log_battery();
    }
    if (decivolts != battery_decivolts &&
        update_attribute(EZB_ZCL_CLUSTER_ID_POWER_CONFIG, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID, &decivolts)) {
        battery_decivolts = decivolts;
    }
}

static void report_attribute(uint16_t cluster, uint16_t attr)
{
    const ezb_zcl_report_attr_cmd_t report = {
        .cmd_ctrl = {
            .src_ep = SENSOR_ENDPOINT,
            .dst_addr.addr_mode = EZB_ADDR_MODE_NONE,
            .cluster_id = cluster,
            .fc.direction = EZB_ZCL_CMD_DIRECTION_TO_CLI,
        },
        .payload.attr_id = attr,
    };
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_zigbee_err_to_esp(ezb_zcl_report_attr_cmd_req(&report)));
}

static void report_after_rejoin(void)
{
    report_attribute(GAUGE_CLUSTER, ATTR_WATER_LEVEL);
    report_attribute(GAUGE_CLUSTER, ATTR_BATTERY_MV);
    report_attribute(EZB_ZCL_CLUSTER_ID_POWER_CONFIG, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID);
}

// Return the time until the next button or LED update is due.
static uint32_t sample_user_interface(bool raw_pressed, uint32_t now)
{
    boot_action_t action = boot_button_sample(&boot_button, raw_pressed, now);
    if (action == BOOT_RESET_ZIGBEE) {
        ESP_LOGI(TAG, "BOOT: resetting Zigbee network");
        led_set(false);
        // Clears only zb_storage and restarts. The water_gauge NVS settings stay intact.
        // The button is already released and debounced, so GPIO9 is high at reboot.
        esp_zigbee_factory_reset();
    }

    bool joined = network_ready && ezb_bdb_dev_joined();
    bool blink_join = join_indicator_active(&join_indicator, joined, now);
    if (action == BOOT_REPORT) {
        if (joined) {
            ESP_LOGI(TAG, "BOOT: sending fresh water level and battery voltage");
            refresh_battery();
            report_after_rejoin();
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

static uint32_t sample_device(void)
{
    bool lower_closed = sample_input(CLOSURE_PIN_1);
    bool upper_closed = sample_input(CLOSURE_PIN_2);
    uint32_t now = millis();
    if (mode_write_pending) {
        mode_write_pending = false;
        apply_contact_mode(requested_mode);
    }
    refresh_contacts(lower_closed, upper_closed);
    if (now - last_battery_sample_ms >= BATTERY_INTERVAL_MS) {
        last_battery_sample_ms = now;
        refresh_battery();
    }
    if (retry_remaining_ms(&join_retry, now) == 0) {
        commission(retry_mode);
    }
    bool raw_pressed = sample_input(BOOT_GPIO);
    uint32_t next_ms = sample_user_interface(raw_pressed, millis());
    now = millis();
    uint32_t battery_elapsed_ms = now - last_battery_sample_ms;
    next_ms = MIN(next_ms, BATTERY_INTERVAL_MS - MIN(battery_elapsed_ms, BATTERY_INTERVAL_MS));
    next_ms = MIN(next_ms, retry_remaining_ms(&join_retry, now));
    next_ms = MIN(next_ms, retry_remaining_ms(&level_retry, now));
    if (water_level_sample_pending()) {
        next_ms = MIN(next_ms, CONTACT_SAMPLE_MS);
    }
    return next_ms;
}

static void sample_loop(void *unused)
{
    TickType_t wait_ticks = portMAX_DELAY;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, wait_ticks);
        // The lock also serializes settings and timers with the Zigbee callbacks.
        ESP_ERROR_CHECK(esp_zigbee_lock_acquire(portMAX_DELAY) ? ESP_OK : ESP_FAIL);
        uint32_t next_ms = sample_device();
        esp_zigbee_lock_release();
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
            report_after_rejoin();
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
            schedule_commission_retry(EZB_BDB_MODE_NETWORK_STEERING);
        }
        break;
    }
    case EZB_ZDO_SIGNAL_PARENT_LOST:
    case EZB_ZDO_SIGNAL_LEAVE:
        request_sample();
        break;
    default:
        ESP_LOGD(TAG, "%s", ezb_app_signal_to_string(type));
        break;
    }
    return false;
}

static ezb_zcl_cluster_desc_t gauge_cluster(void)
{
    // Keep the writable Zigbee value separate from the mode committed to NVS.
    static uint8_t contact_attr;
    contact_attr = mode;
    const ezb_zcl_custom_cluster_config_t config = {.cluster_id = GAUGE_CLUSTER};
    ezb_zcl_cluster_desc_t cluster = ezb_zcl_custom_create_cluster_desc(&config, SERVER);
    ESP_ERROR_CHECK(cluster ? ESP_OK : ESP_ERR_NO_MEM);

    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_zcl_custom_cluster_desc_add_attr(
        cluster, ATTR_WATER_LEVEL, EZB_ZCL_ATTR_TYPE_ENUM8,
        EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_REPORTING, &level)));
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_zcl_custom_cluster_desc_add_attr(
        cluster, ATTR_ALARM_CONTACTS, EZB_ZCL_ATTR_TYPE_ENUM8,
        EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_WRITE, &contact_attr)));
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_zcl_custom_cluster_desc_add_attr(
        cluster, ATTR_BATTERY_MV, EZB_ZCL_ATTR_TYPE_UINT16,
        EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_REPORTING, &battery_mv)));
    return cluster;
}

static void register_sensor(void)
{
    const ezb_zcl_basic_cluster_server_config_t config = {
        .zcl_version = EZB_ZCL_BASIC_ZCL_VERSION_DEFAULT_VALUE,
        .power_source = EZB_ZCL_BASIC_POWER_SOURCE_BATTERY,
    };
    ezb_zcl_cluster_desc_t basic = ezb_zcl_basic_create_cluster_desc(&config, SERVER);
    ezb_zcl_cluster_desc_t power = ezb_zcl_power_config_create_cluster_desc(NULL, SERVER);
    ezb_zcl_cluster_desc_t identify = ezb_zcl_identify_create_cluster_desc(NULL, SERVER);
    ESP_ERROR_CHECK(basic && power && identify ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_zcl_basic_cluster_desc_add_attr(
        basic, EZB_ZCL_ATTR_BASIC_MANUFACTURER_NAME_ID, "\x05" "NeRay")));
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_zcl_basic_cluster_desc_add_attr(
        basic, EZB_ZCL_ATTR_BASIC_MODEL_IDENTIFIER_ID, "\x0c" "NeRay-LLG-C6")));
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_zcl_power_config_cluster_desc_add_attr(
        power, EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID, &battery_decivolts)));

    const ezb_af_ep_config_t sensor = {
        .ep_id = SENSOR_ENDPOINT,
        .app_profile_id = EZB_AF_HA_PROFILE_ID,
        .app_device_id = EZB_ZHA_SIMPLE_SENSOR_DEVICE_ID,
        .app_device_version = 2,
    };
    ezb_af_ep_desc_t endpoint = ezb_af_create_endpoint_desc(&sensor);
    ezb_af_device_desc_t device = ezb_af_create_device_desc();
    ESP_ERROR_CHECK(endpoint && device ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_af_endpoint_add_cluster_desc(endpoint, basic)));
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_af_endpoint_add_cluster_desc(endpoint, power)));
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_af_endpoint_add_cluster_desc(endpoint, identify)));
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_af_endpoint_add_cluster_desc(endpoint, gauge_cluster())));

    static const ezb_zcl_custom_cluster_handlers_t handlers = {
        .cluster_id = GAUGE_CLUSTER,
        .cluster_role = SERVER,
        .check_value_cb = check_attribute,
        .write_attr_cb = on_attribute_write,
    };
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_zcl_custom_cluster_handlers_register(&handlers)));
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_af_device_add_endpoint_desc(device, endpoint)));
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_af_device_desc_register(device)));
}

static void zigbee_task(void *arg)
{
    init_user_interface();
    load_settings();
    init_zigbee_storage();
    level = sample_water_level(mode, lower_contact_closed(), upper_contact_closed());
    ESP_LOGI(TAG, "Water level: %s, alarm contact mode %u", level_names[level], mode);
    battery_mv = battery_read_mv();
    battery_decivolts = battery_zcl_voltage(battery_mv);
    log_battery();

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
    register_sensor();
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
