#include "sensor_endpoints.h"

#include "battery.h"
#include "level_gauge.h"
#include "sleep_schedule.h"
#include "esp_check.h"
#include "esp_zigbee.h"
#include "ezbee/zcl/cluster/basic_desc.h"
#include "ezbee/zcl/cluster/binary_input_desc.h"
#include "ezbee/zcl/cluster/identify_desc.h"
#include "ezbee/zcl/cluster/power_config_desc.h"
#include "ezbee/zha.h"
#include <sys/param.h>

#define LOWER_EP 10
#define UPPER_EP 11
#define COORDINATOR_ADDR 0x0000
#define COORDINATOR_EP 1
#define SERVER EZB_ZCL_CLUSTER_SERVER
#define BINARY_INPUT EZB_ZCL_CLUSTER_ID_BINARY_INPUT
#define PRESENT_VALUE EZB_ZCL_ATTR_BINARY_INPUT_PRESENT_VALUE_ID
#define POWER_CONFIG EZB_ZCL_CLUSTER_ID_POWER_CONFIG
#define VOLTAGE EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID
#define PERCENTAGE EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_PERCENTAGE_REMAINING_ID
#define READ_REPORT (EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_REPORTING)

static const char *TAG = "water_gauge";

typedef struct {
    uint8_t ep;
    const char *description;
    contact_state_t published;
    retry_timer_t retry;
} contact_endpoint_t;

static contact_endpoint_t contacts[] = {
    {.ep = LOWER_EP, .description = "\x0b" "Lower float"},
    {.ep = UPPER_EP, .description = "\x0b" "Upper float"},
};

static uint16_t battery_mv;
static uint8_t battery_decivolts;
static uint8_t battery_percentage;

// On a noisy boot, ZCL Boolean has no "pending" value usable by Z2M. Decline
// reads containing PresentValue until debounced. Keep other requests intact.
static bool defer_unstable_read(const ezb_zcl_raw_frame_t *frame)
{
    const ezb_zcl_cmd_hdr_t *header = frame->header;
    if (header->cluster_id != BINARY_INPUT || header->cmd_id != EZB_ZCL_CMD_READ_ATTRIBUTES ||
        EZB_ZCL_CMD_FC_GET_FRAME_TYPE(header->fc) != EZB_ZCL_FRAME_TYPE_COMMON ||
        EZB_ZCL_CMD_FC_IS_TO_CLI_DIRECTION(header->fc) || EZB_ZCL_CMD_FC_IS_MANUF_SPEC(header->fc)) {
        return false;
    }
    for (size_t i = 0; i < 2; ++i) {
        if (header->dst_ep != contacts[i].ep || contacts[i].published.ready) {
            continue;
        }
        for (size_t offset = 0; offset + 1 < frame->payload_length; offset += 2) {
            uint16_t attr = frame->payload[offset] | (frame->payload[offset + 1] << 8);
            if (attr == PRESENT_VALUE) {
                const ezb_zcl_default_rsp_cmd_t response = {
                    .cmd_ctrl = {
                        .src_ep = header->dst_ep, .dst_ep = header->src_ep, .dst_addr = header->src_addr,
                        .cluster_id = BINARY_INPUT,
                        .fc = {.direction = EZB_ZCL_CMD_DIRECTION_TO_CLI, .dis_default_rsp = true},
                    },
                    .payload = {.tsn = header->tsn, .rsp_to_cmd = header->cmd_id, .status_code = EZB_ZCL_STATUS_FAIL},
                };
                ESP_ERROR_CHECK_WITHOUT_ABORT(esp_zigbee_err_to_esp(ezb_zcl_default_rsp_cmd_req(&response)));
                return true;
            }
        }
    }
    return false;
}

static bool update_attribute(uint8_t ep, uint16_t cluster, uint16_t attr, void *value)
{
    ezb_zcl_status_t status = ezb_zcl_set_attr_value(ep, cluster, SERVER, attr,
                                                     EZB_ZCL_STD_MANUF_CODE, value, false);
    if (status != EZB_ZCL_STATUS_SUCCESS) {
        ESP_LOGE(TAG, "Cannot update EP%u 0x%04x/0x%04x: 0x%x", ep, cluster, attr, status);
        return false;
    }
    return true;
}

static void report_attribute(uint8_t ep, uint16_t cluster, uint16_t attr)
{
    ezb_zcl_report_attr_cmd_t report = {
        .cmd_ctrl = {
            .src_ep = ep,
            .dst_addr.addr_mode = EZB_ADDR_MODE_NONE, // Use the binding for this endpoint and cluster.
            .cluster_id = cluster,
            .fc.direction = EZB_ZCL_CMD_DIRECTION_TO_CLI,
        },
        .payload.attr_id = attr,
    };
    ezb_err_t err = ezb_zcl_report_attr_cmd_req(&report);
    // SDK 2.1 maps a missing APS binding to EZB_ERR_FAIL. Only retry
    // synchronously rejected requests, never one already queued by APS.
    if (err == EZB_ERR_FAIL) {
        ezb_address_set_short(&report.cmd_ctrl.dst_addr, COORDINATOR_ADDR);
        report.cmd_ctrl.dst_ep = COORDINATOR_EP;
        err = ezb_zcl_report_attr_cmd_req(&report);
        if (err == EZB_ERR_NONE) {
            ESP_LOGI(TAG, "EP%u 0x%04x/0x%04x queued directly to coordinator EP%u",
                     ep, cluster, attr, COORDINATOR_EP);
        }
    }
    if (err != EZB_ERR_NONE) {
        ESP_LOGW(TAG, "Cannot report EP%u 0x%04x/0x%04x via %s: err=%d", ep, cluster, attr,
                 report.cmd_ctrl.dst_ep ? "coordinator" : "binding", err);
    }
}

void sensor_report_all(void)
{
    for (size_t i = 0; i < 2; ++i) {
        const contact_endpoint_t *input = &contacts[i];
        if (input->published.ready && !input->retry.pending) {
            report_attribute(input->ep, BINARY_INPUT, PRESENT_VALUE);
        }
    }
    // A failed local write will be retried at the next ADC sample. Do not
    // present the old attribute as a fresh reading in the meantime.
    if (battery_decivolts == battery_zcl_voltage(battery_mv)) {
        report_attribute(LOWER_EP, POWER_CONFIG, VOLTAGE);
    }
    if (battery_percentage == battery_zcl_percentage(battery_mv)) {
        report_attribute(LOWER_EP, POWER_CONFIG, PERCENTAGE);
    }
}

static void update_contact(contact_endpoint_t *input, contact_state_t state, uint32_t now)
{
    if (!state.ready) {
        return;
    }
    if (input->published.ready && state.closed == input->published.closed) {
        // The switch may have returned to its original state during a failed write.
        input->retry = (retry_timer_t){0};
        return;
    }
    if (input->retry.pending && retry_remaining_ms(&input->retry, now) > 0) {
        return;
    }

    if (!update_attribute(input->ep, BINARY_INPUT, PRESENT_VALUE, &state.closed)) {
        retry_schedule(&input->retry, now, CONTACT_RETRY_FIRST_MS, CONTACT_RETRY_MAX_MS);
        return;
    }
    input->retry = (retry_timer_t){0};
    input->published = state;
    // An unbound cluster cannot rely on automatic ZCL reporting. Report each
    // stable transition, including the first valid reading after a noisy boot.
    if (ezb_bdb_dev_joined()) {
        report_attribute(input->ep, BINARY_INPUT, PRESENT_VALUE);
    }
    ESP_LOGI(TAG, "Contact EP%u: %s", input->ep, state.closed ? "closed" : "open");
}

void sensor_update_contacts(bool lower_closed, bool upper_closed, uint32_t now)
{
    contact_state_t states[2];
    sample_contacts(lower_closed, upper_closed, states);
    for (size_t i = 0; i < 2; ++i) {
        update_contact(&contacts[i], states[i], now);
    }
}

uint32_t sensor_retry_remaining_ms(uint32_t now)
{
    return MIN(retry_remaining_ms(&contacts[0].retry, now), retry_remaining_ms(&contacts[1].retry, now));
}

static void log_battery(void)
{
    if (battery_mv == BATTERY_MV_UNKNOWN) {
        ESP_LOGW(TAG, "Battery voltage unavailable");
    } else {
        uint8_t estimate = battery_zcl_percentage(battery_mv);
        ESP_LOGI(TAG, "Battery voltage: %u mV, estimated charge: %u.%u%%", battery_mv,
                 estimate / 2, (estimate % 2) * 5);
    }
}

void sensor_update_battery(void)
{
    uint16_t mv = battery_read_mv();
    uint8_t decivolts = battery_zcl_voltage(mv);
    uint8_t percentage = battery_zcl_percentage(mv);
    if (decivolts != battery_decivolts && update_attribute(LOWER_EP, POWER_CONFIG, VOLTAGE, &decivolts)) {
        battery_decivolts = decivolts;
    }
    if (percentage != battery_percentage && update_attribute(LOWER_EP, POWER_CONFIG, PERCENTAGE, &percentage)) {
        battery_percentage = percentage;
    }
    if (mv != battery_mv) {
        battery_mv = mv;
        log_battery();
    }
}

static ezb_zcl_cluster_desc_t power_cluster(void)
{
    ezb_zcl_cluster_desc_t power = ezb_zcl_power_config_create_cluster_desc(NULL, SERVER);
    ESP_ERROR_CHECK(power ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_zcl_power_config_cluster_desc_add_attr(
        power, VOLTAGE, &battery_decivolts)));
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_zcl_power_config_cluster_desc_add_attr(
        power, PERCENTAGE, &battery_percentage)));
    // In SDK 2.1 BatteryVoltage is read-only by default. Access flags can
    // only be set before registration, when reporting records are created.
    ezb_zcl_attr_desc_t voltage = ezb_zcl_cluster_get_attr_desc(power, VOLTAGE, EZB_ZCL_STD_MANUF_CODE);
    ESP_ERROR_CHECK(voltage ? ESP_OK : ESP_ERR_NOT_FOUND);
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_zcl_attr_desc_set_access(voltage, READ_REPORT)));
    return power;
}

static ezb_zcl_cluster_desc_t input_cluster(const contact_endpoint_t *input)
{
    const ezb_zcl_binary_input_cluster_server_config_t config = {.present_value = input->published.closed};
    ezb_zcl_cluster_desc_t cluster = ezb_zcl_binary_input_create_cluster_desc(&config, SERVER);
    ESP_ERROR_CHECK(cluster ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_zcl_binary_input_cluster_desc_add_attr(
        cluster, EZB_ZCL_ATTR_BINARY_INPUT_DESCRIPTION_ID, input->description)));
    return cluster;
}

static void add_endpoint(ezb_af_device_desc_t device, const contact_endpoint_t *input)
{
    const ezb_af_ep_config_t sensor = {
        .ep_id = input->ep,
        .app_profile_id = EZB_AF_HA_PROFILE_ID,
        .app_device_id = EZB_ZHA_SIMPLE_SENSOR_DEVICE_ID,
        .app_device_version = 3,
    };
    const ezb_zcl_basic_cluster_server_config_t config = {
        .zcl_version = EZB_ZCL_BASIC_ZCL_VERSION_DEFAULT_VALUE,
        .power_source = EZB_ZCL_BASIC_POWER_SOURCE_BATTERY,
    };
    ezb_af_ep_desc_t endpoint = ezb_af_create_endpoint_desc(&sensor);
    ezb_zcl_cluster_desc_t basic = ezb_zcl_basic_create_cluster_desc(&config, SERVER);
    ezb_zcl_cluster_desc_t identify = ezb_zcl_identify_create_cluster_desc(NULL, SERVER);
    ESP_ERROR_CHECK(endpoint && basic && identify ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_zcl_basic_cluster_desc_add_attr(
        basic, EZB_ZCL_ATTR_BASIC_MANUFACTURER_NAME_ID, "\x05" "NeRay")));
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_zcl_basic_cluster_desc_add_attr(
        basic, EZB_ZCL_ATTR_BASIC_MODEL_IDENTIFIER_ID, "\x0c" "NeRay-LLG-C6")));
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_af_endpoint_add_cluster_desc(endpoint, basic)));
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_af_endpoint_add_cluster_desc(endpoint, identify)));
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_af_endpoint_add_cluster_desc(endpoint, input_cluster(input))));
    if (input->ep == LOWER_EP) {
        ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_af_endpoint_add_cluster_desc(endpoint, power_cluster())));
    }
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_af_device_add_endpoint_desc(device, endpoint)));
}

void sensor_endpoints_register(void)
{
    contact_state_t states[2];
    sample_contacts(lower_contact_closed(), upper_contact_closed(), states);
    battery_mv = battery_read_mv();
    battery_decivolts = battery_zcl_voltage(battery_mv);
    battery_percentage = battery_zcl_percentage(battery_mv);
    log_battery();

    ezb_af_device_desc_t device = ezb_af_create_device_desc();
    ESP_ERROR_CHECK(device ? ESP_OK : ESP_ERR_NO_MEM);
    for (size_t i = 0; i < 2; ++i) {
        contacts[i].published = states[i];
        ESP_LOGI(TAG, "Contact EP%u: %s", contacts[i].ep,
                 !states[i].ready ? "pending" : states[i].closed ? "closed" : "open");
        add_endpoint(device, &contacts[i]);
    }
    ESP_ERROR_CHECK(esp_zigbee_err_to_esp(ezb_af_device_desc_register(device)));
    if (!states[0].ready || !states[1].ready) {
        ezb_zcl_raw_command_handler_register(defer_unstable_read);
    }
}
