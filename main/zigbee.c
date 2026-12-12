#include "zigbee.h"

#include "esp_check.h"
#include "esp_zigbee_core.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "level_gauge.h"
#include "nvs.h"
#include "zcl_utility.h"

#ifndef ZB_ED_ROLE
#error Select Zigbee End Device in menuconfig
#endif

#define SENSOR_ENDPOINT 10
#define GAUGE_CLUSTER 0xFC6A
#define ATTR_WATER_LEVEL 0x0000
#define ATTR_ALARM_CONTACTS 0x0001
#define SERVER ESP_ZB_ZCL_CLUSTER_SERVER_ROLE
#define MODE_KEY "alarm_contacts"
#define RETRY_MS 5000

static const char *TAG = "water_gauge";
static const char *const level_names[] = {
    [WATER_LOW] = "low", [WATER_NORMAL] = "normal",
    [WATER_HIGH] = "high", [WATER_FAULT] = "fault",
};

// Only the Zigbee task accesses these values.
static nvs_handle_t settings;
static uint8_t mode = ALARM_CLOSED_OPEN;
static uint8_t level;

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

static void sample_contacts(uint8_t unused)
{
    uint8_t next = sample_water_level(mode);
    if (next != level) {
        // The stack reports this attribute to bound clients per Configure Reporting.
        esp_zb_zcl_status_t status = esp_zb_zcl_set_attribute_val(
            SENSOR_ENDPOINT, GAUGE_CLUSTER, SERVER,
            ATTR_WATER_LEVEL, &next, false);
        if (status == ESP_ZB_ZCL_STATUS_SUCCESS) {
            level = next;
            ESP_LOGI(TAG, "Water level: %s", level_names[level]);
        } else {
            ESP_LOGE(TAG, "Cannot update water level: 0x%x", status);
        }
    }
    esp_zb_scheduler_alarm(sample_contacts, 0, CONTACT_SAMPLE_MS);
}

static void report_after_rejoin(void)
{
    // A contact may have changed while the device was switched off.
    esp_zb_zcl_report_attr_cmd_t report = {
        .zcl_basic_cmd.src_endpoint = SENSOR_ENDPOINT,
        .address_mode = ESP_ZB_APS_ADDR_MODE_DST_ADDR_ENDP_NOT_PRESENT,
        .clusterID = GAUGE_CLUSTER,
        .attributeID = ATTR_WATER_LEVEL,
        .direction = ESP_ZB_ZCL_CMD_DIRECTION_TO_CLI,
    };
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_zb_zcl_report_attr_cmd_req(&report));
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
            ESP_LOGW(TAG, "Startup failed: %s, retrying", esp_err_to_name(err));
            esp_zb_scheduler_alarm(commission, ESP_ZB_BDB_MODE_INITIALIZATION, RETRY_MS);
        } else if (esp_zb_bdb_is_factory_new()) {
            ESP_LOGI(TAG, "Looking for a Zigbee network");
            commission(ESP_ZB_BDB_MODE_NETWORK_STEERING);
        } else {
            ESP_LOGI(TAG, "Restored Zigbee network");
            report_after_rejoin();
        }
        break;
    case ESP_ZB_BDB_SIGNAL_STEERING:
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Joined Zigbee network on channel %u", esp_zb_get_current_channel());
        } else {
            ESP_LOGW(TAG, "Join failed: %s, retrying", esp_err_to_name(err));
            esp_zb_scheduler_alarm(commission, ESP_ZB_BDB_MODE_NETWORK_STEERING, RETRY_MS);
        }
        break;
    case ESP_ZB_BDB_SIGNAL_TC_REJOIN_DONE:
        if (err == ESP_OK) {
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
    return attrs;
}

static void register_sensor(void)
{
    esp_zb_basic_cluster_cfg_t basic = {
        .zcl_version = ESP_ZB_ZCL_BASIC_ZCL_VERSION_DEFAULT_VALUE,
        .power_source = ESP_ZB_ZCL_BASIC_POWER_SOURCE_DC_SOURCE,
    };
    esp_zb_identify_cluster_cfg_t identify = {0};
    esp_zb_cluster_list_t *clusters = esp_zb_zcl_cluster_list_create();
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_basic_cluster(clusters, esp_zb_basic_cluster_create(&basic), SERVER));
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_identify_cluster(clusters, esp_zb_identify_cluster_create(&identify), SERVER));
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_custom_cluster(clusters, gauge_cluster(), SERVER));

    esp_zb_ep_list_t *endpoints = esp_zb_ep_list_create();
    esp_zb_endpoint_config_t sensor = {
        .endpoint = SENSOR_ENDPOINT,
        .app_profile_id = ESP_ZB_AF_HA_PROFILE_ID,
        .app_device_id = ESP_ZB_HA_SIMPLE_SENSOR_DEVICE_ID,
        .app_device_version = 1,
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
    load_settings();
    level = sample_water_level(mode);
    ESP_LOGI(TAG, "Water level: %s, alarm contact mode %u", level_names[level], mode);

    esp_zb_cfg_t config = {
        .esp_zb_role = ESP_ZB_DEVICE_TYPE_ED,
        .nwk_cfg.zed_cfg = {.ed_timeout = ESP_ZB_ED_AGING_TIMEOUT_64MIN, .keep_alive = 3000},
    };
    esp_zb_init(&config);
    register_sensor();
    ESP_ERROR_CHECK(esp_zb_set_primary_network_channel_set(ESP_ZB_TRANSCEIVER_ALL_CHANNELS_MASK));
    ESP_ERROR_CHECK(esp_zb_start(false));
    esp_zb_scheduler_alarm(sample_contacts, 0, CONTACT_SAMPLE_MS);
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
