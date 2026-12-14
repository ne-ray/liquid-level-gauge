#include <assert.h>
#include "boot_button.h"

static void press(boot_button_t *b, uint32_t t)
{
    assert(boot_button_sample(b, true, t) == BOOT_NO_ACTION);
    assert(boot_button_sample(b, true, t + BOOT_DEBOUNCE_MS) == BOOT_NO_ACTION);
}

static boot_action_t release(boot_button_t *b, uint32_t t)
{
    assert(boot_button_sample(b, false, t) == BOOT_NO_ACTION);
    return boot_button_sample(b, false, t + BOOT_DEBOUNCE_MS);
}

int main(void)
{
    boot_button_t b = {0};
    assert(boot_button_sample(&b, false, 0) == BOOT_NO_ACTION);
    // Noise shorter than debounce is ignored.
    assert(boot_button_sample(&b, true, 100) == BOOT_NO_ACTION);
    assert(boot_button_sample(&b, false, 110) == BOOT_NO_ACTION);
    assert(boot_button_sample(&b, false, 200) == BOOT_NO_ACTION);
    // Short, including release bounce; report only once.
    press(&b, 300);
    assert(boot_button_sample(&b, false, 500) == BOOT_NO_ACTION);
    assert(boot_button_sample(&b, true, 510) == BOOT_NO_ACTION);
    assert(release(&b, 520) == BOOT_REPORT);
    assert(boot_button_sample(&b, false, 600) == BOOT_NO_ACTION);
    // Just under five seconds is short even if release debounce crosses threshold.
    press(&b, 1000);
    assert(!boot_button_reset_armed(&b, 5999));
    assert(release(&b, 5999) == BOOT_REPORT);
    // Exactly five seconds qualifies, but reset must wait until release is stable.
    press(&b, 7000);
    assert(boot_button_sample(&b, true, 12000) == BOOT_NO_ACTION);
    assert(boot_button_reset_armed(&b, 12000));
    assert(release(&b, 12000) == BOOT_RESET_ZIGBEE);
    assert(boot_button_sample(&b, false, 12100) == BOOT_NO_ACTION);
    // Long hold never emits repeated resets or a short report.
    press(&b, 13000);
    assert(boot_button_sample(&b, true, 30000) == BOOT_NO_ACTION);
    assert(boot_button_reset_armed(&b, 30000));
    assert(release(&b, 31000) == BOOT_RESET_ZIGBEE);
    // Unsigned millisecond wrap is handled.
    b = (boot_button_t){0};
    press(&b, UINT32_MAX - 100U);
    assert(release(&b, 5000U) == BOOT_RESET_ZIGBEE);
    return 0;
}
