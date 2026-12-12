#include <assert.h>
#include <stdio.h>
#include "water_level.h"

static void test_modes(void)
{
    // Columns: open/open, open/closed, closed/open, closed/closed.
    const water_level_t expected[][4] = {
        [ALARM_CLOSED_OPEN]   = {WATER_HIGH,   WATER_NORMAL, WATER_FAULT,  WATER_LOW},
        [ALARM_OPEN_CLOSED]   = {WATER_LOW,    WATER_FAULT,  WATER_NORMAL, WATER_HIGH},
        [ALARM_CLOSED_CLOSED] = {WATER_NORMAL, WATER_HIGH,   WATER_LOW,    WATER_FAULT},
        [ALARM_OPEN_OPEN]     = {WATER_FAULT,  WATER_LOW,    WATER_HIGH,   WATER_NORMAL},
    };
    for (int mode = 1; mode <= 4; ++mode) {
        for (int pins = 0; pins < 4; ++pins) {
            assert(water_level(pins & 2, pins & 1, mode) == expected[mode][pins]);
        }
    }
    assert(water_level(false, true, 0) == WATER_FAULT);
    assert(water_level(false, true, 5) == WATER_FAULT);
}

static void test_debounce(void)
{
    contact_filter_t lower = {0}, upper = {0};
    contact_sample(&lower, false, 1000, 200);
    contact_sample(&upper, true, 1000, 200);
    assert(!lower.ready && !upper.ready);
    contact_sample(&lower, false, 1200, 200);
    contact_sample(&upper, true, 1200, 200);
    assert(lower.ready && upper.ready);
    assert(water_level(lower.closed, upper.closed, ALARM_CLOSED_OPEN) == WATER_NORMAL);

    // Noise on one input must not delay a stable transition on the other.
    contact_sample(&lower, true, 1250, 200);
    contact_sample(&upper, false, 1250, 200);
    contact_sample(&upper, true, 1350, 200);
    contact_sample(&upper, false, 1400, 200);
    contact_sample(&lower, true, 1449, 200);
    assert(!lower.closed);
    contact_sample(&lower, true, 1450, 200);
    contact_sample(&upper, false, 1450, 200);
    assert(water_level(lower.closed, upper.closed, ALARM_CLOSED_OPEN) == WATER_LOW);
    contact_sample(&upper, false, 1600, 200);
    assert(water_level(lower.closed, upper.closed, ALARM_CLOSED_OPEN) == WATER_FAULT);

    contact_sample(&lower, false, 1650, 200);
    contact_sample(&lower, false, 1850, 200);
    assert(water_level(lower.closed, upper.closed, ALARM_CLOSED_OPEN) == WATER_HIGH);
    contact_sample(&upper, true, 1900, 200);
    contact_sample(&upper, true, 2100, 200);
    assert(water_level(lower.closed, upper.closed, ALARM_CLOSED_OPEN) == WATER_NORMAL);
}

static void test_timer_wrap(void)
{
    contact_filter_t input = {0};
    contact_sample(&input, true, UINT32_MAX - 100, 200);
    contact_sample(&input, true, 98, 200);
    assert(!input.ready);
    contact_sample(&input, true, 99, 200);
    assert(input.ready && input.closed);
}

int main(void)
{
    test_modes();
    test_debounce();
    test_timer_wrap();
    puts("Water level tests passed");
}
