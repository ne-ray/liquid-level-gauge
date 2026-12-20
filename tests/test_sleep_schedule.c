#include <assert.h>
#include <stddef.h>

#include "sleep_schedule.h"

static void check_retries(uint32_t first, uint32_t limit, const uint32_t *expected, size_t count)
{
    retry_timer_t timer = {0};
    uint32_t now = UINT32_MAX - 100;
    for (size_t i = 0; i < count; ++i) {
        assert(retry_remaining_ms(&timer, now) == UINT32_MAX);
        retry_schedule(&timer, now, first, limit);
        assert(retry_remaining_ms(&timer, now) == expected[i]);
        now += expected[i];
        assert(retry_remaining_ms(&timer, now - 1) == 1);
        assert(retry_remaining_ms(&timer, now) == 0);
        assert(retry_remaining_ms(&timer, now + 1) == 0);
        timer.pending = false;
    }
    timer = (retry_timer_t){0};
    retry_schedule(&timer, now, first, limit);
    assert(retry_remaining_ms(&timer, now) == first);
}

int main(void)
{
    const uint32_t join[] = {5000, 10000, 20000, 40000, 80000, 160000, 300000, 300000};
    const uint32_t contact[] = {250, 500, 1000, 2000, 4000, 5000, 5000};
    check_retries(JOIN_RETRY_FIRST_MS, JOIN_RETRY_MAX_MS, join, sizeof(join) / sizeof(*join));
    check_retries(CONTACT_RETRY_FIRST_MS, CONTACT_RETRY_MAX_MS, contact, sizeof(contact) / sizeof(*contact));

    join_indicator_t led = {0};
    uint32_t start = UINT32_MAX - 500;
    assert(join_indicator_active(&led, false, start));
    assert(join_indicator_active(&led, false, start + 59999));
    assert(!join_indicator_active(&led, false, start + 60000));
    assert(!join_indicator_active(&led, false, start + 300000));
    assert(!join_indicator_active(&led, false, start)); // Still offline one wrap later.
    assert(!join_indicator_active(&led, true, start + 1));
    assert(join_indicator_active(&led, false, start + 2));
}
