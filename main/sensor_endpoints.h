#pragma once

#include <stdbool.h>
#include <stdint.h>

// Register once before starting Zigbee. Call the remaining functions under the stack lock.
void sensor_endpoints_register(void);
void sensor_update_contacts(bool lower_closed, bool upper_closed, uint32_t now);
uint32_t sensor_retry_remaining_ms(uint32_t now);
void sensor_update_battery(void);
void sensor_report_all(void);
