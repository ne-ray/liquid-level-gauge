#pragma once

#include <stdint.h>

#define BATTERY_MV_UNKNOWN UINT16_MAX

void battery_init(void);
uint16_t battery_read_mv(void);

// Two equal resistors divide the voltage of one Li-ion cell by two.
// Reject a grounded input and readings outside the expected 1S range.
static inline uint16_t battery_from_adc_mv(int pin_mv)
{
    if (pin_mv < 500 || pin_mv > 2250) {
        return BATTERY_MV_UNKNOWN;
    }
    return (uint16_t)(pin_mv * 2);
}

// ZCL BatteryVoltage is in units of 100 mV. 0xFF means unknown.
static inline uint8_t battery_zcl_voltage(uint16_t mv)
{
    return mv == BATTERY_MV_UNKNOWN ? UINT8_MAX : (uint8_t)((mv + 50) / 100);
}
