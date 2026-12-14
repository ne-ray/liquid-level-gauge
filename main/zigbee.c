#include "zigbee.h"

#include "battery.h"
#include "boot_button.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "esp_zigbee_core.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "level_gauge.h"
#include "nvs.h"
#include "zcl/esp_zigbee_zcl_power_config.h"
#include "zcl_utility.h"

#ifndef ZB_ED_ROLE
#error Select Zigbee End Device in menuconfig
#endif

#define SENSOR_ENDPOINT 10
#define GAUGE_CLUSTER 0xFC6A
#define ATTR_WATER_LEVEL 0x0000
#define ATTR_ALARM_CONTACTS 0x0001
#define ATTR_BATTERY_MV 0x0002
#define BATTERY_INTERVAL_MS (CONFIG_BATTERY_SAMPLE_INTERVAL_S * 1000U)
#define SERVER ESP_ZB_ZCL_CLUSTER_SERVER_ROLE
#define MODE_KEY "alarm_contacts"
#define RETRY_MS 5000
#define BOOT_GPIO CONFIG_BUTTON_ZIGBEE_CONNECT_PIN
#define STATUS_LED_GPIO CONFIG_LED_GPIO
#define UI_SAMPLE_MS 25U
#define JOIN_BLINK_MS 500U
#define RESET_BLINK_MS 100U
#define JOIN_LED_MS 2000U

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

// Only the Zigbee task accesses these values.
static nvs_handle_t settings;
static uint8_t mode = ALARM_CLOSED_OPEN;
static uint8_t level;
static uint16_t battery_mv;
static uint8_t battery_decivolts;
static boot_button_t boot_button;
static bool network_ready;
static bool join_led_active;
static uint32_t join_led_since_ms;

static uint32_t millis(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void led_set(bool on)
{
    // XIAO ESP32-C6 user LED is active-low.
    gpio_set_level(STATUS_LED_GPIO, on ? 0 : 1);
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
    led_set(false);
}

static void mark_network_ready(void)
{
    if (!network_ready) {
        join_led_since_ms = millis();
        join_led_active = true;
    }
    network_ready = true;
}

static void mark_network_unready(void)
{
    network_ready = false;
    join_led_active = false;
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

static int check_attribute(uint16_t attr_id, uint8_t endpoint, uint8_t *value)
{
    if (attr_id == ATTR_ALARM_CONTACTS && (!value || !valid_mode(*value))) {
        return ESP_FAIL;
    }
    return ESP_OK;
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
        esp_zb_zcl_set_attribute_val(SENSOR_ENDPOINT, GAUGE_CLUSTER, SERVER,
                                     ATTR_ALARM_CONTACTS, &mode, false);
    }
}

static void on_attribute_write(uint8_t endpoint, uint16_t attr_id, uint8_t *value, uint16_t manuf_code)
{
    if (endpoint == SENSOR_ENDPOINT && attr_id == ATTR_ALARM_CONTACTS && value && valid_mode(*value)) {
        esp_zb_scheduler_alarm(apply_contact_mode, *value, 1);
    }
}

static bool update_attribute(uint16_t cluster, uint16_t attr, void *value)
{
    esp_zb_zcl_status_t status = esp_zb_zcl_set_attribute_val(SENSOR_ENDPOINT, cluster, SERVER, attr, value, false);
    if (status != ESP_ZB_ZCL_STATUS_SUCCESS) {
        ESP_LOGE(TAG, "Failed to update Zigbee attribute 0x%04x/0x%04x: 0x%x", cluster, attr, status);
        return false;
    }
    return true;
}

static void refresh_contacts(void)
{
    uint8_t next = sample_water_level(mode);
    if (next != level && update_attribute(GAUGE_CLUSTER, ATTR_WATER_LEVEL, &next)) {
        level = next;
        ESP_LOGI(TAG, "Water level: %s", level_names[level]);
    }
}

static void sample_contacts(uint8_t unused)
{
    refresh_contacts();
    esp_zb_scheduler_alarm(sample_contacts, 0, CONTACT_SAMPLE_MS);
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
        update_attribute(ESP_ZB_ZCL_CLUSTER_ID_POWER_CONFIG, ESP_ZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID, &decivolts)) {
        battery_decivolts = decivolts;
    }
}

static void sample_battery(uint8_t unused)
{
    refresh_battery();
    esp_zb_scheduler_alarm(sample_battery, 0, BATTERY_INTERVAL_MS);
}

static void report_attribute(uint16_t cluster, uint16_t attr)
{
    esp_zb_zcl_report_attr_cmd_t report = {
        .zcl_basic_cmd.src_endpoint = SENSOR_ENDPOINT,
        .address_mode = ESP_ZB_APS_ADDR_MODE_DST_ADDR_ENDP_NOT_PRESENT,
        .clusterID = cluster,
        .attributeID = attr,
        .direction = ESP_ZB_ZCL_CMD_DIRECTION_TO_CLI,
    };
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_zb_zcl_report_attr_cmd_req(&report));
}

static void report_after_rejoin(void)
{
    report_attribute(GAUGE_CLUSTER, ATTR_WATER_LEVEL);
    report_attribute(GAUGE_CLUSTER, ATTR_BATTERY_MV);
    report_attribute(ESP_ZB_ZCL_CLUSTER_ID_POWER_CONFIG, ESP_ZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID);
}

// All Zigbee and sensor operations remain on the existing Zigbee task.
// A manual report does not restart or duplicate either periodic sample alarm.
static void sample_user_interface(uint8_t unused)
{
    uint32_t now = millis();
    boot_action_t action = boot_button_sample(&boot_button, gpio_get_level(BOOT_GPIO) == 0, now);
    if (action == BOOT_RESET_ZIGBEE) {
        ESP_LOGI(TAG, "BOOT: resetting Zigbee network");
        led_set(false);
        // Clears only zb_storage and restarts. The water_gauge NVS settings stay intact.
        // The button is already released and debounced, so GPIO9 is high at reboot.
        esp_zb_factory_reset();
        return;
    }

    bool joined = network_ready && esp_zb_bdb_dev_joined();
    if (action == BOOT_REPORT) {
        if (joined) {
            ESP_LOGI(TAG, "BOOT: sending fresh water level and battery voltage");
            refresh_contacts();
            refresh_battery();
            report_after_rejoin();
        } else {
            ESP_LOGI(TAG, "BOOT: not joined; automatic commissioning continues");
        }
    }

    if (join_led_active && now - join_led_since_ms >= JOIN_LED_MS) {
        join_led_active = false;
    }
    if (boot_button_reset_armed(&boot_button, now)) {
        // Fast blink confirms that releasing BOOT will reset the network.
        led_set((now / RESET_BLINK_MS) % 2U == 0U);
    } else if (!joined) {
        led_set((now / JOIN_BLINK_MS) % 2U == 0U);
    } else {
        led_set(join_led_active);
    }
    esp_zb_scheduler_alarm(sample_user_interface, 0, UI_SAMPLE_MS);
}

static void commission(uint8_t action)
{
    esp_err_t err = esp_zb_bdb_start_top_level_commissioning(action);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Commissioning failed: %s, retrying", esp_err_to_name(err));
        esp_zb_scheduler_alarm(commission, action, RETRY_MS);
    }
}

void esp_zb_app_signal_handler(esp_zb_app_signal_t *signal)
{
    esp_zb_app_signal_type_t type = *signal->p_app_signal;
    esp_err_t err = signal->esp_err_status;
    switch (type) {
    case ESP_ZB_ZDO_SIGNAL_SKIP_STARTUP:
        commission(ESP_ZB_BDB_MODE_INITIALIZATION);
        break;
    case ESP_ZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT:
        if (err != ESP_OK) {
            mark_network_unready();
            ESP_LOGW(TAG, "Startup failed: %s, retrying", esp_err_to_name(err));
            esp_zb_scheduler_alarm(commission, ESP_ZB_BDB_MODE_INITIALIZATION, RETRY_MS);
        } else if (esp_zb_bdb_is_factory_new()) {
            mark_network_unready();
            ESP_LOGI(TAG, "Looking for a Zigbee network");
            commission(ESP_ZB_BDB_MODE_NETWORK_STEERING);
        } else {
            ESP_LOGI(TAG, "Restored Zigbee network");
            mark_network_ready();
            report_after_rejoin();
        }
        break;
    case ESP_ZB_BDB_SIGNAL_STEERING:
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Joined Zigbee network on channel %u", esp_zb_get_current_channel());
            mark_network_ready();
        } else {
            mark_network_unready();
            ESP_LOGW(TAG, "Join failed: %s, retrying", esp_err_to_name(err));
            esp_zb_scheduler_alarm(commission, ESP_ZB_BDB_MODE_NETWORK_STEERING, RETRY_MS);
        }
        break;
    case ESP_ZB_BDB_SIGNAL_TC_REJOIN_DONE:
        if (err == ESP_OK) {
            mark_network_ready();
            report_after_rejoin();
        }
        break;
    default:
        ESP_LOGD(TAG, "%s: %s", esp_zb_zdo_signal_to_string(type), esp_err_to_name(err));
        break;
    }
}

static esp_zb_attribute_list_t *gauge_cluster(void)
{
    static uint8_t contact_attr;
    contact_attr = mode;
    esp_zb_attribute_list_t *attrs = esp_zb_zcl_attr_list_create(GAUGE_CLUSTER);
    ESP_ERROR_CHECK(esp_zb_custom_cluster_add_custom_attr(
        attrs, ATTR_WATER_LEVEL, ESP_ZB_ZCL_ATTR_TYPE_8BIT_ENUM,
        ESP_ZB_ZCL_ATTR_ACCESS_READ_ONLY | ESP_ZB_ZCL_ATTR_ACCESS_REPORTING, &level));
    ESP_ERROR_CHECK(esp_zb_custom_cluster_add_custom_attr(
        attrs, ATTR_ALARM_CONTACTS, ESP_ZB_ZCL_ATTR_TYPE_8BIT_ENUM,
        ESP_ZB_ZCL_ATTR_ACCESS_READ_WRITE, &contact_attr));
    ESP_ERROR_CHECK(esp_zb_custom_cluster_add_custom_attr(
        attrs, ATTR_BATTERY_MV, ESP_ZB_ZCL_ATTR_TYPE_U16,
        ESP_ZB_ZCL_ATTR_ACCESS_READ_ONLY | ESP_ZB_ZCL_ATTR_ACCESS_REPORTING, &battery_mv));
    return attrs;
}

static esp_zb_attribute_list_t *power_cluster(void)
{
    // Expose the standard BatteryVoltage to other coordinators as well.
    esp_zb_attribute_list_t *attrs = esp_zb_zcl_attr_list_create(ESP_ZB_ZCL_CLUSTER_ID_POWER_CONFIG);
    ESP_ERROR_CHECK(esp_zb_cluster_add_attr(
        attrs, ESP_ZB_ZCL_CLUSTER_ID_POWER_CONFIG, ESP_ZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID,
        ESP_ZB_ZCL_ATTR_TYPE_U8, ESP_ZB_ZCL_ATTR_ACCESS_READ_ONLY | ESP_ZB_ZCL_ATTR_ACCESS_REPORTING,
        &battery_decivolts));
    return attrs;
}

static void register_sensor(void)
{
    esp_zb_basic_cluster_cfg_t basic = {
        .zcl_version = ESP_ZB_ZCL_BASIC_ZCL_VERSION_DEFAULT_VALUE,
        .power_source = ESP_ZB_ZCL_BASIC_POWER_SOURCE_BATTERY,
    };
    esp_zb_identify_cluster_cfg_t identify = {0};
    esp_zb_cluster_list_t *clusters = esp_zb_zcl_cluster_list_create();
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_basic_cluster(clusters, esp_zb_basic_cluster_create(&basic), SERVER));
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_power_config_cluster(clusters, power_cluster(), SERVER));
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_identify_cluster(clusters, esp_zb_identify_cluster_create(&identify), SERVER));
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_custom_cluster(clusters, gauge_cluster(), SERVER));

    esp_zb_ep_list_t *endpoints = esp_zb_ep_list_create();
    esp_zb_endpoint_config_t sensor = {
        .endpoint = SENSOR_ENDPOINT,
        .app_profile_id = ESP_ZB_AF_HA_PROFILE_ID,
        .app_device_id = ESP_ZB_HA_SIMPLE_SENSOR_DEVICE_ID,
        .app_device_version = 2,
    };
    ESP_ERROR_CHECK(esp_zb_ep_list_add_ep(endpoints, clusters, sensor));
    zcl_basic_manufacturer_info_t info = {
        .manufacturer_name = "\x05" "NeRay",
        .model_identifier = "\x0c" "NeRay-LLG-C6",
    };
    ESP_ERROR_CHECK(esp_zcl_utility_add_ep_basic_manufacturer_info(endpoints, SENSOR_ENDPOINT, &info));
    ESP_ERROR_CHECK(esp_zb_device_register(endpoints));
    esp_zb_zcl_custom_cluster_handlers_t handlers = {
        .cluster_id = GAUGE_CLUSTER,
        .cluster_role = SERVER,
        .check_value_cb = check_attribute,
        .write_attr_cb = on_attribute_write,
    };
    ESP_ERROR_CHECK(esp_zb_zcl_custom_cluster_handlers_update(handlers));
}

static void zigbee_task(void *arg)
{
    init_user_interface();
    load_settings();
    level = sample_water_level(mode);
    ESP_LOGI(TAG, "Water level: %s, alarm contact mode %u", level_names[level], mode);
    battery_mv = battery_read_mv();
    battery_decivolts = battery_zcl_voltage(battery_mv);
    log_battery();

    esp_zb_cfg_t config = {
        .esp_zb_role = ESP_ZB_DEVICE_TYPE_ED,
        .nwk_cfg.zed_cfg = {.ed_timeout = ESP_ZB_ED_AGING_TIMEOUT_64MIN, .keep_alive = 3000},
    };
    esp_zb_init(&config);
    register_sensor();
    ESP_ERROR_CHECK(esp_zb_set_primary_network_channel_set(ESP_ZB_TRANSCEIVER_ALL_CHANNELS_MASK));
    ESP_ERROR_CHECK(esp_zb_start(false));
    esp_zb_scheduler_alarm(sample_contacts, 0, CONTACT_SAMPLE_MS);
    esp_zb_scheduler_alarm(sample_battery, 0, BATTERY_INTERVAL_MS);
    esp_zb_scheduler_alarm(sample_user_interface, 0, UI_SAMPLE_MS);
    esp_zb_stack_main_loop();
}

void zigbee_start(void)
{
    esp_zb_platform_config_t platform = {
        .radio_config.radio_mode = ZB_RADIO_MODE_NATIVE,
        .host_config.host_connection_mode = ZB_HOST_CONNECTION_MODE_NONE,
    };
    ESP_ERROR_CHECK(esp_zb_platform_config(&platform));
    BaseType_t created = xTaskCreate(zigbee_task, "Zigbee_main", 4096, NULL, 5, NULL);
    ESP_ERROR_CHECK(created == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
}
