#include <assert.h>
#include <stdio.h>
#include "battery.h"

int main(void)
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
    puts("Battery voltage tests passed");
}
