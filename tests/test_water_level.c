#include <assert.h>
#include <stdio.h>
#include "water_level.h"

static void test_noisy_startup(void)
{
    contact_filter_t lower = {0}, upper = {0};
    assert(contact_sample_pending(&lower) && contact_sample_pending(&upper));
    for (uint32_t t = 0; t <= 750; t += 50) {
        contact_sample(&lower, false, t, 200);
        contact_sample(&upper, (t / 50) % 2, t, 200);
        assert(lower.ready == (t >= 200));
        assert(contact_sample_pending(&lower) == (t < 200));
        assert(!upper.ready && contact_sample_pending(&upper));
    }
    assert(!lower.closed);
    contact_sample(&upper, true, 949, 200);
    assert(!upper.ready);
    contact_sample(&upper, true, 950, 200);
    assert(upper.ready && upper.closed && !contact_sample_pending(&upper));
}

static void test_debounce(void)
{
    contact_filter_t lower = {0}, upper = {0};
    contact_sample(&lower, false, 1000, 200);
    contact_sample(&upper, true, 1000, 200);
    assert(!lower.ready && !upper.ready);
    contact_sample(&lower, false, 1200, 200);
    contact_sample(&upper, true, 1200, 200);
    assert(lower.ready && !lower.closed);
    assert(upper.ready && upper.closed);

    // Noise on one input must not delay a stable transition on the other.
    contact_sample(&lower, true, 1250, 200);
    contact_sample(&upper, false, 1250, 200);
    assert(contact_sample_pending(&lower) && contact_sample_pending(&upper));
    contact_sample(&upper, true, 1350, 200);
    assert(!contact_sample_pending(&upper));
    contact_sample(&upper, false, 1400, 200);
    contact_sample(&lower, true, 1449, 200);
    assert(lower.ready && !lower.closed);
    contact_sample(&lower, true, 1450, 200);
    contact_sample(&upper, false, 1450, 200);
    assert(lower.closed && !contact_sample_pending(&lower));
    assert(upper.ready && upper.closed && contact_sample_pending(&upper));
    contact_sample(&upper, false, 1600, 200);
    assert(!upper.closed && !contact_sample_pending(&upper));

    contact_sample(&lower, false, 1650, 200);
    contact_sample(&lower, false, 1850, 200);
    assert(!lower.closed && !upper.closed);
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
    test_noisy_startup();
    test_debounce();
    test_timer_wrap();
    puts("Contact debounce tests passed");
}
