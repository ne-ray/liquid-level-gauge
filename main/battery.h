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

// Approximate resting voltage of one 4.2 V Li-ion cell. Charging, load and
// cell chemistry affect the estimate. Use the original mV before ZCL rounding.
static inline uint8_t battery_zcl_percentage(uint16_t mv)
{
    static const struct {
        uint16_t mv;
        uint8_t percent;
    } curve[] = {
        {3200, 0}, {3500, 5}, {3600, 10}, {3700, 20},
        {3850, 50}, {4000, 80}, {4200, 100},
    };

    if (mv == BATTERY_MV_UNKNOWN) {
        return UINT8_MAX;
    }
    if (mv <= curve[0].mv) {
        return 0;
    }
    for (unsigned i = 1; i < sizeof(curve) / sizeof(curve[0]); ++i) {
        if (mv <= curve[i].mv) {
            unsigned span = curve[i].mv - curve[i - 1].mv;
            unsigned offset = mv - curve[i - 1].mv;
            unsigned delta = curve[i].percent - curve[i - 1].percent;
            // BatteryPercentageRemaining is rounded to the nearest 0.5%.
            return (uint8_t)(2 * curve[i - 1].percent + (2 * delta * offset + span / 2) / span);
        }
    }
    return 200;
}
