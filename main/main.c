#include "battery.h"
#include "level_gauge.h"
#include "nvs_flash.h"
#include "zigbee.h"

void app_main(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    battery_init();
    init_closure_pins();
    zigbee_start();
}
