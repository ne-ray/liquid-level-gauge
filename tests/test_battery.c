#include <assert.h>
#include <stdio.h>
#include "battery.h"

static void test_voltage(void)
{
    assert(battery_from_adc_mv(0) == BATTERY_MV_UNKNOWN);
    assert(battery_from_adc_mv(499) == BATTERY_MV_UNKNOWN);
    assert(battery_from_adc_mv(500) == 1000);
    assert(battery_from_adc_mv(1250) == 2500);
    assert(battery_from_adc_mv(1850) == 3700);
    assert(battery_from_adc_mv(1934) == 3868);
    assert(battery_from_adc_mv(2100) == 4200);
    assert(battery_from_adc_mv(2250) == 4500);
    assert(battery_from_adc_mv(2251) == BATTERY_MV_UNKNOWN);
    assert(battery_zcl_voltage(BATTERY_MV_UNKNOWN) == 0xff);
    assert(battery_zcl_voltage(3748) == 37);
    assert(battery_zcl_voltage(3750) == 38);
    assert(battery_zcl_voltage(4200) == 42);
}

static void test_percentage(void)
{
    assert(battery_zcl_percentage(BATTERY_MV_UNKNOWN) == 0xff);
    assert(battery_zcl_percentage(0) == 0);
    assert(battery_zcl_percentage(3200) == 0);
    assert(battery_zcl_percentage(3500) == 10);
    assert(battery_zcl_percentage(3600) == 20);
    assert(battery_zcl_percentage(3700) == 40);
    assert(battery_zcl_percentage(3850) == 100);
    assert(battery_zcl_percentage(4000) == 160);
    assert(battery_zcl_percentage(4200) == 200);
    assert(battery_zcl_percentage(4500) == 200);

    // Both samples round to 3.4 V in BatteryVoltage. Keep the 0.5% step.
    assert(battery_zcl_percentage(3424) == 7);
    assert(battery_zcl_percentage(3425) == 8);

    uint8_t previous = 0;
    for (uint32_t mv = 0; mv < BATTERY_MV_UNKNOWN; ++mv) {
        uint8_t value = battery_zcl_percentage((uint16_t)mv);
        assert(value >= previous && value <= 200);
        previous = value;
    }
}

int main(void)
{
    test_voltage();
    test_percentage();
    puts("Battery voltage and percentage tests passed");
}
